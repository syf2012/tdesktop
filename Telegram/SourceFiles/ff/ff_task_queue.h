/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/timer.h"
#include "ff/ff_settings.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_runner.h"
#include "ff/ff_task_status.h"
#include "ff/ff_task_type.h"

#include <rpl/event_stream.h>

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <memory>
#include <vector>

namespace Data {
class Session;
} // namespace Data

namespace Ff {

class TaskStore;

// 任务状态机 + 单任务调度器。
//
// 对应 tg-ff 的 `TaskQueue`，但**没有会员闸门**（那是 tg-ff 的商业模式，
// 搬过来只会变成一个永远返回 512 的死分支），也没有 IPC 返回码那套
// `{code:-1/-2/1/2/3}` 的 Map —— 这里是 C++，用 Result::Code 表达同一组结果。
//
// ## 状态机（允许的跃迁）
//
//   save      → Init
//   enqueue   Init → Pending       其它 → BadStatus
//   dequeue   Pending → Init       其它 → BadStatus
//   start     Init/Pending → Running（引擎忙则退回 Pending + Queued）
//   stop      Running → Canceled（由 TaskRunner 自己落）
//   pause     Running/Pending → Paused
//   resume    Paused → Pending + 立即尝试启动
//   update    Completed/Canceled/Failed → Pending（进度清零、repeat+1）
//             其它状态 → 只改 name/params，状态不动
//   remove    Running 会先 cancel 再删（看板立刻少一行），其它直接删
//
// ## 同一时刻只跑一个
// tg-ff 就是 `AtomicBoolean running` 一条闸门。这里保留 —— 下载是带宽密集型，
// 并发跑多个任务只会让每个都变慢，还会让"暂停/停止"的语义变得含糊
// （停哪个？）。要并发的话是第二期的事，得先有 per-task 的取消入口。
//
// ## 一个跑完自动接下一个
// 这是 TaskQueue 相对 TaskRunner 唯一"多出来"的东西：`handleFinished` 里
// 刷新列表、清空当前 runner、再挑一个 Pending 起来。UI 什么都不用做。
//
// ## 为什么 handleFinished 不直接销毁 runner
// 那个回调是站在 `TaskRunner::finish()` 的栈上的。在回调里 `reset()` 等于
// 在成员函数里 delete this —— 后面几行访问 `_callbacks` 就是 use-after-free。
// 所以只记下"该收尾了"，真正的销毁放到 `_idleTimer.callOnce(0)` 里。
class TaskQueue final {
public:
	enum class Code {
		Ok = 0,        // 操作成功，没启动
		Started = 1,   // 操作成功，已立即启动
		Queued = 2,    // 操作成功，已排队等前一个跑完
		NotFound = -1, // 任务不存在 / 状态不允许删
		BadStatus = -2,// 状态不允许这次跃迁
		Failed = -3,   // 落库失败
	};

	struct Result {
		Code code = Code::Ok;
		QString taskKey;
		QString message;

		[[nodiscard]] bool ok() const {
			return (code == Code::Ok)
				|| (code == Code::Started)
				|| (code == Code::Queued);
		}
	};

	// 进度推送。counters 只在运行期间有意义，落库的只有 progress。
	struct ProgressUpdate {
		QString taskKey;
		TaskProgress progress;
		TaskRunner::Counters counters;
	};

	struct FinishUpdate {
		QString taskKey;
		TaskStatus status = TaskStatus::Completed;
		QString reason;
	};

	// 一个 session 只有一个 TaskQueue（见 ff_task_queue_registry.h），
	// 而看板会被反复打开/关闭 —— 所以事件用 event_stream 多播，
	// 而不是构造时绑一份回调。视图订阅时带上自己的 lifetime 即可自动解绑。
	TaskQueue(
		not_null<Data::Session*> data,
		not_null<TaskStore*> store);
	~TaskQueue();

	TaskQueue(const TaskQueue &) = delete;
	TaskQueue &operator=(const TaskQueue &) = delete;

	[[nodiscard]] rpl::producer<> listChanges() const;
	[[nodiscard]] rpl::producer<QString> runningChanges() const;
	[[nodiscard]] rpl::producer<ProgressUpdate> progressChanges() const;
	[[nodiscard]] rpl::producer<FinishUpdate> finished() const;

	// 从库里重读全表。启动时调一次。
	//
	// 顺带做启动恢复：库里残留的 Running 说明上次进程是硬退出的，
	// 那些任务已经没有任何代码在跑了，必须改判 Canceled —— 否则它们会
	// 永远占着"正在运行"的样子，点停止也没反应。
	void reload();

	[[nodiscard]] const std::vector<TaskRecord> &list() const;
	[[nodiscard]] const TaskRecord *find(const QString &taskKey) const;

	Result save(TaskType type, const QString &name, const QJsonObject &params);

	// 编辑已有任务。`type` 要一起给 —— 给下载任务加个转发目标就成了
	// 转发任务，库里不改类型的话跑起来还是老的 sink。
	Result update(
		const QString &taskKey,
		const QString &name,
		const QJsonObject &params,
		TaskType type);
	Result remove(const QString &taskKey);

	Result enqueue(const QString &taskKey);
	Result dequeue(const QString &taskKey);

	// 立即启动。引擎忙就排到 Pending 等（返回 Queued）。
	Result start(const QString &taskKey);

	// 停当前任务。没有在跑时返回 Ok（幂等）。
	Result stop();

	Result pause(const QString &taskKey);
	Result resume(const QString &taskKey);

	[[nodiscard]] bool busy() const;
	[[nodiscard]] QString runningKey() const;
	[[nodiscard]] TaskRunner *runner() const;

	// 设置页改完就调它。夹取后生效，**从下一个任务开始** ——
	// 正在跑的 runner 已经按旧值造好 sink 了，中途改并发数会让
	// `wantsMore()` 的水位判断和实际在跑的条数对不上。
	void setSettings(const TaskSettings &settings);
	[[nodiscard]] const TaskSettings &settings() const;

	// 实时进度：跑着的那个从 runner 拿（比库新一个节流周期），
	// 其它的从列表快照拿。
	[[nodiscard]] TaskProgress progress(const QString &taskKey) const;

private:
	[[nodiscard]] int indexOf(const QString &taskKey) const;
	[[nodiscard]] bool tryStart(const QString &taskKey);
	void tryStartNext();
	void handleFinished(const QString &taskKey, TaskStatus status, const QString &reason);
	void handleIdle();

	const not_null<Data::Session*> _data;
	const not_null<TaskStore*> _store;

	rpl::event_stream<> _listChanges;
	rpl::event_stream<QString> _runningChanges;
	rpl::event_stream<ProgressUpdate> _progressChanges;
	rpl::event_stream<FinishUpdate> _finished;

	std::vector<TaskRecord> _tasks;
	std::unique_ptr<TaskRunner> _runner;

	// 收尾延后一拍执行，避免在 runner 的栈上销毁它。
	base::Timer _idleTimer;

	// 第一次 `reload()` = 进程刚起来；后面的是"任务收尾后重读"。
	// 两者对库里残留 `PENDING` 的处理不一样 —— 见 `reload()` 里的说明。
	bool _recovered = false;

	// pause 一个正在跑的任务：先 cancel，等它收尾后再落 Paused。
	QString _pauseAfterStop;

	// 删一个正在跑的任务：内存里已经摘掉了，库行等收尾那一拍再删。
	// 提前删库的话 runner 的 finish() 还会往里写一次，反而留下一条
	// "已完成但没人认领"的行。
	QString _pendingRemove;

	// 收尾之后要不要自动拉起队列里的下一个。
	//
	// 正常跑完 = 要（这是"一个接一个"的全部实现）；
	// 用户主动停止 / 暂停 / 删除 = 不要 —— 否则按下暂停的下一秒
	// 下一个任务就开始跑，用户看到的是"暂停了还在继续"。
	bool _autoStartNext = true;

	// 用户设置（源上限 / 并发数）。默认值就是原版的默认值，
	// 所以"从来没打开过设置页"和"打开过但没改"行为一致。
	TaskSettings _settings;

};

} // namespace Ff
