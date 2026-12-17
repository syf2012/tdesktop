/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/timer.h"
#include "data/data_msg_id.h"
#include "data/data_peer_id.h"
#include "ff/ff_send_plan.h"
#include "ff/ff_task_sink.h"
#include "ff/ff_throttle.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <rpl/lifetime.h>

#include <set>
#include <vector>

class History;

namespace Data {
class Session;
} // namespace Data

namespace Api {
struct SendOptions;
} // namespace Api

namespace Ff {

class TaskStore;

// 发送类任务（SEND_MEDIA）的下游。
//
// ## 和下载 / 转发 sink 的根本差别
// 那两个是被动喂的：TaskSource 翻历史、命中一批就 addBatch() 一次。
// 发送的"待发内容"在本地文件系统里，没有 HistoryItem 可翻 —— 所以这个 sink
// 是**自驱动**的：TaskRunner 不建 source，直接 begin()，之后全靠自己按组推进。
//
// ## 两种模式
// - `sendMode == "fileAndText"`：文件夹里的文件按规则分组，
//   `Storage::PrepareMediaList` → `ApiWrap::sendFiles`（多文件走相册）。
// - 其它：表里第一列一行一条纯文本，`Api::MessageToSend` → `sendMessage`。
//
// ## 失败怎么判（重要）
// `sendMessage()` / `sendFiles()` 都**没有完成回调**，服务器拒收只走
// `ApiWrap::sendMessageFail`，调用方收不到。所以不能"发出去就算成功"。
//
// 但发送会在**目标会话里同步创建一个本地 HistoryItem**，它的状态就是真实结果：
//   - `isSending()` = `MessageFlag::BeingSent`，还在上传 / 等服务器确认；
//   - `hasFailed()` = `MessageFlag::SendingFailed`，被拒了；
//   - 拿到真 id 之后 `_data->message(本地 id)` 会查不到（消息改登记在新 id 下）。
//
// 于是：发之前烧掉一个 `nextLocalMessageId()` 当下界，用 `newItemAdded()`
// 收下 id 大于它的新消息，然后轮询到"都不在 isSending 了"为止 ——
// 期间出现 hasFailed 就是失败。这样两种模式共用同一套判定。
class TaskSinkSend final : public TaskSink {
public:
	struct Options {
		QString taskKey;

		// 目标会话。Runner 已经确认它 loaded 了。
		qint64 targetChatId = 0;

		// 原样传进来的任务参数，SendPlan::Parse 要用。
		QJsonObject params;

		// 两组之间的间隔。发得太快会撞 flood-wait，而 sendMessage()
		// 又不会告诉我们撞了 —— 只能自己压着点。
		//
		// 任务参数里配了 `stepTimeValue1/2` 时以 `throttle` 为准，
		// 这个值只是"没配"时的兜底（原版没配 = 不睡，我们保守给 300ms）。
		crl::time groupDelay = 300;

		// 原版发送任务也读 `stepTimeValue1/2` + `stepTimeUnit`（`SendService#check()`）。
		// 空 = 没配，走上面的 groupDelay。
		Throttle throttle;

		bool silent = false;

		TaskStore *store = nullptr;
	};

	struct Callbacks {
		Fn<void(const TaskProgress &)> onProgress;
		Fn<void()> onDrained;
	};

	TaskSinkSend(
		not_null<Data::Session*> data,
		std::vector<not_null<History*>> targets,
		Options options,
		Callbacks callbacks);
	~TaskSinkSend();

	// 解析计划并开始发。空计划会立刻 drained。
	void begin() override;

	// 发送没有 source，这个永远不会被调；留着是因为 TaskSink 是纯虚。
	void addBatch(std::vector<not_null<HistoryItem*>> items) override;

	void cancel() override;

	[[nodiscard]] TaskProgress progress() const override;
	[[nodiscard]] bool wantsMore() const override;
	[[nodiscard]] bool hungry() const override;
	[[nodiscard]] bool drained() const override;
	[[nodiscard]] int skipped() const override;
	[[nodiscard]] int alreadyDone() const override;

private:
	void sendNext();
	void settle(bool ok, const QString &remark);
	void notifyProgress();
	void notifyDrained();

	// 发出去之后盯目标会话里的新本地消息，直到它们落地或被拒。
	// expected = 这一组应该产生几条本地消息（纯文本 1 条，文件模式 = 文件数）。
	void beginWatching(PeerId peerId, int expected);
	void checkSettled();
	void stopWatching();

	const not_null<Data::Session*> _data;
	const std::vector<not_null<History*>> _targets;
	const Options _options;
	const Callbacks _callbacks;

	std::vector<SendPlan::Group> _groups;
	int _index = 0;
	TaskProgress _progress;

	// 已经成功发过的组合（`chatId:threadId:content:medias`），给重跑去重。
	// 构造时从明细表灌一次，成功后往里加。
	std::set<QString> _done;

	// 当前这一组在明细表里的行 id（每行一个新 UUID）。
	// 空 = 这一组没落库（store 为空或跳过）。
	QString _currentSendId;

	// 当前这一组的去重键。成功时塞回 `_done`，让同一轮里的重复组也不重发。
	QString _currentDedupe;

	int _alreadyDone = 0;

	// 两组之间的节流。
	base::Timer _timer;

	// 等待落地时的状态检查。
	base::Timer _poll;
	rpl::lifetime _lifetime;

	// 这一轮发送创建的本地消息（拿不到真 id 之前用本地 id 查）。
	std::vector<FullMsgId> _pending;
	PeerId _watchPeer = 0;
	MsgId _watchLowerBound = 0;
	int _expected = 1;
	crl::time _startDeadline = 0;

	// 上传阶段的"还活着吗"证据，替代原来的"发起后 10 分钟"硬上限。
	//
	// `sendMessage()` / `sendFiles()` 没有完成回调，只能轮询本地消息的
	// `isSending()`。而"还在发"不代表"卡住了" —— 一个 2GB 的文件正常要传
	// 十几分钟，硬上限必然把它判成 `timeout`。改成盯
	// `DocumentData::uploadingData->offset`：只要还在涨就算活着。
	crl::time _lastProgressAt = 0;
	qint64 _lastUploadOffset = 0;
	bool _waiting = false;

	bool _textMode = false;
	bool _started = false;
	bool _finished = false;
	bool _cancelled = false;

};

} // namespace Ff
