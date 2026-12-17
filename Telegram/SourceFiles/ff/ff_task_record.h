/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ff/ff_task_status.h"
#include "ff/ff_task_type.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <vector>

namespace Ff {

// 任务的进度计数。字段名沿用 tg-ff 的 bt_* / dt_*：
//   bt_ = bytes total，字节维度
//   dt_ = downloads total，条目维度（"下载"是历史叫法，转发/发送类也用这两个字段）
struct TaskProgress {
	qint64 bytesTotal = 0;
	qint64 bytesDone = 0;
	qint64 itemsTotal = 0;
	qint64 itemsSuccess = 0;
	qint64 itemsFailed = 0;
};

// 一条任务。对应 tg-ff 的 ff_task 一行。
struct TaskRecord {
	QString taskKey;   // UUID，历史数据的唯一标识
	QString name;
	TaskType type = TaskType::ChatDownload;
	TaskStatus status = TaskStatus::Init;
	TaskProgress progress;

	// 任务参数。结构由 TaskType 决定（目标会话、保存目录、筛选条件、命名模板……），
	// 与 tg-ff 的 params 字段同构，方便以后导过来。
	QJsonObject params;

	qint64 startTime = 0;
	qint64 endTime = 0;
	qint64 order = 0;      // 调度顺序，越大越先跑
	int repeat = 1;
	qint64 createdAt = 0;

	// 任务级的最后一句话：失败原因 / 收尾说明（"no local item"、"timeout"、
	// "已达到源上限"…）。启动时清空，进终态时由 TaskRunner 写入。
	//
	// 没有它的话界面上只有一个"失败"，用户完全不知道是没权限、被拒还是超时 ——
	// 而这几条路径恰恰都是**静默**的（发送 API 没有完成回调）。
	QString remark;
};

// 下载明细的单条状态，取值与 ff_task_download_his.status 对齐。
enum class DownloadStatus : int {
	Pending = 0,
	Downloading = 1,
	Success = 2,
	Failed = 3,
};

// 下载明细的一行。对应 ff_task_download_his。
struct DownloadHistoryEntry {
	// 自增主键。**只给分页当游标用**，不要拿去显示 ——
	// 它是 SQLite 的 rowid，清空记录后会重新开始。
	//
	// 为什么要它：分页原来是 `LIMIT 500` → `LIMIT 1000` 反复查，
	// 任务还在跑的时候新行插在头部，窗口整体下移，第二次查回来的前 500 条
	// 是上一页已经画过的 —— 用户会看到重复行。改成 `id < cursor` 之后
	// 每页都是"严格更老的行"，重复不可能发生。
	qint64 rowId = 0;
	QString taskKey;
	qint64 fileId = 0;
	qint64 messageId = 0;
	qint64 messageTime = 0;
	QString fileType;
	qint64 fileSize = 0;
	qint64 startTime = 0;
	qint64 endTime = 0;
	QString filePath;
	qint64 chatId = 0;
	qint64 threadId = 0;
	DownloadStatus status = DownloadStatus::Pending;
	QString remark;
	QString link;
	qint64 createdAt = 0;
};

// 转发明细的单条状态。取值与 ff_task_forward_his.status 对齐，
// 也和 DownloadStatus 保持同一套数字（同一张看板要混着显示）。
enum class ForwardStatus : int {
	Pending = 0,
	Forwarding = 1,
	Success = 2,
	Failed = 3,
};

// 转发明细的一行。对应 ff_task_forward_his。
//
// 比下载明细少了文件相关字段（file_id / file_size / file_path）：
// 转发不落盘，这些字段永远是空的，留着只会让人以为"转发也会存文件"。
struct ForwardHistoryEntry {
	// 分页游标，语义同 `DownloadHistoryEntry::rowId`。
	qint64 rowId = 0;
	QString taskKey;
	qint64 messageId = 0;
	qint64 messageTime = 0;
	QString fileType;
	qint64 chatId = 0;
	qint64 threadId = 0;
	qint64 targetChatId = 0;
	ForwardStatus status = ForwardStatus::Pending;
	QString remark;
	qint64 startTime = 0;
	qint64 endTime = 0;
	qint64 createdAt = 0;
};

// 发送任务的一条明细（一组 × 一个目标）。
//
// 状态码对齐原版 `EnumSupport3` 的 ordinal：
//   0 Pending / 1 Succeeded / 2 Failed
//
// **三张表三套数字，别顺手统一**：
//   下载（`EnumSupport2`）0 Pending / 1 Downloading / 2 Success / 3 Failed
//   转发（`EnumSupport4`）0 Pending / 1 Forwarding / 2 Success / 3 Failed
//   发送（`EnumSupport3`）0 Pending / 1 Succeeded / 2 Failed
enum class SendStatus : int {
	Pending = 0,
	Success = 1,
	Failed = 2,
};

[[nodiscard]] SendStatus SendStatusFromInt(int value);

// 去重键：`chatId:threadId:content:medias`。
//
// 原版 `ForwardTaskDaoCallback4(target_chat_id, target_thread_id, content, medias)`。
// 同一个任务重跑时这个四元组一样就跳过 —— 正好让"文件夹里新增了几个文件"
// 只补发新的那几组，而不是整批重发。
[[nodiscard]] QString SendDedupeKey(
	qint64 targetChatId,
	qint64 targetThreadId,
	const QString &content,
	const QString &medias);

// 文件绝对路径数组 → 紧凑 JSON（`["a","b"]`）。
//
// 必须是紧凑格式：带空格的话同一组文件两次算出来的去重键不一样，
// 重跑就永远跳不过去。
[[nodiscard]] QString SendMediasJson(const std::vector<QString> &files);

// 去重键：`chatId:threadId:content:medias`。
//
// 原版 `ForwardTaskDaoCallback4(target_chat_id, target_thread_id, content, medias)`。
// 同一个任务重跑时这个四元组一样就跳过 —— 正好让"文件夹里新增了几个文件"
// 只补发新的那几组，而不是整批重发。
struct SendHistoryEntry {
	// 分页游标，语义同 `DownloadHistoryEntry::rowId`。
	qint64 rowId = 0;
	// 每行一个新 UUID（原版 `insertRows4` 现取）。
	QString sendId;
	QString taskKey;
	qint64 targetChatId = 0;
	qint64 targetThreadId = 0;

	// 这一组的文案。
	QString content;

	// 文件绝对路径数组的 JSON（`["a","b"]`）。发的是本地文件，没有 fileId。
	QString medias;
	int mediasCount = 0;

	SendStatus status = SendStatus::Pending;
	QString remark;
	qint64 startTime = 0;
	qint64 stopTime = 0;
	qint64 createdAt = 0;
};

// 落库前的最低要求：有 key、有名字、类型能对上。
[[nodiscard]] bool IsValidTaskRecord(const TaskRecord &record);
// 新任务的 key（UUID v4，去掉花括号）。
[[nodiscard]] QString NewTaskKey();

// 落库用的"现在"。**不要**用 crl::now() 代替它。
//
// crl::now() 是单调时钟（系统启动以来的毫秒），跨进程没有意义 ——
// 拿它写 start_time / end_time，重启之后明细页会显示成 1970 年。
// 判超时、算间隔才用 crl::now()。
[[nodiscard]] qint64 WallClockNow();

} // namespace Ff
