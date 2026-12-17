/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <cstdint>

namespace Ff {

// 翻页游标的推进结果。
struct PageCursor {
	// 下一页的 aroundId；done 为真时无意义。
	std::int64_t nextAroundId = 0;

	// 不用再翻了。
	bool done = false;

	// done 的原因是"撞到时间窗起点"，而不是"翻到头"。
	// 只用于日志和看板文案，不参与控制流。
	bool windowReached = false;
};

// 根据一页内容决定下一页从哪开始 —— 纯函数，没有任何 tdesktop 依赖，
// 所以能直接进 ff/tests 的独立自检。
//
// 参数：
//   oldestId          本页最老一条的 id（从 SparseIdsSlice[0] 取）。
//   pageCount         本页条数。
//   skippedBefore     本页之前还有多少条更老的；-1 表示"还不知道"。
//                     直接来自 SparseIdsSlice::skippedBefore()：
//                     有值且为 0 = 已经到顶，nullopt = 服务端还没确认。
//   oldestDateSeconds 本页最老一条的时间（秒），pageCount 为 0 时忽略。
//   fromMillis        时间窗起点（毫秒），0 = 不限。
//
// 规则按顺序命中，第一条成立就返回：
//   1. pageCount <= 0                    → done（这一页什么都没有，再翻也没用）
//   2. skippedBefore == 0                → done（到顶）
//   3. fromMillis > 0 且最老一条更老      → done + windowReached
//   4. oldestId <= 1                     → done（id 用尽）
//   5. 其余                              → nextAroundId = oldestId - 1
//
// 第 3 条用严格小于：tg-ff 的时间窗是闭区间，date == from 的消息要保留。
[[nodiscard]] PageCursor PlanNextPage(
	std::int64_t oldestId,
	int pageCount,
	int skippedBefore,
	std::int64_t oldestDateSeconds,
	std::int64_t fromMillis);

} // namespace Ff
