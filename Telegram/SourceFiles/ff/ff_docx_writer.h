/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QString>

#include <vector>

namespace Ff {
namespace Docx {

// 一张要嵌进 docx 的图片。
//
// width/height 是**像素**，由调用方负责填（QImageReader 在 QtGui 里，
// 本模块刻意只依赖 QtCore，好在没有完整 tdesktop 构建环境时也能离线自检）。
// 填 0 表示"量不出来"，writer 会按 4:3 的默认比例塞进去，至少不裂。
struct Image {
	QString path;
	int width = 0;
	int height = 0;

	// 内联图片：塞进**当前文字段落**，和文字同一行，不单独成段。
	//
	// 自定义 emoji 就是这种 —— 它是文字行首的一个小图标，如果按块级图片
	// 处理会独占一段，和消息里"emoji 在文字旁边"完全不一致。
	// 内联图片固定行内高度（见 `kEmojiImageHeightPixels`），宽度按原图比例。
	bool inlined = false;
};

// 一个按顺序输出的内容块。
//
// 以前 Content 是 `QString text + vector<Image> images`，writer 先写完所有文字
// 再把所有图片堆在末尾 —— 图片在消息里的位置全丢了。改成块以后，调用方按
// 消息里的实际顺序交错填 Text / Image，writer 照单输出。
struct Block {
	enum class Type {
		Text,
		Image,
	};

	Type type = Type::Text;

	// type == Text 时有效。'\n' 分段。
	QString text;

	// type == Image 时有效。
	Image image;
};

struct Content {
	// 标题留空就不写标题段。目前 UI 没用到，先留着。
	QString title;

	// 正文块，按消息里的顺序排列。
	std::vector<Block> blocks;
};

struct Result {
	bool ok = false;
	QString error;

	// 实际嵌进 docx 的图片数。
	int imagesWritten = 0;

	// 给了但没能嵌进去的图片数（文件打不开 / 空文件 / docx 不认的格式）。
	//
	// 这个字段存在的理由：调用方可能"文字 + 图片"一起导，文字写成功了
	// 但图片全被跳过 —— 只看 `ok` 的话会报"导出成功"，用户拿到一个
	// 有字没图的文档还不知道为什么。
	int imagesSkipped = 0;
};

// 生成一个最小可用的 .docx（WordprocessingML）。
//
// 为什么手写 zip 而不用 minizip：
//   1. docx 里除了图片都是几百字节的 xml，用 stored（不压缩）体积差别可以忽略，
//      图片本身已经是 jpeg/png，再 deflate 也压不动；
//   2. 不依赖 desktop-app::external_minizip 是否真的链进了当前目标；
//   3. 纯 QtCore + 手写字节，能进 ff/tests 离线跑，产物可以用 Python zipfile 验。
//
// 失败时 target 可能已被创建成半截文件，调用方自己决定要不要删。
[[nodiscard]] Result Write(const QString &target, const Content &content);

// 转义成 XML 文本节点内容。导出去给单测。
[[nodiscard]] QString XmlEscape(const QString &value);

} // namespace Docx
} // namespace Ff
