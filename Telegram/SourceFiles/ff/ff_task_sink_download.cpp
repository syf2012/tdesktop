/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_sink_download.h"

#include "data/data_document.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "ff/ff_file_names.h"
#include "ff/ff_task_source.h"
#include "ff/ff_task_store.h"
#include "history/history_item.h"

#include <rpl/producer.h>

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>

namespace Ff {

TaskSinkDownload::TaskSinkDownload(
	not_null<Data::Session*> data,
	TaskNaming naming,
	Options options,
	Callbacks callbacks)
: _data(data)
, _naming(std::move(naming))
, _options(std::move(options))
, _callbacks(std::move(callbacks))
, _progressTimer([=] {
	if (_callbacks.onProgress) {
		_callbacks.onProgress(progress());
	}
})
, _stallTimer([=] {
	checkStalls();
}) {
	if (_options.stallTimeout > 0) {
		_stallTimer.callEach(5000);
	}

	// 重跑：一次性把"已经成功下过"的消息拉进内存。
	// 逐条查 SQL 的话，三万条任务就是三万次 round-trip。
	if (_options.store) {
		for (auto &key : _options.store->succeededMessages(_options.taskKey)) {
			_succeeded.insert(std::move(key));
		}
	}

	// 进度 / 完成 / 失败推的是同一个流，事件本身分不出是哪种，
	// 所以统一进 handleXxxProgress 里看实时状态。文档和照片是两条独立的流。
	_data->documentLoadProgress()
		| rpl::on_next([=](not_null<DocumentData*> document) {
			handleDocumentProgress(document);
		}, _lifetime);

	_data->photoLoadProgress()
		| rpl::on_next([=](not_null<PhotoData*> photo) {
			handlePhotoProgress(photo);
		}, _lifetime);
}

TaskSinkDownload::~TaskSinkDownload() {
	cancel();
}

void TaskSinkDownload::addBatch(std::vector<not_null<HistoryItem*>> items) {
	if (_cancelled) {
		return;
	}
	_drainedFired = false;

	for (const auto &item : items) {
		const auto media = item->media();
		const auto document = media ? media->document() : nullptr;
		const auto photo = media ? media->photo() : nullptr;
		if (!document && !photo) {
			// 纯文字 / 不支持的类型：没有可落盘的内容。
			// 单独计数交给上层显示"跳过 N 条"，不要假装下完了。
			++_skipped;
			continue;
		}

		auto entry = Entry(item);
		entry.document = document;
		entry.photo = photo;
		entry.view = ToMessageView(item, _data.get());

		// 重跑：这条已经成功下过就跳过。
		// 不跳的话会再下一遍，而 UniqueIn() 遇到同名会生成 `xxx_1.ext`。
		if (!_succeeded.empty()
			&& _succeeded.find(std::make_pair(
				entry.view.chatId,
				entry.view.messageId)) != _succeeded.end()) {
			++_alreadyDone;
			continue;
		}

		// 照片的字节数要等大图加载完才知道准确值，这里先用服务端声明的
		// 尺寸估一个。估不出来（0）就不计入 bytesTotal，结算时按实际文件大小补。
		entry.size = document
			? qint64(document->size)
			: qint64(photo->imageByteSize(Data::PhotoSize::Large));

		++_progress.itemsTotal;
		_progress.bytesTotal += entry.size;

		// 被回复的那条消息 —— 只有 `{replyContent}` / `{replyTime}` 用它。
		//
		// 原版那两个占位符取的是**被回复消息**的正文和时间，`MessageView.reply`
		// 只是开关（判"这条频道帖子有没有评论串"）。所以这里要把被回复那条
		// 也翻成 MessageView；查不到（没加载 / 已删除）就传 nullptr，
		// 占位符照原版规则展开成空串。
		auto replyView = MessageView();
		auto replyPtr = static_cast<const MessageView*>(nullptr);
		if (const auto replyTo = item->replyToFullId(); replyTo.msg.bare) {
			if (const auto replied = _data->message(replyTo)) {
				replyView = ToMessageView(replied, _data.get());
				replyPtr = &replyView;
			}
		}

		const auto folder = _naming.folder(replyPtr, entry.view);
		if (folder.isEmpty()) {
			// saveFolder 为空 = 任务参数非法。单条记失败，不中断整批。
			settle(entry, false, QStringLiteral("保存目录为空"));
			continue;
		}
		if (!QDir().mkpath(folder)) {
			settle(entry, false, QStringLiteral("无法创建目录"));
			continue;
		}

		auto name = _naming.fileName(entry.view);
		if (name.isEmpty()) {
			name = QStringLiteral("unnamed");
		}
		name = FileName::UniqueIn(folder, name, &_reserved);
		entry.path = folder + QLatin1Char('/') + name;

		_queue.push_back(std::move(entry));
	}

	notifyProgress();
	pump();
}

void TaskSinkDownload::cancel() {
	if (_cancelled) {
		return;
	}
	_cancelled = true;
	_stallTimer.cancel();
	_progressTimer.cancel();

	// **先把 _active 搬空，再挨个 cancel()** —— 顺序反了就是野指针。
	//
	// `DocumentData::cancel()` → `Session::documentLoadDone()` →
	// `_documentLoadProgress.fire_copy()`，而 `fire_copy` 是**同步**的，
	// 于是我们的 `handleDocumentProgress()` 会在这一行里就跑起来，并且
	// `_active.erase()`。如果此时正用 range-for 遍历 `_active`，迭代器当场
	// 失效，下一圈拿到的就是已经移动/销毁的 Entry —— 真机表现是
	// "点暂停/停止偶发闪退"，或者 cancel 到一半就断了（剩下的还在下）。
	//
	// `checkStalls()` 早就是这么做的（先 erase 再 cancel），这里对齐。
	auto documents = std::vector<not_null<DocumentData*>>();
	auto photos = std::vector<not_null<PhotoData*>>();
	for (const auto &entry : _active) {
		if (entry.document) {
			documents.push_back(entry.document);
		} else if (entry.photo) {
			photos.push_back(entry.photo);
		}
	}
	_active.clear();
	_queue.clear();
	_parked.clear();
	_reserved.clear();

	// 先掐订阅再 cancel：这一轮不该再产生结算/进度回调（暂停不是"失败"，
	// 不该往明细表里写一堆"已取消"）。`FileLoader::cancel()` 会自己把
	// 半截文件 `_file.remove()` 掉，所以目录里不会留垃圾，重跑也不会因为
	// 同名文件被 `UniqueIn()` 顶成 `xxx_1.ext`。
	_lifetime.destroy();

	for (const auto &document : documents) {
		document->cancel();
	}
	for (const auto &photo : photos) {
		photo->cancel();
	}
}

TaskProgress TaskSinkDownload::progress() const {
	auto result = _progress;
	auto done = _settledBytes;
	for (const auto &entry : _active) {
		done += entry.offset;
	}
	result.bytesDone = done;
	return result;
}

bool TaskSinkDownload::wantsMore() const {
	return !_cancelled
		&& (int(_queue.size() + _parked.size()) < _options.queueHighWater);
}

bool TaskSinkDownload::hungry() const {
	return !_cancelled
		&& (int(_queue.size() + _parked.size()) < _options.queueLowWater);
}

bool TaskSinkDownload::drained() const {
	return _queue.empty() && _active.empty() && _parked.empty();
}

int TaskSinkDownload::skipped() const {
	return _skipped;
}

int TaskSinkDownload::alreadyDone() const {
	return _alreadyDone;
}

void TaskSinkDownload::pump() {
	if (_pumping || _cancelled) {
		return;
	}
	_pumping = true;
	while (int(_active.size()) < _options.maxParallel && !_queue.empty()) {
		auto entry = std::move(_queue.front());
		_queue.pop_front();
		if (mediaBusy(entry)) {
			// 同一份媒体已经在下了，先挂起。等那条结算完由 unpark() 放回来。
			_parked.push_back(std::move(entry));
			continue;
		}
		beginEntry(std::move(entry));
	}
	_pumping = false;
	checkDrained();
}

bool TaskSinkDownload::mediaBusy(const Entry &entry) const {
	for (const auto &active : _active) {
		if (entry.document && active.document == entry.document) {
			return true;
		}
		if (entry.photo && active.photo == entry.photo) {
			return true;
		}
	}
	return false;
}

void TaskSinkDownload::unpark() {
	if (_parked.empty()) {
		return;
	}
	auto rest = std::deque<Entry>();
	for (auto &entry : _parked) {
		if (mediaBusy(entry)) {
			rest.push_back(std::move(entry));
		} else {
			// 追加到队尾：会打乱"消息顺序"，但正确性优先 ——
			// 同一条消息的两次落盘谁先谁后不影响结果。
			_queue.push_back(std::move(entry));
		}
	}
	_parked = std::move(rest);
}

void TaskSinkDownload::beginEntry(Entry entry) {
	if (entry.document) {
		entry.offset = entry.document->loadOffset();
	} else if (entry.photo) {
		entry.offset = entry.photo->loadOffset();
	}
	// startedAt 要落库给明细页显示，必须是 wall clock。
	// lastActivity 只用来判超时，用单调时钟（crl::now）才对 ——
	// 系统时间被改的时候单调时钟不会跳，超时判断才稳。
	entry.startedAt = QDateTime::currentMSecsSinceEpoch();
	entry.lastActivity = crl::now();
	_active.push_back(std::move(entry));

	auto &added = _active.back();
	if (added.document) {
		added.document->save(
			Data::FileOrigin(added.item->fullId()),
			added.path,
			LoadFromCloudOrLocal,
			false);

		// 文档已经在缓存里时 save() 是同步拷贝（data_document.cpp 的 loaded(true)
		// 分支），返回时 loading() 已经是 false，之后不会再有任何进度事件 ——
		// 必须立刻结算，否则这一条会永远挂在 _active 里，drained() 永远不成立。
		if (!added.document->loading()) {
			handleDocumentProgress(added.document);
		}
	} else if (added.photo) {
		// PhotoData 没有 save(toFile)，只能"先加载进缓存，再 saveToFile()"。
		// media view 必须在这里持住：下载过程中别处可能把它换掉。
		added.photoMedia = added.photo->activeMediaView();
		if (!added.photoMedia) {
			added.photoMedia = added.photo->createMediaView();
		}
		added.photo->load(
			Data::FileOrigin(added.item->fullId()),
			LoadFromCloudOrLocal,
			true);

		// 同文档：已经在缓存里时 load() 什么都不做，不会有进度事件。
		if (!added.photo->loading()) {
			handlePhotoProgress(added.photo);
		}
	}
}

void TaskSinkDownload::handleDocumentProgress(
		not_null<DocumentData*> document) {
	for (auto i = 0; i != int(_active.size()); ++i) {
		auto &entry = _active[i];
		if (entry.document != document) {
			continue;
		}

		entry.offset = document->loadOffset();
		entry.lastActivity = crl::now();
		if (document->loading()) {
			notifyProgress();
			return;
		}

		// loading 变 false 有三种可能：下完了、被取消了、失败了。
		// 事件分不出来，只能看 cancelled 标记和目标文件。
		const auto cancelled = document->cancelled();
		const auto info = QFileInfo(entry.path);
		const auto saved = info.exists() && (info.size() > 0);

		auto finished = std::move(entry);
		_active.erase(_active.begin() + i);

		if (saved && !cancelled) {
			_settledBytes += finished.size;
			settle(finished, true, QString());
		} else {
			settle(
				finished,
				false,
				cancelled
					? QStringLiteral("已取消")
					: QStringLiteral("落盘失败"));
		}

		pump();
		notifyProgress();
		return;
	}
}

void TaskSinkDownload::handlePhotoProgress(not_null<PhotoData*> photo) {
	for (auto i = 0; i != int(_active.size()); ++i) {
		auto &entry = _active[i];
		if (entry.photo != photo) {
			continue;
		}

		entry.offset = photo->loadOffset();
		entry.lastActivity = crl::now();
		if (photo->loading()) {
			notifyProgress();
			return;
		}

		// 和文档一样：loading 变 false 有三种可能。照片多一道 ——
		// 加载"成功"之后还得真的写盘成功，saveToFile() 自己返回 bool。
		const auto cancelled = photo->cancelled();
		const auto saved = !cancelled
			&& entry.photoMedia
			&& entry.photoMedia->saveToFile(entry.path);

		auto finished = std::move(entry);
		_active.erase(_active.begin() + i);

		if (saved) {
			// 服务端声明的尺寸可能和真实文件不一致，以磁盘上的为准。
			const auto info = QFileInfo(finished.path);
			if (info.exists() && info.size() > 0) {
				finished.size = info.size();
			}
			_settledBytes += finished.size;
			settle(finished, true, QString());
		} else {
			settle(
				finished,
				false,
				cancelled
					? QStringLiteral("已取消")
					: QStringLiteral("落盘失败"));
		}

		pump();
		notifyProgress();
		return;
	}
}

void TaskSinkDownload::settle(
		const Entry &entry,
		bool success,
		const QString &remark) {
	if (success) {
		++_progress.itemsSuccess;
	} else {
		++_progress.itemsFailed;
	}

	auto record = DownloadHistoryEntry();
	record.taskKey = _options.taskKey;
	record.fileId = 0; // 缺口：MessageView::fileId 是 int，装不下 DocumentId(uint64)
	record.messageId = entry.view.messageId;
	record.messageTime = entry.view.dateSeconds;
	record.fileType = entry.view.mediaType;
	record.fileSize = entry.size;
	record.startTime = entry.startedAt;
	record.endTime = QDateTime::currentMSecsSinceEpoch();
	record.filePath = entry.path;
	record.chatId = entry.view.chatId;
	record.threadId = entry.view.threadId;
	record.status = success
		? DownloadStatus::Success
		: DownloadStatus::Failed;
	record.remark = remark;
	record.createdAt = QDateTime::currentMSecsSinceEpoch();

	if (_callbacks.onEntry) {
		_callbacks.onEntry(record);
	}

	// 媒体空出来了，把挂起的条目放回队列再开下一批。
	// 这里不 return 任何东西：settle 的调用方（进度回调 / 超时检查）后面
	// 本来就会 pump()，这里多做一次也无害（_pumping 只在 pump 内部为真）。
	unpark();
}

void TaskSinkDownload::checkStalls() {
	if (_cancelled || _options.stallTimeout <= 0) {
		return;
	}
	const auto now = crl::now();
	auto any = false;
	for (auto i = int(_active.size()); i != 0; --i) {
		auto &entry = _active[i - 1];
		if (now - entry.lastActivity <= _options.stallTimeout) {
			continue;
		}
		auto finished = std::move(entry);
		_active.erase(_active.begin() + (i - 1));
		// 先 cancel 再结算：cancel 会再推一次流事件，但那时 _active 里
		// 已经没有这一条了，handleXxxProgress 会直接跳过，不会重复结算。
		if (finished.document) {
			finished.document->cancel();
		} else if (finished.photo) {
			finished.photo->cancel();
		}
		settle(finished, false, QStringLiteral("下载超时"));
		any = true;
	}
	if (any) {
		pump();
		notifyProgress();
	}
}

void TaskSinkDownload::notifyProgress() {
	if (_cancelled) {
		return;
	}
	if (_progressTimer.isActive()) {
		return;
	}
	_progressTimer.callOnce(250);
}

void TaskSinkDownload::checkDrained() {
	if (_drainedFired) {
		return;
	}
	if (!_queue.empty() || !_active.empty() || !_parked.empty()) {
		return;
	}
	_drainedFired = true;
	_stallTimer.cancel();
	if (_callbacks.onDrained) {
		_callbacks.onDrained();
	}
}

} // namespace Ff
