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
#include "ff/ff_settings.h"
#include "ff/ff_task_naming.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_status.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <memory>
#include <vector>

class HistoryItem;

namespace Data {
class Session;
} // namespace Data

namespace Ff {

class TaskSink;
class TaskSource;
class TaskStore;

// 一个"源"：会话 + 可选话题。
//
// `threadId` 是话题根消息 id（forum 群），0 = 整个会话。
// 原版 `params.chats` 每项就是 `{chatId, threadId, chatType}` ——
// tdesktop 侧以前只读了 chatId，于是导入的 `TOPIC_DOWNLOAD` 任务会
// 把**整个群**下下来而不是单个话题。
struct SourceChat {
	qint64 chatId = 0;
	qint64 threadId = 0;
};

// 用 Data::Session 回答 ChatNames 那两个问题。
//
// 命名链（TaskNaming）只认这个接口，不认识 Data::Session —— 所以这层适配
// 必须留在引擎侧，不能塞进 ff_task_naming.cpp，否则纯逻辑层就要 include
// data_session.h，ff/tests 的 QtCore-only 自检立刻编不过。
class SessionChatNames final : public ChatNames {
public:
	explicit SessionChatNames(not_null<Data::Session*> data);

	[[nodiscard]] std::optional<ChatNameInfo> chat(
		qint64 chatId) const override;
	[[nodiscard]] std::optional<QString> topicName(
		qint64 chatId,
		qint64 threadId) const override;

private:
	const not_null<Data::Session*> _data;

};

// 一次任务运行：把 source（翻历史）→ filter（已在 source 内部）→ sink（落盘）
// 串起来，管计数、上限、背压、取消和写库。
//
// ## 和 Java TaskRunner 的关系
// 逐行照搬的是**判断**，不是**控制流**：
//
//   Java                              C++
//   while (!cancelled) { ... }        source 的 onBatch / onDone / onFailed 回调
//   source.next(cursor)               一次 HistoryViewer 订阅（在 TaskSource 里）
//   Thread.sleep(20..100)             base::Timer::callOnce（在 TaskSource 里）
//   sink.awaitAll()                   sink->drained() + onDrained 回调
//
// 所以这个类里**没有循环**。它只做四件事：
//   1. 起：写 RUNNING、造 source/sink、启动翻页；
//   2. 派：每批命中交给 sink，按水位暂停/恢复翻页；
//   3. 记：进度与计数写库，节流交给 sink；
//   4. 收：source 完 + sink 空 ⇒ 落终态（且必须在这个顺序上）。
//
// ## 多会话：串行，一个扫完换下一个
// `params.chats` 里可以有多条会话。sink 只造一次（命名按每条消息自己的
// chatId 走，所以共用没问题），source 每换一个会话就重建一次 —— 它的游标
// 必须从新会话最新一条重新开始，不能复用。
//
// 切换**不能**在 source 的回调栈上做（`handleSourceDone` 就是从
// `TaskSource::finish()` 里调出来的，当场 reset 等于 delete this），
// 所以走 `_nextChatTimer.callOnce(0)` 延后一拍。
//
// 源上限（`_maxSource`）比的是**跨会话累计**的 `sourceLoaded`：撞上限就整体停，
// 不再切下一个会话。
//
// ## 为什么终态只有 Completed / Canceled
// 照抄 tg-ff：`TaskRun.finish()` 只在这两者之间选，翻页出错记 `scan_failed`
// 然后照样 Completed。Failed 是"启动阶段就没接住"的产物，由 TaskQueue 落 ——
// 引擎接手之后不会再退回 Failed。别"改良"成"有失败就 Failed"，
// 那会让一个 30000 条里失败 3 条的任务看起来像完全没跑。
//
// 多会话下单个会话翻页失败也一样：记 `scanFailed++`，然后**继续下一个会话**，
// 不是整体收尾。
//
// ## 收尾顺序为什么不能反
// 先 `sink->drained()` 再写终态。反过来的话，进度条会在"还有文件在下"的
// 时候先跳到 100% 再往回掉。
class TaskRunner final : public base::has_weak_ptr {
public:
	struct Options {
		// 每页条数。
		int pageSize = 100;

		// 同时进行的下载条数。
		//
		// 默认值 3 只是兜底。真正生效的是 `settings.maxParallel` ——
		// `TaskQueue::tryStart()` 会把设置页里的值同时写进 `maxParallel`
		// 和 `settings`，两处保持一致。
		int maxParallel = 3;

		// 用户设置（源上限 / 并发数）。`maxParallel` 以它为准，
		// 这里留一份是为了 `MaxSourceSize()` 能拿到源上限。
		TaskSettings settings;

		// 队列高/低水位，见 TaskSinkDownload::wantsMore() / hungry()。
		int queueHighWater = 200;
		int queueLowWater = 50;

		// 页间停顿（毫秒）。TaskSource 内部会在这个值上加随机抖动。
		crl::time pageDelay = 20;

		// 单页最长等待，0 = 不设。
		crl::time watchdog = 30000;

		// 单条下载多久没进展判超时，0 = 不判。
		crl::time stallTimeout = 120000;
	};

	// 扫描侧的计数。这几个数不进 ff_task 表（表里只有 bt_* / dt_*），
	// 只在运行期间给 UI 看"扫了多少条、跳过了多少条"。
	struct Counters {
		// 扫过的原始消息条数（含被筛掉的）。
		int scanCount = 0;

		// 翻页失败次数。tg-ff 的 scan_failed。
		int scanFailed = 0;

		// **跨页累计**的命中条数。源上限比的是它 ——
		// 写成每页清零的话，上限 100 + 每页 50 就永远触发不了。
		int sourceLoaded = 0;

		// 命中但没有可下载文件而跳过的条数（纯文字消息）。
		int skipped = 0;

		// 重跑时因为明细表里已经成功而跳过的条数。
		// 和 skipped 分开：一个是"没东西可下"，一个是"下过了"，排查时完全两回事。
		int alreadyDone = 0;

		bool sourceLimitReached = false;
	};

	struct Callbacks {
		// 进度快照（sink 已节流到 250ms 一次）。
		Fn<void(const TaskProgress &, const Counters &)> onProgress;

		// 收尾。reason 非空表示"跑完了但有话要说"（翻页失败、撞上限）。
		Fn<void(TaskStatus, const QString &reason)> onFinished;
	};

	// record 是任务行快照。runner 不持有它的引用 —— TaskQueue 可能在运行期间
	// 改列表，拷一份最省事。
	TaskRunner(
		not_null<Data::Session*> data,
		not_null<TaskStore*> store,
		TaskRecord record,
		Options options = Options(),
		Callbacks callbacks = Callbacks());
	~TaskRunner();

	TaskRunner(const TaskRunner &) = delete;
	TaskRunner &operator=(const TaskRunner &) = delete;

	// 造上下游并启动。
	//
	// 返回 false = **拒接**（没会话 id / 会话不在内存里 / 没保存目录），
	// 此时不写库、不发回调，由 TaskQueue 决定落什么状态。
	// 这和 Java 里 factory 返回 null 让 startTask 回 -1 是同一条路径。
	[[nodiscard]] bool start();

	// 停。不写终态以外的任何东西，会触发 onFinished(Canceled)。
	void cancel();

	[[nodiscard]] bool busy() const;
	[[nodiscard]] const QString &taskKey() const;
	[[nodiscard]] const TaskRecord &record() const;
	[[nodiscard]] TaskStatus status() const;
	[[nodiscard]] TaskProgress progress() const;
	[[nodiscard]] const Counters &counters() const;

	// 源上限。公开出来是因为它也能被单测直接验（五种键名 + 夹取范围）。
	//
	// `settings` 给的是兜底值（用户没在任务参数里单独指定时用哪个上限）。
	// 参数里显式写了 `maxSourceSize` 之类的键仍然优先 —— 那是任务级覆盖，
	// 原版也是这个优先级（任务参数 > 设置项）。
	[[nodiscard]] static qint64 MaxSourceSize(
		TaskType type,
		const QJsonObject &params,
		const TaskSettings &settings = TaskSettings());

private:
	void startNextChat();
	void advanceChat();
	void handleNextChat();
	void handleBatch(std::vector<not_null<HistoryItem*>> items);
	void handleSourceDone();
	void handleSourceFailed(const QString &why);
	void handleSinkProgress(TaskProgress progress);
	void handleSinkEntry(const DownloadHistoryEntry &entry);
	void handleForwardEntry(const ForwardHistoryEntry &entry);
	void handleSinkDrained();
	void updateBackpressure();
	void maybeFinish();
	void finish(TaskStatus status, const QString &reason);
	[[nodiscard]] bool maxReached() const;

	// 按任务类型造 sink。返回 false = 这个类型还没有下游实现。
	[[nodiscard]] bool createSink();

	const not_null<Data::Session*> _data;
	const not_null<TaskStore*> _store;
	const TaskRecord _record;
	const Options _options;
	const Callbacks _callbacks;

	std::unique_ptr<SessionChatNames> _names;
	std::unique_ptr<TaskSink> _sink;
	std::unique_ptr<TaskSource> _source;

	// 补过 taskTitle 的 params 快照。每个会话建 source 都要用它，
	// 所以不能像第一期那样只放在 start() 的栈上。
	QJsonObject _params;

	// 要跑的会话，按 params.chats 的顺序。空的 = start() 已经拒接。
	//
	// `_chatIds` 只用于"目标"语义（发送到哪 / 转发到哪）：同一个会话
	// 发两次没有意义，所以按 chatId 去重。
	std::vector<qint64> _chatIds;
	int _chatIndex = 0;

	// 翻页用的"源"列表：会话 + 可选话题。
	//
	// 不能复用 `_chatIds`：它对 chatId 去重，而**同一个群的不同话题
	// 是两个独立的源** —— params 里 `{chatId:7, threadId:11}` 和
	// `{chatId:7, threadId:22}` 去重后只剩一个，第二个话题的内容
	// 永远下不到。
	std::vector<SourceChat> _sources;

	base::Timer _nextChatTimer;

	TaskProgress _progress;
	Counters _counters;
	QString _reason;

	// 最后一个"源没能扫"的错误文本。和 `_reason` 分开：`_reason` 原样落成
	// 任务备注，而这条只用来给 `scanFailed` 配一句解释（见 finish()）。
	QString _scanError;
	qint64 _maxSource = 0;

	// 之前几个会话扫过的条数之和。Counters::scanCount 显示的是
	// "全部会话累计扫了多少"，不是当前这个会话。
	int _scanBase = 0;

	TaskStatus _status = TaskStatus::Init;
	bool _started = false;
	bool _sourceDone = false;
	bool _finished = false;
	bool _cancelled = false;

	// 时间窗锚点：配了结束时间（`endTime`）时，扫描不能从会话最新一条开始 ——
	// 那会把"比结束时间新"的所有消息都翻一遍，源上限一撞就 0 条命中。
	// 原版的做法是先 `GetChatMessageByDate` 定位锚点再翻，这里对应
	// `ApiWrap::resolveJumpToHistoryTime`。
	//
	// `_anchorChat` = 已经为哪个 `_chatIndex` 试过（-1 = 还没试）；
	// `_anchorPending` = 请求在路上，`startNextChat()` 要原地等回调；
	// `_anchorStart` 只在 `_anchorChat == _chatIndex` 时有效。
	int _anchorChat = -1;
	MsgId _anchorStart = 0;
	bool _anchorPending = false;

};

} // namespace Ff
