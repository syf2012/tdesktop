/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_send_plan.h"

#include "ff/ff_xlsx_reader.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>

#include <algorithm>

namespace Ff {
namespace SendPlan {
namespace {

// 默认每组文件数。tg-ff 原版 getIntValue("ct") 缺省 0，这里按 1 兜底 ——
// 0 会让下面的 for 步长变成 0，直接死循环。
constexpr auto kDefaultGroupSize = 1;

[[nodiscard]] QStringList ListDefault(const QString &directory) {
	auto result = QStringList();
	auto dir = QDir(directory);
	const auto entries = dir.entryInfoList(
		QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
		QDir::NoSort);
	for (const auto &info : entries) {
		result.push_back(info.absoluteFilePath());
	}
	return result;
}

[[nodiscard]] std::vector<QString> ReadDefault(const QString &path) {
	// 读 xlsx 首个 sheet 的第一列，一行一个值。
	// 读失败（不存在 / 不是 xlsx / 没有 A 列）返回空表 —— 空文案意味着
	// "没有文案"，比"整个任务发不出去"好，和 tg-ff 里读表失败的处理一致。
	return XlsxReader::ReadFirstColumn(path);
}

[[nodiscard]] bool IsDirectory(const QString &path) {
	return QFileInfo(path).isDir();
}

[[nodiscard]] bool IsFile(const QString &path) {
	return QFileInfo(path).isFile();
}

[[nodiscard]] QString FileName(const QString &path) {
	return QFileInfo(path).fileName();
}

[[nodiscard]] qint64 LastModified(const QString &path) {
	return QFileInfo(path).lastModified().toMSecsSinceEpoch();
}

[[nodiscard]] std::vector<QString> ListSafe(
		const QString &directory,
		const FileLister &lister) {
	if (lister) {
		return lister(directory);
	}
	auto result = std::vector<QString>();
	for (const auto &path : ListDefault(directory)) {
		result.push_back(path);
	}
	return result;
}

// 目录下的文件（不含子目录）。
[[nodiscard]] std::vector<QString> FilesOf(
		const QString &directory,
		const FileLister &lister) {
	auto result = std::vector<QString>();
	for (const auto &child : ListSafe(directory, lister)) {
		if (IsFile(child)) {
			result.push_back(child);
		}
	}
	return result;
}

[[nodiscard]] QString JoinNames(const std::vector<QString> &files) {
	auto result = QString();
	for (const auto &file : files) {
		const auto name = FileName(file);
		if (name.trimmed().isEmpty()) {
			continue;
		}
		if (!result.isEmpty()) {
			result += QLatin1Char('\n');
		}
		result += name;
	}
	return result;
}

[[nodiscard]] std::vector<QString> ReadCaptions(
		const QJsonObject &params,
		const TextReader &reader) {
	const auto path = params.value(QStringLiteral("attachmentText")).toString();
	if (path.trimmed().isEmpty()) {
		return {};
	}
	return reader ? reader(path.trimmed()) : ReadDefault(path);
}

[[nodiscard]] QString CaptionOf(
		int index,
		bool namesAsText,
		const std::vector<QString> &captions,
		const std::vector<QString> &files) {
	if (namesAsText) {
		return JoinNames(files);
	}
	// 照 tg-ff 的刻意偏离：越界给空串，不学原版 `size() >= i` 那个越界崩溃。
	return (index < int(captions.size())) ? captions[index] : QString();
}

[[nodiscard]] std::vector<qint64> Targets(const QJsonObject &params) {
	auto result = std::vector<qint64>();
	const auto raw = params.value(QStringLiteral("chats")).toArray();
	for (const auto &value : raw) {
		const auto object = value.toObject();
		const auto chatId = qint64(object.value(
			QStringLiteral("chatId")).toDouble());
		if (chatId != 0
			&& std::find(result.begin(), result.end(), chatId) == result.end()) {
			result.push_back(chatId);
		}
	}
	return result;
}

// 文件夹模式：列目录 → 分组 → 文案。
[[nodiscard]] std::vector<Group> FromFolder(
		const QJsonObject &params,
		const FileLister &lister,
		const TextReader &reader) {
	auto result = std::vector<Group>();
	const auto raw = params.value(
		QStringLiteral("fileDirectory")).toString().trimmed();
	if (raw.isEmpty()) {
		return result;
	} else if (!IsDirectory(raw)) {
		// 原版 applyConsumer 第一行就是"目录不存在就直接 return" —— 静默不发。
		return result;
	}

	const auto sorted = int(params.value(
		QStringLiteral("sorted")).toInteger(1));
	const auto size = std::max(
		kDefaultGroupSize,
		int(params.value(QStringLiteral("ct")).toInteger(kDefaultGroupSize)));
	const auto namesAsText = params.value(
		QStringLiteral("fileNameAsText")).toBool();
	const auto captions = namesAsText
		? std::vector<QString>()
		: ReadCaptions(params, reader);

	if (sorted == 3) {
		// 一个子目录一组，组内按文件名。
		auto children = ListSafe(raw, lister);
		std::sort(children.begin(), children.end(), [](const auto &a, const auto &b) {
			return FileName(a) < FileName(b);
		});
		for (const auto &child : children) {
			if (!IsDirectory(child)) {
				continue;
			}
			// 原版扫描到的每个元素都无条件 accept ⇒ 空子目录也成一组，
			// 再由 sink 记那一行「没有可发送的文件」。这里不跳过空组。
			auto inside = FilesOf(child, lister);
			std::sort(inside.begin(), inside.end(), [](const auto &a, const auto &b) {
				return FileName(a) < FileName(b);
			});
			result.push_back({
				CaptionOf(int(result.size()), namesAsText, captions, inside),
				std::move(inside),
			});
		}
		return result;
	}

	auto all = FilesOf(raw, lister);
	if (all.empty()) {
		return result;
	}
	if (sorted == 2) {
		std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
			return LastModified(a) < LastModified(b);
		});
	} else {
		std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) {
			return FileName(a) < FileName(b);
		});
	}

	for (auto start = 0; start < int(all.size()); start += size) {
		const auto end = std::min(int(all.size()), start + size);
		auto chunk = std::vector<QString>(
			all.begin() + start,
			all.begin() + end);
		result.push_back({
			CaptionOf(int(result.size()), namesAsText, captions, chunk),
			std::move(chunk),
		});
	}
	return result;
}

// 纯文本模式：Excel 一行一条消息。
[[nodiscard]] std::vector<Group> FromTextFile(
		const QJsonObject &params,
		const TextReader &reader) {
	auto result = std::vector<Group>();
	const auto path = params.value(
		QStringLiteral("textFile")).toString().trimmed();
	if (path.isEmpty()) {
		return result;
	}
	const auto rows = reader ? reader(path) : ReadDefault(path);
	result.reserve(rows.size());
	for (const auto &row : rows) {
		// 空行不发：Excel 尾部常有一堆空行，发出去会把目标会话刷满空消息。
		if (row.trimmed().isEmpty()) {
			continue;
		}
		result.push_back({ row, {} });
	}
	return result;
}

} // namespace

Plan Parse(
		const QJsonObject &params,
		FileLister lister,
		TextReader reader) {
	auto result = Plan();
	result.targets = Targets(params);

	auto mode = params.value(QStringLiteral("sendMode")).toString();
	if (mode.trimmed().isEmpty()) {
		mode = QStringLiteral("fileAndText");
	}
	// 原版 apply4() 是 `string2.equals("fileAndText") ? apply() : apply5()`。
	result.textMode = (mode.trimmed().compare(
		QStringLiteral("fileAndText"),
		Qt::CaseInsensitive) != 0);

	result.groups = result.textMode
		? FromTextFile(params, reader)
		: FromFolder(params, lister, reader);
	return result;
}

} // namespace SendPlan
} // namespace Ff
