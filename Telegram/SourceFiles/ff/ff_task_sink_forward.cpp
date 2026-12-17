/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_sink_forward.h"

#include "api/api_common.h"
#include "apiwrap.h"
#include "data/data_document.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "data/data_types.h"
#include "ff/ff_file_names.h"
#include "ff/ff_task_source.h"
#include "ff/ff_task_store.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "storage/localimageloader.h"
#include "storage/storage_media_prepare.h"
#include "styles/style_boxes.h"
#include "ui/chat/attach/attach_prepare.h"
#include "ui/text/text_entity.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QTimeZone>

#include <algorithm>

namespace Ff {
namespace {

// 改写模式：纯文本 `sendMessage` 是同步建本地消息的，5 秒足够宽松。
// 建不出来说明请求根本没走成（没权限时 `ApiWrap::sendMessage` 会静默 return）。
constexpr auto kRewriteStartTimeout = crl::time(5000);

// 改写模式：上传阶段多久**一点字节都没动**就判停滞。
//
// 注意这**不是**总时长：早先这里是从发起到现在 60 秒的硬上限，500MB 的
// 视频正常要传几分钟，必然被误判成"等服务器确认超时"。现在拿
// `uploadingData->offset` 当心跳，offset 涨一次就重置计时。
constexpr auto kRewriteStallTimeout = crl::time(60000);

// 盯本地消息状态的轮询间隔。`isSending()` / `hasFailed()` 都是 flag，
// 没有事件流，只能轮询 —— 两次指针查表，成本可以忽略。
constexpr auto kRewritePollInterval = crl::time(200);

// 取一个源媒体时，多久**没有新字节**就判卡死。
//
// 这是**停滞**判据，不是总时长：`documentLoadProgress` / `photoLoadProgress`
// 每来一拍就把 `mediaProgressAt` 刷新一次。早先这里写成"发起后 10 分钟"，
// 一个 2GB 的源视频正常下十几分钟，必然被判"下载源媒体超时"。
// 120s 对齐原版（`MediaForwarder` 判的也是"连续 120s 没有新字节"）。
constexpr auto kMediaDownloadStallTimeout = crl::time(2 * 60 * 1000);

// 上传进度（字节）。`uploadingData` 只在上传期间存在，传完会被清掉，
// 那时 offset 归 0 —— 正好算作"又变了一次"，把停滞计时重置。
[[nodiscard]] qint64 UploadOffset(not_null<HistoryItem*> item) {
	const auto media = item->media();
	const auto document = media ? media->document() : nullptr;
	return (document && document->uploadingData)
		? document->uploadingData->offset
		: 0;
}

// 临时根目录。转发任务没有 saveFolder（本来就不落盘），原版 `apply2`
// 那边是"空则系统临时目录"，这里直接走系统临时目录。
//
// 目录名带 `ff_` 前缀：用户翻 %TEMP% 时一眼能看出是哪个程序留下的。
[[nodiscard]] QString RewriteTempRoot() {
	return QDir::tempPath() + QStringLiteral("/ff_forward");
}

// 原版 `resolveFile2` 空名那一支的时间戳格式：**UTC**，不是本地时区。
[[nodiscard]] QString MediaStamp(qint64 seconds) {
	return QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::UTC)
		.toString(QStringLiteral("yyyy_MM_dd_HH_mm_ss"));
}

// 落盘名。原版 `MediaForwarder` 的两步：
//   1. 展示名 —— 判据是**容器消息**有没有文件名，取值是**媒体自己**的；
//      容器没名字就退成 `秒级时间戳_媒体 id`；
//   2. 落盘名 —— 展示名非空就净化，为空才走 UTC 时间戳那一支。
//
// 我们这个模型里每条消息自己就是容器（相册成员各自独立），所以第一步的
// 判据和取值是同一个 `view.fileName`；第二步"展示名为空"那一支因此不可达
// （第一步的兜底名永远非空），留着只为和原版逐行对上。
[[nodiscard]] QString LandedName(
		const MessageView &view,
		quint64 mediaId,
		bool isDocument) {
	const auto display = view.fileName.isEmpty()
		? (QString::number(view.dateSeconds)
			+ QChar('_')
			+ QString::number(mediaId))
		: view.fileName;
	auto result = display.isEmpty()
		? (MediaStamp(view.dateSeconds)
			+ QChar('_')
			+ QString::number(mediaId))
		: FileName::Sanitize(display);

	// 照片没有文件名，净化出来也就没有扩展名。`Storage::PrepareMediaList`
	// 是按扩展名分类的，没后缀会被当成未知文件 —— 补一个 `.jpg`
	// （`PhotoMedia::saveToFile` 写出来的就是 jpeg）。
	if (!isDocument && FileName::Extension(result).isEmpty()) {
		result += QStringLiteral(".jpg");
	}
	return result;
}

// 一条消息里那个媒体的稳定数字 id。原版用的是 TDLib 的 `fileId`，
// tdesktop 侧拿不到（`DocumentData` 只有 DocumentId），这里用媒体 id 顶替 ——
// 它只出现在"容器没有文件名"时的兜底名里，唯一性足够。
[[nodiscard]] quint64 MediaNumericId(
		DocumentData *document,
		PhotoData *photo) {
	// `DocumentId` / `PhotoId` 在 tdesktop 里就是 `uint64` 别名，没有 `.value`。
	return document ? document->id : (photo ? photo->id : 0);
}

} // namespace

TaskSinkForward::TaskSinkForward(
	not_null<Data::Session*> data,
	std::vector<not_null<History*>> targets,
	Options options,
	Callbacks callbacks)
: _data(data)
, _targets(std::move(targets))
, _options(std::move(options))
, _callbacks(std::move(callbacks))
, _progressTimer([=] {
	if (_callbacks.onProgress) {
		_callbacks.onProgress(progress());
	}
})
, _stallTimer([=] {
	checkStalls();
})
, _throttleTimer([=] {
	_throttling = false;
	pump();
})
, _watchTimer([=] {
	checkRewrites();
}) {
	if (_options.stallTimeout > 0) {
		_stallTimer.callEach(5000);
	}

	// 改写 + 带媒体：`sendFiles` 是**不同步**建本地消息的（要等文件读完 /
	// 缩略图生成完），所以只能靠这条流把它认领回来。
	//
	// 只认自己那几条：必须 `out()`，而且 `watchLowerBound` 只有媒体发送阶段
	// 才会设 —— 纯文本那条走的是"烧一个 id 直接算出来"，不需要订阅。
	_data->newItemAdded()
		| rpl::filter([=](not_null<HistoryItem*> item) {
			return _options.rewrite && item->out();
		})
		| rpl::on_next([=](not_null<HistoryItem*> item) {
			claimLocalItem(item);
		}, _lifetime);

	// 取件进度：和下载 sink 同一条流（进度 / 完成 / 失败推的都是它，
	// 事件本身分不出是哪种，所以统一进 handler 看实时状态）。
	if (_options.rewrite) {
		_data->documentLoadProgress()
			| rpl::on_next([=](not_null<DocumentData*> document) {
				handleMediaProgress(document);
			}, _mediaLifetime);

		_data->photoLoadProgress()
			| rpl::on_next([=](not_null<PhotoData*> photo) {
				handleMediaProgress(photo);
			}, _mediaLifetime);
	}

	// 重跑：一次性把"已经成功转发过"的消息拉进内存。
	// 键是三元组 —— 同一个任务的多目标各自独立判重。
	if (_options.store) {
		for (auto &key : _options.store->forwardedMessages(_options.taskKey)) {
			_done.insert(std::move(key));
		}
	}
}

TaskSinkForward::~TaskSinkForward() {
	// 析构期间不回调，理由同下载 sink：上层可能已经在拆了。
	_stallTimer.cancel();
	_progressTimer.cancel();
	_throttleTimer.cancel();
	_watchTimer.cancel();
	_mediaLifetime.destroy();
	_lifetime.destroy();
}

void TaskSinkForward::addBatch(std::vector<not_null<HistoryItem*>> items) {
	if (_cancelled) {
		return;
	}

	auto any = false;
	for (const auto &item : items) {
		// 服务消息（入群、改标题、置顶……）转发不了，
		// 硬发过去只会被服务端拒掉，白占一个失败计数。
		if (item->isService()) {
			++_skipped;
			continue;
		}

		// 受保护消息 / 禁止转发的会话：原版是在**发送失败之后**认服务端
		// 回的那句 `Message has protected` / `can't be forwarded`，然后把
		// 这一行 DELETE 掉（成功数、失败数都不加）。
		//
		// 我们这边拿不到错误串 —— `forwardMessages()` 的失败只走
		// `sendMessageFail`，不回调调用方（见类注释"失败只能靠超时判"）。
		// 但 tdesktop 自己就知道：`HistoryItem::forbidsForward()` 是
		// "这条消息带保护内容"，`PeerData::allowsForwarding()` 是会话级开关
		// （右键菜单判"能不能转发"用的就是这两个）。
		// 所以改成**发之前**判，效果一样而不用等超时。
		//
		// 只对原样转发判：改写模式发的是**新消息**，不是转发，
		// 受保护内容照样可以重发（原版 `applyList2` / `apply2` 也没有这一判）。
		if (!_options.rewrite
			&& (!item->history()->peer->allowsForwarding()
				|| item->forbidsForward())) {
			++_skipped;
			continue;
		}

		const auto fullId = item->fullId();
		const auto sourceChatId = qint64(fullId.peer.value);
		const auto messageId = qint64(fullId.msg.bare);

		// 判重按 (源会话, 源消息, 目标) 三元组：一个任务可以配多个目标，
		// 每个目标各自独立判重、独立计数、独立记一行明细。
		auto pending = std::vector<not_null<History*>>();
		pending.reserve(_targets.size());
		for (const auto &target : _targets) {
			const auto key = std::array<qint64, 3>{
				sourceChatId,
				messageId,
				qint64(target->peer->id.value),
			};
			if (!_done.empty() && _done.find(key) != _done.end()) {
				++_alreadyDone;
			} else {
				pending.push_back(target);
			}
		}
		if (pending.empty()) {
			continue;
		}

		// 进度总数按"消息 × 未完成目标"算 —— 原版 dt_total 就是一行一个目标。
		_progress.itemsTotal += qint64(pending.size());
		_queue.push_back(Entry(item, std::move(pending)));
		any = true;
	}

	if (any) {
		// 又收到新东西了，drained 得重新判一次。
		_drainedFired = false;
	}

	notifyProgress();
	pump();
}

void TaskSinkForward::cancel() {
	if (_cancelled) {
		return;
	}
	_cancelled = true;
	_stallTimer.cancel();
	_progressTimer.cancel();
	_throttleTimer.cancel();
	_watchTimer.cancel();
	_mediaLifetime.destroy();
	_throttling = false;
	// 改写模式在飞的临时文件要自己收：`settle()` 里那份清理这次走不到，
	// 不删就会在临时目录里越攒越多（每个都是完整的一份源媒体）。
	//
	// 顺手把源文档的 location 还原 —— 暂停/停止和正常结束走的是两条路，
	// 只在 settle() 里还原的话，用户一暂停这些媒体就全指向被删掉的临时件了。
	for (auto &active : _active) {
		if (!active.tempDir.isEmpty()) {
			QDir(active.tempDir).removeRecursively();
		}
		if (active.document) {
			restoreSourceLocation(not_null<DocumentData*>(active.document));
		}
	}
	_sourceOrigins.clear();

	// 已经发出去的请求没法撤回，但这里不再等它们：
	// 上层拿到 Canceled 之后不会再关心这些明细。
	_active.clear();
	_queue.clear();
	_lifetime.destroy();
}

TaskProgress TaskSinkForward::progress() const {
	return _progress;
}

bool TaskSinkForward::wantsMore() const {
	return !_cancelled && (int(_queue.size()) < _options.queueHighWater);
}

bool TaskSinkForward::hungry() const {
	return !_cancelled && (int(_queue.size()) < _options.queueLowWater);
}

bool TaskSinkForward::drained() const {
	return _queue.empty() && _active.empty();
}

int TaskSinkForward::skipped() const {
	return _skipped;
}

int TaskSinkForward::alreadyDone() const {
	return _alreadyDone;
}

void TaskSinkForward::pump() {
	if (_pumping || _cancelled) {
		return;
	}
	_pumping = true;

	// 一批消息要对**每个目标**各发一次请求，所以并发额度至少要够
	// 让同一批的目标全部同时飞出去。否则 maxParallel=2、目标有 3 个时，
	// 切出来的批次会有一半目标排不上，而批次已经出队了 —— 那些目标
	// 就永远不会收到这批消息。
	const auto parallel = std::max(_options.maxParallel, int(_targets.size()));

	if (_options.rewrite) {
		pumpRewrite(parallel);
		_pumping = false;
		notifyProgress();
		checkDrained();
		return;
	}

	while (!_cancelled
		&& int(_active.size()) < parallel
		&& !_queue.empty()) {
		// 一次请求只能有一个来源会话：ApiWrap::forwardMessages() 用
		// 第一条消息的 history 作为 forwardFrom，混着发会把后面的消息
		// 当成第一个来源转出去。所以这里按源会话切开，
		// 遇到来源变了就把剩下的留在队列里，下一批再取。
		const auto source = _queue.front().item->history();
		auto batch = std::vector<Entry>();
		batch.reserve(std::min<int>(_options.batchSize, int(_queue.size())));
		while (!_queue.empty() && int(batch.size()) < _options.batchSize) {
			const auto &entry = _queue.front();
			if (entry.item->history() != source) {
				break;
			}
			batch.push_back(std::move(_queue.front()));
			_queue.pop_front();
		}
		if (batch.empty()) {
			break;
		}

		// 按目标收拢：每个目标一次请求带齐它那份（可能只覆盖批里一部分消息，
		// 因为重跑时同一条消息的不同目标完成度不一样）。
		for (const auto &target : _targets) {
			auto items = std::vector<not_null<HistoryItem*>>();
			items.reserve(batch.size());
			for (const auto &entry : batch) {
				const auto found = std::find(
					entry.targets.begin(),
					entry.targets.end(),
					target);
				if (found != entry.targets.end()) {
					items.push_back(entry.item);
				}
			}
			if (!items.empty()) {
				beginBatch(std::move(items), target);
			}
		}
	}
	_pumping = false;
	notifyProgress();
	checkDrained();
}

void TaskSinkForward::pumpRewrite(int parallel) {
	// 改写模式没有"批次"：正文是**逐条**改写的（链接文案、整篇替换文案都是
	// 每条重新随机取一条），也不可能像 forwardMessages 那样一次带 50 条。
	// 所以一个"发送单元"= 一条消息 × 一个目标。
	auto again = true;
	while (again && !_cancelled) {
		again = false;

		auto failed = std::vector<std::pair<quint64, QString>>();
		while (!_cancelled && int(_active.size()) < parallel && !_queue.empty()) {
			auto entry = std::move(_queue.front());
			_queue.pop_front();

			// 额度不够时剩下的目标要放回队首，不能丢 —— 丢了那些目标
			// 就永远收不到这条消息（原版每个目标一行，一行都不能少）。
			auto rest = std::vector<not_null<History*>>();
			for (const auto &target : entry.targets) {
				if (int(_active.size()) >= parallel) {
					rest.push_back(target);
					continue;
				}
				const auto id = _nextActiveId++;
				_active.push_back(Active{
					.id = id,
					.targetChatId = qint64(target->peer->id.value),
					.targetHistory = target,
					.items = { entry.item },
					.startedAt = crl::now(),
				});
				const auto error = beginRewrite(id, entry.item, target);
				if (!error.isEmpty()) {
					failed.push_back({ id, error });
				}
			}
			if (!rest.empty()) {
				_queue.push_front(Entry(entry.item, std::move(rest)));
				break;
			}
		}

		// 失败放到循环外面结算：`settle()` 会一路回调到 `onDrained`，
		// 在还在遍历 `_active` 的栈上让上层把 sink 拆掉是 UAF 的经典写法。
		for (const auto &[id, error] : failed) {
			settle(id, false, error);
		}

		if (!_active.empty() && !_watchTimer.isActive()) {
			// 取件阶段也要有人盯：没有进度事件时（网络卡死）只能靠这个定时器。
			_watchTimer.callEach(kRewritePollInterval);
		}

		// 结算失败腾出了额度，队列里还有就直接再推一轮。
		// 每轮至少出队一个 entry，所以不会无限循环。
		if (!failed.empty() && !_cancelled && !_queue.empty()
			&& (int(_active.size()) < parallel)) {
			again = true;
		}
	}
}

QString TaskSinkForward::beginRewrite(
		quint64 id,
		not_null<HistoryItem*> item,
		not_null<History*> target) {
	const auto view = ToMessageView(item, _data);

	// 每条消息重新取一次配置：链接文案与整篇替换文案都是"每条随机取一条"
	// （原版防刷屏的设计意图），算好一次复用等于 50 条消息用同一句。
	const auto options = _options.rewriteConfig.options();
	const auto rewritten = RewriteText(
		{ view.text, view.entities },
		options);

	const auto media = item->media();
	const auto document = media ? media->document() : nullptr;
	const auto photo = media ? media->photo() : nullptr;

	// ---- 带媒体：原版 `apply2` / MediaForwarder ----
	//
	// 改写要改的是 caption，而 caption 跟着媒体走 —— 所以只能把源媒体
	// 取到本机、再当新消息上传一遍。三步：取件 → 改名 → 上传。
	//
	// 注意这里**每条消息只取一个媒体**：tdesktop 里相册成员各自是独立消息，
	// 不像原版那样把整组相册塞进一个 `MessageView`。所以原版那种"一组相册
	// 一个 caption"在我们这里天然成立（caption 本来就在第一条成员身上），
	// 代价是一条相册会被发成 N 条单文件消息，而不是一个相册。
	if (document || photo) {
		auto &added = _active.back();
		added.document = document;
		added.photo = photo;
		added.caption = rewritten.text;
		added.downloading = true;
		added.mediaProgressAt = crl::now();

		// 临时目录按"源会话标题 / 消息 id_目标 id"分两层。
		//
		// 原版只有"标题 / 消息 id"两层，因为它是"一份 job 下一次、N 个目标
		// 复用同一批文件"。我们这里每个目标各取一遍（原版单目标那条 `forward()`
		// 也是每目标一遍），共用一个目录会互相删对方的临时件 ——
		// 所以把目标 id 也拼进去。
		const auto title = FileName::Sanitize(
			item->history()->peer->name(),
			60);
		added.tempDir = RewriteTempRoot()
			+ QStringLiteral("/forward_gen_tmp_")
			+ title
			+ QChar('/')
			+ QString::number(item->id.bare)
			+ QChar('_')
			+ QString::number(target->peer->id.value);
		added.tempPath = added.tempDir
			+ QChar('/')
			+ LandedName(
				view,
				MediaNumericId(document, photo),
				document != nullptr);

		// 原版 902-914：两层目录各 `mkdirs()`。
		QDir().mkpath(added.tempDir);

		const auto tempPath = added.tempPath;
		const auto origin = Data::FileOrigin(item->fullId());
		if (document) {
			// 只记第一次：多目标时第二次 `save()` 之前读到的已经是
			// 第一个目标的临时路径（见 _sourceOrigins 的注释）。
			//
			// ## 必须自己判 contains
			// `base::flat_map::emplace` 和 `std::map::emplace` **不一样** ——
			// 键已存在时它会 `where->second = value` 直接覆盖（flat_map.h:881），
			// 返回值里的 inserted 是 false 但值已经变了。直接 emplace 等于
			// 每次 save() 都把"原位置"刷成上一次的临时路径，还原就没意义了。
			if (!_sourceOrigins.contains(document)) {
				_sourceOrigins.emplace(document, document->location());
			}
			document->save(origin, tempPath, LoadFromCloudOrLocal, false);
			// 已经在缓存里时 `save()` 是同步拷贝，之后不会再有进度事件 ——
			// 必须立刻往下走，否则这一条永远挂在 `_active` 里。
			if (!document->loading()) {
				finishMediaDownload(id);
			}
		} else {
			// `PhotoData` 没有 `save(toFile)`：先加载进缓存，再 `saveToFile()`。
			// media view 必须持住，下载过程中别处可能把它换掉。
			added.photoMedia = photo->activeMediaView();
			if (!added.photoMedia) {
				added.photoMedia = photo->createMediaView();
			}
			photo->load(origin, LoadFromCloudOrLocal, true);
			if (!photo->loading()) {
				finishMediaDownload(id);
			}
		}
		return QString();
	}

	// ---- 纯文本（含"不支持的类型"：网页预览 / 投票 / 位置，原版也是当纯文本重发）
	if (rewritten.text.trimmed().isEmpty()) {
		return QStringLiteral("改写后正文为空");
	}

	// 实体 → 输入框 tag → 发送时 `ApiWrap::sendMessage` 再还原成实体。
	// 裸 URL 实体（`EntityType::Url`）在这一步会被丢掉：tag 表示不了它，
	// 而 Telegram 服务端本来就会把正文里的裸链接自动识别成链接。
	auto entities = EntitiesInText();
	entities.reserve(int(rewritten.entities.size()));
	for (const auto &entity : rewritten.entities) {
		if (entity.kind == TextEntity::Kind::Url) {
			continue;
		}
		entities.push_back(EntityInText(
			static_cast<EntityType>(entity.typeCode),
			entity.offset,
			entity.length,
			entity.data));
	}

	auto sendOptions = Api::SendOptions();
	sendOptions.silent = _options.silent;
	auto action = Api::SendAction(target, sendOptions);
	action.clearDraft = false;
	auto message = Api::MessageToSend(std::move(action));
	message.textWithTags = TextWithTags{
		rewritten.text,
		TextUtilities::ConvertEntitiesToTextTags(entities),
	};

	// 烧掉一个本地 id 当下界：这条消息的 id 一定是 `bound + 1`
	// （`ApiWrap::sendMessage` 内部就是拿 `nextLocalMessageId()` 建本地消息的，
	// 纯文本不走文件加载，同步就建好了）。
	const auto bound = _data->nextLocalMessageId();
	_data->session().api().sendMessage(std::move(message));

	const auto found = std::find_if(
		_active.begin(),
		_active.end(),
		[&](const Active &active) {
			return active.id == id;
		});
	if (found != _active.end()) {
		const auto watchId = MsgId(bound.bare + 1);
		found->watchPeer = target->peer->id;
		found->watchId = watchId;
		found->watchStartedAt = crl::now();
		found->uploadProgressAt = found->watchStartedAt;
		found->watchCreated = (_data->message(
			found->watchPeer,
			watchId) != nullptr);
	}
	if (!_watchTimer.isActive()) {
		_watchTimer.callEach(kRewritePollInterval);
	}
	return QString();
}

void TaskSinkForward::handleMediaProgress(
		not_null<DocumentData*> document) {
	for (auto &active : _active) {
		if (active.document == document) {
			// 有字节在动 = 还活着，重置停滞计时（见 kMediaDownloadStallTimeout）。
			active.mediaProgressAt = crl::now();
			finishMediaDownload(active.id);
			return;
		}
	}
}

void TaskSinkForward::handleMediaProgress(not_null<PhotoData*> photo) {
	for (auto &active : _active) {
		if (active.photo == photo) {
			active.mediaProgressAt = crl::now();
			finishMediaDownload(active.id);
			return;
		}
	}
}

void TaskSinkForward::restoreSourceLocation(
		not_null<DocumentData*> document) {
	const auto i = _sourceOrigins.find(document);
	if (i != _sourceOrigins.end()) {
		// 幂等：多目标时每个目标结算都会调一次，都还原成同一个原值。
		// `setLocation` 内部会 `check()`，原位置本来就不可用的还原是空操作。
		document->setLocation(i->second);
	}
}

void TaskSinkForward::finishMediaDownload(quint64 id) {
	const auto it = std::find_if(
		_active.begin(),
		_active.end(),
		[&](const Active &active) {
			return active.id == id;
		});
	if (it == _active.end() || !it->downloading) {
		// 已经被超时结算过了。
		return;
	}
	// 还在下就等下一次进度事件。
	if ((it->document && it->document->loading())
		|| (it->photo && it->photo->loading())) {
		return;
	}

	// loading 变 false 有三种可能：下完了、被取消了、失败了。
	// 事件分不出来，只能看 cancelled 标记和目标文件 —— 和下载 sink 同一套判据。
	const auto cancelled = (it->document && it->document->cancelled())
		|| (it->photo && it->photo->cancelled());
	auto saved = !cancelled;
	if (saved) {
		const auto info = QFileInfo(it->tempPath);
		saved = info.exists() && (info.size() > 0);
	}
	// 照片多一道：`load()` 只是进了内存缓存，必须真的写盘一次。
	if (saved && it->photo) {
		saved = it->photoMedia && it->photoMedia->saveToFile(it->tempPath);
	}
	it->downloading = false;

	if (!saved) {
		settle(id, false, QStringLiteral("下载源媒体失败"));
		return;
	}
	const auto error = sendPrepared(id);
	if (!error.isEmpty()) {
		settle(id, false, error);
	}
}

QString TaskSinkForward::sendPrepared(quint64 id) {
	const auto it = std::find_if(
		_active.begin(),
		_active.end(),
		[&](const Active &active) {
			return active.id == id;
		});
	if (it == _active.end() || !it->targetHistory) {
		return QString();
	}
	const auto target = not_null<History*>(it->targetHistory);

	// 链路和"用户把文件拖进聊天框再点发送"是同一条：
	//   Storage::PrepareMediaList（读文件 / 生成预览）→ ApiWrap::sendFiles
	// 只是跳过了 SendFilesBox 那个交互确认框。
	auto files = QStringList{ it->tempPath };
	auto list = Storage::PrepareMediaList(
		files,
		st::sendMediaPreviewSize,
		false);
	if (list.error != Ui::PreparedList::Error::None) {
		return list.errorData.isEmpty()
			? QStringLiteral("媒体准备失败")
			: list.errorData;
	}

	// 正文挂**第一个文件**：`ApiWrap::sendFiles` 读的是 `file.caption.text`，
	// 相册只有第一张的 caption 生效 —— 这是 tdesktop 的惯例。
	if (!it->caption.isEmpty() && !list.files.empty()) {
		list.files.front().caption = TextWithTags{
			it->caption,
			TextWithTags::Tags(),
		};
	}

	// 图片当照片发，判据是"组内有没有图片"（理由见 TaskSinkSend 同一处）。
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
	auto album = (list.files.size() > 1)
		? std::make_shared<SendingAlbum>()
		: nullptr;

	auto sendOptions = Api::SendOptions();
	sendOptions.silent = _options.silent;
	auto action = Api::SendAction(target, sendOptions);
	action.clearDraft = false;

	// `sendFiles` 不同步建本地消息，所以先烧一个下界，等 `newItemAdded()`
	// 把它认领回来（见 claimLocalItem）。
	it->watchPeer = target->peer->id;
	it->watchLowerBound = _data->nextLocalMessageId();
	it->watchStartedAt = crl::now();
	it->uploadProgressAt = it->watchStartedAt;
	it->watchCreated = false;
	it->watchId = MsgId();

	_data->session().api().sendFiles(
		std::move(list),
		mediaType,
		std::move(album),
		std::move(action));

	if (!_watchTimer.isActive()) {
		_watchTimer.callEach(kRewritePollInterval);
	}
	return QString();
}

void TaskSinkForward::claimLocalItem(not_null<HistoryItem*> item) {
	// 挑"最早烧下界、还没认领"的那个：本地 id 单调递增，所以先发的那条
	// 一定先到。还必须是自己那个目标会话的 —— 否则用户在这期间自己发的
	// 消息会被认领走，然后拿它的状态当成本次上传的结论。
	auto best = _active.end();
	for (auto it = _active.begin(); it != _active.end(); ++it) {
		if (it->watchId.bare || !it->watchLowerBound.bare) {
			continue;
		}
		if (it->watchPeer != item->history()->peer->id) {
			continue;
		}
		if (item->id.bare <= it->watchLowerBound.bare) {
			continue;
		}
		if (best == _active.end()
			|| (it->watchLowerBound.bare < best->watchLowerBound.bare)) {
			best = it;
		}
	}
	if (best == _active.end()) {
		return;
	}
	best->watchId = item->id;
	best->watchCreated = true;
	best->watchStartedAt = crl::now();
	best->uploadProgressAt = best->watchStartedAt;
}

void TaskSinkForward::checkRewrites() {
	if (_cancelled) {
		return;
	}
	// 结算放到扫描之后：`settle()` 会 erase `_active` 并可能回调到上层。
	auto settled = std::vector<std::pair<quint64, QString>>();
	const auto now = crl::now();
	// 非 const：上传停滞计时写在 Active 上（见 `uploadProgressAt`）。
	for (auto &active : _active) {
		if (active.downloading) {
			// 还在取件。正常情况下靠进度事件推进（handleMediaProgress），
			// 这里只管"一个字节都不动"的卡死 —— 所以判的是
			// `mediaProgressAt`，不是 `startedAt`。
			if (now - active.mediaProgressAt >= kMediaDownloadStallTimeout) {
				settled.push_back({
					active.id,
					QStringLiteral("下载源媒体超时"),
				});
			}
			continue;
		}
		if (!active.watchId.bare) {
			// 上传阶段，但本地消息还没建出来（`sendFiles` 不同步建）。
			// 建不出来就是请求没走成 —— 没有发消息权限时
			// `ApiWrap::sendFiles` 那条链一样会静默结束。
			if (active.watchLowerBound.bare
				&& (now - active.watchStartedAt >= kRewriteStartTimeout)) {
				settled.push_back({
					active.id,
					QStringLiteral("没有建出本地消息，可能没有发消息权限"),
				});
			}
			continue;
		}
		const auto item = _data->message(active.watchPeer, active.watchId);
		if (!item) {
			if (active.watchCreated) {
				// 建出来过、现在查不到 = 已经被服务器确认
				// （`changeMessageId()` 把它改登记在真 id 下），或者被删了。
				// 两种都不算"还在发" —— 和发送 sink 的判据一致。
				settled.push_back({ active.id, QString() });
			} else if (now - active.watchStartedAt >= kRewriteStartTimeout) {
				// 从来没建出来 = 请求根本没走成（没有发消息权限时
				// `ApiWrap::sendMessage` 会静默 return）。
				settled.push_back({
					active.id,
					QStringLiteral("没有建出本地消息，可能没有发消息权限"),
				});
			}
			continue;
		}
		if (item->hasFailed()) {
			settled.push_back({ active.id, QStringLiteral("发送失败") });
		} else if (!item->isSending()) {
			settled.push_back({ active.id, QString() });
		} else {
			// 还在发。**按字节判活，不按墙钟**：大文件传几分钟是正常的，
			// 原来那条"发起后 60 秒"的硬上限会把它们全判成超时。
			const auto offset = UploadOffset(item);
			if (offset != active.uploadOffset) {
				active.uploadOffset = offset;
				active.uploadProgressAt = now;
			} else if (now - active.uploadProgressAt >= kRewriteStallTimeout) {
				settled.push_back({
					active.id,
					QStringLiteral("上传停滞超过 1 分钟"),
				});
			}
		}
	}
	for (const auto &[id, remark] : settled) {
		settle(id, remark.isEmpty(), remark);
	}
	if (_active.empty()) {
		_watchTimer.cancel();
	}
}

void TaskSinkForward::beginBatch(
		std::vector<not_null<HistoryItem*>> items,
		not_null<History*> target) {
	const auto id = _nextActiveId++;
	_active.push_back(Active{
		.id = id,
		.targetChatId = qint64(target->peer->id.value),
		.items = items,
		.startedAt = crl::now(),
	});

	auto draft = Data::ResolvedForwardDraft{
		.items = items,
		.options = _options.dropAuthor
			? Data::ForwardOptions::NoSenderNames
			: Data::ForwardOptions::PreserveInfo,
	};
	auto sendOptions = Api::SendOptions();
	sendOptions.silent = _options.silent;
	auto action = Api::SendAction(target, sendOptions);

	// 用 id 定位，不留指向 _active 元素的引用：这个回调有可能同步触发
	// （整批都是"已保存音乐"时 forwardMessages 会转成 SendExistingDocument
	// 并立刻回调），那时 vector 已经重新分配过了。
	_data->session().api().forwardMessages(
		std::move(draft),
		std::move(action),
		[=] {
			settle(id, true, QString());
		});
}

void TaskSinkForward::settle(
		quint64 id,
		bool success,
		const QString &remark) {
	const auto it = std::find_if(
		_active.begin(),
		_active.end(),
		[&](const Active &active) {
			return active.id == id;
		});
	if (it == _active.end()) {
		// 已经被超时结算过了。
		return;
	}
	auto batch = std::move(it->items);
	const auto targetChatId = it->targetChatId;

	// 临时件一定要删：原版五个出口（成功 / 失败 / 取消 / 超时 / 异常）
	// 都调 `applyFile2` 清临时件，漏了就是"每转发一次磁盘上多一堆副本"。
	// 删除时机必须在**确认之后** —— 上传途中文件还在被读。
	if (!it->tempPath.isEmpty()) {
		QFile::remove(it->tempPath);
	}
	if (!it->tempDir.isEmpty()) {
		QDir(it->tempDir).removeRecursively();
	}
	// 源文档的 location 被 `save()` 改到了临时路径上，删临时件之前先还原，
	// 否则用户回到聊天看到的是"媒体不见了，正在重新下载"。
	if (it->document) {
		restoreSourceLocation(not_null<DocumentData*>(it->document));
	}

	_active.erase(it);

	// 明细里的时间要给用户看，必须是 wall clock；
	// 超时判断用的是 crl::now()，两者不要混。
	const auto now = QDateTime::currentMSecsSinceEpoch();
	for (const auto &item : batch) {
		const auto fullId = item->fullId();
		auto entry = ForwardHistoryEntry();
		entry.taskKey = _options.taskKey;
		entry.messageId = qint64(fullId.msg.bare);
		entry.messageTime = qint64(item->date());
		entry.chatId = qint64(fullId.peer.value);
		entry.threadId = 0;
		entry.targetChatId = targetChatId;
		entry.status = success
			? ForwardStatus::Success
			: ForwardStatus::Failed;
		entry.remark = remark;
		entry.startTime = now;
		entry.endTime = now;
		entry.createdAt = now;

		if (success) {
			++_progress.itemsSuccess;
			_done.insert({
				entry.chatId,
				entry.messageId,
				entry.targetChatId,
			});
		} else {
			++_progress.itemsFailed;
		}
		if (_callbacks.onEntry) {
			_callbacks.onEntry(entry);
		}
	}

	// 节流：原版 `check2()` 在**每个目标成功之后**睡 `[V1, V2)` 秒
	// （失败那一支是裸 continue，不睡；最后一个目标也睡）。
	//
	// 我们是并发的（一批 × 多目标同时飞），照抄"睡在目标循环里"会毁掉并发。
	// 改成"结算完一批再等一会儿发下一批"：同样限制了发送速率，
	// 又保留了 maxParallel 的吞吐。
	const auto delay = success ? _options.throttle.pickMillis() : qint64(0);
	if (delay > 0) {
		_throttling = true;
		_throttleTimer.callOnce(crl::time(delay));
	} else {
		pump();
	}
	notifyProgress();
	checkDrained();
}

void TaskSinkForward::checkStalls() {
	if (_cancelled || _options.stallTimeout <= 0) {
		return;
	}
	const auto now = crl::now();
	auto expired = std::vector<quint64>();
	for (const auto &active : _active) {
		if (active.watchId.bare || active.watchLowerBound.bare || active.downloading) {
			// 改写模式：取件和确认都走 checkRewrites 那套
			// （进度事件 + 本地消息状态 + 自己的超时），
			// 这里再判一次只会让同一件事有两个 owner。
			continue;
		}
		if (now - active.startedAt >= _options.stallTimeout) {
			expired.push_back(active.id);
		}
	}
	for (const auto id : expired) {
		// 失败只能靠超时判：forwardMessages 的 successCallback 只在
		// 成功时回调，失败走 sendMessageFail，不会通知这里。
		settle(id, false, QStringLiteral("转发超时，没有收到服务器确认"));
	}
}

void TaskSinkForward::notifyProgress() {
	if (_cancelled) {
		return;
	}
	if (_progressTimer.isActive()) {
		return;
	}
	_progressTimer.callOnce(250);
}

void TaskSinkForward::checkDrained() {
	if (_drainedFired || _throttling) {
		return;
	}
	if (!_queue.empty() || !_active.empty()) {
		return;
	}
	_drainedFired = true;
	_stallTimer.cancel();
	_watchTimer.cancel();
	if (_callbacks.onDrained) {
		_callbacks.onDrained();
	}
}

} // namespace Ff
