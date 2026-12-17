/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_throttle.h"

#include <QtCore/QJsonValue>
#include <QtCore/QRandomGenerator>

#include <algorithm>

namespace Ff {
namespace {

// 原版 `getLongValue` 的等价物。params 里可能是 int 也可能是 double
// （QJsonValue 只有 double），字符串按 0 处理 —— 原版 fastjson2 的
// getLongValue 对字符串会尝试解析，但任务参数是前端写的数字，
// 走到字符串说明数据本身坏了，按 0 更安全（不会意外睡很久）。
[[nodiscard]] qint64 JsonSeconds(const QJsonObject &params, const char *key) {
	const auto value = params.value(QLatin1String(key));
	if (value.isDouble()) {
		return qint64(value.toDouble());
	}
	return 0;
}

} // namespace

qint64 ThrottleMeasureSeconds(qint64 value, const QString &unit) {
	// 原版是 hashCode 开 switch 再 equals 确认，三个 case 分别是
	// 原值 / ×60 / ×3600，兜底 return l。这里照抄那个兜底语义。
	if (unit == QStringLiteral("分钟")) {
		return value * 60;
	} else if (unit == QStringLiteral("小时")) {
		return value * 60 * 60;
	}
	return value;
}

Throttle ParseThrottle(const QJsonObject &params) {
	auto result = Throttle();
	const auto unit = params.value(
		QStringLiteral("stepTimeUnit")).toString();
	result.lowerSeconds = ThrottleMeasureSeconds(
		JsonSeconds(params, "stepTimeValue1"),
		unit);
	result.upperSeconds = ThrottleMeasureSeconds(
		JsonSeconds(params, "stepTimeValue2"),
		unit);
	return result;
}

qint64 Throttle::pickMillis() const {
	const auto lower = lowerSeconds * 1000;
	const auto upper = upperSeconds * 1000;
	// 原版：V2 <= V1（含相等）时固定睡 V1，没有"相等就不睡"的短路。
	if (upper <= lower) {
		return (lower > 0) ? lower : 0;
	}
	// `bounded(int, int)` 只收 int。用户把单位填成"小时"再填个大数就能溢出
	// （1000 小时 = 3.6e9 ms），所以两头都夹一下。
	// 10^9 ms ≈ 11.5 天，比任何合理的节流值都大得多。
	constexpr auto kMaxMillis = qint64(1000) * 1000 * 1000;
	const auto safeLower = int(std::clamp<qint64>(lower, 0, kMaxMillis));
	const auto safeUpper = int(std::clamp<qint64>(upper, 0, kMaxMillis));
	if (safeUpper <= safeLower) {
		return safeLower;
	}
	return QRandomGenerator::global()->bounded(safeLower, safeUpper);
}

} // namespace Ff
