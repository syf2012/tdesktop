/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_xlsx_reader.h"

#include <minizip/unzip.h>

#include <QtCore/QFile>
#include <QtCore/QStringList>
#include <QtCore/QXmlStreamReader>

#include <algorithm>
#include <array>
#include <memory>

// 这个文件**不用** tdesktop 的 `u"..."_q` 字面量：那是 base/basic_types.h 里的，
// 而本模块只依赖 QtCore + minizip，这样能单独链成 exe 做产物级验证
// （见 analize/_work/aTelegtam/build-ff-smoke.py）。ff_send_plan.cpp 同理。

namespace Ff {
namespace XlsxReader {
namespace {

// 单个 zip 条目的读取上限。sharedStrings 在几万行的表里也就几百 KB，
// 64MB 足够，超了当读失败 —— 免得一个畸形文件把内存吃光。
constexpr auto kMaxEntrySize = 64 * 1024 * 1024;

constexpr auto kChunkSize = 64 * 1024;

// ## 为什么自己给 minizip 一套 QFile 回调
// `unzOpen(path)` 走 `fopen`，路径要过 `QFile::encodeName`（Windows 上是
// 本地代码页）。中文文件名在 GBK 下没问题，但超出代码页的字符就 open 不了。
// 这里照 `storage/storage_folder_archive.cpp` 的做法，用 QFile 当后端 ——
// QFile 收 QString，路径全程不落 8 位编码。
class ZipSource {
public:
	explicit ZipSource(const QString &path)
	: _file(path) {
	}

	[[nodiscard]] bool open() {
		return _file.open(QIODevice::ReadOnly);
	}

	[[nodiscard]] zlib_filefunc64_def funcs() {
		auto result = zlib_filefunc64_def();
		result.opaque = this;
		result.zopen64_file = &ZipSource::Open;
		result.zread_file = &ZipSource::Read;
		result.zwrite_file = &ZipSource::Write;
		result.ztell64_file = &ZipSource::Tell;
		result.zseek64_file = &ZipSource::Seek;
		result.zclose_file = &ZipSource::Close;
		result.zerror_file = &ZipSource::Error;
		return result;
	}

private:
	voidpf openStream() {
		// 已经由 open() 打开了，这里只是把 this 交给 minizip 当 opaque。
		return _file.isOpen() ? this : nullptr;
	}

	uLong read(void *buf, uLong size) {
		const auto result = _file.read(static_cast<char*>(buf), size);
		return (result > 0) ? uLong(result) : 0;
	}

	uLong write(const void *, uLong) {
		// 只读打开，写回调永远不会被调用。
		return 0;
	}

	[[nodiscard]] ZPOS64_T tell() {
		return ZPOS64_T(_file.pos());
	}

	long seek(ZPOS64_T offset, int origin) {
		// 用 qint64 而不是 tdesktop 的 int64：本模块不依赖 base/basic_types.h。
		const auto position = (origin == ZLIB_FILEFUNC_SEEK_SET)
			? qint64(offset)
			: (origin == ZLIB_FILEFUNC_SEEK_CUR)
			? (_file.pos() + qint64(offset))
			: (_file.size() + qint64(offset));
		return _file.seek(position) ? 0 : -1;
	}

	int close() {
		_file.close();
		return 0;
	}

	[[nodiscard]] int error() {
		return (_file.error() == QFileDevice::NoError) ? 0 : -1;
	}

	static voidpf Open(voidpf opaque, const void *, int) {
		return static_cast<ZipSource*>(opaque)->openStream();
	}

	static uLong Read(voidpf opaque, voidpf, void *buf, uLong size) {
		return static_cast<ZipSource*>(opaque)->read(buf, size);
	}

	static uLong Write(voidpf opaque, voidpf, const void *buf, uLong size) {
		return static_cast<ZipSource*>(opaque)->write(buf, size);
	}

	static ZPOS64_T Tell(voidpf opaque, voidpf) {
		return static_cast<ZipSource*>(opaque)->tell();
	}

	static long Seek(voidpf opaque, voidpf, ZPOS64_T offset, int origin) {
		return static_cast<ZipSource*>(opaque)->seek(offset, origin);
	}

	static int Close(voidpf opaque, voidpf) {
		return static_cast<ZipSource*>(opaque)->close();
	}

	static int Error(voidpf opaque, voidpf) {
		return static_cast<ZipSource*>(opaque)->error();
	}

	QFile _file;

};

class Archive {
public:
	explicit Archive(const QString &path)
	: _source(std::make_unique<ZipSource>(path)) {
		if (_source->open()) {
			auto funcs = _source->funcs();
			_file = unzOpen2_64("", &funcs);
		}
	}
	~Archive() {
		if (_file) {
			unzClose(_file);
		}
	}
	Archive(const Archive &) = delete;
	Archive &operator=(const Archive &) = delete;

	[[nodiscard]] bool ok() const {
		return _file != nullptr;
	}

	[[nodiscard]] QByteArray Read(const QString &name) {
		if (!_file) {
			return {};
		}
		const auto encoded = name.toUtf8();
		// unzLocateFile 内部会先回到第一个条目，所以同一个 Archive 连续读
		// 多个文件是安全的。
		if (unzLocateFile(_file, encoded.constData(), 1) != UNZ_OK) {
			return {};
		}
		if (unzOpenCurrentFile(_file) != UNZ_OK) {
			return {};
		}
		auto result = QByteArray();
		auto buffer = std::array<char, kChunkSize>();
		auto failed = false;
		while (true) {
			const auto read = unzReadCurrentFile(
				_file,
				buffer.data(),
				uInt(buffer.size()));
			if (read < 0) {
				failed = true;
				break;
			} else if (read == 0) {
				break;
			}
			result.append(buffer.data(), read);
			if (result.size() > kMaxEntrySize) {
				failed = true;
				break;
			}
		}
		unzCloseCurrentFile(_file);
		if (failed) {
			result.clear();
		}
		return result;
	}

	[[nodiscard]] QStringList Entries() {
		auto result = QStringList();
		if (!_file || unzGoToFirstFile(_file) != UNZ_OK) {
			return result;
		}
		do {
			auto name = std::array<char, 1024>();
			if (unzGetCurrentFileInfo(
					_file,
					nullptr,
					name.data(),
					uLong(name.size()),
					nullptr,
					0,
					nullptr,
					0) != UNZ_OK) {
				break;
			}
			result.push_back(QString::fromUtf8(name.data()));
		} while (unzGoToNextFile(_file) == UNZ_OK);
		return result;
	}

private:
	std::unique_ptr<ZipSource> _source;
	unzFile _file = nullptr;

};

// xl/sharedStrings.xml → 下标即共享字符串序号。
//
// 一个 <si> 里可能是单个 <t>，也可能是多个 <r><t> 富文本片段，两路都拼起来。
[[nodiscard]] std::vector<QString> ParseSharedStrings(const QByteArray &xml) {
	auto result = std::vector<QString>();
	if (xml.isEmpty()) {
		return result;
	}
	auto reader = QXmlStreamReader(xml);
	auto current = QString();
	auto inItem = false;
	while (!reader.atEnd()) {
		reader.readNext();
		if (reader.isStartElement()) {
			if (reader.name() == QStringLiteral("si")) {
				current.clear();
				inItem = true;
			} else if (inItem && reader.name() == QStringLiteral("t")) {
				current += reader.readElementText();
			} else if (inItem && reader.name() == QStringLiteral("rPh")) {
				// 日文注音，不是单元格内容。
				reader.skipCurrentElement();
			}
		} else if (reader.isEndElement() && reader.name() == QStringLiteral("si")) {
			result.push_back(current);
			inItem = false;
		}
	}
	return result;
}

// "A12" → "A"。没有 r 属性（合法但不常见）时返回空串。
[[nodiscard]] QString ColumnOf(const QString &reference) {
	auto result = QString();
	for (const auto ch : reference) {
		if (!ch.isLetter()) {
			break;
		}
		result += ch;
	}
	return result.toUpper();
}

// 吃掉当前 <c>...</c>，返回它的文本值。
//
// t 属性决定怎么解释：
//   "s"          → <v> 是 sharedStrings 下标
//   "inlineStr"  → <is><t> 内联文本
//   "str"        → <v> 是公式的字符串结果
//   其它（含缺省）→ <v> 是数字原文
[[nodiscard]] QString ReadCell(
		QXmlStreamReader &reader,
		const std::vector<QString> &shared) {
	const auto type = reader.attributes().value(QStringLiteral("t")).toString();
	auto raw = QString();
	auto inlineText = QString();
	while (!reader.atEnd()) {
		reader.readNext();
		if (reader.isEndElement() && reader.name() == QStringLiteral("c")) {
			break;
		} else if (reader.isStartElement()) {
			if (reader.name() == QStringLiteral("v")) {
				raw = reader.readElementText();
			} else if (reader.name() == QStringLiteral("t")) {
				inlineText += reader.readElementText();
			}
		}
	}
	if (type == QStringLiteral("s")) {
		auto ok = false;
		const auto index = raw.toInt(&ok);
		return (ok && index >= 0 && index < int(shared.size()))
			? shared[index]
			: QString();
	} else if (type == QStringLiteral("inlineStr")) {
		return inlineText;
	}
	return raw;
}

// sheet xml → 按行号展开的第一列。
//
// 行号从 <row r="N"> 拿。Excel 会**省略**中间的空行（没有 <row> 元素），
// 所以不能按"第几个 row 元素"当下标 —— 必须按 r 属性补齐。
[[nodiscard]] std::vector<QString> ParseSheet(
		const QByteArray &xml,
		const std::vector<QString> &shared) {
	auto result = std::vector<QString>();
	if (xml.isEmpty()) {
		return result;
	}
	auto reader = QXmlStreamReader(xml);
	auto inRow = false;
	auto rowIndex = 0;
	auto nextRow = 1;
	auto taken = false;
	while (!reader.atEnd()) {
		reader.readNext();
		if (reader.isStartElement()) {
			if (reader.name() == QStringLiteral("row")) {
				const auto attribute = reader.attributes().value(QStringLiteral("r"));
				const auto parsed = attribute.toInt();
				rowIndex = (parsed > 0) ? parsed : nextRow;
				nextRow = rowIndex + 1;
				inRow = true;
				taken = false;
			} else if (inRow && reader.name() == QStringLiteral("c")) {
				const auto reference = reader.attributes()
					.value(QStringLiteral("r"))
					.toString();
				if (!taken && ColumnOf(reference) == QStringLiteral("A")) {
					taken = true;
					const auto value = ReadCell(reader, shared);
					if (int(result.size()) < rowIndex) {
						result.resize(rowIndex, QString());
					}
					result[rowIndex - 1] = value;
				} else {
					reader.skipCurrentElement();
				}
			}
		} else if (reader.isEndElement() && reader.name() == QStringLiteral("row")) {
			// 这一行可能整行没有 A 列（比如只有 B、C），但它在表格里存在，
			// 下标必须占位 —— 否则文案表会整体错行。
			if (int(result.size()) < rowIndex) {
				result.resize(rowIndex, QString());
			}
			inRow = false;
		}
	}
	return result;
}

[[nodiscard]] QString FirstSheetId(const QByteArray &workbook) {
	if (workbook.isEmpty()) {
		return QString();
	}
	auto reader = QXmlStreamReader(workbook);
	while (!reader.atEnd()) {
		reader.readNext();
		if (reader.isStartElement() && reader.name() == QStringLiteral("sheet")) {
			return reader.attributes().value(QStringLiteral("r:id")).toString();
		}
	}
	return QString();
}

[[nodiscard]] QString RelationshipTarget(
		const QByteArray &rels,
		const QString &id) {
	if (rels.isEmpty() || id.isEmpty()) {
		return QString();
	}
	auto reader = QXmlStreamReader(rels);
	while (!reader.atEnd()) {
		reader.readNext();
		if (reader.isStartElement() && reader.name() == QStringLiteral("Relationship")) {
			const auto attributes = reader.attributes();
			if (attributes.value(QStringLiteral("Id")) == id) {
				return attributes.value(QStringLiteral("Target")).toString();
			}
		}
	}
	return QString();
}

// 找首个 sheet 的 zip 条目路径。
//
// 优先走 workbook.xml + rels（sheet 被重命名 / 重排过也对）。
// 两步任一失败就退回"第一个 xl/worksheets/*.xml" —— 对只读表的场景够了。
[[nodiscard]] QString ResolveFirstSheet(Archive &zip) {
	const auto id = FirstSheetId(zip.Read(QStringLiteral("xl/workbook.xml")));
	const auto target = RelationshipTarget(
		zip.Read(QStringLiteral("xl/_rels/workbook.xml.rels")),
		id);
	if (!target.isEmpty()) {
		return target.startsWith(u'/')
			? target.mid(1)
			: QStringLiteral("xl/") + target;
	}
	auto candidates = QStringList();
	for (const auto &entry : zip.Entries()) {
		if (entry.startsWith(QStringLiteral("xl/worksheets/"))
			&& entry.endsWith(QStringLiteral(".xml"))) {
			candidates.push_back(entry);
		}
	}
	std::sort(candidates.begin(), candidates.end());
	return candidates.isEmpty() ? QString() : candidates.front();
}

} // namespace

std::vector<QString> ReadFirstColumn(const QString &path) {
	auto result = std::vector<QString>();
	if (path.isEmpty()) {
		return result;
	}
	auto zip = Archive(path);
	if (!zip.ok()) {
		// 不是 zip（老式 .xls / 文件损坏 / 路径不对）—— 当空表。
		return result;
	}
	const auto shared = ParseSharedStrings(
		zip.Read(QStringLiteral("xl/sharedStrings.xml")));
	const auto sheet = ResolveFirstSheet(zip);
	if (sheet.isEmpty()) {
		return result;
	}
	result = ParseSheet(zip.Read(sheet), shared);
	for (auto &row : result) {
		row = row.trimmed();
	}
	return result;
}

} // namespace XlsxReader
} // namespace Ff
