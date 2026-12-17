/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "ff/ff_settings.h"

namespace Main {
class Session;
} // namespace Main

namespace Ff {

class TaskQueue;
class TaskStore;

// 每个 session 一份 TaskStore + TaskQueue，进程内共享。
//
// ## 为什么不挂在 SessionController 或 SectionWidget 上
// 看板 section 会被反复打开、关闭、切换账号 —— 而"正在跑的任务"必须活过
// 视图。挂在视图上会导致关掉看板就中断下载，这显然不对。
//
// 挂在 Main::Session 上是对的位置（一个账号一份数据、一份队列），但给
// Main::Session 加子系统要改它的头文件和 CMake，侵入面比收益大。所以用
// 一张以 Session 指针为键的表，并在 Session 的 destroyed 信号上清理。
//
// ## 数据库位置
// `tdata/<账号>/ff/tasks.db`（`Storage::Account::basePath()` + "ff"）。
// 必须按账号分目录：全局目录会让多账号共用同一份库，A 的任务出现在
// B 的任务台上，点开始直接拒接。
[[nodiscard]] TaskQueue *QueueFor(not_null<Main::Session*> session);

// 同上的 TaskStore。一般只有看板需要它来读明细，平时用 QueueFor 就够。
[[nodiscard]] TaskStore *StoreFor(not_null<Main::Session*> session);

// 设置页读当前值。第一次调用时从 `<账号>/ff/settings.json` 读进来。
[[nodiscard]] TaskSettings SettingsFor(not_null<Main::Session*> session);

// 设置页保存。写盘 + 同步进队列（`TaskQueue::setSettings`）。
// 返回 false = 写盘失败（磁盘满 / 目录只读），此时内存里仍然生效 ——
// 本次运行能跑，重启后会退回旧值。
[[nodiscard]] bool SaveSettings(
	not_null<Main::Session*> session,
	const TaskSettings &settings);

} // namespace Ff
