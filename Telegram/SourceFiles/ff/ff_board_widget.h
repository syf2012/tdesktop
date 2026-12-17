/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/object_ptr.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_status.h"
#include "ui/rp_widget.h"

#include <rpl/lifetime.h>

#include <vector>

namespace Ui {
class FlatLabel;
class IconButton;
class LinkButton;
class ScrollArea;
class VerticalLayout;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {

class TaskQueue;

// 看板里的一行：任务名 + 状态 + 进度条 + 两个动作按钮。
//
// 自绘只做两件事（分隔线 + 进度条），文字和按钮都是真控件 ——
// 这样不用碰 Text::String 的排版，也不用担心 DPI 缩放。
class TaskRow final : public Ui::RpWidget {
public:
	TaskRow(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		TaskQueue *queue,
		TaskRecord record);

	[[nodiscard]] const QString &taskKey() const;

	void updateProgress(
		const TaskProgress &progress,
		int skipped,
		int alreadyDone);
	void updateStatus(TaskStatus status);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void enterEventHook(QEnterEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	void refreshActionButton();
	void paintBar(QPainter &p);

	const not_null<Window::SessionController*> _controller;
	TaskQueue *_queue = nullptr;

	QString _taskKey;
	QString _displayName;
	TaskType _type = TaskType::ChatDownload;
	TaskStatus _status = TaskStatus::Init;
	TaskProgress _progress;
	int _skipped = 0;
	int _alreadyDone = 0;

	// 鼠标悬停。整行是"死的"时候用户不知道能不能点，加个底色反馈。
	bool _hover = false;

	// 任务级失败原因（`TaskRecord::remark`）。空 = 没有可说的。
	QString _remark;

	// 下载 / 转发 / 发送三种任务各有明细表（`ff_task_download_his` /
	// `ff_task_forward_his` / `ff_task_send_his`）。导出没有 —— 它不走任务引擎。
	bool _hasDetails = true;

	object_ptr<Ui::FlatLabel> _name;
	// 表格的五个数据列：任务名 / 类型 / 状态（含失败原因）/ 进度计数。
	// 第五列"操作"是下面那四个 LinkButton，不占 FlatLabel。
	object_ptr<Ui::FlatLabel> _kind;
	object_ptr<Ui::FlatLabel> _statusLabel;
	object_ptr<Ui::FlatLabel> _progressText;
	object_ptr<Ui::LinkButton> _details;
	object_ptr<Ui::LinkButton> _edit;
	object_ptr<Ui::LinkButton> _action;
	object_ptr<Ui::LinkButton> _remove;

	QRect _barRect;

};

// 任务看板：标题栏 + 任务列表。
//
// 它不持有 TaskQueue —— 队列挂在 session 上（ff_task_queue_registry.h），
// 因为 section 会被反复打开关闭，而"正在跑的任务"必须活过视图。
class BoardWidget final : public Ui::RpWidget {
public:
	BoardWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller);
	~BoardWidget();

protected:
	void resizeEvent(QResizeEvent *e) override;
	void paintEvent(QPaintEvent *e) override;

private:
	void rebuild();
	// 把行宽同步成滚动区**可视宽度**。
	//
	// 不能自己减滚动条宽度：`width() - verticalScrollBar()->width()` 算出来
	// 比实际可用宽度小一截，截图里行内容右边空出 80+ px，而标题栏的文字
	// 一直排到窗口边 —— 两行宽度对不上。
	void syncRowsWidth();
	// 右上角「新建任务」弹一个小菜单：下载 / 转发，或发送。
	// 不用两个并排的链接 —— 标题行宽度是算出来的，塞两个会挤掉标题。
	void showCreateMenu();
	void createTask();
	void createSendTask();
	void createForwardTask();
	void handleProgress(
		const QString &taskKey,
		const TaskProgress &progress,
		int skipped,
		int alreadyDone);

	const not_null<Window::SessionController*> _controller;
	TaskQueue *_queue = nullptr;
	rpl::lifetime _lifetime;

	object_ptr<Ui::IconButton> _back;
	object_ptr<Ui::FlatLabel> _title;
	object_ptr<Ui::LinkButton> _settings;
	object_ptr<Ui::LinkButton> _create;
	object_ptr<Ui::ScrollArea> _scroll;
	Ui::VerticalLayout *_rows = nullptr;

	std::vector<TaskRow*> _rowWidgets;

};

} // namespace Ff
