/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_chat_picker.h"

#include "base/object_ptr.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "dialogs/dialogs_indexed_list.h"
#include "dialogs/dialogs_main_list.h"
#include "dialogs/dialogs_row.h"
#include "history/history.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/painter.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/scroll_area.h"
#include "ui/wrap/vertical_layout.h"
#include "styles/style_basic.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <rpl/producer.h>
#include <rpl/range.h>

#include <QtGui/QGuiApplication>
#include <QtGui/QScreen>

#include <algorithm>

namespace Ff {
namespace {

// 一次最多列这么多条。会话上千条时全铺进 popup 没有意义 ——
// 有搜索框，用户不会靠翻列表找。
constexpr auto kChatLimit = 400;

constexpr auto kPadding = 8;
constexpr auto kSearchHeight = 36;
constexpr auto kMaxListHeight = 300;
constexpr auto kMinWidth = 260;
constexpr auto kFilterDelay = 150;

[[nodiscard]] bool Contains(
		const std::vector<not_null<PeerData*>> &list,
		not_null<PeerData*> peer) {
	return std::find(list.begin(), list.end(), peer) != list.end();
}

// 下拉里的每一行。默认 SettingsButton 是 44px，对下拉来说太高了，
// 一屏放不下几行。
[[nodiscard]] const style::SettingsButton &PickerRowStyle() {
	static const auto result = [] {
		auto st = st::defaultSettingsButton;
		st.height = 34;
		return st;
	}();
	return result;
}

} // namespace

ChatPickerPopup::ChatPickerPopup(
	QWidget *parent,
	not_null<Main::Session*> session,
	Mode mode,
	std::vector<not_null<PeerData*>> preselected,
	Fn<void(std::vector<not_null<PeerData*>>)> chosen)
: RpWidget(parent)
, _session(session)
, _mode(mode)
, _chosen(std::move(chosen))
, _search(
	this,
	st::defaultInputField,
	tr::lng_ff_create_search_chat(),
	QString())
, _scroll(this)
, _filterTimer([=] {
	rebuildList();
})
, _selected(std::move(preselected)) {
	auto layout = object_ptr<Ui::VerticalLayout>(_scroll.data());
	_list = layout.data();
	_scroll->setOwnedWidget(std::move(layout));

	// 照 Ui::PopupMenu 的做法：独立 popup 窗口，才能盖在 box 的可滚动内容
	// 之上而不被视口裁掉，点外部也会自动收起。
	//
	// 不带 Qt::BypassWindowManagerHint：PopupMenu 用它是因为菜单不需要键盘焦点，
	// 而这里要往搜索框里打字，得让系统正常把焦点交给这个窗口。
	setWindowFlags(Qt::WindowFlags(Qt::FramelessWindowHint)
		| Qt::Popup
		| Qt::NoDropShadowWindowHint);
	setAttribute(Qt::WA_NoSystemBackground, true);
	hide();

	_search->changes(
	) | rpl::on_next([=] {
		// 只重启定时器，不直接重建。
		_filterTimer.callOnce(kFilterDelay);
	}, lifetime());

	rebuildList();
}

ChatPickerPopup::~ChatPickerPopup() = default;

void ChatPickerPopup::popupAt(not_null<QWidget*> anchor) {
	// 先把宽度和**高度**都定下来，再算上下方位。
	//
	// `resizeToWidth` 在同一尺寸下会直接返回（`newSize != size()` 才 resize），
	// 所以第二次点开这个下拉、而列表内容变了（搜索词不同）时高度会停在
	// 旧值上 —— 面板要么高出一截、要么把最后几行裁掉。这里自己调一遍
	// `resizeGetHeight` 把高度算准，再无条件 resize。
	const auto targetWidth = std::max(anchor->width(), kMinWidth);
	const auto margins = getMargins();
	QWidget::resize(
		targetWidth + margins.left() + margins.right(),
		resizeGetHeight(targetWidth) + margins.top() + margins.bottom());

	const auto below = anchor->mapToGlobal(QPoint(0, anchor->height() + 2));
	const auto above = anchor->mapToGlobal(QPoint(0, -height() - 2));
	auto position = below;
	if (const auto screen = QGuiApplication::screenAt(below)) {
		const auto available = screen->availableGeometry();
		// 下方放不下就翻到上方，别让面板掉到屏幕外面。
		if (below.y() + height() > available.bottom()) {
			position = above;
		}
	}

	move(position);
	show();
	raise();
	activateWindow();
	// 焦点给搜索框是在 `show()` 之后 —— 窗口还没显示时 `setFocus()` 会被
	// 平台窗口的激活流程覆盖掉，表现为"弹出来但打不了字"。
	_search->setFocus();
	_shownOnce = true;
}

int ChatPickerPopup::resizeGetHeight(int newWidth) {
	const auto innerWidth = std::max(newWidth - kPadding * 2, 40);

	_search->setGeometry(kPadding, kPadding, innerWidth, kSearchHeight);

	// 先让 layout 按宽度排好，才能拿到它的真实高度。
	_list->resizeToWidth(innerWidth);
	const auto listHeight = std::clamp(
		_list->height(),
		0,
		kMaxListHeight);

	const auto listTop = kPadding + kSearchHeight + 6;
	_scroll->setGeometry(kPadding, listTop, innerWidth, listHeight);

	// 多选没有「创建」按钮了：勾选当场生效，点外面收起。
	return listTop + listHeight + kPadding;
}

void ChatPickerPopup::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);
	p.setRenderHint(QPainter::Antialiasing);

	auto pen = QPen(st::shadowFg);
	pen.setWidth(1);
	p.setPen(pen);
	p.setBrush(st::boxBg);
	p.drawRoundedRect(
		QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
		st::boxRadius,
		st::boxRadius);
}

void ChatPickerPopup::hideEvent(QHideEvent *e) {
	RpWidget::hideEvent(e);

	// 收起即销毁：这个 popup 只服务一次选择，留着只会占内存。
	// _shownOnce 挡住构造期那次 hide()。
	if (_shownOnce) {
		deleteLater();
	}
}

void ChatPickerPopup::rebuildList() {
	_list->clear();

	const auto query = _search->getLastText().trimmed();

	// 单选 + "不转发"：只有没在搜索时给这一行，否则搜"群"的时候
	// 顶上一直挂一条无关的"不转发"很碍事。
	if (_mode == Mode::SingleWithNone && query.isEmpty()) {
		const auto button = _list->add(object_ptr<Ui::SettingsButton>(
			_list,
			rpl::single(tr::lng_ff_create_forward_none(tr::now)),
			PickerRowStyle()));
		button->setClickedCallback([=] {
			_selected.clear();
			submit();
		});
	}

	auto count = 0;
	for (const auto &row : _session->data().chatsList()->indexed()->all()) {
		if (count++ >= kChatLimit) {
			break;
		}
		const auto history = row->history();
		if (!history) {
			continue;
		}
		const auto peer = history->peer;
		if (!query.isEmpty()
			&& !peer->name().contains(query, Qt::CaseInsensitive)) {
			continue;
		}

		if (_mode == Mode::Multi) {
			// 多选：Checkbox 自己管勾选状态，点一下切换、不收起。
			const auto check = _list->add(object_ptr<Ui::Checkbox>(
				_list,
				peer->name(),
				Contains(_selected, peer),
				st::defaultCheckbox),
				style::margins(10, 5, 10, 5));
			check->checkedChanges(
			) | rpl::on_next([=](bool checked) {
				toggle(peer, checked);
			}, check->lifetime());
		} else {
			const auto button = _list->add(object_ptr<Ui::SettingsButton>(
				_list,
				rpl::single(peer->name()),
				PickerRowStyle()));
			button->setClickedCallback([=] {
				_selected = { peer };
				submit();
			});
		}
	}

	// 列表内容变了高度也变，重排一次。
	if (width() > 0) {
		resizeToWidth(width());
	}
}

void ChatPickerPopup::toggle(not_null<PeerData*> peer, bool checked) {
	const auto it = std::find(_selected.begin(), _selected.end(), peer);
	if (checked) {
		if (it == _selected.end()) {
			_selected.push_back(peer);
		}
	} else if (it != _selected.end()) {
		_selected.erase(it);
	}

	// 勾一下就立刻同步给外层输入框，**不用等"创建"**。
	//
	// 之前只在 submit() 里回调，所以用户勾完复选框、输入框还是"选择会话"，
	// 看起来像"点了没反应，必须点创建才算选中"。多选本来就该边勾边看得见。
	//
	// 这里故意**不 hide()**：多选要能连着勾好几个。外层回调只做
	// setValue + 条件填名字，不会反过来关掉这个 popup。
	if (const auto chosen = _chosen) {
		chosen(_selected);
	}
}

void ChatPickerPopup::submit() {
	// 先收起再回调：回调里可能会开新框，甚至销毁这个 popup。
	// hide() 会走 hideEvent → deleteLater()，所以回调里不能再碰成员。
	const auto chosen = _chosen;
	const auto result = _selected;
	hide();
	if (chosen) {
		chosen(result);
	}
}

} // namespace Ff
