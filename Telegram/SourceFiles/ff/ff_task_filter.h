/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ff/ff_message_view.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <vector>

namespace Ff {

// 某个会话的成员白/黑名单。对应 tg-ff 的 MessageFilter.Members。
struct ChatMembers {
	qint64 chatId = 0;
	std::vector<qint64> includeUsers;
	std::vector<qint64> excludeUsers;
};

// 消息级 + 文件级的完整筛选树。对应 tg-ff 的 MessageFilter（原版
// RichTextService 里"判定"那一半）。
//
// ## 两道入口，别混
//   matches()     —— 只看消息本身：关键词、时间窗、成员、互动词。
//                    **不看**文件类型 / 大小 / 时长 / 分辨率。
//   matchesFile() —— 看文件属性：类型、大小、时长、方向、分辨率，
//                    末尾再叠一次成员 + 互动词。
// 原版调用顺序是"消息过 matches，然后每条文件过 matchesFile"，两条链都过才落盘。
// 单看名字很容易以为 matches() 是全量判定 —— 不是。
//
// ## 成员 / 互动词为什么出现两次
// matchesFile() 末尾又调了一次成员判定。看着像重复，其实是给"文件级入口被单独
// 调用"准备的（下载分支直接对消息本身调 matchesFile，那时没有消息级检查兜底）。
// 照抄，不合并。
//
// ## 三个容易看错的地方
//   1. sizeValue / durationValue 只在 > 0 时生效；填 0 表示"不筛"，
//      不是"筛 0 字节"。
//   2. 时长条件只对 video / audio 生效，而且要求文件时长 > 0
//      （没时长的文档不会因为配了时长条件被丢掉）。
//   3. 分辨率档位比的是**短边**，而且**只配方向不配档位时只按方向判、
//      只配档位不配方向时档位不生效**（原版缺陷，见 resolution() 的注释）。
class TaskFilter final {
public:
	struct Params {
		// 文件级
		std::vector<QString> fileTypes;
		QString sizeOperator;
		qint64 sizeValue = 0;
		QString sizeUnit;
		QString durationOperator;
		qint64 durationValue = 0;
		QString durationUnit;
		QString videoMode;
		std::vector<QString> videoResolutions;
		QString photoMode;
		std::vector<QString> photoResolutions;

		// 消息级
		std::vector<QString> includes;
		std::vector<QString> excludes;
		qint64 fromMillis = 0;
		qint64 toMillis = 0;
		std::vector<ChatMembers> members;
		std::vector<QString> interactions;
	};

	TaskFilter() = default;
	explicit TaskFilter(Params params);

	// 从任务/自动化的 params 构造（只解析判定要用的键，其余键归命名和引擎）。
	[[nodiscard]] static TaskFilter FromParams(const QJsonObject &params);

	// 消息级判定。false = 这条消息整条丢掉。
	[[nodiscard]] bool matches(const MessageView &message) const;

	// 消息级判定的散参数版本 —— 给拿不到 MessageView 的地方用（导出的行对象）。
	[[nodiscard]] bool matches(
		qint64 chatId,
		qint64 senderId,
		qint64 epochSeconds,
		const QString &text,
		const std::vector<MessageLink> &links) const;

	// 文件级判定。false = 这个文件不落盘（消息本身可以仍然保留）。
	[[nodiscard]] bool matchesFile(const MessageView &file) const;

	// 时间窗起点 / 终点（毫秒，0 = 不限）。
	//
	// 扫描循环要用起点做**提前收尾**：消息按时间倒序翻，一旦翻到比起点还老的
	// 那页，后面的都不用再翻。
	[[nodiscard]] qint64 fromMillis() const;
	[[nodiscard]] qint64 toMillis() const;

	// 短边落在哪个档位。边界是**闭区间**（480p = 400..560），
	// "更小"是 <400、"更大"是 >1160，档位之间有空档（561..639 谁都不匹配）——
	// 原版就这样，不是漏写。导出给单测。
	[[nodiscard]] static bool RungMatches(int shortSide, const QString &rung);

	// 五个档位里那两个**用中文当协议值**的（"更小" / "更大"）。
	// 原版就是这样存的，UI 里给选项赋值必须走这两个函数，
	// 别自己拼字面量 —— 拼错了筛选静默失效，不报任何错。
	[[nodiscard]] static QString RungSmallerValue();
	[[nodiscard]] static QString RungLargerValue();

	// 把"用户填的小数 + 单位"规整成引擎能吃的整数对。
	//
	// `sizeValue` / `durationValue` 是 qint64，`Measure()` / `MeasureSeconds()`
	// 也是整数乘法 —— 界面上允许填 1.5 MB / 0.5 分钟（原版输入框 step=0.01），
	// 直接截断会把 0.5 变成 0，而 0 的含义是"不筛"，条件**静默消失**。
	// 所以带小数就往下一档换（1.5 MB → 1536 KB），换到最小档还带小数才四舍五入。
	//
	// 返回 false = 值不合法（<= 0，或换算后不足 1 个最小单位）。
	[[nodiscard]] static bool NormalizeSize(
		double value,
		const QString &unit,
		qint64 *outValue,
		QString *outUnit);
	[[nodiscard]] static bool NormalizeDuration(
		double value,
		const QString &unit,
		qint64 *outValue,
		QString *outUnit);

private:
	[[nodiscard]] bool keywords(const QString &text) const;
	[[nodiscard]] bool window(qint64 epochSeconds) const;
	[[nodiscard]] bool members(qint64 chatId, qint64 senderId) const;
	[[nodiscard]] bool interactions(const std::vector<MessageLink> &links) const;

	[[nodiscard]] bool size(const MessageView &file) const;
	[[nodiscard]] bool duration(const MessageView &file) const;
	[[nodiscard]] bool media(const MessageView &file) const;
	[[nodiscard]] static bool resolution(
		const MessageView &file,
		const QString &mode,
		const std::vector<QString> &resolutions);

	Params _params;

};

} // namespace Ff
