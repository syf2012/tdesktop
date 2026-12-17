/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_message_export.h"

#include "base/debug_log.h"
#include "base/timer.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "data/stickers/data_custom_emoji.h"
#include "ff/ff_docx_writer.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "storage/storage_account.h"
#include "ui/image/image.h"
#include "ui/text/text_entity.h"
#include "window/window_session_controller.h"

#include <rpl/producer.h>

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtGui/QImage>
#include <QtGui/QImageReader>

#include <algorithm>
#include <memory>
#include <vector>

namespace Ff {
namespace MessageExport {
namespace {

// 单张媒体的下载超时。超过就当这张失败、继续下一张 ——
// 不能让一张图卡住整个导出（用户会以为程序挂了）。
constexpr auto kMediaTimeout = crl::time(120000);

// 视频缩略图没走 Data::Session 的进度流（loadVideoThumbnail 的
// LoadCloudFile 没传 progress 回调），只能轮询 DocumentMedia 里缓存的字节。
constexpr auto kThumbnailPollInterval = crl::time(100);
constexpr auto kThumbnailTimeout = crl::time(15000);

// docx（WordprocessingML）只认这四种图片格式。其余格式必须先转一道，
// 否则 `ff_docx_writer` 会跳过 —— 见 `Exporter::normalizeImage()`。
[[nodiscard]] bool DocxFriendlyFormat(const QByteArray &format) {
	const auto lower = format.toLower();
	return (lower == "jpeg")
		|| (lower == "jpg")
		|| (lower == "png")
		|| (lower == "gif")
		|| (lower == "bmp");
}

// 把一张 QImage 落盘。有 alpha 存 PNG，没有存 JPEG q90。
//
// 为什么不一律 PNG：docx 里的 zip 是 stored（不压缩）的，一张 4000x3000
// 转 PNG 就是好几 MB，相册一次导出能把文件撑到上百 MB。照片本来就是
// lossy 来的，q90 够用。JPEG 会把透明区涂黑，所以有 alpha 的才必须 PNG。
[[nodiscard]] bool SaveImageFile(const QImage &image, const QString &path) {
	return image.hasAlphaChannel()
		? image.save(path, "PNG")
		: image.save(path, "JPG", 90);
}

struct Job {
	not_null<HistoryItem*> item;
	PhotoData *photo = nullptr;
	DocumentData *document = nullptr;
	QString path;
	std::shared_ptr<Data::PhotoMedia> photoMedia;
	std::shared_ptr<Data::DocumentMedia> documentMedia;
	bool video = false;
	bool settled = false;

	// `DocumentData::save()` 成功写文件后会把文档的 location 改成我们给的
	// 临时路径（还顺手写进本地存储）。临时文件在 `cleanup()` 里被删掉，
	// 不还原的话这条消息里的图片文档就指向一个不存在的文件 ——
	// 导出一次 docx，聊天里的图就要重新下一遍。
	Core::FileLocation previousLocation;

	// `settled` 只管"这张已经结束了"，不能拿来防重复计数 ——
	// `handlePhotoProgress()` / `handleDocumentProgress()` 都是先置 `settled`
	// 再调 `settleCurrent()`。watchdog 和进度回调撞在一起时，
	// 没有这个独立标记就会把同一张图记进 `_images` / `_failedMedia` 两遍。
	bool counted = false;

	// 这张最终有没有落盘成功。`writeDocx()` 用它决定要不要生成图片块。
	bool succeeded = false;

	// 自定义 emoji / 贴纸：不下载本体，只在收集阶段取一张静态图。
	// 用户看到的就是这张图；TGS/WebM 本体塞进 docx 也没意义。
	bool emoji = false;
	QImage emojiImage;
};

// 一段按顺序输出的内容。文字和图片靠 jobIndex 对应，写 docx 时
// 直接按这个顺序铺开，不再"所有文字后面跟所有图片"。
struct Segment {
	enum class Type {
		Text,
		Image,
	};

	Type type = Type::Text;
	QString text;
	int jobIndex = -1;
};

// 一次导出的完整生命周期。
//
// 为什么是 shared_ptr 自持而不是栈对象：整条链是异步的（文件对话框 →
// 逐个下载 → 写文件），中间任何一步都可能回调到已经被销毁的上下文。
// 用 enable_shared_from_this + weak_ptr 捕获，会话关掉 / 窗口关掉时
// 自然收敛，不用手动管野指针。
class Exporter final : public std::enable_shared_from_this<Exporter> {
public:
	Exporter(
		not_null<Window::SessionController*> controller,
		QString target,
		std::vector<Segment> segments,
		std::vector<Job> jobs);

	void start();

private:
	void loadNext();
	void handlePhotoProgress(not_null<PhotoData*> photo);
	void handleDocumentProgress(not_null<DocumentData*> document);
	void pollThumbnail();
	void settleThumbnail(const QByteArray &content);
	void settleCurrent(bool ok);
	void writeDocx();
	void finish(
		bool ok,
		const QString &error,
		int imagesWritten = 0,
		int imagesSkipped = 0);
	void cleanup();

	[[nodiscard]] QString tempFolder() const;
	[[nodiscard]] QString tempPath(int index) const;
	[[nodiscard]] QString convertedPath(int index, bool png) const;

	// 把一张图整理成 docx 能直接嵌的形式。
	//
	// 已经是 jpeg/png/gif/bmp 就原样用（只补宽高）；webp / heic 这类
	// docx 不认的，用 QImageReader 解出来存成临时 PNG。
	// 返回 false 表示"连 Qt 都解不了"（损坏文件 / 未知格式），
	// 调用方仍然把原路径交给 writer，让 imagesSkipped 如实计数。
	[[nodiscard]] bool normalizeImage(
		const QString &path,
		Docx::Image &image);

	// 把这张照片落一份能用的图到 `job.path`。返回 false = 确实拿不到。
	//
	// 不用 `PhotoMedia::saveToFile()` 的原因：它只看 `PhotoSize::Large`，
	// Large 没有就返回 false —— 而"只有 Small / Thumbnail"非常常见
	// （频道里没点开过的图、渐进式照片只下了前一段、视频照片）。结果是
	// 整条消息 0 张图，用户什么都拿不到。这里按 Large → Small → Thumbnail
	// 退级，退一级也要给一张。
	[[nodiscard]] bool savePhotoFile(Job &job);

	const base::weak_ptr<Window::SessionController> _controller;
	const not_null<Main::Session*> _session;
	const QString _target;
	std::vector<Segment> _segments;
	std::vector<Job> _jobs;

	// 归一化产生的临时文件（webp → png），cleanup() 里一起删。
	std::vector<QString> _converted;

	// 连临时文件都没落下来的媒体张数（下载失败 / 超时 / 取消）。
	//
	// 这些根本没进 `_images`，所以 writer 的 `imagesSkipped` 里看不到它们。
	// 不单独计一笔的话，"有文字 + 图全没下来"会报"导出成功"。
	int _failedMedia = 0;

	int _index = -1;
	bool _finished = false;

	// 自持一份引用。整条链是异步的，调用方 `make_shared(...)->start()`
	// 的临时 shared_ptr 在 start() 返回时就没了，没有这个 _self 对象会
	// 立刻析构、回调全部打空。finish() 末尾把它移进局部变量，
	// 函数返回时自然销毁 —— 那时所有回调栈都已经退出。
	std::shared_ptr<Exporter> _self;

	base::Timer _timer;
	base::Timer _watchdog;
	base::Timer _poll;
	crl::time _pollStarted = 0;
	rpl::lifetime _lifetime;

};

Exporter::Exporter(
	not_null<Window::SessionController*> controller,
	QString target,
	std::vector<Segment> segments,
	std::vector<Job> jobs)
: _controller(controller)
, _session(&controller->session())
, _target(std::move(target))
, _segments(std::move(segments))
, _jobs(std::move(jobs)) {
}

QString Exporter::tempFolder() const {
	// ## `FileDialog::Tmp()` 不是路径！
	// 它是"下载到临时目录"这个**设置项的哨兵值**，源码里就是：
	//     const QString &Tmp() { static const auto tmp = u"tmp"_q; return tmp; }
	// 全仓都是拿它做 `path == FileDialog::Tmp()` 的比较，从没人当目录拼过。
	// 拿它当目录会得到相对路径 `tmp/ff_export_xxx_0.bin`（相对当前工作目录），
	// 那个目录根本不存在，而 `QFile::open(WriteOnly)` **不会**自动建目录，
	// 于是每一张照片都卡在"写不进去"这一步 —— docx 里一张图都没有。
	//
	// 真正的临时目录是 `session->local().tempDirectory()`（`temp_<账号>/`，
	// 绝对路径），上游"保存到临时目录"（`Data::DocumentData::save` 那一支）
	// 走的就是它。
	const auto path = _session->local().tempDirectory();
	return path.isEmpty() ? QDir::tempPath() : path;
}

QString Exporter::tempPath(int index) const {
	// 扩展名统一给 .bin：照片原图可能是 jpg 也可能是 png，这里不知道，
	// docx writer 会按 magic bytes 嗅探真实格式。
	const auto name = QStringLiteral("ff_export_%1_%2.bin")
		.arg(reinterpret_cast<quintptr>(this), 0, 16)
		.arg(index);
	return QDir(tempFolder()).filePath(name);
}

QString Exporter::convertedPath(int index, bool png) const {
	// 归一化后的扩展名要和内容对上 —— writer 会先看后缀，对上了就不用嗅探。
	const auto name = QStringLiteral("ff_export_%1_c%2.%3")
		.arg(reinterpret_cast<quintptr>(this), 0, 16)
		.arg(index)
		.arg(png ? QStringLiteral("png") : QStringLiteral("jpg"));
	return QDir(tempFolder()).filePath(name);
}

void Exporter::start() {
	_self = shared_from_this();

	// 临时目录是 per-account 的 `temp_<账号>/`，tdesktop 启动时**不一定建过**
	// （`Storage::Account` 只 mkpath 了 `_basePath`）。`QFile::open` 不会自己
	// 建目录，`DocumentData::save` 那一支也不会 —— 不建就是"每张图都落盘失败"。
	QDir().mkpath(tempFolder());

	const auto weak = weak_from_this();

	// 进度 / 完成 / 失败推的是同一个流，事件本身分不出是哪种，
	// 所以统一进 handleXxxProgress 里看实时状态（和 TaskSinkDownload 一个套路）。
	_session->data().photoLoadProgress()
		| rpl::on_next([weak](not_null<PhotoData*> photo) {
			if (const auto strong = weak.lock()) {
				strong->handlePhotoProgress(photo);
			}
		}, _lifetime);

	_session->data().documentLoadProgress()
		| rpl::on_next([weak](not_null<DocumentData*> document) {
			if (const auto strong = weak.lock()) {
				strong->handleDocumentProgress(document);
			}
		}, _lifetime);

	// 会话销毁（退出登录 / 账号被删）时收尾，避免定时器和订阅悬着。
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
	_poll.setCallback([weak] {
		if (const auto strong = weak.lock()) {
			strong->pollThumbnail();
		}
	});

	loadNext();
}

void Exporter::loadNext() {
	if (_finished) {
		return;
	} else if (_index + 1 >= int(_jobs.size())) {
		writeDocx();
		return;
	}
	++_index;

	auto &job = _jobs[_index];
	job.path = tempPath(_index);
	_watchdog.callOnce(kMediaTimeout);

	const auto origin = Data::FileOrigin(job.item->fullId());
	if (job.emoji) {
		// 自定义 emoji / 贴纸的静态图在收集阶段就取好了（这时它正显示在
		// 聊天里，缩略图必然在缓存里）。这里是同步写盘，没有异步进度流。
		settleCurrent(!job.emojiImage.isNull()
			&& SaveImageFile(job.emojiImage, job.path));
	} else if (job.video) {
		// 视频本体不落盘，只要缩略图（和 tg-ff 的 thumbnailPath 口径一致）。
		job.documentMedia = job.document->activeMediaView();
		if (!job.documentMedia) {
			job.documentMedia = job.document->createMediaView();
		}
		job.documentMedia->videoThumbnailWanted(origin);

		// 缩略图经常已经随消息一起下过了，先看一眼缓存再决定要不要轮询。
		const auto ready = job.documentMedia->videoThumbnailContent();
		if (!ready.isEmpty()) {
			settleThumbnail(ready);
		} else {
			_pollStarted = crl::now();
			_poll.callEach(kThumbnailPollInterval);
		}
	} else if (job.document) {
		job.previousLocation = job.document->location();
		job.document->save(origin, job.path, LoadFromCloudOrLocal, false);

		// 文档已经在缓存里时 save() 是同步拷贝，返回时 loading() 已经是 false，
		// 之后不会再有任何进度事件 —— 必须立刻结算，否则这一张永远挂着。
		if (!job.document->loading()) {
			handleDocumentProgress(job.document);
		}
	} else if (job.photo) {
		// PhotoData 没有 save(toFile)，只能"先加载进缓存，再自己写文件"。
		// media view 必须在这里持住：下载过程中别处可能把它换掉。
		job.photoMedia = job.photo->activeMediaView();
		if (!job.photoMedia) {
			job.photoMedia = job.photo->createMediaView();
		}

		// ## 必须先 clearFailed
		// `LoadCloudFile` 开头有一段：
		//     if (file.flags & CloudFile::Flag::Failed) return;
		// 也就是说这张图**一旦下载失败过一次**（在频道里划过去时网络抖一下
		// 就够了），之后无论调用多少次 `load()` 都直接返回、什么也不做，
		// `loading()` 一直是 false，我们这边就只能拿到空字节 —— 表现就是
		// "这条消息的图片永远导不出来，换几次都一样"。
		// 用户点导出是主动重试，必须先把失败标记清掉。官方「保存到磁盘」
		// （`PhotoSaveClickHandler`）就是 `clearFailed()` 再 `load()`。
		job.photo->clearFailed(Data::PhotoSize::Large);

		// 第三个参数是 `autoLoading`：这是用户主动发起的导出，不是自动加载，
		// 传 false。
		job.photo->load(origin, LoadFromCloudOrLocal, false);

		if (!job.photo->loading()) {
			handlePhotoProgress(job.photo);
		}
	} else {
		settleCurrent(false);
	}
}

void Exporter::handlePhotoProgress(not_null<PhotoData*> photo) {
	if (_finished || _index < 0 || _index >= int(_jobs.size())) {
		return;
	}
	auto &job = _jobs[_index];
	if (job.photo != photo || job.settled) {
		return;
	} else if (photo->loading()) {
		_watchdog.callOnce(kMediaTimeout);
		return;
	}
	job.settled = true;

	// loading 变 false 有三种可能：下完了、被取消了、失败了。事件分不出来。
	//
	// ## 照片多一道：加载进缓存 ≠ 写到磁盘
	// `PhotoData::load()` 只把图放进内存/缓存，**从来不落盘** —— 它没有
	// `save(toFile)` 那种接口，必须自己写文件。
	// 这里曾经只检查 `QFileInfo(job.path).exists()`，而那个文件根本没人创建，
	// 所以"整条消息只有图片"时必然判失败（有一张文档能下成功，就掩盖了）。
	//
	// 也不再用 `PhotoMedia::saveToFile()`：它只认 Large，拿不到就 false。
	// 见 `savePhotoFile()`。
	if (photo->cancelled()) {
		// 取消/失败下来的字节多半是残的，写进 docx 只会得到一张坏图，
		// 宁可计一笔失败。
		LOG(QStringLiteral("FF docx: photo download cancelled"));
		settleCurrent(false);
		return;
	}
	settleCurrent(savePhotoFile(job));
}

bool Exporter::savePhotoFile(Job &job) {
	if (!job.photoMedia) {
		return false;
	}
	// 从大到小试。`PhotoMedia` 内部有 goodFor 逻辑，`image(Small)` 可能
	// 返回的其实是 Large，所以这个顺序同时也是"能拿到的最好质量优先"。
	const auto sizes = {
		Data::PhotoSize::Large,
		Data::PhotoSize::Small,
		Data::PhotoSize::Thumbnail,
	};

	// 1) 原始字节：不重编码，质量和体积都最好。
	for (const auto size : sizes) {
		const auto bytes = job.photoMedia->imageBytes(size);
		if (bytes.isEmpty()) {
			continue;
		}
		auto file = QFile(job.path);
		const auto opened = file.open(QIODevice::WriteOnly);
		// 打开失败时的 errorString 是关键证据：路径不存在 / 无权限 / 磁盘满
		// 三种情况的修法完全不同，只记路径根本分不出来（"图片进不去 docx"
		// 这个 bug 就是靠这一行才定位到临时目录用错的）。
		const auto openError = opened ? QString() : file.errorString();
		const auto written = opened
			&& (file.write(bytes) == bytes.size())
			&& file.flush();
		file.close();
		if (!written) {
			// 能拿到字节却写不进去 ⇒ 磁盘/权限/路径问题，换尺寸也没用。
			LOG(QStringLiteral(
				"FF docx: photo write failed, path=%1, error=%2")
				.arg(job.path)
				.arg(openError));
			return false;
		}
		if (QImageReader(job.path).canRead()) {
			return true;
		}
		// 写下去了但不是图 —— 视频照片走的就是这条（`imageBytes` 给的是 mp4）。
		// 不直接认输，往下用解码后的图再试。
		LOG(QStringLiteral(
			"FF docx: photo bytes are not an image, size=%1, retry decoded"
		).arg(int(size)));
		break;
	}

	// 2) 退回内存里已经解码的图。
	for (const auto size : sizes) {
		const auto image = job.photoMedia->image(size);
		if (!image) {
			continue;
		}
		const auto &original = image->original();

		// `Image(QImage&&)` 收到空图时会退回 1x1 的 `Empty()` 占位 ——
		// 那不是原图，存进去只会得到一张透明小点，比没有更糟。
		if (original.isNull()
			|| (original.width() <= 1 && original.height() <= 1)) {
			continue;
		}
		if (SaveImageFile(original, job.path)) {
			return true;
		}
	}

	// 到这儿说明三个尺寸的字节和解码结果全都拿不到。把这几个数字记下来，
	// 下次用户报"图片处理不了"时能直接看出卡在哪一级，不用猜。
	LOG(QStringLiteral(
		"FF docx: photo unavailable, failed=%1 largeBytes=%2 smallBytes=%3 "
		"thumbBytes=%4")
		.arg(job.photo
			? job.photo->failed(Data::PhotoSize::Large)
			: false)
		.arg(job.photoMedia->imageBytes(Data::PhotoSize::Large).size())
		.arg(job.photoMedia->imageBytes(Data::PhotoSize::Small).size())
		.arg(job.photoMedia->imageBytes(Data::PhotoSize::Thumbnail).size()));
	return false;
}

void Exporter::handleDocumentProgress(not_null<DocumentData*> document) {
	if (_finished || _index < 0 || _index >= int(_jobs.size())) {
		return;
	}
	auto &job = _jobs[_index];
	if (job.document != document || job.settled) {
		return;
	} else if (document->loading()) {
		_watchdog.callOnce(kMediaTimeout);
		return;
	}
	job.settled = true;

	const auto info = QFileInfo(job.path);
	const auto saved = info.exists() && (info.size() > 0);
	const auto ok = saved && !document->cancelled();
	if (!ok) {
		// 用户报"图片处理不了"时，这几行能直接看出是没下来、还是下来了但空文件。
		LOG(QStringLiteral(
			"FF docx: document not saved, name=%1 exists=%2 size=%3 "
			"cancelled=%4")
			.arg(document->filename())
			.arg(info.exists())
			.arg(info.size())
			.arg(document->cancelled()));
	}
	settleCurrent(ok);
}

void Exporter::pollThumbnail() {
	if (_finished || _index < 0 || _index >= int(_jobs.size())) {
		return;
	}
	auto &job = _jobs[_index];
	if (!job.video || job.settled) {
		_poll.cancel();
		return;
	}

	const auto content = job.documentMedia
		? job.documentMedia->videoThumbnailContent()
		: QByteArray();
	if (!content.isEmpty()) {
		_poll.cancel();
		settleThumbnail(content);
	} else if (crl::now() - _pollStarted > kThumbnailTimeout) {
		// 缩略图很小，15 秒还没到基本就是拿不到了，跳过这张别拖住整个导出。
		_poll.cancel();
		settleCurrent(false);
	}
}

void Exporter::settleThumbnail(const QByteArray &content) {
	auto &job = _jobs[_index];
	auto file = QFile(job.path);
	const auto written = file.open(QIODevice::WriteOnly)
		&& (file.write(content) == content.size())
		&& file.flush();
	file.close();
	settleCurrent(written);
}

void Exporter::settleCurrent(bool ok) {
	_watchdog.cancel();
	_poll.cancel();
	if (_finished || _index < 0 || _index >= int(_jobs.size())) {
		return;
	}
	auto &job = _jobs[_index];
	job.settled = true;
	// 把 save() 改掉的 location 还原（见 Job::previousLocation）。
	// docx writer 读的是 `job.path` 这个临时文件，不依赖 location，
	// 而临时文件要到 finish() 才删，所以这里还原来得及。
	if (job.document && !job.emoji) {
		job.document->setLocation(job.previousLocation);
	}
	if (!job.counted) {
		job.counted = true;
		job.succeeded = ok;
		if (!ok) {
			++_failedMedia;
		}
	}

	// 延后一拍再走下一张：settleCurrent 可能正站在 save()/load() 的回调栈上，
	// 直接递归会把栈越堆越深。
	_timer.callOnce(0);
}

bool Exporter::normalizeImage(const QString &path, Docx::Image &image) {
	auto reader = QImageReader(path);

	// `format()` 对没有可信后缀的文件（我们的临时文件全是 .bin）会按
	// magic bytes 嗅探，正好是我们要的"真实格式"。
	const auto format = reader.format().toLower();
	if (DocxFriendlyFormat(format)) {
		image.path = path;
		const auto size = reader.size();
		if (size.isValid()) {
			image.width = size.width();
			image.height = size.height();
		}
		return true;
	}

	// 走到这里说明是 docx 不认的格式。Telegram 照片的原始字节经常是
	// webp —— `PhotoMedia::saveToFile()` 写的就是服务端那一份。
	//
	// Qt 侧静态链了 QWebpPlugin_init（见 cmake/external/qt/CMakeLists.txt），
	// 所以这里能解。解不出来就认输，交给 writer 计进 imagesSkipped。
	reader.setAutoTransform(true);
	const auto decoded = reader.read();
	if (decoded.isNull()) {
		return false;
	}

	// 转成什么格式有讲究，见 `SaveImageFile()`：没有 alpha 的一律 JPEG，
	// 有 alpha 的才 PNG。扩展名要和内容对上，writer 就不用再嗅探。
	const auto png = decoded.hasAlphaChannel();
	const auto converted = convertedPath(int(_converted.size()), png);
	if (!SaveImageFile(decoded, converted)) {
		QFile::remove(converted);
		return false;
	}
	_converted.push_back(converted);

	image.path = converted;
	image.width = decoded.width();
	image.height = decoded.height();
	return true;
}

void Exporter::writeDocx() {
	// 按消息里的实际顺序铺块：文字段照抄，图片段填 job 落下来的临时文件。
	// 失败的图不生成块（它已经计入 _failedMedia），但前后文字的位置不变。
	auto content = Docx::Content();
	auto hasText = false;
	auto availableImages = 0;
	auto textLength = 0;
	for (const auto &segment : _segments) {
		if (segment.type == Segment::Type::Text) {
			hasText = hasText || !segment.text.trimmed().isEmpty();
			textLength += segment.text.size();
			content.blocks.push_back({
				Docx::Block::Type::Text,
				segment.text,
				Docx::Image(),
			});
			continue;
		}
		const auto jobIndex = segment.jobIndex;
		if (jobIndex < 0
			|| jobIndex >= int(_jobs.size())
			|| !_jobs[jobIndex].succeeded) {
			continue;
		}
		++availableImages;
		const auto &job = _jobs[jobIndex];
		auto image = Docx::Image();
		if (!normalizeImage(job.path, image)) {
			// Qt 都解不了：原样交给 writer，由它把这张计入 imagesSkipped，
			// 至少用户会被告知"有几张没能嵌进去"。
			image.path = job.path;
		}
		// emoji 内联在文字行里（不单独占段）；照片仍然是独立段落。
		image.inlined = job.emoji;
		content.blocks.push_back({
			Docx::Block::Type::Image,
			QString(),
			std::move(image),
		});
	}

	// 一张图都没下下来、正文也是空的（比如只有一张图的消息下载失败），
	// 就别给用户一个空文档了，直接报失败。
	if (!hasText && !availableImages) {
		finish(false, QString());
		return;
	}

	const auto result = Docx::Write(_target, content);

	// 没嵌进去的图片有两拨，得加在一起看：
	//   1. `result.imagesSkipped`：临时文件在，但 writer 认不出格式；
	//   2. `_failedMedia`：连临时文件都没下来（超时 / 取消 / 各级尺寸都拿不到）。
	// 只看 `ok` 就会报"导出成功" —— 用户拿到一个没图的文档，还以为图片在别处。
	LOG(QStringLiteral(
		"FF docx: done, jobs=%1 images=%2 failed=%3 written=%4 skipped=%5 "
		"textLen=%6")
		.arg(int(_jobs.size()))
		.arg(availableImages)
		.arg(_failedMedia)
		.arg(result.imagesWritten)
		.arg(result.imagesSkipped)
		.arg(textLength));

	finish(
		result.ok,
		result.error,
		result.imagesWritten,
		result.imagesSkipped + _failedMedia);
}

void Exporter::cleanup() {
	for (const auto &job : _jobs) {
		if (!job.path.isEmpty()) {
			QFile::remove(job.path);
		}
	}
	for (const auto &path : _converted) {
		QFile::remove(path);
	}
	_converted.clear();
}

void Exporter::finish(
		bool ok,
		const QString &error,
		int imagesWritten,
		int imagesSkipped) {
	if (_finished) {
		return;
	}
	_finished = true;
	_watchdog.cancel();
	_poll.cancel();
	_timer.cancel();
	_lifetime.destroy();
	cleanup();

	const auto strong = _controller.get();
	if (strong) {
		if (!ok && !error.isEmpty()) {
			strong->showToast(error);
		} else if (!ok) {
			strong->showToast(tr::lng_ff_export_failed(tr::now));
		} else if (imagesSkipped > 0) {
			// 部分成功：文档写出来了，但有图没进去。必须说清楚 ——
			// 不然用户会以为图片在文档里某处，翻半天找不到。
			strong->showToast(
				tr::lng_ff_export_partial(tr::now)
					.arg(imagesWritten)
					.arg(imagesSkipped));
		} else {
			strong->showToast(tr::lng_ff_export_done(tr::now));
		}
	}

	// 最后一句：把自持引用移进局部变量，函数返回时销毁自己。
	// 此时栈上要么是 timer / watchdog 回调的 strong，要么是 session
	// lifetime 回调的 strong，都不会再碰 this 的成员。
	auto keep = std::move(_self);
}

// ---- 收集 ----------------------------------------------------------------

void AppendTextSegment(const QString &text, std::vector<Segment> &segments) {
	if (text.trimmed().isEmpty()) {
		return;
	}
	segments.push_back({ Segment::Type::Text, text, -1 });
}

// 自定义 emoji / 贴纸在 docx 里只能放静态图：TGS 是 gzip 的 Lottie，
// WebM 是视频，Word 都不认。`getStickerSmall()` 对动画贴纸返回的就是
// 服务端那张 WebP 预览，正好够用；没加载好就返回空，调用方退回文本里的
// emoji 字符（writer 会给它加 emoji 字体）。
[[nodiscard]] QImage EmojiImage(not_null<DocumentData*> document) {
	auto media = document->activeMediaView();
	if (!media) {
		media = document->createMediaView();
	}
	media->checkStickerSmall();
	const auto image = media->getStickerSmall();
	if (!image) {
		return QImage();
	}
	const auto &original = image->original();
	// `Image(QImage&&)` 收到空图会退回 1x1 的 Empty() 占位 ——
	// 存进去是个透明小点，比没有更糟。
	if (original.isNull()
		|| (original.width() <= 1 && original.height() <= 1)) {
		return QImage();
	}
	return original;
}

void AppendEmojiJob(
		not_null<HistoryItem*> item,
		not_null<DocumentData*> document,
		QImage image,
		std::vector<Segment> &segments,
		std::vector<Job> &jobs) {
	jobs.push_back({
		item, nullptr, document, QString(), nullptr, nullptr, false, false
	});
	auto &job = jobs.back();
	job.emoji = true;
	job.emojiImage = std::move(image);
	segments.push_back({
		Segment::Type::Image,
		QString(),
		int(jobs.size()) - 1,
	});
}

void CollectText(
		not_null<HistoryItem*> item,
		std::vector<Segment> &segments,
		std::vector<Job> &jobs) {
	const auto &withEntities = item->originalText();
	const auto &body = withEntities.text;
	if (body.trimmed().isEmpty()) {
		return;
	}

	// ## 自定义 emoji 换成**内联**图片（§8.96）
	//
	// `EntityType::CustomEmoji` 覆盖的正文是标准 Unicode emoji（服务端保证
	// 降级显示），但聊天里显示的是自定义贴纸图。为了 docx 和消息一致，
	// 把每个 CustomEmoji 换成静态预览图，并标记成**内联**（`Image::inlined`）
	// —— 塞进当前文字段落、和文字同一行，不再单独占一段。
	//
	// 以前没标记内联，图片走 `AppendImageParagraph` 独立成段 ⇒ 每个 emoji
	// 占一整行，和消息里"emoji 在文字行首"完全不一致。
	//
	// 取不到图就保留文本里那个 emoji 字符，writer 会用 emoji 字体渲染。
	auto position = qsizetype(0);
	for (const auto &entity : withEntities.entities) {
		const auto offset = qsizetype(entity.offset());
		if (entity.type() != EntityType::CustomEmoji
			|| offset < position
			|| offset >= body.size()) {
			continue;
		}
		const auto length = std::min(
			qsizetype(entity.length()),
			body.size() - offset);
		AppendTextSegment(body.mid(position, offset - position), segments);

		const auto id = Data::ParseCustomEmojiData(entity.data());
		// `Session::document()` 返回 not_null，取 .get() 才能和 nullptr 做三元。
		const auto document = id
			? item->history()->owner().document(id).get()
			: nullptr;
		const auto image = document ? EmojiImage(document) : QImage();
		if (!image.isNull()) {
			AppendEmojiJob(item, document, image, segments, jobs);
		} else {
			AppendTextSegment(body.mid(offset, length), segments);
		}
		position = offset + length;
	}
	AppendTextSegment(body.mid(position), segments);
}

void CollectMedia(
		not_null<HistoryItem*> item,
		std::vector<Segment> &segments,
		std::vector<Job> &jobs) {
	const auto media = item->media();
	if (!media) {
		return;
	}
	const auto pushMedia = [&](Job job) {
		jobs.push_back(std::move(job));
		segments.push_back({
			Segment::Type::Image,
			QString(),
			int(jobs.size()) - 1,
		});
	};
	if (const auto photo = media->photo()) {
		if (!photo->isNull()) {
			pushMedia({
				item, photo, nullptr, QString(), nullptr, nullptr, false, false
			});
		}
	} else if (const auto document = media->document()) {
		if (document->isNull()) {
			return;
		}
		// 贴纸要先判：静态 webp 贴纸也满足 isImage()，先走 isImage() 会把
		// 整张动画/贴纸原样落盘，docx _writer 不认 tgs/webm，反而丢图。
		if (document->sticker()) {
			// 单独发出来的 emoji / 贴纸消息 —— 以前完全被忽略。
			const auto image = EmojiImage(document);
			if (!image.isNull()) {
				AppendEmojiJob(item, document, image, segments, jobs);
			}
		} else if (document->isImage()) {
			pushMedia({
				item, nullptr, document, QString(), nullptr, nullptr, false, false
			});
		} else if (document->isVideoFile() && document->hasVideoThumbnail()) {
			// 视频只取缩略图，和 tg-ff 的 thumbnailPath 一致。
			pushMedia({
				item, nullptr, document, QString(), nullptr, nullptr, true, false
			});
		}
	}
}

void Collect(
		not_null<HistoryItem*> item,
		std::vector<Segment> &segments,
		std::vector<Job> &jobs) {
	// Telegram 里图在上、说明在下：先媒体，后 caption。
	CollectMedia(item, segments, jobs);
	CollectText(item, segments, jobs);
}

} // namespace

void ShowDocx(
		not_null<Window::SessionController*> controller,
		FullMsgId itemId) {
	const auto item = controller->session().data().message(itemId);
	if (!item) {
		return;
	}

	// 相册按整组导出：tdesktop 里一条消息只是相册里的一张，
	// caption 通常挂在第一张上，只导一张会得到"图没有字"或"字没有图"。
	auto segments = std::vector<Segment>();
	auto jobs = std::vector<Job>();
	const auto owner = &item->history()->owner();
	if (const auto group = owner->groups().find(item)) {
		for (const auto &grouped : group->items) {
			Collect(grouped, segments, jobs);
		}
	} else {
		Collect(item, segments, jobs);
	}

	const auto hasText = std::any_of(
		segments.begin(),
		segments.end(),
		[](const Segment &segment) {
			return segment.type == Segment::Type::Text
				&& !segment.text.trimmed().isEmpty();
		});
	if (!hasText && jobs.empty()) {
		controller->showToast(tr::lng_ff_export_empty(tr::now));
		return;
	}

	FileDialog::GetWritePath(
		Core::App().getFileDialogParent(),
		tr::lng_ff_export_caption(tr::now),
		tr::lng_ff_export_filter(tr::now),
		filedialogDefaultName(u"message"_q, u".docx"_q),
		crl::guard(controller.get(), [=](QString &&result) mutable {
			if (result.isEmpty()) {
				return;
			}
			// 落盘失败可能是路径不可写，这里先建一次目录，
			// 免得 docx writer 那边只报一句 QFile 的 errorString。
			const auto folder = QFileInfo(result).absoluteDir();
			if (!folder.exists()) {
				QDir().mkpath(folder.absolutePath());
			}
			std::make_shared<Exporter>(
				controller,
				std::move(result),
				std::move(segments),
				std::move(jobs))->start();
		}));
}

} // namespace MessageExport
} // namespace Ff
