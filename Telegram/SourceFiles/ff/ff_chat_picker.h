/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/object_ptr.h"
#include "base/timer.h"
#include "ui/rp_widget.h"

#include <QtCore/QString>

#include <vector>

class PeerData;

namespace Ui {
class InputField;
class ScrollArea;
class VerticalLayout;
} // namespace Ui

namespace Main {
class Session;
} // namespace Main

namespace Ff {

// 会话下拉面板：点一下展开，顶部带搜索框，点一行选中后收起。
//
// ## 为什么是独立 popup 而不是 InnerDropdown
// `Ui::InnerDropdown` 是**普通子控件**，会被父级裁剪。创建框的内容放在
// `Ui::ScrollArea` 里（GenericBox 的行是可滚动的），子控件形式的下拉一展开
// 就被视口切掉，滚动时位置还会错。所以这里照 `Ui::PopupMenu` 的做法
// 自己开一个 `Qt::Popup` 窗口 —— 它天然盖在所有内容之上，点外部自动收起。
//
// ## 为什么不直接用 Ui::PopupMenu / Ui::Menu
// 两者都只支持"一行文本 + 回调"的菜单项，没有搜索行。会话可能几百条，
// 没有搜索等于让用户自己翻。
//
// ## 为什么不用 Ui::ComboBox
// v7.4.2 里没有这个类（lib_ui 和 SourceFiles 都搜不到）。
//
// ## 单选 / 多选
// 源会话和转发目标都要能一次勾多个（tg-ff 的 `chats` 和 `targetChats` 都是数组），
// 用 Multi。多选模式下每行是 Checkbox，**点一下立刻生效**（外层输入框当场更新），
// 面板不收起 —— 可以连着勾好几个，点外面就收起来。
//
// 以前多选底下还挂了个「创建」按钮，勾选完得再点它才提交。既然勾一下就同步了，
// 这个按钮纯属多一步，已去掉（用户原话："现在点击复选框能直接选择了，
// 这个按钮就不需要了"）。
//
// `SingleWithNone` 是给"可清空的单选"留的（首行是「不转发」），当前没有
// 调用点 —— 转发目标改多选之后，"一个都不勾"就等于不转发。
class ChatPickerPopup final : public Ui::RpWidget {
public:
	enum class Mode {
		Single,
		SingleWithNone, // 首行是"不转发"，回调收到空 vector
		Multi,
	};

	ChatPickerPopup(
		QWidget *parent,
		not_null<Main::Session*> session,
		Mode mode,
		std::vector<not_null<PeerData*>> preselected,
		Fn<void(std::vector<not_null<PeerData*>>)> chosen);
	~ChatPickerPopup();

	// 贴着 anchor 的下沿展开。下方放不下就往上翻。
	void popupAt(not_null<QWidget*> anchor);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void hideEvent(QHideEvent *e) override;

private:
	void rebuildList();
	void toggle(not_null<PeerData*> peer, bool checked);
	void submit();

	const not_null<Main::Session*> _session;
	const Mode _mode;
	Fn<void(std::vector<not_null<PeerData*>>)> _chosen;

	object_ptr<Ui::InputField> _search;
	object_ptr<Ui::ScrollArea> _scroll;

	// 裸指针：VerticalLayout 由 ScrollArea 持有，这里只是免去每次 data()。
	Ui::VerticalLayout *_list = nullptr;

	// 输入一个字符就重建一次列表的话，几百个 Checkbox 的重建会打断打字。
	// 攒 150ms 再重建。
	base::Timer _filterTimer;

	std::vector<not_null<PeerData*>> _selected;

	bool _shownOnce = false;

};

} // namespace Ff
