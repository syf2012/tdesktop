/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <functional>
#include <vector>

namespace Ff {
namespace SendPlan {

// 一条要发出去的消息：文案 + 若干文件。
//
// 纯文本模式下 files 为空（一个 Excel 行 = 一条纯文本消息）。
struct Group {
	QString caption;
	std::vector<QString> files;
};

struct Plan {
	// 目标会话 id，已去重。
	std::vector<qint64> targets;

	std::vector<Group> groups;

	// false = sendMode == "fileAndText"（文件夹模式）；
	// true  = 其它值（Excel 每行一条纯文本）。
	bool textMode = false;

	// 一个候选都没有 = 这个任务发不出去东西，调用方应该拒接。
	//
	// 注意**不看**"组里有没有文件"：文件夹模式下空组是一条逐目标的失败行
	// （tg-ff 记「没有可发送的文件」），不是"任务没活干"。
	[[nodiscard]] bool empty() const {
		return targets.empty() || groups.empty();
	}
};

// 列一个目录下的直接子项（文件 + 子目录）。抽出来是为了离线单测。
using FileLister = std::function<std::vector<QString>(const QString &)>;

// 读一张表的某一列（一行一个值）。生产实现以后接原生 xlsx 读表。
using TextReader = std::function<std::vector<QString>(const QString &)>;

// 从任务参数解析「发什么、发给谁」。
//
// 逐条对齐 tg-ff 的 SendPlan.of()，包括几个刻意照抄的怪癖：
//
//   1. sendMode 分流**只认 "fileAndText"**，空值也当 fileAndText。
//      tg-ff 那边用 equalsIgnoreCase + trim 容错，这里保持一致。
//   2. 文件夹模式三种分组（sorted）：
//        1 按文件名排序，每 ct 个一组
//        2 按最后修改时间排序，每 ct 个一组
//        3 按子目录分组（组内按文件名；ct 忽略），**空子目录也成一组**
//   3. 文案优先级：fileNameAsText → 组内文件名（换行分隔）；
//      否则 → attachmentText 表的第 N 行（N = 组序号，从 0 起），越界给空串。
//      tg-ff 的原版这里是 `size() >= i`，i == size 时会越界抛异常；
//      本树按 `i < size` 实现，不复现那个崩溃。
//   4. 纯文本模式跳过空行 —— Excel 尾部常有空行，发出去会把目标会话刷满空消息。
//
// lister / reader 传 nullptr 用默认实现（QDir / 空表）。
[[nodiscard]] Plan Parse(
	const QJsonObject &params,
	FileLister lister = nullptr,
	TextReader reader = nullptr);

} // namespace SendPlan
} // namespace Ff
