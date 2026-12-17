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

#include <optional>
#include <random>
#include <vector>

namespace Ff {

// 会话名的两样东西：标题 + 是不是"收藏夹"。
struct ChatNameInfo {
	QString title;
	bool savedMessages = false;
};

// 会话 / 话题名查询。
//
// 命名链只需要这两样，所以用接口而不是把 Data::Session 拖进来 ——
// 这样命名逻辑能脱离 lib_ui / lib_mtp 单独编译和单测。引擎侧用一个
// 包着 Data::Session 的实现填进来即可。
class ChatNames {
public:
	virtual ~ChatNames() = default;

	[[nodiscard]] virtual std::optional<ChatNameInfo> chat(
		qint64 chatId) const = 0;
	[[nodiscard]] virtual std::optional<QString> topicName(
		qint64 chatId,
		qint64 threadId) const = 0;

};

// 落盘路径与文件名的拼装。对应 tg-ff 的 NameRule（原版 RichTextService 里
// "命名"那一半）。
//
// ## 两条链，占位符不是一套
//   目录链：saveFolder / [dirStruct[0] / dirStruct[1] / ...]
//           每段 → expandDir → cleanDir（净化 + 日期兜底）
//   文件名：fileNameRule → expandFile → FileName::Sanitize
//           规则为空或展开成空 → fallbackFileName（原名 → 正文 → 时间 → 随机串）
//
// **目录段认的占位符和文件名认的不是同一批**：目录段支持 {chatName} /
// {topicName} / {messageTimeDay} / {replyContent}，文件名支持 {originalFileName} /
// {randomString} / {incrementNumber} / {messageTime}。共用的只有 {senderName} /
// {messageContent}。在原版里这是两个方法，不是一张表 —— 照抄，不合并。
//
// ## 时区不一致，是原版就这样
//   {messageTime*} / {messageTime} / {replyTime} / 目录段的日期兜底 —— 全是 **UTC**
//   文件名兜底的时间 —— 是 **本地时区**
// 看着像笔误，但它决定了"没名字的消息"落到哪个小时目录，改成本地时区会让已有任务
// 的下次运行换个目录。保持原样。
//
// ## {replyContent} 拿的是富文本原文
// {messageContent} 走 PlainText::Plain 转纯文本，{replyContent} 直接拿原文。
// 所以带格式的评论会把 <b> 带进模板 —— 紧接着 cleanDir 会把 <> 换成 _。也照抄。
class TaskNaming final {
public:
	struct Params {
		QString saveFolder;
		std::vector<QString> dirParts;
		QString fileNameRule;
		// 主名前后缀，拼在**净化后**的名字上（`name` → `prefixname` /
		// `namesuffix`）。扩展名不受影响：写入点在 `TaskNaming::fileName()`，
		// 那里已经是"主名 + 扩展名"的成品，前后缀整体贴在最前 / 最后。
		//
		// 原版 tg-ff 没有这两个键（前端面板没做过），是桌面端弹窗
		// 「保存与命名」那行加的。键名 `fileNamePrefix` / `fileNameSuffix`。
		QString fileNamePrefix;
		QString fileNameSuffix;
		int maxContent = 0;
		QString taskTitle;
		QJsonObject extra;
		std::vector<qint64> chatIds;
	};

	// {messageContent} 的默认截断长度。
	static constexpr auto kDefaultMaxContent = 200;

	TaskNaming() = default;
	TaskNaming(
		Params params,
		const ChatNames *names = nullptr,
		quint32 randomSeed = 0);

	// 从任务/自动化的 params 构造。randomSeed 只给单测用（让 {randomString}
	// 可断言），业务侧传 0 表示"用真随机种子"。
	[[nodiscard]] static TaskNaming FromParams(
		const QJsonObject &params,
		const ChatNames *names,
		quint32 randomSeed = 0);

	// 拼落盘目录。
	//
	// replyTo 是被回复的那条消息（只有 {replyContent} / {replyTime} 用它）；
	// 没有上下文时传 nullptr，两个占位符替换成空串。
	//
	// saveFolder 为空时**返回空串**。tg-ff 那边是抛 IllegalArgumentException，
	// 这里不用异常做参数校验：空目录属于"任务参数非法"，应该在建任务时拦住，
	// 调用方拿到空串直接判任务失败即可。
	[[nodiscard]] QString folder(
		const MessageView *replyTo,
		const MessageView &message) const;

	// 拼文件名（已净化）。永不为空 —— 兜底链最后是随机串。
	//
	// `fileNamePrefix` / `fileNameSuffix` 在这里拼：净化后的成品名拆成
	// 「主名 + 扩展名」，前缀贴主名最前、后缀贴主名最后，扩展名保持在末尾
	// （否则 `a.mp4` + 后缀 `_v2` 会变成 `a.mp4_v2`，Windows 打不开）。
	[[nodiscard]] QString fileName(const MessageView &message);

	// 文件名规则里有没有 {originalFileName}。引擎用它决定"相册里的每条文件
	// 是不是各算各的名字"：带这个占位符时每条子文件按自己的原名取名，
	// 否则整个相册共用一个名字。
	[[nodiscard]] bool perFileNames() const;

	// 目录段数（不含根，含空白段 —— 原版也是按配置条数算）。
	[[nodiscard]] int dirDepth() const;

private:
	[[nodiscard]] QString expandDir(
		const QString &pattern,
		const MessageView *replyTo,
		const MessageView &message) const;
	[[nodiscard]] QString replaceTopic(
		QString text,
		const MessageView &message) const;
	[[nodiscard]] QString cleanDir(
		const QString &dir,
		const MessageView &message) const;

	[[nodiscard]] QString rawFileName(const MessageView &message);
	[[nodiscard]] QString expandFile(
		const QString &rule,
		const MessageView &message) const;
	[[nodiscard]] QString fallbackFileName(const MessageView &message);

	// 给成品名贴前后缀（`fileName()` 的收尾一步）。
	[[nodiscard]] QString applyAffixes(const QString &name) const;

	[[nodiscard]] QString randomString() const;

	Params _params;
	int _maxContent = kDefaultMaxContent;
	const ChatNames *_names = nullptr;
	mutable std::mt19937 _random;
	mutable int _counter = 0;

};

} // namespace Ff
