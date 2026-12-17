/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <array>
#include <optional>

namespace Ff {

// 15 种任务类型，与 tg-ff 的 TaskType 一一对应。
//
// 落库/传输一律用 Code()（大写蛇形），不要用枚举序号：序号会随插入位置漂移，
// 而 Code() 是历史数据的唯一标识。
enum class TaskType {
	ChatDownload,
	TopicDownload,
	RepliesDownload,
	BookmarkDownload,
	BatchDownload,
	LinkDownload,
	AutoDownload,

	ChatForward,
	TopicForward,
	RepliesForward,
	BookmarkForward,
	ForwardHistory,
	AutoForward,

	SendMedia,
	ExportExcel,
};

// 三个谓词互斥且完备：每条 TaskType 恰好命中其中一个，
// 只有 ExportExcel 一个都不命中（它不走任务引擎，直接同步导出）。
//
// 分派明细表的逻辑全挂在这三个函数上，所以它们必须与 tg-ff 的
// TaskType.isDownload() / isForward() / isSend() 保持逐条一致。
[[nodiscard]] bool IsDownloadTask(TaskType type);
[[nodiscard]] bool IsForwardTask(TaskType type);
[[nodiscard]] bool IsSendTask(TaskType type);

// 落库值，等于 tg-ff 的 TaskType.name()。
[[nodiscard]] QString TaskTypeCode(TaskType type);

// 反解。未知值返回 std::nullopt，不要退回某个默认类型 ——
// 那会把一条读不懂的老数据当成"单对话下载"跑起来。
[[nodiscard]] std::optional<TaskType> TaskTypeFromCode(const QString &code);

// 明细表名。ExportExcel 没有明细表，返回空串。
[[nodiscard]] QString TaskHistoryTable(TaskType type);

// 创建框里"选了什么就写什么类型"的判定。
//
// 抽成纯函数是为了能离线测：这段判定原来埋在 `ff_create_task_box.cpp`
// 的保存回调里，只能靠真机点一遍才能确认，而它决定的是落库的
// `ff_task.task_type`（历史数据的唯一标识），写错了没法事后补。
//
// 参数用一个结构体而不是一串 bool：维度有四个（收藏夹 / 目标 /
// 源数量 / 话题），位置参数写起来是 `type(false, true, 1, false)`，
// 错一个顺序编译器不吭声，但落库的类型就变了。
struct CreateShape {
	bool bookmark = false;
	bool hasTarget = false;
	int sourceCount = 0;
	bool hasTopic = false;
};

// 映射：
//   收藏夹 + 无目标        → BOOKMARK_DOWNLOAD
//   收藏夹 + 有目标        → BOOKMARK_FORWARD
//   话题 + 有目标          → TOPIC_FORWARD（"单个话题转发"）
//   话题 + 无目标          → TOPIC_DOWNLOAD（"单个话题下载"）
//   多源 + 有目标          → FORWARD_HISTORY（原版中文标签"批量转发"）
//   单源 + 有目标          → CHAT_FORWARD（"单个对话转发"）
//   多源 + 无目标          → BATCH_DOWNLOAD（"批量下载"）
//   单源 + 无目标          → CHAT_DOWNLOAD（"单个对话下载"）
//
// 收藏夹优先于话题：收藏夹没有"话题"这个概念，两个同时为真是调用方的
// bug，按收藏夹处理比产生一个奇怪的组合类型好。
//
// 注意这里和原版前端不完全一致：原版是"一个入口一个固定类型"
// （看板「新建转发任务」面板固定写 FORWARD_HISTORY，不管选几个源），
// 而我们的创建框一个框顶了原版"单会话 / 批量 / 话题 / 链接"多个入口，
// 所以按源数量和有没有话题分流。属于刻意偏离：每个类型都能被创建、
// 都有明细表、runner 都能跑，语义也更准确。
[[nodiscard]] TaskType TaskTypeForCreate(const CreateShape &shape);

// 这个类型能不能用「创建/编辑任务」框（`CreateTaskBox`）编辑。
//
// 框里有"会话 + 目标 + 筛选 + 命名"，外加两个由入口带进来的参数
// （`CreateTaskArgs::threadId` / `onlyMessageId`），所以会话级、话题级
// 和链接任务共九种类型都能被它如实表达。其余类型各自缺一件东西：
//
//   REPLIES_*     引擎已通（`params.repliesRootId` + `messages.getReplies`），
//                 框也能带这个键，但编辑入口暂时不开放 —— 那条链路还没真机跑过，
//                 先只让"右键帖子 → 建任务"这一个入口产出它。
//   AUTO_*        缺监听规则（源是"以后新来的消息"，不是历史）
//   SEND_MEDIA    走的是 `CreateSendTaskBox`，参数结构完全不同
//   EXPORT_EXCEL  不走任务引擎
//
// 为什么要这个判断：框会按"选了几个源 + 有没有目标 + 有没有话题"重算类型
// （`TaskTypeForCreate`），拿一个链接任务进去、出来就成了整会话下载 ——
// 用户只是点开看一眼，任务的语义就被悄悄改掉了。原版前端遇到这种情况
// 直接提示"暂不支持编辑此类型的任务"，这里照做。
[[nodiscard]] bool TaskTypeEditableInCreateBox(TaskType type);

[[nodiscard]] const std::array<TaskType, 15> &AllTaskTypes();

} // namespace Ff
