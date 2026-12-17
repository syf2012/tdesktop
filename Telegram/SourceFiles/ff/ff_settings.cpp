/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_settings.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonValue>

#include <algorithm>
#include <optional>

namespace Ff {
namespace {

// JSON 里可能是 double（QJsonValue 只存 double）、可能是字符串（用户
// 手改过文件）、也可能是 null。三种都要能读。
//
// 返回 `nullopt` 表示"这个键没有可用值"，调用方保留默认值。
//
// **不能拿 0 当哨兵**：`pageDelay` 的合法值就包含 0（不停顿），
// 用 0 表示"没读到"会把用户明确写的 0 悄悄变成默认的 20。
//
// 键名用 QStringLiteral 而不是 `u"..."_q`：这个模块要保持 QtCore-only
// （能被 build-ff-smoke.py 单独链成 exe 跑），而 `_q` 字面量在
// `base/basic_types.h` 里，那个头会拉进 gsl/gsl。
[[nodiscard]] std::optional<int> ReadInt(
		const QJsonObject &json,
		const QString &key) {
	const auto value = json.value(key);
	if (value.isDouble()) {
		return int(value.toDouble());
	} else if (value.isString()) {
		auto ok = false;
		const auto parsed = value.toString().trimmed().toInt(&ok);
		return ok ? std::optional<int>(parsed) : std::nullopt;
	}
	return std::nullopt;
}

} // namespace

int TaskSettings::maxSource(TaskType type) const {
	// 发送任务不翻历史（`TaskRunner::start()` 里 source 都不造），
	// 走不到上限判断；这里给下载的值只是为了别返回 0。
	return IsForwardTask(type) ? forwardMaxSource : downloadMaxSource;
}

TaskSettings ClampTaskSettings(TaskSettings settings) {
	settings.downloadMaxSource = std::clamp(
		settings.downloadMaxSource,
		int(kMinSourceSize),
		int(kMaxSourceSize));
	settings.forwardMaxSource = std::clamp(
		settings.forwardMaxSource,
		int(kMinSourceSize),
		int(kMaxSourceSize));
	settings.maxParallel = std::clamp(
		settings.maxParallel,
		int(kMinParallel),
		int(kMaxParallel));

	// 高水位先夹，低水位的上界**跟着高水位走** —— 两者必须严格递减，
	// 否则 `TaskSinkDownload` 的 pause/resume 阈值颠倒，暂停之后不再恢复。
	settings.queueHighWater = std::clamp(
		settings.queueHighWater,
		int(kMinHighWater),
		int(kMaxHighWater));
	settings.queueLowWater = std::clamp(
		settings.queueLowWater,
		int(kMinLowWater),
		settings.queueHighWater - 1);

	// 0 是合法值（不停顿），只有负数要收。
	settings.pageDelay = std::clamp(
		settings.pageDelay,
		0,
		int(kMaxPageDelay));
	return settings;
}

TaskSettings ParseTaskSettings(const QJsonObject &json) {
	auto result = TaskSettings();

	// 缺键保留默认值。不能直接赋值：`0` 会被夹成 `kMinSourceSize`，
	// 用户只是没设过这一项，却得到一个 100 条的上限 —— 比默认值小两个
	// 数量级。
	if (const auto value = ReadInt(
			json,
			QStringLiteral("downloadMaxSource"))) {
		result.downloadMaxSource = *value;
	}
	if (const auto value = ReadInt(
			json,
			QStringLiteral("forwardMaxSource"))) {
		result.forwardMaxSource = *value;
	}
	if (const auto value = ReadInt(
			json,
			QStringLiteral("maxParallel"))) {
		result.maxParallel = *value;
	}
	if (const auto value = ReadInt(
			json,
			QStringLiteral("queueHighWater"))) {
		result.queueHighWater = *value;
	}
	if (const auto value = ReadInt(
			json,
			QStringLiteral("queueLowWater"))) {
		result.queueLowWater = *value;
	}
	if (const auto value = ReadInt(
			json,
			QStringLiteral("pageDelay"))) {
		result.pageDelay = *value;
	}
	return ClampTaskSettings(result);
}

QJsonObject TaskSettingsToJson(const TaskSettings &settings) {
	auto result = QJsonObject();
	result.insert(
		QStringLiteral("downloadMaxSource"),
		double(settings.downloadMaxSource));
	result.insert(
		QStringLiteral("forwardMaxSource"),
		double(settings.forwardMaxSource));
	result.insert(QStringLiteral("maxParallel"), double(settings.maxParallel));
	result.insert(
		QStringLiteral("queueHighWater"),
		double(settings.queueHighWater));
	result.insert(
		QStringLiteral("queueLowWater"),
		double(settings.queueLowWater));
	result.insert(QStringLiteral("pageDelay"), double(settings.pageDelay));
	return result;
}

TaskSettings LoadTaskSettings(const QString &path) {
	auto file = QFile(path);
	if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
		return TaskSettings();
	}
	auto error = QJsonParseError();
	const auto document = QJsonDocument::fromJson(file.readAll(), &error);
	if (error.error != QJsonParseError::NoError || !document.isObject()) {
		// 文件坏了不该让整个任务台起不来 —— 退回默认值，下次保存时覆盖掉。
		return TaskSettings();
	}
	return ParseTaskSettings(document.object());
}

bool SaveTaskSettings(
		const QString &path,
		const TaskSettings &settings) {
	const auto folder = QFileInfo(path).absolutePath();
	if (!folder.isEmpty() && !QDir().mkpath(folder)) {
		return false;
	}

	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		return false;
	}
	const auto document = QJsonDocument(
		TaskSettingsToJson(ClampTaskSettings(settings)));
	// Indented：这份文件可能会被用户手改（想批量调大上限），
	// 一行挤在一起的话改起来容易漏逗号。
	return (file.write(document.toJson(QJsonDocument::Indented)) >= 0);
}

} // namespace Ff
