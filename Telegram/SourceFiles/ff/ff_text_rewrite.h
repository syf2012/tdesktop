/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <vector>

namespace Ff {

// 正文里的一个实体。**故意不是 `Ui::Text::EntityInText`**：
// 那个在 lib_ui 里，会经 base/basic_types.h 拖进 GSL，这个模块就没法
// 单独链成 exe 做离线验证了（见 MEMORY-FF-FEATURES 的"叶子模块"一节）。
//
// 重排算法只关心两件事：**是不是链接**、**链接的载荷是什么**。
// 其它实体（加粗、代码、emoji……）只需要在替换时"整条平移 / 拆头尾"，
// 具体类型原样带过去即可 —— 所以类型用不透明的 `typeCode`，
// 由调用方（tdesktop 边界层）自己解释。
struct TextEntity {
	// 对应 TDLib 的 TextEntityTypeUrl / TextEntityTypeTextUrl。
	// 这两个判定**覆盖面不一样**，是照抄原版的结果，不要"顺手统一"：
	//   - 合并/吞并链接区段时只认 `TextUrl`（带文字的按钮）；
	//   - 跨替换边界时丢弃的链接认两种（裸 URL 也丢）。
	enum class Kind {
		Other = 0,
		Url = 1,
		TextUrl = 2,
	};

	int offset = 0;
	int length = 0;
	Kind kind = Kind::Other;

	// 调用方自定义的类型码，引擎不解释、只搬运（`EntityType` 的整数值）。
	int typeCode = 0;

	// 实体载荷。TextUrl 是按钮 url，CustomEmoji 是 document id，Pre 是语言……
	// 引擎只读它来"原样搬运"，不解释内容。
	QString data;
};

// 一段带实体的正文。对应 TDLib 的 FormattedText。
struct RewrittenText {
	QString text;
	std::vector<TextEntity> entities;
};

// 一对逐词替换：`search` → `to`。对应原版 `RichTextServiceCallback4`。
struct TextReplacement {
	QString search;
	QString to;
};

// 一次改写要用到的全部配置。对应原版 `RichTextServiceCallback3`。
//
// 注意 `linkReplacement` 为空串 ≠ 没配：原版用"非空白才赋值"区分，
// 所以这里用 `hasLinkReplacement` 显式表达"配了，但配的是空串 ⇒ 删掉链接文字"。
struct TextRewriteOptions {
	// 整篇替换；非空时**源文本连它的实体都不参与**（原版第 1 步早退）。
	QString override;

	// `removeLinkInfo`：把正文里的链接区段整段换掉 / 删掉。
	bool stripLinks = false;

	QString linkReplacement;
	bool hasLinkReplacement = false;

	std::vector<TextReplacement> replacements;

	QString prefix;
	QString suffix;

	// 这条配置会不会动到源文本。false 时调用方可以整个跳过。
	[[nodiscard]] bool active() const;
};

// `forwardTextChange` 那七个键的解析结果 + 启动时读一次 Excel。
//
// 键名不能自己翻译（前端面板写进配置的就是这几个字符串），改名字等于让
// 已存配置全部失效 —— 和项目里其它协议常量一样，照抄。
class TextRewriteConfig {
public:
	// 默认构造 = "什么都没配"（`empty()` 为真）。放在 public 是因为它要当
	// 别的结构体的成员（`TaskSinkForward::Options`），私有默认构造会让那个
	// 结构体变成不可默认构造。
	TextRewriteConfig() = default;

	// 解析 `forwardTextChange` 对象。`json` 为空对象 = "什么都没配"。
	[[nodiscard]] static TextRewriteConfig Parse(const QJsonObject &json);

	// 读 `replaceAllTextFile`。**只在任务启动时调一次**（原版 `TextHandler#apply()`
	// 就是启动时调），之后每条消息只是从读出来的行里随机取一条 ——
	// 所以任务跑起来之后再改那个 Excel 不会生效，这是原版行为。
	void load();

	// 全空时调用方可以跳过整个重排。
	[[nodiscard]] bool empty() const;

	// 拼成引擎要的配置。**每条消息都要重新调一次**：
	// 链接文案与整篇替换文案都是"每条随机取一条"（原版防刷屏的设计意图），
	// 算好一次复用就等于 50 条消息用同一句。
	[[nodiscard]] TextRewriteOptions options() const;

	// 已读出来的整篇替换候选条数（日志与单测用）。
	[[nodiscard]] int overrideCount() const;

private:
	bool _removeLinkInfo = false;
	std::vector<QString> _linkReplacements;
	std::vector<QString> _searchTerms;
	std::vector<QString> _replaceTerms;
	QString _overrideFile;
	QString _prefix;
	QString _suffix;
	std::vector<QString> _overrides;
};

// 按配置重排一段正文。原版 `RichTextService#formattedText`。
//
// 五步，**顺序不能换**：
//   1. 整篇替换（配了就直接返回，源文本一概不看）
//   2. 链接替换（URL / TextUrl 区段合并后整段换掉）
//   3. 逐词替换（`replacements` 按下标成对）
//   4. 前缀 / 后缀（用 `\n` 拼）
//   5. 收尾消毒（丢越界实体、按偏移排序）
//
// 第 2、3 步必须重排实体：换完字符串之后原来的偏移全部失效，直接用
// 要么错位（把"的"字下面画成链接），要么越界 —— TDLib 会直接拒收整条消息。
[[nodiscard]] RewrittenText RewriteText(
	const RewrittenText &source,
	const TextRewriteOptions &options);

// 只做消毒（丢非法实体 + 按偏移稳定排序）。导出给单测和发送侧复用。
[[nodiscard]] std::vector<TextEntity> SanitizeEntities(
	const QString &text,
	std::vector<TextEntity> entities);

} // namespace Ff
