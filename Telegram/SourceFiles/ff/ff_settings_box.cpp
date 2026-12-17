/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_settings_box.h"

#include "base/object_ptr.h"
#include "ff/ff_settings.h"
#include "ff/ff_task_queue.h"
#include "ff/ff_task_queue_registry.h"
#include "ff/ff_ui.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "window/window_session_controller.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <rpl/rpl.h>

namespace Ff {
namespace {

// 输入框里的数字。空 / 非数字 / 0 / 负数一律退回 `fallback` ——
// 直接 `toInt()` 的话空串会变成 0，再被夹成 100，
// 用户"清空输入框想重填"就悄悄把上限改成 100 了。
[[nodiscard]] int ReadValue(
		not_null<Ui::InputField*> field,
		int fallback) {
	auto ok = false;
	const auto value = field->getLastText().trimmed().toInt(&ok);
	return (ok && value > 0) ? value : fallback;
}

// 页间停顿的合法值**包含 0**（= 不等待），所以不能复用上面那个
// `value > 0` 的判据 —— 那样用户填 0 会被当成"没填"，悄悄变回默认的 20。
[[nodiscard]] int ReadNonNegative(
		not_null<Ui::InputField*> field,
		int fallback) {
	auto ok = false;
	const auto value = field->getLastText().trimmed().toInt(&ok);
	return (ok && value >= 0) ? value : fallback;
}

[[nodiscard]] not_null<Ui::InputField*> AddNumberRow(
		not_null<Ui::GenericBox*> box,
		const QString &label,
		const QString &range,
		int value) {
	// 占位符写标签（含单位），值预填当前生效值 —— 空框会让用户以为
	// "没设过"，而实际上跑任务时用的是默认值。
	return box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		rpl::single(label + u"（"_q + range + u"）"_q),
		QString::number(value)));
}

} // namespace

void AdvancedSettingsBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller) {
	box->setTitle(tr::lng_ff_settings_advanced_title());
	box->setWidth(Ff::BoxWidth);

	const auto session = &controller->session();
	const auto current = SettingsFor(session);

	const auto high = AddNumberRow(
		box,
		tr::lng_ff_settings_high_water(tr::now),
		tr::lng_ff_settings_water_range(tr::now),
		current.queueHighWater);
	const auto low = AddNumberRow(
		box,
		tr::lng_ff_settings_low_water(tr::now),
		tr::lng_ff_settings_water_range(tr::now),
		current.queueLowWater);
	const auto delay = AddNumberRow(
		box,
		tr::lng_ff_settings_page_delay(tr::now),
		tr::lng_ff_settings_delay_range(tr::now),
		current.pageDelay);

	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		tr::lng_ff_settings_advanced_hint(),
		st::aboutLabel));

	box->addButton(tr::lng_ff_settings_save(), [=] {
		// 以**当前生效值**为底，只覆盖本页管的三个键 —— 不然这里
		// `TaskSettings()` 一造，主设置页里的源上限 / 并发就被重置了。
		auto next = SettingsFor(session);
		next.queueHighWater = ReadValue(high, next.queueHighWater);
		next.queueLowWater = ReadValue(low, next.queueLowWater);
		next.pageDelay = ReadNonNegative(delay, next.pageDelay);

		SaveSettings(session, next);

		// 回填生效值：`ClampTaskSettings()` 会把低水位压到高水位以下，
		// 框里必须显示真正在跑的那个数。
		const auto applied = SettingsFor(session);
		high->setText(QString::number(applied.queueHighWater));
		low->setText(QString::number(applied.queueLowWater));
		delay->setText(QString::number(applied.pageDelay));

		controller->showToast(tr::lng_ff_settings_saved(tr::now));
		box->closeBox();
	});
	box->addLeftButton(tr::lng_cancel(), [=] { box->closeBox(); });
}

void SettingsBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller) {
	box->setTitle(tr::lng_ff_settings_title());
	// 和创建框一样用宽一档：默认宽度下"下载源上限（条）"这种中文标签
	// 会被截成"下载源上…"，用户分不清这一行管的是下载还是转发。
	box->setWidth(Ff::BoxWidth);

	const auto session = &controller->session();
	const auto current = SettingsFor(session);

	const auto downloadMax = AddNumberRow(
		box,
		tr::lng_ff_settings_download_max(tr::now),
		tr::lng_ff_settings_source_range(tr::now),
		current.downloadMaxSource);
	const auto forwardMax = AddNumberRow(
		box,
		tr::lng_ff_settings_forward_max(tr::now),
		tr::lng_ff_settings_source_range(tr::now),
		current.forwardMaxSource);
	const auto parallel = AddNumberRow(
		box,
		tr::lng_ff_settings_parallel(tr::now),
		tr::lng_ff_settings_parallel_range(tr::now),
		current.maxParallel);

	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		tr::lng_ff_settings_hint(),
		st::aboutLabel));

	const auto advanced = box->addRow(object_ptr<Ui::LinkButton>(
		box,
		tr::lng_ff_settings_advanced(tr::now)));
	advanced->setClickedCallback([=] {
		controller->show(Box(Ff::AdvancedSettingsBox, controller));
	});

	box->addButton(tr::lng_ff_settings_save(), [=] {
		// 同样以当前生效值为底。这里以前是 `auto next = TaskSettings();`
		// —— 那样保存一次就把高级项（队列水位 / 页间停顿）重置成默认值，
		// 用户会以为"我设过的东西自己变回去了"。
		auto next = SettingsFor(session);
		next.downloadMaxSource = ReadValue(
			downloadMax,
			next.downloadMaxSource);
		next.forwardMaxSource = ReadValue(
			forwardMax,
			next.forwardMaxSource);
		next.maxParallel = ReadValue(parallel, next.maxParallel);

		SaveSettings(session, next);

		// 回填**生效值**：夹取可能改了用户输入的数字，框里必须显示
		// 真正在跑的那个值，否则下次打开设置页会看到"我明明设的 5"。
		const auto applied = SettingsFor(session);
		downloadMax->setText(QString::number(applied.downloadMaxSource));
		forwardMax->setText(QString::number(applied.forwardMaxSource));
		parallel->setText(QString::number(applied.maxParallel));

		controller->showToast(tr::lng_ff_settings_saved(tr::now));
		box->closeBox();
	});
	box->addLeftButton(tr::lng_cancel(), [=] { box->closeBox(); });
}

} // namespace Ff
