/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "data/data_types.h"

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {
namespace MessageExport {

// 消息右键菜单的「图文转存docx文件」。
//
// 语义对齐 tg-ff 的 exportMessageDocx(payload)：把一条消息的**正文 + 媒体**
// 打成一个 .docx。相册按整组处理 —— tg-ff 那边 medias 是消息自己的数组，
// 而 tdesktop 里一条消息只是相册中的一张，右键任意一张都该导出整组，
// 否则用户看到的是一张图配不上 caption。
//
// 媒体范围（和 tg-ff 的 collectMedias 对齐）：
//   - 照片（Data::PhotoData）→ 原图
//   - 图片文档（document->isImage()）→ 原图
//   - 视频（document->isVideoFile()）→ 缩略图
//
// 视频只导缩略图不导本体：tg-ff 那边传的也是 thumbnailPath，语义一致，
// 而且没人指望一个 .docx 里塞几百 MB 的 mp4。
//
// 下载是异步的，中途失败的那一张只跳过、不中断整次导出。
// 全部结束（成功或失败）都会弹 toast。
void ShowDocx(
	not_null<Window::SessionController*> controller,
	FullMsgId itemId);

} // namespace MessageExport
} // namespace Ff
