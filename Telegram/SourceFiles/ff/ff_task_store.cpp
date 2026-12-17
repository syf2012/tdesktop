/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_store.h"

// `u"..."_q` 的定义在这里。真机构建有 PCH 兜住，单独 `cl /c` 或
// `build-ff-smoke.py` 链的时候没有 —— 显式 include，别靠 PCH。
#include "base/basic_types.h"
#include "base/debug_log.h"
#include "ff/third_party/sqlite3.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>

namespace Ff {
namespace {

// sqlite 3.46 支持 ON CONFLICT ... DO UPDATE（3.24+）与 WAL。
//
// v2：`ff_task` 加 `remark`（任务级失败原因）。`CREATE TABLE IF NOT EXISTS`
// 不会给**已存在**的表补列，所以老库要靠 migrate() 里的 ALTER 补上。
constexpr auto kSchemaVersion = 2;

constexpr auto kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS ff_task (
	task_key      TEXT PRIMARY KEY,
	name          TEXT NOT NULL,
	task_type     TEXT NOT NULL,
	task_status   TEXT NOT NULL,
	bt_total      INTEGER NOT NULL DEFAULT 0,
	bt_downloaded INTEGER NOT NULL DEFAULT 0,
	dt_total      INTEGER NOT NULL DEFAULT 0,
	dt_success    INTEGER NOT NULL DEFAULT 0,
	dt_failed     INTEGER NOT NULL DEFAULT 0,
	params        TEXT,
	start_time    INTEGER NOT NULL DEFAULT 0,
	end_time      INTEGER NOT NULL DEFAULT 0,
	idx           INTEGER NOT NULL DEFAULT 0,
	repeat        INTEGER NOT NULL DEFAULT 1,
	created_at    INTEGER NOT NULL DEFAULT 0,
	remark        TEXT
);

CREATE TABLE IF NOT EXISTS ff_task_download_his (
	id           INTEGER PRIMARY KEY AUTOINCREMENT,
	task_key     TEXT NOT NULL,
	file_id      INTEGER NOT NULL DEFAULT 0,
	message_id   INTEGER NOT NULL,
	message_time INTEGER NOT NULL DEFAULT 0,
	file_type    TEXT,
	file_size    INTEGER NOT NULL DEFAULT 0,
	start_time   INTEGER NOT NULL DEFAULT 0,
	end_time     INTEGER NOT NULL DEFAULT 0,
	file_path    TEXT,
	chat_id      INTEGER NOT NULL,
	thread_id    INTEGER NOT NULL DEFAULT 0,
	status       INTEGER NOT NULL DEFAULT 0,
	remark       TEXT,
	link         TEXT,
	created_at   INTEGER NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_ff_tdh_task
	ON ff_task_download_his (task_key, status);

CREATE INDEX IF NOT EXISTS idx_ff_tdh_task_msg
	ON ff_task_download_his (task_key, chat_id, message_id);

CREATE TABLE IF NOT EXISTS ff_task_forward_his (
	id             INTEGER PRIMARY KEY AUTOINCREMENT,
	task_key       TEXT NOT NULL,
	message_id     INTEGER NOT NULL,
	message_time   INTEGER NOT NULL DEFAULT 0,
	file_type      TEXT,
	chat_id        INTEGER NOT NULL,
	thread_id      INTEGER NOT NULL DEFAULT 0,
	target_chat_id INTEGER NOT NULL DEFAULT 0,
	status         INTEGER NOT NULL DEFAULT 0,
	remark         TEXT,
	start_time     INTEGER NOT NULL DEFAULT 0,
	end_time       INTEGER NOT NULL DEFAULT 0,
	created_at     INTEGER NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_ff_tfh_task
	ON ff_task_forward_his (task_key, status);

CREATE INDEX IF NOT EXISTS idx_ff_tfh_task_msg
	ON ff_task_forward_his (task_key, chat_id, message_id);

-- 发送明细。一行 = 一组 × 一个目标。
--
-- `send_id` 是每行现取的新 UUID（原版 insertRows4），不是任务级的。
-- `medias` 存**绝对路径数组的 JSON**（`["a","b"]`），因为发的是本地文件、没有 fileId。
-- `medias_ct` 是文件个数，避免每次读都要解析 JSON。
--
-- 状态码**三张表三套数字，别顺手统一**：
--   下载 / 转发：0 Pending / 1 处理中 / 2 Success / 3 Failed
--   发送：       0 Pending / 1 Success / 2 Failed（原版发送表没有"处理中"，
--                因为它没有进度流，只有"落库了"和"结算了"两个时刻）
CREATE TABLE IF NOT EXISTS ff_task_send_his (
	id               INTEGER PRIMARY KEY AUTOINCREMENT,
	send_id          TEXT NOT NULL,
	task_key         TEXT NOT NULL,
	target_chat_id   INTEGER NOT NULL DEFAULT 0,
	target_thread_id INTEGER NOT NULL DEFAULT 0,
	content          TEXT,
	medias           TEXT,
	medias_ct        INTEGER NOT NULL DEFAULT 0,
	status           INTEGER NOT NULL DEFAULT 0,
	remark           TEXT,
	start_time       INTEGER NOT NULL DEFAULT 0,
	stop_time        INTEGER NOT NULL DEFAULT 0,
	created_at       INTEGER NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_ff_tsh_task
	ON ff_task_send_his (task_key, status);
)SQL";

// 把 sqlite 的 UTF-8 列读成 QString。null 列返回空串 —— 这张表里
// "空串"和"没值"没有业务差别，不值得让每个调用点都判一次 has_value。
[[nodiscard]] QString ColumnText(sqlite3_stmt *stmt, int index) {
	if (sqlite3_column_type(stmt, index) == SQLITE_NULL) {
		return QString();
	}
	const auto data = sqlite3_column_text(stmt, index);
	const auto size = sqlite3_column_bytes(stmt, index);
	return QString::fromUtf8(reinterpret_cast<const char*>(data), size);
}

// 一次性语句包装。析构时 finalize，避免每条 SQL 都手写清理。
class Statement final {
public:
	Statement(sqlite3 *db, const char *sql) {
		if (sqlite3_prepare_v2(db, sql, -1, &_stmt, nullptr) != SQLITE_OK) {
			_stmt = nullptr;
		}
	}

	~Statement() {
		if (_stmt) {
			sqlite3_finalize(_stmt);
		}
	}

	Statement(const Statement &) = delete;
	Statement &operator=(const Statement &) = delete;

	[[nodiscard]] bool valid() const {
		return _stmt != nullptr;
	}

	[[nodiscard]] sqlite3_stmt *get() const {
		return _stmt;
	}

	void bindText(int index, const QString &value) {
		// sqlite3 把文件名与文本都按 UTF-8 解释，所以这里固定 toUtf8()，
		// 不能用 toLocal8Bit()（中文路径在 GBK 系统上会变成乱码文件名）。
		const auto utf8 = value.toUtf8();
		sqlite3_bind_text(
			_stmt,
			index,
			utf8.constData(),
			int(utf8.size()),
			SQLITE_TRANSIENT);
	}

	void bindInt64(int index, qint64 value) {
		sqlite3_bind_int64(_stmt, index, value);
	}

	void bindInt(int index, int value) {
		sqlite3_bind_int(_stmt, index, value);
	}

	// 返回 true 表示拿到一行；false 表示结束或出错。
	[[nodiscard]] bool step() {
		return sqlite3_step(_stmt) == SQLITE_ROW;
	}

	// 用于 INSERT / UPDATE / DELETE：只要不是错误就算成功。
	[[nodiscard]] bool done() {
		const auto result = sqlite3_step(_stmt);
		return (result == SQLITE_DONE) || (result == SQLITE_ROW);
	}

private:
	sqlite3_stmt *_stmt = nullptr;

};

[[nodiscard]] DownloadStatus DownloadStatusFromInt(int value) {
	switch (value) {
	case 0: return DownloadStatus::Pending;
	case 1: return DownloadStatus::Downloading;
	case 2: return DownloadStatus::Success;
	case 3: return DownloadStatus::Failed;
	}
	return DownloadStatus::Pending;
}

// 和 DownloadStatus 用同一套数字（0/1/2/3），只是枚举类型不同。
[[nodiscard]] ForwardStatus ForwardStatusFromInt(int value) {
	switch (value) {
	case 0: return ForwardStatus::Pending;
	case 1: return ForwardStatus::Forwarding;
	case 2: return ForwardStatus::Success;
	case 3: return ForwardStatus::Failed;
	}
	return ForwardStatus::Pending;
}

} // namespace
TaskStore::TaskStore() = default;

TaskStore::~TaskStore() {
	close();
}

bool TaskStore::open(const QString &path) {
	close();

	if (path.isEmpty()) {
		_lastError = u"empty database path"_q;
		return false;
	}
	const auto info = QFileInfo(path);
	const auto folder = info.absolutePath();
	if (!folder.isEmpty() && !QDir().mkpath(folder)) {
		_lastError = u"could not create folder: "_q + folder;
		return false;
	}

	// sqlite3_open_v2 的 filename 必须是 UTF-8（它内部按 UTF-8 解），
	// 所以这里用 toUtf8() 而不是 QFile::encodeName()。
	const auto utf8 = path.toUtf8();
	auto db = static_cast<sqlite3*>(nullptr);
	const auto result = sqlite3_open_v2(
		utf8.constData(),
		&db,
		SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
		nullptr);
	if (result != SQLITE_OK) {
		_lastError = db
			? QString::fromUtf8(sqlite3_errmsg(db))
			: u"sqlite3_open_v2 failed"_q;
		if (db) {
			sqlite3_close(db);
		}
		return false;
	}
	_db = db;

	// WAL：进度更新频繁，rollback journal 会让每次写都 fsync 一遍。
	// 这两个 PRAGMA 的返回值不重要，失败也不该拦住整个存储。
	exec("PRAGMA journal_mode = WAL");
	exec("PRAGMA synchronous = NORMAL");
	exec("PRAGMA foreign_keys = ON");

	if (!migrate()) {
		// 建表失败就把连接放掉，别留一个"打开但不可用"的状态给调用方。
		close();
		return false;
	}
	return true;
}

void TaskStore::close() {
	if (_db) {
		sqlite3_close(_db);
		_db = nullptr;
	}
}

bool TaskStore::isOpen() const {
	return _db != nullptr;
}

QString TaskStore::lastError() const {
	return _lastError;
}

void TaskStore::setError(const QString &fallback) {
	if (_db) {
		_lastError = QString::fromUtf8(sqlite3_errmsg(_db));
	} else {
		_lastError = fallback;
	}
}

bool TaskStore::exec(const char *sql) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}
	auto error = static_cast<char*>(nullptr);
	if (sqlite3_exec(_db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
		_lastError = error
			? QString::fromUtf8(error)
			: u"sqlite3_exec failed"_q;
		sqlite3_free(error);
		return false;
	}
	return true;
}

bool TaskStore::migrate() {
	if (!exec(kSchema)) {
		return false;
	}

	// v1 → v2：老库的 ff_task 没有 remark 列，补上。
	//
	// 不能无条件 ALTER：新库建表时就带这一列了，ALTER 会报 duplicate column。
	// 先查 `PRAGMA table_info` 再决定，比"吞掉错误"可靠 —— 吞错误会把
	// 真正的 ALTER 失败（磁盘满、库损坏）也一起藏掉。
	if (!HasColumn("ff_task", "remark")) {
		if (!exec("ALTER TABLE ff_task ADD COLUMN remark TEXT")) {
			return false;
		}
	}

	auto stmt = Statement(_db, "PRAGMA user_version");
	if (!stmt.valid()) {
		setError(u"could not read schema version"_q);
		return false;
	}
	auto version = 0;
	if (stmt.step()) {
		version = sqlite3_column_int(stmt.get(), 0);
	}
	if (version >= kSchemaVersion) {
		return true;
	}
	return exec("PRAGMA user_version = 2");
}

bool TaskStore::HasColumn(const QString &table, const QString &column) {
	// 表名 / 列名都来自本文件的常量，不存在注入面；PRAGMA 也不接受占位符，
	// 所以只能拼字符串。`Statement` 收 `const char*` 且只在构造时用一次，
	// 所以 QByteArray 活到这一行结束就够。
	const auto sql = QByteArray("PRAGMA table_info(")
		+ table.toUtf8()
		+ ')';
	auto stmt = Statement(_db, sql.constData());
	if (!stmt.valid()) {
		setError(u"could not read table info"_q);
		return false;
	}
	while (stmt.step()) {
		if (ColumnText(stmt.get(), 1) == column) {
			return true;
		}
	}
	return false;
}

std::vector<TaskRecord> TaskStore::listTasks() {
	auto result = std::vector<TaskRecord>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT task_key, name, task_type, task_status,
       bt_total, bt_downloaded, dt_total, dt_success, dt_failed,
       params, start_time, end_time, idx, repeat, created_at, remark
FROM ff_task
ORDER BY idx DESC, created_at ASC
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list tasks"_q);
		return result;
	}

	while (stmt.step()) {
		auto record = TaskRecord();
		record.taskKey = ColumnText(stmt.get(), 0);
		record.name = ColumnText(stmt.get(), 1);

		// 读不懂的类型/状态：跳过这一行，而不是猜一个默认值。
		// 猜错的后果是把一条陌生任务当"单对话下载"跑起来。
		const auto type = TaskTypeFromCode(ColumnText(stmt.get(), 2));
		const auto status = TaskStatusFromCode(ColumnText(stmt.get(), 3));
		if (!type || !status) {
			DEBUG_LOG(("FF Task: skipping unknown task %1 type/status")
				.arg(record.taskKey));
			continue;
		}
		record.type = *type;
		record.status = *status;

		record.progress.bytesTotal = sqlite3_column_int64(stmt.get(), 4);
		record.progress.bytesDone = sqlite3_column_int64(stmt.get(), 5);
		record.progress.itemsTotal = sqlite3_column_int64(stmt.get(), 6);
		record.progress.itemsSuccess = sqlite3_column_int64(stmt.get(), 7);
		record.progress.itemsFailed = sqlite3_column_int64(stmt.get(), 8);

		const auto params = ColumnText(stmt.get(), 9);
		if (!params.isEmpty()) {
			record.params = QJsonDocument::fromJson(
				params.toUtf8()).object();
		}

		record.startTime = sqlite3_column_int64(stmt.get(), 10);
		record.endTime = sqlite3_column_int64(stmt.get(), 11);
		record.order = sqlite3_column_int64(stmt.get(), 12);
		record.repeat = sqlite3_column_int(stmt.get(), 13);
		record.createdAt = sqlite3_column_int64(stmt.get(), 14);
		record.remark = ColumnText(stmt.get(), 15);

		result.push_back(std::move(record));
	}
	return result;
}

bool TaskStore::saveTask(const TaskRecord &record) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}
	if (!IsValidTaskRecord(record)) {
		_lastError = u"invalid task record"_q;
		return false;
	}

	auto stmt = Statement(_db, R"SQL(
INSERT INTO ff_task (
	task_key, name, task_type, task_status,
	bt_total, bt_downloaded, dt_total, dt_success, dt_failed,
	params, start_time, end_time, idx, repeat, created_at, remark
) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
ON CONFLICT(task_key) DO UPDATE SET
	name = excluded.name,
	task_type = excluded.task_type,
	task_status = excluded.task_status,
	bt_total = excluded.bt_total,
	bt_downloaded = excluded.bt_downloaded,
	dt_total = excluded.dt_total,
	dt_success = excluded.dt_success,
	dt_failed = excluded.dt_failed,
	params = excluded.params,
	start_time = excluded.start_time,
	end_time = excluded.end_time,
	idx = excluded.idx,
	repeat = excluded.repeat,
	created_at = excluded.created_at,
	remark = excluded.remark
)SQL");
	if (!stmt.valid()) {
		setError(u"could not save task"_q);
		return false;
	}

	stmt.bindText(1, record.taskKey);
	stmt.bindText(2, record.name);
	stmt.bindText(3, TaskTypeCode(record.type));
	stmt.bindText(4, TaskStatusCode(record.status));
	stmt.bindInt64(5, record.progress.bytesTotal);
	stmt.bindInt64(6, record.progress.bytesDone);
	stmt.bindInt64(7, record.progress.itemsTotal);
	stmt.bindInt64(8, record.progress.itemsSuccess);
	stmt.bindInt64(9, record.progress.itemsFailed);
	stmt.bindText(10, QString::fromUtf8(
		QJsonDocument(record.params).toJson(QJsonDocument::Compact)));
	stmt.bindInt64(11, record.startTime);
	stmt.bindInt64(12, record.endTime);
	stmt.bindInt64(13, record.order);
	stmt.bindInt(14, record.repeat);
	stmt.bindInt64(15, record.createdAt);
	stmt.bindText(16, record.remark);

	if (!stmt.done()) {
		setError(u"could not save task"_q);
		return false;
	}
	return true;
}

bool TaskStore::deleteTask(const QString &taskKey) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 主表和三张明细表要么都删要么都不删：明细留着会变成没人认领的孤儿行，
	// 而 listDownloads 是按 task_key 查的，孤儿行永远不会被读到。
	//
	// 三张明细表都要删。第一版只删了 `ff_task_download_his` —— 那时候还没有
	// 转发和发送的明细表，后来加了没回来补：删掉一个转发任务，它的几万行
	// 明细永远留在库里。
	if (!exec("BEGIN IMMEDIATE")) {
		return false;
	}
	for (const auto type : { TaskType::ChatDownload,
			TaskType::ChatForward,
			TaskType::SendMedia }) {
		if (!deleteDetails(taskKey, type)) {
			exec("ROLLBACK");
			return false;
		}
	}
	{
		auto task = Statement(_db, "DELETE FROM ff_task WHERE task_key = ?");
		if (!task.valid()) {
			exec("ROLLBACK");
			setError(u"could not delete task"_q);
			return false;
		}
		task.bindText(1, taskKey);
		if (!task.done()) {
			exec("ROLLBACK");
			setError(u"could not delete task"_q);
			return false;
		}
	}
	if (!exec("COMMIT")) {
		exec("ROLLBACK");
		return false;
	}
	return true;
}

bool TaskStore::deleteDetails(const QString &taskKey, TaskType type) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}
	const auto table = TaskHistoryTable(type);
	if (table.isEmpty()) {
		// 导出没有明细表，不是错误。
		return true;
	}

	const auto sql = QByteArray("DELETE FROM ")
		+ table.toUtf8()
		+ " WHERE task_key = ?";
	auto stmt = Statement(_db, sql.constData());
	if (!stmt.valid()) {
		setError(u"could not delete task details"_q);
		return false;
	}
	stmt.bindText(1, taskKey);
	if (!stmt.done()) {
		setError(u"could not delete task details"_q);
		return false;
	}
	return true;
}

bool TaskStore::updateTaskStatus(
		const QString &taskKey,
		TaskStatus status,
		qint64 stamp,
		const QString &remark) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 进 RUNNING 记开始时间，进终态记结束时间。其它状态不动这两列 ——
	// 暂停再恢复不应该把开始时间冲掉。
	//
	// remark 每次都写：启动时传空串把上一轮的失败原因清掉，否则用户会看到
	// "正在运行 · timeout" 这种自相矛盾的一行。
	const auto running = (status == TaskStatus::Running);
	const auto terminal = IsTerminalStatus(status);

	auto stmt = Statement(_db, running
		? "UPDATE ff_task SET task_status = ?, start_time = ?, remark = ?"
			" WHERE task_key = ?"
		: terminal
		? "UPDATE ff_task SET task_status = ?, end_time = ?, remark = ?"
			" WHERE task_key = ?"
		: "UPDATE ff_task SET task_status = ?, remark = ? WHERE task_key = ?");
	if (!stmt.valid()) {
		setError(u"could not update task status"_q);
		return false;
	}

	stmt.bindText(1, TaskStatusCode(status));
	if (running || terminal) {
		stmt.bindInt64(2, stamp);
		stmt.bindText(3, remark);
		stmt.bindText(4, taskKey);
	} else {
		stmt.bindText(2, remark);
		stmt.bindText(3, taskKey);
	}

	if (!stmt.done()) {
		setError(u"could not update task status"_q);
		return false;
	}
	return true;
}

bool TaskStore::updateTaskProgress(
		const QString &taskKey,
		const TaskProgress &progress) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	auto stmt = Statement(_db, R"SQL(
UPDATE ff_task SET
	bt_total = ?, bt_downloaded = ?,
	dt_total = ?, dt_success = ?, dt_failed = ?
WHERE task_key = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not update task progress"_q);
		return false;
	}

	stmt.bindInt64(1, progress.bytesTotal);
	stmt.bindInt64(2, progress.bytesDone);
	stmt.bindInt64(3, progress.itemsTotal);
	stmt.bindInt64(4, progress.itemsSuccess);
	stmt.bindInt64(5, progress.itemsFailed);
	stmt.bindText(6, taskKey);

	if (!stmt.done()) {
		setError(u"could not update task progress"_q);
		return false;
	}
	return true;
}

bool TaskStore::addDownload(const DownloadHistoryEntry &entry) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	auto stmt = Statement(_db, R"SQL(
INSERT INTO ff_task_download_his (
	task_key, file_id, message_id, message_time, file_type, file_size,
	start_time, end_time, file_path, chat_id, thread_id, status, remark,
	link, created_at
) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
)SQL");
	if (!stmt.valid()) {
		setError(u"could not add download"_q);
		return false;
	}

	// 和两条 UPDATE 路径保持同一个不变量：**只有终态才写 end_time**。
	// 否则一条"直接以 Downloading 落库"的记录会带上调用方随手传的结束时间，
	// 界面上就会显示一条还在跑、却有结束时间的行。
	const auto terminal = (entry.status == DownloadStatus::Success)
		|| (entry.status == DownloadStatus::Failed);

	stmt.bindText(1, entry.taskKey);
	stmt.bindInt64(2, entry.fileId);
	stmt.bindInt64(3, entry.messageId);
	stmt.bindInt64(4, entry.messageTime);
	stmt.bindText(5, entry.fileType);
	stmt.bindInt64(6, entry.fileSize);
	stmt.bindInt64(7, entry.startTime);
	stmt.bindInt64(8, terminal ? entry.endTime : 0);
	stmt.bindText(9, entry.filePath);
	stmt.bindInt64(10, entry.chatId);
	stmt.bindInt64(11, entry.threadId);
	stmt.bindInt(12, static_cast<int>(entry.status));
	stmt.bindText(13, entry.remark);
	stmt.bindText(14, entry.link);
	stmt.bindInt64(15, entry.createdAt);

	if (!stmt.done()) {
		setError(u"could not add download"_q);
		return false;
	}
	return true;
}

bool TaskStore::saveDownload(const DownloadHistoryEntry &entry) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 先 UPDATE 再按 changes 决定要不要 INSERT。
	// 不用 "INSERT ... ON CONFLICT" 是因为老库里没有 (task_key, chat_id,
	// message_id) 的唯一索引，那句会直接报 "does not match any PRIMARY KEY"。
	const auto terminal = (entry.status == DownloadStatus::Success)
		|| (entry.status == DownloadStatus::Failed);

	auto stmt = Statement(_db, R"SQL(
UPDATE ff_task_download_his
SET status = ?, remark = ?, end_time = ?, file_path = ?, file_size = ?,
    start_time = ?, file_type = ?, message_time = ?, thread_id = ?
WHERE task_key = ? AND chat_id = ? AND message_id = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not save download"_q);
		return false;
	}

	stmt.bindInt(1, static_cast<int>(entry.status));
	stmt.bindText(2, entry.remark);
	stmt.bindInt64(3, terminal ? entry.endTime : 0);
	stmt.bindText(4, entry.filePath);
	stmt.bindInt64(5, entry.fileSize);
	stmt.bindInt64(6, entry.startTime);
	stmt.bindText(7, entry.fileType);
	stmt.bindInt64(8, entry.messageTime);
	stmt.bindInt64(9, entry.threadId);
	stmt.bindText(10, entry.taskKey);
	stmt.bindInt64(11, entry.chatId);
	stmt.bindInt64(12, entry.messageId);

	if (!stmt.done()) {
		setError(u"could not save download"_q);
		return false;
	}
	if (sqlite3_changes(_db) > 0) {
		return true;
	}
	return addDownload(entry);
}

bool TaskStore::updateDownloadStatus(
		const QString &taskKey,
		qint64 chatId,
		qint64 messageId,
		DownloadStatus status,
		const QString &remark,
		qint64 stamp) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 终态才写 end_time；进 Downloading 时把它清回 0，
	// 否则"重试一条失败记录"会留下上一次的结束时间。
	const auto terminal = (status == DownloadStatus::Success)
		|| (status == DownloadStatus::Failed);

	auto stmt = Statement(_db, R"SQL(
UPDATE ff_task_download_his
SET status = ?, remark = ?, end_time = ?
WHERE task_key = ? AND chat_id = ? AND message_id = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not update download status"_q);
		return false;
	}

	stmt.bindInt(1, static_cast<int>(status));
	stmt.bindText(2, remark);
	stmt.bindInt64(3, terminal ? stamp : 0);
	stmt.bindText(4, taskKey);
	stmt.bindInt64(5, chatId);
	stmt.bindInt64(6, messageId);

	if (!stmt.done()) {
		setError(u"could not update download status"_q);
		return false;
	}
	return true;
}

std::vector<DownloadHistoryEntry> TaskStore::listDownloads(
		const QString &taskKey,
		int limit,
		int statusFilter,
		qint64 beforeId) {
	auto result = std::vector<DownloadHistoryEntry>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	// `? = -1 OR status = ?` 而不是拼两版 SQL：Statement 构造时就 prepare，
	// 拼字符串要多管一个 QByteArray 的生命周期。同一个值绑两次就行。
	auto stmt = Statement(_db, R"SQL(
SELECT id, task_key, file_id, message_id, message_time, file_type, file_size,
       start_time, end_time, file_path, chat_id, thread_id, status, remark,
       link, created_at
FROM ff_task_download_his
WHERE task_key = ?
  AND (? = -1 OR status = ?)
  AND (? = 0 OR id < ?)
ORDER BY id DESC
LIMIT ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list downloads"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, statusFilter);
	stmt.bindInt(3, statusFilter);
	// `? = 0` 用来表达"没有游标" —— SQLite 不能省略一个已 prepare 的占位符。
	stmt.bindInt64(4, beforeId);
	stmt.bindInt64(5, beforeId);
	stmt.bindInt(6, limit > 0 ? limit : 500);

	while (stmt.step()) {
		auto entry = DownloadHistoryEntry();
		entry.rowId = sqlite3_column_int64(stmt.get(), 0);
		entry.taskKey = ColumnText(stmt.get(), 1);
		entry.fileId = sqlite3_column_int64(stmt.get(), 2);
		entry.messageId = sqlite3_column_int64(stmt.get(), 3);
		entry.messageTime = sqlite3_column_int64(stmt.get(), 4);
		entry.fileType = ColumnText(stmt.get(), 5);
		entry.fileSize = sqlite3_column_int64(stmt.get(), 6);
		entry.startTime = sqlite3_column_int64(stmt.get(), 7);
		entry.endTime = sqlite3_column_int64(stmt.get(), 8);
		entry.filePath = ColumnText(stmt.get(), 9);
		entry.chatId = sqlite3_column_int64(stmt.get(), 10);
		entry.threadId = sqlite3_column_int64(stmt.get(), 11);
		entry.status = DownloadStatusFromInt(
			sqlite3_column_int(stmt.get(), 12));
		entry.remark = ColumnText(stmt.get(), 13);
		entry.link = ColumnText(stmt.get(), 14);
		entry.createdAt = sqlite3_column_int64(stmt.get(), 15);

		result.push_back(std::move(entry));
	}
	return result;
}

std::vector<std::pair<qint64, qint64>> TaskStore::succeededMessages(
		const QString &taskKey) {
	auto result = std::vector<std::pair<qint64, qint64>>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT chat_id, message_id
FROM ff_task_download_his
WHERE task_key = ? AND status = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list succeeded messages"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, int(DownloadStatus::Success));

	while (stmt.step()) {
		result.emplace_back(
			sqlite3_column_int64(stmt.get(), 0),
			sqlite3_column_int64(stmt.get(), 1));
	}
	return result;
}

bool TaskStore::saveForward(const ForwardHistoryEntry &entry) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 同 saveDownload：先 UPDATE，changes == 0 再 INSERT。
	// 不用 ON CONFLICT，理由也一样（老库没有唯一索引）。
	//
	// `target_chat_id` 在 WHERE 里而不在 SET 里：一个任务可以配多个转发目标，
	// 同一条源消息发往 N 个目标要留 N 行（tg-ff 的 `targetChats` 是数组，
	// 原版每个目标现取一个新 forward_id）。放进 SET 就会让后一个目标
	// 覆盖前一个目标的状态 —— 明细表只剩最后那个目标的一行。
	const auto terminal = (entry.status == ForwardStatus::Success)
		|| (entry.status == ForwardStatus::Failed);

	auto stmt = Statement(_db, R"SQL(
UPDATE ff_task_forward_his
SET status = ?, remark = ?, end_time = ?, start_time = ?,
    file_type = ?, message_time = ?, thread_id = ?
WHERE task_key = ? AND chat_id = ? AND message_id = ? AND target_chat_id = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not save forward"_q);
		return false;
	}

	stmt.bindInt(1, static_cast<int>(entry.status));
	stmt.bindText(2, entry.remark);
	stmt.bindInt64(3, terminal ? entry.endTime : 0);
	stmt.bindInt64(4, entry.startTime);
	stmt.bindText(5, entry.fileType);
	stmt.bindInt64(6, entry.messageTime);
	stmt.bindInt64(7, entry.threadId);
	stmt.bindText(8, entry.taskKey);
	stmt.bindInt64(9, entry.chatId);
	stmt.bindInt64(10, entry.messageId);
	stmt.bindInt64(11, entry.targetChatId);

	if (!stmt.done()) {
		setError(u"could not save forward"_q);
		return false;
	}
	if (sqlite3_changes(_db) > 0) {
		return true;
	}

	auto insert = Statement(_db, R"SQL(
INSERT INTO ff_task_forward_his (
	task_key, message_id, message_time, file_type, chat_id, thread_id,
	target_chat_id, status, remark, start_time, end_time, created_at
) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)
)SQL");
	if (!insert.valid()) {
		setError(u"could not add forward"_q);
		return false;
	}

	insert.bindText(1, entry.taskKey);
	insert.bindInt64(2, entry.messageId);
	insert.bindInt64(3, entry.messageTime);
	insert.bindText(4, entry.fileType);
	insert.bindInt64(5, entry.chatId);
	insert.bindInt64(6, entry.threadId);
	insert.bindInt64(7, entry.targetChatId);
	insert.bindInt(8, static_cast<int>(entry.status));
	insert.bindText(9, entry.remark);
	insert.bindInt64(10, entry.startTime);
	insert.bindInt64(11, terminal ? entry.endTime : 0);
	insert.bindInt64(12, entry.createdAt);

	if (!insert.done()) {
		setError(u"could not add forward"_q);
		return false;
	}
	return true;
}

std::vector<ForwardHistoryEntry> TaskStore::listForwards(
		const QString &taskKey,
		int limit,
		int statusFilter,
		qint64 beforeId) {
	auto result = std::vector<ForwardHistoryEntry>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT id, task_key, message_id, message_time, file_type, chat_id, thread_id,
       target_chat_id, status, remark, start_time, end_time, created_at
FROM ff_task_forward_his
WHERE task_key = ?
  AND (? = -1 OR status = ?)
  AND (? = 0 OR id < ?)
ORDER BY id DESC
LIMIT ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list forwards"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, statusFilter);
	stmt.bindInt(3, statusFilter);
	// `? = 0` 用来表达"没有游标" —— SQLite 不能省略一个已 prepare 的占位符。
	stmt.bindInt64(4, beforeId);
	stmt.bindInt64(5, beforeId);
	stmt.bindInt(6, limit > 0 ? limit : 500);

	while (stmt.step()) {
		auto entry = ForwardHistoryEntry();
		entry.rowId = sqlite3_column_int64(stmt.get(), 0);
		entry.taskKey = ColumnText(stmt.get(), 1);
		entry.messageId = sqlite3_column_int64(stmt.get(), 2);
		entry.messageTime = sqlite3_column_int64(stmt.get(), 3);
		entry.fileType = ColumnText(stmt.get(), 4);
		entry.chatId = sqlite3_column_int64(stmt.get(), 5);
		entry.threadId = sqlite3_column_int64(stmt.get(), 6);
		entry.targetChatId = sqlite3_column_int64(stmt.get(), 7);
		entry.status = ForwardStatusFromInt(
			sqlite3_column_int(stmt.get(), 8));
		entry.remark = ColumnText(stmt.get(), 9);
		entry.startTime = sqlite3_column_int64(stmt.get(), 10);
		entry.endTime = sqlite3_column_int64(stmt.get(), 11);
		entry.createdAt = sqlite3_column_int64(stmt.get(), 12);

		result.push_back(std::move(entry));
	}
	return result;
}

bool TaskStore::insertSend(const SendHistoryEntry &entry) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 原版 `insertRows4`：status 写死 0，start_time 与 created_at 同值。
	auto stmt = Statement(_db, R"SQL(
INSERT INTO ff_task_send_his (
	send_id, task_key, target_chat_id, target_thread_id, content, medias,
	medias_ct, start_time, status, created_at
) VALUES (?,?,?,?,?,?,?,?,0,?)
)SQL");
	if (!stmt.valid()) {
		setError(u"could not add send"_q);
		return false;
	}

	stmt.bindText(1, entry.sendId);
	stmt.bindText(2, entry.taskKey);
	stmt.bindInt64(3, entry.targetChatId);
	stmt.bindInt64(4, entry.targetThreadId);
	stmt.bindText(5, entry.content);
	stmt.bindText(6, entry.medias);
	stmt.bindInt(7, entry.mediasCount);
	stmt.bindInt64(8, entry.startTime);
	stmt.bindInt64(9, entry.createdAt);

	if (!stmt.done()) {
		setError(u"could not add send"_q);
		return false;
	}
	return true;
}

bool TaskStore::finishSend(
		const QString &sendId,
		SendStatus status,
		const QString &remark,
		qint64 stopTime) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	// 原版 `updateRows8`：只按 send_id 定位。
	auto stmt = Statement(_db, R"SQL(
UPDATE ff_task_send_his
SET status = ?, stop_time = ?, remark = ?
WHERE send_id = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not update send"_q);
		return false;
	}

	stmt.bindInt(1, int(status));
	stmt.bindInt64(2, stopTime);
	// 原版 truncate(500)。备注是给人看的，截断免得一行撑爆列表。
	stmt.bindText(3, (remark.size() > 500)
		? remark.left(500)
		: remark);
	stmt.bindText(4, sendId);

	if (!stmt.done()) {
		setError(u"could not update send"_q);
		return false;
	}
	return true;
}

bool TaskStore::deleteSend(const QString &sendId) {
	if (!_db) {
		_lastError = u"database is not open"_q;
		return false;
	}

	auto stmt = Statement(_db, R"SQL(
DELETE FROM ff_task_send_his
WHERE send_id = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not delete send"_q);
		return false;
	}

	stmt.bindText(1, sendId);
	if (!stmt.done()) {
		setError(u"could not delete send"_q);
		return false;
	}
	return true;
}

std::set<QString> TaskStore::sentKeys(const QString &taskKey) {
	auto result = std::set<QString>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT target_chat_id, target_thread_id, content, medias
FROM ff_task_send_his
WHERE task_key = ? AND status = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list sent keys"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, int(SendStatus::Success));

	while (stmt.step()) {
		result.insert(SendDedupeKey(
			sqlite3_column_int64(stmt.get(), 0),
			sqlite3_column_int64(stmt.get(), 1),
			ColumnText(stmt.get(), 2),
			ColumnText(stmt.get(), 3)));
	}
	return result;
}

std::vector<SendHistoryEntry> TaskStore::listSends(
		const QString &taskKey,
		int limit,
		int statusFilter,
		qint64 beforeId) {
	auto result = std::vector<SendHistoryEntry>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT id, send_id, task_key, target_chat_id, target_thread_id, content, medias,
       medias_ct, status, remark, start_time, stop_time, created_at
FROM ff_task_send_his
WHERE task_key = ?
  AND (? = -1 OR status = ?)
  AND (? = 0 OR id < ?)
ORDER BY id DESC
LIMIT ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list sends"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, statusFilter);
	stmt.bindInt(3, statusFilter);
	// `? = 0` 用来表达"没有游标" —— SQLite 不能省略一个已 prepare 的占位符。
	stmt.bindInt64(4, beforeId);
	stmt.bindInt64(5, beforeId);
	stmt.bindInt(6, limit > 0 ? limit : 500);

	while (stmt.step()) {
		auto entry = SendHistoryEntry();
		entry.rowId = sqlite3_column_int64(stmt.get(), 0);
		entry.sendId = ColumnText(stmt.get(), 1);
		entry.taskKey = ColumnText(stmt.get(), 2);
		entry.targetChatId = sqlite3_column_int64(stmt.get(), 3);
		entry.targetThreadId = sqlite3_column_int64(stmt.get(), 4);
		entry.content = ColumnText(stmt.get(), 5);
		entry.medias = ColumnText(stmt.get(), 6);
		entry.mediasCount = sqlite3_column_int(stmt.get(), 7);
		entry.status = SendStatusFromInt(sqlite3_column_int(stmt.get(), 8));
		entry.remark = ColumnText(stmt.get(), 9);
		entry.startTime = sqlite3_column_int64(stmt.get(), 10);
		entry.stopTime = sqlite3_column_int64(stmt.get(), 11);
		entry.createdAt = sqlite3_column_int64(stmt.get(), 12);

		result.push_back(std::move(entry));
	}
	return result;
}

std::vector<std::array<qint64, 3>> TaskStore::forwardedMessages(
		const QString &taskKey) {
	auto result = std::vector<std::array<qint64, 3>>();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	auto stmt = Statement(_db, R"SQL(
SELECT chat_id, message_id, target_chat_id
FROM ff_task_forward_his
WHERE task_key = ? AND status = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not list forwarded messages"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	stmt.bindInt(2, int(ForwardStatus::Success));

	while (stmt.step()) {
		result.push_back({
			sqlite3_column_int64(stmt.get(), 0),
			sqlite3_column_int64(stmt.get(), 1),
			sqlite3_column_int64(stmt.get(), 2),
		});
	}
	return result;
}

TaskProgress TaskStore::computeDownloadProgress(const QString &taskKey) {
	auto result = TaskProgress();
	if (!_db) {
		_lastError = u"database is not open"_q;
		return result;
	}

	// COALESCE 不能省：没有匹配行时 SUM 返回 NULL，直接读会得到 0 而不是崩溃，
	// 但语义上是"未知"，显式归零更好读。
	auto stmt = Statement(_db, R"SQL(
SELECT COUNT(*),
       COALESCE(SUM(CASE WHEN status = 2 THEN 1 ELSE 0 END), 0),
       COALESCE(SUM(CASE WHEN status = 3 THEN 1 ELSE 0 END), 0),
       COALESCE(SUM(file_size), 0)
FROM ff_task_download_his
WHERE task_key = ?
)SQL");
	if (!stmt.valid()) {
		setError(u"could not compute progress"_q);
		return result;
	}

	stmt.bindText(1, taskKey);
	if (stmt.step()) {
		result.itemsTotal = sqlite3_column_int64(stmt.get(), 0);
		result.itemsSuccess = sqlite3_column_int64(stmt.get(), 1);
		result.itemsFailed = sqlite3_column_int64(stmt.get(), 2);
		result.bytesTotal = sqlite3_column_int64(stmt.get(), 3);
	}
	return result;
}

} // namespace Ff
