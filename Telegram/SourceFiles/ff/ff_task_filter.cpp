/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_filter.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <set>

namespace Ff {
namespace {

// 下面这些汉字是 tg-ff 的 params 里的**协议值**（前端下拉框的 value 就是它们），
// 不是界面文案，所以不进 lang.strings。
//
// 用码点构造而不是直接写字面量：源文件编码 + 编译器 /utf-8 开关任一环节出问题，
// 写死的汉字就会变成乱码，而这类比较失败是**静默**的（筛条件永不命中）。
[[nodiscard]] QString Chars(std::initializer_list<uint> codes) {
	auto result = QString();
	result.reserve(int(codes.size()));
	for (const auto code : codes) {
		result.append(QChar(static_cast<char16_t>(code)));
	}
	return result;
}

[[nodiscard]] const QString &RungSmaller() {
	static const auto result = Chars({ 0x66F4, 0x5C0F }); // 更小
	return result;
}

[[nodiscard]] const QString &RungLarger() {
	static const auto result = Chars({ 0x66F4, 0x5927 }); // 更大
	return result;
}

[[nodiscard]] const QString &UnitSecond() {
	static const auto result = Chars({ 0x79D2 }); // 秒
	return result;
}

[[nodiscard]] const QString &UnitMinute() {
	static const auto result = Chars({ 0x5206, 0x949F }); // 分钟
	return result;
}

[[nodiscard]] const QString &UnitHour() {
	static const auto result = Chars({ 0x5C0F, 0x65F6 }); // 小时
	return result;
}

// 档位容差：480p 表示 400..560，依此类推。
constexpr auto kTolerance = 80;
// "更小"的上界（不含）。
constexpr auto kSmallerLimit = 400;
// "更大"的下界（不含）。
constexpr auto kLargerLimit = 1160;

[[nodiscard]] bool IsLadderRung(const QString &rung) {
	return (rung == RungSmaller())
		|| (rung == QStringLiteral("480p"))
		|| (rung == QStringLiteral("720p"))
		|| (rung == QStringLiteral("1080p"))
		|| (rung == RungLarger());
}

// 五个档位全勾 = 不限（用户懒得取消全选）。
[[nodiscard]] bool AllRungs(const std::vector<QString> &resolutions) {
	auto hit = std::set<QString>();
	for (const auto &rung : resolutions) {
		if (!rung.trimmed().isEmpty() && IsLadderRung(rung)) {
			hit.insert(rung);
		}
	}
	return (hit.size() == 5u);
}

[[nodiscard]] bool Contains(
		const std::vector<QString> &list,
		const QString &value) {
	return (std::find(list.begin(), list.end(), value) != list.end());
}

[[nodiscard]] bool Contains(
		const std::vector<qint64> &list,
		qint64 value) {
	return (std::find(list.begin(), list.end(), value) != list.end());
}

// 原版 measure：KB / MB / GB → 字节。认不出（含空）就当字节。
[[nodiscard]] qint64 Measure(qint64 value, const QString &unit) {
	if (unit == QStringLiteral("KB")) {
		return value * 1024LL;
	} else if (unit == QStringLiteral("MB")) {
		return value * 1024LL * 1024LL;
	} else if (unit == QStringLiteral("GB")) {
		return value * 1024LL * 1024LL * 1024LL;
	}
	return value;
}

// 原版 measure2：秒 / 分钟 / 小时 → 秒。认不出（含空）就当秒。
[[nodiscard]] qint64 MeasureSeconds(qint64 value, const QString &unit) {
	if (unit == UnitSecond()) {
		return value;
	} else if (unit == UnitMinute()) {
		return value * 60LL;
	} else if (unit == UnitHour()) {
		return value * 60LL * 60LL;
	}
	return value;
}

[[nodiscard]] std::vector<QString> StringArray(
		const QJsonArray &array,
		bool trim) {
	auto result = std::vector<QString>();
	result.reserve(array.size());
	for (const auto &value : array) {
		const auto text = value.toString();
		if (trim) {
			if (!text.trimmed().isEmpty()) {
				result.push_back(text.trimmed());
			}
		} else {
			result.push_back(text);
		}
	}
	return result;
}

// 原版 Arrays.asList(s.split(",\\s*"))。逗号后空白由 split 吃掉，首项不 trim。
[[nodiscard]] std::vector<QString> SplitKeywords(const QString &raw) {
	auto result = std::vector<QString>();
	if (raw.trimmed().isEmpty()) {
		return result;
	}
	static const auto kExpression = QRegularExpression(
		QStringLiteral(",\\s*"));
	const auto parts = raw.split(kExpression);
	for (const auto &part : parts) {
		const auto text = part.trimmed();
		if (!text.isEmpty()) {
			result.push_back(text);
		}
	}
	return result;
}

// 原版 listList（interactionKeyword）：按逗号切，逐项 trim。
[[nodiscard]] std::vector<QString> SplitTrimmed(const QString &raw) {
	auto result = std::vector<QString>();
	if (raw.trimmed().isEmpty()) {
		return result;
	}
	for (const auto &part : raw.split(QChar(','))) {
		const auto text = part.trimmed();
		if (!text.isEmpty()) {
			result.push_back(text);
		}
	}
	return result;
}

// 原版 ComponentUnit9.resolveDate10(s, "yyyy-MM-dd HH:mm:ss")，失败算 0（= 不限）。
[[nodiscard]] qint64 Millis(const QString &raw) {
	const auto text = raw.trimmed();
	if (text.isEmpty()) {
		return 0;
	}
	const auto parsed = QDateTime::fromString(
		text,
		QStringLiteral("yyyy-MM-dd HH:mm:ss"));
	return parsed.isValid() ? parsed.toMSecsSinceEpoch() : 0;
}

[[nodiscard]] std::vector<qint64> UserIds(const QJsonArray &array) {
	auto result = std::vector<qint64>();
	result.reserve(array.size());
	for (const auto &value : array) {
		if (value.isObject()) {
			result.push_back(value.toObject().value(
				QStringLiteral("userId")).toInteger());
		}
	}
	return result;
}

[[nodiscard]] std::vector<ChatMembers> ParseMembers(const QJsonArray &array) {
	auto result = std::vector<ChatMembers>();
	result.reserve(array.size());
	for (const auto &value : array) {
		if (!value.isObject()) {
			continue;
		}
		const auto entry = value.toObject();
		auto members = ChatMembers();
		members.chatId = entry.value(QStringLiteral("chatId")).toInteger();
		members.includeUsers = UserIds(
			entry.value(QStringLiteral("includeUsers")).toArray());
		members.excludeUsers = UserIds(
			entry.value(QStringLiteral("excludeUsers")).toArray());
		result.push_back(std::move(members));
	}
	return result;
}

} // namespace

TaskFilter::TaskFilter(Params params)
: _params(std::move(params)) {
}

TaskFilter TaskFilter::FromParams(const QJsonObject &params) {
	auto parsed = Params();
	parsed.fileTypes = StringArray(
		params.value(QStringLiteral("fileTypes")).toArray(),
		false);
	parsed.sizeOperator = params.value(
		QStringLiteral("sizeOperator")).toString();
	parsed.sizeValue = params.value(
		QStringLiteral("sizeValue")).toInteger();
	parsed.sizeUnit = params.value(QStringLiteral("sizeUnit")).toString();
	parsed.durationOperator = params.value(
		QStringLiteral("durationOperator")).toString();
	parsed.durationValue = params.value(
		QStringLiteral("durationValue")).toInteger();
	parsed.durationUnit = params.value(
		QStringLiteral("durationUnit")).toString();
	parsed.videoMode = params.value(
		QStringLiteral("videoResolutionMode")).toString();
	parsed.videoResolutions = StringArray(
		params.value(QStringLiteral("videoResolutions")).toArray(),
		true);
	parsed.photoMode = params.value(
		QStringLiteral("photoResolutionMode")).toString();
	parsed.photoResolutions = StringArray(
		params.value(QStringLiteral("photoResolutions")).toArray(),
		true);
	parsed.fromMillis = Millis(params.value(
		QStringLiteral("startTime")).toString());
	parsed.toMillis = Millis(params.value(
		QStringLiteral("endTime")).toString());
	parsed.includes = SplitKeywords(params.value(
		QStringLiteral("contentKeywords")).toString());
	parsed.excludes = SplitKeywords(params.value(
		QStringLiteral("excludeKeywords")).toString());
	parsed.interactions = SplitTrimmed(params.value(
		QStringLiteral("interactionKeyword")).toString());
	parsed.members = ParseMembers(params.value(
		QStringLiteral("chatMembers")).toArray());
	return TaskFilter(std::move(parsed));
}

bool TaskFilter::matches(const MessageView &message) const {
	return matches(
		message.chatId,
		message.senderId,
		message.dateSeconds,
		message.text,
		message.links);
}

bool TaskFilter::matches(
		qint64 chatId,
		qint64 senderId,
		qint64 epochSeconds,
		const QString &text,
		const std::vector<MessageLink> &links) const {
	return keywords(text)
		&& window(epochSeconds)
		&& members(chatId, senderId)
		&& interactions(links);
}

bool TaskFilter::matchesFile(const MessageView &file) const {
	if (!_params.fileTypes.empty()
		&& !Contains(_params.fileTypes, file.mediaType)) {
		return false;
	}
	if (!size(file)) {
		return false;
	}
	if (!duration(file)) {
		return false;
	}
	if (!media(file)) {
		return false;
	}
	return members(file.chatId, file.senderId) && interactions(file.links);
}

qint64 TaskFilter::fromMillis() const {
	return _params.fromMillis;
}

qint64 TaskFilter::toMillis() const {
	return _params.toMillis;
}

bool TaskFilter::keywords(const QString &text) const {
	// 原版 check5：包含词必须命中其一，排除词一个都不能命中。比的是**原文**。
	if (!_params.includes.empty()) {
		const auto haystack = text.toLower();
		if (haystack.trimmed().isEmpty()) {
			return false;
		}
		auto hit = false;
		for (const auto &keyword : _params.includes) {
			if (haystack.contains(keyword.toLower())) {
				hit = true;
				break;
			}
		}
		if (!hit) {
			return false;
		}
	}
	if (!_params.excludes.empty()) {
		const auto haystack = text.toLower();
		if (!haystack.trimmed().isEmpty()) {
			for (const auto &keyword : _params.excludes) {
				if (haystack.contains(keyword.toLower())) {
					return false;
				}
			}
		}
	}
	return true;
}

bool TaskFilter::window(qint64 epochSeconds) const {
	// 原版 check3：消息**秒**×1000 后与配置的**毫秒**比较，两端 0 = 不限。
	const auto millis = epochSeconds * 1000LL;
	if (_params.fromMillis > 0 && millis < _params.fromMillis) {
		return false;
	}
	return !(_params.toMillis > 0 && millis > _params.toMillis);
}

bool TaskFilter::members(qint64 chatId, qint64 senderId) const {
	if (_params.members.empty()) {
		return true;
	}
	for (const auto &entry : _params.members) {
		if (entry.chatId != chatId) {
			continue;
		}
		if (!entry.includeUsers.empty()
			&& !Contains(entry.includeUsers, senderId)) {
			return false;
		}
		if (Contains(entry.excludeUsers, senderId)) {
			return false;
		}
	}
	return true;
}

bool TaskFilter::interactions(const std::vector<MessageLink> &links) const {
	// 原版 checkIIiiIiIIIi6：内联键盘按钮的**文字**里要出现互动词之一。
	//
	// 三个前提，缺一即放行：消息没有 URL 按钮、配置里没有互动词、
	// 按钮文字或 URL 为空。注意比的是按钮文字不是 URL ——
	// 配「下载」是想匹配"下载"按钮，不是匹配域名。
	if (links.empty() || _params.interactions.empty()) {
		return true;
	}
	for (const auto &link : links) {
		if (link.url.trimmed().isEmpty() || link.text.trimmed().isEmpty()) {
			continue;
		}
		const auto text = link.text.toLower();
		for (const auto &keyword : _params.interactions) {
			if (text.contains(keyword.toLower())) {
				return true;
			}
		}
	}
	return false;
}

bool TaskFilter::size(const MessageView &file) const {
	// 原版 checkIIiiIiIIIi7 的大小段：只认 lte / gte，其它算子不生效。
	if (_params.sizeOperator.isEmpty() || _params.sizeValue <= 0) {
		return true;
	}
	const auto actual = std::max(qint64(0), file.size);
	const auto limit = Measure(_params.sizeValue, _params.sizeUnit);
	if (_params.sizeOperator == QStringLiteral("lte")) {
		return (actual <= limit);
	} else if (_params.sizeOperator == QStringLiteral("gte")) {
		return (actual >= limit);
	}
	return true;
}

bool TaskFilter::duration(const MessageView &file) const {
	// 原版 checkIIiiIiIIIi7 的时长段。
	//
	// 两道前提：媒体类型是 video/audio，且文件时长 > 0。少了任何一道这段就直接
	// 跳过 —— 所以给"文档"配时长条件不会把文档全丢掉。
	if (_params.durationOperator.isEmpty() || _params.durationValue <= 0) {
		return true;
	}
	if (file.mediaType != MediaType::Video()
		&& file.mediaType != MediaType::Audio()) {
		return true;
	}
	if (file.durationSeconds <= 0) {
		return true;
	}
	const auto limit = MeasureSeconds(
		_params.durationValue,
		_params.durationUnit);
	if (_params.durationOperator == QStringLiteral("lte")) {
		return (file.durationSeconds <= limit);
	} else if (_params.durationOperator == QStringLiteral("gte")) {
		return (file.durationSeconds >= limit);
	}
	return true;
}

bool TaskFilter::media(const MessageView &file) const {
	// 只有 video / photo 走方向 + 分辨率。
	if (file.mediaType == MediaType::Video()) {
		return resolution(file, _params.videoMode, _params.videoResolutions);
	} else if (file.mediaType == MediaType::Photo()) {
		return resolution(file, _params.photoMode, _params.photoResolutions);
	}
	return true;
}

bool TaskFilter::resolution(
		const MessageView &file,
		const QString &mode,
		const std::vector<QString> &resolutions) {
	// 原版 checkIIiiIiIIIi5。
	//
	// ## 一个反直觉的地方：档位要生效，必须同时配了方向
	// 原版在方向块之后有一句 `if (resolutions == null || mode == null) return true;`，
	// 也就是**只勾档位、方向留 "all" 时，档位条件根本不生效**。前端新建任务默认就把
	// videoResolutionMode 填成 "all"，所以"只按分辨率筛"在原版里其实是一条死路径。
	//
	// 这不是漏写，也不是可以顺手"修好"的地方：修了会让同一份配置在我们这里
	// **少下**一批原版会下的文件，而差分闸门看不到（要活的 TDLib 才走得到）。
	// 所以照抄，并在单测里钉死。
	const auto byMode = !mode.trimmed().isEmpty()
		&& (mode != QStringLiteral("all"));
	const auto byRung = !resolutions.empty();
	if (!byMode && !byRung) {
		return true;
	}
	// 没有宽高的文件（音频 / 文档 / 无缩略图的视频）过不了任何方向/分辨率条件。
	if (file.width <= 0 || file.height <= 0) {
		return false;
	}
	if (byMode) {
		if (mode == QStringLiteral("landscape") && file.width <= file.height) {
			return false;
		}
		if (mode == QStringLiteral("portrait") && file.height <= file.width) {
			return false;
		}
	}
	// 原版这一句让"只配档位"失效，见上面注释。
	if (!byRung || !byMode) {
		return true;
	}
	if (AllRungs(resolutions)) {
		return true;
	}
	const auto shortSide = std::min(file.width, file.height);
	for (const auto &rung : resolutions) {
		if (RungMatches(shortSide, rung)) {
			return true;
		}
	}
	return false;
}

bool TaskFilter::RungMatches(int shortSide, const QString &rung) {
	if (rung.trimmed().isEmpty()) {
		return false;
	}
	if (rung == RungSmaller()) {
		return (shortSide < kSmallerLimit);
	} else if (rung == QStringLiteral("480p")) {
		return (std::abs(shortSide - 480) <= kTolerance);
	} else if (rung == QStringLiteral("720p")) {
		return (std::abs(shortSide - 720) <= kTolerance);
	} else if (rung == QStringLiteral("1080p")) {
		return (std::abs(shortSide - 1080) <= kTolerance);
	} else if (rung == RungLarger()) {
		return (shortSide > kLargerLimit);
	}
	return false;
}

QString TaskFilter::RungSmallerValue() {
	return RungSmaller();
}

QString TaskFilter::RungLargerValue() {
	return RungLarger();
}

namespace {

// 三档单位 + 相邻两档的换算倍数（`steps[i]` 是 i-1 档到 i 档的倍数）。
// 数组顺序和 `Measure()` / `MeasureSeconds()` 里的判断必须一致。
struct UnitScale {
	std::array<QString, 3> units;
	std::array<qint64, 3> steps;
};

[[nodiscard]] UnitScale SizeScale() {
	return {
		{ QStringLiteral("KB"), QStringLiteral("MB"), QStringLiteral("GB") },
		{ 1, 1024LL, 1024LL },
	};
}

[[nodiscard]] UnitScale DurationScale() {
	return {
		{ UnitSecond(), UnitMinute(), UnitHour() },
		{ 1, 60LL, 60LL },
	};
}

[[nodiscard]] int UnitIndex(const UnitScale &scale, const QString &unit) {
	for (auto i = 0; i != int(scale.units.size()); ++i) {
		if (scale.units[i] == unit) {
			return i;
		}
	}
	return 0;
}

[[nodiscard]] bool Normalize(
		double value,
		const QString &unit,
		const UnitScale &scale,
		qint64 *outValue,
		QString *outUnit) {
	if (value <= 0.) {
		return false;
	}
	auto index = UnitIndex(scale, unit);
	auto scaled = value;
	while (index > 0 && scaled != std::floor(scaled)) {
		scaled *= double(scale.steps[index]);
		--index;
	}
	const auto rounded = qint64(std::llround(scaled));
	if (rounded <= 0) {
		return false;
	}
	*outValue = rounded;
	*outUnit = scale.units[index];
	return true;
}

} // namespace

bool TaskFilter::NormalizeSize(
		double value,
		const QString &unit,
		qint64 *outValue,
		QString *outUnit) {
	return Normalize(value, unit, SizeScale(), outValue, outUnit);
}

bool TaskFilter::NormalizeDuration(
		double value,
		const QString &unit,
		qint64 *outValue,
		QString *outUnit) {
	return Normalize(value, unit, DurationScale(), outValue, outUnit);
}

} // namespace Ff
