/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "data/data_msg_id.h"
#include "ff/ff_message_view.h"
#include "ff/ff_task_filter.h"

#include <rpl/lifetime.h>

#include <QtCore/QString>

#include <vector>

class History;
class HistoryItem;
class SparseIdsMergedSlice;

namespace Data {
class Session;
} // namespace Data

namespace Ff {

// HistoryItem → MessageView 的唯一翻译点。
//
// ff_message_view.h 里写了"翻译只做一次，放在引擎里"，这里就是那个地方：
// 上面几层（筛选、命名、落库）只看 MessageView，谁都不再碰 HistoryItem 的字段。
//
// 口径对齐 tg-ff 的 MessageView：
//   - mediaType 用 MediaType::* 的七个字面量，image/* 的文档改判成 photo；
//   - size 取主文件字节数（照片在 tg-ff 里不带字节数，这里同样填 0）；
//   - durationSeconds 取整秒；
//   - links 只收内联键盘里的 URL 按钮（{replyContent}/{replyTime} 之外，
//     互动词筛选也是比这串）；
//   - reply = `isPost() && commentsRootId != 0`（频道帖子且有评论串）。
//     字段名叫 reply 但判的是"有没有评论"，不是"是不是回复别人"，
//     对齐原版 `isChannelPost && interactionInfo.replyInfo != null`；
//   - albumId 取 `item->groupId()`（相册组 id，0 = 不是相册成员）。
//
// 已知缺口：
//   - fileId 恒为 0：MessageView::fileId 是 int，装不下 DocumentId(uint64)。
// 相册成员的正文补齐。
//
// Telegram 只把 caption 挂在相册**第一条**成员上，其余成员 `originalText()`
// 是空的。原版靠 `MessageGrouper.group()` 把整组折成"一个 parent + 一串 media"，
// parent 取组内第一条有正文的 —— 所以命名和关键词筛选看到的是 caption。
//
// 我们没做整组聚合（明细表仍按文件一行，粒度比原版细），但 caption 必须补上：
// 不补的话相册成员的 `{text}` 全是空串，带 `contentKeywords` 的任务会
// **整组漏掉**（筛选看不含关键词，静默失效）。
//
// 相册成员的消息 id 在 Telegram 上是连续的，所以从当前 id 往前扫，
// 一旦跳出同组（`groupId()` 变了）或扫满一页就停。相册上限 10 张。
[[nodiscard]] QString AlbumCaption(
	not_null<Data::Session*> data,
	not_null<HistoryItem*> item);

[[nodiscard]] MessageView ToMessageView(
	not_null<HistoryItem*> item,
	Data::Session *data = nullptr);

// 一个会话的历史扫描器：按 id 倒序翻消息，逐条过筛选，把命中的消息交给上层。
//
// ## 为什么不是阻塞循环
// tg-ff 那边是 Java 里 `while (cursor != null) { fetch(); sleep(); }` 的阻塞循环。
// tdesktop 的 UI 和数据层全在主线程，阻塞等于卡死界面，所以这里重写成
// 主线程事件驱动状态机：
//
//   Idle --start()--> Fetching --HistoryMergedViewer 发射--> handleSlice
//                        ^                                |
//                        |                                v
//                        +---- timer(pageDelay) <---- Waiting
//
// 每次只订一个 viewer，处理完这一页就 ++_generation 把订阅作废，
// 隔 pageDelay 毫秒再订下一页。这样：
//   - 主线程每页最多干 pageSize 条的活；
//   - 不会因为 slice 反复发射把同一页处理两遍（generation 兜底）；
//   - 网络请求由 viewer 内部自己发（insufficientAround → requestHistory），
//     这里不需要手写 requestHistory，也不用猜分页参数。
//
// ## 背压
// onBatch 是同步回调，返回即表示"这批已收下"。sink 的下载队列快满时调 pause()，
// 队列消化到水位以下再 resume()。Fetching 阶段无法打断已发出的请求，
// 但 pause() 之后不会再排下一页。
//
// ## migrateFrom（普通群升级成超级群）
// 用 `HistoryMergedViewer` 而不是 `HistoryViewer`：升级之后旧消息留在
// `migrateFrom` 那个 peer 里，普通 viewer 完全看不到 —— 一个老群的下载任务
// 会只下到升级之后那半段，且没有任何报错。
//
// 代价是游标变成 **universal id**：当前 peer 是正数，migrated 段是
// `msgId - ServerMaxMsgId`（负数）。`SparseIdsMergedSlice::operator[]`
// 直接给 FullMsgId，所以同一页里可能混着两个 peer 的消息。
class TaskSource final : public base::has_weak_ptr {
public:
	struct Options {
		// 0 = 从会话最新一条服务端消息开始。
		MsgId startFrom = 0;

		// 非 0 = **只**要这一条（`LINK_DOWNLOAD`：用户贴的是消息链接）。
		//
		// 优先于 `startFrom`：链接任务既没有"从头翻"的语义，也不该翻页 ——
		// 处理完这一页立刻收场。找不到这条（被删了 / 不是这个会话的）
		// 就是零条命中，任务正常结束，不报错。
		MsgId onlyMessage = 0;

		// 非 0 = **只**翻这个频道帖的评论区（`messages.getReplies`）。
		//
		// 对应原版 `extra.messageId`（`SourceOptions` 的"单条评论"分支：
		// `messageId != 0 && currentChatId != 0`）。名字叫"单条评论"，
		// 实际翻的是**这一帖的全部评论** —— 原版 `MessageSource.nextMessages`
		// 也是 `threadHistory(currentChatId, root, cursor, REPLIES_PAGE)`。
		//
		// 为什么不能拿 `TaskSource` 现有的历史翻页凑：评论在关联的讨论组里，
		// 不在频道自己的历史里，`HistoryMergedViewer` 一条都看不到；
		// 而"扫讨论组 + 按 replyTo 过滤"只能拿到顶层评论，漏掉楼中楼。
		MsgId repliesRootId = 0;

		// 每页条数。太大 = 单次主线程占用变长，太小 = 请求次数变多。
		int pageSize = 100;

		// 页间停顿。给主线程和网络留缝，也让 UI 有机会画进度。
		crl::time pageDelay = 20;

		// 单页最长等待。HistoryViewer 不会上报错误，网络卡死时只能靠超时兜底。
		// 0 = 不设超时。
		crl::time watchdog = 30000;
	};

	struct Callbacks {
		// 本页命中的消息，顺序是**从新到旧**（和扫描方向一致）。
		Fn<void(std::vector<not_null<HistoryItem*>>)> onBatch;

		// 扫完了：翻到头，或者撞到时间窗起点。
		Fn<void()> onDone;

		// 出错了，不会再有任何回调。
		Fn<void(const QString &)> onFailed;
	};

	TaskSource(
		not_null<History*> history,
		TaskFilter filter,
		Options options,
		Callbacks callbacks);
	~TaskSource();

	TaskSource(const TaskSource &) = delete;
	TaskSource &operator=(const TaskSource &) = delete;

	void start();
	void pause();
	void resume();

	// 直接结束，不触发任何回调。析构时等价于调它。
	void cancel();

	[[nodiscard]] bool started() const;
	[[nodiscard]] bool finished() const;
	[[nodiscard]] bool paused() const;

	// 已经扫过的消息条数（含被筛掉的）。
	[[nodiscard]] int messagesScanned() const;

	// 已经交给 onBatch 的条数。
	[[nodiscard]] int messagesMatched() const;

private:
	enum class State {
		Idle,
		Fetching,
		Waiting,
		Finished,
	};

	void requestPage();
	void handleSlice(const SparseIdsMergedSlice &slice);
	void requestRepliesPage();
	void handleRepliesPage(
		std::vector<not_null<HistoryItem*>> items,
		MsgId oldestId,
		TimeId oldestDate,
		bool done,
		const QString &error);
	[[nodiscard]] std::vector<not_null<HistoryItem*>> FilterItems(
		const std::vector<not_null<HistoryItem*>> &items) const;
	void scheduleNext();
	void finish();
	void fail(const QString &why);
	void cleanup();

	const not_null<History*> _history;
	const TaskFilter _filter;
	const Options _options;
	const Callbacks _callbacks;

	base::Timer _timer;
	base::Timer _watchdog;
	rpl::lifetime _pageLifetime;

	MsgId _aroundId = 0;
	State _state = State::Idle;

	// 每次订新页 / 处理完一页都 ++。回调里对不上就说明这一页已经过期。
	quint64 _generation = 0;

	bool _paused = false;
	int _scanned = 0;
	int _matched = 0;

};

} // namespace Ff
