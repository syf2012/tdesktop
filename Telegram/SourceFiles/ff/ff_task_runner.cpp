/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_runner.h"

#include "apiwrap.h"
#include "data/data_forum.h"
#include "data/data_forum_topic.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "dialogs/dialogs_entry.h"
#include "ff/ff_task_filter.h"
#include "ff/ff_task_sink.h"
#include "ff/ff_task_sink_download.h"
#include "ff/ff_task_sink_forward.h"
#include "ff/ff_task_sink_send.h"
#include "ff/ff_task_source.h"
#include "ff/ff_task_store.h"
#include "ff/ff_text_rewrite.h"
#include "ff/ff_throttle.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>

#include <algorithm>
#include <array>

namespace Ff {
namespace {

[[nodiscard]] qint64 JsonInt64(const QJsonObject &json, const QString &key) {
	const auto value = json.value(key);
	return value.isDouble() ? qint64(value.toDouble()) : qint64(0);
}

// 会话 id 的两个来源，按优先级：
//   params.chats[].chatId      —— 单会话 / 多会话队列
//   params.extra.currentChatId —— 从"当前会话"发起的任务
//
// 多会话按数组顺序**串行**跑（切下一个的逻辑在 TaskRunner 里），这里只负责
// 解析和去重：同一个会话在列表里出现两次没有任何意义，还会把历史翻两遍。
[[nodiscard]] std::vector<qint64> ChatIds(const QJsonObject &params) {
	auto result = std::vector<qint64>();
	const auto add = [&](qint64 chatId) {
		if (chatId != 0
			&& std::find(result.begin(), result.end(), chatId) == result.end()) {
			result.push_back(chatId);
		}
	};
	for (const auto &entry : params.value(u"chats"_q).toArray()) {
		add(JsonInt64(entry.toObject(), u"chatId"_q));
	}
	if (result.empty()) {
		add(JsonInt64(
			params.value(u"extra"_q).toObject(),
			u"currentChatId"_q));
	}
	return result;
}

// 翻页用的源列表：带 threadId，按 `(chatId, threadId)` 去重。
//
// 和 `ChatIds()` 的区别就一条，但很关键：`ChatIds()` 按 chatId 去重，
// 而同一个 forum 群的两个话题是两个独立的源。原版 `params.chats` 每项是
// `{chatId, threadId, chatType}`，tdesktop 侧以前只读 chatId ——
// 导入的 `TOPIC_DOWNLOAD` 任务会把整个群翻一遍。
[[nodiscard]] std::vector<SourceChat> SourceChats(const QJsonObject &params) {
	auto result = std::vector<SourceChat>();
	const auto add = [&](SourceChat chat) {
		if (chat.chatId == 0) {
			return;
		}
		const auto same = [&](const SourceChat &other) {
			return other.chatId == chat.chatId
				&& other.threadId == chat.threadId;
		};
		if (std::find_if(result.begin(), result.end(), same) == result.end()) {
			result.push_back(chat);
		}
	};
	for (const auto &entry : params.value(u"chats"_q).toArray()) {
		const auto object = entry.toObject();
		add({
			.chatId = JsonInt64(object, u"chatId"_q),
			.threadId = JsonInt64(object, u"threadId"_q),
		});
	}
	if (result.empty()) {
		const auto extra = params.value(u"extra"_q).toObject();
		add({
			.chatId = JsonInt64(extra, u"currentChatId"_q),
			.threadId = JsonInt64(extra, u"threadId"_q),
		});
	}
	return result;
}

// 转发目标会话。几种键名都认，理由同 MaxSourceSize：
// 前端不同页面/不同版本各传各的，只认一种会让"用户选的目标"静默丢失，
// 结果是任务建好了、一条也发不出去。
[[nodiscard]] qint64 TargetChatId(const QJsonObject &params) {
	if (const auto direct = JsonInt64(params, u"targetChatId"_q)) {
		return direct;
	}
	if (const auto direct = JsonInt64(params, u"toChatId"_q)) {
		return direct;
	}
	if (const auto fromExtra = JsonInt64(
			params.value(u"extra"_q).toObject(),
			u"targetChatId"_q)) {
		return fromExtra;
	}
	// tg-ff 的 params.targets 是数组（一个任务可以发多个目标）。
	const auto targets = params.value(u"targets"_q).toArray();
	if (!targets.isEmpty()) {
		return JsonInt64(targets.at(0).toObject(), u"chatId"_q);
	}
	// 原版键：`targetChats`，每项 {chatId, threadId, chatType}。
	const auto chats = params.value(u"targetChats"_q).toArray();
	if (!chats.isEmpty()) {
		return JsonInt64(chats.at(0).toObject(), u"chatId"_q);
	}
	return 0;
}

// 全部转发目标，去重保序。
//
// 原版 `ForwardRunner.runJob` 的目标循环在消息循环外面
// （`for (ForwardTarget target : targets)`），所以一条消息要发给**每个**目标，
// 每个目标各记一行明细。早期这里只取第一个目标，等于用户配了 3 个目标
// 只有 1 个会收到。
[[nodiscard]] std::vector<qint64> TargetChatIds(const QJsonObject &params) {
	auto result = std::vector<qint64>();
	const auto add = [&](qint64 id) {
		if (id != 0
			&& std::find(result.begin(), result.end(), id) == result.end()) {
			result.push_back(id);
		}
	};

	// 原版键优先。
	for (const auto &value : params.value(u"targetChats"_q).toArray()) {
		add(JsonInt64(value.toObject(), u"chatId"_q));
	}
	if (result.empty()) {
		for (const auto &value : params.value(u"targets"_q).toArray()) {
			add(JsonInt64(value.toObject(), u"chatId"_q));
		}
	}
	if (result.empty()) {
		// 兼容早期只写单值的几种键。
		add(TargetChatId(params));
	}
	return result;
}

} // namespace

SessionChatNames::SessionChatNames(not_null<Data::Session*> data)
: _data(data) {
}

std::optional<ChatNameInfo> SessionChatNames::chat(qint64 chatId) const {
	const auto peer = _data->peerLoaded(PeerId(uint64(chatId)));
	if (!peer) {
		return std::nullopt;
	}
	return ChatNameInfo{
		.title = peer->name(),
		.savedMessages = peer->isSelf(),
	};
}

std::optional<QString> SessionChatNames::topicName(
		qint64 chatId,
		qint64 threadId) const {
	if (threadId <= 0) {
		return std::nullopt;
	}
	const auto peer = _data->peerLoaded(PeerId(uint64(chatId)));
	if (!peer) {
		return std::nullopt;
	}
	// forumTopicFor() 只认识"已经在内存里的话题"。话题没加载时返回 nullptr，
	// 命名链会退到 {topicName} 的兜底（空串）—— 这里不去触发加载，
	// 命名是同步路径，等网络会把整个落盘流程卡成异步。
	const auto topic = peer->forumTopicFor(MsgId(threadId));
	if (!topic) {
		return std::nullopt;
	}
	return topic->title();
}

TaskRunner::TaskRunner(
	not_null<Data::Session*> data,
	not_null<TaskStore*> store,
	TaskRecord record,
	Options options,
	Callbacks callbacks)
: _data(data)
, _store(store)
, _record(std::move(record))
, _options(options)
, _callbacks(std::move(callbacks))
, _nextChatTimer([=] {
	handleNextChat();
}) {
}

TaskRunner::~TaskRunner() {
	// 析构期间不触发任何回调：此时上层（TaskQueue / UI）可能已经在拆了。
	// TaskSource::cancel() 和 TaskSinkDownload::cancel() 本身都不回调，
	// 这里只是让它们把定时器和订阅收干净。
	if (_source) {
		_source->cancel();
	}
	if (_sink) {
		_sink->cancel();
	}
}

qint64 TaskRunner::MaxSourceSize(
		TaskType type,
		const QJsonObject &params,
		const TaskSettings &settings) {
	// 兜底值来自设置页（原版 `setting_k_taskForwardSourceMaxSize` /
	// `setting_k_taskDownloadSourceMaxSize`），默认转发 20000 / 下载 30000。
	const auto fallback = qint64(ClampTaskSettings(settings).maxSource(type));

	// 五种键名都要认。前端不同页面历史上各传各的，只认一种会让
	// "用户设的 1000 条上限"静默失效，一下午把整个会话下完。
	static const auto keys = std::array{
		u"max_size"_q,
		u"maxQueueSize"_q,
		u"maxSize"_q,
		u"max_queue_size"_q,
		u"maxSourceSize"_q,
	};
	for (const auto &key : keys) {
		const auto value = JsonInt64(params, key);
		if (value > 0) {
			return std::clamp<qint64>(value, kMinSourceSize, kMaxSourceSize);
		}
	}
	return fallback;
}

bool TaskRunner::start() {
	if (_started || _record.taskKey.isEmpty()) {
		return false;
	}

	// 三种下游：下载 / 转发 / 发送。导出不走任务引擎。
	// 误当下载跑会把消息内容下到磁盘而不是发出去 —— 比直接拒接更糟，
	// 所以类型守卫必须显式列出认识的那几种。
	const auto isSend = IsSendTask(_record.type);
	if (!IsDownloadTask(_record.type)
		&& !IsForwardTask(_record.type)
		&& !isSend) {
		return false;
	}

	// 发送任务的目标**只认 params.chats**。ChatIds() 在没有 chats 时会
	// fallback 到 extra.currentChatId（那是给"从当前会话发起下载"用的），
	// 放到发送上就是"把文件发到用户正开着的会话里"—— 静默误发，必须挡掉。
	if (isSend && _record.params.value(u"chats"_q).toArray().isEmpty()) {
		return false;
	}

	_chatIds = ChatIds(_record.params);
	_sources = SourceChats(_record.params);
	if (_chatIds.empty() || _sources.empty()) {
		return false;
	}

	// 至少要有一个会话在内存里。全都不在 = 没有任何可跑的内容，
	// 拒接比跑出一个"零条、全失败"的空任务更好。
	auto anyLoaded = false;
	for (const auto chatId : _chatIds) {
		if (_data->historyLoaded(PeerId(uint64(chatId)))) {
			anyLoaded = true;
			break;
		}
	}
	if (!anyLoaded) {
		return false;
	}

	// 下载必须给保存目录：TaskNaming::folder() 返回空串的话，每条都会记成
	// "保存目录为空"的失败。转发不要目录，但必须有目标会话 ——
	// 没有目标的任务跑起来只会把消息转发到 0 号会话。
	// 发送的目标就是 _chatIds 本身，上面已经确认非空且有加载。
	if (IsDownloadTask(_record.type)) {
		if (_record.params.value(u"saveFolder"_q).toString().isEmpty()) {
			return false;
		}
	} else if (IsForwardTask(_record.type)
		&& TargetChatIds(_record.params).empty()) {
		return false;
	}

	_maxSource = MaxSourceSize(
		_record.type,
		_record.params,
		_options.settings);

	// 补 taskTitle：老库 / 手工建的行可能只有 name 列，
	// 少了这一格 {taskName} 会展开成空串。
	auto params = _record.params;
	if (!params.contains(u"taskTitle"_q)) {
		params.insert(u"taskTitle"_q, _record.name);
	}
	_params = params;

	_names = std::make_unique<SessionChatNames>(_data);

	// 先造 sink 再写库：sink 造不出来（目标会话没加载等）就整单拒接，
	// 此时一行都还没落，TaskQueue 落 Failed 是干净的。
	if (!createSink()) {
		return false;
	}

	_started = true;
	_status = TaskStatus::Running;
	_store->updateTaskStatus(_record.taskKey, TaskStatus::Running, WallClockNow());
	_store->updateTaskProgress(_record.taskKey, _progress);

	if (isSend) {
		// 发送没有 source：待发内容在本地文件系统里，sink 自己按组推进。
		// _sourceDone 先置位，收尾就只等 sink 的 drained 了。
		_sourceDone = true;
		_sink->begin();
	} else {
		startNextChat();
	}
	return true;
}

bool TaskRunner::createSink() {
	if (IsForwardTask(_record.type)) {
		// 原样转发（tg-ff 的 apply6 那一支）。富文本重发 / 下载源媒体再上传
		// 那两支（applyList2 / apply2）还没搬，走的是完全不同的下游。
		auto targets = std::vector<not_null<History*>>();
		for (const auto chatId : TargetChatIds(_params)) {
			if (const auto history = _data->historyLoaded(
					PeerId(uint64(chatId)))) {
				targets.push_back(not_null<History*>(history));
			}
		}
		if (targets.empty()) {
			return false;
		}

		auto options = TaskSinkForward::Options();
		options.taskKey = _record.taskKey;
		options.maxParallel = _options.maxParallel;
		options.queueHighWater = _options.queueHighWater;
		options.queueLowWater = _options.queueLowWater;
		options.stallTimeout = _options.stallTimeout;
		options.store = _store;
		// 原版只有发送/转发两条任务读 stepTime* 三个键，
		// genForward 直接发起和自动化那两条路不读（拿 Throttle::NONE）。
		options.throttle = ParseThrottle(_params);
		if (const auto value = _params.value(u"dropAuthor"_q); value.isBool()) {
			options.dropAuthor = value.toBool();
		}
		if (const auto value = _params.value(u"silent"_q); value.isBool()) {
			options.silent = value.toBool();
		}

		// 正文改写（原版 `forwardTextChangeEnabled` + `forwardTextChange` 七个键）。
		//
		// 只有总开关为真才读那七个键 —— 原版 `SourceOptions` 就是这个语义：
		// 开关关着的时候，`forwardTextChange` 对象就算存在也不生效。
		// `load()` 读 `replaceAllTextFile`（xlsx）**只在这里调一次**，
		// 之后每条消息从读出来的行里随机取 —— 原版 `TextHandler#apply()`
		// 也是启动时调一次，任务跑起来之后再改那个表不会生效。
		if (_params.value(u"forwardTextChangeEnabled"_q).toBool()) {
			options.rewrite = true;
			options.rewriteConfig = TextRewriteConfig::Parse(
				_params.value(u"forwardTextChange"_q).toObject());
			options.rewriteConfig.load();
		}

		auto callbacks = TaskSinkForward::Callbacks();
		callbacks.onProgress = [=](const TaskProgress &progress) {
			handleSinkProgress(progress);
		};
		callbacks.onEntry = [=](const ForwardHistoryEntry &entry) {
			handleForwardEntry(entry);
		};
		callbacks.onDrained = [=] {
			handleSinkDrained();
		};

		_sink = std::make_unique<TaskSinkForward>(
			_data,
			std::move(targets),
			options,
			std::move(callbacks));
		return true;
	}

	if (IsSendTask(_record.type)) {
		// 发送：目标就是 _chatIds，全部都要发（tg-ff 是逐目标发送）。
		auto targets = std::vector<not_null<History*>>();
		for (const auto chatId : _chatIds) {
			if (const auto history = _data->historyLoaded(
					PeerId(uint64(chatId)))) {
				targets.push_back(not_null<History*>(history));
			}
		}
		if (targets.empty()) {
			return false;
		}

		auto options = TaskSinkSend::Options();
		options.taskKey = _record.taskKey;
		options.targetChatId = _chatIds.front();
		options.params = _params;
		options.store = _store;
		options.throttle = ParseThrottle(_params);
		if (const auto value = _params.value(u"silent"_q); value.isBool()) {
			options.silent = value.toBool();
		}

		auto callbacks = TaskSinkSend::Callbacks();
		callbacks.onProgress = [=](const TaskProgress &progress) {
			handleSinkProgress(progress);
		};
		callbacks.onDrained = [=] {
			handleSinkDrained();
		};

		_sink = std::make_unique<TaskSinkSend>(
			_data,
			std::move(targets),
			std::move(options),
			std::move(callbacks));
		return true;
	}

	auto sinkOptions = TaskSinkDownload::Options();
	sinkOptions.taskKey = _record.taskKey;
	sinkOptions.maxParallel = _options.maxParallel;
	sinkOptions.queueHighWater = _options.queueHighWater;
	sinkOptions.queueLowWater = _options.queueLowWater;
	sinkOptions.stallTimeout = _options.stallTimeout;
	// 重跑跳过已成功：不传这个，第二次跑会把整批文件再下一遍，
	// 而重名避让会给每个文件加 `_1` 后缀。
	sinkOptions.store = _store;

	auto sinkCallbacks = TaskSinkDownload::Callbacks();
	sinkCallbacks.onProgress = [=](const TaskProgress &progress) {
		handleSinkProgress(progress);
	};
	sinkCallbacks.onEntry = [=](const DownloadHistoryEntry &entry) {
		handleSinkEntry(entry);
	};
	sinkCallbacks.onDrained = [=] {
		handleSinkDrained();
	};

	_sink = std::make_unique<TaskSinkDownload>(
		_data,
		TaskNaming::FromParams(_params, _names.get()),
		sinkOptions,
		std::move(sinkCallbacks));
	return true;
}

void TaskRunner::startNextChat() {
	while (!_finished && _chatIndex < int(_sources.size())) {
		// 注意这里**不能** `_chatIndex++`：时间窗锚点要异步定位，
		// 等回调回来还得从同一个会话重进一次。前进放在真正开始扫之前。
		const auto source = _sources[_chatIndex];
		const auto chatId = source.chatId;
		auto history = _data->historyLoaded(PeerId(uint64(chatId)));
		if (!history) {
			// 会话不在内存里（被删了 / 还没加载）。记一次扫描失败接着下一个 ——
			// 不能让一个会话把整个批量任务拖垮。
			++_counters.scanFailed;
			++_chatIndex;
			continue;
		}
		// ## 评论区任务（`REPLIES_*`）
		//
		// 源不是会话历史，是**某一帖的评论**（`messages.getReplies`）。
		// 和 `onlyMessageId` 一样按参数判而不是按类型码：导入数据里
		// `task_type` 和实际参数可能对不上，参数才是真话。
		//
		// 原版把根消息记在 `extra.messageId` 上（`SourceOptions` 的
		// "单条评论"分支），所以两个键都认 —— 自己建的任务写 `repliesRootId`，
		// 从原版导进来的写 `messageId`。
		const auto repliesRoot = [&] {
			const auto own = JsonInt64(_params, u"repliesRootId"_q);
			if (own > 0) {
				return MsgId(int(own));
			}
			const auto imported = JsonInt64(_params, u"messageId"_q);
			return (imported > 0) ? MsgId(int(imported)) : MsgId(0);
		}();
		if (repliesRoot > 0 && source.threadId > 0) {
			// 评论区任务的 `chats[]` 里不该带 threadId。带了说明数据是
			// 混着写的（原版前端两种入口共用一份 chats），按评论处理、
			// 忽略 threadId —— 比走"不是论坛群"那条直接判扫描失败有用。
		} else if (source.threadId > 0) {
			// ## 话题：翻的是这个话题的历史，不是整个群
			//
			// 原版 `params.chats` 每项带 `threadId`（话题根消息 id），
			// 以前这里只读 chatId —— 导入的 `TOPIC_DOWNLOAD` 任务会把
			// 整个群翻一遍，结果对不上用户看到的那条任务。
			//
			// `enforceTopicFor` 而不是 `topicFor`：话题可能还没加载，
			// 前者会建一个（并异步补元数据），后者只返回已在内存里的。
			const auto forum = history->asForum();
			if (!forum) {
				// 不是论坛群却带 threadId，而且没有 `repliesRootId`：
				// 这条数据说不清要翻什么。跳过比"静默把整个群下下来"诚实。
				++_counters.scanFailed;
				++_chatIndex;
				continue;
			}
			history = forum->enforceTopicFor(MsgId(source.threadId))->history();
		}

		auto sourceOptions = TaskSource::Options();
		sourceOptions.pageSize = _options.pageSize;
		sourceOptions.pageDelay = _options.pageDelay;
		sourceOptions.watchdog = _options.watchdog;
		if (repliesRoot > 0) {
			sourceOptions.repliesRootId = repliesRoot;
		}

		// 链接任务（`LINK_DOWNLOAD`）：源只有一条消息。
		// 不按类型判断而是按参数 —— 参数里带 `onlyMessageId` 就说明
		// 这条任务本身就是"指向某一条"，类型码只是历史标识。
		const auto onlyMessage = MsgId(int(_params.value(
			u"onlyMessageId"_q).toDouble()));
		if (onlyMessage > 0 && repliesRoot == 0) {
			// 两个键同时存在时以评论为准：`onlyMessageId` 是频道里的帖子 id，
			// 评论是讨论组里的 id，混用会翻到一个完全无关的位置。
			sourceOptions.onlyMessage = onlyMessage;
		}

		const auto filter = TaskFilter::FromParams(_params);

		// ## 时间窗锚点
		//
		// 配了结束时间就**不能**从最新一条开始翻：比结束时间新的消息会先被
		// 一条条扫过、被筛掉，源上限（默认 30000）一撞就 0 条命中，而任务
		// 只会说"没有匹配到可处理的消息" —— 用户完全猜不到是时间填早了。
		//
		// 原版 `MessagePager.window()` 的规则：`fromMessageId == 0 && to > 0`
		// 时先 `GetChatMessageByDate` 定位锚点。tdesktop 对应
		// `ApiWrap::resolveJumpToHistoryTime`（内部走 `messages.getHistory`
		// 的 `offset_date`）。
		//
		// 定位失败（返回 0）就退回"从最新开始"，和以前行为一致 —— 不能因为
		// 一个可选优化把任务搞失败。
		if (filter.toMillis() > 0
			&& !sourceOptions.onlyMessage
			&& !sourceOptions.repliesRootId) {
			if (_anchorChat != _chatIndex) {
				if (_anchorPending) {
					// 请求在路上。回调里会重新进来。
					return;
				}
				_anchorChat = _chatIndex;
				_anchorStart = 0;
				_anchorPending = true;
				const auto when = TimeId(filter.toMillis() / 1000);
				const auto peer = history->peer;
				const auto topicRootId = MsgId(source.threadId);
				_data->session().api().resolveJumpToHistoryTime(
					peer,
					topicRootId,
					PeerId(),
					when,
					crl::guard(this, [=](not_null<PeerData*> resolved, MsgId id) {
						_anchorPending = false;
						// 只认同一个会话的 id：跨 migrate 段解析出来的 id 属于
						// 另一个 peer，拿去当 aroundId 会翻错地方。
						if (resolved == peer && id > 0) {
							_anchorStart = id;
						}
						startNextChat();
					}));
				return;
			}
			if (_anchorStart > 0) {
				sourceOptions.startFrom = _anchorStart;
			}
		}

		++_chatIndex;

		auto sourceCallbacks = TaskSource::Callbacks();
		sourceCallbacks.onBatch = [=](std::vector<not_null<HistoryItem*>> items) {
			handleBatch(std::move(items));
		};
		sourceCallbacks.onDone = [=] {
			handleSourceDone();
		};
		sourceCallbacks.onFailed = [=](const QString &why) {
			handleSourceFailed(why);
		};

		_source = std::make_unique<TaskSource>(
			not_null<History*>(history),
			filter,
			sourceOptions,
			std::move(sourceCallbacks));

		// start() 可能同步走到 onDone / onFailed（会话为空、起始 id 非法）。
		// 那条路径已经把"切下一个"排进定时器了，这里直接 return 交回控制权。
		_source->start();
		return;
	}

	if (!_finished) {
		// 所有会话都扫完了。sink 里可能还有积压，maybeFinish 会等它 drained。
		_sourceDone = true;
		maybeFinish();
	}
}

void TaskRunner::advanceChat() {
	if (_finished) {
		return;
	}
	if (_source) {
		_scanBase += _source->messagesScanned();
	}
	if (_chatIndex >= int(_sources.size())) {
		_sourceDone = true;
		maybeFinish();
		return;
	}

	// 不能在 source 的回调栈上销毁 source —— handleSourceDone 就是从
	// TaskSource::finish() 里调出来的，当场 reset 等于 delete this。
	_nextChatTimer.callOnce(0);
}

void TaskRunner::handleNextChat() {
	if (_finished) {
		return;
	}
	_source.reset();
	startNextChat();
}

void TaskRunner::cancel() {
	if (_finished) {
		return;
	}
	_cancelled = true;
	_sourceDone = true;
	_nextChatTimer.cancel();
	if (_source) {
		_source->cancel();
	}
	if (_sink) {
		_sink->cancel();
	}
	finish(TaskStatus::Canceled, _reason);
}

bool TaskRunner::busy() const {
	return _started && !_finished;
}

const QString &TaskRunner::taskKey() const {
	return _record.taskKey;
}

const TaskRecord &TaskRunner::record() const {
	return _record;
}

TaskStatus TaskRunner::status() const {
	return _status;
}

TaskProgress TaskRunner::progress() const {
	return _progress;
}

const TaskRunner::Counters &TaskRunner::counters() const {
	return _counters;
}

void TaskRunner::handleBatch(std::vector<not_null<HistoryItem*>> items) {
	if (_finished || !_source || !_sink) {
		return;
	}

	// scanCount 是"扫过的原始消息数"，由 source 累计（含被筛掉的）。
	// 多会话下要叠上前面几个会话的累计值。
	_counters.scanCount = _scanBase + _source->messagesScanned();
	_counters.sourceLoaded += int(items.size());

	_sink->addBatch(std::move(items));
	if (_finished) {
		// addBatch 可能同步结算完并触发 onDrained；正常路径下 sourceDone
		// 还是 false 所以不会收尾，但 cancel() 并发进来就会。
		return;
	}

	if (maxReached()) {
		// 撞上限：停翻页，但**不 cancel sink** —— 已经接住的文件要继续下完。
		_counters.sourceLimitReached = true;
		_reason = u"已达到源上限"_q;
		_sourceDone = true;
		_source->cancel();
		maybeFinish();
		return;
	}

	updateBackpressure();
}

void TaskRunner::handleSourceDone() {
	if (_finished) {
		return;
	}
	if (_source) {
		_counters.scanCount = _scanBase + _source->messagesScanned();
	}
	advanceChat();
}

void TaskRunner::handleSourceFailed(const QString &why) {
	if (_finished) {
		return;
	}
	// 照抄 tg-ff：翻页失败记一次 scan_failed，然后照样收尾成 Completed。
	// 不改成 Failed —— 一个扫了 20000 条、只在最后卡了一次网络的任务
	// 不该显示成"完全失败"。
	//
	// 多会话下这条只影响当前会话：记完继续跑下一个，不是整体结束。
	++_counters.scanFailed;
	// 只记下来，**不**直接写进 `_reason`：`_reason` 会原样落成任务备注，
	// 而这条错误可能发生在 3 个会话里的 1 个上 —— 另外两个下完几百个文件后，
	// 备注里挂一句"会话尚未加载完成"会让人以为整个任务都失败了。
	// 收尾时按"有没有成功条目"决定怎么措辞（见 finish()）。
	_scanError = why;
	advanceChat();
}

void TaskRunner::handleSinkProgress(TaskProgress progress) {
	if (_finished) {
		return;
	}
	_progress = progress;
	_counters.skipped = _sink ? _sink->skipped() : _counters.skipped;
	_counters.alreadyDone = _sink ? _sink->alreadyDone() : _counters.alreadyDone;

	_store->updateTaskProgress(_record.taskKey, _progress);
	if (_callbacks.onProgress) {
		_callbacks.onProgress(_progress, _counters);
	}
	updateBackpressure();
}

void TaskRunner::handleSinkEntry(const DownloadHistoryEntry &entry) {
	// 一条明细一行，重复运行覆盖而不是追加（TaskStore::saveDownload）。
	_store->saveDownload(entry);
}

void TaskRunner::handleForwardEntry(const ForwardHistoryEntry &entry) {
	// 同上，落 ff_task_forward_his。
	_store->saveForward(entry);
}

void TaskRunner::handleSinkDrained() {
	maybeFinish();
}

void TaskRunner::updateBackpressure() {
	if (!_source || !_sink) {
		return;
	}
	if (!_sink->wantsMore()) {
		_source->pause();
	} else if (_sink->hungry() && _source->paused()) {
		_source->resume();
	}
}

void TaskRunner::maybeFinish() {
	if (_finished || !_sourceDone) {
		return;
	}
	if (_sink && !_sink->drained()) {
		return;
	}
	finish(
		_cancelled ? TaskStatus::Canceled : TaskStatus::Completed,
		_reason);
}

void TaskRunner::finish(TaskStatus status, const QString &reason) {
	if (_finished) {
		return;
	}
	_finished = true;
	_status = status;

	if (_sink) {
		_progress = _sink->progress();
		_counters.skipped = _sink->skipped();
		_counters.alreadyDone = _sink->alreadyDone();
	}

	// 一条都没成功、但确实尝试过 → 得给个任务级原因。
	//
	// 状态仍然留在 `Completed`（照抄原版：它只写 `所有文件下载失败` 这类备注，
	// 不改状态）。不改状态是因为"完成"意味着"扫完了"，而失败数是明细维度的事；
	// 但什么都不写的话看板只有"完成 · 3 / 3"，用户完全看不出三条全炸了。
	auto finalReason = reason;
	if (finalReason.isEmpty()
		&& status == TaskStatus::Completed
		&& _progress.itemsTotal > 0
		&& _progress.itemsSuccess == 0
		&& _progress.itemsFailed > 0) {
		finalReason = u"所有条目都失败了"_q;
	}

	// 一条都没匹配到。
	//
	// 扫描确实跑完了，但筛选 / 时间窗 / 话题把消息全挡在外面 —— 看板上
	// 只有"已完成 · 0 / 0"，用户分不清是"这里真的没东西"还是"条件配错了"。
	//
	// 两种正常情况要排除：全部被筛选跳过、全部已下过 —— 那两种 sink 有计数，
	// 说明确实匹配到了，只是没产生新文件。
	//
	// **扫失败的会话要单独说**：会话被删 / 退出 / 不是论坛群却带 threadId 时，
	// 那个源压根没开始翻，报"没有匹配到"等于把"没扫"说成"扫了没有"。
	// 反过来，有成功的会话时也要换个说法 —— 一个下完 300 个文件的任务，
	// 备注里挂一句内部错误文本（"会话尚未加载完成…"）只会让人以为全砸了。
	if (finalReason.isEmpty()
		&& status == TaskStatus::Completed
		&& _counters.scanFailed > 0
		&& _counters.skipped == 0
		&& _counters.alreadyDone == 0) {
		if (_progress.itemsTotal > 0) {
			finalReason = u"%1 个会话扫描失败，其余已完成"_q
				.arg(_counters.scanFailed);
		} else {
			finalReason = _scanError.isEmpty()
				? u"%1 个会话没能开始扫描（会话不在或类型不支持）"_q
					.arg(_counters.scanFailed)
				: u"%1 个会话没能扫描：%2"_q
					.arg(_counters.scanFailed)
					.arg(_scanError);
		}
	} else if (finalReason.isEmpty()
		&& status == TaskStatus::Completed
		&& _progress.itemsTotal == 0
		&& _counters.skipped == 0
		&& _counters.alreadyDone == 0) {
		finalReason = IsDownloadTask(_record.type)
			? u"没有匹配到可下载的消息"_q
			: u"没有匹配到可处理的消息"_q;
	} else if (finalReason.isEmpty()
		&& status == TaskStatus::Completed
		&& _progress.itemsTotal == 0
		&& (_counters.skipped > 0 || _counters.alreadyDone > 0)) {
		// 匹配到了，但一条都没产生新工作。前面那个分支刻意排除了这两种
		// 情况（它们不是"没匹配到"），可排除了就**一句话都不说** —— 重跑一个
		// 已完成的任务，看板只剩"已完成 · 0 / 0"，用户以为点了没反应。
		//
		// 两个计数分开说，因为对用户意味着完全不同的事：
		// - alreadyDone：之前成功过，重跑不会重复（这是预期行为）；
		// - skipped：没有可处理的内容（纯文字、服务消息、空组）。
		//
		// 措辞压短：这条会跟在"已完成 · 下载 · "后面拼成**一行**，
		// `Ui::FlatLabel` 不支持省略号，超宽就是硬裁 —— 长句会被拦腰切掉，
		// 比短句更看不懂。
		if (_counters.alreadyDone > 0 && _counters.skipped > 0) {
			finalReason = u"%1 条已处理过、%2 条无内容，都已跳过"_q
				.arg(_counters.alreadyDone)
				.arg(_counters.skipped);
		} else if (_counters.alreadyDone > 0) {
			// 这句必须给"怎么才能重跑"的出口：明细页的「清空记录」会把
			// 判据一起删掉，重跑才会真的重下 / 重转 / 重发。
			finalReason = u"%1 条已处理过，全部跳过（明细清空后可重跑）"_q
				.arg(_counters.alreadyDone);
		} else {
			finalReason = u"%1 条没有可处理的内容，已跳过"_q
				.arg(_counters.skipped);
		}
	}

	// 顺序不能反：先落进度，再落终态。
	// 反过来会让进度条在"还有文件在下"的时候先跳到满格再往回掉。
	_store->updateTaskProgress(_record.taskKey, _progress);
	// reason 一起落库：任务台只显示一个"失败"的话，用户根本分不清是
	// 没权限、被拒还是超时 —— 这几条路径全是静默的。
	_store->updateTaskStatus(
		_record.taskKey,
		status,
		WallClockNow(),
		finalReason);

	if (_callbacks.onProgress) {
		_callbacks.onProgress(_progress, _counters);
	}
	if (_callbacks.onFinished) {
		_callbacks.onFinished(status, finalReason);
	}
}

bool TaskRunner::maxReached() const {
	return _maxSource > 0 && qint64(_counters.sourceLoaded) >= _maxSource;
}

} // namespace Ff
