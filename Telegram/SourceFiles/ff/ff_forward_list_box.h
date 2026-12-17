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

// 转发任务的明细页。
//
// 和 DownloadListBox 并列而不是合成一个：两边读不同的表、行内容也不一样
// （下载有文件名/大小/路径，转发有消息 id/目标会话），强行合并要写一堆
// 类型分支，不如各写一份。
class ForwardListBox final : public Ui::BoxContent {
public:
	ForwardListBox(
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
