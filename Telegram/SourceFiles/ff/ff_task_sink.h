/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"
#include "ff/ff_task_record.h"

#include <vector>

class HistoryItem;

namespace Ff {

// sink 的共同接口：把 source 交来的一批消息"消费掉"。
//
// 下载 / 转发 / 发送 三种下游的差别全在 addBatch() 内部，
// TaskRunner 只关心四件事：还能不能收（背压）、收完了没（drained）、
// 进度、以及跳过/已完成计数。所以这里只抽这几个方法，
// 不抽"怎么发请求" —— 那三种下游长得完全不一样。
//
// 没有抽 onEntry 回调：下载明细是 DownloadHistoryEntry，转发是
// ForwardHistoryEntry，字段和表都不同。各自在自己的 Options/Callbacks 里带，
// 由 TaskRunner 分别接住再落库。
class TaskSink {
public:
	virtual ~TaskSink() = default;

	// 自驱动 sink 的起点。
	//
	// 下载 / 转发的数据来自历史消息，靠 addBatch() 被动喂；发送的数据来自
	// 本地文件系统，没有 HistoryItem 可翻，只能由 sink 自己推进。
	// TaskRunner 对发送任务不建 source，直接调这个。
	// 默认空实现 —— 下载 / 转发不需要。
	virtual void begin() {
	}

	// 收一批（直接来自 TaskSource::onBatch 的回调参数）。
	virtual void addBatch(std::vector<not_null<HistoryItem*>> items) = 0;

	virtual void cancel() = 0;

	[[nodiscard]] virtual TaskProgress progress() const = 0;

	// 还能再收：队列没到高水位。
	[[nodiscard]] virtual bool wantsMore() const = 0;

	// 队列已经掉到低水位以下，可以恢复翻页了。
	[[nodiscard]] virtual bool hungry() const = 0;

	[[nodiscard]] virtual bool drained() const = 0;

	// 因为没有可消费内容而被跳过的条数。
	[[nodiscard]] virtual int skipped() const = 0;

	// 因为历史明细里已经成功过而跳过的条数（重跑才有）。
	[[nodiscard]] virtual int alreadyDone() const = 0;

};

} // namespace Ff
