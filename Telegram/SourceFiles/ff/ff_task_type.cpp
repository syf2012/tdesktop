/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_type.h"

// `u"..."_q` 的定义在 base/basic_types.h，`Unexpected(...)` 在
// base/assertion.h。这里显式 include，不靠 PCH —— 否则用
// build-ff-smoke.py 单独链这个 .cpp 时会报 C3688 "文本后缀 _q 无效" /
// C3861 "Unexpected 找不到标识符"（真机构建因为 PCH 里有它们，一直没暴露）。
#include "base/assertion.h"
#include "base/basic_types.h"

namespace Ff {
namespace {

// 顺序与 tg-ff 的 TaskType 声明顺序一致，方便两边对读。
constexpr auto kTaskTypes = std::array{
	TaskType::ChatDownload,
	TaskType::TopicDownload,
	TaskType::RepliesDownload,
	TaskType::BookmarkDownload,
	TaskType::BatchDownload,
	TaskType::LinkDownload,
	TaskType::AutoDownload,
	TaskType::ChatForward,
	TaskType::TopicForward,
	TaskType::RepliesForward,
	TaskType::BookmarkForward,
	TaskType::ForwardHistory,
	TaskType::AutoForward,
	TaskType::SendMedia,
	TaskType::ExportExcel,
};

constexpr auto kDownloadTypes = std::array{
	TaskType::ChatDownload,
	TaskType::TopicDownload,
	TaskType::RepliesDownload,
	TaskType::BookmarkDownload,
	TaskType::BatchDownload,
	TaskType::LinkDownload,
	TaskType::AutoDownload,
};

constexpr auto kForwardTypes = std::array{
	TaskType::ChatForward,
	TaskType::TopicForward,
	TaskType::RepliesForward,
	TaskType::BookmarkForward,
	TaskType::ForwardHistory,
	TaskType::AutoForward,
};

constexpr auto kSendTypes = std::array{
	TaskType::SendMedia,
};

template <typename Range>
[[nodiscard]] bool Contains(const Range &list, TaskType type) {
	for (const auto value : list) {
		if (value == type) {
			return true;
		}
	}
	return false;
}

} // namespace

bool IsDownloadTask(TaskType type) {
	return Contains(kDownloadTypes, type);
}

bool IsForwardTask(TaskType type) {
	return Contains(kForwardTypes, type);
}

bool IsSendTask(TaskType type) {
	return Contains(kSendTypes, type);
}

QString TaskTypeCode(TaskType type) {
	switch (type) {
	case TaskType::ChatDownload: return u"CHAT_DOWNLOAD"_q;
	case TaskType::TopicDownload: return u"TOPIC_DOWNLOAD"_q;
	case TaskType::RepliesDownload: return u"REPLIES_DOWNLOAD"_q;
	case TaskType::BookmarkDownload: return u"BOOKMARK_DOWNLOAD"_q;
	case TaskType::BatchDownload: return u"BATCH_DOWNLOAD"_q;
	case TaskType::LinkDownload: return u"LINK_DOWNLOAD"_q;
	case TaskType::AutoDownload: return u"AUTO_DOWNLOAD"_q;
	case TaskType::ChatForward: return u"CHAT_FORWARD"_q;
	case TaskType::TopicForward: return u"TOPIC_FORWARD"_q;
	case TaskType::RepliesForward: return u"REPLIES_FORWARD"_q;
	case TaskType::BookmarkForward: return u"BOOKMARK_FORWARD"_q;
	case TaskType::ForwardHistory: return u"FORWARD_HISTORY"_q;
	case TaskType::AutoForward: return u"AUTO_FORWARD"_q;
	case TaskType::SendMedia: return u"SEND_MEDIA"_q;
	case TaskType::ExportExcel: return u"EXPORT_EXCEL"_q;
	}
	Unexpected("TaskType value in Ff::TaskTypeCode.");
}

std::optional<TaskType> TaskTypeFromCode(const QString &code) {
	for (const auto type : kTaskTypes) {
		if (TaskTypeCode(type) == code) {
			return type;
		}
	}
	return std::nullopt;
}

QString TaskHistoryTable(TaskType type) {
	if (IsDownloadTask(type)) {
		return u"ff_task_download_his"_q;
	} else if (IsForwardTask(type)) {
		return u"ff_task_forward_his"_q;
	} else if (IsSendTask(type)) {
		return u"ff_task_send_his"_q;
	}
	return QString();
}

const std::array<TaskType, 15> &AllTaskTypes() {
	return kTaskTypes;
}

TaskType TaskTypeForCreate(const CreateShape &shape) {
	if (shape.bookmark) {
		return shape.hasTarget
			? TaskType::BookmarkForward
			: TaskType::BookmarkDownload;
	}
	if (shape.hasTopic) {
		return shape.hasTarget
			? TaskType::TopicForward
			: TaskType::TopicDownload;
	}
	const auto multiple = (shape.sourceCount > 1);
	if (shape.hasTarget) {
		return multiple
			? TaskType::ForwardHistory
			: TaskType::ChatForward;
	}
	return multiple
		? TaskType::BatchDownload
		: TaskType::ChatDownload;
}

bool TaskTypeEditableInCreateBox(TaskType type) {
	switch (type) {
	case TaskType::ChatDownload:
	case TaskType::BatchDownload:
	case TaskType::ChatForward:
	case TaskType::ForwardHistory:
	case TaskType::BookmarkDownload:
	case TaskType::BookmarkForward:
	case TaskType::TopicDownload:
	case TaskType::TopicForward:
		return true;
	case TaskType::RepliesDownload:
	case TaskType::RepliesForward:
	case TaskType::AutoDownload:
	case TaskType::AutoForward:
	case TaskType::SendMedia:
	case TaskType::ExportExcel:
	// `LinkDownload` 只能由导入的数据产生：它的 UI 入口已经按用户要求
	// 去掉了，拿进创建框会被重算成普通会话下载，语义直接丢。
	case TaskType::LinkDownload:
		return false;
	}
	return false;
}

} // namespace Ff
