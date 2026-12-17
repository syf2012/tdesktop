/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "base/timer.h"
#include "ff/ff_task_naming.h"
#include "ff/ff_task_record.h"
#include "ff/ff_task_sink.h"

#include <rpl/lifetime.h>

#include <QtCore/QString>

#include <deque>
#include <set>
#include <utility>
#include <vector>

class DocumentData;
class HistoryItem;
class PhotoData;

namespace Data {
class PhotoMedia;
class Session;
} // namespace Data

namespace Ff {

class TaskStore;

// 把 TaskSource 交过来的一批消息变成"文件落到磁盘"，并把每条的结果报上去。
//
// ## 为什么不用自己的线程
// `DocumentData::save(origin, toFile, ...)` 本身就是异步的（内部 `mtpFileLoader`），
// 进度通过 `Data::Session::documentLoadProgress()` 这个流推回来。所以这里只需要：
//   收批 → 排进队列 → 同时开 N 条 save() → 等流事件 → 结算 → 再开下一条。
// 起线程反而要把 UI 相关的数据层搬来搬去，得不偿失。
//
// ## 怎么判"这条下完了"
// 数据层把"进度 / 完成 / 失败"三种情况推的是**同一个流**，事件本身分不出成败，
// 所以结算时看三样：
//   1. `document->loading()` 变 false —— 不再有 I/O 了；
//   2. `document->cancelled()` —— 被取消（包括超时我们自己取消的）；
//   3. 目标文件存不存在、大小是否 > 0。
// 三者合起来才能区分"下完了"和"失败了"。
//
// ## 背压
// `wantsMore()` 给 TaskSource 用：队列超过 queueHighWater 就 `source->pause()`，
// 掉到 queueLowWater 以下再 `resume()`。没有这个，翻页器会把几万条消息
// 一口气全塞进内存。
//
// ## 文档和照片走两条链
// 文档：`DocumentData::save(origin, toFile, ...)`，内部 `mtpFileLoader`，
// 进度从 `Data::Session::documentLoadProgress()` 回来。
//
// 照片：`PhotoData` 没有 `save(toFile)`。官方落盘路径是
// `PhotoData::load()` 先把大图拉进缓存，加载完再
// `activeMediaView()->saveToFile(path)`（同步写盘）。
// 进度从 `Data::Session::photoLoadProgress()` 回来，形状和文档那条一样。
// 所以两条链共用同一套 Entry / pump / settle，只有"怎么发起"和"怎么结算"不同。
//
// 纯文字消息（没有 media）会被 `addBatch()` 跳过并记进 `skipped()` ——
// 上层要把它显示成"跳过 N 条"，而不是假装全下完了。
class TaskSinkDownload final : public TaskSink {
public:
	struct Options {
		// 任务 key，写进 DownloadHistoryEntry。
		QString taskKey;

		// 同时进行的下载条数。
		int maxParallel = 3;

		// 队列水位。超过 high 让翻页器停，低于 low 再放。
		int queueHighWater = 200;
		int queueLowWater = 50;

		// 单条多久没有任何进展就判超时。0 = 不判。
		crl::time stallTimeout = 120000;

		// 重跑时跳过明细表里已 Success 的消息。nullptr = 不跳过（第一次跑）。
		//
		// 不跳过的话，重跑会把同一批文件再下一次，而 FileName::UniqueIn()
		// 遇到同名会生成 `xxx_1.ext` —— 磁盘上直接多一份副本。
		TaskStore *store = nullptr;
	};

	struct Callbacks {
		// 聚合进度，节流后推（默认 250ms 一次）。
		Fn<void(const TaskProgress &)> onProgress;

		// 每一条文件结算（成功或失败）都会推一次，上层拿它落 ff_task_download_his。
		Fn<void(const DownloadHistoryEntry &)> onEntry;

		// 队列和进行中都空了。
		Fn<void()> onDrained;
	};

	TaskSinkDownload(
		not_null<Data::Session*> data,
		TaskNaming naming,
		Options options,
		Callbacks callbacks);
	~TaskSinkDownload();

	TaskSinkDownload(const TaskSinkDownload &) = delete;
	TaskSinkDownload &operator=(const TaskSinkDownload &) = delete;

	// 收一批（直接来自 TaskSource::onBatch 的回调参数）。
	void addBatch(std::vector<not_null<HistoryItem*>> items) override;

	void cancel() override;

	[[nodiscard]] TaskProgress progress() const override;

	// 还能再收：队列没到高水位。翻页器拿它决定 pause/resume。
	[[nodiscard]] bool wantsMore() const override;

	// 队列已经掉到低水位以下。上层拿它决定"可以恢复翻页了"。
	//
	// 和 wantsMore() 是两条线，不能合成一个：wantsMore 是"别把队列塞爆"的
	// 上限闸，hungry 是"消化得差不多了"的下限闸。合成一条会出现
	// "200 满 → 199 又恢复 → 200 满"的抖动。
	[[nodiscard]] bool hungry() const override;

	[[nodiscard]] bool drained() const override;

	// 因为没有任何可落盘内容而被跳过的消息条数（纯文字消息）。
	[[nodiscard]] int skipped() const override;

	// 因为明细表里已经成功下过而跳过的条数（重跑才有）。
	[[nodiscard]] int alreadyDone() const override;

private:
	struct Entry {
		// document / photo 二选一，至少有一个。item 是 not_null，
		// 没有默认构造，所以必须显式给。
		explicit Entry(not_null<HistoryItem*> item)
		: item(item) {
		}

		not_null<HistoryItem*> item;
		DocumentData *document = nullptr;
		PhotoData *photo = nullptr;

		// 照片加载完之后要靠它 saveToFile()。必须在这里持住 shared_ptr ——
		// 下载过程中 media view 有可能被别处换掉，临时拿会拿到空。
		std::shared_ptr<Data::PhotoMedia> photoMedia;

		MessageView view;
		QString path;
		qint64 size = 0;
		qint64 offset = 0;
		qint64 startedAt = 0;
		qint64 lastActivity = 0;
	};

	void pump();
	void beginEntry(Entry entry);

	// 这条 Entry 的媒体是不是正被别的 Entry 下载着。
	//
	// `DocumentData::save()` 对同一个 document 是**单飞**的：loader 已经在跑时
	// 再调一次 save()，它只做 `_loader->setFileName(toFile)` —— 把同一个下载
	// 改道到新路径（data_document.cpp:1276）。所以同一份媒体同时开两条，
	// 第一条的文件根本不会被写出来（判"落盘失败"），第二条因为
	// handleXxxProgress 命中第一条就 return，永远拿不到事件，只能等超时。
	[[nodiscard]] bool mediaBusy(const Entry &entry) const;

	// 把挂起的条目放回队列（媒体空出来之后）。
	void unpark();

	void handleDocumentProgress(not_null<DocumentData*> document);
	void handlePhotoProgress(not_null<PhotoData*> photo);
	void settle(const Entry &entry, bool success, const QString &remark);
	void checkStalls();
	void notifyProgress();
	void checkDrained();

	const not_null<Data::Session*> _data;
	TaskNaming _naming;
	const Options _options;
	const Callbacks _callbacks;

	rpl::lifetime _lifetime;
	base::Timer _progressTimer;
	base::Timer _stallTimer;

	std::deque<Entry> _queue;
	std::vector<Entry> _active;

	// 媒体还在下载、暂时不能开的那几条。见 mediaBusy() 的注释。
	// drained() 必须把它算进去，否则会一边挂着条目一边宣布跑完了。
	std::deque<Entry> _parked;

	// (chatId, messageId) 已经成功下过的消息。构造时一次性从明细表加载。
	// 用 pair 而不是单个 messageId：不同会话的 messageId 会撞。
	std::set<std::pair<qint64, qint64>> _succeeded;

	// 本任务里已经认领、但还没落盘的文件路径（小写）。
	//
	// 只靠磁盘上有没有来判重是不够的：条目是**先整页排进队列**再慢慢落盘的，
	// 同页两个消息算出同一个文件名时，两次 UniqueIn 都会看到"磁盘上还没有"，
	// 于是拿到同一个路径，后落盘的静默覆盖前一个，两条还都记成功。
	std::set<QString> _reserved;

	TaskProgress _progress;
	qint64 _settledBytes = 0;
	int _skipped = 0;
	int _alreadyDone = 0;
	bool _pumping = false;
	bool _cancelled = false;
	bool _drainedFired = false;

};

} // namespace Ff
