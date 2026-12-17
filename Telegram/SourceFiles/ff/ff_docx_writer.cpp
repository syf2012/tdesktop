/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_docx_writer.h"

#include <QtCore/QByteArray>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

#include <algorithm>
#include <array>
#include <cstring>

namespace Ff {
namespace Docx {
namespace {

// ---- CRC32 ----------------------------------------------------------------

[[nodiscard]] const std::array<quint32, 256> &Crc32Table() {
	static const auto result = [] {
		auto table = std::array<quint32, 256>();
		for (auto i = 0; i != 256; ++i) {
			auto crc = quint32(i);
			for (auto bit = 0; bit != 8; ++bit) {
				crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
			}
			table[i] = crc;
		}
		return table;
	}();
	return result;
}

[[nodiscard]] quint32 Crc32(const QByteArray &data) {
	auto crc = 0xFFFFFFFFu;
	const auto &table = Crc32Table();
	for (const auto byte : data) {
		crc = table[(crc ^ quint8(byte)) & 0xFF] ^ (crc >> 8);
	}
	return crc ^ 0xFFFFFFFFu;
}

// ---- zip ------------------------------------------------------------------

// 2024-01-01 00:00:00 的 DOS 时间/日期。docx 的时间戳没人看，
// 固定值可以避免"同一份内容两次导出字节不同"，方便对比测试。
constexpr auto kDosTime = quint16(0);
constexpr auto kDosDate = quint16(22561);

void PutU16(QByteArray &out, quint16 value) {
	out.append(char(value & 0xFF));
	out.append(char((value >> 8) & 0xFF));
}

void PutU32(QByteArray &out, quint32 value) {
	out.append(char(value & 0xFF));
	out.append(char((value >> 8) & 0xFF));
	out.append(char((value >> 16) & 0xFF));
	out.append(char((value >> 24) & 0xFF));
}

// 只支持 stored（method = 0）的极简 zip writer。
//
// 不压缩的理由见头文件。这里连 minizip 都不碰，纯字节拼装，
// 所以它可以跟着 ff/tests 在没有 tdesktop 依赖的环境里跑。
class ZipWriter final {
public:
	bool open(const QString &path) {
		_file.setFileName(path);
		if (!_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			_error = _file.errorString();
			return false;
		}
		return true;
	}

	bool add(const QString &name, const QByteArray &data) {
		const auto raw = name.toUtf8();
		if (raw.size() > 0xFFFF) {
			_error = QStringLiteral("内部文件名过长，导出失败");
			return false;
		}
		const auto offset = quint32(_file.pos());
		const auto crc = Crc32(data);
		const auto size = quint32(data.size());

		auto header = QByteArray();
		PutU32(header, 0x04034B50);
		PutU16(header, 20);     // version needed to extract
		PutU16(header, 0x0800); // general purpose flag: UTF-8 names
		PutU16(header, 0);      // compression method: stored
		PutU16(header, kDosTime);
		PutU16(header, kDosDate);
		PutU32(header, crc);
		PutU32(header, size);   // compressed size == uncompressed size
		PutU32(header, size);
		PutU16(header, quint16(raw.size()));
		PutU16(header, 0);      // extra field length
		header.append(raw);

		if (_file.write(header) != header.size()) {
			return failWrite();
		}
		if (!data.isEmpty() && _file.write(data) != data.size()) {
			return failWrite();
		}
		_entries.push_back({ raw, crc, size, offset });
		return true;
	}

	bool close() {
		const auto centralOffset = quint32(_file.pos());
		auto central = QByteArray();
		for (const auto &entry : _entries) {
			PutU32(central, 0x02014B50);
			PutU16(central, 20); // version made by
			PutU16(central, 20); // version needed
			PutU16(central, 0x0800);
			PutU16(central, 0);
			PutU16(central, kDosTime);
			PutU16(central, kDosDate);
			PutU32(central, entry.crc);
			PutU32(central, entry.size);
			PutU32(central, entry.size);
			PutU16(central, quint16(entry.name.size()));
			PutU16(central, 0);  // extra
			PutU16(central, 0);  // comment
			PutU16(central, 0);  // disk number start
			PutU16(central, 0);  // internal attributes
			PutU32(central, 0);  // external attributes
			PutU32(central, entry.offset);
			central.append(entry.name);
		}
		if (!central.isEmpty() && _file.write(central) != central.size()) {
			return failWrite();
		}

		auto end = QByteArray();
		PutU32(end, 0x06054B50);
		PutU16(end, 0); // this disk
		PutU16(end, 0); // central directory disk
		PutU16(end, quint16(_entries.size()));
		PutU16(end, quint16(_entries.size()));
		PutU32(end, quint32(central.size()));
		PutU32(end, centralOffset);
		PutU16(end, 0); // comment length
		if (_file.write(end) != end.size()) {
			return failWrite();
		}
		_file.close();
		return true;
	}

	void abort() {
		_file.close();
	}

	[[nodiscard]] QString error() const {
		return _error;
	}

private:
	struct Entry {
		QByteArray name;
		quint32 crc = 0;
		quint32 size = 0;
		quint32 offset = 0;
	};

	bool failWrite() {
		if (_error.isEmpty()) {
			_error = _file.errorString();
		}
		return false;
	}

	QFile _file;
	std::vector<Entry> _entries;
	QString _error;

};

// ---- 图片 ----------------------------------------------------------------

// A4 正文宽度约 15.9cm，留点余量按 15cm 封顶。
constexpr auto kMaxImageWidthEmu = qint64(5400000);

// 1 像素 = 9525 EMU（96 DPI）。
constexpr auto kEmuPerPixel = qint64(9525);

constexpr auto kFallbackImageWidth = 800;
constexpr auto kFallbackImageHeight = 600;

struct Format {
	const char *extension = nullptr;
};

[[nodiscard]] Format FormatOfSuffix(const QString &path) {
	const auto suffix = QFileInfo(path).suffix();
	const auto equals = [&](const char *value) {
		return suffix.compare(QLatin1String(value), Qt::CaseInsensitive) == 0;
	};
	if (equals("jpg") || equals("jpeg")) {
		return { "jpeg" };
	} else if (equals("png")) {
		return { "png" };
	} else if (equals("gif")) {
		return { "gif" };
	} else if (equals("bmp")) {
		return { "bmp" };
	}
	return {};
}

// 后缀不可信 —— 导出链路里的临时文件统一是 .bin（照片原图可能是 jpg 也可能是
// png，事先不知道）。所以后缀认不出来时再看前几个字节。
[[nodiscard]] Format FormatOfBytes(const QByteArray &data) {
	const auto startsWith = [&](const char *magic, int size) {
		return data.size() >= size
			&& std::memcmp(data.constData(), magic, size) == 0;
	};
	if (startsWith("\xFF\xD8\xFF", 3)) {
		return { "jpeg" };
	} else if (startsWith("\x89PNG\r\n\x1A\n", 8)) {
		return { "png" };
	} else if (startsWith("GIF8", 4)) {
		return { "gif" };
	} else if (startsWith("BM", 2)) {
		return { "bmp" };
	}
	// webp / heic 这些 docx 不认，直接跳过。
	return {};
}

[[nodiscard]] Format FormatOf(const QString &path, const QByteArray &data) {
	const auto bySuffix = FormatOfSuffix(path);
	return bySuffix.extension ? bySuffix : FormatOfBytes(data);
}

struct Pending {
	QString zipName;
	QString extension;
	int width = 0;
	int height = 0;
	QByteArray data;
};

struct Placed {
	qint64 cx = 0;
	qint64 cy = 0;
};

[[nodiscard]] Placed PlaceImage(const Pending &pending) {
	auto width = pending.width > 0 ? pending.width : kFallbackImageWidth;
	auto height = pending.height > 0 ? pending.height : kFallbackImageHeight;
	auto cx = qint64(width) * kEmuPerPixel;
	auto cy = qint64(height) * kEmuPerPixel;
	if (cx > kMaxImageWidthEmu) {
		cy = cy * kMaxImageWidthEmu / cx;
		cx = kMaxImageWidthEmu;
	}
	return { cx, std::max(cy, kEmuPerPixel) };
}

// 内联 emoji 的高度：和正文行高差不多，略大一点点更清楚。
//
// 不能按原图尺寸走 —— 自定义 emoji 的静态预览图可能是 100~512px，
// 按 `PlaceImage` 缩放会撑满整页、把段落挤变形。固定 20px 高、宽按比例，
// 视觉上就是"文字里的一个小图标"。
constexpr auto kEmojiImageHeightPixels = 20;

[[nodiscard]] Placed PlaceEmojiImage(const Pending &pending) {
	auto width = pending.width > 0 ? pending.width : 1;
	auto height = pending.height > 0 ? pending.height : 1;
	const auto cy = qint64(kEmojiImageHeightPixels) * kEmuPerPixel;
	const auto cx = cy * width / height;
	return { std::max(cx, kEmuPerPixel), cy };
}

// ---- xml -----------------------------------------------------------------

[[nodiscard]] QByteArray BuildContentTypes(
		const std::vector<QString> &extensions) {
	auto xml = QStringLiteral(
		"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
		"<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/"
		"content-types\">"
		"<Default Extension=\"rels\" ContentType=\"application/"
		"vnd.openxmlformats-package.relationships+xml\"/>"
		"<Default Extension=\"xml\" ContentType=\"application/xml\"/>");
	for (const auto &extension : extensions) {
		// image/jpeg、image/png、image/gif、image/bmp 恰好都是 image/ + 扩展名。
		xml += QStringLiteral(
			"<Default Extension=\"%1\" ContentType=\"image/%1\"/>"
		).arg(extension);
	}
	xml += QStringLiteral(
		"<Override PartName=\"/word/document.xml\" ContentType=\"application/"
		"vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
		"</Types>");
	return xml.toUtf8();
}

[[nodiscard]] QByteArray BuildRootRels() {
	return QStringLiteral(
		"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
		"<Relationships xmlns=\"http://schemas.openxmlformats.org/package/"
		"2006/relationships\">"
		"<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/"
		"officeDocument/2006/relationships/officeDocument\" Target=\"word/"
		"document.xml\"/>"
		"</Relationships>").toUtf8();
}

[[nodiscard]] QByteArray BuildDocumentRels(
		const std::vector<Pending> &pending) {
	auto xml = QStringLiteral(
		"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
		"<Relationships xmlns=\"http://schemas.openxmlformats.org/package/"
		"2006/relationships\">");
	for (auto i = 0; i != int(pending.size()); ++i) {
		// Target 相对于 word/document.xml，所以去掉 word/ 前缀。
		xml += QStringLiteral(
			"<Relationship Id=\"rId%1\" Type=\"http://schemas.openxmlformats."
			"org/officeDocument/2006/relationships/image\" Target=\"%2\"/>"
		).arg(i + 1).arg(pending[i].zipName.mid(5));
	}
	xml += QStringLiteral("</Relationships>");
	return xml.toUtf8();
}

// ---- emoji ---------------------------------------------------------------

// 哪些字符要单独塞进 emoji 字体。
//
// 光把 emoji 的 UTF-8 写进 `<w:t>` 不够：docx 里没设 `w:rFonts` 时 Word 用
// 正文默认字体（Calibri / 宋体），这些字体没有 emoji 字形，表现就是
// "消息里的 emoji 没保存进 docx" —— 字节其实在，只是显示成空白/方框。
//
// - U+1F000..U+1FAFF 在 QString 里是 D83C..D83E 开头的代理对；
// - 0x2600..0x27BF 是杂项符号/装饰符号（✔ ✈ 等），多数系统也走 emoji 字体；
// - FE0E/FE0F（变体选择符）和 200D（ZWJ）必须和前后 emoji 留在同一个 run，
//   否则 👨‍👩‍👧 这种组合会被拆成几个独立图形。
[[nodiscard]] bool IsEmojiUnit(QChar ch) {
	const auto u = ch.unicode();
	// 代理对必须**整对**留在 emoji run 里。只认高代理项的话，低代理项
	// 会被切到普通 run，两边的孤立代理在 toUtf8() 时都被丢掉 ——
	// 表现正是"emoji 没保存进去"（XML 里那个 run 是空的）。
	if (u >= 0xD800 && u <= 0xDFFF) {
		return true;
	} else if (u >= 0x2600 && u <= 0x27BF) {
		return true;
	} else if (u == 0xFE0E || u == 0xFE0F || u == 0x200D) {
		return true;
	} else if (u == 0x00A9 || u == 0x00AE || u == 0x203C || u == 0x2049
		|| u == 0x2122 || u == 0x2139 || u == 0x3030 || u == 0x303D) {
		return true;
	}
	return false;
}

struct TextRun {
	QString text;
	bool emoji = false;
};

[[nodiscard]] std::vector<TextRun> SplitEmojiRuns(const QString &line) {
	auto result = std::vector<TextRun>();
	auto current = QString();
	auto currentEmoji = false;
	const auto flush = [&] {
		if (!current.isEmpty()) {
			result.push_back({ std::move(current), currentEmoji });
		}
	};
	for (const auto ch : line) {
		const auto emoji = IsEmojiUnit(ch);
		if (!current.isEmpty() && emoji != currentEmoji) {
			flush();
			current.clear();
		}
		current += ch;
		currentEmoji = emoji;
	}
	flush();
	return result;
}

// 单个文字 run。emoji 字符单独包一层 emoji 字体。
[[nodiscard]] QString TextRunXml(const TextRun &run) {
	auto result = QStringLiteral("<w:r>");
	if (run.emoji) {
		result += QStringLiteral(
			"<w:rPr><w:rFonts w:ascii=\"Segoe UI Emoji\" "
			"w:hAnsi=\"Segoe UI Emoji\" w:eastAsia=\"Segoe UI Emoji\" "
			"w:cs=\"Segoe UI Emoji\"/></w:rPr>");
	}
	result += QStringLiteral("<w:t xml:space=\"preserve\">")
		+ XmlEscape(run.text)
		+ QStringLiteral("</w:t></w:r>");
	return result;
}

void AppendImageParagraph(
		QString &out,
		const Pending &pending,
		const Placed &placed,
		int index) {
	out += QStringLiteral(
		"<w:p><w:pPr><w:jc w:val=\"center\"/></w:pPr><w:r><w:drawing>"
		"<wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\">"
		"<wp:extent cx=\"%1\" cy=\"%2\"/>"
		"<wp:docPr id=\"%3\" name=\"Picture %3\"/>"
		"<wp:cNvGraphicFramePr>"
		"<a:graphicFrameLocks noChangeAspect=\"1\"/>"
		"</wp:cNvGraphicFramePr>"
		"<a:graphic><a:graphicData uri=\"http://schemas.openxmlformats.org/"
		"drawingml/2006/picture\">"
		"<pic:pic>"
		"<pic:nvPicPr><pic:cNvPr id=\"0\" name=\"%5\"/><pic:cNvPicPr/>"
		"</pic:nvPicPr>"
		"<pic:blipFill><a:blip r:embed=\"rId%4\"/>"
		"<a:stretch><a:fillRect/></a:stretch></pic:blipFill>"
		"<pic:spPr><a:xfrm><a:off x=\"0\" y=\"0\"/>"
		"<a:ext cx=\"%1\" cy=\"%2\"/></a:xfrm>"
		"<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom></pic:spPr>"
		"</pic:pic></a:graphicData></a:graphic>"
		"</wp:inline></w:drawing></w:r></w:p>"
	).arg(placed.cx)
		.arg(placed.cy)
		.arg(index)
		.arg(index)   // rId 与图片下标一一对应，和 document.xml.rels 保持一致
		.arg(XmlEscape(pending.zipName.mid(11)));
}

// 内联图片 run：drawing 部分和 `AppendImageParagraph` 一样，但**不包 `<w:p>`**
// —— 由调用方塞进当前段落的 runs 里，和文字同一行。
[[nodiscard]] QString InlineImageRun(
		const Pending &pending,
		const Placed &placed,
		int index) {
	return QStringLiteral(
		"<w:r><w:drawing>"
		"<wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\">"
		"<wp:extent cx=\"%1\" cy=\"%2\"/>"
		"<wp:docPr id=\"%3\" name=\"Emoji %3\"/>"
		"<wp:cNvGraphicFramePr>"
		"<a:graphicFrameLocks noChangeAspect=\"1\"/>"
		"</wp:cNvGraphicFramePr>"
		"<a:graphic><a:graphicData uri=\"http://schemas.openxmlformats.org/"
		"drawingml/2006/picture\">"
		"<pic:pic>"
		"<pic:nvPicPr><pic:cNvPr id=\"0\" name=\"%5\"/><pic:cNvPicPr/>"
		"</pic:nvPicPr>"
		"<pic:blipFill><a:blip r:embed=\"rId%4\"/>"
		"<a:stretch><a:fillRect/></a:stretch></pic:blipFill>"
		"<pic:spPr><a:xfrm><a:off x=\"0\" y=\"0\"/>"
		"<a:ext cx=\"%1\" cy=\"%2\"/></a:xfrm>"
		"<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom></pic:spPr>"
		"</pic:pic></a:graphicData></a:graphic>"
		"</wp:inline></w:drawing></w:r>"
	).arg(placed.cx)
		.arg(placed.cy)
		.arg(index)
		.arg(index)
		.arg(XmlEscape(pending.zipName.mid(11)));
}

[[nodiscard]] QByteArray BuildDocumentXml(
		const Content &content,
		const std::vector<Pending> &pending,
		const std::vector<int> &blockToPending) {
	auto body = QString();
	if (!content.title.isEmpty()) {
		body += QStringLiteral(
			"<w:p><w:r><w:rPr><w:b/><w:sz w:val=\"32\"/></w:rPr>"
			"<w:t xml:space=\"preserve\">")
			+ XmlEscape(content.title)
			+ QStringLiteral("</w:t></w:r></w:p>");
	}
	// 当前段落的 runs。文字和**内联图片**（emoji）攒在同一段里，
	// 遇到换行或块级图片才 flush —— 这样 emoji 不会单独占一行。
	auto paragraph = QString();
	const auto flushParagraph = [&] {
		if (!paragraph.isEmpty()) {
			body += QStringLiteral("<w:p>") + paragraph + QStringLiteral("</w:p>");
			paragraph.clear();
		}
	};

	auto imageBlock = 0;
	for (const auto &block : content.blocks) {
		if (block.type == Block::Type::Text) {
			const auto lines = block.text.split(QLatin1Char('\n'));
			for (auto i = qsizetype(0); i != lines.size(); ++i) {
				const auto &line = lines[i];
				if (line.isEmpty()) {
					flushParagraph();
					// 空行也得留一个段落，否则连续空行会被 Word 吞掉。
					body += QStringLiteral("<w:p/>");
					continue;
				}
				for (const auto &run : SplitEmojiRuns(line)) {
					paragraph += TextRunXml(run);
				}
				if (i + 1 < lines.size()) {
					flushParagraph();
				}
			}
			continue;
		}
		// 有的图片在 Write() 里被跳过了（格式不认），它就没有 Pending。
		// blockToPending 用 -1 占位，这里跳过它，后面图片的 rId 仍按
		// pending 下标算，和 document.xml.rels 一一对应。
		const auto index = imageBlock < int(blockToPending.size())
			? blockToPending[imageBlock]
			: -1;
		++imageBlock;
		if (index < 0 || index >= int(pending.size())) {
			continue;
		}
		if (block.image.inlined) {
			// emoji：塞进当前段落，和文字同一行。
			paragraph += InlineImageRun(
				pending[index],
				PlaceEmojiImage(pending[index]),
				index + 1);
		} else {
			// 照片：独立成段。
			flushParagraph();
			AppendImageParagraph(
				body,
				pending[index],
				PlaceImage(pending[index]),
				index + 1);
		}
	}
	flushParagraph();

	const auto xml = QStringLiteral(
		"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
		"<w:document "
		"xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
		"xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/"
		"relationships\" "
		"xmlns:wp=\"http://schemas.openxmlformats.org/drawingml/2006/"
		"wordprocessingDrawing\" "
		"xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" "
		"xmlns:pic=\"http://schemas.openxmlformats.org/drawingml/2006/picture\""
		"><w:body>")
		+ body
		+ QStringLiteral(
			"<w:sectPr>"
			"<w:pgSz w:w=\"11906\" w:h=\"16838\"/>"
			"<w:pgMar w:top=\"1440\" w:right=\"1440\" w:bottom=\"1440\" "
			"w:left=\"1440\" w:header=\"851\" w:footer=\"992\" w:gutter=\"0\"/>"
			"</w:sectPr>"
			"</w:body></w:document>");
	return xml.toUtf8();
}

} // namespace

QString XmlEscape(const QString &value) {
	auto result = QString();
	result.reserve(value.size() + 16);
	for (const auto ch : value) {
		switch (ch.unicode()) {
		case u'&': result += QStringLiteral("&amp;"); break;
		case u'<': result += QStringLiteral("&lt;"); break;
		case u'>': result += QStringLiteral("&gt;"); break;
		case u'"': result += QStringLiteral("&quot;"); break;
		case u'\'': result += QStringLiteral("&apos;"); break;
		default:
			// XML 1.0 不接受 0x00-0x1F 里除 \t \n \r 以外的控制字符，
			// 遇到就丢掉，不然 Word 直接报"文档已损坏"。
			if (ch.unicode() < 0x20
				&& ch != u'\t'
				&& ch != u'\n'
				&& ch != u'\r') {
				break;
			}
			result += ch;
			break;
		}
	}
	return result;
}

Result Write(const QString &target, const Content &content) {
	auto zip = ZipWriter();
	if (!zip.open(target)) {
		return { false, zip.error() };
	}
	const auto fail = [&](const QString &error) {
		zip.abort();
		QFile::remove(target);
		return Result{ false, error };
	};

	// 先把图片读进内存，因为 [Content_Types].xml 必须先写、而它需要知道
	// 到底出现了哪些图片扩展名。图片本身是 jpeg/png，再 deflate 也压不动，
	// 全内存一次过在消息导出这个量级（一条消息最多一个相册）完全够用。
	auto pending = std::vector<Pending>();
	auto extensions = std::vector<QString>();
	auto blockToPending = std::vector<int>();
	auto skipped = 0;
	const auto skipBlock = [&] {
		++skipped;
		blockToPending.push_back(-1);
	};
	for (const auto &block : content.blocks) {
		if (block.type != Block::Type::Image) {
			continue;
		}
		const auto &image = block.image;
		auto file = QFile(image.path);
		if (!file.open(QIODevice::ReadOnly)) {
			skipBlock();
			continue;
		}
		auto data = file.readAll();
		if (data.isEmpty()) {
			skipBlock();
			continue;
		}
		const auto format = FormatOf(image.path, data);
		if (!format.extension) {
			// docx 只认 jpeg/png/gif/bmp。webp / heic 走到这里。
			//
			// **不要在这里静默丢掉**：Telegram 的照片很多是 webp
			// （`PhotoMedia::saveToFile()` 优先写服务端原始字节），
			// 丢掉之后用户拿到的是"有文字没图片"的文档。调用方靠
			// `imagesSkipped` 发现这件事并转成 PNG 重试。
			skipBlock();
			continue;
		}
		auto entry = Pending();
		entry.extension = QString::fromLatin1(format.extension);
		entry.zipName = QStringLiteral("word/media/image%1.%2")
			.arg(pending.size() + 1)
			.arg(entry.extension);
		entry.width = image.width;
		entry.height = image.height;
		entry.data = std::move(data);
		if (std::find(
				extensions.begin(),
				extensions.end(),
				entry.extension) == extensions.end()) {
			extensions.push_back(entry.extension);
		}
		blockToPending.push_back(int(pending.size()));
		pending.push_back(std::move(entry));
	}

	if (!zip.add(QStringLiteral("[Content_Types].xml"), BuildContentTypes(extensions))) {
		return fail(zip.error());
	} else if (!zip.add(QStringLiteral("_rels/.rels"), BuildRootRels())) {
		return fail(zip.error());
	} else if (!zip.add(
			QStringLiteral("word/document.xml"),
			BuildDocumentXml(content, pending, blockToPending))) {
		return fail(zip.error());
	} else if (!zip.add(
			QStringLiteral("word/_rels/document.xml.rels"),
			BuildDocumentRels(pending))) {
		return fail(zip.error());
	}
	for (const auto &entry : pending) {
		if (!zip.add(entry.zipName, entry.data)) {
			return fail(zip.error());
		}
	}
	if (!zip.close()) {
		return fail(zip.error());
	}
	return { true, QString(), int(pending.size()), skipped };
}

} // namespace Docx
} // namespace Ff
