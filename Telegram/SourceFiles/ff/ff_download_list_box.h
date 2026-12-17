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

// 某个任务的下载明细列表。
//
// ## 为什么派生 BoxContent 而不是往 GenericBox 里 addRow
// 和 ChooseChatBox 同一个理由：明细最多 500 条，必须滚动，而滚动入口
// `setInnerWidget()` 是 BoxContent 的 protected，`GenericBox::addRow` 又
// 不收 `Ui::ScrollArea`（它不是 RpWidget，是 RpWidgetBase<QScrollArea>）。
//
// ## 数据从哪来
// `TaskStore::listDownloads(taskKey, limit)` —— 读的是 ff_task_download_his 表，
// 不是内存里的运行状态。所以任务跑完之后关掉重开，明细照样在。
class DownloadListBox final : public Ui::BoxContent {
public:
	DownloadListBox(
		QWidget*,
		not_null<Window::SessionController*> controller,
		QString taskKey,
		QString taskName);
	~DownloadListBox();

protected:
	void prepare() override;

private:
	void fillRows();
	void refresh();
	void confirmClean();
	void cleanNow();
	[[nodiscard]] QString SaveFolderOf() const;

	const not_null<Window::SessionController*> _controller;
	const QString _taskKey;
	const QString _taskName;

	// 任务参数里的保存目录。空 = 任务没配目录（按钮不显示）。
	QString _saveFolder;

	// 首次填充 + 追加行用。BoxContent 没有 rebuild，切筛选 / 清空记录之后
	// 只能自己把行清掉再填一遍。
	Ui::VerticalLayout *_inner = nullptr;

	// 「只看失败」。切换时重建整页（见 fillRows 里的注释）。
	bool _onlyFailed = false;

	// 分页游标 = 已画出的最后一行（最老那行）的 `rowId`。
	// 0 = 还没画过，从最新一行开始。切筛选 / 清空记录时归零。
	qint64 _cursor = 0;

	// 第一页画过没有。只用来决定要不要再插一次筛选复选框。
	bool _filled = false;

	// 末尾的「显示更多」。到底之后要摘掉，所以得留着指针。
	Ui::LinkButton *_more = nullptr;

	// `refresh()` 的代数。点「显示更多」要延后一拍执行（可能删掉自己），
	// 期间若被 refresh 重置，延后那次必须丢弃，否则会重复追加。
	int _generation = 0;

};

} // namespace Ff
