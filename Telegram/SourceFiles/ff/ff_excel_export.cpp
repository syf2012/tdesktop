/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_excel_export.h"

#include "base/base_file_utilities.h"
#include "base/object_ptr.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/data_session.h"
#include "ff/ff_task_source.h"
#include "ff/ff_ui.h"
#include "ff/ff_xlsx_writer.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "window/window_session_controller.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTimeZone>

#include <crl/crl_on_main.h>
#include <crl/crl_time.h>

#include <memory>

namespace Ff {
namespace Excel {
namespace {

// 原版 `ExportService.string` 静态块：表头就这三列。
[[nodiscard]] const std::vector<QString> &Headers() {
	static const auto result = std::vector<QString>{
		QStringLiteral("发送者"),
		QStringLiteral("发送时间"),
		QStringLiteral("内容"),
	};
	return result;
}

// 原版 `ExportApi` 里的 sheet 名。
[[nodiscard]] const QString &SheetName() {
	static const auto result = QStringLiteral("文本导出");
	return result;
}

// 原版 `ExcelTextExporter.senderName`：缓存的发送者名优先，都没有 → "未知"。
[[nodiscard]] QString SenderText(const MessageView &view) {
	return view.senderName.trimmed().isEmpty()
		? QStringLiteral("未知")
		: view.senderName;
}

// 原版 `ExcelTextExporter.time`：**UTC**，不是本地时区。
[[nodiscard]] QString TimeText(qint64 seconds) {
	return QDateTime::fromSecsSinceEpoch(
		seconds,
		QTimeZone::UTC).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

class Exporter final : public std::enable_shared_from_this<Exporter> {
public:
	explicit Exporter(Request request);

	void start();

	// 会话被销毁（退出登录 / 切账号）时自己收手。
	//
	// `Current` 是**进程级**单例，不会跟着 session 一起死，而 `_request.history`
	// 会 —— 不收手的话下一次翻页就踩到野指针。这里不回调 `onDone`：
	// 会话都没了，UI（controller）可能也已经在销毁路上。
	void abandon();

	// 取消只是置位 + 排一拍收尾。
	//
	// 不能在这里直接 `finish()`：`Cancel()` 很可能是从 `onProgress` 回调里
	// 调进来的，那时正站在 `TaskSource` 的回调栈上，同步收尾会把
	// `_source`（以及正在执行的这一页）从脚下抽掉。
	void requestCancel();

private:
	void handleBatch(std::vector<not_null<HistoryItem*>> items);
	void handleDone();
	void handleFailed(const QString &why);
	void finish(bool ok, const QString &error);
	void reportProgress();

	const Request _request;
	Xlsx::Writer _writer;
	std::unique_ptr<TaskSource> _source;

	// 自己持自己：`start()` 之后没有任何外部引用，而翻页是异步的。
	// 不留一份的话对象在 start() 返回时就没了（这个坑在导出 docx 那边踩过）。
	std::shared_ptr<Exporter> _self;

	int _rows = 0;
	bool _finished = false;
	bool _cancelRequested = false;

};

// 进程内单例。原版 `ExportApi.excel` 也是静态的。
std::shared_ptr<Exporter> Current;

Exporter::Exporter(Request request)
: _request(std::move(request)) {
}

void Exporter::start() {
	_self = shared_from_this();

	// 绑在会话的 lifetime 上：Main::Session 不是 QObject，没有 destroyed 信号。
	// 注册进去的回调在会话析构时触发，那时 History 还在（lifetime 在数据层
	// 清理之前触发），但之后就不保证 —— 所以必须在那之前停下。
	const auto session = &_request.history->owner().session();
	session->lifetime().add([weak = std::weak_ptr<Exporter>(_self)] {
		if (const auto strong = weak.lock()) {
			strong->abandon();
		}
	});

	if (!_writer.begin(_request.target, SheetName(), Headers())) {
		finish(false, _writer.lastError());
		return;
	}

	auto options = TaskSource::Options();
	// 导出不需要那么大的页：单页处理是主线程同步做的，一页 100 条已经够快，
	// 而导出量通常远大于下载任务，页间停顿给 UI 留缝更重要。
	options.pageSize = 100;
	options.pageDelay = 20;
	options.watchdog = 30000;

	auto callbacks = TaskSource::Callbacks();
	callbacks.onBatch = [=](std::vector<not_null<HistoryItem*>> items) {
		handleBatch(std::move(items));
	};
	callbacks.onDone = [=] {
		handleDone();
	};
	callbacks.onFailed = [=](const QString &why) {
		handleFailed(why);
	};

	_source = std::make_unique<TaskSource>(
		_request.history,
		_request.filter,
		options,
		std::move(callbacks));

	// start() 可能同步走到 onDone（会话为空），那条路径已经收尾过了。
	_source->start();
}

void Exporter::handleBatch(std::vector<not_null<HistoryItem*>> items) {
	if (_finished) {
		// 已经收尾（写盘失败 / 被取消）但这一页还在路上。
		// 顺手 pause 掉，别再让它继续翻后面的页白跑。
		if (_source) {
			_source->pause();
		}
		return;
	}
	if (_cancelRequested) {
		finish(false, QStringLiteral("已取消"));
		return;
	}

	const auto data = &_request.history->owner();
	for (const auto &item : items) {
		const auto view = ToMessageView(item, data);

		// 正文直接用 `MessageView::text`，**不过 `PlainText::Plain`** ——
		// 那个函数是"HTML → 纯文本"，而这里的 text 本来就是纯文本
		// （富文本信息在 entities 里）。硬过一遍会把正文里的 `<b>` 这种
		// 字面内容当成标签删掉。
		const auto content = view.text.trimmed();
		if (content.isEmpty()) {
			// 原版同样处理：空正文整行丢弃（纯媒体消息、纯贴纸）。
			continue;
		}

		if (!_writer.addRow({ SenderText(view), TimeText(view.dateSeconds), content })) {
			finish(false, _writer.lastError());
			return;
		}
		++_rows;
		if (_rows == 1 || _rows % 50 == 0) {
			reportProgress();
		}
	}
}

void Exporter::handleDone() {
	if (_finished) {
		return;
	}
	if (_cancelRequested) {
		finish(false, QStringLiteral("已取消"));
		return;
	}
	if (!_writer.finish()) {
		finish(false, _writer.lastError());
		return;
	}
	finish(true, QString());
}

void Exporter::handleFailed(const QString &why) {
	finish(false, why);
}

void Exporter::reportProgress() {
	if (_request.onProgress) {
		_request.onProgress(_rows);
	}
}

void Exporter::requestCancel() {
	if (_finished || _cancelRequested) {
		return;
	}
	_cancelRequested = true;

	// 把"停 + 收尾"推到下一拍：见头文件里的说明。
	const auto guard = _self;
	if (!guard) {
		return;
	}
	crl::on_main([guard] {
		if (guard->_finished) {
			return;
		}
		if (guard->_source) {
			guard->_source->cancel();
		}
		guard->finish(false, QStringLiteral("已取消"));
	});
}

void Exporter::abandon() {
	if (_finished) {
		return;
	}
	_finished = true;

	// 先停翻页再动文件：`cancel()` 会 reset 掉 viewer 的订阅，
	// 之后不会再有 onBatch 进来。
	if (_source) {
		_source->cancel();
	}
	_writer.cancel();
	QFile::remove(_request.target);

	Current.reset();

	// 最后一个引用在这里交出去：函数返回时对象析构，
	// 之后绝不能再碰 `this`。
	auto keep = std::move(_self);
}

void Exporter::finish(bool ok, const QString &error) {
	if (_finished) {
		return;
	}
	_finished = true;

	// 收尾之后就别再翻页了。这里用 pause 而不是 cancel：
	// finish() 可能正站在 `TaskSource` 的回调里（写盘失败 / 取消），
	// 这时 reset 掉它的 lifetime 是在自己脚下动土；pause 只停定时器。
	if (_source) {
		_source->pause();
	}

	if (!ok) {
		// 半截文件比没有更糟：用户双击打开会看到"文档已损坏"，
		// 然后以为导出成功了但文件坏了。
		_writer.cancel();
		QFile::remove(_request.target);
	}

	// 先清单例再回调：回调里可能立刻发起下一次导出，
	// 那时 Current 还指着自己的话会被拒接。
	Current.reset();
	if (_request.onDone) {
		_request.onDone(ok, _rows, error);
	}

	// 这里不能直接析构自己（正站在 _source 的回调栈上）。
	// 把自持引用交给一个定时器，等回到事件循环再释放。
	auto keep = std::move(_self);
	crl::on_main([keep = std::move(keep)]() mutable {
		keep.reset();
	});
}

// 时间输入 → 毫秒时间戳。空 = 不限（0），不是错误。
//
// 照抄原版 `MessagePager.seconds(text, endOfDay)`：
//   - 只写日期（10 个字符）时，起点补 00:00:00、终点补 23:59:59；
//   - 按**系统默认时区**解释，不是 UTC（导出表格里的时间才是 UTC）。
// 这两点很容易"顺手统一"，但改了用户看到的筛选范围就和原版对不上。
[[nodiscard]] bool ParseTimeText(
		const QString &text,
		bool endOfDay,
		qint64 *millis) {
	const auto trimmed = text.trimmed();
	if (trimmed.isEmpty()) {
		*millis = 0;
		return true;
	}
	const auto full = (trimmed.size() == 10)
		? (trimmed + (endOfDay
			? u" 23:59:59"_q
			: u" 00:00:00"_q))
		: trimmed;
	const auto parsed = QDateTime::fromString(
		full,
		u"yyyy-MM-dd HH:mm:ss"_q);
	if (!parsed.isValid()) {
		return false;
	}
	*millis = parsed.toMSecsSinceEpoch();
	return true;
}

// 关键词按逗号切。半角、全角、顿号都认 —— 用户从中文输入法里敲出来
// 的大概率是全角逗号，只认半角的话他会以为"筛了但没生效"。
[[nodiscard]] std::vector<QString> SplitWords(const QString &text) {
	auto result = std::vector<QString>();
	auto current = QString();
	const auto flush = [&] {
		const auto trimmed = current.trimmed();
		if (!trimmed.isEmpty()) {
			result.push_back(trimmed);
		}
		current.clear();
	};
	for (const auto ch : text) {
		if (ch == u',' || ch == u'，' || ch == u'、') {
			flush();
		} else {
			current.append(ch);
		}
	}
	flush();
	return result;
}

// 选保存路径 → 起导出 → 进度 / 结果 toast。
//
// 从 `ShowExportExcel` 里拆出来的原因：筛选框点"选择保存位置"之后要走
// 完全相同的流程，而 `FileDialog::GetWritePath` 的回调是异步的，
// 框已经关了，不能再从框里读输入值 —— 筛选条件必须在这一步之前定好。
void PickTargetAndStart(
		not_null<Window::SessionController*> controller,
		not_null<History*> history,
		TaskFilter filter) {
	if (Running()) {
		// 原版 `ExportApi.excel` 也是这个口径：第二个直接拒，不排队。
		controller->showToast(tr::lng_ff_export_excel_busy(tr::now));
		return;
	}

	const auto peer = history->peer;
	const auto name = base::FileNameFromUserString(peer->name());
	FileDialog::GetWritePath(
		Core::App().getFileDialogParent(),
		tr::lng_ff_export_excel_caption(tr::now),
		tr::lng_ff_export_excel_filter(tr::now),
		filedialogDefaultName(
			name.isEmpty() ? u"chat"_q : name,
			u".xlsx"_q),
		crl::guard(controller.get(), [=](QString &&result) mutable {
			if (result.isEmpty()) {
				return;
			}
			// 目标目录不存在时先建出来，否则 QFile 只会回一句
			// "No such file or directory"，用户看不出是路径问题。
			const auto folder = QFileInfo(result).absoluteDir();
			if (!folder.exists()) {
				QDir().mkpath(folder.absolutePath());
			}

			auto request = Request{
				.history = history,
				.target = std::move(result),
				.filter = std::move(filter),
			};
			request.onProgress = [
				controller,
				lastShown = crl::time(0)
			](int rows) mutable {
				// 回调每 50 行来一次（一万条消息就是 200 次），
				// 每次都重播 toast 动画会闪成一片，所以节流到 1 秒。
				const auto now = crl::now();
				if (lastShown && now - lastShown < 1000) {
					return;
				}
				lastShown = now;
				controller->showToast(
					tr::lng_ff_export_excel_progress(tr::now)
					+ u" "_q
					+ QString::number(rows)
					+ u" "_q
					+ tr::lng_ff_export_excel_rows(tr::now));
			};
			request.onDone = [=](bool ok, int rows, const QString &error) {
				if (!ok && error == u"已取消"_q) {
					controller->showToast(
						tr::lng_ff_export_excel_canceled(tr::now));
				} else if (!ok) {
					controller->showToast(error.isEmpty()
						? tr::lng_ff_export_excel_failed(tr::now)
						: error);
				} else {
					controller->showToast(
						tr::lng_ff_export_excel_done(tr::now)
						+ u" "_q
						+ QString::number(rows)
						+ u" "_q
						+ tr::lng_ff_export_excel_rows(tr::now));
				}
			};

			if (!Start(std::move(request))) {
				controller->showToast(
					tr::lng_ff_export_excel_busy(tr::now));
			}
		}));
}

// 「导出范围」框。对应原版 `ExportApi.startExportExcelText` 的 query 参数：
// startTime / endTime / contentKeywords / excludeKeywords。
//
// 全留空 = 整会话导出（和改之前的行为一致），所以老用户直接点确定
// 不会发现任何差别 —— 这一点是有意保留的，别把"留空"当成错误拦下来。
void ExportScopeBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller,
		not_null<History*> history) {
	box->setTitle(tr::lng_ff_export_excel_scope());
	// 和设置框同宽：默认宽度下"只导出含这些词的消息（可选）"这种标签
	// 会被截成"只导出含这些词的消…"，用户分不清包含和排除。
	box->setWidth(Ff::BoxWidth);

	const auto from = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		tr::lng_ff_export_excel_from()));
	const auto to = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		tr::lng_ff_export_excel_to()));
	const auto includes = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		tr::lng_ff_export_excel_includes()));
	const auto excludes = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		tr::lng_ff_export_excel_excludes()));

	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		tr::lng_ff_export_excel_scope_hint(),
		st::aboutLabel));

	box->addButton(tr::lng_ff_export_excel_pick(), [=] {
		auto params = TaskFilter::Params();
		if (!ParseTimeText(from->getLastText(), false, &params.fromMillis)
			|| !ParseTimeText(to->getLastText(), true, &params.toMillis)) {
			controller->showToast(tr::lng_ff_export_excel_bad_time(tr::now));
			return;
		}
		// 起点晚于终点不会报错，只会安静导出 0 行 —— 那种"成功了但没东西"
		// 最难排查，所以这里直接拦下来。
		if (params.fromMillis > 0
			&& params.toMillis > 0
			&& params.fromMillis > params.toMillis) {
			// 和"格式不对"分开报：这里格式是对的，是区间反了 ——
			// 同一句提示会让用户反复去改格式。
			controller->showToast(tr::lng_ff_export_excel_bad_range(tr::now));
			return;
		}
		params.includes = SplitWords(includes->getLastText());
		params.excludes = SplitWords(excludes->getLastText());

		// 先关框再选路径：选路径是模态的，框留在后面会叠两层。
		box->closeBox();
		PickTargetAndStart(
			controller,
			history,
			TaskFilter(std::move(params)));
	});
	box->addLeftButton(tr::lng_cancel(), [=] { box->closeBox(); });
}

} // namespace

bool Start(Request request) {
	if (Current) {
		return false;
	}
	if (!request.history || request.target.isEmpty()) {
		return false;
	}

	auto exporter = std::make_shared<Exporter>(std::move(request));
	Current = exporter;
	exporter->start();
	return true;
}

void Cancel() {
	if (const auto current = Current) {
		current->requestCancel();
	}
}

bool Running() {
	return (Current != nullptr);
}

void ShowExportExcel(
		not_null<Window::SessionController*> controller,
		not_null<History*> history) {
	if (Running()) {
		// 原版 `ExportApi.excel` 也是这个口径：第二个直接拒，不排队。
		controller->showToast(tr::lng_ff_export_excel_busy(tr::now));
		return;
	}

	// 先让用户定筛选范围，再选路径。全留空 = 整会话，和改之前一致。
	controller->show(Box(ExportScopeBox, controller, history));
}

} // namespace Excel
} // namespace Ff
