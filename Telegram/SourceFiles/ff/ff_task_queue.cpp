/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_queue.h"

#include "ff/ff_task_store.h"

#include <algorithm>

namespace Ff {
namespace {

// 任务被引擎拒接时的统一说法：参数 / 会话 / 保存目录有问题。
// 这句话同时进 `Result.message`、`TaskRecord::remark` 和内存缓存 ——
// 三处各写一遍迟早会走样，所以收成一个函数。
[[nodiscard]] const QString &StartFailedReason() {
	static const auto result = u"任务无法启动，请检查会话和保存目录"_q;
	return result;
}

} // namespace

TaskQueue::TaskQueue(
	not_null<Data::Session*> data,
	not_null<TaskStore*> store)
: _data(data)
, _store(store)
, _idleTimer([=] {
	handleIdle();
}) {
}

rpl::producer<> TaskQueue::listChanges() const {
	return _listChanges.events();
}

rpl::producer<QString> TaskQueue::runningChanges() const {
	return _runningChanges.events();
}

rpl::producer<TaskQueue::ProgressUpdate> TaskQueue::progressChanges() const {
	return _progressChanges.events();
}

rpl::producer<TaskQueue::FinishUpdate> TaskQueue::finished() const {
	return _finished.events();
}

TaskQueue::~TaskQueue() {
	// 直接销毁，不走 cancel() —— cancel 会触发 onFinished，
	// 那个回调又去排 _idleTimer，而此刻定时器本身正在析构。
	// ~TaskRunner 自己会把 source/sink 停干净，且不回调。
	_runner.reset();
}

void TaskQueue::reload() {
	_tasks = _store->listTasks();

	// 启动恢复：库里残留的 Running 一定是上次进程硬退出留下的。
	// 那些任务没有任何代码在跑，却会永远显示"正在运行"、点停止也没反应，
	// 必须改判 Canceled。
	//
	// 残留的 Pending 同理，但只在**进程刚起来**那一次处理：
	// `handleIdle()` 里的 reload 是正常调度，那时的 Pending 是排队的任务，
	// 动它就是"刚排上就被暂停"。
	const auto running = runningKey();
	const auto startup = !_recovered;
	_recovered = true;

	auto changed = false;
	for (auto &record : _tasks) {
		if (record.status == TaskStatus::Running
			&& record.taskKey != running) {
			record.status = TaskStatus::Canceled;
			_store->updateTaskStatus(
				record.taskKey,
				TaskStatus::Canceled,
				WallClockNow());
			changed = true;
		} else if (startup
			&& record.status == TaskStatus::Pending
			&& record.taskKey != running) {
			// 进程刚起来、队列是空的 —— 这些 Pending 是上一轮退出时还排在
			// 队里的任务，现在没有任何代码会拉起它们。留着就是一条永远
			// "排队中"、点开始也没反应的行（真机库里就有两条）。
			//
			// 改判 Paused 而不是自动开跑：重启应用不等于"我要继续下载"。
			// 用户点一下「恢复」就回到 Pending 被调度。
			record.status = TaskStatus::Paused;
			record.remark = u"上次退出时还没开始"_q;
			_store->updateTaskStatus(
				record.taskKey,
				TaskStatus::Paused,
				WallClockNow(),
				record.remark);
			changed = true;
		}
	}
	if (changed) {
		_listChanges.fire({});
	}
}

const std::vector<TaskRecord> &TaskQueue::list() const {
	return _tasks;
}

const TaskRecord *TaskQueue::find(const QString &taskKey) const {
	const auto index = indexOf(taskKey);
	return (index >= 0) ? &_tasks[index] : nullptr;
}

TaskQueue::Result TaskQueue::save(
		TaskType type,
		const QString &name,
		const QJsonObject &params) {
	auto record = TaskRecord();
	record.taskKey = NewTaskKey();
	record.name = name.trimmed().isEmpty()
		? u"未命名任务"_q
		: name.trimmed();
	record.type = type;
	record.status = TaskStatus::Init;
	record.params = params;
	record.repeat = 1;
	record.createdAt = WallClockNow();

	if (!IsValidTaskRecord(record)) {
		return { Code::Failed, QString(), u"任务参数不完整"_q };
	}
	if (!_store->saveTask(record)) {
		return { Code::Failed, QString(), u"保存任务失败"_q };
	}

	_tasks.push_back(record);
	_listChanges.fire({});
	return { Code::Ok, record.taskKey, QString() };
}

TaskQueue::Result TaskQueue::update(
		const QString &taskKey,
		const QString &name,
		const QJsonObject &params,
		TaskType type) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}
	if (_tasks[index].status == TaskStatus::Running) {
		return { Code::BadStatus, taskKey, u"任务正在运行，请先停止"_q };
	}

	auto &record = _tasks[index];
	if (!name.trimmed().isEmpty()) {
		record.name = name.trimmed();
	}
	// 换类型：老类型的明细必须先删。
	//
	// 不删的话它留在原表里，用户改回去（转发 → 下载）时会拿那些行当
	// "已下过"直接跳过 —— 明明这次是新配置，却一条都不下。
	if (record.type != type) {
		_store->deleteDetails(record.taskKey, record.type);
		record.type = type;
	}
	record.params = params;

	// 终态任务改参数 = "改完再跑一遍"：进度清零、repeat+1、重新排队。
	// 非终态（Init / Pending / Paused）只改参数，状态不动 ——
	// 把 Pending 改成 Init 会让它悄悄退出调度队列。
	const auto restart = IsTerminalStatus(record.status);
	if (restart) {
		record.status = TaskStatus::Pending;
		record.progress = TaskProgress();
		record.startTime = 0;
		record.endTime = 0;
		record.remark.clear();
		record.repeat = std::max(1, record.repeat) + 1;
		record.order = WallClockNow();
	}

	_store->saveTask(record);
	_listChanges.fire({});
	if (restart) {
		tryStartNext();
	}
	return { Code::Ok, taskKey, QString() };
}

TaskQueue::Result TaskQueue::remove(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}

	// 正在跑的任务也能删。
	//
	// 以前这里直接拒绝 Running，UI 只好"先 stop 再 remove" —— 而 stop
	// 只是 cancel，引擎要等收尾那一拍才真的停。用户在这段窗口里看到的是
	// "任务删了，文件还在下"。现在反过来：先把行从列表摘掉（看板立刻少
	// 一行），cancel 引擎，库行等 handleIdle 再删。
	const auto running = (_runner && _runner->taskKey() == taskKey);
	_tasks.erase(_tasks.begin() + index);
	_listChanges.fire({});

	if (running) {
		// 删掉之后不该再拉起队列里的下一个：用户按的是"删"。
		_autoStartNext = false;
		_pendingRemove = taskKey;
		_runner->cancel();
	} else {
		_store->deleteTask(taskKey);
	}
	return { Code::Ok, taskKey, QString() };
}

TaskQueue::Result TaskQueue::enqueue(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}
	if (_tasks[index].status != TaskStatus::Init) {
		return { Code::BadStatus, taskKey, u"只有未入队的任务可以入队"_q };
	}

	_tasks[index].status = TaskStatus::Pending;
	_tasks[index].order = WallClockNow();
	// 入队 / 恢复都算"重新来一遍"：上一轮的失败原因留着的话，
	// 看板会显示成"排队中 · 历史游标未能推进"。
	_tasks[index].remark.clear();
	_store->saveTask(_tasks[index]);
	_listChanges.fire({});

	// 入队 / 恢复都是"我要它跑"：复位自动续跑标志。
	// 否则上一次 stop 留下的 false 会让它排到 Pending 之后就再没人拉。
	_autoStartNext = true;
	tryStartNext();
	return {
		(runningKey() == taskKey) ? Code::Started : Code::Queued,
		taskKey,
		QString(),
	};
}

TaskQueue::Result TaskQueue::dequeue(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}
	if (_tasks[index].status != TaskStatus::Pending) {
		return { Code::BadStatus, taskKey, u"只有排队中的任务可以出队"_q };
	}

	_tasks[index].status = TaskStatus::Init;
	_tasks[index].order = 0;
	// 回到"未入队"就是回到起点：上一轮的进度和失败原因都不该留着。
	_tasks[index].progress = TaskProgress();
	_tasks[index].remark.clear();
	_store->saveTask(_tasks[index]);
	_listChanges.fire({});
	return { Code::Ok, taskKey, QString() };
}

TaskQueue::Result TaskQueue::start(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}

	const auto status = _tasks[index].status;
	if (status == TaskStatus::Running) {
		return { Code::Started, taskKey, QString() };
	}

	// 用户明确点了"开始" ⇒ 复位自动续跑。
	//
	// 不复位的话会出现这个死角：先 stop 了 A（`_autoStartNext = false`），
	// 紧接着点"开始" B —— B 因为引擎还在收尾被排成 Pending，
	// 而 A 收尾那一拍看到标志是 false 就不拉队列，B 永远停在"排队中"。
	_autoStartNext = true;

	if (tryStart(taskKey)) {
		return { Code::Started, taskKey, QString() };
	}

	// 引擎忙 —— 排队等前一个跑完。这是 tg-ff 的 code 3。
	if (_runner) {
		const auto fresh = indexOf(taskKey);
		if (fresh >= 0 && _tasks[fresh].status != TaskStatus::Pending) {
			_tasks[fresh].status = TaskStatus::Pending;
			_tasks[fresh].order = WallClockNow();
			// 上一轮的失败原因和进度都不能带进"排队中"里：否则看板显示
			// "排队中 · 历史游标未能推进 · 3 / 3"，三个数各说各的。
			_tasks[fresh].remark.clear();
			_tasks[fresh].progress = TaskProgress();
			_store->saveTask(_tasks[fresh]);
			_listChanges.fire({});
		}
		return { Code::Queued, taskKey, QString() };
	}

	// 引擎空着却拒接 = 参数 / 会话 / 保存目录有问题。
	// 落 Failed 而不是留在原地：留在 Init 会让用户以为"点了没反应"。
	const auto fresh = indexOf(taskKey);
	if (fresh >= 0) {
		_tasks[fresh].status = TaskStatus::Failed;
		_tasks[fresh].remark = StartFailedReason();
	}
	_store->updateTaskStatus(
		taskKey,
		TaskStatus::Failed,
		WallClockNow(),
		StartFailedReason());
	_listChanges.fire({});
	return { Code::Failed, taskKey, StartFailedReason() };
}

TaskQueue::Result TaskQueue::stop() {
	if (!_runner) {
		return { Code::Ok, QString(), QString() };
	}
	const auto key = _runner->taskKey();
	// 状态由 TaskRunner 自己落 Canceled —— 这里不写库，
	// 否则会和 finish() 抢同一行，最后落哪个看时序。
	//
	// 但**要掐掉自动续跑**：stop 之后 handleIdle 还会跑一次，
	// 那里默认会 tryStartNext()，队列里排着的下一个任务会立刻起来 ——
	// 用户看到的就是"点了停止，下载还在继续"。
	_autoStartNext = false;
	_runner->cancel();
	return { Code::Ok, key, QString() };
}

TaskQueue::Result TaskQueue::pause(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}

	const auto status = _tasks[index].status;

	// 判断"是不是引擎里正在跑的那个"，用 runner 的 key 而不是内存状态。
	//
	// 内存状态可能是 Pending 而引擎确实在跑：`start()` 的排队分支会把它
	// 写成 Pending，`reload()` 也可能从库里读回 Pending。按状态判断就会
	// 走进下面"只改状态不 cancel"的分支 —— 界面显示已暂停，文件还在下。
	if (_runner && _runner->taskKey() == taskKey) {
		// 先 cancel，等 runner 收尾那一拍再把状态改成 Paused。
		// 直接在这里写 Paused 会被 runner 的 finish() 覆盖成 Canceled。
		_pauseAfterStop = taskKey;
		_autoStartNext = false;
		_runner->cancel();
		return { Code::Ok, taskKey, QString() };
	}
	if (status == TaskStatus::Running) {
		return { Code::BadStatus, taskKey, u"任务状态不一致"_q };
	}
	if (status != TaskStatus::Pending) {
		return { Code::BadStatus, taskKey, u"只有运行中或排队中的任务可以暂停"_q };
	}

	_tasks[index].status = TaskStatus::Paused;
	_store->updateTaskStatus(taskKey, TaskStatus::Paused, WallClockNow());
	_listChanges.fire({});
	return { Code::Ok, taskKey, QString() };
}

TaskQueue::Result TaskQueue::resume(const QString &taskKey) {
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return { Code::NotFound, taskKey, u"任务不存在"_q };
	}
	if (_tasks[index].status != TaskStatus::Paused) {
		return { Code::BadStatus, taskKey, u"只有暂停中的任务可以恢复"_q };
	}

	_tasks[index].status = TaskStatus::Pending;
	_tasks[index].order = WallClockNow();
	// 入队 / 恢复都算"重新来一遍"：上一轮的失败原因留着的话，
	// 看板会显示成"排队中 · 历史游标未能推进"。
	_tasks[index].remark.clear();
	// 进度也要清：恢复之后如果前一个任务还在跑，这一条会以 Pending 停留一阵，
	// 期间挂着上一轮的 "3 / 10" 看着像"已经跑起来了却卡住"。
	// `tryStart()` 起跑时本来也会清，这里只是把"排队中"那一屏也对齐。
	_tasks[index].progress = TaskProgress();
	_store->saveTask(_tasks[index]);
	_listChanges.fire({});

	// 入队 / 恢复都是"我要它跑"：复位自动续跑标志。
	// 否则上一次 stop 留下的 false 会让它排到 Pending 之后就再没人拉。
	_autoStartNext = true;
	tryStartNext();
	return {
		(runningKey() == taskKey) ? Code::Started : Code::Queued,
		taskKey,
		QString(),
	};
}

bool TaskQueue::busy() const {
	return _runner && _runner->busy();
}

QString TaskQueue::runningKey() const {
	return _runner ? _runner->taskKey() : QString();
}

TaskRunner *TaskQueue::runner() const {
	return _runner.get();
}

void TaskQueue::setSettings(const TaskSettings &settings) {
	// 夹一次再存：调用方（设置页 / 手改的 JSON）都可能给出越界值，
	// 收口在这一层，`tryStart()` 就不用再判了。
	_settings = ClampTaskSettings(settings);
}

const TaskSettings &TaskQueue::settings() const {
	return _settings;
}

TaskProgress TaskQueue::progress(const QString &taskKey) const {
	if (_runner && _runner->taskKey() == taskKey) {
		return _runner->progress();
	}
	const auto index = indexOf(taskKey);
	return (index >= 0) ? _tasks[index].progress : TaskProgress();
}

int TaskQueue::indexOf(const QString &taskKey) const {
	for (auto i = 0; i != int(_tasks.size()); ++i) {
		if (_tasks[i].taskKey == taskKey) {
			return i;
		}
	}
	return -1;
}

bool TaskQueue::tryStart(const QString &taskKey) {
	if (_runner) {
		return false;
	}
	const auto index = indexOf(taskKey);
	if (index < 0) {
		return false;
	}

	auto record = _tasks[index];
	record.status = TaskStatus::Running;
	record.progress = TaskProgress();
	record.startTime = WallClockNow();
	record.endTime = 0;

	auto callbacks = TaskRunner::Callbacks();
	callbacks.onProgress = [=](
			const TaskProgress &progress,
			const TaskRunner::Counters &counters) {
		_progressChanges.fire({ taskKey, progress, counters });
	};
	callbacks.onFinished = [=](TaskStatus status, const QString &reason) {
		handleFinished(taskKey, status, reason);
	};

	auto options = TaskRunner::Options();
	// 并发数同时写进两处：`maxParallel` 是 sink 直接读的那个，
	// `settings` 给 `MaxSourceSize()` 取源上限。只写一处的话，
	// 用户把并发改成 6、实际还是 3，或者上限改成 5000、实际还是 30000。
	options.settings = _settings;
	options.maxParallel = _settings.maxParallel;

	// 背压水位和页间停顿也来自设置。这三项 `TaskRunner` 没有从
	// `options.settings` 里读（它是纯 QtCore 结构，而 `Options` 里的
	// `crl::time` 字段在 runner 内部直接用），所以得显式搬一次。
	options.queueHighWater = _settings.queueHighWater;
	options.queueLowWater = _settings.queueLowWater;
	options.pageDelay = crl::time(_settings.pageDelay);

	auto runner = std::make_unique<TaskRunner>(
		_data,
		_store,
		record,
		options,
		std::move(callbacks));

	if (!runner->start()) {
		// 拒接：参数 / 会话 / 保存目录有问题。不占 busy，落 Failed。
		const auto fresh = indexOf(taskKey);
		if (fresh >= 0) {
			_tasks[fresh].status = TaskStatus::Failed;
			_tasks[fresh].remark = StartFailedReason();
		}
		_store->updateTaskStatus(
			taskKey,
			TaskStatus::Failed,
			WallClockNow(),
			StartFailedReason());
		_listChanges.fire({});
		return false;
	}

	_runner = std::move(runner);

	// start() 可能已经同步收尾（会话为空、起始 id 非法）。
	// 那种情况下 handleFinished 只排了一个 idle 定时器，_runner 现在才赋值 ——
	// 定时器到点会把它清掉，这里不用特判。
	//
	// 但**不能无条件改回 Running**：同步收尾时 handleFinished 已经把内存状态
	// 写成终态了，这里再写 Running 会让看板先闪一帧"正在运行"。
	const auto fresh = indexOf(taskKey);
	if (fresh >= 0 && !IsTerminalStatus(_tasks[fresh].status)) {
		_tasks[fresh].status = TaskStatus::Running;
		_tasks[fresh].progress = TaskProgress();
		// 上一轮的失败原因要跟着清掉，否则界面上会出现
		// "正在运行 · timeout" 这种自相矛盾的一行。
		_tasks[fresh].remark.clear();
		// 状态要落库。
		//
		// 只改内存的话，进程在跑任务期间崩掉，库里留的是 PENDING ——
		// 启动恢复只把 RUNNING 改判 CANCELED，PENDING 会原样留下，
		// 下次打开任务台就是一条永远"排队中"、点开始也没反应的任务。
		_store->updateTaskStatus(
			taskKey,
			TaskStatus::Running,
			_tasks[fresh].startTime);
	}
	_runningChanges.fire_copy(taskKey);
	return true;
}

void TaskQueue::tryStartNext() {
	if (_runner) {
		return;
	}

	auto best = -1;
	for (auto i = 0; i != int(_tasks.size()); ++i) {
		if (_tasks[i].status != TaskStatus::Pending) {
			continue;
		}
		if (best < 0
			|| _tasks[i].order > _tasks[best].order
			|| (_tasks[i].order == _tasks[best].order
				&& _tasks[i].createdAt < _tasks[best].createdAt)) {
			best = i;
		}
	}
	if (best < 0) {
		return;
	}

	// 先拷 key 再起：tryStart 内部的回调可能触发 UI 重拉列表，
	// 那会重建 _tasks，索引和引用都会失效。
	const auto taskKey = _tasks[best].taskKey;
	tryStart(taskKey);
}

void TaskQueue::handleFinished(
		const QString &taskKey,
		TaskStatus status,
		const QString &reason) {
	// 不能在这里销毁 runner —— 我们正站在它的 finish() 栈上，
	// reset() 等于在成员函数里 delete this，后面几行就是 use-after-free。
	//
	// 但**内存里的状态要立刻改**：`_finished.fire` 之后看板会 rebuild，
	// 而 `reload()`（真正把状态从库里读回来）要等 `_idleTimer` 那一拍。
	// 不在这里改，用户会先看到一帧"正在运行"，然后才变成"已完成"。
	const auto index = indexOf(taskKey);
	if (index >= 0) {
		_tasks[index].status = status;
		_tasks[index].remark = reason;
	}

	_idleTimer.callOnce(0);

	_finished.fire({ taskKey, status, reason });
}

void TaskQueue::handleIdle() {
	// 这里才真正销毁。析构不回调，所以后面的 reload 不会被打断。
	_runner.reset();

	// pause 一个运行中的任务：runner 已经把状态写成 Canceled，
	// 现在补一次 Paused 覆盖掉。
	const auto pauseKey = _pauseAfterStop;
	_pauseAfterStop.clear();
	if (!pauseKey.isEmpty()) {
		_store->updateTaskStatus(pauseKey, TaskStatus::Paused, WallClockNow());
	}

	// 删一个运行中的任务：runner 已经收干净，现在删库行。
	// 顺序必须在 reload() 之前，否则刚删的任务会被读回来。
	const auto removeKey = _pendingRemove;
	_pendingRemove.clear();
	if (!removeKey.isEmpty()) {
		_store->deleteTask(removeKey);
	}

	reload();
	_runningChanges.fire(QString());

	// 只有"跑完了接着下一个"才自动启动。
	// 用户主动停止 / 暂停 / 删除之后不启动 —— 那三种操作的意思是
	// "别再下了"，不是"跳到下一个"。
	if (_autoStartNext) {
		tryStartNext();
	}
	_autoStartNext = true;
}

} // namespace Ff
