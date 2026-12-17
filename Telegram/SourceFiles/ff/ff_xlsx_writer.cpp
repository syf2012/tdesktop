/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_xlsx_writer.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>

#include <array>

namespace Ff {
namespace Xlsx {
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

// 增量版：sheet 是从临时文件流式读出来的，不能一次性拿到整块数据。
[[nodiscard]] quint32 Crc32Update(
		quint32 crc,
		const char *data,
		int size) {
	const auto &table = Crc32Table();
	for (auto i = 0; i != size; ++i) {
		crc = table[(crc ^ quint8(data[i])) & 0xFF] ^ (crc >> 8);
	}
	return crc;
}

// ---- zip ------------------------------------------------------------------

// 和 `ff_docx_writer` 同一套常量：固定 2024-01-01，让同一份内容两次导出
// 字节一致，方便对比。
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

	bool add(const QByteArray &name, const QByteArray &data) {
		const auto offset = quint32(_file.pos());
		const auto crc = Crc32Update(0xFFFFFFFFu, data.constData(), data.size())
			^ 0xFFFFFFFFu;
		const auto size = quint32(data.size());
		if (!writeHeader(name, crc, size, offset)) {
			return false;
		}
		if (!data.isEmpty() && _file.write(data) != data.size()) {
			return failWrite();
		}
		return true;
	}

	// 从一个已有文件搬进 zip 的一个条目。
	//
	// 两遍读：第一遍算 CRC 和大小（zip 的本地头里要写死这两个值），
	// 第二遍才真正拷贝。多一遍 IO 换掉 data descriptor（bit 3）那套写法，
	// 后者要多写 16 字节尾部 + 改中央目录标记，出错点更多。
	bool addFile(const QByteArray &name, const QString &source) {
		auto file = QFile(source);
		if (!file.open(QIODevice::ReadOnly)) {
			_error = file.errorString();
			return false;
		}
		auto crc = 0xFFFFFFFFu;
		auto size = quint32(0);
		auto buffer = QByteArray(64 * 1024, Qt::Uninitialized);
		while (true) {
			const auto read = file.read(buffer.data(), buffer.size());
			if (read < 0) {
				_error = file.errorString();
				return false;
			} else if (read == 0) {
				break;
			}
			crc = Crc32Update(crc, buffer.constData(), int(read));
			size += quint32(read);
		}
		crc ^= 0xFFFFFFFFu;

		const auto offset = quint32(_file.pos());
		if (!writeHeader(name, crc, size, offset)) {
			return false;
		}
		if (!file.seek(0)) {
			_error = file.errorString();
			return false;
		}
		auto copied = quint32(0);
		while (true) {
			const auto read = file.read(buffer.data(), buffer.size());
			if (read < 0) {
				_error = file.errorString();
				return false;
			} else if (read == 0) {
				break;
			}
			if (_file.write(buffer.constData(), read) != read) {
				return failWrite();
			}
			copied += quint32(read);
		}
		if (copied != size) {
			_error = QStringLiteral("写表过程中行列数变化，导出失败");
			return false;
		}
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

	bool writeHeader(
			const QByteArray &name,
			quint32 crc,
			quint32 size,
			quint32 offset) {
		if (name.size() > 0xFFFF) {
			_error = QStringLiteral("内部文件名过长，导出失败");
			return false;
		}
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
		PutU16(header, quint16(name.size()));
		PutU16(header, 0);      // extra field length
		header.append(name);
		if (_file.write(header) != header.size()) {
			return failWrite();
		}
		_entries.push_back({ name, crc, size, offset });
		return true;
	}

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

// ---- 固定部件 -------------------------------------------------------------

// Excel 要的那几个 xml。全部是常量，没有一处依赖用户数据。
constexpr auto kContentTypes = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/></Types>)";

constexpr auto kRootRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)";

// 工作表名要插进 workbook.xml，所以拆成头尾两段。
constexpr auto kWorkbookHead = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name=")";

constexpr auto kWorkbookTail = R"(" sheetId="1" r:id="rId1"/></sheets></workbook>)";

// Excel 对工作表名的限制：1..31 字符，不能含 : \ / ? * [ ]。
// 越界的换空格、超长的截断 —— 不然 Excel 会说文件已损坏。
[[nodiscard]] QByteArray SheetName(const QString &name) {
	auto cleaned = QString();
	for (const auto &ch : name) {
		cleaned.append((ch == u':' || ch == u'\\' || ch == u'/'
			|| ch == u'?' || ch == u'*'
			|| ch == u'[' || ch == u']')
			? u' '
			: ch);
	}
	cleaned = cleaned.trimmed();
	if (cleaned.isEmpty()) {
		cleaned = QStringLiteral("Sheet1");
	}
	if (cleaned.size() > 31) {
		cleaned = cleaned.left(31);
	}
	return XmlEscape(cleaned);
}

constexpr auto kWorkbookRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/></Relationships>)";

// 最小样式表：一个字体、两个填充（Excel 要求 gray125 必须存在，
// 少了它有的版本会直接报"无法读取的内容"）、一个边框、一个默认 cellXfs。
constexpr auto kStyles = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><fonts count="1"><font><sz val="11"/><name val="Calibri"/></font></fonts><fills count="2"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill></fills><borders count="1"><border/></borders><cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs><cellXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/></cellXfs></styleSheet>)";

constexpr auto kSheetPrologue = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetData>)";

constexpr auto kSheetEpilogue = R"(</sheetData></worksheet>)";

} // namespace

QByteArray ColumnName(int index) {
	// 0 → A ... 25 → Z, 26 → AA。Excel 是 26 进制但没有 0，
	// 所以每轮先减一。
	auto result = QByteArray();
	auto value = index;
	do {
		result.prepend(char('A' + (value % 26)));
		value = value / 26 - 1;
	} while (value >= 0);
	return result;
}

QByteArray XmlEscape(const QString &value) {
	auto result = QByteArray();
	result.reserve(value.size());
	for (const auto &ch : value) {
		const auto code = ch.unicode();
		switch (code) {
		case u'&': result.append("&amp;"); break;
		case u'<': result.append("&lt;"); break;
		case u'>': result.append("&gt;"); break;
		case u'"': result.append("&quot;"); break;
		case u'\'': result.append("&apos;"); break;
		case u'\t':
		case u'\n':
		case u'\r': result.append(QString(ch).toUtf8()); break;
		default:
			// XML 1.0 不接受 0x00-0x1F（除上面三个）和 0xFFFE/0xFFFF。
			// 不过滤的话 Excel 打开会说"文档已损坏"，而且很难定位到是哪一行。
			if (code >= 0x20 && code != 0xFFFE && code != 0xFFFF) {
				result.append(QString(ch).toUtf8());
			}
			break;
		}
	}
	return result;
}

Writer::Writer() = default;

Writer::~Writer() {
	// 析构时还开着临时文件 = 调用方忘了 finish()/cancel()。
	// 这里只负责清理，不生成产物 —— 半截的 xlsx 比没有更糟。
	if (_sheet.isOpen()) {
		cancel();
	}
}

bool Writer::begin(
		const QString &target,
		const QString &sheetName,
		const std::vector<QString> &headers) {
	if (_sheet.isOpen()) {
		_lastError = QStringLiteral("writer already started");
		return false;
	}
	_target = target;
	_sheetName = SheetName(sheetName);
	_columns = int(headers.size());

	const auto folder = QFileInfo(target).absolutePath();
	if (!folder.isEmpty() && !QDir().mkpath(folder)) {
		_lastError = QStringLiteral("could not create target folder");
		return false;
	}

	// 临时文件放目标旁边（同一分区），收尾时再搬进 zip。
	_tempPath = target + QStringLiteral(".sheet.tmp");
	_sheet.setFileName(_tempPath);
	if (!_sheet.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		_lastError = _sheet.errorString();
		return false;
	}
	if (!writePrologue()) {
		cancel();
		return false;
	}
	if (!headers.empty() && !appendRow(headers)) {
		cancel();
		return false;
	}
	return true;
}

bool Writer::addRow(const std::vector<QString> &cells) {
	if (!_sheet.isOpen()) {
		_lastError = QStringLiteral("writer is not started");
		return false;
	}
	return appendRow(cells);
}

bool Writer::finish() {
	if (!_sheet.isOpen()) {
		_lastError = QStringLiteral("writer is not started");
		return false;
	}
	const auto epilogue = QByteArray(kSheetEpilogue);
	if (_sheet.write(epilogue) != epilogue.size()) {
		_lastError = _sheet.errorString();
		return false;
	}
	_sheet.close();

	auto zip = ZipWriter();
	if (!zip.open(_target)) {
		_lastError = zip.error();
		return false;
	}
	const auto ok = zip.add("_rels/.rels", QByteArray(kRootRels))
		&& zip.add("[Content_Types].xml", QByteArray(kContentTypes))
		&& zip.add("xl/workbook.xml", QByteArray(kWorkbookHead)
			+ _sheetName
			+ QByteArray(kWorkbookTail))
		&& zip.add("xl/_rels/workbook.xml.rels", QByteArray(kWorkbookRels))
		&& zip.add("xl/styles.xml", QByteArray(kStyles))
		&& zip.addFile("xl/worksheets/sheet1.xml", _tempPath)
		&& zip.close();
	if (!ok) {
		_lastError = zip.error();
		zip.abort();
		QFile::remove(_target);
	}
	QFile::remove(_tempPath);
	_tempPath.clear();
	return ok;
}

void Writer::cancel() {
	if (_sheet.isOpen()) {
		_sheet.close();
	}
	if (!_tempPath.isEmpty()) {
		QFile::remove(_tempPath);
		_tempPath.clear();
	}
}

QString Writer::lastError() const {
	return _lastError;
}

int Writer::rowsWritten() const {
	return _rows;
}

bool Writer::writePrologue() {
	const auto prologue = QByteArray(kSheetPrologue);
	if (_sheet.write(prologue) != prologue.size()) {
		_lastError = _sheet.errorString();
		return false;
	}
	return true;
}

bool Writer::appendRow(const std::vector<QString> &cells) {
	++_rows;

	// Excel 的行号从 1 开始。
	const auto rowNumber = _rows;
	auto xml = QByteArray();
	xml.append("<row r=\"");
	xml.append(QByteArray::number(rowNumber));
	xml.append("\">");
	for (auto i = 0; i != _columns; ++i) {
		const auto text = (i < int(cells.size()))
			? cells[i]
			: QString();
		const auto column = ColumnName(i);
		xml.append("<c r=\"");
		xml.append(column);
		xml.append(QByteArray::number(rowNumber));
		xml.append("\" t=\"inlineStr\"><is><t xml:space=\"preserve\">");
		xml.append(XmlEscape(text));
		xml.append("</t></is></c>");
	}
	xml.append("</row>");
	if (_sheet.write(xml) != xml.size()) {
		_lastError = _sheet.errorString();
		return false;
	}
	return true;
}

} // namespace Xlsx
} // namespace Ff
