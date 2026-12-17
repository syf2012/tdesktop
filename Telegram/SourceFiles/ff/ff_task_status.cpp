/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_status.h"

// `u"..."_q` 在 base/basic_types.h，`Unexpected(...)` 在 base/assertion.h。
// 这两个都曾被 PCH 兜住过 —— 单独 `cl /c` 就会炸，所以显式写出来。
#include "base/assertion.h"
#include "base/basic_types.h"

#include <array>

namespace Ff {
namespace {

constexpr auto kStatuses = std::array{
	TaskStatus::Init,
	TaskStatus::Pending,
	TaskStatus::Running,
	TaskStatus::Paused,
	TaskStatus::Completed,
	TaskStatus::Failed,
	TaskStatus::Canceled,
};

} // namespace

bool IsTerminalStatus(TaskStatus status) {
	return (status == TaskStatus::Completed)
		|| (status == TaskStatus::Failed)
		|| (status == TaskStatus::Canceled);
}

bool IsQueuedStatus(TaskStatus status) {
	// 只有 Pending 会被 `TaskQueue::tryStartNext()` 挑走。
	//
	// 这里曾经把 Paused 也算进来（注释写的是"暂停和排队在调度上是同一类"），
	// 但 `tryStartNext()` 从头到尾只挑 `== Pending`，两者不一致。留着那个
	// 版本的话，谁哪天用它做"能不能被调度"的判断就会踩坑：暂停的任务
	// 显示成"排队中"，却永远不会开始。
	//
	// Paused 要先经过 `resume()`（Paused → Pending）才会被调度。
	return status == TaskStatus::Pending;
}

QString TaskStatusCode(TaskStatus status) {
	switch (status) {
	case TaskStatus::Init: return u"INIT"_q;
	case TaskStatus::Pending: return u"PENDING"_q;
	case TaskStatus::Running: return u"RUNNING"_q;
	case TaskStatus::Paused: return u"PAUSED"_q;
	case TaskStatus::Completed: return u"COMPLETED"_q;
	case TaskStatus::Failed: return u"FAILED"_q;
	case TaskStatus::Canceled: return u"CANCELED"_q;
	}
	Unexpected("TaskStatus value in Ff::TaskStatusCode.");
}

std::optional<TaskStatus> TaskStatusFromCode(const QString &code) {
	for (const auto status : kStatuses) {
		if (TaskStatusCode(status) == code) {
			return status;
		}
	}
	return std::nullopt;
}

} // namespace Ff
