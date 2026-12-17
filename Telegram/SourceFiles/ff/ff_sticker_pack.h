/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "data/data_file_origin.h"

#include <memory>
#include <vector>

class DocumentData;

namespace ChatHelpers {
class Show;
} // namespace ChatHelpers

namespace Ff {
namespace StickerPack {

// 贴纸 / emoji 包右上角菜单的「打包下载」。
//
// 把整包的文档（静态 .webp / 动画 .tgs / 视频 .webm）逐个下到临时目录，
// 再打成一个 zip 存到用户选的位置。
//
// 几个刻意的取舍：
//   - **不压缩**（zip stored）：webp/tgs/webm 本来已经压过，deflate 没收益，
//     还能让 writer 保持只依赖 QtCore（见 `ff_zip.h`）；
//   - 单个文件失败**不中断**整包：能下多少打多少，最后按"成功 N / 失败 M"
//     报一句。全都失败才算整次失败；
//   - 只打调用方给的那批文档。包里还有没加载的部分不会自己去补请求 ——
//     补请求要再走一遍 `getStickerSet`，失败路径比这里多得多，先不做。
//
// `origin` 用 `Data::FileOriginStickerSet(setId, accessHash)`，下载器靠它
// 解析文件引用 / DC，别随手给一个空的。
void Show(
	std::shared_ptr<ChatHelpers::Show> show,
	Data::FileOrigin origin,
	QString title,
	std::vector<not_null<DocumentData*>> documents);

} // namespace StickerPack
} // namespace Ff
