/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_board_widget.h"

#include "base/object_ptr.h"
#include "core/application.h"
#include "data/data_session.h"
#include "ff/ff_create_task_box.h"
#include "ff/ff_download_list_box.h"
#include "ff/ff_forward_list_box.h"
#include "ff/ff_send_list_box.h"
#include "ff/ff_settings_box.h"
#include "ff/ff_task_queue.h"
#include "ff/ff_task_queue_registry.h"
#include "ff/ff_task_type.h"
#include "lang/lang_keys.h"
#include "logs.h"
#include "main/main_session.h"
#include "mainwidget.h"
#include "ui/layers/generic_box.h"
#include "ui/painter.h"
#include "ui/qt_object_factory.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/widgets/scroll_area.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"
#include "styles/palette.h"
#include "styles/style_boxes.h"
#include "styles/style_info.h"
#include "styles/style_widgets.h"

#include <QtCore/QJsonObject>
#include <QtGui/QCursor>
#include <QtWidgets/QScrollBar>

#include <crl/crl_on_main.h>

#include <algorithm>
#include <cmath>

namespace Ff {
namespace {

constexpr auto kRowPadding = 16;
constexpr auto kRowTop = 12;
constexpr auto kNameGap = 2;
constexpr auto kBarGap = 8;
constexpr auto kBarHeight = 3;
constexpr auto kHeaderHeight = 44;

// 行高按真实字体行高算，不写死像素。
//
// 之前状态行固定 18px，而 `st::aboutLabel` 的行高是 19-20 —— 差那两像素
// 会把"已完成 · 下载 · 0 / 0"整行裁掉下半截，截图里那行字只剩上半部分。
[[nodiscard]] int NameLineHeight() {
	return st::defaultFlatLabel.style.font->height;
}

[[nodiscard]] int StatusLineHeight() {
	return st::aboutLabel.style.font->height;
}

// 表格一行：五个数据列共用同一行高，进度条贴在行底。
[[nodiscard]] int RowHeight() {
	return kRowTop
		+ std::max(NameLineHeight(), StatusLineHeight())
		+ kBarGap
		+ kBarHeight
		+ kRowPadding;
}

// ---- 表格列宽 ----------------------------------------------------------
//
// 五列：任务名称 / 类型 / 状态 / 进度 / 操作。
// 操作列固定宽：按钮文案会随状态变（开始/暂停/继续），但列宽必须稳定，
// 否则表头的竖线和每一行的按钮对不上。
constexpr auto kColumnGap = 12;
constexpr auto kActionsColumnWidth = 180;
constexpr auto kTableHeadHeight = 30;

struct TableColumns {
	int nameX = 0;
	int nameW = 0;
	int kindX = 0;
	int kindW = 0;
	int statusX = 0;
	int statusW = 0;
	int progressX = 0;
	int progressW = 0;
	int actionsX = 0;
	int actionsW = 0;
};

[[nodiscard]] TableColumns ComputeColumns(int width) {
	auto result = TableColumns();
	const auto usable = std::max(width - kRowPadding * 2, 0);
	const auto actions = std::min(
		kActionsColumnWidth,
		std::max(usable / 4, 120));
	const auto cells = std::max(usable - actions - kColumnGap * 4, 0);
	result.nameW = int(cells * 0.30);
	result.kindW = int(cells * 0.12);
	result.statusW = int(cells * 0.30);
	result.progressW = std::max(
		cells - result.nameW - result.kindW - result.statusW,
		0);

	auto x = kRowPadding;
	result.nameX = x; x += result.nameW + kColumnGap;
	result.kindX = x; x += result.kindW + kColumnGap;
	result.statusX = x; x += result.statusW + kColumnGap;
	result.progressX = x; x += result.progressW + kColumnGap;
	result.actionsX = x;
	result.actionsW = actions;
	return result;
}

// 返回箭头。`st::historyTopBarBack` 是 60x54 的顶栏按钮，塞进 44px 的
// header 会撑破，所以拷一份改尺寸；iconPosition 传负值让图标居中
// （IconButton::paintEvent 对负数走居中分支）。
[[nodiscard]] const style::IconButton &BackButtonStyle() {
	static const auto result = [] {
		auto st = st::historyTopBarBack;
		st.width = 34;
		st.height = 34;
		st.iconPosition = QPoint(-1, -1);
		st.rippleAreaPosition = QPoint(1, 1);
		st.rippleAreaSize = 32;
		return st;
	}();
	return result;
}

[[nodiscard]] QString StatusText(TaskStatus status) {
	switch (status) {
	case TaskStatus::Init: return tr::lng_ff_status_init(tr::now);
	case TaskStatus::Pending: return tr::lng_ff_status_pending(tr::now);
	case TaskStatus::Running: return tr::lng_ff_status_running(tr::now);
	case TaskStatus::Paused: return tr::lng_ff_status_paused(tr::now);
	case TaskStatus::Completed: return tr::lng_ff_status_completed(tr::now);
	case TaskStatus::Failed: return tr::lng_ff_status_failed(tr::now);
	case TaskStatus::Canceled: return tr::lng_ff_status_canceled(tr::now);
	}
	return QString();
}

// 任务大类。15 种 TaskType 一一列出来的话要 15 个 lang key，
// 而看板上用户只需要分清"这是在下载还是在转发"，四类足够。
[[nodiscard]] QString KindText(TaskType type) {
	if (IsForwardTask(type)) {
		return tr::lng_ff_kind_forward(tr::now);
	} else if (IsSendTask(type)) {
		return tr::lng_ff_kind_send(tr::now);
	} else if (IsDownloadTask(type)) {
		return tr::lng_ff_kind_download(tr::now);
	}
	return tr::lng_ff_kind_export(tr::now);
}

// 前向声明：RowText 要用它，但定义在下面（ProgressText 又依赖 FormatBytes）。
[[nodiscard]] QString ProgressText(
	const TaskProgress &progress,
	int skipped,
	int alreadyDone,
	const QString &alreadyLabel);

// 状态列：状态词 + 失败原因。类型有类型列、进度有进度列，不再全塞进一个
// label —— 那正是旧版"0 / 3 把失败原因顶掉"的根因。
[[nodiscard]] QString StatusCellText(
		TaskStatus status,
		const QString &remark) {
	auto result = StatusText(status);
	if (!remark.isEmpty()) {
		// 失败原因是引擎写出来的诊断信息（"上传停滞超过 2 分钟" /
		// "已达到源上限"），不进 lang.strings —— 要能跟着代码一起变。
		// 必须是中文短句：FlatLabel 超宽直接硬裁，不支持省略号。
		result += u" · "_q + remark;
	}
	return result;
}

[[nodiscard]] QString FormatBytes(qint64 value) {
	if (value >= qint64(1) << 30) {
		return u"%1 GB"_q.arg(value / double(qint64(1) << 30), 0, 'f', 2);
	} else if (value >= qint64(1) << 20) {
		return u"%1 MB"_q.arg(value / double(qint64(1) << 20), 0, 'f', 1);
	} else if (value >= qint64(1) << 10) {
		return u"%1 KB"_q.arg(value / double(qint64(1) << 10), 0, 'f', 0);
	}
	return u"%1 B"_q.arg(value);
}

[[nodiscard]] QString ProgressText(
		const TaskProgress &progress,
		int skipped,
		int alreadyDone,
		const QString &alreadyLabel) {
	// 什么都没有 = 这一轮压根没产生可计数的条目，返回空串让调用方整段省掉。
	if (progress.itemsTotal == 0
		&& progress.bytesTotal == 0
		&& skipped == 0
		&& alreadyDone == 0) {
		return QString();
	}
	const auto done = progress.itemsSuccess + progress.itemsFailed;
	auto result = u"%1 / %2"_q.arg(done).arg(progress.itemsTotal);
	if (progress.bytesTotal > 0) {
		result += u" · %1 / %2"_q.arg(
			FormatBytes(progress.bytesDone),
			FormatBytes(progress.bytesTotal));
	}
	// 失败数单独列出来：`done` 是"成功 + 失败"，不拆开的话
	// "3 / 3" 既可能是全成功也可能是全失败。
	if (progress.itemsFailed > 0) {
		result += u" · %1 %2"_q.arg(
			progress.itemsFailed
		).arg(tr::lng_ff_board_failed(tr::now));
	}
	if (alreadyDone > 0) {
		result += u" · %1 %2"_q.arg(alreadyDone).arg(alreadyLabel);
	}
	if (skipped > 0) {
		result += u" · %1 %2"_q.arg(
			skipped
		).arg(tr::lng_ff_board_skipped(tr::now));
	}
	return result;
}

// 表格表头：五列列名 + 竖线 + 底线，纯自绘。
//
// 为什么不用 lang key：这是 FF 扩展的内部表格，新增 key 会动
// lang_auto_keys.h，触发用户侧全量重编 1219 个 obj（构建一次个把小时）。
// 列名是固定标签，硬编码在这里，只重编本文件即可。
class TableHead final : public Ui::RpWidget {
public:
	explicit TableHead(QWidget *parent) : RpWidget(parent) {
	}

protected:
	int resizeGetHeight(int) override {
		return kTableHeadHeight;
	}

	void paintEvent(QPaintEvent *) override {
		auto p = QPainter(this);
		const auto columns = ComputeColumns(width());
		const auto font = st::aboutLabel.style.font;
		const auto textHeight = font->height;
		const auto top = (height() - textHeight) / 2;
		p.setFont(font);
		p.setPen(st::windowSubTextFg);
		const auto drawColumn = [&](int x, int w, const QString &text) {
			p.drawText(
				QRect(x, top, w, textHeight),
				Qt::AlignLeft | Qt::AlignVCenter,
				text);
		};
		drawColumn(columns.nameX, columns.nameW, u"任务名称"_q);
		drawColumn(columns.kindX, columns.kindW, u"类型"_q);
		drawColumn(columns.statusX, columns.statusW, u"状态"_q);
		drawColumn(columns.progressX, columns.progressW, u"进度"_q);
		drawColumn(columns.actionsX, columns.actionsW, u"操作"_q);

		// 竖线只画在列间，左右留白不画。
		p.setPen(st::shadowFg);
		const auto separators = std::vector<int>{
			columns.kindX - kColumnGap / 2,
			columns.statusX - kColumnGap / 2,
			columns.progressX - kColumnGap / 2,
			columns.actionsX - kColumnGap / 2,
		};
		for (const auto x : separators) {
			p.drawLine(x, 4, x, height() - 4);
		}
		p.drawLine(0, height() - 1, width(), height() - 1);
	}
};

// 空态提示：自绘居中。
//
// 以前用 FlatLabel + style::al_justify，在嵌套 ScrollArea 的 VerticalLayout
// 里仍被裁成"还没"两个字（FlatLabel 没重写 naturalWidth）。这里直接按
// widget 自身宽度画，不受布局系统的宽度计算影响。
class EmptyHint final : public Ui::RpWidget {
public:
	explicit EmptyHint(QWidget *parent) : RpWidget(parent) {
	}

protected:
	int resizeGetHeight(int) override {
		return 120;
	}

	void paintEvent(QPaintEvent *) override {
		auto p = QPainter(this);
		p.setFont(st::aboutLabel.style.font);
		p.setPen(st::windowSubTextFg);
		p.drawText(rect(), Qt::AlignCenter, tr::lng_ff_board_empty(tr::now));
	}
};

} // namespace

TaskRow::TaskRow(
	QWidget *parent,
	not_null<Window::SessionController*> controller,
	TaskQueue *queue,
	TaskRecord record)
: RpWidget(parent)
, _controller(controller)
, _queue(queue)
, _taskKey(record.taskKey)
, _displayName(record.name)
, _type(record.type)
, _status(record.status)
, _progress(record.progress)
, _hasDetails(IsDownloadTask(record.type)
	|| IsForwardTask(record.type)
	|| IsSendTask(record.type))
, _remark(record.remark)
, _name(this, record.name, st::defaultFlatLabel)
, _kind(this, KindText(record.type), st::aboutLabel)
, _statusLabel(
	this,
	StatusCellText(record.status, record.remark),
	st::aboutLabel)
, _progressText(
	this,
	ProgressText(
		record.progress,
		0,
		0,
		IsSendTask(record.type)
			? tr::lng_ff_board_already_sent(tr::now)
			: tr::lng_ff_board_already_done(tr::now)),
	st::aboutLabel)
, _details(this, tr::lng_ff_board_details(tr::now), st::defaultLinkButton)
, _edit(this, tr::lng_ff_board_edit(tr::now), st::defaultLinkButton)
, _action(this, QString(), st::defaultLinkButton)
, _remove(this, tr::lng_ff_board_remove(tr::now), st::defaultLinkButton) {
	_details->setVisible(_hasDetails);
	_details->setClickedCallback([=] {
		// 三种任务各读各的表，明细页也就分三个。
		if (IsForwardTask(_type)) {
			_controller->show(Box<ForwardListBox>(
				_controller,
				_taskKey,
				_displayName));
		} else if (IsSendTask(_type)) {
			_controller->show(Box<SendListBox>(
				_controller,
				_taskKey,
				_displayName));
		} else {
			_controller->show(Box<DownloadListBox>(
				_controller,
				_taskKey,
				_displayName));
		}
	});
	// ## 为什么这两个回调都要延后一拍
	//
	// `_queue->remove()` / `pause()` / `start()` 都会**同步** fire
	// `listChanges` / `runningChanges`，看板收到就 `rebuild()` —— 而
	// `rebuild()` 的第一件事是 `_rows->clear()`，把这个 TaskRow 自己删掉。
	// 于是回调返回后，`Ui::LinkButton` 的点击处理继续访问已销毁的 `this`，
	// 表现就是"点删除，软件直接闪退"。
	//
	// guard 用 `_controller` 而不是 `this`：TaskRow 会被 `rebuild()` 销毁，
	// 而 `_queue->stop()` 在 lambda **执行途中**就会触发 rebuild。用 this 当
	// guard 只能挡住"进 lambda 前已死"，挡不住"执行到一半被删"。
	// lambda 里只碰 `_queue` / `_taskKey` 这两份**值拷贝**，不碰 this 成员。
	const auto guard = _controller.get();

	// 编辑：打开创建框并预填原参数，保存走 `TaskQueue::update()`。
	// 运行中不给编辑 —— 改参数要停任务，而 `update()` 会拒接 Running，
	// 那样按钮就是"点了没反应"。
	_edit->setClickedCallback([=] {
		crl::on_main(guard, [=] {
			const auto record = _queue->find(_taskKey);
			if (!record) {
				return;
			}
			auto args = CreateTaskArgs(_controller);
			args.editingKey = record->taskKey;
			args.editingName = record->name;
			args.editingType = record->type;
			args.editingParams = record->params;

			// ## 发送任务用它自己的框
			//
			// 它的参数是 `chats` / `sendMode` / `textFile` / `fileDirectory` /
			// `sorted` / `ct` / `fileNameAsText` / `attachmentText`，和会话
			// 任务的 `chats` / `targetChats` 完全不是一套；拿 `CreateTaskBox`
			// 打开是空框，一保存就把整条发送任务变成一个空下载任务。
			if (record->type == TaskType::SendMedia) {
				_controller->show(Box(CreateSendTaskBox, std::move(args)));
				return;
			}

			// ## 其余不认识的类型一律拒
			//
			// 框保存时会按"选了几个源 + 有没有目标"重算类型
			// （`TaskTypeForCreate`）。话题任务、链接任务、自动任务拿进来，
			// 出来就成了普通会话下载 —— 用户只是点开看一眼，任务语义就被
			// 改掉了，而且 params 里那些框不认识的键（话题 id / 链接）
			// 会被当成"用户清空了"。
			if (!TaskTypeEditableInCreateBox(record->type)) {
				_controller->showToast(
					tr::lng_ff_board_edit_unsupported(tr::now));
				return;
			}
			_controller->show(Box(CreateTaskBox, std::move(args)));
		});
	});
	_action->setClickedCallback([=] {
		crl::on_main(guard, [queue = _queue, key = _taskKey] {
			const auto record = queue->find(key);
			if (!record) {
				return;
			}
			switch (record->status) {
			case TaskStatus::Running:
			case TaskStatus::Pending:
				queue->pause(key);
				break;
			case TaskStatus::Paused:
				queue->resume(key);
				break;
			default:
				queue->start(key);
				break;
			}
		});
	});
	_remove->setClickedCallback([=] {
		crl::on_main(guard, [queue = _queue, key = _taskKey] {
			const auto record = queue->find(key);
			if (!record) {
				return;
			}
			// 先停再删：Running 的任务直接 remove 会被状态机拒掉，
			// 那样按钮就变成"点了没反应"。
			if (record->status == TaskStatus::Running) {
				queue->stop();
			}
			queue->remove(key);
		});
	});

	refreshActionButton();
}

const QString &TaskRow::taskKey() const {
	return _taskKey;
}

void TaskRow::updateProgress(
		const TaskProgress &progress,
		int skipped,
		int alreadyDone) {
	_progress = progress;
	_skipped = skipped;
	_alreadyDone = alreadyDone;
	_progressText->setText(ProgressText(
		_progress,
		_skipped,
		_alreadyDone,
		IsSendTask(_type)
			? tr::lng_ff_board_already_sent(tr::now)
			: tr::lng_ff_board_already_done(tr::now)));
	update();
}

void TaskRow::updateStatus(TaskStatus status) {
	if (_status == status) {
		return;
	}
	_status = status;
	_statusLabel->setText(StatusCellText(_status, _remark));
	refreshActionButton();
	update();
}

void TaskRow::refreshActionButton() {
	switch (_status) {
	case TaskStatus::Running:
		_action->setText(tr::lng_ff_board_pause(tr::now));
		break;
	case TaskStatus::Pending:
		_action->setText(tr::lng_ff_board_pause(tr::now));
		break;
	case TaskStatus::Paused:
		_action->setText(tr::lng_ff_board_resume(tr::now));
		break;
	default:
		_action->setText(tr::lng_ff_board_start(tr::now));
		break;
	}

	// 运行中不给删：TaskQueue::remove() 会拒绝 Running，用户点了没反应
	// 比按钮不可见更糟。想删就先停。
	_remove->setVisible(_status != TaskStatus::Running);
	// 同理：运行中不能改参数，`update()` 会拒接 Running。
	_edit->setVisible(_status != TaskStatus::Running);

	// 文案变了宽度也变，重排一次。构造期间 width() 还是 0，别拿它去 resize。
	if (width() > 0) {
		resizeToWidth(width());
	}
}

int TaskRow::resizeGetHeight(int newWidth) {
	const auto columns = ComputeColumns(newWidth);
	const auto textHeight = std::max(NameLineHeight(), StatusLineHeight());
	const auto textTop = kRowTop;

	// 五个数据列：所有文字共用同一条基线，横向按列宽对齐。
	const auto labelY = [&](int lineHeight) {
		return textTop + (textHeight - lineHeight) / 2;
	};
	_name->setGeometry(
		columns.nameX,
		labelY(NameLineHeight()),
		columns.nameW,
		NameLineHeight());
	_kind->setGeometry(
		columns.kindX,
		labelY(StatusLineHeight()),
		columns.kindW,
		StatusLineHeight());
	_statusLabel->setGeometry(
		columns.statusX,
		labelY(StatusLineHeight()),
		columns.statusW,
		StatusLineHeight());
	_progressText->setGeometry(
		columns.progressX,
		labelY(StatusLineHeight()),
		columns.progressW,
		StatusLineHeight());

	// 操作列：按钮从左到右排，和表头的「操作」对齐。隐藏的按钮不占位。
	auto buttonX = columns.actionsX;
	const auto buttonY = textTop + std::max(
		0,
		(textHeight - std::max(_remove->height(), _action->height())) / 2);
	const auto place = [&](object_ptr<Ui::LinkButton> &button) {
		if (button->isHidden()) {
			return;
		}
		button->move(buttonX, buttonY);
		buttonX += button->width() + 10;
	};
	place(_details);
	place(_edit);
	place(_action);
	place(_remove);

	// 进度条收进「进度」列，不再横贯整行 —— 那样会压到相邻列的文字。
	_barRect = QRect(
		columns.progressX,
		textTop + textHeight + kBarGap,
		columns.progressW,
		kBarHeight);

	return RowHeight();
}

void TaskRow::enterEventHook(QEnterEvent *e) {
	_hover = true;
	update();
}

void TaskRow::leaveEventHook(QEvent *e) {
	_hover = false;
	update();
}

void TaskRow::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	if (_hover) {
		// 悬停给一点反馈：不然整行是"死的"，用户不知道能不能点。
		p.fillRect(rect(), st::windowBgOver);
	}

	// 列分隔线，和表头的竖线对齐 —— 这样五列在视觉上是贯通的表格。
	const auto columns = ComputeColumns(width());
	p.setPen(st::shadowFg);
	const auto separators = std::vector<int>{
		columns.kindX - kColumnGap / 2,
		columns.statusX - kColumnGap / 2,
		columns.progressX - kColumnGap / 2,
		columns.actionsX - kColumnGap / 2,
	};
	for (const auto x : separators) {
		p.drawLine(x, 0, x, height());
	}

	p.fillRect(
		QRect(0, height() - 1, width(), 1),
		st::shadowFg);
	paintBar(p);
}

void TaskRow::paintBar(QPainter &p) {
	if (_barRect.isEmpty()) {
		return;
	}
	// 圆角细条：底色比分隔线更淡，填充用链接色。
	// 用 PainterHighQualityEnabler 否则 3px 高的圆角会明显锯齿。
	auto hq = PainterHighQualityEnabler(p);
	const auto radius = kBarHeight / 2.;
	p.setPen(Qt::NoPen);
	p.setBrush(st::shadowFg);
	p.drawRoundedRect(_barRect, radius, radius);

	auto ratio = 0.;
	const auto itemsDone = _progress.itemsSuccess + _progress.itemsFailed;
	if (_progress.bytesTotal > 0) {
		ratio = double(_progress.bytesDone) / _progress.bytesTotal;
	} else if (_progress.itemsTotal > 0) {
		ratio = double(itemsDone) / _progress.itemsTotal;
	}
	ratio = std::clamp(ratio, 0., 1.);
	if (ratio <= 0.) {
		return;
	}
	auto filled = _barRect;
	filled.setWidth(std::max(
		int(std::round(_barRect.width() * ratio)),
		kBarHeight));
	p.setBrush(st::defaultLinkButton.color);
	p.drawRoundedRect(filled, radius, radius);
}

BoardWidget::BoardWidget(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: RpWidget(parent)
, _controller(controller)
, _queue(QueueFor(&controller->session()))
, _back(this, BackButtonStyle())
, _title(this, tr::lng_ff_board_title(), st::defaultFlatLabel)
, _settings(this, tr::lng_ff_settings_link(tr::now), st::defaultLinkButton)
, _create(this, tr::lng_ff_board_create(tr::now), st::defaultLinkButton)
, _scroll(this) {
	auto rows = object_ptr<Ui::VerticalLayout>(_scroll.data());
	_rows = rows.data();
	_scroll->setOwnedWidget(std::move(rows));

	// 行宽必须跟着滚动区走。
	//
	// 之前只在 resizeEvent 里设 `_scroll` 的 geometry，`_rows` 一直是它自己的
	// 自然宽度 —— 于是每行的按钮贴在"内容宽度"右边，而不是窗口右边，
	// 看着像所有东西都挤在左侧一小块里。
	_scroll->widthValue(
	) | rpl::on_next([=] {
		syncRowsWidth();
	}, _lifetime);

	// 任务台是独立 section，会盖住原来的对话页。没有这个按钮用户就出不去了。
	// showBackFromStack() 在栈空时会退回会话列表，正好是"返回"该有的语义。
	_back->setClickedCallback([=] {
		_controller->content()->showBackFromStack(Window::SectionShow());
	});

	_create->setClickedCallback([=] {
		showCreateMenu();
	});

	// 设置放在「新建任务」左边：标题行右边只有这一处能挂常驻入口，
	// 放菜单里的话用户永远找不到（"源上限在哪改"是会反复问的问题）。
	_settings->setClickedCallback([=] {
		_controller->show(Box(SettingsBox, _controller));
	});

	_queue->listChanges()
		| rpl::on_next([=] {
			rebuild();
		}, _lifetime);
	_queue->progressChanges()
		| rpl::on_next([=](const TaskQueue::ProgressUpdate &update) {
			handleProgress(
				update.taskKey,
				update.progress,
				update.counters.skipped,
				update.counters.alreadyDone);
		}, _lifetime);
	_queue->finished()
		| rpl::on_next([=](const TaskQueue::FinishUpdate &update) {
			rebuild();
		}, _lifetime);
	_queue->runningChanges()
		| rpl::on_next([=](const QString &) {
			rebuild();
		}, _lifetime);

	rebuild();
}

BoardWidget::~BoardWidget() = default;

void BoardWidget::resizeEvent(QResizeEvent *e) {
	const auto padding = 16;
	const auto top = padding + 12;

	// 返回图标和标题同一行：按钮垂直居中于 header，
	// 标题的 geometry 高度就是 header 高度，靠 FlatLabel 自己垂直居中。
	// 尺寸写常量而不是 _back->height()：构造期控件可能还没被 resize 过。
	constexpr auto kBackSize = 34;
	_back->moveToLeft(padding, padding + (kHeaderHeight - kBackSize) / 2);

	// 右边两个链接：设置 在 新建任务 左边，中间留 16px。
	// 两个都用 moveToRight，先放右边的那个，再按它的宽度算左边那个。
	_create->moveToRight(padding, top, width());
	_settings->moveToRight(padding + _create->width() + 16, top, width());

	const auto titleLeft = padding + _back->width() + 6;
	const auto titleRight = padding
		+ _create->width()
		+ _settings->width()
		+ 16
		+ 12;
	// 标题垂直居中。
	//
	// `st::defaultFlatLabel` 的 `align` 是 `align(left)` —— **只有水平左对齐，
	// 没有 vcenter**（`lib_ui/ui/widgets/widgets.style:668`）。所以给一个比
	// 文字高的矩形时，文字会贴在矩形**顶部**，而不是居中。之前直接把高度
	// 设成 `kHeaderHeight`(44)，标题就比返回图标高了约 10px
	// （2026-11-28 截图实测：文字中心 y=42、箭头中心 y=52）。
	//
	// 修法不依赖对齐语义：先按宽度让 label 自己算出行高，再把矩形**居中**
	// 到 header 中线。矩形高度 == 文字高度时，文字位置就等于矩形位置，
	// 无论 `align` 是否带 vcenter 结果都一样。
	const auto titleWidth = std::max(width() - titleLeft - titleRight, 40);
	_title->resizeToWidth(titleWidth);
	_title->moveToLeft(
		titleLeft,
		padding + std::max((kHeaderHeight - _title->height()) / 2, 0));

	const auto scrollTop = padding + kHeaderHeight;
	_scroll->setGeometry(
		0,
		scrollTop,
		width(),
		std::max(height() - scrollTop, 0));

	// geometry 刚改完，这一拍宽度才是最终值 —— 订阅 `widthValue()` 不一定
	// 赶得上（首帧它还是 0），这里补一次。
	syncRowsWidth();

	// section 首次 show 时 `_scroll` 的布局可能是异步的，这一拍宽度仍可能
	// 还没稳定。下一拍再兜一次，确保表头/每行按最终宽度重算列宽。
	crl::on_main(this, [=] { syncRowsWidth(); });
}

void BoardWidget::syncRowsWidth() {
	if (!_rows) {
		return;
	}
	// ## 用 `_scroll->width()`，不要用 `viewport()->width()`
	//
	// `QAbstractScrollArea` 的 viewport geometry 是它自己在 resizeEvent /
	// showEvent 里才设置的。任务台是独立 section，首次布局时 `_scroll` 还没
	// show，这一刻 `viewport()->width()` 读到的是 **0**；而
	// `_scroll->setGeometry(...)` 是同步改 `width()` 的，所以
	// `_scroll->width()` 已经是最终值。
	//
	// 之前用 viewport 宽度 ⇒ `width > 0` 永远不成立 ⇒ `_rows` 一直是构造时的
	// 0 宽 ⇒ 表格所有列塌在左侧十几像素（截图就是这个）。
	//
	// 滚动条策略是 AlwaysOff、frame 是 NoFrame，`_scroll->width()` 就等于
	// 内容可用宽度，不用再扣滚动条。再和 BoardWidget 自身宽度取 max 兜底。
	const auto width = std::max(_scroll->width(), this->width());
	if (width > 0) {
		_rows->resizeToWidth(width);
	}

	// 诊断：宽度变化时记一笔。表格再塌缩的话，从 log.txt 直接能看到
	// `_rows` 实际拿到的宽度，不用再猜。
	static auto lastWidth = -1;
	if (width != lastWidth) {
		lastWidth = width;
		const auto viewport = _scroll->viewport();
		LOG(QStringLiteral("FF board: rows width=%1 scroll=%2 viewport=%3")
			.arg(width)
			.arg(_scroll->width())
			.arg(viewport ? viewport->width() : -1));
	}
}

void BoardWidget::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	p.fillRect(rect(), st::windowBg);
}

void BoardWidget::rebuild() {
	// ## 重建要把滚动位置还回去
	//
	// 任务运行时每完成一个就 fire 一次 `finished` / `listChanges`，
	// 而这里的第一件事是 `_rows->clear()` 全量重建 —— 滚动位置跟着归零。
	// 用户滚到中间看第 30 条，随便哪个任务一完成就被弹回开头，
	// 只能重新往下滚。
	//
	// 延后一拍再恢复：`_rows->add()` 之后布局高度是异步刷新的，
	// 立刻 `scrollToY` 会撞上"内容还没变高、滚动条最大值还是旧的"。
	const auto scrollTop = _scroll->scrollTop();
	const auto restoreScroll = [=](int top) {
		if (top > 0) {
			crl::on_main(this, [=] { _scroll->scrollToY(top); });
		}
	};

	// 先清指针表再 clear()：clear() 会删掉行控件，
	// 留着旧指针去 updateProgress 就是 use-after-free。
	_rowWidgets.clear();
	_rows->clear();

	const auto &tasks = _queue->list();
	if (tasks.empty()) {
		// 空态：自绘居中的「暂无任务」。以前用 FlatLabel + al_justify，
		// 在嵌套 ScrollArea 的 VerticalLayout 里仍被裁成"还没"两个字
		// （FlatLabel 没重写 naturalWidth），所以改成按自身宽度直接画。
		//
		// **必须 style::al_justify**：VerticalLayout::resizeGetHeight() 只对
		// justify 的行调 resizeToWidth()，其余走 resizeToNaturalWidth() ——
		// 自定义 RpWidget 没有 naturalWidth，宽度会塌成很小的值（截图里
		// 表格挤在左边十几像素就是这么来的）。
		_rows->add(object_ptr<EmptyHint>(_rows), style::al_justify);
		// add 之后新行还没被 resize 过，补一次把宽度撑到 viewport。
		syncRowsWidth();
		return;
	}

	// 表头只在有任务时出现：空态只有一句居中的提示，不需要列标题。
	// 同样必须 al_justify，否则表头宽度塌掉、列宽算成一团。
	_rows->add(object_ptr<TableHead>(_rows), style::al_justify);

	for (const auto &record : tasks) {
		auto row = object_ptr<TaskRow>(
			_rows,
			_controller,
			_queue,
			record);
		_rowWidgets.push_back(row.data());
		// TaskRow 内部按 width() 算五列，必须 justify 撑满可用宽度。
		_rows->add(std::move(row), style::al_justify);
	}

	// 新 add 的 justify 行还没被 resize —— add 触发的 childHeightUpdated
	// 只重排位置、不给子控件设宽。这里补一次，确保表头/每行都按 viewport
	// 宽度算出正确列宽（否则又会挤在左侧）。
	syncRowsWidth();
	restoreScroll(scrollTop);
}

void BoardWidget::showCreateMenu() {
	// 三项都叫"批量"：它们本来就是"扫一批消息 / 发一批文件"，
	// 叫"新建 XX 任务"会让人以为是一次性操作。
	//
	// 「收藏夹任务」按用户要求去掉 —— 入口没了，但 `TaskType::BookmarkDownload`
	// / `BookmarkForward` 和 `CreateTaskArgs::bookmark` 都留着：导回原版的
	// 任务要靠它们认类型，删掉会让那些任务编辑一次就降级成普通会话任务。
	const auto menu = Ui::CreateChild<Ui::PopupMenu>(this);
	menu->addAction(
		tr::lng_ff_create_title(tr::now),
		crl::guard(this, [=] { createTask(); }));
	menu->addAction(
		tr::lng_ff_create_forward_title(tr::now),
		crl::guard(this, [=] { createForwardTask(); }));
	menu->addAction(
		tr::lng_ff_create_send_title(tr::now),
		crl::guard(this, [=] { createSendTask(); }));
	menu->popup(QCursor::pos());
}

void BoardWidget::createTask() {
	auto args = CreateTaskArgs(_controller);
	args.created = [=](const QString &taskKey) {
		_queue->enqueue(taskKey);
	};
	_controller->show(Box(CreateTaskBox, std::move(args)));
}

void BoardWidget::createForwardTask() {
	// 和下载共用同一个框、同一套筛选条件 —— 区别只在"转发目标必填"。
	// 不强制的话用户从"批量转发"点进去、忘了选目标，会建出一条
	// 什么都没转的下载任务，而菜单上写的是转发。
	auto args = CreateTaskArgs(_controller);
	args.forwardByDefault = true;
	args.created = [=](const QString &taskKey) {
		_queue->enqueue(taskKey);
	};
	_controller->show(Box(CreateTaskBox, std::move(args)));
}

void BoardWidget::createSendTask() {
	auto args = CreateTaskArgs(_controller);
	args.created = [=](const QString &taskKey) {
		_queue->enqueue(taskKey);
	};
	_controller->show(Box(CreateSendTaskBox, std::move(args)));
}

void BoardWidget::handleProgress(
		const QString &taskKey,
		const TaskProgress &progress,
		int skipped,
		int alreadyDone) {
	for (const auto row : _rowWidgets) {
		if (row->taskKey() == taskKey) {
			row->updateProgress(progress, skipped, alreadyDone);
			return;
		}
	}
}

} // namespace Ff
