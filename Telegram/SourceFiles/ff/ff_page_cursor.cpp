/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_page_cursor.h"

namespace Ff {

PageCursor PlanNextPage(
		std::int64_t oldestId,
		int pageCount,
		int skippedBefore,
		std::int64_t oldestDateSeconds,
		std::int64_t fromMillis) {
	auto result = PageCursor();

	// 1. 空页：HistoryViewer 给了个空 slice，说明这一段确实没有消息了。
	//    注意"还没加载完"也表现为空 slice，但那种情况 skippedBefore 一定是 -1，
	//    调用方要先把"等下一次发射"和"真的空了"分开 —— 见 TaskSource::handleSlice。
	if (pageCount <= 0) {
		result.done = true;
		return result;
	}

	// 2. 到顶：前面一条都没有了。
	if (skippedBefore == 0) {
		result.done = true;
		return result;
	}

	// 3. 时间窗：消息按 id 倒序翻，id 顺序在同会话内与时间顺序一致，
	//    所以本页最老一条已经比窗口起点更老时，后面全部更老，不用再翻。
	if (fromMillis > 0 && oldestDateSeconds * 1000 < fromMillis) {
		result.done = true;
		result.windowReached = true;
		return result;
	}

	// 4. id 用尽。
	//    正段最老就是 id 1。**migrated 段是负数**（`msgId - ServerMaxMsgId`），
	//    不能在这里判 —— 那一段的尽头由 skippedBefore == 0 收场。
	//    早期写的是 `oldestId <= 1`，接上合并视图之后负数会立刻被误判成"到底了"，
	//    老群那半段一条都下不到。
	if (oldestId == 1) {
		result.done = true;
		return result;
	}

	// 5. 下一页从本页最老一条的前一条开始。
	//    传 oldestId - 1 而不是 oldestId，是为了不重复处理这一条：
	//    HistoryViewer(aroundId, N, 0) 的 slice 只覆盖 id <= aroundId。
	result.nextAroundId = oldestId - 1;
	return result;
}

} // namespace Ff
