/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <set>

namespace Ff {
namespace FileName {

// 默认文件名长度上限。与 tg-ff 的 FileNames.DEFAULT_MAX_LENGTH 一致。
inline constexpr auto kDefaultMaxLength = 200;

// 文件名净化。对应 tg-ff 的 FileNames.sanitize。
//
// 顺序不能调整 —— 很多步是"在上一步结果上再收一遍"，换序就会把 <b> 之类的
// 实体当标签删掉。每一步都照抄原版。
//
// maxLength 是结果长度上限；扩展名会尽量保住，被截的是主名。
// 输入为空白或净化后什么都不剩时返回 "unnamed"。
[[nodiscard]] QString Sanitize(
	const QString &value,
	int maxLength = kDefaultMaxLength);

// 在 directory 下给 name 找一个不冲突的文件名：
// 先试原名，撞了就试 base_1.ext、base_2.ext……
//
// 为什么要这一步：用户选"保存到下载目录"，同一张图下两次就会覆盖。
// 返回的是**不含目录**的文件名，调用方自己拼路径。
[[nodiscard]] QString UniqueIn(const QString &directory, const QString &name);

// 同上，但额外把**本批次已经认领、还没落盘**的名字也算作冲突。
//
// 只查文件系统的版本有个致命窗口：下载是"先把一整页条目排进队列，再慢慢落盘"，
// 同一页里两个消息如果算出同一个文件名（默认命名规则就用原始文件名，
// `video.mp4` / `IMG_0001.jpg` 这种重名非常常见），两次调用都会看到"磁盘上还没有"，
// 于是拿到同一个路径 —— 后落盘的那个静默覆盖前一个，两条都记成功，实际只剩一份文件。
//
// reserved 里放已认领的绝对路径（小写）；命中空闲名字时函数会把结果写回去，
// 所以调用方只需要传同一个集合，不用自己插入。
[[nodiscard]] QString UniqueIn(
	const QString &directory,
	const QString &name,
	std::set<QString> *reserved);

// 取扩展名（不含点）。没有或不像扩展名时返回空串。
[[nodiscard]] QString Extension(const QString &name);

} // namespace FileName
} // namespace Ff
