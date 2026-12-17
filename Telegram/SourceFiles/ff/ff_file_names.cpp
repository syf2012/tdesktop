/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_file_names.h"

#include <array>

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QList>
#include <QtCore/QRegularExpression>

namespace Ff {
namespace FileName {
namespace {

// 扩展名长度上限（不含点）。
constexpr auto kMaxExtensionLength = 10;

// 净化后空白 / 只剩点时的回退名。
constexpr auto kUnnamed = "unnamed";

// Windows 保留设备名。命中时在前面补一个下划线，避免造出一个无法创建的
// CON.ts / LPT1.mp4。
[[nodiscard]] bool IsReservedName(const QString &name) {
	static const auto kReserved = std::array{
		QStringLiteral("CON"),
		QStringLiteral("PRN"),
		QStringLiteral("AUX"),
		QStringLiteral("NUL"),
		QStringLiteral("COM1"),
		QStringLiteral("COM2"),
		QStringLiteral("COM3"),
		QStringLiteral("COM4"),
		QStringLiteral("COM5"),
		QStringLiteral("COM6"),
		QStringLiteral("COM7"),
		QStringLiteral("COM8"),
		QStringLiteral("COM9"),
		QStringLiteral("LPT1"),
		QStringLiteral("LPT2"),
		QStringLiteral("LPT3"),
		QStringLiteral("LPT4"),
		QStringLiteral("LPT5"),
		QStringLiteral("LPT6"),
		QStringLiteral("LPT7"),
		QStringLiteral("LPT8"),
		QStringLiteral("LPT9"),
	};
	for (const auto &entry : kReserved) {
		if (!name.compare(entry, Qt::CaseInsensitive)) {
			return true;
		}
	}
	return false;
}

// 是否是被丢掉的符号 / 表情码点。
//
// 折叠后的 Unicode 块：杂项符号（U+2600–U+26FF）、装饰符（U+2700–U+27BF）、
// 各类表情块、变体选择符（U+FE00–U+FE0F），外加代理位。
[[nodiscard]] bool IsSymbolCodePoint(uint cp) {
	return (cp >= 0xD800u && cp <= 0xDFFFu)   // SURROGATE
		|| (cp >= 128512u && cp <= 128591u)   // Emoticons
		|| (cp >= 127744u && cp <= 128511u)   // Misc Symbols and Pictographs
		|| (cp >= 128640u && cp <= 128767u)   // Transport and Map
		|| (cp >= 9728u && cp <= 9983u)       // Misc Symbols  U+2600-26FF
		|| (cp >= 9984u && cp <= 10175u)      // Dingbats       U+2700-27BF
		|| (cp >= 65024u && cp <= 65039u)     // Variation Selectors
		|| (cp >= 129280u && cp <= 129535u)   // Supplemental Symbols
		|| (cp >= 129648u && cp <= 129791u);  // Symbols Extended-A
}

// 剔掉表情 / 符号类码点。逐个码点过，IsSymbolCodePoint 为真的直接丢。
[[nodiscard]] QString StripSymbols(const QString &input) {
	const auto units = input.toUcs4();
	auto kept = QList<uint>();
	kept.reserve(units.size());
	for (const auto unit : units) {
		if (!IsSymbolCodePoint(unit)) {
			kept.push_back(unit);
		}
	}
	if (kept.size() == units.size()) {
		return input;
	}
	return QString::fromUcs4(kept.constData(), kept.size());
}

[[nodiscard]] bool IsBlankOrDots(const QString &value) {
	static const auto kExpression = QRegularExpression(
		QStringLiteral("^[\\s.]+$"));
	return kExpression.match(value).hasMatch();
}

[[nodiscard]] bool LooksLikeExtension(const QString &value) {
	static const auto kExpression = QRegularExpression(
		QStringLiteral("^[a-zA-Z0-9]+$"));
	return (value.size() <= kMaxExtensionLength)
		&& kExpression.match(value).hasMatch();
}

} // namespace

QString Sanitize(const QString &value, int maxLength) {
	if (value.trimmed().isEmpty()) {
		return QString::fromLatin1(kUnnamed);
	}

	static const auto kUrlTail = QRegularExpression(
		QStringLiteral(":\\s*https?://[^\\s]+"));
	static const auto kDomainTail = QRegularExpression(
		QStringLiteral(":\\s*[a-zA-Z0-9][a-zA-Z0-9\\-._]*\\.[a-zA-Z]{2,}[^\\s]*"));
	static const auto kControl = QRegularExpression(QStringLiteral("[\\p{C}]"));
	static const auto kIllegal = QRegularExpression(
		QStringLiteral("[\\\\/:*?\"<>|]"));
	static const auto kAllowed = QRegularExpression(
		QStringLiteral("[^\\p{L}\\p{N}._\\- #]"));
	static const auto kDots = QRegularExpression(QStringLiteral("\\.\\.+"));
	static const auto kSlashes = QRegularExpression(QStringLiteral("[/\\\\]"));
	static const auto kSpaces = QRegularExpression(QStringLiteral("[\\p{Z}]+"));
	static const auto kUnderscores = QRegularExpression(
		QStringLiteral("_{2,}"));
	static const auto kTrimSide = QRegularExpression(
		QStringLiteral("^[\\s.]+|[\\s.]+$"));
	static const auto kIllegalTail = QRegularExpression(
		QStringLiteral("[:*?\"<>|]"));
	static const auto kTrimTail = QRegularExpression(
		QStringLiteral("[\\s.]+$"));

	// 去掉尾巴上的 URL / 域名（"看这里: https://x.com/y" → "看这里"）。
	auto s = value;
	s.replace(kUrlTail, QString());
	s.replace(kDomainTail, QString());

	// 先剔掉表情 / 符号码点，剔完可能整个变空。
	s = StripSymbols(s);
	if (s.trimmed().isEmpty()) {
		return QString::fromLatin1(kUnnamed);
	}

	s.replace(kControl, QString());                  // 控制/格式/未分配/代理
	s.replace(kIllegal, QStringLiteral("_"));        // 非法路径字符
	s.replace(kAllowed, QStringLiteral("_"));        // 只留字母/数字/._- 空格 #
	s.replace(kDots, QStringLiteral("."));           // 多个点折叠成一个
	s.replace(kSlashes, QStringLiteral("_"));        // 残余斜杠
	s.replace(kSpaces, QStringLiteral(" "));         // 各类空白折叠成一个空格
	s.replace(kUnderscores, QStringLiteral("_"));    // 多个下划线折叠成一个
	if (s.startsWith(QChar('.'))) {
		s = QChar('_') + s.mid(1);                   // 开头点换成下划线
	}
	s.replace(kTrimSide, QString());                 // 去首尾空白和点
	s.replace(kIllegalTail, QStringLiteral("_"));
	if (s.isEmpty() || IsBlankOrDots(s)) {
		return QString::fromLatin1(kUnnamed);
	}

	// 拆主名 / 扩展名：仅当扩展名是纯字母数字、长度 <= 10、且不是保留名时才拆。
	auto base = s;
	auto extensionWithDot = QString();
	const auto dot = s.lastIndexOf(QChar('.'));
	if (dot > 0 && dot < s.size() - 1) {
		const auto extension = s.mid(dot + 1);
		if (LooksLikeExtension(extension) && !IsReservedName(extension)) {
			base = s.left(dot);
			extensionWithDot = s.mid(dot);
		}
	}
	if (IsReservedName(base)) {
		base = QChar('_') + base;
	}

	// 超长截断：有扩展名时优先保住扩展名，截主名。
	s = base + extensionWithDot;
	if (s.size() > maxLength) {
		if (!extensionWithDot.isEmpty()
			&& extensionWithDot.size() < maxLength) {
			const auto keep = maxLength - extensionWithDot.size();
			if (keep > 0) {
				base = base.left(keep);
				s = base + extensionWithDot;
			} else {
				s = extensionWithDot.left(maxLength);
			}
		} else {
			s = s.left(maxLength);
		}
		s.replace(kTrimTail, QString());
	}
	if (s.isEmpty() || IsBlankOrDots(s)) {
		s = QString::fromLatin1(kUnnamed);
	}

	// 截断后再查一次保留名（主名可能正好被截成 "CON" 这种）。
	const auto lastDot = s.lastIndexOf(QChar('.'));
	const auto stem = (lastDot > 0) ? s.left(lastDot) : s;
	if (IsReservedName(stem)) {
		s = QChar('_') + s;
	}

	s.remove(QChar(0x00A0));
	return s.trimmed();
}

QString UniqueIn(const QString &directory, const QString &name) {
	return UniqueIn(directory, name, nullptr);
}

QString UniqueIn(
		const QString &directory,
		const QString &name,
		std::set<QString> *reserved) {
	if (directory.isEmpty() || name.isEmpty()) {
		return name;
	}
	auto base = name;
	auto suffix = QString();
	const auto dot = name.lastIndexOf(QChar('.'));
	if (dot > 0) {
		base = name.left(dot);
		suffix = name.mid(dot);
	}
	const auto dir = QDir(directory);
	// Windows 文件系统不区分大小写，`A.jpg` 和 `a.jpg` 是同一个文件，
	// 所以认领表统一按小写存。多认领几个不影响正确性，少认领就会覆盖。
	const auto taken = [&](const QString &candidate) {
		const auto path = dir.filePath(candidate);
		if (reserved && reserved->find(path.toLower()) != reserved->end()) {
			return true;
		}
		return QFileInfo::exists(path);
	};
	auto candidate = name;
	auto index = 1;
	while (taken(candidate)) {
		candidate = base + QChar('_') + QString::number(index++) + suffix;
		// 防呆：极端情况下（目录里有几千个同名）不至于死循环。
		if (index > 10000) {
			break;
		}
	}
	if (reserved) {
		reserved->insert(dir.filePath(candidate).toLower());
	}
	return candidate;
}

QString Extension(const QString &name) {
	const auto dot = name.lastIndexOf(QChar('.'));
	if (dot <= 0 || dot >= name.size() - 1) {
		return QString();
	}
	const auto result = name.mid(dot + 1);
	return LooksLikeExtension(result) ? result : QString();
}

} // namespace FileName
} // namespace Ff
