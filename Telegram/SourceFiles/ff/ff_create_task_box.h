/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "data/data_msg_id.h"
#include "data/data_peer_id.h"
#include "ff/ff_task_type.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

class PeerData;

namespace Ui {
class GenericBox;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {

struct CreateTaskArgs {
	// not_null 成员删掉了隐式默认构造，所以必须显式给构造。
	explicit CreateTaskArgs(
		not_null<Window::SessionController*> controller)
	: controller(controller) {
	}

	not_null<Window::SessionController*> controller;

	// 任务台是独立 section，它的 activeChat() 返回空，所以
	// activeChatCurrent() 在任务台里必然是空的。想预填会话就必须显式给。
	// 0 = 没预填，让用户在框里选。
	PeerId peerId = 0;

	// 源是**某个话题**（forum 群里的一个 thread）。`peerId` 必须是该群。
	//
	// 新建时恒为 0：话题入口（消息右键「以这个话题建任务」）已按用户要求
	// 去掉。现在只在**编辑**一条导入的 `TOPIC_*` 任务时，由 `seed` 里的
	// `chats[].threadId` 带进来 —— 用户改名字 / 目录时不该把"只下这个话题"
	// 悄悄变成"下整个群"。
	//
	// 保存时只有"用户没换会话"才写回 `params.chats[].threadId`。
	qint64 threadId = 0;

	// 源是**某个频道帖的评论区**（`REPLIES_DOWNLOAD` / `REPLIES_FORWARD`）。
	// `peerId` 必须是那个频道，这里是要翻评论的那条帖子的 id。
	//
	// 入口：消息右键「下载该帖评论」（只在"频道帖且有评论串"时出现）。
	// 保存时写进 `params.repliesRootId`，引擎看到它就改走
	// `messages.getReplies` 翻评论，而不是翻会话历史。
	MsgId repliesRootId = 0;

	// 名称框的预填值。空 = 用"第一个选中会话的名字"（老行为）。
	//
	// 话题入口会填成「群名 · 话题名」：同一个群的两个话题各建一条任务时，
	// 看板上两行都叫群名，分不出谁是谁。
	QString nameHint;

	// 源是**收藏夹**（Saved Messages）。只影响落库的任务类型
	// （`BookmarkDownload` / `BookmarkForward`），行为上和普通单会话任务
	// 完全一样 —— runner 只按 IsDownloadTask/IsForwardTask 分派。
	//
	// 单独开这个字段而不是从 `peerId` 反推"是不是自己"：从当前会话发起的
	// 下载也会传 peerId，而那是普通会话任务。
	//
	// **入口已按用户要求去掉**（任务台菜单里不再有「收藏夹任务」），
	// 所以新建路径上恒为 false。字段本身必须留着：编辑一条导入的
	// `BOOKMARK_*` 任务时要靠它保住类型，否则编辑一次就降级成
	// `CHAT_DOWNLOAD`（和 §8.60 那类"编辑改类型"的坑同源）。
	bool bookmark = false;

	// 从「批量转发任务」进来：转发目标是**必填**。
	//
	// 和「批量下载任务」共用同一个框和同一套筛选条件，唯一区别就是这一条 ——
	// 不强制的话用户忘了选目标，会建出一条什么都没转的下载任务，
	// 而菜单上写的是"转发"。
	bool forwardByDefault = false;

	// ---- 编辑已有任务 ----
	//
	// `editingKey` 非空 = 走 `TaskQueue::update()`，所有控件按下面三份
	// 快照预填。为什么要拷一份而不是传 `const TaskRecord *`：
	// 编辑期间队列可能 `reload()`（别的任务收尾），那个指针会悬空。
	QString editingKey;
	QString editingName;
	TaskType editingType = TaskType::ChatDownload;
	QJsonObject editingParams;

	[[nodiscard]] bool editing() const {
		return !editingKey.isEmpty();
	}

	// 建好 / 改好之后回调（拿到的是 task_key）。
	// 空 = 只建任务，不自动启动 —— 看板让用户自己点"开始"。
	Fn<void(const QString &taskKey)> created;
};

// 新建 / 编辑任务（下载 / 转发）。
//
// ## 现在支持什么
//   任务名 / 源会话（可多选）/ 保存目录 / 转发目标（可选）/ 筛选条件
// 选了转发目标就建 `CHAT_FORWARD`（原样转发，不落盘，不要保存目录）；
// 没选就建 `CHAT_DOWNLOAD`（单会话）或 `BATCH_DOWNLOAD`（多会话）。
//
// ## 编辑时不能"从零重建参数"
// 参数里有些键这个框**不负责**（`taskTitle`、节流配置、`chatType` 之类，
// 有的是老库/别的入口写进去的）。编辑保存时以原参数为底、只覆盖本框
// 拥有的键，多出来的键原样留着 —— 从零重建等于把那些设置静默清空。
//
// 参数写进 params 的键名和 TaskFilter::FromParams / TaskNaming::FromParams /
// TaskRunner::TargetChatId 认的完全一致，所以引擎侧不需要为 UI 变化改动。
void CreateTaskBox(not_null<Ui::GenericBox*> box, CreateTaskArgs args);

// 新建发送任务（`SEND_MEDIA`）。
//
// ## 和下载框的区别
//   源不是会话，是**本地文件夹**；目标才是会话（可多选）。
//   所以没有保存目录、没有筛选条件，换成：文件夹 / 分组数 / 排序 / 文案来源。
//
// ## 为什么只有文件夹模式
// `ff_send_plan` 有两种模式，纯文本模式要读 xlsx（`TextReader`），
// 原生读表还没接（`ReadDefault()` 直接返回空表）。做了入口也发不出东西，
// 所以这一版只暴露文件夹模式，`sendMode` 固定写 `fileAndText`。
// 文案因此只能靠「用文件名作为文案」这个开关 —— 表格文案要等读表接上。
void CreateSendTaskBox(not_null<Ui::GenericBox*> box, CreateTaskArgs args);

} // namespace Ff
