/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_source.h"

#include "apiwrap.h"
#include "data/data_document.h"
#include "data/data_history_messages.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "data/data_sparse_ids.h"
#include "ff/ff_page_cursor.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_reply_markup.h"
#include "main/main_session.h"
#include "ui/text/text_entity.h"

#include <rpl/producer.h>

namespace Ff {
namespace {

// 相册上限就是 10 张，往前扫满这个数还找不到有正文的成员，
// 说明 caption 真的不在（或者被删了），不用继续。
constexpr auto kMaxAlbumMembers = 10;

} // namespace

QString AlbumCaption(
		not_null<Data::Session*> data,
		not_null<HistoryItem*> item) {
	const auto groupId = item->groupId();
	if (!groupId.value) {
		return QString();
	}
	const auto peerId = item->history()->peer->id;
	auto id = item->id.bare;
	for (auto i = 0; i != kMaxAlbumMembers; ++i) {
		if (--id <= 0) {
			break;
		}
		const auto previous = data->message({ peerId, MsgId(id) });
		if (!previous || previous->groupId() != groupId) {
			// 跳出同组了 —— 相册成员是连续 id，再往前不会还有本组。
			break;
		}
		const auto text = previous->originalText().text;
		if (!text.isEmpty()) {
			return text;
		}
	}
	return QString();
}

MessageView ToMessageView(
		not_null<HistoryItem*> item,
		Data::Session *data) {
	auto result = MessageView();

	const auto fullId = item->fullId();
	result.chatId = qint64(fullId.peer.value);
	result.messageId = fullId.msg.bare;

	const auto from = item->from();
	result.senderId = qint64(from->id.value);
	result.senderName = from->name();

	result.dateSeconds = qint64(item->date());
	result.threadId = item->topicRootId().bare;
	result.albumId = qint64(item->groupId().value);

	// 正文与实体。实体只给转发改写用，所以这里只做"能不能认出来"的映射：
	//   - `EntityType::Url`       ←→ TDLib `TextEntityTypeUrl`（裸链接）
	//   - `EntityType::CustomUrl` ←→ TDLib `TextEntityTypeTextUrl`（带文字的按钮）
	// 两者在改写里的待遇**不一样**（合并/吞并只认后者，跨界丢弃两种都算），
	// 所以不能都归成"链接"一类。
	const auto original = item->originalText();
	result.text = original.text;
	result.entities.reserve(original.entities.size());
	for (const auto &entity : original.entities) {
		const auto type = entity.type();
		if (type == EntityType::Url) {
			result.entities.push_back({
				.offset = entity.offset(),
				.length = entity.length(),
				.kind = TextEntity::Kind::Url,
				.typeCode = int(type),
			});
		} else if (type == EntityType::CustomUrl) {
			result.entities.push_back({
				.offset = entity.offset(),
				.length = entity.length(),
				.kind = TextEntity::Kind::TextUrl,
				.typeCode = int(type),
				.data = entity.data(),
			});
		} else {
			result.entities.push_back({
				.offset = entity.offset(),
				.length = entity.length(),
				.kind = TextEntity::Kind::Other,
				.typeCode = int(type),
			});
		}
	}

	// 原版 `MessageView.isChannelReply`：
	// `isChannelPost && interactionInfo != null && interactionInfo.replyInfo != null`。
	//
	// 字段名叫 reply，判的却是"这条频道帖子**有没有评论串**"，不是"是不是回复别人"
	// —— `{replyContent}` / `{replyTime}` 两个命名占位符读它。
	//
	// tdesktop 的对应物：`isPost()`（= `MessageFlag::Post`，即 TDLib 的 isChannelPost）
	// + `commentsRootId != 0`（评论串的根消息 id，0 = 没有评论串）。
	if (item->isPost()) {
		if (const auto views = item->Get<HistoryMessageViews>()) {
			result.reply = (views->commentsRootId != 0);
		}
	}

	// 相册成员的正文在第一条成员上，自己这条是空的。
	// 不补的话 `{text}` 全空、带关键词筛选的任务会整组漏掉。
	if (result.text.isEmpty() && data && result.albumId != 0) {
		result.text = AlbumCaption(data, item);
		// 正文换成了**别的消息**的，自己那条的实体偏移就没意义了。
		// 不清的话改写链会拿别人的偏移去切这段正文 —— 越界即被 TDLib 拒收。
		result.entities.clear();
	}

	const auto media = item->media();
	const auto document = media ? media->document() : nullptr;
	const auto photo = media ? media->photo() : nullptr;

	if (document) {
		// 判定顺序照 tg-ff 的 MessageView：动图 > 视频 > 音频 > 图片文档 > 文档。
		// 顺序不能换 —— 一个 mp4 同时满足 isVideoFile() 和 isAnimation() 时，
		// 原版按动图算。
		if (document->isAnimation() || document->isGifv()) {
			result.mediaType = MediaType::Animation();
		} else if (document->isVideoFile() || document->isVideoMessage()) {
			result.mediaType = MediaType::Video();
		} else if (document->isVoiceMessage()
			|| document->isAudioFile()
			|| document->isSong()) {
			result.mediaType = MediaType::Audio();
		} else if (document->mimeString().startsWith(QStringLiteral("image/"))) {
			// 以"文件"形式发出来的图片，tg-ff 也按 photo 归类。
			result.mediaType = MediaType::Photo();
		} else {
			result.mediaType = MediaType::Document();
		}

		result.size = qint64(document->size);
		result.fileName = document->filename();
		result.durationSeconds = qint64(document->duration() / 1000);
		result.width = document->dimensions.width();
		result.height = document->dimensions.height();
	} else if (photo) {
		result.mediaType = MediaType::Photo();
		result.width = photo->width();
		result.height = photo->height();
		// 照片也要有 size：原版 `MessageView.size` 取的是 TDLib `file.size`，
		// 照片一样有。这里漏掉的话 `size` 恒为 0，配了「不小于 X」的照片
		// **全部被筛掉**，「不大于 X」又恒为真 —— 两头都不对。
		result.size = qint64(photo->imageByteSize(Data::PhotoSize::Large));
	} else {
		// 没有媒体 = 纯文本；有媒体但不是文件也不是图片（网页预览、投票、
		// 位置、名片……）= unsupported。两者在筛选器里走不同的分支。
		result.mediaType = media
			? MediaType::Unsupported()
			: MediaType::Text();
	}

	if (const auto markup = item->inlineReplyMarkup()) {
		for (const auto &row : markup->data.rows) {
			for (const auto &button : row) {
				if (button.type == HistoryMessageMarkupButton::Type::Url) {
					result.links.push_back(MessageLink{
						button.text,
						QString::fromUtf8(button.data),
					});
				}
			}
		}
	}

	return result;
}

TaskSource::TaskSource(
	not_null<History*> history,
	TaskFilter filter,
	Options options,
	Callbacks callbacks)
: _history(history)
, _filter(std::move(filter))
, _options(options)
, _callbacks(std::move(callbacks))
, _timer([=] {
	if (_state == State::Waiting) {
		requestPage();
	}
})
, _watchdog([=] {
	// 评论区任务的超时不是"历史" —— 这条文案会原样落成任务备注
	// （`_scanError` → "N 个会话没能扫描：..."），说错方向会让人去查历史。
	fail(_options.repliesRootId
		? QStringLiteral("加载评论超时，网络可能卡住了")
		: QStringLiteral("加载历史超时，网络可能卡住了"));
}) {
}

TaskSource::~TaskSource() {
	cleanup();
}

void TaskSource::start() {
	if (_state != State::Idle) {
		return;
	}

	if (_options.repliesRootId) {
		// 评论区：offset 0 = 从最新一条评论开始。
		//
		// 不能沿用下面那套"取会话最新一条消息当起点" —— 那条消息是**频道帖子**
		// 本身，不是评论；拿它当 offset 会让 `messages.getReplies` 返回空。
		// `startFrom`（时间窗锚点）同理不适用：锚点是频道历史里的 id，
		// 评论在讨论组的 id 空间里，两套 id 不能混用。
		_aroundId = MsgId(0);
		requestPage();
		return;
	}

	auto startId = _options.onlyMessage
		? _options.onlyMessage
		: _options.startFrom;
	if (!startId) {
		const auto last = _history->lastServerMessage();
		if (!last) {
			// 两个不同的"没有"：
			//   lastMessageKnown() 为假 = dialog 还没下发，不知道会话到底有没有消息；
			//   为真且没有服务端消息 = 真的空（或者只有本地未发出的）。
			if (!_history->lastMessageKnown()) {
				fail(QStringLiteral("会话尚未加载完成，无法确定从哪里开始"));
			} else {
				finish();
			}
			return;
		}
		startId = last->fullId().msg;
	}

	// HistoryViewer 的 Expects 只接受服务端 id：本地未发出的消息 id 是负数
	// （StartClientMsgId 起的负区间），传进去在 Debug 下直接断言。
	if (!IsServerMsgId(startId)) {
		fail(QStringLiteral("起始消息 id 无效"));
		return;
	}

	_aroundId = startId;
	requestPage();
}

void TaskSource::pause() {
	if (_state == State::Finished) {
		return;
	}
	_paused = true;
	_timer.cancel();
}

void TaskSource::resume() {
	if (!_paused) {
		return;
	}
	_paused = false;
	if (_state == State::Waiting) {
		scheduleNext();
	}
}

void TaskSource::cancel() {
	if (_state == State::Finished) {
		return;
	}
	_state = State::Finished;
	cleanup();
}

bool TaskSource::started() const {
	return (_state != State::Idle);
}

bool TaskSource::finished() const {
	return (_state == State::Finished);
}

bool TaskSource::paused() const {
	return _paused;
}

int TaskSource::messagesScanned() const {
	return _scanned;
}

int TaskSource::messagesMatched() const {
	return _matched;
}

void TaskSource::requestPage() {
	if (_state == State::Finished) {
		return;
	}
	_state = State::Fetching;
	_pageLifetime.destroy();

	if (_options.repliesRootId) {
		// 评论区走另一条路：`messages.getReplies` 自己翻页，没有 viewer，
		// 也就没有 slice 反复发射的问题（不需要 generation）。
		requestRepliesPage();
		return;
	}

	// 每次订新页都换一代。回调里对不上就说明这一页已经被放弃了 ——
	// 比如 slice 在 handleSlice 之后又发射了一次。
	const auto generation = ++_generation;
	const auto aroundId = _aroundId;
	const auto pageSize = _options.pageSize;

	if (_options.watchdog > 0) {
		_watchdog.callOnce(_options.watchdog);
	}

	// limitAfter = 0：只要 aroundId 及更老的，不需要更新的那一侧。
	// 用 **HistoryMergedViewer** 而不是 HistoryViewer：普通群升级成超级群之后，
	// 旧消息留在 `migrateFrom` 那个 peer 里，HistoryViewer 完全看不到 ——
	// 一个老群的下载任务会**只下到升级之后那半段**，而且没有任何报错。
	//
	// 没有 migrateFrom 的会话，merged viewer 内部退化成普通 viewer
	// （migratedPeerId == 0 那条分支），行为不变。
	//
	// viewer 内部会通过 insufficientAround 自己发 requestHistory，
	// 这里不用手动请求，也不用猜分页参数。
	Data::HistoryMergedViewer(_history, aroundId, pageSize, 0)
		| rpl::on_next([=](const SparseIdsMergedSlice &slice) {
			if (generation != _generation || _state == State::Finished) {
				return;
			}
			handleSlice(slice);
		}, _pageLifetime);
}

void TaskSource::handleSlice(const SparseIdsMergedSlice &slice) {
	const auto count = slice.size();
	if (!count) {
		// 空 slice 有两种意思，不能一律当成"扫完了"：
		//   fullCount 有值且为 0 = 会话真的没有消息；
		//   否则是请求还在路上（builder 拿到的是空快照），等下一次发射，
		//   真等不到就由 watchdog 收场。
		const auto full = slice.fullCount();
		if (full && *full == 0) {
			finish();
		}
		return;
	}

	_watchdog.cancel();

	// 合并视图的 operator[] 直接给 FullMsgId —— 一次 slice 里可能同时有
	// 当前 peer 和 migrated peer 的消息，不能再用"当前 peerId + msgId"拼。
	//
	// 先按 FullMsgId 解析成 HistoryItem，再交给 `FilterItems` 过筛选 ——
	// 评论那条路（`handleRepliesPage`）用的是同一个过滤器，两份逻辑分开写
	// 迟早会漂移（比如以后加一维筛选只改了一边）。
	auto raw = std::vector<not_null<HistoryItem*>>();
	raw.reserve(count);
	for (auto i = count; i != 0; --i) {
		// SparseIdsSlice 的 _ids 是升序 flat_set：index 0 最老。
		// 扫描方向是从新到旧，所以从尾巴往前走。
		const auto fullId = slice[i - 1];
		if (_options.onlyMessage && fullId.msg != _options.onlyMessage) {
			continue;
		}
		if (const auto item = _history->owner().message(fullId)) {
			raw.push_back(item);
		}
	}
	auto batch = FilterItems(raw);
	_scanned += count;

	const auto oldestFullId = slice[0];
	const auto oldestItem = _history->owner().message(oldestFullId);
	const auto oldestDate = oldestItem
		? qint64(oldestItem->date())
		: qint64(0);
	const auto skipped = slice.skippedBefore();

	// FullMsgId → universal id：当前 peer 直接取 msgId，migrated peer 要减去
	// ServerMaxMsgId 换成负数（`SparseIdsMergedSlice::MigratedKey` 的逆运算）。
	const auto currentPeerId = _history->peer->id;
	const auto oldestUniversal = (oldestFullId.peer == currentPeerId)
		? oldestFullId.msg.bare
		: (oldestFullId.msg.bare - ServerMaxMsgId.bare);

	if (!batch.empty()) {
		_matched += int(batch.size());
		if (_callbacks.onBatch) {
			_callbacks.onBatch(std::move(batch));
		}
	}

	if (_options.onlyMessage) {
		// 链接任务：这一页就是全部。不作废订阅的话，slice 之后因为
		// 编辑 / 新消息再发射一次，会把同一条再交一遍（去重键能挡住重复
		// 落库，但会多算一次 matched）。
		++_generation;
		finish();
		return;
	}

	const auto plan = PlanNextPage(
		oldestUniversal,
		count,
		skipped ? *skipped : -1,
		oldestDate,
		_filter.fromMillis());

	// 这一页处理完了。作废当前订阅：slice 之后可能还会因为新消息 / 编辑
	// 再发射一次，不挡住就会把同一页重新处理一遍。
	++_generation;

	if (plan.done) {
		finish();
		return;
	}
	// universal id 掉到负数 = 已经翻进 migrated 段。没有 migrateFrom 的会话
	// 传负 id 会踩 `SparseIdsMergedSlice::CreateViewer` 的 Expects
	// （Debug 下直接断言），所以这里先收场。
	if (plan.nextAroundId < 0 && !_history->peer->migrateFrom()) {
		finish();
		return;
	}
	if (plan.nextAroundId >= _aroundId.bare) {
		// 数据层给了不符合预期的 slice（多见于合并视图跨 migrate 段的边界）。
		// 继续翻就是死循环，所以停 —— 但**这不是失败**：它和
		// `skippedBefore == 0` 是同一件事，只是"没有更老的消息了"。
		//
		// 早先这里走 fail()，结果这句内部防御被当成任务备注显示出来：
		// 文件已经全下完（3/3），看板上却挂着"历史游标未能推进"，
		// 用户只会以为下载出错了。
		finish();
		return;
	}

	_aroundId = MsgId(plan.nextAroundId);
	_state = State::Waiting;
	scheduleNext();
}

void TaskSource::scheduleNext() {
	if (_state != State::Waiting || _paused) {
		// 暂停时不排；resume() 会重新排。
		return;
	}
	_timer.callOnce(_options.pageDelay);
}

void TaskSource::requestRepliesPage() {
	if (_options.watchdog > 0) {
		_watchdog.callOnce(_options.watchdog);
	}

	// 评论区没有 viewer，也就没有"订阅作废"这层保护：请求发出去之后
	// 用户可能删任务（runner 析构 → source 析构）。`crl::guard` 把回调
	// 挂到 weak_ptr 上，runner 一拆回调就不会跑 —— 否则是拿悬空 this
	// 去改状态机。
	_history->session().api().requestRepliesPage(
		_history->peer,
		_options.repliesRootId,
		_aroundId,
		_options.pageSize,
		crl::guard(this, [=](
				std::vector<not_null<HistoryItem*>> items,
				MsgId oldestId,
				TimeId oldestDate,
				bool done,
				const QString &error) {
			if (_state == State::Finished) {
				return;
			}
			handleRepliesPage(
				std::move(items),
				oldestId,
				oldestDate,
				done,
				error);
		}));
}

void TaskSource::handleRepliesPage(
		std::vector<not_null<HistoryItem*>> items,
		MsgId oldestId,
		TimeId oldestDate,
		bool done,
		const QString &error) {
	if (!error.isEmpty()) {
		fail(error);
		return;
	}
	_watchdog.cancel();
	_scanned += int(items.size());

	auto batch = FilterItems(items);
	if (!batch.empty()) {
		_matched += int(batch.size());
		if (_callbacks.onBatch) {
			_callbacks.onBatch(std::move(batch));
		}
		if (_state == State::Finished) {
			// onBatch 可能一路走到 cancel()（撞源上限那条路就是这么做的）。
			return;
		}
	}

	// 只按 `done` 收尾，**不按 `items.empty()`**：整页都是服务消息 / 建不出
	// item 的时候 items 是空的，但服务端明明还有更老的评论。这里收尾会让
	// 任务"提前下完"，而且没有任何提示。游标能推进就继续翻。
	if (done) {
		finish();
		return;
	}

	// 服务端返回的是"id 严格小于 offset_id"的评论，所以下一页从本页最老
	// 一条**开始**，不能减 1 —— 减了会漏掉那一条（历史翻页那边必须减，
	// 因为 viewer 的 slice 是闭区间，两边语义不同，别互相对抄）。
	//
	// 游标用回调给的 `oldestId`（原始响应算的），不用 `items.back()`：
	// items 里是"建得出 HistoryItem 且不是服务消息"的那部分，拿它当游标
	// 在尾部几条建不出来时就会原地打转。
	//
	// **第一页没有上一轮游标**（`start()` 把 `_aroundId` 清成 0，因为
	// `messages.getReplies` 的 offset 0 表示"从最新开始"）。不加
	// `_aroundId != 0` 这层判断，第一页的 `oldestId` 一定 `>= 0` ⇒ 判成
	// "游标没推进"直接收尾，**超过一页的评论全被静默丢掉**。
	if (oldestId <= 0 || (_aroundId.bare != 0 && oldestId >= _aroundId)) {
		// 游标没推进 —— 再翻就是死循环。和"到底了"是同一件事。
		finish();
		return;
	}
	if (_filter.fromMillis() > 0
		&& oldestDate > 0
		&& qint64(oldestDate) * 1000 < _filter.fromMillis()) {
		// 评论按 id 倒序 = 按时间倒序，这一页最老一条已经早于窗口起点，
		// 后面的只会更早，不用再翻。`oldestDate == 0` 说明那条查不到
		// 日期（消息建不出来），此时别拿 0 当"1970 年"直接收尾。
		finish();
		return;
	}

	_aroundId = oldestId;
	_state = State::Waiting;
	scheduleNext();
}

std::vector<not_null<HistoryItem*>> TaskSource::FilterItems(
		const std::vector<not_null<HistoryItem*>> &items) const {
	auto result = std::vector<not_null<HistoryItem*>>();
	result.reserve(items.size());
	for (const auto &item : items) {
		if (item->isService()) {
			continue;
		}
		const auto view = ToMessageView(item, &_history->owner());
		if (!_filter.matches(view) || !_filter.matchesFile(view)) {
			continue;
		}
		result.push_back(item);
	}
	return result;
}

void TaskSource::finish() {
	if (_state == State::Finished) {
		return;
	}
	_state = State::Finished;
	cleanup();
	if (_callbacks.onDone) {
		_callbacks.onDone();
	}
}

void TaskSource::fail(const QString &why) {
	if (_state == State::Finished) {
		return;
	}
	_state = State::Finished;
	cleanup();
	if (_callbacks.onFailed) {
		_callbacks.onFailed(why);
	}
}

void TaskSource::cleanup() {
	++_generation;
	_pageLifetime.destroy();
	_timer.cancel();
	_watchdog.cancel();
}

} // namespace Ff
