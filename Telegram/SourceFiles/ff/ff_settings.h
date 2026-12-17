/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ff/ff_task_type.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace Ff {

// 任务引擎的可调参数。
//
// ## 为什么需要它
// 原版有四个 SharedPreferences 设置项：`setting_k_taskDownloadSourceMaxSize`、
// `setting_k_taskForwardSourceMaxSize`、`setting_k_taskParallel` 等。tdesktop 侧
// 第一版把上限写死在 `TaskRunner::MaxSourceSize()` 里（下载 30000 / 转发 20000），
// 并发写死在 `TaskRunner::Options::maxParallel = 3` —— 用户改不了。
//
// 后果是真实的：一次 30000 条的上限在几十万条的老群里等于"下不完"，
// 用户唯一的办法是关掉任务重来；而并发 3 条在某些网络上又太保守。
//
// ## 存储位置
// 每个账号一份：`<账号 basePath>/ff/settings.json`，和 `tasks.db` 同目录。
// 不用全局 `cWorkingDir()` —— 和任务库踩过的坑同一个理由：多账号会互相覆盖。
//
// ## 为什么是 JSON 而不是塞进 tasks.db
// 这层要保持 QtCore-only（可以被 `build-ff-smoke.py` 单独链成 exe 验），
// 而 `TaskStore` 拉着 sqlite amalgamation。为一个三字段的结构体把
// sqlite 依赖带进来不划算，一份几百字节的 JSON 也不会成为瓶颈
// —— 它只在打开设置页 / 启动任务队列时读写一次。
struct TaskSettings {
	// 单个任务最多扫多少条消息（跨会话累计）。原版默认 30000。
	int downloadMaxSource = 30000;

	// 转发任务的上限。原版默认 20000 —— 转发一条要占一份服务端配额，
	// 比下载更容易触发限流，所以默认比下载低。
	int forwardMaxSource = 20000;

	// 同时进行的下载/转发条数。原版默认 3。
	int maxParallel = 3;

	// 队列高水位：排队中的条目到这么多，翻页器就停下来等。
	//
	// 这是**背压**，不是并发数。没有它的话翻页器会把几万条消息一口气
	// 塞进内存，文件还没开始下，内存先炸。
	//
	// 普通用户不用动。被限流的人调小一点，让"扫描"更早让位给"下载"，
	// 请求更分散。
	int queueHighWater = 200;

	// 队列低水位：排到这么少才继续翻页。
	//
	// **必须严格小于 `queueHighWater`** —— 两者相等或颠倒的话，
	// `hungry()` 会在 `wantsMore()` 已经允许继续的时候还是 false，
	// 表现是"暂停之后再也没恢复"，任务卡死在那儿不动。
	int queueLowWater = 50;

	// 页间停顿（毫秒）。每翻完一页等这么久再订下一页，
	// `TaskSource` 内部还会在这个值上加随机抖动。
	//
	// 0 = 不停顿（最快，也最容易被服务端限流）。
	int pageDelay = 20;

	// 按任务类型取上限。发送任务不翻历史，走不到这里（给个下载的值兜底）。
	[[nodiscard]] int maxSource(TaskType type) const;
};

// 夹取范围。原版没有下界检查，用户输 0 就等于"一条都不扫"，
// 表现成"任务跑完了但什么都没下"，很难排查。这里收口成常量，
// UI 和解析两边共用同一套。
inline constexpr auto kMinSourceSize = 100;
inline constexpr auto kMaxSourceSize = 100000;
inline constexpr auto kMinParallel = 1;
inline constexpr auto kMaxParallel = 10;

inline constexpr auto kMinHighWater = 20;
inline constexpr auto kMaxHighWater = 2000;
inline constexpr auto kMinLowWater = 5;

// 页间停顿的上界。原版没有这一项；给个 2 秒的上界是为了让
// "手滑多打了个 0" 变成 2 秒而不是 20 秒。
inline constexpr auto kMaxPageDelay = 2000;

[[nodiscard]] TaskSettings ClampTaskSettings(TaskSettings settings);

// 从 JSON 解析。缺键 / 类型不对一律取默认值，越界夹取 ——
// 不要因为一个字段坏了就把整份设置丢掉。
[[nodiscard]] TaskSettings ParseTaskSettings(const QJsonObject &json);
[[nodiscard]] QJsonObject TaskSettingsToJson(const TaskSettings &settings);

// 读 / 写 `<dir>/settings.json`。读失败返回默认值（文件不存在是正常情况），
// 写失败返回 false 但调用方可以忽略 —— 设置丢了下次再设。
[[nodiscard]] TaskSettings LoadTaskSettings(const QString &path);
[[nodiscard]] bool SaveTaskSettings(
	const QString &path,
	const TaskSettings &settings);

} // namespace Ff
