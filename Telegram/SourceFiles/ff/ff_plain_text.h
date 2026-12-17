/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

namespace Ff {
namespace PlainText {

// 链接的保留口径。对应 tg-ff 的 PlainText.Kind。
enum class Kind {
	KeepTextOnly, // 只留锚文本；锚文本为空才用 URL
	TextAndUrl,   // 锚文本 + URL，不同则拼 "text (url)"
	UrlOnly,      // 只留 URL；URL 为空才用锚文本
};

// 富文本 → 纯文本。
//
// 整条链五步，顺序不能换：
//   1. <br/> → \n（**必须在剥标签之前**，否则换行跟着标签一起没）
//   2. <a href="url">text</a> 按 Kind 重写
//   3. 剥掉所有剩余标签
//   4. 反转义 HTML 实体（含 &#NNN; / &#xNN;）
//   5. CRLF 与孤立 CR 归一到 \n
//
// 输入已经是纯文本时它只做第 4、5 步，所以调用点不用判断"这是不是 HTML"。
[[nodiscard]] QString Strip(const QString &html, Kind kind);

// 只要文本。命名链（目录段 / 文件名 / 兜底名）全用它。
[[nodiscard]] QString Plain(const QString &html);

// 文本 + URL。转发改写正文用。
[[nodiscard]] QString TextAndUrl(const QString &html);

// 只要 URL。目前没有调用点，为了与 tg-ff 的三种口径对齐保留。
[[nodiscard]] QString UrlOnly(const QString &html);

// 反转义 HTML 实体。导出给单测，业务代码不用直接调。
//
// 顺序照抄原版：先五个命名实体，再数字实体；&amp; **最后**换 ——
// 顺序反了会把 &amp;lt; 多解一层。
[[nodiscard]] QString Unescape(const QString &value);

} // namespace PlainText
} // namespace Ff
