/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "ui/layers/box_content.h"

#include <QtCore/QString>

namespace Window {
class SessionController;
} // namespace Window

namespace Ui {
class LinkButton;
class VerticalLayout;
} // namespace Ui

namespace Ff {

// 发送任务的明细页。和 DownloadListBox / ForwardListBox 并列。
//
// 读的是 `ff_task_send_his`：一行 = 一组（文案 + 文件清单）× 一个目标。
// 这张表除了给人看，还是**重跑去重的依据** —— 发送链路没有源消息 id，
// 只能按"发什么"判重（见 TaskSinkSend::sendNext）。
class SendListBox final : public Ui::BoxContent {
public:
	SendListBox(
		QWidget*,
		not_null<Window::SessionController*> controller,
		QString taskKey,
		QString taskName);

protected:
	void prepare() override;

private:
	void fillRows();
	void refresh();
	void confirmClean();
	void cleanNow();

	const not_null<Window::SessionController*> _controller;
	const QString _taskKey;
	const QString _taskName;

	Ui::VerticalLayout *_inner = nullptr;

	// 「只看失败」。
	bool _onlyFailed = false;

	// 分页游标 = 已画出的最后一行（最老那行）的 `rowId`。
	// 0 = 还没画过，从最新一行开始。切筛选 / 清空记录时归零。
	qint64 _cursor = 0;

	// 第一页画过没有。只用来决定要不要再插一次筛选复选框。
	bool _filled = false;

	// 末尾的「显示更多」。到底之后要摘掉。
	Ui::LinkButton *_more = nullptr;

	// `refresh()` 的代数：延后执行的追加要能作废。
	int _generation = 0;

};

} // namespace Ff
