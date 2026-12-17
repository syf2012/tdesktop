/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_sink_send.h"

#include "ff/ff_task_store.h"

#include "api/api_common.h"
#include "apiwrap.h"
#include "data/data_document.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "storage/localimageloader.h"
#include "storage/storage_media_prepare.h"
#include "styles/style_boxes.h"
#include "ui/chat/attach/attach_prepare.h"

#include <rpl/filter.h>
#include <rpl/range.h>

namespace Ff {
namespace {

// 等本地消息落地时的轮询间隔。没有事件流（`isSending()` / `hasFailed()`
// 都是 flag，没有 producer），只能轮询 —— 两次指针查表，成本可以忽略。
constexpr auto kCheckInterval = crl::time(200);

// 纯文本模式：`sendMessage()` 是**同步**建本地消息的，5 秒已经非常宽松。
// 它有一个会静默 return 的分支（对方是频道/群组但当前账号没有发消息权限，
// `CanSendTexts()` 为假），那种情况一条本地消息都不会出现 —— 靠这个超时兜住。
constexpr auto kTextStartTimeout = crl::time(5000);

// 文件模式：`sendFiles()` **不同步**建本地消息。它只把 `FileLoadTask` 塞给
// `_fileLoader`，本地消息要等文件读完 / 缩略图生成完才创建（见
// `ApiWrap::sendFiles` 尾部）。大视频可能读很久，所以这个窗口给到 60 秒。
constexpr auto kFileStartTimeout = crl::time(60000);

// 上传阶段多久**一个字节都没动**就判停滞（不是总时长）。
//
// 原来这里是"发起后 10 分钟"的硬上限：2GB 的文件正常要传十几分钟，
// 必然被判成 `timeout`，而明细页只写一个 "timeout"，看不出是被冤枉的。
constexpr auto kStallTimeout = crl::time(2 * 60 * 1000);

// 上传进度（字节）。`uploadingData` 只在上传期间存在，传完清掉、offset 归 0，
// 正好算作"又变了一次"，把停滞计时重置。
[[nodiscard]] qint64 UploadOffset(not_null<HistoryItem*> item) {
	const auto media = item->media();
	const auto document = media ? media->document() : nullptr;
	return (document && document->uploadingData)
		? document->uploadingData->offset
		: 0;
}

} // namespace

TaskSinkSend::TaskSinkSend(
	not_null<Data::Session*> data,
	std::vector<not_null<History*>> targets,
	Options options,
	Callbacks callbacks)
: _data(data)
, _targets(std::move(targets))
, _options(std::move(options))
, _callbacks(std::move(callbacks)) {
	_timer.setCallback([=] {
		sendNext();
	});
	_poll.setCallback([=] {
		checkSettled();
	});

	// 只订阅一次：哪一轮发送正在等，就由 _waiting / _watchPeer 决定收不收。
	//
	// **必须过滤 out()**：`newItemAdded()` 是这个会话里所有新消息，包括对方
	// 发进来的。不挡的话，等待期间对面来一条消息就会被算进 `_pending`：
	// 一是把条数顶到 `expected` 造成"还没上传完就判成功"，二是那条消息
	// 既不 isSending 也不 hasFailed，会让 checkSettled 直接 settle(true)。
	_data->newItemAdded()
		| rpl::filter([=](not_null<HistoryItem*> item) {
			return _waiting
				&& item->out()
				&& (item->history()->peer->id == _watchPeer)
				&& (item->id > _watchLowerBound);
		})
		| rpl::on_next([=](not_null<HistoryItem*> item) {
			_pending.push_back(item->fullId());
			// 建出来的第一拍就查一次，多数情况能立刻落地（纯文本）。
			checkSettled();
		}, _lifetime);

	// 重跑：一次性把"已经成功发过"的组合拉进内存。
	//
	// 键是四元组 `(目标, 话题, 文案, 文件清单)` —— 原版
	// `ForwardTaskDaoCallback4`。这样"文件夹里新增了几个文件"重跑时
	// 只补发新的那几组，而不是整批重发。
	if (_options.store) {
		_done = _options.store->sentKeys(_options.taskKey);
	}
}

TaskSinkSend::~TaskSinkSend() {
	cancel();
}

void TaskSinkSend::begin() {
	if (_started || _finished) {
		return;
	}
	_started = true;

	const auto plan = SendPlan::Parse(_options.params);
	_textMode = plan.textMode;
	_groups = plan.groups;
	// 每个目标 × 每组都要发一遍（和 tg-ff 的"逐目标发送"一致）。
	_progress.itemsTotal = qint64(_groups.size() * _targets.size());

	if (_groups.empty() || _targets.empty()) {
		// 一个候选都没有（目录空 / 表空 / 目标为空）。不是"跑完了"，
		// 但也确实没东西可发 —— 交给 Runner 落终态。
		notifyProgress();
		notifyDrained();
		return;
	}

	notifyProgress();
	sendNext();
}

void TaskSinkSend::addBatch(std::vector<not_null<HistoryItem*>> items) {
	// 发送任务不建 source，走不到这里。留着是因为 TaskSink 是纯虚接口。
}

void TaskSinkSend::cancel() {
	_cancelled = true;
	_timer.cancel();
	stopWatching();

	// 在飞的那一组是"先落 Pending 再发"的（原版 `insertRows4`），中途停下
	// 会留一行永远"处理中" —— 判重只看 Success，它不影响重跑，纯粹是明细页上
	// 一条假状态。删掉：暂停 = 这组没发生过，重跑重来。
	//
	// `settle()` 成功落定后会把 `_currentSendId` 清空，所以这里非空就说明
	// 这一组确实没结算。
	if (_options.store && !_currentSendId.isEmpty()) {
		_options.store->deleteSend(_currentSendId);
		_currentSendId.clear();
	}
}

void TaskSinkSend::sendNext() {
	if (_cancelled || _finished) {
		return;
	}
	const auto total = int(_groups.size() * _targets.size());
	if (_index >= total) {
		notifyDrained();
		return;
	}

	// _index 扁平遍历 (目标 × 组)：同一组依次发给所有目标，再换下一组。
	const auto targetIndex = _index % int(_targets.size());
	const auto groupIndex = _index / int(_targets.size());
	const auto &group = _groups[groupIndex];
	const auto targetChatId = qint64(_targets[targetIndex]->peer->id.value);

	// 重跑去重。原版判据是 `(target_chat_id, target_thread_id, content, medias)`
	// 四元组 —— 注意是**文案 + 文件清单**，不是源消息 id：发的是本地文件，
	// 本来就没有消息坐标。
	const auto medias = _textMode
		? QStringLiteral("[]")
		: SendMediasJson(group.files);
	const auto dedupe = SendDedupeKey(
		targetChatId,
		0, // targetThreadId：这一期不支持按话题发
		group.caption,
		medias);
	_currentDedupe = dedupe;
	if (!_done.empty() && _done.find(dedupe) != _done.end()) {
		// 原版：去重命中 → 直接 SUCCEEDED + 「历史已成功」，
		// **不插入、不发送、不节流**，而且照样进成功计数。
		++_alreadyDone;
		++_progress.itemsSuccess;
		++_index;
		notifyProgress();
		// 不在 sendNext 的栈上递归：一个全跳过的任务可能有几千组。
		_timer.callOnce(0);
		return;
	}

	auto options = Api::SendOptions();
	options.silent = _options.silent;
	auto action = Api::SendAction(_targets[targetIndex], options);
	action.clearDraft = false;

	// 发之前先落一行 Pending（原版 `insertRows4` 也在发送之前）。
	// 落库失败不影响发送本身 —— 明细少一行比整组不发好。
	_currentSendId = NewTaskKey();
	if (_options.store) {
		auto entry = SendHistoryEntry();
		entry.sendId = _currentSendId;
		entry.taskKey = _options.taskKey;
		entry.targetChatId = targetChatId;
		entry.targetThreadId = 0;
		entry.content = group.caption;
		entry.medias = medias;
		entry.mediasCount = int(group.files.size());
		entry.startTime = WallClockNow();
		entry.createdAt = entry.startTime;
		_options.store->insertSend(entry);
	}

	if (_textMode) {
		if (group.caption.trimmed().isEmpty()) {
			// 空文案 = 一条空消息。发出去只会把对面刷满空白，
			// 而且 Plan 层已经尽量过滤过了，到这里还空就是数据本身有问题。
			settle(false, QStringLiteral("文案为空"));
			return;
		}
		beginWatching(_targets[targetIndex]->peer->id, 1);
		auto message = Api::MessageToSend(std::move(action));
		message.textWithTags = TextWithTags{
			group.caption,
			TextWithTags::Tags(),
		};
		_data->session().api().sendMessage(std::move(message));
		// 不在这里 settle：等本地消息真正落地或被拒（见 checkSettled）。
		return;
	}

	// 文件夹模式：文案 + 这一组的文件一起发。
	//
	// 链路和用户拖文件进聊天框后点发送是同一条：
	//   Storage::PrepareMediaList（读文件、生成预览）→ ApiWrap::sendFiles
	// 只是这里跳过了 SendFilesBox 那个交互确认框。
	auto files = QStringList();
	files.reserve(int(group.files.size()));
	for (const auto &file : group.files) {
		files.push_back(file);
	}
	auto list = Storage::PrepareMediaList(
		files,
		st::sendMediaPreviewSize,
		false);

	if (list.error != Ui::PreparedList::Error::None) {
		// 空文件 / 超大文件 / 路径是目录 —— PrepareMediaList 会拒掉整批。
		settle(false, list.errorData);
		return;
	}

	// 文案挂在**组内第一个文件**上 —— 这是 tdesktop 相册的惯例
	// （`ApiWrap::sendFiles` 读的是 `file.caption.text`，相册只有第一张的
	// caption 会生效）。tdesktop 的发送链路里没有"整批一个 caption"这个概念。
	if (!group.caption.isEmpty() && !list.files.empty()) {
		list.files.front().caption = TextWithTags{
			group.caption,
			TextWithTags::Tags(),
		};
	}

	// 多文件要走相册，否则 Telegram 会把它们拆成一条条单文件消息。
	auto album = (list.files.size() > 1)
		? std::make_shared<SendingAlbum>()
		: nullptr;

	// 图片要当照片发，不能一律当文件发 —— 否则对面收到的是"文档"，
	// 没有缩略图、点开才加载，和用户手动发一张图的观感完全不同。
	//
	// 用户拖文件进聊天框时，`SendFilesWay` 的默认值是
	// `GroupFiles | SendImagesAsPhotos`（ui/chat/attach/attach_send_files_way.h:71），
	// 而 `HistoryWidget::confirmSendingFiles` 就是拿 `sendImagesAsPhotos()` 直接
	// 当 type 传下去的（history_widget.cpp:8152）—— 也就是说 tdesktop 自己
	// **不管这批里有没有视频/文档，一律传 Photo**。
	//
	// 之所以能这样，是因为 `ApiWrap::sendFiles` 两条分支的语义不同
	// （apiwrap.cpp:4374）：
	//   - 相册分支：`file.type == Photo && type != File` 才给 Photo，其余给 File
	//     ⇒ 传 Photo 时**每个文件各自**判，图片当照片、视频文档仍当文件；
	//   - 非相册分支（单文件）：直接用传入的 type。
	//
	// 所以判据是"组内**有没有**图片"，不是"是不是**全是**图片"：
	// 传 Photo 对非图片无害（它们本来就走 File），而传 File 会让组内图片
	// 退成文档 —— 这正是之前的写法，混合组里的图会被对面当成文件收。
	auto anyPhoto = false;
	for (const auto &file : list.files) {
		if (file.type == Ui::PreparedFile::Type::Photo) {
			anyPhoto = true;
			break;
		}
	}
	const auto mediaType = anyPhoto
		? SendMediaType::Photo
		: SendMediaType::File;

	// 一个文件一条本地消息（相册也是每个文件一条），所以期望条数 = 文件数。
	beginWatching(
		_targets[targetIndex]->peer->id,
		int(list.files.size()));
	_data->session().api().sendFiles(
		std::move(list),
		mediaType,
		std::move(album),
		std::move(action));
	// 不在这里 settle：上传 + 服务器确认都要等（见 checkSettled）。
}

void TaskSinkSend::beginWatching(PeerId peerId, int expected) {
	_pending.clear();
	_watchPeer = peerId;
	_expected = (expected > 0) ? expected : 1;
	_waiting = true;

	// 烧掉一个本地 id 当下界：这次发送创建的本地消息 id 一定大于它。
	// `Data::Session` 没有"读当前计数器"的接口，而本地 id 是单调递增的，
	// 所以"先取一个再当界"是唯一不依赖时间窗口的办法。浪费一个 id 无害 ——
	// 它只是一条消息的标签，没有任何地方要求连续。
	_watchLowerBound = _data->nextLocalMessageId();

	const auto now = crl::now();
	_startDeadline = now
		+ (_textMode ? kTextStartTimeout : kFileStartTimeout);
	_lastProgressAt = now;
	_lastUploadOffset = 0;
	_poll.callEach(kCheckInterval);
}

void TaskSinkSend::stopWatching() {
	_waiting = false;
	_pending.clear();
	_poll.cancel();
}

void TaskSinkSend::checkSettled() {
	if (!_waiting || _cancelled || _finished) {
		return;
	}
	const auto now = crl::now();

	// 相册的本地消息是**陆续**建的：`FileLoadTask` 每读完一个文件才建一条。
	// 所以不能"看到一条就判完"——必须等够 expected 条，否则会把
	// 一个 10 张的相册当成 1 条消息，然后一边上传一边去发下一组。
	if (int(_pending.size()) < _expected) {
		if (_pending.empty() && now >= _startDeadline) {
			// 连第一条都没建出来 —— 请求根本没走成（权限不足 / 被静默 return）。
			settle(false, QStringLiteral("可能没有发消息权限"));
		} else if (now - _lastProgressAt >= kStallTimeout) {
			// 相册是陆续建的：已经建出来的那几条一点没动，才算真卡住。
			settle(false, QStringLiteral("上传停滞超过 2 分钟"));
		}
		return;
	}

	auto stillSending = false;
	auto uploadOffset = qint64(0);
	for (const auto &id : _pending) {
		const auto item = _data->message(id);
		if (!item) {
			// 查不到有两种可能：已经被服务器确认（`changeMessageId` 把消息
			// 改登记在真 id 下），或者被删掉了。两种都不算"还在发"。
			continue;
		} else if (item->hasFailed()) {
			settle(false, QStringLiteral("发送失败"));
			return;
		} else if (item->isSending()) {
			stillSending = true;
			uploadOffset += UploadOffset(item);
		}
	}
	if (!stillSending) {
		settle(true, QString());
	} else if (uploadOffset != _lastUploadOffset) {
		// 还在涨 = 还在传。大文件传十几分钟是正常的，别拿墙钟判死。
		_lastUploadOffset = uploadOffset;
		_lastProgressAt = now;
	} else if (now - _lastProgressAt >= kStallTimeout) {
		settle(false, QStringLiteral("上传停滞超过 2 分钟"));
	}
}

void TaskSinkSend::settle(bool ok, const QString &remark) {
	stopWatching();

	// 明细落定（原版 `updateRows8`：状态 + 备注 + 结束时间）。
	if (_options.store && !_currentSendId.isEmpty()) {
		_options.store->finishSend(
			_currentSendId,
			ok ? SendStatus::Success : SendStatus::Failed,
			remark,
			WallClockNow());
		_currentSendId.clear();
	}

	++_index;
	if (ok) {
		++_progress.itemsSuccess;
		// 同一次运行里也要记下：文件夹里两组文案 + 文件清单完全一样时
		// （同一份文件被两个目录引用），原版靠明细表去重，这里靠内存集合。
		if (!_currentDedupe.isEmpty()) {
			_done.insert(_currentDedupe);
		}
	} else {
		++_progress.itemsFailed;
		// 失败原因落一条日志：任务台只有计数，没有地方展示单组原因，
		// 排查时至少能看出是"没权限 / 被拒 / 超时"哪一种。
		// 完整原因已经写进 `ff_task_send_his.remark`（见上面的 finishSend）。
		DEBUG_LOG(("FF send: group %1 failed: %2")
			.arg(_index)
			.arg(remark));
	}
	notifyProgress();

	// 延后一拍再发下一组：一是不在 sendMessage 的调用栈上继续递归，
	// 二是 groupDelay 本身就是防 flood-wait 的节流。
	//
	// 配了 `stepTimeValue1/2` 就以它为准（原版 `SendService#check()` 同一个节流），
	// 没配才用 groupDelay 兜底。
	const auto delay = _options.throttle.empty()
		? _options.groupDelay
		: crl::time(_options.throttle.pickMillis());
	_timer.callOnce(delay);
}

void TaskSinkSend::notifyProgress() {
	if (_callbacks.onProgress) {
		_callbacks.onProgress(_progress);
	}
}

void TaskSinkSend::notifyDrained() {
	if (_finished) {
		return;
	}
	_finished = true;
	stopWatching();
	_timer.cancel();
	if (_callbacks.onDrained) {
		_callbacks.onDrained();
	}
}

TaskProgress TaskSinkSend::progress() const {
	return _progress;
}

bool TaskSinkSend::wantsMore() const {
	// 没有上游要背压，永远"还能收"。
	return true;
}

bool TaskSinkSend::hungry() const {
	return true;
}

bool TaskSinkSend::drained() const {
	return _finished;
}

int TaskSinkSend::skipped() const {
	return 0;
}

int TaskSinkSend::alreadyDone() const {
	// 重跑跳过已成功：键是 `(目标, 话题, 文案, 文件清单)` 四元组
	// （原版 `ForwardTaskDaoCallback4`）—— 发的是本地文件，没有源消息 id，
	// 所以按"发什么"判重，而不是按"从哪条消息来"。
	return _alreadyDone;
}

} // namespace Ff
