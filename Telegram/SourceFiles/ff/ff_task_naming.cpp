/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_naming.h"

#include "ff/ff_file_names.h"
#include "ff/ff_plain_text.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QRegularExpression>

#include <algorithm>

namespace Ff {
namespace {

constexpr auto kPatternMinute = "yyyyMMddHHmm";
constexpr auto kPatternHour = "yyyyMMddHH";
constexpr auto kPatternDay = "yyyyMMdd";
constexpr auto kPatternMonth = "yyyyMM";
constexpr auto kPatternYear = "yyyy";

// 随机串字母表 / 长度。长度对应原版 describe(0x2E & 0x59) = describe(8)。
constexpr auto kRandomLength = 8;

// 用码点构造汉字，理由见 ff_task_filter.cpp 的 Chars 注释。
[[nodiscard]] QString Chars(std::initializer_list<uint> codes) {
	auto result = QString();
	result.reserve(int(codes.size()));
	for (const auto code : codes) {
		result.append(QChar(static_cast<char16_t>(code)));
	}
	return result;
}

// 收藏夹会话在路径里的显示名。原版写死的字面量。
[[nodiscard]] const QString &SavedMessagesName() {
	static const auto result = Chars({ 0x6536, 0x85CF, 0x5939 }); // 收藏夹
	return result;
}

// 发不出名字时的占位。原版写死的字面量。
[[nodiscard]] const QString &UnknownSenderName() {
	static const auto result = Chars({ 0x672A, 0x77E5 }); // 未知
	return result;
}

[[nodiscard]] bool IsBlank(const QString &value) {
	return value.trimmed().isEmpty();
}

[[nodiscard]] QString BlankTo(
		const QString &value,
		const QString &fallback) {
	return IsBlank(value) ? fallback : value;
}

[[nodiscard]] QString Truncate(const QString &value, int max) {
	return (value.size() > max) ? value.left(max) : value;
}

// DateFormatUtils.formatUTC：永远是 UTC。
[[nodiscard]] QString FormatUtc(qint64 epochSeconds, const QString &pattern) {
	return QDateTime::fromSecsSinceEpoch(epochSeconds, Qt::UTC)
		.toString(pattern);
}

// new SimpleDateFormat(pattern)：默认（本地）时区。
[[nodiscard]] QString FormatLocal(qint64 epochSeconds, const QString &pattern) {
	return QDateTime::fromSecsSinceEpoch(epochSeconds, Qt::LocalTime)
		.toString(pattern);
}

// FilenameUtils.separatorsToWindows(join(File.separator, parts))：
// 先拼，再把 / 统一成 \。净效果与平台无关 —— 落盘目标永远是 Windows。
[[nodiscard]] QString WindowsPath(const std::vector<QString> &parts) {
	auto result = QString();
	for (const auto &part : parts) {
		if (!result.isEmpty()) {
			result.append(QChar('\\'));
		}
		auto fixed = part;
		fixed.replace(QChar('/'), QChar('\\'));
		result.append(fixed);
	}
	return result;
}

[[nodiscard]] QString ReplaceTime(
		QString text,
		const QString &token,
		const MessageView &message,
		const QString &pattern) {
	if (!text.contains(token)) {
		return text;
	}
	text.replace(token, FormatUtc(message.dateSeconds, pattern));
	return text;
}

[[nodiscard]] std::vector<QString> DirParts(const QJsonArray &array) {
	auto result = std::vector<QString>();
	result.reserve(array.size());
	for (const auto &value : array) {
		if (value.isObject()) {
			result.push_back(value.toObject().value(
				QStringLiteral("text")).toString());
		}
	}
	return result;
}

[[nodiscard]] std::vector<qint64> ChatIds(const QJsonArray &array) {
	auto result = std::vector<qint64>();
	result.reserve(array.size());
	for (const auto &value : array) {
		if (value.isObject()) {
			result.push_back(value.toObject().value(
				QStringLiteral("chatId")).toInteger());
		}
	}
	return result;
}

} // namespace

TaskNaming::TaskNaming(
	Params params,
	const ChatNames *names,
	quint32 randomSeed)
: _params(std::move(params))
, _maxContent((_params.maxContent <= 0)
	? kDefaultMaxContent
	: _params.maxContent)
, _names(names)
, _random(randomSeed ? randomSeed : std::random_device()()) {
}

TaskNaming TaskNaming::FromParams(
		const QJsonObject &params,
		const ChatNames *names,
		quint32 randomSeed) {
	auto parsed = Params();
	parsed.saveFolder = params.value(
		QStringLiteral("saveFolder")).toString();
	parsed.dirParts = DirParts(params.value(
		QStringLiteral("dirStruct")).toArray());
	parsed.fileNameRule = params.value(
		QStringLiteral("fileNameRule")).toString();
	parsed.fileNamePrefix = params.value(
		QStringLiteral("fileNamePrefix")).toString();
	parsed.fileNameSuffix = params.value(
		QStringLiteral("fileNameSuffix")).toString();
	parsed.maxContent = int(params.value(
		QStringLiteral("messageContentMaxLength")).toInteger());
	parsed.taskTitle = params.value(
		QStringLiteral("taskTitle")).toString();
	parsed.extra = params.value(QStringLiteral("extra")).toObject();
	parsed.chatIds = ChatIds(params.value(
		QStringLiteral("chats")).toArray());
	return TaskNaming(std::move(parsed), names, randomSeed);
}

QString TaskNaming::folder(
		const MessageView *replyTo,
		const MessageView &message) const {
	if (IsBlank(_params.saveFolder)) {
		return QString();
	}
	if (_params.dirParts.empty()) {
		return _params.saveFolder;
	}
	auto parts = std::vector<QString>();
	parts.push_back(_params.saveFolder);
	for (const auto &pattern : _params.dirParts) {
		// 三种不同的空，三处判断都在（看着冗余，实际是原版的三层）：
		// 模板空、展开空、净化空。
		if (IsBlank(pattern)) {
			continue;
		}
		auto dir = expandDir(pattern, replyTo, message);
		if (IsBlank(dir)) {
			continue;
		}
		dir = cleanDir(dir, message);
		if (dir.isEmpty()) {
			continue;
		}
		parts.push_back(dir);
	}
	return WindowsPath(parts);
}

QString TaskNaming::expandDir(
		const QString &pattern,
		const MessageView *replyTo,
		const MessageView &message) const {
	auto result = pattern;
	if (result.contains(QStringLiteral("{chatName}"))) {
		auto name = QString();
		auto info = std::optional<ChatNameInfo>();
		if (_names) {
			info = _names->chat(message.chatId);
		}
		if (info.has_value()) {
			name = info->savedMessages ? SavedMessagesName() : info->title;
		}
		result.replace(
			QStringLiteral("{chatName}"),
			BlankTo(name, QString()));
	}
	if (result.contains(QStringLiteral("{taskName}"))) {
		result.replace(
			QStringLiteral("{taskName}"),
			BlankTo(_params.taskTitle, QString()));
	}
	if (result.contains(QStringLiteral("{senderName}"))) {
		result.replace(
			QStringLiteral("{senderName}"),
			BlankTo(message.senderName, UnknownSenderName()));
	}
	if (result.contains(QStringLiteral("{messageContent}"))) {
		result.replace(
			QStringLiteral("{messageContent}"),
			Truncate(PlainText::Plain(message.text), _maxContent));
	}
	result = ReplaceTime(
		result,
		QStringLiteral("{messageTimeMinute}"),
		message,
		QString::fromLatin1(kPatternMinute));
	result = ReplaceTime(
		result,
		QStringLiteral("{messageTimeHour}"),
		message,
		QString::fromLatin1(kPatternHour));
	result = ReplaceTime(
		result,
		QStringLiteral("{messageTimeDay}"),
		message,
		QString::fromLatin1(kPatternDay));
	result = ReplaceTime(
		result,
		QStringLiteral("{messageTimeMonth}"),
		message,
		QString::fromLatin1(kPatternMonth));
	result = ReplaceTime(
		result,
		QStringLiteral("{messageTimeYear}"),
		message,
		QString::fromLatin1(kPatternYear));
	result = replaceTopic(result, message);
	result.replace(
		QStringLiteral("{replyContent}"),
		(replyTo && replyTo->reply) ? BlankTo(replyTo->text, QString())
			: QString());
	result.replace(
		QStringLiteral("{replyTime}"),
		(replyTo && replyTo->reply)
			? FormatUtc(
				replyTo->dateSeconds,
				QString::fromLatin1(kPatternMinute))
			: QString());
	return result;
}

QString TaskNaming::replaceTopic(
		QString text,
		const MessageView &message) const {
	if (!text.contains(QStringLiteral("{topicName}"))) {
		return text;
	}
	// 两段查找，原版就是两个 if：先看配置里 extra.messageThreadId 是不是非 0
	// （"任务本身就指定了话题"），用完还没替换掉（说明 extra.topicName 是空的），
	// 再按会话 + 话题去缓存里查。
	if (_params.extra.value(
			QStringLiteral("messageThreadId")).toInteger() != 0) {
		text.replace(
			QStringLiteral("{topicName}"),
			BlankTo(_params.extra.value(
				QStringLiteral("topicName")).toString(), QString()));
	}
	if (text.contains(QStringLiteral("{topicName}"))) {
		auto name = QString();
		const auto selected = std::find(
			_params.chatIds.begin(),
			_params.chatIds.end(),
			message.chatId);
		if (selected != _params.chatIds.end() && _names) {
			const auto topic = _names->topicName(
				message.chatId,
				message.threadId);
			if (topic.has_value()) {
				name = *topic;
			}
		}
		text.replace(
			QStringLiteral("{topicName}"),
			BlankTo(name, QString()));
	}
	return text;
}

QString TaskNaming::cleanDir(
		const QString &dir,
		const MessageView &message) const {
	if (IsBlank(dir)) {
		// 展开后是空白 → 用消息时间（UTC）当段名。
		return FormatUtc(
			message.dateSeconds,
			QString::fromLatin1(kPatternMinute));
	}
	static const auto kIllegal = QRegularExpression(
		QStringLiteral("[\\\\/:*?\"<>|]"));
	auto result = dir;
	result.replace(kIllegal, QStringLiteral("_"));
	return FileName::Sanitize(result.trimmed());
}

QString TaskNaming::fileName(const MessageView &message) {
	const auto name = FileName::Sanitize(rawFileName(message));
	return applyAffixes(name);
}

QString TaskNaming::applyAffixes(const QString &name) const {
	if (IsBlank(_params.fileNamePrefix) && IsBlank(_params.fileNameSuffix)) {
		return name;
	}

	// 前后缀**先净化主名部分再拼**，而不是拼完整体再净化一次：
	// 用户填的后缀里带 `:` `*` 这类非法字符时，整体净化会把它们换成 `_`，
	// 顺带把原来名字里的点也收一遍（`a.b.mp4` → `a.b.mp4` 还好，但
	// `My.File.mkv` 这种多点的会被 kDots 折叠成 `My.File.mkv` 以外的样子）。
	// 分开净化语义更清楚：规则算出来的名字怎么净化，前后缀就怎么净化。
	//
	// 注意前后缀本身**不跑 kDots / kUnderscores 那套折叠**，因为它们和主名
	// 之间没有分隔符 —— 折了会把用户写的 `v1` + `_` 变成别的东西。这里只用
	// `Sanitize` 的非法字符表，通过一个只含前后缀的临时串走一遍，
	// 再切掉它可能补出来的 "unnamed"。
	const auto cleanAffix = [](const QString &value) {
		auto result = value.trimmed();
		if (result.isEmpty()) {
			return QString();
		}
		// 只用非法字符表。`Sanitize` 那套 kDots / kUnderscores 折叠会把用户
		// 特意写的 `_` `-` 合并掉，前后缀要原样保留。
		static const auto kIllegal = QRegularExpression(
			QStringLiteral("[\\\\/:*?\"<>|\\p{C}]"));
		result.remove(kIllegal);
		static const auto kSpaces = QRegularExpression(
			QStringLiteral("[\\p{Z}]+"));
		result.replace(kSpaces, QStringLiteral(" "));
		return result.trimmed();
	};

	const auto prefix = cleanAffix(_params.fileNamePrefix);
	const auto suffix = cleanAffix(_params.fileNameSuffix);
	if (prefix.isEmpty() && suffix.isEmpty()) {
		return name;
	}

	// 拆开成品名的扩展名，避免后缀插在扩展名后面变成 `x.mp4_v2` 这种
	// 打不开的文件（Windows 只认最后一个点之后的部分）。
	auto base = name;
	auto extension = QString();
	const auto dot = name.lastIndexOf(QChar('.'));
	if (dot > 0 && dot < name.size() - 1) {
		base = name.left(dot);
		extension = name.mid(dot);
	}
	return FileName::Sanitize(prefix + base + suffix) + extension;
}

QString TaskNaming::rawFileName(const MessageView &message) {
	if (IsBlank(_params.fileNameRule)) {
		return fallbackFileName(message);
	}
	const auto name = expandFile(_params.fileNameRule, message);
	return IsBlank(name) ? fallbackFileName(message) : name;
}

QString TaskNaming::expandFile(
		const QString &rule,
		const MessageView &message) const {
	auto result = rule;
	if (result.contains(QStringLiteral("{messageContent}"))) {
		static const auto kBreaks = QRegularExpression(
			QStringLiteral("[\\r\\n\\t]+"));
		auto content = Truncate(
			PlainText::Plain(message.text),
			_maxContent);
		content.replace(kBreaks, QStringLiteral(" "));
		result.replace(
			QStringLiteral("{messageContent}"),
			content.trimmed());
	}
	if (result.contains(QStringLiteral("{messageTime}"))) {
		result.replace(
			QStringLiteral("{messageTime}"),
			(message.dateSeconds > 0)
				? FormatUtc(
					message.dateSeconds,
					QString::fromLatin1(kPatternMinute))
				: QString());
	}
	if (result.contains(QStringLiteral("{randomString}"))) {
		result.replace(
			QStringLiteral("{randomString}"),
			randomString());
	}
	if (result.contains(QStringLiteral("{incrementNumber}"))) {
		result.replace(
			QStringLiteral("{incrementNumber}"),
			QString::number(_counter++));
	}
	if (result.contains(QStringLiteral("{senderName}"))) {
		result.replace(
			QStringLiteral("{senderName}"),
			BlankTo(message.senderName, QString()));
	}
	if (result.contains(QStringLiteral("{originalFileName}"))) {
		result.replace(
			QStringLiteral("{originalFileName}"),
			BlankTo(message.fileName, QString()));
	}
	return result;
}

QString TaskNaming::fallbackFileName(const MessageView &message) {
	// 原名 → 正文纯文本 → 时间（**本地时区**）→ 随机串。
	//
	// 这是唯一用本地时区的地方，见类注释。
	if (!IsBlank(message.fileName)) {
		return message.fileName;
	}
	if (!IsBlank(message.text)) {
		return PlainText::Plain(message.text);
	}
	if (message.dateSeconds > 0) {
		return FormatLocal(
			message.dateSeconds,
			QString::fromLatin1(kPatternMinute));
	}
	return randomString();
}

bool TaskNaming::perFileNames() const {
	return !IsBlank(_params.fileNameRule)
		&& _params.fileNameRule.contains(
			QStringLiteral("{originalFileName}"));
}

int TaskNaming::dirDepth() const {
	return int(_params.dirParts.size());
}

QString TaskNaming::randomString() const {
	static const auto kAlphabet = QStringLiteral(
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
	auto result = QString();
	result.reserve(kRandomLength);
	for (auto i = 0; i != kRandomLength; ++i) {
		result.append(kAlphabet.at(
			int(_random() % quint32(kAlphabet.size()))));
	}
	return result;
}

} // namespace Ff
