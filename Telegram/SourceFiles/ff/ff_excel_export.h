/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "ff/ff_task_filter.h"

#include <QtCore/QString>

class History;

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {
namespace Excel {

// 把会话正文导出成 .xlsx（三列：发送者 / 发送时间 / 内容）。
//
// ## 对应原版
// tg-ff 的这条链**不走任务引擎**：`ExportApi.startExportExcelText` 自己
// 建会话、分页取消息、拼行、写盘（`export/ExcelTextExporter`）。
// 所以这里也不是 `TaskSink`，是一个独立的短生命周期对象。
//
// ## 和任务引擎共用的东西
// 翻历史用 `TaskSource` —— 它已经处理了合并会话（`migrateFrom`）、
// 游标、看门狗、页间停顿这些坑，重写一份只会重踩一遍。
// 筛选也直接复用 `TaskFilter`（原版的 `MessageRowFilter` 就是它的
// 消息级那一半：关键词 / 时间窗 / 成员）。
//
// ## 行内容（照抄原版 `ExcelTextExporter::row`）
//   - 发送者：`MessageView::senderName`，空则 "未知"；
//   - 发送时间：**UTC** `yyyy-MM-dd HH:mm:ss`（原版 `DateFormatUtils.formatUTC`，
//     不是本地时区 —— 这里别"顺手改成友好时区"）；
//   - 内容：正文纯文本 trim，**空则整行丢弃**。
//
// ## 同一时刻只跑一个
// 原版 `ExportApi.excel` 是进程级单例。第二个导出直接拒接（返回 false），
// 而不是排队 —— 导出是用户主动触发的一次性动作，排队只会让他等两次。
//
// ## 单例必须跟着会话死
// `Current` 是**进程级**的，不会跟 `Main::Session` 一起销毁，而 `History`
// 会。所以导出开始时把自己挂到 `session->lifetime()` 上，会话析构时
// 走一个"不回调 `onDone`"的收尾（此时 controller 可能也在销毁路上）。
// 详见 `ff_excel_export.cpp` 的 `abandon()`。
struct Request {
	not_null<History*> history;

	// 输出路径（含 .xlsx）。
	QString target;

	// 行级筛选。默认构造 = 全放行。
	TaskFilter filter;

	// 已写行数（不含表头）。原版每 50 行报一次，这里同样。
	Fn<void(int rows)> onProgress;

	// 结束回调，**一定会调一次**（成功 / 取消 / 出错）。
	// ok=false 时 error 给原因。
	Fn<void(bool ok, int rows, const QString &error)> onDone;
};

// 启动。返回 false = 已经有导出在跑，或参数不成立。
[[nodiscard]] bool Start(Request request);

// 取消当前导出（结果仍然走 onDone(ok=false)）。
void Cancel();

[[nodiscard]] bool Running();

// 菜单入口：先弹「导出范围」→ 选保存路径 → 起导出 → 进度 / 结果 toast。
//
// ## 为什么要先弹范围框
// 原版 `startExportExcelText` 收 startTime / endTime / contentKeywords /
// excludeKeywords，而 C++ 这边以前直接进文件选择框，等于把这四个筛选
// 条件整个丢掉 —— 用户想导"某个时间段"只能先导全量再自己删。
//
// ## 留空 = 整会话
// 四个输入框全空时构造出的 `TaskFilter` 是"全放行"，行为和加框之前
// 完全一致。所以这个改动对"我就想导全部"的人是无感的。
//
// 放在这里而不是另开一个 UI 文件，是因为它只服务这一条链；
// 和 `MessageExport::ShowDocx` 同样的定位。
void ShowExportExcel(
	not_null<Window::SessionController*> controller,
	not_null<History*> history);

} // namespace Excel
} // namespace Ff
