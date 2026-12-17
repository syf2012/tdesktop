/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ff/ff_task_record.h"

#include <QtCore/QString>

#include <array>
#include <set>
#include <utility>
#include <vector>

struct sqlite3;

namespace Ff {

// 任务与明细历史的持久化。
//
// 为什么是 sqlite 而不是 tdesktop 自带的 Local::writeSettings()：
// 明细表会有几十万行（一个批量任务就能产生几万条），塞进那个"整份设置序列化一次"的
// 单文件里，每次进度更新都要重写全量数据，不可行。
//
// 这个类**不持有** sqlite 连接之外的状态，也不发信号：调用方（FfTaskQueue / UI）
// 负责在自己的线程上串行调用。当前实现不做连接级并发保护，靠 SQLITE_THREADSAFE=1
// 的 serialized 模式兜底。
class TaskStore final {
public:
	TaskStore();
	~TaskStore();

	TaskStore(const TaskStore &) = delete;
	TaskStore &operator=(const TaskStore &) = delete;

	// 打开（必要时创建）数据库。父目录不存在会先建出来。
	[[nodiscard]] bool open(const QString &path);
	void close();
	[[nodiscard]] bool isOpen() const;

	// 最近一次失败的原因。成功路径不会清空它。
	[[nodiscard]] QString lastError() const;

	// ---- ff_task ----

	[[nodiscard]] std::vector<TaskRecord> listTasks();

	// 整条 upsert（按 task_key）。
	[[nodiscard]] bool saveTask(const TaskRecord &record);

	// 删任务连同它的明细。
	[[nodiscard]] bool deleteTask(const QString &taskKey);

	// 删掉某个任务在**某一张**明细表里的全部行。
	//
	// 任务换类型时用（下载 → 转发）：老类型的行留在原表里不会自己消失，
	// 用户改回去会拿它当"已下过 / 已发过"直接跳过。
	[[nodiscard]] bool deleteDetails(const QString &taskKey, TaskType type);

	// remark 每次都覆盖写：启动时传空串清掉上一轮的失败原因。
	[[nodiscard]] bool updateTaskStatus(
		const QString &taskKey,
		TaskStatus status,
		qint64 stamp,
		const QString &remark = QString());

	[[nodiscard]] bool updateTaskProgress(
		const QString &taskKey,
		const TaskProgress &progress);

	// ---- ff_task_download_his ----

	[[nodiscard]] bool addDownload(const DownloadHistoryEntry &entry);

	// 存在则按 (task_key, chat_id, message_id) 更新，不存在则插入。
	//
	// 引擎用这一个方法落明细，而不是自己"先查再决定"：
	// 同一个任务重复运行时，一条消息只该有一行 —— tg-ff 的语义是
	// "最后一次执行状态覆盖"，不是"每次运行追加一行"。
	[[nodiscard]] bool saveDownload(const DownloadHistoryEntry &entry);

	// 按 (task_key, chat_id, message_id) 覆盖状态。
	// 同一条消息重复下载时不会长出新行 —— 与 tg-ff 的"最后一次执行状态覆盖"一致。
	[[nodiscard]] bool updateDownloadStatus(
		const QString &taskKey,
		qint64 chatId,
		qint64 messageId,
		DownloadStatus status,
		const QString &remark,
		qint64 stamp);

	// `statusFilter < 0` = 不过滤（原版接口的 `status = -1` 语义）。
	//
	// 为什么要过滤：任务跑完几万条、只失败二十条，不过滤的话用户翻不到
	// 那二十条（列表还有 500 条上限）。
	// `beforeId > 0` 时只取 **id 严格小于它**的行（分页游标）。
	//
	// 为什么不用 `LIMIT n` 递增：任务还在跑的时候新行插在头部，窗口整体下移，
	// 第二次查回来的前 n 条是上一页画过的 —— 用户会看到重复行。
	// 游标版的每页都是"更老的行"，重复不可能发生，而且翻到第 10 页
	// 也不用把前 5000 行重新读一遍。
	[[nodiscard]] std::vector<DownloadHistoryEntry> listDownloads(
		const QString &taskKey,
		int limit = 500,
		int statusFilter = -1,
		qint64 beforeId = 0);

	// 这个任务里已经**成功落盘**的 (chatId, messageId) 集合。
	//
	// 给重跑用：一次查全，不要每条消息查一次 —— 三万条任务就是三万次
	// SQL round-trip，比下载本身还慢。
	//
	// 只取 Success：Failed / Pending 的应该重试，跳过它们等于永远修不好。
	[[nodiscard]] std::vector<std::pair<qint64, qint64>> succeededMessages(
		const QString &taskKey);

	// ---- ff_task_forward_his ----
	//
	// 转发没有文件维度：不落盘、没有 file_id / file_size / file_path。
	// 唯一键仍是 (task_key, chat_id, message_id)，语义同下载：
	// "最后一次执行状态覆盖"，不是每次运行追加一行。

	[[nodiscard]] bool saveForward(const ForwardHistoryEntry &entry);

	// 这个任务里已经**成功转发**的 (chatId, messageId, targetChatId)，给重跑用。
	//
	// 必须带 targetChatId：一个任务可以配多个转发目标，只按
	// (chatId, messageId) 判重会让"目标 A 成功了"导致重跑时目标 B 也被跳过。
	[[nodiscard]] std::vector<std::array<qint64, 3>> forwardedMessages(
		const QString &taskKey);

	[[nodiscard]] std::vector<ForwardHistoryEntry> listForwards(
		const QString &taskKey,
		int limit = 500,
		int statusFilter = -1,
		qint64 beforeId = 0);

	// ---- ff_task_send_his ----
	//
	// 一行 = 一组 × 一个目标。原版 `task/send/SendHistoryDao`。

	// 插一行 Pending。原版 `insertRows4`：status 写死 0，
	// start_time 与 created_at 同值。
	[[nodiscard]] bool insertSend(const SendHistoryEntry &entry);

	// 落定：状态 + 备注 + 结束时间。原版 `updateRows8`，只按 send_id 定位。
	[[nodiscard]] bool finishSend(
		const QString &sendId,
		SendStatus status,
		const QString &remark,
		qint64 stopTime);

	// 删掉一行还没落定的 Pending。
	//
	// 用在"暂停 / 停止"上：发送是**先落 Pending 再发**（原版 `insertRows4`），
	// 所以中途停下时这一组会留一行永远"处理中"。而判重只看 Success，
	// 这行不影响重跑，只是明细页上一条假状态。
	//
	// 不改成 `finishSend(Failed, "已暂停")`：那样用户会看到一条红色的"失败"，
	// 分不清是自己暂停的还是真炸了。暂停 = 这组没发生过，重跑重来。
	[[nodiscard]] bool deleteSend(const QString &sendId);

	// 这个任务已经**成功发过**的组合，给重跑去重用。
	//
	// 返回去重键集合（`chatId:threadId:content:medias`）。原版在任务启动时
	// 灌一次、成功后往里加 —— 这里只负责"从库里读"，运行期新增由 sink 维护。
	[[nodiscard]] std::set<QString> sentKeys(const QString &taskKey);

	[[nodiscard]] std::vector<SendHistoryEntry> listSends(
		const QString &taskKey,
		int limit = 500,
		int statusFilter = -1,
		qint64 beforeId = 0);

	// 从明细表重算进度。任务的 dt_* 以这里为准，不靠引擎自己累加 ——
	// 引擎崩了重启也不会算错。
	[[nodiscard]] TaskProgress computeDownloadProgress(const QString &taskKey);

private:
	bool exec(const char *sql);
	bool migrate();

	// 老库补列用。`PRAGMA table_info(<table>)` 挨个比列名。
	[[nodiscard]] bool HasColumn(
		const QString &table,
		const QString &column);

	void setError(const QString &fallback);

	sqlite3 *_db = nullptr;
	QString _lastError;

};

} // namespace Ff
