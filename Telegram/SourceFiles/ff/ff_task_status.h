/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <optional>

namespace Ff {

// 七个状态，与 tg-ff 的 TaskStatus 逐条对应。
enum class TaskStatus {
	Init,      // 刚建好，还没进队列
	Pending,   // 排队中，等调度挑走
	Running,   // 正在跑（全局同时最多一个）
	Paused,    // 暂停
	Completed,
	Failed,
	Canceled,
};

// 终态。只有终态的任务允许"改参数并重启"。
[[nodiscard]] bool IsTerminalStatus(TaskStatus status);

// 会被 `TaskQueue::tryStartNext()` 挑走的状态 —— 只有 Pending。
//
// Paused **不算**：暂停的任务要先 `resume()` 回到 Pending 才会被调度。
// 早先这里把 Paused 也算进来，和调度器的实际行为矛盾（见 .cpp 里的注释）。
[[nodiscard]] bool IsQueuedStatus(TaskStatus status);

// 落库值，等于 tg-ff 的 TaskStatus.name()。
[[nodiscard]] QString TaskStatusCode(TaskStatus status);

// 反解。未知值返回 std::nullopt。
[[nodiscard]] std::optional<TaskStatus> TaskStatusFromCode(const QString &code);

} // namespace Ff
