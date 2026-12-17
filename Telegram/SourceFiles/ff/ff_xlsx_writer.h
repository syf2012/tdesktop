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
namespace Xlsx {

// 流式写一个最小可用的 .xlsx（SpreadsheetML）。
//
// ## 为什么是流式
// 文本导出动辄十万行（原版 `ExcelTextExporter` 每 64 行落一次盘就是为此）。
// 把整张表拼在内存里再一次性写出去，十万行就是几十 MB 的 XML 峰值 ——
// 所以这里先把行写进一个临时文件，收尾时再把它当作 zip 的一个条目搬进去。
//
// ## 为什么是 stored（不压缩）zip
// 和 `ff_docx_writer` 同一个理由：不引 minizip / zlib 依赖，纯 QtCore
// 手写字节，能进 `ff/tests` 和 `build-ff-smoke.py` 离线跑。
// xlsx 里文本压缩率虽然不低，但用户真正在意的是"能打开"，
// 体积大一点可以接受；要压缩是以后的事。
//
// ## 用 inlineStr 而不是 sharedStrings
// 导出场景下文本重复率低（聊天正文几乎不重复），共享字符串表省不了多少，
// 反而要多维护一张表 + 一遍回填。`t="inlineStr"` 直接写进单元格。
class Writer final {
public:
	Writer();
	~Writer();

	Writer(const Writer &) = delete;
	Writer &operator=(const Writer &) = delete;

	// 打开目标文件并把表头写成第一行。
	//
	// 返回 false = 打不开目标或临时文件，`lastError()` 给原因。
	// 失败时 target 可能已被创建成半截文件，调用方自己决定要不要删。
	// `sheetName` 是工作表名（Excel 限制：≤31 字符，不能含 []:*?/\\）。
	// 越界字符会被换成空格，超长会截断 —— 宁可名字难看，也不要 Excel
	// 打开时报"无法读取的内容"。
	[[nodiscard]] bool begin(
		const QString &target,
		const QString &sheetName,
		const std::vector<QString> &headers);

	// 追加一行。列数少于表头会自动补空串，多了会忽略多出来的部分 ——
	// 宁可丢一点内容，也不要让 Excel 因为列数不齐报"文档已损坏"。
	[[nodiscard]] bool addRow(const std::vector<QString> &cells);

	// 收尾：把临时 sheet 搬进 zip，写中央目录，删临时文件。
	// 不调它 = 产物是一个 0 字节文件（和原版漏了 `finishExport` 一样）。
	[[nodiscard]] bool finish();

	// 放弃：删临时文件，不留产物。
	void cancel();

	[[nodiscard]] QString lastError() const;
	[[nodiscard]] int rowsWritten() const;

private:
	[[nodiscard]] bool writePrologue();
	[[nodiscard]] bool appendRow(const std::vector<QString> &cells);

	QFile _sheet;
	QString _target;
	QString _tempPath;
	// 已经过 SheetName() 清洗 + XML 转义的工作表名。
	QByteArray _sheetName;
	QString _lastError;
	int _rows = 0;
	int _columns = 0;

};

// 列号转字母（0 → "A"，25 → "Z"，26 → "AA"）。导出去给单测。
[[nodiscard]] QByteArray ColumnName(int index);

// 转义成 XML 文本节点内容。和 `Docx::XmlEscape` 同一套规则
// （XML 1.0 不接受 0x00-0x1F 除 \t\n\r，不过滤的话 Excel 会说文件已损坏）。
[[nodiscard]] QByteArray XmlEscape(const QString &value);

} // namespace Xlsx
} // namespace Ff
