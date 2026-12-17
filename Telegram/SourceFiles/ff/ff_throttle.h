/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

namespace Ff {

// 目标之间的节流，对齐 tg-ff 的 `task/Throttle`。
//
// 原版参数是三个键：`stepTimeValue1`（下界）/ `stepTimeValue2`（上界）/
// `stepTimeUnit`（单位）。**只有发送任务和转发任务读它们** ——
// `genForward` 直接发起的那条、以及自动化（AUTO_*）都不读，
// 别顺手接到所有任务上，那会让自动化凭空变慢。
//
// ## 取值是 [V1, V2)，不是闭区间
// 原版：
//   total = (V2*1000 > V1*1000) ? nextLong(V1*1000, V2*1000) : V1*1000
// 也就是 V1 是下界、V2 是上界且上界取不到；V2 <= V1（含相等）时**固定睡 V1**。
// 原版没有"相等就不睡"的短路，唯一的短路是算出来的毫秒数 <= 0。
//
// ## 单位只有三档
// 原版 `RichTextService#measure2`：`"分钟"` ×60、`"小时"` ×3600，
// **其它任何字符串（含 `"秒"`、空串、拼错、`"ms"`）一律按秒**，不校验。
// 存下来的两个数因此单位是秒，睡的时候再 ×1000。
struct Throttle {
	// 下界，秒。
	qint64 lowerSeconds = 0;

	// 上界，秒。不大于下界时不参与取值。
	qint64 upperSeconds = 0;

	// 两个都是 0（或负数）= 不节流。原版没配这两个键时就是这个状态。
	[[nodiscard]] bool empty() const {
		return lowerSeconds <= 0 && upperSeconds <= 0;
	}

	// 这一次要睡多少毫秒。0 = 不睡。
	//
	// 用 `QRandomGenerator::global()->bounded(lowest, highest)` ——
	// Qt 这个重载本身就是 `[lowest, highest)`，和原版 `nextLong` 一致。
	[[nodiscard]] qint64 pickMillis() const;
};

// 从任务参数读节流值。缺键 = 0 = 不节流。
[[nodiscard]] Throttle ParseThrottle(const QJsonObject &params);

// 原版 `measure2` 的单位换算。单独暴露是为了能离线验证那三档。
[[nodiscard]] qint64 ThrottleMeasureSeconds(qint64 value, const QString &unit);

} // namespace Ff
