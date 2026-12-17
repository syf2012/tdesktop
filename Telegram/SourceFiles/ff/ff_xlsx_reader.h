/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <vector>

namespace Ff {
namespace XlsxReader {

// 读 xlsx 的**首个 sheet 的第一列**，一行一个值。
//
// ## 语义照 tg-ff 的 `b.TgffNative.readExcel`
// `SendPlan.readExcelDefault` 用它读文案表 / 纯文本表，约定是：
//   - 只取第一列（A 列），其它列忽略；
//   - 下标 = 行号 - 1，**行号连续**：Excel 省略的中间行补空串；
//   - 每个值 trim 过（Java 侧也是 `rows[i].trim()`）；
//   - **不跳过表头** —— 原版把第一行也当文案用。
//
// ## 读失败一律返回空 vector
// 不是 zip / 没有 sheet / 没有 A 列数据 / 文件不存在，都返回空。
// 和 tg-ff「读表失败当空表」一致：空文案比"整个任务发不出去"好。
// 调用方（`ff_send_plan`）不需要区分"空表"和"读失败"。
//
// ## 只认 xlsx
// 老式 `.xls`（OLE 复合文档，不是 zip）读不了，会返回空。
[[nodiscard]] std::vector<QString> ReadFirstColumn(const QString &path);

} // namespace XlsxReader
} // namespace Ff
