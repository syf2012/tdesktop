/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"

namespace Ui {
class GenericBox;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace Ff {

// 任务设置：下载源上限 / 转发源上限 / 同时进行数。
//
// ## 为什么单独开一个框，而不是塞进创建任务框
// 这三项是**全局**的（每个账号一份，见 `ff_settings`），而创建框是
// 一次性任务参数。混在一起的话用户会以为"这次填的上限只对这个任务生效"，
// 而实际上它会影响之后所有任务。
//
// ## 保存后立刻回填
// `ClampTaskSettings()` 会夹取（100..100000 / 1..10）。用户输 5 会被夹成
// 100，如果框里还显示 5，下次打开设置页会看到"我明明设的 5"。
// 所以保存后重新读一次生效值写回输入框。
void SettingsBox(
	not_null<Ui::GenericBox*> box,
	not_null<Window::SessionController*> controller);

// 高级项：队列高/低水位 + 页间停顿。
//
// ## 为什么二级框，不摊在主设置页
// 主设置页那三项（源上限 / 并发数）普通用户会调；这三项是给"被限流了、
// 想知道为什么"的人准备的 —— 摊在一起会让主页面从三行变六行，
// 而多出来的三行对 95% 的人没有意义。
//
// ## 保存必须"以当前生效值为底"
// 两个框都写同一份 `settings.json`。任何一边保存时若从 `TaskSettings()`
// 重新造对象，就会把另一边管的键重置成默认值 —— 用户会以为"我设过的
// 东西自己变回去了"。
void AdvancedSettingsBox(
	not_null<Ui::GenericBox*> box,
	not_null<Window::SessionController*> controller);

} // namespace Ff
