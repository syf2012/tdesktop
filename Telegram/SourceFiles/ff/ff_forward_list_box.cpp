/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_forward_list_box.h"

#include "base/object_ptr.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "ff/ff_task_queue_registry.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_store.h"
#include "ff/ff_ui.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/boxes/confirm_box.h"
#include "ui/painter.h"
#include "ui/rp_widget.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"
#include "styles/style_basic.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <QtCore/QDateTime>
#include <QtCore/QStringList>

#include <crl/crl_on_main.h>
#include <rpl/producer.h>

#include <vector>

namespace Ff {
namespace {

// 一页多少行。和 DownloadListBox 保持一致。
constexpr auto kPageSize = 500;

// 行内上下留白，左右边距由布局的 boxRowPadding 提供。
constexpr auto kRowTop = 9;
constexpr auto kRowBottom = 9;

[[nodiscard]] QString StatusText(ForwardStatus status) {
	switch (status) {
	case ForwardStatus::Pending: return tr::lng_ff_details_pending(tr::now);
	case ForwardStatus::Forwarding:
		return tr::lng_ff_details_forwarding(tr::now);
	case ForwardStatus::Success: return tr::lng_ff_details_success(tr::now);
	case ForwardStatus::Failed: return tr::lng_ff_details_failed(tr::now);
	}
	return QString();
}

[[nodiscard]] QString TargetName(
		not_null<Main::Session*> session,
		qint64 targetChatId) {
	if (!targetChatId) {
		return QString();
	}
	const auto peer = session->data().peerLoaded(
		PeerId(uint64(targetChatId)));
	return peer ? peer->name() : QString::number(targetChatId);
}

[[nodiscard]] QString MetaText(
		not_null<Main::Session*> session,
		const ForwardHistoryEntry &entry) {
	auto parts = QStringList();
	parts.push_back(StatusText(entry.status));

	const auto target = TargetName(session, entry.targetChatId);
	if (!target.isEmpty()) {
		// 箭头表示"转发到这里"。没有加 lang key —— 一个箭头比一句话省事，
		// 也少一次全量重编。
		parts.push_back(u"→ "_q + target);
	}
	if (entry.createdAt > 0) {
		parts.push_back(QDateTime::fromMSecsSinceEpoch(entry.createdAt)
			.toString(u"yyyy-MM-dd HH:mm"_q));
	}
	return parts.join(u" · "_q);
}

// 一条转发明细：消息 id + 元信息两行。
//
// 没存消息正文（转发链路不读文本，存了也是白占库），所以主行只能给
// "#12345" —— 用户拿它对着会话里的消息 id 定位。
class ForwardRow final : public Ui::RpWidget {
public:
	ForwardRow(
		QWidget *parent,
		not_null<Main::Session*> session,
		const ForwardHistoryEntry &entry)
	: RpWidget(parent)
	, _name(
		this,
		u"#%1"_q.arg(entry.messageId),
		st::defaultFlatLabel)
	, _meta(this, MetaText(session, entry), st::aboutLabel)
	, _remark(entry.remark.isEmpty()
		? object_ptr<Ui::FlatLabel>(nullptr)
		: object_ptr<Ui::FlatLabel>(this, entry.remark, st::aboutLabel)) {
		_name->setSelectable(true);
		if (_remark) {
			// 失败原因单独一行红色：它和"消息 id / 目标会话"不是一类信息。
			_remark->setTextColorOverride(st::attentionButtonFg->c);
		}
	}

protected:
	int resizeGetHeight(int newWidth) override {
		// 高度按字体行高算：写死 20 / 18 会把字的下半截裁掉。
		const auto nameHeight = st::defaultFlatLabel.style.font->height;
		const auto metaHeight = st::aboutLabel.style.font->height;
		auto top = kRowTop;
		_name->setGeometry(0, top, newWidth, nameHeight);
		top += nameHeight + 2;
		_meta->setGeometry(0, top, newWidth, metaHeight);
		top += metaHeight;
		if (_remark) {
			top += 2;
			_remark->setGeometry(0, top, newWidth, metaHeight);
			top += metaHeight;
		}
		return top + kRowBottom;
	}

	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		p.fillRect(QRect(0, height() - 1, width(), 1), st::shadowFg);
	}

private:
	object_ptr<Ui::FlatLabel> _name;
	object_ptr<Ui::FlatLabel> _meta;
	object_ptr<Ui::FlatLabel> _remark;

};

} // namespace

ForwardListBox::ForwardListBox(
	QWidget*,
	not_null<Window::SessionController*> controller,
	QString taskKey,
	QString taskName)
: BoxContent()
, _controller(controller)
, _taskKey(std::move(taskKey))
, _taskName(std::move(taskName))
{
}

void ForwardListBox::prepare() {
	setTitle(_taskName.isEmpty()
		? tr::lng_ff_forward_details_title(tr::now)
		: (_taskName + u" · "_q + tr::lng_ff_forward_details_title(tr::now)));

	// 同下载明细页：不显式定尺寸的话宽度跟着默认值走，目标会话名 +
	// 状态 + 时间挤在一行里。见 ff/ff_ui.h。
	setDimensions(Ff::BoxWidth, st::boxMaxListHeight);

	auto layout = object_ptr<Ui::VerticalLayout>(this);
	_inner = layout.data();
	fillRows();

	setInnerWidget(std::move(layout), st::boxScroll);
	addButton(tr::lng_ff_details_clean(), [=] { confirmClean(); });
	addButton(tr::lng_close(), [=] { closeBox(); });
}

void ForwardListBox::fillRows() {
	const auto session = &_controller->session();
	auto entries = std::vector<ForwardHistoryEntry>();
	if (const auto store = StoreFor(session)) {
		entries = store->listForwards(
			_taskKey,
			kPageSize,
			_onlyFailed ? int(ForwardStatus::Failed) : -1,
			_cursor);
	}

	if (!_filled) {
		_filled = true;
		// 筛选开关放在列表最上面，不放按钮行：它是"看什么"的控制。
		const auto onlyFailed = _inner->add(
			object_ptr<Ui::Checkbox>(
				_inner,
				tr::lng_ff_details_only_failed(),
				_onlyFailed),
			st::boxRowPadding);
		onlyFailed->checkedChanges() | rpl::on_next([=](bool checked) {
			_onlyFailed = checked;
			// 直接 refresh 会把正在执行回调的这个复选框删掉 —— 推到下一拍。
			crl::on_main(crl::guard(this, [=] { refresh(); }));
		}, onlyFailed->lifetime());

		if (entries.empty()) {
			_inner->add(
				object_ptr<Ui::FlatLabel>(
					_inner,
					_onlyFailed
						? tr::lng_ff_details_no_failed()
						: tr::lng_ff_details_empty(),
					st::aboutLabel),
				st::boxRowPadding);
			return;
		}
	}

	// 追加这一页：**游标保证每页都是新行**，返回多少追加多少。
	//
	// 旧写法是 `LIMIT 500 → 1000` 反复查再"只画新的一半"，任务还在跑的时候
	// 新行插在头部、窗口整体下移，第二页前半段就是第一页画过的 —— 会看到
	// 重复行。追加不动前面的控件，滚动位置天然不变。
	//
	// 新行插在「显示更多」之前，让按钮始终留在末尾。
	auto index = _more ? (_inner->count() - 1) : _inner->count();
	for (const auto &entry : entries) {
		_inner->insert(
			index++,
			object_ptr<ForwardRow>(_inner, session, entry),
			st::boxRowPadding);
	}
	if (!entries.empty()) {
		_cursor = entries.back().rowId;
	}

	// 取满一页 = 后面很可能还有；到底了就把入口撤掉，别留个点了没反应的链接。
	if (entries.size() < size_t(kPageSize)) {
		// `VerticalLayout::removeChild()` 是 private，但布局在 `insertChild()`
		// 里给每个子控件挂过 `lifetime` → `removeChild(weak)`，直接 delete
		// 就会自动从 `_rows` 里摘掉。
		if (_more) {
			const auto more = _more;
			_more = nullptr;
			delete more;
		}
	} else if (!_more) {
		_more = _inner->add(
			object_ptr<Ui::LinkButton>(
				_inner,
				tr::lng_ff_details_more(tr::now)),
			st::boxRowPadding);
		_more->setClickedCallback([=] {
			// 这一拍里 `fillRows()` 可能把 `_more` 自己删掉（正好到底了），
			// 同步调用等于在回调栈上 delete this —— 推到下一拍。
			const auto generation = _generation;
			crl::on_main(crl::guard(this, [=] {
				if (_generation == generation) {
					fillRows();
				}
			}));
		});
	}
}

void ForwardListBox::refresh() {
	if (!_inner) {
		return;
	}
	// 切筛选 / 清空记录之后从头看：页大小回到一页，已画行数清零。
	// `_more` 会被 `clear()` 一起销毁，所以先丢指针。
	++_generation;
	_cursor = 0;
	_filled = false;
	_more = nullptr;
	_inner->clear();
	fillRows();
}

void ForwardListBox::confirmClean() {
	// 这张表是"已转过"的判据：清空之后重跑这个任务会把所有消息再转一遍。
	_controller->show(Ui::MakeConfirmBox({
		.text = tr::lng_ff_details_clean_confirm(),
		.confirmed = [=] { cleanNow(); },
	}));
}

void ForwardListBox::cleanNow() {
	const auto store = StoreFor(&_controller->session());
	if (!store) {
		return;
	}
	if (store->deleteDetails(_taskKey, TaskType::ChatForward)) {
		refresh();
		_controller->showToast(tr::lng_ff_details_cleaned(tr::now));
	} else {
		_controller->showToast(tr::lng_ff_details_clean_failed(tr::now));
	}
}

} // namespace Ff
