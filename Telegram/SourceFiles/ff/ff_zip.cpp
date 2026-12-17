/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_zip.h"

#include <array>

namespace Ff {
namespace Zip {
namespace {

// 固定时间戳：让同一份内容两次打包字节一致，方便对比 / 去重。
// 22561 = 2024-01-01（DOS 日期：年 - 1980 左移 9，月左移 5，日）。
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

[[nodiscard]] quint32 Crc32Update(
		quint32 crc,
		const char *data,
		int size) {
	static const auto table = [] {
		auto result = std::array<quint32, 256>();
		for (auto i = 0; i != 256; ++i) {
			auto value = quint32(i);
			for (auto bit = 0; bit != 8; ++bit) {
				value = (value & 1)
					? (0xEDB88320u ^ (value >> 1))
					: (value >> 1);
			}
			result[i] = value;
		}
		return result;
	}();
	for (auto i = 0; i != size; ++i) {
		crc = table[(crc ^ quint8(data[i])) & 0xFF] ^ (crc >> 8);
	}
	return crc;
}

} // namespace

bool Writer::open(const QString &path) {
	_file.setFileName(path);
	if (!_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		_error = _file.errorString();
		return false;
	}
	return true;
}

bool Writer::add(const QByteArray &name, const QByteArray &data) {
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

bool Writer::addFile(const QByteArray &name, const QString &source) {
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
		// 打包期间源文件被改过（比如用户在别处删了 / 覆盖了）。
		_error = QStringLiteral("源文件在打包过程中发生变化");
		return false;
	}
	return true;
}

bool Writer::close() {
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

void Writer::abort() {
	_file.close();
}

QString Writer::error() const {
	return _error;
}

bool Writer::writeHeader(
		const QByteArray &name,
		quint32 crc,
		quint32 size,
		quint32 offset) {
	if (name.size() > 0xFFFF) {
		_error = QStringLiteral("内部文件名过长");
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

bool Writer::failWrite() {
	if (_error.isEmpty()) {
		_error = _file.errorString();
	}
	return false;
}

} // namespace Zip
} // namespace Ff
