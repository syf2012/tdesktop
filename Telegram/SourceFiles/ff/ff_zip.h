/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QFile>
#include <QtCore/QString>

#include <vector>

namespace Ff {
namespace Zip {

// 极简 zip writer：**只支持 stored（method = 0）**，不做 deflate。
//
// 为什么不压缩：
//   - 贴纸/表情是 webp / tgs / webm，本身已经压过，再 deflate 基本没收益；
//   - 不压缩就不需要 zlib，这个模块能保持"只依赖 QtCore"，离线可测；
//   - 本地头里可以直接写死 crc 和大小，不用 data descriptor（bit 3）。
//
// 同一个模块给「贴纸包打包下载」用。`ff_docx_writer` / `ff_xlsx_writer`
// 里各自还有一份同样的实现（历史原因），**下次动它们时应该改成用这里**。
class Writer final {
public:
	// 打开目标文件。失败时 `error()` 给原因（通常是路径不可写）。
	bool open(const QString &path);

	// 塞一段内存数据。
	bool add(const QByteArray &name, const QByteArray &data);

	// 把一个已有文件搬进来。两遍读：第一遍算 CRC 和大小（zip 本地头里
	// 要写死这两个值），第二遍才真正拷贝。
	bool addFile(const QByteArray &name, const QString &source);

	// 写中央目录 + 收尾。没调这个之前产物是**不完整**的。
	bool close();

	// 出错后放弃：关文件，产物留着但不可用，由调用方删。
	void abort();

	[[nodiscard]] QString error() const;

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
		quint32 offset);
	bool failWrite();

	QFile _file;
	std::vector<Entry> _entries;
	QString _error;

};

} // namespace Zip
} // namespace Ff
