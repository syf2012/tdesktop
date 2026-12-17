/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/object_ptr.h"
#include "window/section_memento.h"
#include "window/section_widget.h"

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {

class BoardWidget;

// 任务台 section。
//
// 内容全部在 BoardWidget 里，这一层只负责"接进 tdesktop 的 section 机制"：
// 尺寸、背景、memento 往返。这样以后想把看板塞进 Layer（窄窗口）时，
// 换的是 memento 的 createLayer，而不是重写界面。
class SectionWidget final : public Window::SectionWidget {
public:
	SectionWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller);
	~SectionWidget();

	Dialogs::RowDescriptor activeChat() const override;

	bool hasTopBarShadow() const override {
		return true;
	}

	bool showInternal(
		not_null<Window::SectionMemento*> memento,
		const Window::SectionShow &params) override;
	bool sameTypeAs(not_null<Window::SectionMemento*> memento) override;
	std::shared_ptr<Window::SectionMemento> createMemento() override;

	// Float player interface. AbstractSectionWidget 继承自
	// Media::Player::FloatSectionDelegate，这两个是纯虚 —— 不实现就还是抽象类。
	// 任务台不播视频，所以只提供位置、不接管滚轮。
	bool floatPlayerHandleWheelEvent(QEvent *e) override;
	QRect floatPlayerAvailableRect() override;

protected:
	void resizeEvent(QResizeEvent *e) override;
	void paintEvent(QPaintEvent *e) override;

private:
	object_ptr<BoardWidget> _board;

};

class SectionMemento final : public Window::SectionMemento {
public:
	object_ptr<Window::SectionWidget> createWidget(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		Window::Column column,
		const QRect &geometry) override;

};

} // namespace Ff
