/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_plain_text.h"

#include <QtCore/QRegularExpression>

namespace Ff {
namespace PlainText {
namespace {

// 用函数内静态而不是 namespace 级常量：QRegularExpression 的构造不便宜，
// 这样既延迟到第一次用，也不会牵进静态初始化顺序的问题。
[[nodiscard]] const QRegularExpression &BrExpression() {
	static const auto result = QRegularExpression(
		QStringLiteral("(?i)<br\\s*/?>"));
	return result;
}

// group(1) = 引号，group(2) = URL，group(3) = 锚内 HTML。
[[nodiscard]] const QRegularExpression &AnchorExpression() {
	static const auto result = QRegularExpression(
		QStringLiteral("(?is)<a\\s+[^>]*href\\s*=\\s*(['\"])(.*?)\\1[^>]*>(.*?)</a>"));
	return result;
}

[[nodiscard]] const QRegularExpression &TagExpression() {
	static const auto result = QRegularExpression(QStringLiteral("(?s)<[^>]+>"));
	return result;
}

[[nodiscard]] const QRegularExpression &NumericEntityExpression() {
	static const auto result = QRegularExpression(
		QStringLiteral("&#(x?[0-9a-fA-F]+);"));
	return result;
}

[[nodiscard]] QString Join(
		const QString &text,
		const QString &url,
		Kind kind) {
	switch (kind) {
	case Kind::UrlOnly:
		return url.isEmpty() ? text : url;
	case Kind::TextAndUrl:
		if (text.isEmpty()) {
			return url;
		} else if (url.isEmpty()) {
			return text;
		}
		return (text == url)
			? text
			: (text + QStringLiteral(" (") + url + QChar(')'));
	case Kind::KeepTextOnly:
	default:
		return text.isEmpty() ? url : text;
	}
}

[[nodiscard]] QString NormalizeNewlines(const QString &value) {
	if (value.isEmpty()) {
		return QString();
	}
	auto result = value;
	result.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
	result.replace(QChar('\r'), QChar('\n'));
	return result;
}

// 原版 describe3：把每个锚按口径重写。
//
// 这里必须手工拼结果，不能用 QString::replace(QRegularExpression, ...)：
// 替换串依赖捕获组内容，而 Qt 的替换串只认 \1 这种反向引用，做不了
// "文本为空就退化成 URL" 这类判断。
[[nodiscard]] QString RewriteAnchors(const QString &html, Kind kind) {
	const auto &expression = AnchorExpression();
	auto match = expression.match(html);
	if (!match.hasMatch()) {
		return html;
	}
	auto result = QString();
	auto offset = 0;
	do {
		result.append(html.mid(offset, match.capturedStart() - offset));

		auto inner = match.captured(3);
		inner.replace(BrExpression(), QStringLiteral("\n"));
		inner.replace(TagExpression(), QString());

		const auto text = Unescape(inner).trimmed();
		const auto url = Unescape(match.captured(2)).trimmed();
		result.append(Join(text, url, kind));

		offset = match.capturedEnd();
	} while ((match = expression.match(html, offset)).hasMatch());
	result.append(html.mid(offset));
	return result;
}

} // namespace

QString Unescape(const QString &value) {
	// 绝大多数消息没有 & 走这条快路径。
	if (!value.contains(QChar('&'))) {
		return value;
	}
	auto result = value;
	result.replace(QStringLiteral("&quot;"), QStringLiteral("\""));
	result.replace(QStringLiteral("&apos;"), QStringLiteral("'"));
	result.replace(QStringLiteral("&#39;"), QStringLiteral("'"));
	result.replace(QStringLiteral("&lt;"), QStringLiteral("<"));
	result.replace(QStringLiteral("&gt;"), QStringLiteral(">"));
	// &amp; 必须在 &lt; / &gt; 之后：它会把前面已经换出来的 & 再拼回去，
	// 顺序反了 &amp;lt; 就会被多解一层。
	result.replace(QStringLiteral("&amp;"), QStringLiteral("&"));

	const auto &expression = NumericEntityExpression();
	auto match = expression.match(result);
	if (!match.hasMatch()) {
		return result;
	}
	auto out = QString();
	auto offset = 0;
	do {
		out.append(result.mid(offset, match.capturedStart() - offset));

		const auto body = match.captured(1);
		auto replacement = match.captured(0);
		auto ok = false;
		const auto hex = body.startsWith(QChar('x'))
			|| body.startsWith(QChar('X'));
		const auto code = hex
			? body.mid(1).toInt(&ok, 16)
			: body.toInt(&ok, 10);
		// 换不出来就保留原文，不抛 —— 与原版一致。
		if (ok && code >= 0 && code <= 0x10FFFF) {
			const auto unit = uint(code);
			replacement = QString::fromUcs4(&unit, 1);
		}
		out.append(replacement);

		offset = match.capturedEnd();
	} while ((match = expression.match(result, offset)).hasMatch());
	out.append(result.mid(offset));
	return out;
}

QString Strip(const QString &html, Kind kind) {
	if (html.isEmpty()) {
		return QString();
	}
	auto result = html;
	result.replace(BrExpression(), QStringLiteral("\n"));
	result = RewriteAnchors(result, kind);
	result.replace(TagExpression(), QString());
	result = Unescape(result);
	return NormalizeNewlines(result);
}

QString Plain(const QString &html) {
	return Strip(html, Kind::KeepTextOnly);
}

QString TextAndUrl(const QString &html) {
	return Strip(html, Kind::TextAndUrl);
}

QString UrlOnly(const QString &html) {
	return Strip(html, Kind::UrlOnly);
}

} // namespace PlainText
} // namespace Ff
