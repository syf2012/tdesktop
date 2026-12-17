/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_download_list_box.h"

#include "base/object_ptr.h"
#include "core/file_utilities.h"
#include "ff/ff_message_view.h"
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
#include <QtCore/QFileInfo>
#include <QtCore/QStringList>

#include <crl/crl_on_main.h>
#include <rpl/producer.h>

#include <vector>

namespace Ff {
namespace {

// 一页多少行。原版明细接口默认也是这个量级（`DEFAULT_PAGE_SIZE`）。
constexpr auto kPageSize = 500;

// 行内上下留白。左右边距由布局的 `st::boxRowPadding` 提供 ——
// 行内再加一份会让文件名缩进到标题右侧之外。
constexpr auto kRowTop = 9;
constexpr auto kRowBottom = 9;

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

[[nodiscard]] QString TypeText(const QString &type) {
	if (type == MediaType::Photo()) {
		return tr::lng_ff_type_photo(tr::now);
	} else if (type == MediaType::Video()) {
		return tr::lng_ff_type_video(tr::now);
	} else if (type == MediaType::Audio()) {
		return tr::lng_ff_type_audio(tr::now);
	} else if (type == MediaType::Animation()) {
		return tr::lng_ff_type_animation(tr::now);
	} else if (type == MediaType::Document()) {
		return tr::lng_ff_type_document(tr::now);
	}
	return type;
}

[[nodiscard]] QString StatusText(DownloadStatus status) {
	switch (status) {
	case DownloadStatus::Pending: return tr::lng_ff_details_pending(tr::now);
	case DownloadStatus::Downloading:
		return tr::lng_ff_details_downloading(tr::now);
	case DownloadStatus::Success: return tr::lng_ff_details_success(tr::now);
	case DownloadStatus::Failed: return tr::lng_ff_details_failed(tr::now);
	}
	return QString();
}

[[nodiscard]] QString FileNameOf(const DownloadHistoryEntry &entry) {
	const auto name = QFileInfo(entry.filePath).fileName();
	return name.isEmpty()
		? (u"#%1"_q.arg(entry.messageId))
		: name;
}

[[nodiscard]] QString MetaText(const DownloadHistoryEntry &entry) {
	auto parts = QStringList();
	if (!entry.fileType.isEmpty()) {
		parts.push_back(TypeText(entry.fileType));
	}
	if (entry.fileSize > 0) {
		parts.push_back(FormatBytes(entry.fileSize));
	}
	parts.push_back(StatusText(entry.status));
	if (entry.createdAt > 0) {
		// createdAt 现在存的是 wall clock 毫秒（第二期改的）。
		// 第一期存的是 crl::now()，那种值跨进程没有意义，显示成 1970 是预期的。
		parts.push_back(QDateTime::fromMSecsSinceEpoch(entry.createdAt)
			.toString(u"yyyy-MM-dd HH:mm"_q));
	}
	return parts.join(u" · "_q);
}

// 一条明细：文件名 / 元信息 / 失败原因，最多三行。
//
// 以前是写死 20px + 18px 的两行，而 `st::defaultFlatLabel` 的行高是 22、
// `st::aboutLabel` 是 19 —— 每行都少几像素，文字下半截被裁掉。现在高度
// 全按字体行高算，remark 单独占一行（原来是拼在元信息里，长文件名一挤
// 就什么都看不见了）。
class DownloadRow final : public Ui::RpWidget {
public:
	DownloadRow(QWidget *parent, const DownloadHistoryEntry &entry)
	: RpWidget(parent)
	, _name(this, FileNameOf(entry), st::defaultFlatLabel)
	, _meta(this, MetaText(entry), st::aboutLabel)
	, _remark(entry.remark.isEmpty()
		? object_ptr<Ui::FlatLabel>(nullptr)
		: object_ptr<Ui::FlatLabel>(this, entry.remark, st::aboutLabel)) {
		_name->setSelectable(true);
		if (_remark) {
			// 失败原因单独一行、红色：它和"类型 / 大小"不是一类信息，
			// 混在同一行里用户扫不到。
			_remark->setTextColorOverride(st::attentionButtonFg->c);
		}
	}

protected:
	int resizeGetHeight(int newWidth) override {
		const auto nameHeight = st::defaultFlatLabel.style.font->height;
		const auto metaHeight = st::aboutLabel.style.font->height;
		const auto width = std::max(newWidth, 0);

		auto top = kRowTop;
		_name->setGeometry(0, top, width, nameHeight);
		top += nameHeight + 2;
		_meta->setGeometry(0, top, width, metaHeight);
		top += metaHeight;
		if (_remark) {
			top += 2;
			_remark->setGeometry(0, top, width, metaHeight);
			top += metaHeight;
		}
		return top + kRowBottom;
	}

	void paintEvent(QPaintEvent *e) override {
		auto p = QPainter(this);
		p.fillRect(
			QRect(0, height() - 1, width(), 1),
			st::shadowFg);
	}

private:
	object_ptr<Ui::FlatLabel> _name;
	object_ptr<Ui::FlatLabel> _meta;
	object_ptr<Ui::FlatLabel> _remark;

};

} // namespace

DownloadListBox::DownloadListBox(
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

DownloadListBox::~DownloadListBox() = default;

void DownloadListBox::prepare() {
	setTitle(_taskName.isEmpty()
		? tr::lng_ff_details_title(tr::now)
		: (_taskName + u" · "_q + tr::lng_ff_details_title(tr::now)));

	// 明细一行是"文件名 + 类型 · 大小 · 状态 · 时间"。原来没显式定尺寸，
	// 宽度跟着默认值走，长文件名前面几个字就顶到边上了 —— 而文件名恰恰
	// 是用户看明细的目的。和 ff 其它弹窗统一宽度（见 ff/ff_ui.h），
	// 高度沿用列表类弹窗的标准上限。
	setDimensions(Ff::BoxWidth, st::boxMaxListHeight);

	auto layout = object_ptr<Ui::VerticalLayout>(this);
	_inner = layout.data();
	fillRows();

	setInnerWidget(std::move(layout), st::boxScroll);

	// 「打开目录」只在任务配了保存目录、而且那个目录真的存在时给。
	// 拿不到目录就不显示按钮，比显示一个点了没反应的按钮好。
	_saveFolder = SaveFolderOf();
	if (!_saveFolder.isEmpty() && QFileInfo(_saveFolder).exists()) {
		addButton(tr::lng_ff_details_open_folder(), [=] {
			// `File::Launch` 而不是 `File::ShowInFolder`：后者是"在父目录里
			// 选中它"，对目录本身会打开上一层 —— 用户点"打开目录"期待直接进去。
			File::Launch(_saveFolder);
		});
	}
	addButton(tr::lng_ff_details_clean(), [=] { confirmClean(); });
	addButton(tr::lng_close(), [=] { closeBox(); });
}

QString DownloadListBox::SaveFolderOf() const {
	// 目录在任务参数里（`saveFolder`），明细表不存它 —— 明细一行是一个文件，
	// 存目录只会让几万行重复同一串。
	const auto store = StoreFor(&_controller->session());
	if (!store) {
		return QString();
	}
	for (const auto &record : store->listTasks()) {
		if (record.taskKey == _taskKey) {
			return record.params.value(u"saveFolder"_q).toString();
		}
	}
	return QString();
}

void DownloadListBox::fillRows() {
	const auto session = &_controller->session();
	auto entries = std::vector<DownloadHistoryEntry>();
	if (const auto store = StoreFor(session)) {
		entries = store->listDownloads(
			_taskKey,
			kPageSize,
			_onlyFailed ? int(DownloadStatus::Failed) : -1,
			_cursor);
	}

	if (!_filled) {
		_filled = true;
		// 筛选开关放在列表最上面，不放按钮行：它是"看什么"的控制，
		// 不是"做什么"的动作。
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

	// 追加这一页。
	//
	// 早先的写法是"清空 + 全量重填"，点「显示更多」要重建所有行，然后还得
	// 手动把滚动位置塞回去（布局没算完时塞会被后续 resize 顶掉）。追加则
	// 前面的控件一个都不动 —— 滚动位置天然不变，控件也少建一半。
	//
	// **游标保证了每页都是新行**，所以不用记"已经画到第几条"：
	// 查询返回多少就追加多少。旧写法用 `LIMIT 500 → 1000` 反复查，
	// 任务还在跑的时候新行插在头部，窗口整体下移，第二页的前半段
	// 就是第一页画过的 —— 用户会看到重复行。
	//
	// 新行插在「显示更多」之前，让按钮始终留在末尾。
	auto index = _more ? (_inner->count() - 1) : _inner->count();
	for (const auto &entry : entries) {
		_inner->insert(
			index++,
			object_ptr<DownloadRow>(_inner, entry),
			st::boxRowPadding);
	}
	if (!entries.empty()) {
		_cursor = entries.back().rowId;
	}

	// 取满一页 = 后面很可能还有。不给这个提示的话，用户会以为
	// 三万条明细只有 500 条（静默截断比慢更糟）。
	if (entries.size() < size_t(kPageSize)) {
		// 到底了：把入口撤掉，别留一个点了没反应的链接。
		//
		// `VerticalLayout::removeChild()` 是 private，但布局在 `insertChild()`
		// 里给每个子控件挂过 `lifetime` → `removeChild(weak)`，所以直接
		// delete 就会自动从 `_rows` 里摘掉，不用手动调。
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

void DownloadListBox::refresh() {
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

void DownloadListBox::confirmClean() {
	// 明细是"已下过"的判据：清空之后重跑这个任务会**重新下载**所有文件。
	// 所以必须确认，不能一键就删。
	_controller->show(Ui::MakeConfirmBox({
		.text = tr::lng_ff_details_clean_confirm(),
		.confirmed = [=] { cleanNow(); },
	}));
}

void DownloadListBox::cleanNow() {
	const auto store = StoreFor(&_controller->session());
	if (!store) {
		return;
	}
	if (store->deleteDetails(_taskKey, TaskType::ChatDownload)) {
		refresh();
		_controller->showToast(tr::lng_ff_details_cleaned(tr::now));
	} else {
		_controller->showToast(tr::lng_ff_details_clean_failed(tr::now));
	}
}

} // namespace Ff
