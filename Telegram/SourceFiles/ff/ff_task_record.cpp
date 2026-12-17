/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_record.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QUuid>

namespace Ff {

SendStatus SendStatusFromInt(int value) {
	switch (value) {
	case 1: return SendStatus::Success;
	case 2: return SendStatus::Failed;
	}
	// 0 和任何认不出的值都当 Pending —— 和原版"插行写死 0"一致。
	return SendStatus::Pending;
}

QString SendDedupeKey(
		qint64 targetChatId,
		qint64 targetThreadId,
		const QString &content,
		const QString &medias) {
	return QString::number(targetChatId)
		+ QLatin1Char(':')
		+ QString::number(targetThreadId)
		+ QLatin1Char(':')
		+ content
		+ QLatin1Char(':')
		+ (medias.isEmpty() ? QStringLiteral("[]") : medias);
}

QString SendMediasJson(const std::vector<QString> &files) {
	// 原版 `JSON.toJSONString(list2.stream().map(File::getAbsolutePath))`。
	// 必须紧凑（无空格），否则同一组文件两次算出来的去重键不一样。
	auto array = QJsonArray();
	for (const auto &file : files) {
		array.push_back(file);
	}
	return QString::fromUtf8(
		QJsonDocument(array).toJson(QJsonDocument::Compact));
}

bool IsValidTaskRecord(const TaskRecord &record) {
	if (record.taskKey.isEmpty() || record.name.isEmpty()) {
		return false;
	}
	// 类型必须落在已知的 15 个之一 —— TaskTypeFromCode 反解一次，
	// 防止将来有人往枚举里塞了值却忘了同步 Code()。
	return TaskTypeFromCode(TaskTypeCode(record.type)).has_value();
}

QString NewTaskKey() {
	return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

qint64 WallClockNow() {
	return QDateTime::currentMSecsSinceEpoch();
}

} // namespace Ff
