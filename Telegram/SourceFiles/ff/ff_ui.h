/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

namespace Ff {

// ff 系列弹窗统一宽度。
//
// 这些框（创建/编辑任务、发送任务、导出范围、主设置、高级设置）的字段密度
// 远高于 Telegram 普通确认框：一行里常常同时有标签、输入框、下拉、浏览按钮。
// 之前统一用 st::boxWideWidth（364px），结果 placeholder 被截成"…"、
// 「1080p」被截成「10.」，用户看不出这行到底要填什么。
//
// 这里单独给 ff 定一档，不去改 st::boxWideWidth —— 那是全应用的宽弹窗常量，
// 改了会连带影响所有原生框的排版。
//
// 480 是估着来的：比 364 宽 32%，两列复选框 / 时间区间 / 路径行都能放下，
// 同时在 1024 宽的窗口里居中后左右仍各留 270+，不会顶到屏幕边。
inline constexpr int BoxWidth = 480;

// ============================================================
//  任务弹窗（批量下载 / 批量转发 / 批量发送）的设计稿规格
// ============================================================
//
// 这三个框原来共用 `BoxWidth = 480` 的单栏垂直流：字段多到要滚三层屏，
// 一屏里同时只有三四个控件可见，用户反馈"根本看不出这是一张表单"。
// 设计稿（Ardot 748440980854148）把它改成 1160px 双栏卡片：
//
//     标题栏 68          标题 19px + 副标题 12.5px + 关闭钮 30x30
//     分隔线 1
//     双栏   pad 30/30/26/26, gap 26
//           左栏 524 右栏 524，各自垂直 gap 18
//           每个分组是 bg=#f8fafc r=10 pad 18 的卡片
//     分隔线 1
//     底栏   72          左提示 + 右「取消」「确认」
//
// 所有色值和尺寸集中在这里，避免每个控件里散落魔法数字。
// 颜色**不注册进 palette**：设计稿给的是固定的 slate 色阶，不跟随主题切换，
// 注册成 palette 反而要在每个主题里重复定义一遍。
namespace BoxDesign {

// 弹窗外壳
inline constexpr auto Width = 1160;
inline constexpr auto Radius = 14;
// 标题栏高度。**必须**容得下「标题 + 副标题」两行，分隔线画在
// `HeaderHeight - 1`，正文从 `HeaderHeight + BodyTop` 开始。
//
// 算式（改任何一项都要重算这里）：
//   HeaderTop(30)
//   + 标题矩形高 (TitleFontSize + 10 = 29)
//   + TitleGap(5)
//   + 副标题矩形高 (SubtitleFontSize + 10 = 22)
//   + 底部留白(10)
//   = 96
//
// 原来是 68 —— 那是**只有标题**时的高度（30 + 29 + 9），后来加了副标题却
// 没跟着加高，结果副标题矩形（64~86）横穿分隔线（67），看起来像
// 「标题 → 分隔线 → 副标题」，2026-11-28 修正。
inline constexpr auto HeaderHeight = 96;
inline constexpr auto HeaderTop = 30;
inline constexpr auto HeaderSide = 30;
inline constexpr auto FooterHeight = 72; // 标称值；实际高度见 ff_design_ui.cpp 的 kFooterBlank
inline constexpr auto FooterSide = 30;
inline constexpr auto BodyTop = 26;
inline constexpr auto BodySide = 30;
// 内容区到底栏分隔线的留白。26 → 32：截图里最后一张卡片下沿离分隔线
// 只剩二十大几像素，配合底栏按钮看起来像"内容压着按钮"。加大一档。
inline constexpr auto BodyBottom = 32;
inline constexpr auto ColumnGap = 26;

// 标题
inline constexpr auto TitleFontSize = 19;
inline constexpr auto SubtitleFontSize = 12; // 设计稿 12.5，字体只支持整数像素
inline constexpr auto TitleGap = 5; // 标题 / 副标题之间
inline constexpr auto CloseSize = 30;
inline constexpr auto CloseRadius = 7;

// 分组卡片
inline constexpr auto CardRadius = 10;
inline constexpr auto CardPadding = 18;
inline constexpr auto CardGap = 14;
inline constexpr auto GroupGap = 18; // 卡片之间
inline constexpr auto GroupTitleFontSize = 13;

// 字段
inline constexpr auto LabelFontSize = 12; // 设计稿 12.5
inline constexpr auto LabelGap = 7; // 标签与输入框之间
inline constexpr auto FieldHeight = 40;
inline constexpr auto FieldRadius = 8;
// 输入框左右内边距。13 → 12：这 13 是**外层**留白，`InputField` 自己
// 还会再加一点内部 padding，加起来实际文字起点约 17px，比设计稿宽，
// 看起来"内边距偏大"。12 时实测文字起点约 16px，更接近设计稿。
inline constexpr auto FieldPadding = 12;
inline constexpr auto ValueFontSize = 13; // 设计稿 13.5
inline constexpr auto HintFontSize = 11; // 设计稿 11.5

// 选项
inline constexpr auto OptionBox = 16;
inline constexpr auto OptionRadius = 3;
inline constexpr auto OptionGap = 8;
inline constexpr auto OptionFontSize = 13;
inline constexpr auto RowGapWide = 22; // 文件类型那一排
inline constexpr auto RowGapNarrow = 18; // 分辨率那一排
inline constexpr auto RadioGap = 26; // 方法那一排

// 底部
inline constexpr auto ButtonHeight = 40;
inline constexpr auto ButtonRadius = 8;
inline constexpr auto ButtonFontSize = 14;
inline constexpr auto CancelWidth = 92;
inline constexpr auto ConfirmWidth = 116;
inline constexpr auto ButtonGap = 12;

// 颜色（hex 取自设计稿）
//
// 这些 hex **不是最终画出来的颜色**：所有绘制都走 `Ff::Hex(int)`，它是一层
// 主题感知的语义映射 —— 浅色主题下原样返回下面的值（与设计稿一致），深色
// 主题下换到等价的主题色（`st::windowFg` / `st::boxBg` / 卡片浮起层等）。
// 详见 `ff_design_ui.cpp` 里的 `ThemeColor()`。
//
// 所以：**颜色常量用 constexpr int 存 hex 是对的**，不要改成 `style::color`，
// 也不要在这里读 `st::` —— 主题冷切换时那张 palette 是会变的，存成静态
// `QColor` 会漏掉刷新；每次绘制时经过 `Hex()` 现场解析才能跟上。
//
// #1e293b 标题
inline constexpr auto TitleHex = 0x1e293b;
// #94a3b8 副标题 / 底部提示 / 小提示
inline constexpr auto MutedHex = 0x94a3b8;
// #64748b 字段标签
inline constexpr auto LabelHex = 0x64748b;
// #334155 输入值
inline constexpr auto ValueHex = 0x334155;
// #9aa6b5 placeholder
inline constexpr auto PlaceholderHex = 0x9aa6b5;
// #2563eb 主色
inline constexpr auto AccentHex = 0x2563eb;
// #f8fafc 卡片底
inline constexpr auto CardHex = 0xf8fafc;
// #eff5ff 浅色按钮底
inline constexpr auto TintHex = 0xeff5ff;
// #eef4ff 提示框底
inline constexpr auto NoteHex = 0xeef4ff;
// #5b6b85 提示框文字
inline constexpr auto NoteFgHex = 0x5b6b85;
// #dce2ea 输入框描边
inline constexpr auto BorderHex = 0xdce2ea;
// #94a3b8 未选中的勾选框 / 单选框描边
inline constexpr auto OptionBorderHex = 0x94a3b8;
// #edf0f4 分隔线
inline constexpr auto DividerHex = 0xedf0f4;
// #f1f5f9 关闭钮底
inline constexpr auto CloseBgHex = 0xf1f5f9;
// #475569 取消按钮文字
inline constexpr auto CancelFgHex = 0x475569;
// #ffffff
inline constexpr auto BgHex = 0xffffff;

} // namespace BoxDesign

} // namespace Ff
