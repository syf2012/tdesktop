/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/flat_map.h"
#include "base/timer.h"
#include "core/file_location.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_sink.h"
#include "ff/ff_text_rewrite.h"
#include "ff/ff_throttle.h"

#include <rpl/lifetime.h>

#include <QtCore/QString>

#include <array>
#include <deque>
#include <memory>
#include <set>
#include <utility>
#include <vector>

class DocumentData;
class History;
class HistoryItem;
class PhotoData;

namespace Data {
class PhotoMedia;
class Session;
} // namespace Data

namespace Ff {

class TaskStore;

// 把 TaskSource 交过来的一批消息转发到**每个**目标会话。
//
// ## 和下载 sink 的根本差别
// 下载是"每条消息一个异步 I/O，进度能按字节算"；转发是"一批消息一个请求，
// 没有字节，只有成/败"。所以这里没有字节进度，进度只看条数，
// 也没有 stall 之外的失败判据。
//
// ## 为什么按"源会话"分批
// `ApiWrap::forwardMessages()` 内部用 `draft.items.front()->history()->peer`
// 作为 forwardFrom（见 apiwrap.cpp），也就是说一次请求只能有一个来源。
// 混着不同来源的 items 进去，后面那些会被当成第一个来源的消息转发出去 ——
// 这是静默的错误转发，比失败更糟。所以 addBatch 里按源会话切开。
//
// ## 多目标：一个批次对每个目标各发一次
// tg-ff 的 `targetChats` 是数组，原版 `ForwardRunner.runJob` 的目标循环在
// 消息循环外面（`for (ForwardTarget target : targets)`），所以是
// **每条消息 × 每个目标**。这里同样是"一批消息 × 每个目标"：
// `pump()` 切出一批之后，对 `_targets` 里每个目标各建一个 Active，
// 各发一个 `forwardMessages` 请求，各自独立结算、独立记明细行。
//
// 一个目标失败不影响其它目标（原版 `applyList` 里 catch 之后 continue）。
//
// ## 失败怎么判
// `forwardMessages()` 的 successCallback **只在成功时**调用（失败走
// `sendMessageFail`，不回调）。所以失败只能靠超时判：一批进了 active
// 之后 stallTimeout 内没回调，就整批判失败。这不是最精确的判据，
// 但比"永远卡在 running"好 —— 后者会让队列永远不释放。
class TaskSinkForward final : public TaskSink {
public:
	struct Options {
		// 任务 key，写进 ForwardHistoryEntry。
		QString taskKey;

		// 一次请求带多少条。tg-ff 侧默认 100，这里取小一点：
		// 一次失败会连累整批，批越小损失越小。
		int batchSize = 50;

		// 同时最多几个批次在飞。多目标时这个数是"所有目标加起来"，
		// 不是"每个目标各 maxParallel" —— 否则 10 个目标就是 20 个并发请求。
		int maxParallel = 2;

		// 队列水位，语义同下载 sink。
		int queueHighWater = 200;
		int queueLowWater = 50;

		// 一批多久没回调就判失败。0 = 不判。
		crl::time stallTimeout = 120000;

		// 转发时去掉原作者（ForwardOptions::NoSenderNames）。
		//
		// 这是 tdesktop 版扩展：tg-ff 的 `ForwardMessages` 没有"去作者"选项，
		// 参数里也没有对应的键。默认 false = 与原版一致。
		bool dropAuthor = false;

		// 静默转发。
		bool silent = false;

		// 目标之间的节流（原版 `stepTimeValue1/2` + `stepTimeUnit`）。
		// 空 = 不节流，和原版"没配这两个键"一致。
		Throttle throttle;

		// 重跑时跳过明细表里已 Success 的消息。nullptr = 不跳过。
		TaskStore *store = nullptr;

		// 正文改写（原版 `forwardTextChangeEnabled` + `forwardTextChange`）。
		//
		// 打开之后不再走 `forwardMessages` —— 原样转发**改不了正文**，
		// 想改就只能把正文当新消息发出去（这也是原版 `applyList2` 的做法，
		// 代价是目标会话里不再显示"转发自 xxx"）。
		//
		// 带媒体的消息需要"下载源媒体再上传"（原版 `apply2` / MediaForwarder），
		// 那一条还没搬 —— 所以改写模式下带媒体的消息会记失败并写明原因，
		// 不会静默退化成原样转发（那等于用户开了改写却没生效）。
		bool rewrite = false;
		TextRewriteConfig rewriteConfig;
	};

	struct Callbacks {
		Fn<void(const TaskProgress &)> onProgress;
		Fn<void(const ForwardHistoryEntry &)> onEntry;
		Fn<void()> onDrained;
	};

	TaskSinkForward(
		not_null<Data::Session*> data,
		std::vector<not_null<History*>> targets,
		Options options,
		Callbacks callbacks);
	~TaskSinkForward();

	TaskSinkForward(const TaskSinkForward &) = delete;
	TaskSinkForward &operator=(const TaskSinkForward &) = delete;

	void addBatch(std::vector<not_null<HistoryItem*>> items) override;

	void cancel() override;

	[[nodiscard]] TaskProgress progress() const override;
	[[nodiscard]] bool wantsMore() const override;
	[[nodiscard]] bool hungry() const override;
	[[nodiscard]] bool drained() const override;
	[[nodiscard]] int skipped() const override;
	[[nodiscard]] int alreadyDone() const override;

private:
	// 一条待转发的消息 + 它还没发过的目标。
	//
	// 目标记在条目上而不是统一用 _targets：重跑时目标 A 可能已经成功、
	// 目标 B 还没有，那这条消息只该再发给 B。pump 按目标收集条目，
	// 每个目标一次请求带齐它那份。
	struct Entry {
		Entry(
			not_null<HistoryItem*> item,
			std::vector<not_null<History*>> targets)
		: item(item)
		, targets(std::move(targets)) {
		}

		not_null<HistoryItem*> item;
		std::vector<not_null<History*>> targets;
	};

	// 一个已发出、还没回调的批次。
	//
	// 用 id 而不是下标标识：settle 会从 vector 里 erase，下标在
	// "同步回调"路径上会立刻失效（forwardMessages 对"全是已保存音乐"
	// 的批次会同步回调）。
	//
	// 多目标时同一批消息会同时存在多个 Active（每个目标一个），
	// 所以 target 必须记在 Active 上，不能挂在 Options 里。
	struct Active {
		quint64 id = 0;
		qint64 targetChatId = 0;
		History *targetHistory = nullptr;
		std::vector<not_null<HistoryItem*>> items;
		crl::time startedAt = 0;

		// 改写模式：这一条是"发出去的新消息"，不是一批转发。
		//
		// `sendMessage()` 没有完成回调（失败走 `sendMessageFail`，只会把
		// 本地消息标成 failed），所以只能盯本地消息的状态：
		// 建出来 → `isSending()` 变假就是被服务器确认，`hasFailed()` 就是被拒。
		PeerId watchPeer;
		MsgId watchId;
		crl::time watchStartedAt = 0;

		// 改写 + 带媒体：先取源媒体到临时目录，再当新消息上传。
		//
		// 原版 `apply2` / `MediaForwarder`：下载 → 改名 → 按相册规则重传，
		// 正文挂第一条。这里一条消息只有一个媒体（tdesktop 里相册成员
		// 各自是独立消息），所以"相册"退化成一串单文件消息。
		bool downloading = false;

		// 取源媒体的"还活着吗"证据：`documentLoadProgress` 每来一拍就刷新。
		//
		// 原来是 `now - startedAt >= 10 分钟` 的硬上限，注释自己都写着
		// "原版判的是连续 120s 没有新字节（不是总时长）"—— 实现和注释对不上，
		// 一个 2GB 的源视频下十几分钟就会被判"下载源媒体超时"。
		crl::time mediaProgressAt = 0;

		DocumentData *document = nullptr;
		PhotoData *photo = nullptr;
		std::shared_ptr<Data::PhotoMedia> photoMedia;
		QString tempDir;
		QString tempPath;
		QString caption;

		// 上传阶段：`sendFiles` 不同步建本地消息，所以先烧一个下界，
		// 等 `newItemAdded()` 把它认领回来（`watchId` 从 0 变成真 id）。
		MsgId watchLowerBound;

		// 发出去那一拍本地消息是不是已经建出来了。
		//
		// 这个区分是必须的：服务器确认之后 `changeMessageId()` 会把消息
		// 改登记在真 id 下，`message(watchId)` 从此**查不到** —— 和"还没建出来"
		// 长得一模一样。分不清就会把成功的消息判成"没权限发不出去"。
		bool watchCreated = false;

		// 上传阶段的"还活着吗"证据：`DocumentData::uploadingData->offset`。
		//
		// 改写模式要重传源媒体，大文件传几分钟很正常。原来这里用"从发起
		// 到现在 60 秒"当上限，500MB 的视频必然假失败（"等服务器确认超时"）。
		// 改成盯 offset：只要还在涨就算活着，连续 `kRewriteStallTimeout`
		// 一点没动才判停滞。
		qint64 uploadOffset = 0;
		crl::time uploadProgressAt = 0;
	};

	void pump();
	void pumpRewrite(int parallel);
	void beginBatch(
		std::vector<not_null<HistoryItem*>> items,
		not_null<History*> target);
	// 返回空串 = 已经把消息发出去、进入等待确认；否则就是这条的失败原因。
	[[nodiscard]] QString beginRewrite(
		quint64 id,
		not_null<HistoryItem*> item,
		not_null<History*> target);
	void checkRewrites();
	void claimLocalItem(not_null<HistoryItem*> item);
	void handleMediaProgress(not_null<DocumentData*> document);
	void handleMediaProgress(not_null<PhotoData*> photo);
	void finishMediaDownload(quint64 id);
	[[nodiscard]] QString sendPrepared(quint64 id);
	void settle(quint64 id, bool success, const QString &remark);
	void checkStalls();
	void notifyProgress();
	void checkDrained();

	const not_null<Data::Session*> _data;

	// 目标会话。必须是已加载的 History（构造时就要求）。
	const std::vector<not_null<History*>> _targets;

	const Options _options;
	const Callbacks _callbacks;

	rpl::lifetime _lifetime;
	base::Timer _progressTimer;
	base::Timer _stallTimer;

	// 节流等待。原版是"每个目标成功后睡一觉，最后一个也睡"，
	// 我们并发发批次，改成"结算完一批再等一会儿发下一批"。
	base::Timer _throttleTimer;

	// 改写模式的落地轮询。纯文本 `sendMessage` 是同步建本地消息的，
	// 但"同步建出来"不等于"服务器已经收下"，所以还要盯着它变成已确认。
	base::Timer _watchTimer;

	std::deque<Entry> _queue;
	std::vector<Active> _active;

	// 改写模式：源文档被 `save()` 改掉的 location，按文档记**第一次**看到的原值。
	//
	// 为什么不能记在 Active 上：多目标转发时同一个源文档会被每个目标各取一遍，
	// 第二次 `save()` 之前读到的"原位置"已经是第一个目标的临时路径了。
	// 按文档记一次才拿得到真正的原值。
	base::flat_map<not_null<DocumentData*>, Core::FileLocation> _sourceOrigins;

	// 把某个源文档的 location 还原（幂等：多目标时每个目标结算都会调一次）。
	void restoreSourceLocation(not_null<DocumentData*> document);

	// 改写 + 带媒体时的本地消息落地（`sendFiles` 不同步建消息）。
	rpl::lifetime _mediaLifetime;

	// (源 chatId, 源 messageId, 目标 chatId) 已经成功转发过的三元组。
	// 构造时一次性从明细表加载。用 std::array 而不是 tuple：需要 operator<
	// 才能进 set，array 自带。
	std::set<std::array<qint64, 3>> _done;

	TaskProgress _progress;
	int _skipped = 0;
	int _alreadyDone = 0;
	quint64 _nextActiveId = 1;
	bool _pumping = false;
	bool _cancelled = false;
	bool _drainedFired = false;

	// 正在节流等待。这期间 `checkDrained()` 不能 fire ——
	// 原版"最后一个目标也睡一觉"，睡完才算收尾。
	bool _throttling = false;

};

} // namespace Ff
