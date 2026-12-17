/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_section.h"

#include "ff/ff_board_widget.h"
#include "window/window_session_controller.h"

namespace Ff {

SectionWidget::SectionWidget(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Window::SectionWidget(parent, controller)
, _board(this, controller) {
	_board->show();
}

SectionWidget::~SectionWidget() = default;

Dialogs::RowDescriptor SectionWidget::activeChat() const {
	return {};
}

bool SectionWidget::showInternal(
		not_null<Window::SectionMemento*> memento,
		const Window::SectionShow &params) {
	// 只有"再打开一个任务台"才算"已经在显示"。
	//
	// 这里曾经无条件 return true，后果很严重：MainWidget::showSection 一看
	// showInternal 返回 true 就直接早退（mainwidget.cpp:1884），于是设置页、
	// 我的资料、以及所有走 showSection 的入口全部点不动 —— 任务台成了
	// 一堵墙。判据必须是"类型对不对"，不是"我在不在"。
	return sameTypeAs(memento);
}

bool SectionWidget::sameTypeAs(not_null<Window::SectionMemento*> memento) {
	return dynamic_cast<SectionMemento*>(memento.get()) != nullptr;
}

std::shared_ptr<Window::SectionMemento> SectionWidget::createMemento() {
	return std::make_shared<SectionMemento>();
}

bool SectionWidget::floatPlayerHandleWheelEvent(QEvent *e) {
	return false;
}

QRect SectionWidget::floatPlayerAvailableRect() {
	return mapToGlobal(rect());
}

void SectionWidget::resizeEvent(QResizeEvent *e) {
	Window::SectionWidget::resizeEvent(e);
	_board->setGeometry(rect());
}

void SectionWidget::paintEvent(QPaintEvent *e) {
	Window::SectionWidget::paintEvent(e);
}

object_ptr<Window::SectionWidget> SectionMemento::createWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		Window::Column column,
		const QRect &geometry) {
	if (column == Window::Column::Third) {
		return nullptr;
	}
	auto result = object_ptr<SectionWidget>(parent, controller);
	result->setGeometry(geometry);
	return result;
}

} // namespace Ff
