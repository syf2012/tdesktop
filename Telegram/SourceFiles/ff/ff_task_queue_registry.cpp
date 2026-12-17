/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_task_queue_registry.h"

#include "base/debug_log.h"
#include "base/flat_map.h"
#include "core/application.h"
#include "ff/ff_task_queue.h"
#include "ff/ff_task_store.h"
#include "main/main_session.h"
#include "settings.h"
#include "storage/storage_account.h"

#include <QtCore/QDir>

namespace Ff {
namespace {

struct Entry {
	std::unique_ptr<TaskStore> store;
	std::unique_ptr<TaskQueue> queue;

	// 设置文件路径与内存快照。快照是队列里那份的镜像 ——
	// 设置页要显示"当前生效的值"，从队列读最准（写盘失败时也只有它是对的）。
	QString settingsPath;
};

// 一张进程内表。键是 Main::Session 指针，值是该账号的库与队列。
// 用 flat_map 而不是 QHash：session 数量是个位数，线性查找比哈希快也更省。
base::flat_map<Main::Session*, Entry> Entries;

[[nodiscard]] Entry &Ensure(not_null<Main::Session*> session) {
	const auto i = Entries.find(session.get());
	if (i != Entries.end()) {
		return i->second;
	}

	auto entry = Entry();
	entry.store = std::make_unique<TaskStore>();

	// 库必须按**账号**分目录。
	//
	// 第一版写的是 `cWorkingDir() + "tdata/ff"` —— 那是全局目录，多账号会共用
	// 同一个 tasks.db：A 账号的任务会出现在 B 账号的任务台上，点"开始"时
	// 目标会话 id 在 B 里根本不存在，直接拒接；更糟的是明细表里的 chatId
	// 混着两个账号的，谁都对不上。
	//
	// `Storage::Account::basePath()` 就是 `tdata/<账号>/`，天然隔离。
	const auto folder = session->local().basePath() + u"ff"_q;
	QDir().mkpath(folder);
	const auto opened = entry.store->open(folder + u"/tasks.db"_q);
	if (!opened) {
		// 打不开也不能让看板炸：store 的每个方法都会自己判 _db 为空并返回
		// 空结果 / false，队列照跑，只是不落库。
		LOG(("Ff Error: could not open task store: %1"
			).arg(entry.store->lastError()));
	}

	// 设置和库同目录、同账号隔离。读失败（文件不存在 / 坏 JSON）返回
	// 默认值，不算错误 —— 第一次打开设置页之前本来就没有这个文件。
	entry.settingsPath = folder + u"/settings.json"_q;

	entry.queue = std::make_unique<TaskQueue>(
		&session->data(),
		entry.store.get());
	entry.queue->setSettings(LoadTaskSettings(entry.settingsPath));
	entry.queue->reload();

	// Main::Session 不是 QObject，没有 destroyed 信号 —— 用它的 rpl lifetime。
	// 注意顺序：lifetime 回调触发时先销毁 queue 再销毁 store，
	// 因为 queue 析构时 runner 还在，它要往 store 里写终态。
	session->lifetime().add([=] {
		Entries.remove(session.get());
	});

	return Entries.emplace(session.get(), std::move(entry)).first->second;
}

} // namespace

TaskQueue *QueueFor(not_null<Main::Session*> session) {
	return Ensure(session).queue.get();
}

TaskStore *StoreFor(not_null<Main::Session*> session) {
	return Ensure(session).store.get();
}

TaskSettings SettingsFor(not_null<Main::Session*> session) {
	// 从队列读而不是重新读盘：写盘失败时内存里那份才是真正生效的，
	// 重新读盘会让设置页显示一个"和实际行为不一致"的值。
	return Ensure(session).queue->settings();
}

bool SaveSettings(
		not_null<Main::Session*> session,
		const TaskSettings &settings) {
	auto &entry = Ensure(session);
	// 先落内存再写盘：即使写盘失败，本次运行也按新值跑，
	// 比"设置页关掉了但其实没生效"好排查。
	entry.queue->setSettings(settings);
	return SaveTaskSettings(entry.settingsPath, entry.queue->settings());
}

} // namespace Ff
