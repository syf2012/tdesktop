/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_sticker_pack.h"

#include "base/debug_log.h"
#include "base/timer.h"
#include "chat_helpers/compose/compose_show.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/data_document.h"
#include "data/data_file_origin.h"
#include "data/data_session.h"
#include "ff/ff_file_names.h"
#include "ff/ff_zip.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "storage/storage_account.h"

#include <rpl/producer.h>

#include <crl/crl_on_main.h>

#include <QtCore/QDir>
#include <QtCore/QFileInfo>

#include <algorithm>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace Ff {
namespace StickerPack {
namespace {

// 单个文档的下载上限。贴纸都很小（几十 KB），两分钟足够；
// 注意这是**停滞**超时 —— 每次收到进度事件都会重新计时，
// 慢但活着的大文件不会被误杀。
constexpr auto kFileTimeout = crl::time(120000);

[[nodiscard]] QString TempRoot(not_null<Main::Session*> session) {
	// 和 `ff_message_export` 同一个坑：`FileDialog::Tmp()` 是"下载到临时目录"
	// 这个**设置项的哨兵值**（字面量 "tmp"），不是路径。拿它拼出来的是相对
	// 路径，会在当前工作目录下乱建目录。真正的临时目录是 per-account 的
	// `temp_<账号>/`。
	const auto path = session->local().tempDirectory();
	return path.isEmpty() ? QDir::tempPath() : path;
}

[[nodiscard]] QString ExtensionFor(not_null<DocumentData*> document) {
	// 三种贴纸格式的 MIME 是固定的，直接对表最省事。
	const auto mime = document->mimeString();
	if (mime == u"application/x-tgsticker"_q) {
		return u"tgs"_q;
	} else if (mime == u"video/webm"_q) {
		return u"webm"_q;
	} else if (mime == u"image/webp"_q) {
		return u"webp"_q;
	}
	// 兜底：取子类型当扩展名。取不到就给 bin —— 写错扩展名比没有更糟。
	const auto slash = mime.indexOf(QChar('/'));
	return (slash >= 0 && slash + 1 < mime.size())
		? mime.mid(slash + 1)
		: u"bin"_q;
}

class Packer final : public std::enable_shared_from_this<Packer> {
public:
	Packer(
		std::shared_ptr<ChatHelpers::Show> show,
		Data::FileOrigin origin,
		QString target,
		std::vector<not_null<DocumentData*>> documents);

	void start();

private:
	void loadNext();
	void handleProgress(not_null<DocumentData*> document);
	void settleCurrent(bool ok);
	void writeZip();
	void finish(bool ok, const QString &error);
	void cleanup();

	[[nodiscard]] QString tempPath(int index) const;

	const std::shared_ptr<ChatHelpers::Show> _show;
	const not_null<Main::Session*> _session;
	const Data::FileOrigin _origin;
	const QString _target;
	const std::vector<not_null<DocumentData*>> _documents;

	// `DocumentData::save()` 成功写文件后会把文档的 location 改成**我们给的
	// 目标路径**（还顺手写进本地存储）。临时目录一删，文档就指向一个不存在的
	// 文件 —— 贴纸面板当场渲染空白。所以每个文档保存前先记下原位置，
	// 用完再还原。
	std::vector<Core::FileLocation> _previous;

	const QString _tempDir;

	// 下载成功的：下标 → 临时文件路径。打包时按这个顺序写条目。
	std::vector<std::pair<int, QString>> _saved;
	int _index = -1;
	int _failed = 0;
	bool _settling = false;
	bool _finished = false;

	// 整条链是异步的，调用方 `make_shared(...)->start()` 的临时 shared_ptr
	// 在 start() 返回时就没了。没有这个自持引用，对象会立刻析构、
	// 所有回调打空（和 `ff_message_export` 的 Exporter 同一个理由）。
	std::shared_ptr<Packer> _self;

	base::Timer _timer;
	base::Timer _watchdog;
	rpl::lifetime _lifetime;

};

Packer::Packer(
	std::shared_ptr<ChatHelpers::Show> show,
	Data::FileOrigin origin,
	QString target,
	std::vector<not_null<DocumentData*>> documents)
: _show(std::move(show))
, _session(&_show->session())
, _origin(origin)
, _target(std::move(target))
, _documents(std::move(documents))
, _previous(_documents.size())
, _tempDir(QDir(TempRoot(_session)).filePath(
	QStringLiteral("ff_stickerpack_%1").arg(
		reinterpret_cast<quintptr>(this),
		0,
		16))) {
}

QString Packer::tempPath(int index) const {
	return _tempDir
		+ QChar('/')
		+ QString::number(index + 1)
		+ QChar('.')
		+ ExtensionFor(_documents[index]);
}

void Packer::start() {
	_self = shared_from_this();

	const auto weak = weak_from_this();

	// 进度 / 完成 / 失败 / 取消推的是同一个流（`Session::documentLoadProgress`
	// 在三处都会 fire），事件本身分不出是哪种，所以统一进 handleProgress
	// 里看实时状态（和下载 sink 一个套路）。
	_session->data().documentLoadProgress()
		| rpl::on_next([weak](not_null<DocumentData*> document) {
			if (const auto strong = weak.lock()) {
				strong->handleProgress(document);
			}
		}, _lifetime);

	// 会话销毁（退出登录 / 账号被删）时收尾，别让定时器和订阅悬着。
	_session->lifetime().add([weak] {
		if (const auto strong = weak.lock()) {
			strong->finish(false, QString());
		}
	});

	_timer.setCallback([weak] {
		if (const auto strong = weak.lock()) {
			strong->loadNext();
		}
	});
	_watchdog.setCallback([weak] {
		if (const auto strong = weak.lock()) {
			strong->settleCurrent(false);
		}
	});

	QDir().mkpath(_tempDir);

	// 文件选择框一关用户就看不到任何反应了，先给一句话，
	// 免得以为点空了。整包结束时会再弹一条结果。
	if (_show->valid()) {
		_show->showToast(tr::lng_ff_pack_started(tr::now));
	}
	loadNext();
}

void Packer::loadNext() {
	if (_finished) {
		return;
	} else if (_index + 1 >= int(_documents.size())) {
		writeZip();
		return;
	}
	++_index;

	const auto document = _documents[_index];
	const auto path = tempPath(_index);
	_previous[_index] = document->location();
	_watchdog.callOnce(kFileTimeout);
	document->save(_origin, path, LoadFromCloudOrLocal, false);

	// 已经在缓存里时 `save()` 是同步拷贝，之后不会再有进度事件 ——
	// 必须立刻往下走，否则这一条永远挂着等 watchdog。
	if (!document->loading()) {
		settleCurrent(!document->cancelled());
	}
}

void Packer::handleProgress(not_null<DocumentData*> document) {
	if (_finished || _settling) {
		return;
	} else if (_index < 0 || _index >= int(_documents.size())) {
		return;
	} else if (_documents[_index] != document) {
		return;
	} else if (document->loading()) {
		// 还在下：重新计时，别把"慢"当"卡"。
		_watchdog.callOnce(kFileTimeout);
		return;
	}
	settleCurrent(!document->cancelled());
}

void Packer::settleCurrent(bool ok) {
	if (_finished || _settling) {
		return;
	}
	// `document->cancel()` 会**同步**回调到 handleProgress，不挡住就会在
	// settleCurrent 里再进一次 settleCurrent。
	_settling = true;
	_watchdog.cancel();

	const auto index = _index;
	const auto valid = (index >= 0 && index < int(_documents.size()));
	const auto document = valid ? _documents[index].get() : nullptr;
	// index 越界时别去碰 _documents（tempPath 里直接下标访问）。
	const auto path = valid ? tempPath(index) : QString();
	const auto info = QFileInfo(path);
	const auto saved = ok && valid && info.exists() && info.size() > 0;
	if (saved) {
		_saved.push_back({ index, path });
	} else {
		++_failed;
		// 失败 / 卡住的那一个不能继续在后台跑：既占带宽，也会在下次
		// 触发进度事件时和别的文档混在一起。
		if (document && document->loading()) {
			document->cancel();
			// cancel() 会把 DownloadCancelled 标记一直留着，别让这个
			// 标记污染后面正常的显示 / 再次保存。
			document->resetCancelled();
		}
	}
	// 把 save() 改掉的位置还原回去（见 _previous 的注释）。
	// 打包读的是临时文件，不依赖这个 location，所以这里还原来得及。
	if (document && index >= 0 && index < int(_previous.size())) {
		document->setLocation(_previous[index]);
	}
	_settling = false;

	// 下一拍再取下一个：不在 `documentLoadProgress` 的回调栈上继续发请求。
	_timer.callOnce(0);
}

void Packer::writeZip() {
	if (_finished) {
		return;
	}
	if (_saved.empty()) {
		// 一个都没成功：这时候说"保存位置不可写"是误导，问题在网络。
		finish(false, tr::lng_ff_pack_none(tr::now));
		return;
	}

	const auto folder = QFileInfo(_target).absoluteDir();
	if (!folder.exists()) {
		QDir().mkpath(folder.absolutePath());
	}

	// 条目名按"下载顺序"编号，补零到同样宽度，解压出来顺序才是对的。
	const auto width = std::max(int(QString::number(_saved.size()).size()), 3);
	auto entries = std::vector<std::pair<QByteArray, QString>>();
	entries.reserve(_saved.size());
	for (const auto &[index, path] : _saved) {
		const auto name = QStringLiteral("%1.%2")
			.arg(index + 1, width, 10, QChar('0'))
			.arg(ExtensionFor(_documents[index]));
		entries.emplace_back(name.toUtf8(), path);
	}

	// zip 写入放工作线程：`addFile` 要两遍读文件（先 CRC 再拷贝），
	// 整包几十 MB 时在主线程做会把界面卡住。线程只拿 (条目名, 临时路径)
	// 的拷贝，不碰 Packer 的任何成员；完成后用 crl::on_main 回主线程收尾。
	const auto target = _target;
	const auto weak = weak_from_this();
	std::thread([entries = std::move(entries), target, weak] {
		auto zip = Zip::Writer();
		auto ok = false;
		auto error = QString();
		if (zip.open(target)) {
			ok = true;
			for (const auto &[name, path] : entries) {
				if (!zip.addFile(name, path)) {
					error = zip.error();
					ok = false;
					break;
				}
			}
			if (ok && !zip.close()) {
				error = zip.error();
				ok = false;
			}
			if (!ok) {
				zip.abort();
				QFile::remove(target);
			}
		} else {
			error = zip.error();
		}
		crl::on_main([weak, ok, error] {
			const auto strong = weak.lock();
			if (!strong) {
				return;
			} else if (!ok) {
				LOG(("Sticker pack: write failed, %1").arg(error));
				strong->finish(false, tr::lng_ff_pack_failed(tr::now));
			} else {
				strong->finish(true, QString());
			}
		});
	}).detach();
}

void Packer::finish(bool ok, const QString &error) {
	if (_finished) {
		return;
	}
	_finished = true;
	_timer.cancel();
	_watchdog.cancel();
	_lifetime.destroy();
	cleanup();

	// 会话销毁时窗口可能已经没了，这时别再往一个死掉的 show 上弹 toast。
	if (_show && _show->valid()) {
		if (!ok) {
			_show->showToast(error.isEmpty()
				? tr::lng_ff_pack_failed(tr::now)
				: error);
		} else if (_failed > 0) {
			_show->showToast(tr::lng_ff_pack_partial(tr::now)
				.arg(int(_saved.size()))
				.arg(_failed));
		} else {
			_show->showToast(tr::lng_ff_pack_done(tr::now)
				.arg(int(_saved.size())));
		}
	}

	// 末尾把自持引用移进局部变量：函数返回时才销毁，
	// 那时所有回调栈都已经退出。
	auto self = std::move(_self);
	(void)self;
}

void Packer::cleanup() {
	if (!_tempDir.isEmpty()) {
		QDir(_tempDir).removeRecursively();
	}
}

} // namespace

void Show(
		std::shared_ptr<ChatHelpers::Show> show,
		Data::FileOrigin origin,
		QString title,
		std::vector<not_null<DocumentData*>> documents) {
	if (!show) {
		return;
	} else if (documents.empty()) {
		show->showToast(tr::lng_ff_pack_empty(tr::now));
		return;
	}

	// 默认文件名：包名净化一遍当主名，扩展名交给 `filedialogDefaultName` 拼。
	// `Sanitize` 会去掉路径分隔符和非法字符，输入空白时给 "unnamed"。
	const auto name = FileName::Sanitize(
		title.isEmpty() ? u"stickers"_q : title,
		60);
	FileDialog::GetWritePath(
		Core::App().getFileDialogParent(),
		tr::lng_ff_pack_caption(tr::now),
		tr::lng_ff_pack_filter(tr::now),
		filedialogDefaultName(name, u".zip"_q),
		[=](QString &&result) mutable {
			if (result.isEmpty() || !show->valid()) {
				return;
			}
			std::make_shared<Packer>(
				show,
				origin,
				std::move(result),
				documents)->start();
		});
}

} // namespace StickerPack
} // namespace Ff
