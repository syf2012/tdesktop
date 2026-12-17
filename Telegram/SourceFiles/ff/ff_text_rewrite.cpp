/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_text_rewrite.h"

#include "ff/ff_xlsx_reader.h"

#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QRandomGenerator>

#include <algorithm>

namespace Ff {
namespace {

// 闭开区间 [start, end)。对应原版 `RichTextServiceCallback`。
struct Range {
	int start = 0;
	int end = 0;

	[[nodiscard]] bool valid() const {
		return (start >= 0) && (end > start);
	}
};

// 一次替换：把 [start, end) 换成 `with`（nullptr = 删掉这段）。
struct Edit {
	int start = 0;
	int end = 0;
	const RewrittenText *with = nullptr;
};

[[nodiscard]] bool Overlaps(
		int aStart,
		int aEnd,
		int bStart,
		int bEnd) {
	return (std::max(aStart, bStart) < std::min(aEnd, bEnd));
}

[[nodiscard]] bool IsSet(const QString &value) {
	return !value.trimmed().isEmpty();
}

[[nodiscard]] QString Pick(const std::vector<QString> &candidates) {
	if (candidates.empty()) {
		return QString();
	}
	const auto index = QRandomGenerator::global()->bounded(
		int(candidates.size()));
	return candidates[index];
}

[[nodiscard]] std::vector<QString> NonBlank(const QJsonArray &raw) {
	auto result = std::vector<QString>();
	result.reserve(raw.size());
	for (const auto &value : raw) {
		const auto text = value.toString();
		if (!text.trimmed().isEmpty()) {
			result.push_back(text);
		}
	}
	return result;
}

[[nodiscard]] RewrittenText Copy(const RewrittenText &source) {
	return source;
}

// 只有 `TextUrl`（带文字的按钮）参与"吞并"，裸 `Url` 不吞。
// 原版 `checkTdApiTextEntity`，和下面丢弃链接用的 `IsLink` 覆盖面不同 —— 照抄。
[[nodiscard]] bool IsTextUrl(const TextEntity &entity) {
	return (entity.kind == TextEntity::Kind::TextUrl);
}

// 丢弃链接时两种都算。原版 `checkTdApiTextEntity2`。
[[nodiscard]] bool IsLink(const TextEntity &entity) {
	return (entity.kind == TextEntity::Kind::Url)
		|| (entity.kind == TextEntity::Kind::TextUrl);
}

// 按起点排序后合并重叠**以及相接**的区间。原版 `listList`。
//
// "相接"（`next.start <= cur.end`）也算一个区间：两个相邻的链接按钮会被
// 合成一次替换，替换文本只出现一次。这不是 bug。
[[nodiscard]] std::vector<Range> MergeOverlapping(std::vector<Range> ranges) {
	if (ranges.empty()) {
		return ranges;
	}
	std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) {
		return a.start < b.start;
	});
	auto merged = std::vector<Range>();
	merged.reserve(ranges.size());
	auto current = ranges.front();
	for (auto i = 1; i != int(ranges.size()); ++i) {
		const auto &next = ranges[i];
		if (next.start <= current.end) {
			current.end = std::max(current.end, next.end);
		} else {
			merged.push_back(current);
			current = next;
		}
	}
	merged.push_back(current);
	return merged;
}

// 把区间向两边扩张，吞掉所有与之重叠的 `TextUrl` 实体，直到不再变化。
// 原版 `resolveiIIIIIiIII2`。
//
// 必须迭代：吞并之后区间变长，可能又压到另一个按钮上，一轮就收工会漏。
[[nodiscard]] Range ExpandOverLinks(
		const std::vector<TextEntity> &entities,
		int start,
		int end) {
	auto from = start;
	auto to = end;
	auto grew = false;
	do {
		grew = false;
		for (const auto &entity : entities) {
			if ((entity.length <= 0) || !IsTextUrl(entity)) {
				continue;
			}
			const auto entityFrom = entity.offset;
			const auto entityTo = entity.offset + entity.length;
			if (!Overlaps(entityFrom, entityTo, from, to)) {
				continue;
			}
			const auto nextFrom = std::min(from, entityFrom);
			const auto nextTo = std::max(to, entityTo);
			if ((nextFrom != from) || (nextTo != to)) {
				from = nextFrom;
				to = nextTo;
				grew = true;
			}
		}
	} while (grew);
	return { from, to };
}

// 把一批替换应用到正文上，同时把**没被替换的实体**重新排好。
// 原版 `formattedTextAndMore4` —— 整个模块最容易写错的一个方法。
//
// 逐条按起点**降序**应用。降序不是讲究：每条替换用的都是原始坐标，
// 替换一次正文长度就变了；从右往左应用时，每次替换只影响它右边的字符，
// 左边那些还没应用的坐标始终有效。
//
// 对每条替换：起点终点先钳到当前串长度，空区间跳过；删旧区间插新文本，
// 记 `delta = 新长度 - 旧长度`。然后遍历现有实体：
//   1. 完全在替换点之前 → 原样保留（不复制，直接复用）
//   2. 完全在之后 → 整体平移 delta
//   3. 跨界的链接实体 → 整条丢弃（文本都换了，url 载荷留着就是错的）
//   4. 跨界的其它实体 → 拆成头尾两段（头留原偏移，尾落在区间起点 + 新文本长度）
// 最后把**替换文本自带的实体**按 `区间起点 + 各自偏移` 落进来。
//
// 每次循环都用**当前**的字符串和**当前**的实体列表，不是最初的正文 ——
// 否则右边那些替换已经平移过的偏移会被二次位移。
[[nodiscard]] RewrittenText ApplyEdits(
		const RewrittenText &base,
		std::vector<Edit> edits) {
	auto text = base.text;
	auto entities = base.entities;
	std::stable_sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) {
		return a.start > b.start;
	});
	for (const auto &edit : edits) {
		const auto from = std::clamp(edit.start, 0, int(text.size()));
		const auto to = std::clamp(edit.end, 0, int(text.size()));
		if (to <= from) {
			continue;
		}
		const auto removed = to - from;
		text.remove(from, removed);

		auto inserted = QString();
		auto insertedEntities = std::vector<TextEntity>();
		if (edit.with) {
			inserted = edit.with->text;
			insertedEntities = edit.with->entities;
			text.insert(from, inserted);
		}
		const auto insertedLength = int(inserted.size());
		const auto delta = insertedLength - removed;

		auto next = std::vector<TextEntity>();
		next.reserve(entities.size() + insertedEntities.size());
		for (const auto &entity : entities) {
			const auto entityFrom = entity.offset;
			const auto entityTo = entity.offset + entity.length;
			if (entityTo <= from) {
				next.push_back(entity);
				continue;
			}
			if (entityFrom >= to) {
				auto shifted = entity;
				shifted.offset += delta;
				next.push_back(std::move(shifted));
				continue;
			}
			if (IsLink(entity)) {
				continue;
			}
			const auto head = std::max(0, from - entityFrom);
			if (head > 0) {
				auto piece = entity;
				piece.length = head;
				next.push_back(std::move(piece));
			}
			const auto tail = std::max(0, entityTo - to);
			if (tail > 0) {
				auto piece = entity;
				piece.offset = from + insertedLength;
				piece.length = tail;
				next.push_back(std::move(piece));
			}
		}
		for (const auto &entity : insertedEntities) {
			auto shifted = entity;
			shifted.offset += from;
			next.push_back(std::move(shifted));
		}
		entities = std::move(next);
	}
	return { text, SanitizeEntities(text, std::move(entities)) };
}

// 把所有 URL / TextUrl 实体合并成连续区段后整段替换。
// 原版 `resolveTdApiFormattedText`。`with` 为空 = 删掉这些区段。
[[nodiscard]] RewrittenText ReplaceLinks(
		const RewrittenText &base,
		const RewrittenText *with) {
	if (base.entities.empty()) {
		return base;
	}
	auto ranges = std::vector<Range>();
	ranges.reserve(base.entities.size());
	for (const auto &entity : base.entities) {
		if (!IsLink(entity)) {
			continue;
		}
		const auto range = Range{ entity.offset, entity.offset + entity.length };
		if (range.valid()) {
			ranges.push_back(range);
		}
	}
	if (ranges.empty()) {
		return base;
	}
	auto edits = std::vector<Edit>();
	for (const auto &range : MergeOverlapping(std::move(ranges))) {
		edits.push_back({ range.start, range.end, with });
	}
	return ApplyEdits(base, std::move(edits));
}

// 找出 `search` 的每次出现，每次连同与之重叠的 `TextUrl` 实体一起换成 `with`。
// 原版 `resolveTdApiFormattedText3` + `resolveiIIIIIiIII2`。
//
// 游标推进用 `max(吞并后的 end, 命中位置 + 搜索词长度)` —— 少了前者，
// 被吞进这次替换的链接实体尾部会再被当成一次新命中，一个链接被替换两遍。
[[nodiscard]] RewrittenText ReplaceAll(
		const RewrittenText &base,
		const QString &search,
		const RewrittenText &with) {
	if (search.isEmpty() || base.text.isEmpty()) {
		return base;
	}
	auto edits = std::vector<Edit>();
	auto from = 0;
	const auto length = int(base.text.size());
	const auto searchLength = int(search.size());
	while (from <= length - searchLength) {
		const auto at = int(base.text.indexOf(search, from));
		if (at < 0) {
			break;
		}
		const auto hit = ExpandOverLinks(base.entities, at, at + searchLength);
		edits.push_back({ hit.start, hit.end, &with });
		from = std::max(hit.end, at + searchLength);
	}
	if (edits.empty()) {
		return base;
	}
	return ApplyEdits(base, std::move(edits));
}

// 两段正文拼成一段，第二段的实体整体平移。原版 `formattedTextAndMore2`。
// 偏移量是 `左段文本长度 + 分隔符长度`。
[[nodiscard]] RewrittenText Concat(
		const RewrittenText &left,
		const QString &separator,
		const RewrittenText &right) {
	auto result = RewrittenText();
	result.text = left.text + separator + right.text;
	result.entities.reserve(left.entities.size() + right.entities.size());
	result.entities = left.entities;
	const auto shift = int(left.text.size() + separator.size());
	for (auto entity : right.entities) {
		entity.offset += shift;
		result.entities.push_back(std::move(entity));
	}
	return result;
}

} // namespace

bool TextRewriteOptions::active() const {
	return !override.isEmpty()
		|| stripLinks
		|| hasLinkReplacement
		|| !replacements.empty()
		|| IsSet(prefix)
		|| IsSet(suffix);
}

std::vector<TextEntity> SanitizeEntities(
		const QString &text,
		std::vector<TextEntity> entities) {
	const auto length = int(text.size());
	auto kept = std::vector<TextEntity>();
	kept.reserve(entities.size());
	for (auto &entity : entities) {
		if ((entity.offset >= 0)
			&& (entity.length > 0)
			&& (entity.offset + entity.length <= length)) {
			kept.push_back(std::move(entity));
		}
	}
	std::stable_sort(kept.begin(), kept.end(), [](const TextEntity &a, const TextEntity &b) {
		return a.offset < b.offset;
	});
	return kept;
}

TextRewriteConfig TextRewriteConfig::Parse(const QJsonObject &json) {
	auto result = TextRewriteConfig();
	result._removeLinkInfo = json.value(
		QStringLiteral("removeLinkInfo")).toBool();
	result._linkReplacements = NonBlank(
		json.value(QStringLiteral("replaceLinkText")).toArray());
	result._searchTerms = NonBlank(
		json.value(QStringLiteral("replaceTextFrom")).toArray());
	result._replaceTerms = NonBlank(
		json.value(QStringLiteral("replaceTextTo")).toArray());
	result._overrideFile = json.value(
		QStringLiteral("replaceAllTextFile")).toString();
	result._prefix = json.value(QStringLiteral("prefixText")).toString();
	result._suffix = json.value(QStringLiteral("suffixText")).toString();
	return result;
}

void TextRewriteConfig::load() {
	_overrides.clear();
	if (!IsSet(_overrideFile)) {
		return;
	}
	if (!QFileInfo::exists(_overrideFile)) {
		// 原版走 `Files.exists`，不存在就跳过整个读取。不报错 ——
		// 其它改写动作照常生效，比"整条任务发不出去"好。
		return;
	}
	auto rows = XlsxReader::ReadFirstColumn(_overrideFile);
	for (auto &row : rows) {
		row = row.trimmed();
		if (!row.isEmpty()) {
			_overrides.push_back(std::move(row));
		}
	}
}

bool TextRewriteConfig::empty() const {
	return !_removeLinkInfo
		&& _linkReplacements.empty()
		&& (_searchTerms.empty() || _replaceTerms.empty())
		&& !IsSet(_overrideFile)
		&& !IsSet(_prefix)
		&& !IsSet(_suffix);
}

TextRewriteOptions TextRewriteConfig::options() const {
	auto result = TextRewriteOptions();

	const auto override_ = Pick(_overrides);
	if (!override_.isEmpty()) {
		result.override = override_;
	}

	result.stripLinks = _removeLinkInfo;

	const auto link = Pick(_linkReplacements);
	if (!link.trimmed().isEmpty()) {
		result.linkReplacement = link;
		result.hasLinkReplacement = true;
	}

	// 搜索词与替换词**按下标配对**，取两边长度的较小值，任一侧空白就跳过这一对。
	const auto pairs = std::min(_searchTerms.size(), _replaceTerms.size());
	result.replacements.reserve(pairs);
	for (auto i = 0; i != int(pairs); ++i) {
		const auto &search = _searchTerms[i];
		const auto &to = _replaceTerms[i];
		if (IsSet(search) && IsSet(to)) {
			result.replacements.push_back({ search, to });
		}
	}

	if (IsSet(_prefix)) {
		result.prefix = _prefix;
	}
	if (IsSet(_suffix)) {
		result.suffix = _suffix;
	}
	return result;
}

int TextRewriteConfig::overrideCount() const {
	return int(_overrides.size());
}

RewrittenText RewriteText(
		const RewrittenText &source,
		const TextRewriteOptions &options) {
	// 第 1 步：整篇替换 —— 源文本连它的实体都不参与。
	if (!options.override.isEmpty()) {
		return { options.override, {} };
	}

	auto result = Copy(source);

	// 第 2 步：链接替换。配了但配的是空串 ⇒ 直接删掉链接文字。
	if (options.stripLinks || options.hasLinkReplacement) {
		const auto with = options.hasLinkReplacement
			? RewrittenText{ options.linkReplacement, {} }
			: RewrittenText();
		result = ReplaceLinks(result, options.hasLinkReplacement ? &with : nullptr);
	}

	// 第 3 步：逐词替换，按下标成对。
	for (const auto &pair : options.replacements) {
		if (pair.search.trimmed().isEmpty()) {
			continue;
		}
		result = ReplaceAll(result, pair.search, { pair.to, {} });
	}

	// 第 4 步：前缀 / 后缀，用 `\n` 拼。
	if (IsSet(options.prefix)) {
		result = Concat({ options.prefix, {} }, QStringLiteral("\n"), result);
	}
	if (IsSet(options.suffix)) {
		result = Concat(result, QStringLiteral("\n"), { options.suffix, {} });
	}

	// 第 5 步：收尾消毒。TDLib 对越界实体是直接报错的，这一步不是可选的清理。
	result.entities = SanitizeEntities(result.text, std::move(result.entities));
	return result;
}

} // namespace Ff
