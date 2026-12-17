/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ff/ff_text_rewrite.h"

#include <QtCore/QString>

#include <vector>

namespace Ff {

// 内联键盘里的 URL 按钮。对应 tg-ff 的 MessageView.Link。
struct MessageLink {
	QString text;
	QString url;
};

// 媒体类型字面量。**筛选配置里的 fileTypes 比的就是这串字面量**，
// 与 tg-ff 的 MessageView 常量一一对应：不能翻译、不能大写、不能加前缀。
//
// 用函数而不是 namespace 级常量，是为了避免每个 TU 各建一份 QString 静态对象。
namespace MediaType {
[[nodiscard]] inline QString Text() { return QStringLiteral("text"); }
[[nodiscard]] inline QString Photo() { return QStringLiteral("photo"); }
[[nodiscard]] inline QString Video() { return QStringLiteral("video"); }
[[nodiscard]] inline QString Audio() { return QStringLiteral("audio"); }
[[nodiscard]] inline QString Document() { return QStringLiteral("document"); }
[[nodiscard]] inline QString Animation() { return QStringLiteral("animation"); }
[[nodiscard]] inline QString Unsupported() {
	return QStringLiteral("unsupported");
}
} // namespace MediaType

// 筛选与命名的输入：一条消息里**判定和命名真正用到**的那些字段。
//
// 为什么不直接用 HistoryItem：
//   1. 这两个模块是纯逻辑，接上 HistoryItem 就等于把 lib_ui / lib_mtp / lib_data
//      全拖进来，单测和独立编译都做不了；
//   2. HistoryItem 的字段是"tdesktop 语义"，而筛选配置的语义是 tg-ff 的
//      （比如 mediaType 的七种取值、size 取主文件而不是缩略图、文档按 mime 改判成
//      photo/video/audio）。翻译只做一次，放在引擎里，这里只认结果。
//
// 相册子消息（Java 侧的 children）不在这里：相册聚合是引擎的事（AlbumWindow），
// 筛选器逐条判，不需要知道"我属于哪个相册"。
struct MessageView {
	qint64 chatId = 0;
	qint64 messageId = 0;
	qint64 senderId = 0;
	QString senderName;
	qint64 dateSeconds = 0;
	qint64 threadId = 0;
	qint64 albumId = 0;

	// MediaType::* 之一。
	QString mediaType;

	// 富文本原文（tg-ff 里是 HTML）。关键词筛的是**原文**，命名链才转纯文本 ——
	// 两处口径不同是原版行为，见 TaskFilter::matches / TaskNaming::fileName。
	QString text;

	// `text` 的实体。偏移是 UTF-16（QString 下标），和 `text` 同一套坐标。
	//
	// 只有转发改写（`forwardTextChangeEnabled`）读它：换掉字符串之后原来的
	// 偏移全部失效，必须把实体重排一遍，否则 TDLib 会整条拒收。
	// 筛选和命名只看纯文本，不看实体 —— 所以这两个模块拿到空 vector 也能跑。
	std::vector<TextEntity> entities;

	qint64 size = 0;
	qint64 durationSeconds = 0;
	int width = 0;
	int height = 0;

	// 原始文件名（不含目录）。
	QString fileName;

	// 被回复/评论的那条是不是频道评论。只有 {replyContent} / {replyTime} 读它。
	bool reply = false;

	int fileId = 0;
	std::vector<MessageLink> links;
};

} // namespace Ff
