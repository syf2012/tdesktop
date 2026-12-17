/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

// ff 任务弹窗用到的文案，集中成函数。
//
// ## 为什么再包一层，而不是直接写 `tr::lng_xxx(tr::now)`
//
// 1. `Shell` 在 `ff_design_ui` 里，那是通用控件层，不该 include
//    `lang/lang_keys.h`（那个头很大，而且 `lang_auto_keys.h` 一变就要全量重编）。
// 2. 设计稿里有几条文案现在**没有对应的 lang key**（副标题、底栏提示、
//    「执行频率」之类）。加 key 要跑 `codegen_lang`，然后 `lang_auto_keys.h`
//    一变，用户侧就得重编 1219 个 obj —— 代价太大。
//    所以这里先用中文兜底，等下一次本来就要重编 lang 时再补 key。
//

#include "base/basic_types.h"
#include "lang/lang_keys.h"

#include <QtCore/QString>

namespace Ff::Lang {


// ---- 通用 ----
[[nodiscard]] inline QString Cancel() {
	return tr::lng_cancel(tr::now);
}
[[nodiscard]] inline QString Confirm() {
	return u"确认"_q;
}
[[nodiscard]] inline QString Create() {
	return tr::lng_ff_create_confirm(tr::now);
}
[[nodiscard]] inline QString Save() {
	return tr::lng_ff_create_edit_save(tr::now);
}

// ---- 标题 / 副标题 / 底栏 ----
[[nodiscard]] inline QString DownloadTitle() {
	return tr::lng_ff_create_title(tr::now);
}
[[nodiscard]] inline QString ForwardTitle() {
	return tr::lng_ff_create_forward_title(tr::now);
}
[[nodiscard]] inline QString SendTitle() {
	return tr::lng_ff_create_send_title(tr::now);
}
[[nodiscard]] inline QString EditTitle() {
	return tr::lng_ff_create_edit_title(tr::now);
}

[[nodiscard]] inline QString DownloadSubtitle() {
	return u"配置下载来源、命名规则与筛选条件"_q;
}
[[nodiscard]] inline QString ForwardSubtitle() {
	return u"配置转发目标、消息替换与筛选条件"_q;
}
[[nodiscard]] inline QString SendSubtitle() {
	return u"配置发送目标、素材来源与分组方式"_q;
}

[[nodiscard]] inline QString DownloadFooter() {
	return u"设置将应用于本次批量下载任务"_q;
}
[[nodiscard]] inline QString ForwardFooter() {
	return u"设置将应用于本次批量转发任务"_q;
}
[[nodiscard]] inline QString SendFooter() {
	return u"设置将应用于本次批量发送任务"_q;
}

// ---- 分组标题 ----
[[nodiscard]] inline QString GroupSource() {
	return u"任务来源"_q;
}
[[nodiscard]] inline QString GroupSourceMessage() {
	return u"消息来源"_q;
}
[[nodiscard]] inline QString GroupTargets() {
	return u"发送目标"_q;
}
[[nodiscard]] inline QString GroupAssets() {
	return u"素材来源"_q;
}
[[nodiscard]] inline QString GroupOrder() {
	return u"排序与分组"_q;
}
[[nodiscard]] inline QString GroupCaption() {
	return u"文案来源"_q;
}
[[nodiscard]] inline QString GroupFilter() {
	return tr::lng_ff_create_filter_title(tr::now);
}
[[nodiscard]] inline QString GroupMeasure() {
	return u"数值与时间范围"_q;
}
[[nodiscard]] inline QString GroupScope() {
	return u"范围与关键词"_q;
}
[[nodiscard]] inline QString GroupSave() {
	return u"保存与命名"_q;
}
[[nodiscard]] inline QString GroupForward() {
	return u"转发目标与替换"_q;
}
[[nodiscard]] inline QString GroupInterval() {
	return u"执行频率"_q;
}

// ---- 字段 ----
[[nodiscard]] inline QString Name() {
	return tr::lng_ff_create_name(tr::now);
}
[[nodiscard]] inline QString NamePlaceholder() {
	return u"例如：周末相册备份"_q;
}
[[nodiscard]] inline QString ChatLabel() {
	return tr::lng_ff_create_chat_label(tr::now);
}
[[nodiscard]] inline QString SourceChat() {
	return u"来源会话"_q;
}
[[nodiscard]] inline QString ChooseChat() {
	return tr::lng_ff_create_choose_chat(tr::now);
}
[[nodiscard]] inline QString ChatValueEmpty() {
	return tr::lng_ff_create_choose_chat(tr::now);
}
[[nodiscard]] inline QString TargetChatPlaceholder() {
	return tr::lng_ff_create_choose_chat(tr::now);
}
[[nodiscard]] inline QString Types() {
	return tr::lng_ff_create_types(tr::now);
}
[[nodiscard]] inline QString Orient() {
	return tr::lng_ff_create_orient(tr::now);
}
[[nodiscard]] inline QString VideoRes() {
	return tr::lng_ff_create_video_res(tr::now);
}
[[nodiscard]] inline QString PhotoRes() {
	return tr::lng_ff_create_photo_res(tr::now);
}
[[nodiscard]] inline QString SizeTitle() {
	return tr::lng_ff_create_size_title(tr::now);
}
[[nodiscard]] inline QString DurationTitle() {
	return tr::lng_ff_create_duration_title(tr::now);
}
[[nodiscard]] inline QString ValuePlaceholder() {
	return u"输入数值"_q;
}
[[nodiscard]] inline QString FromTime() {
	return tr::lng_ff_create_from_time(tr::now);
}
[[nodiscard]] inline QString ToTime() {
	return tr::lng_ff_create_to_time(tr::now);
}
[[nodiscard]] inline QString TimePlaceholder() {
	return u"2026-01-31 18:30"_q;
}
[[nodiscard]] inline QString TimeHint() {
	return tr::lng_ff_create_time_hint(tr::now);
}
[[nodiscard]] inline QString Members() {
	return tr::lng_ff_create_members(tr::now);
}
[[nodiscard]] inline QString MembersHint() {
	return tr::lng_ff_create_members_hint(tr::now);
}
[[nodiscard]] inline QString Includes() {
	return tr::lng_ff_create_includes(tr::now);
}
[[nodiscard]] inline QString IncludesPlaceholder() {
	return u"包含的词"_q;
}
[[nodiscard]] inline QString Excludes() {
	return tr::lng_ff_create_excludes(tr::now);
}
[[nodiscard]] inline QString ExcludesPlaceholder() {
	return u"排除的词"_q;
}
[[nodiscard]] inline QString SaveTo() {
	return tr::lng_ff_create_folder(tr::now);
}
[[nodiscard]] inline QString BrowseFolder() {
	return tr::lng_ff_create_browse(tr::now);
}
[[nodiscard]] inline QString BrowseFile() {
	return tr::lng_ff_create_browse_file(tr::now);
}
[[nodiscard]] inline QString DirStruct() {
	return tr::lng_ff_create_dir_struct(tr::now);
}
[[nodiscard]] inline QString FileRule() {
	return tr::lng_ff_create_file_rule(tr::now);
}
[[nodiscard]] inline QString NamingHelp() {
	return tr::lng_ff_naming_help(tr::now);
}
[[nodiscard]] inline QString Prefix() {
	return tr::lng_ff_create_rewrite_prefix(tr::now);
}
[[nodiscard]] inline QString PrefixPlaceholder() {
	return u"添加前缀"_q;
}
[[nodiscard]] inline QString Suffix() {
	return tr::lng_ff_create_rewrite_suffix(tr::now);
}
[[nodiscard]] inline QString SuffixPlaceholder() {
	return u"添加后缀"_q;
}
[[nodiscard]] inline QString ForwardTo() {
	return tr::lng_ff_create_forward_to(tr::now);
}
[[nodiscard]] inline QString ForwardNone() {
	return tr::lng_ff_create_forward_none(tr::now);
}
[[nodiscard]] inline QString ForwardMode() {
	return u"转发方式"_q;
}
[[nodiscard]] inline QString ForwardModeCopy() {
	return tr::lng_ff_create_forward_none(tr::now);
}
[[nodiscard]] inline QString ForwardModeText() {
	return tr::lng_ff_create_rewrite(tr::now);
}
[[nodiscard]] inline QString Rewrite() {
	return tr::lng_ff_create_rewrite(tr::now);
}
[[nodiscard]] inline QString RewriteHint() {
	return tr::lng_ff_create_rewrite_hint(tr::now);
}
[[nodiscard]] inline QString RewriteFrom() {
	return tr::lng_ff_create_rewrite_from(tr::now);
}
[[nodiscard]] inline QString RewriteFromPlaceholder() {
	return u"输入搜索词"_q;
}
[[nodiscard]] inline QString RewriteTo() {
	return tr::lng_ff_create_rewrite_to(tr::now);
}
[[nodiscard]] inline QString RewriteToPlaceholder() {
	return u"输入替换词"_q;
}
[[nodiscard]] inline QString RewriteLink() {
	return tr::lng_ff_create_rewrite_link(tr::now);
}
[[nodiscard]] inline QString RewriteLinkPlaceholder() {
	return u"留空则保持原样"_q;
}
[[nodiscard]] inline QString RewriteAll() {
	return tr::lng_ff_create_rewrite_all(tr::now);
}
[[nodiscard]] inline QString RewriteAllPlaceholder() {
	return u"未选择文件"_q;
}
[[nodiscard]] inline QString EveryOne() {
	return u"每"_q;
}
[[nodiscard]] inline QString UntilText() {
	return u"至"_q;
}
[[nodiscard]] inline QString OnceText() {
	return u"执行一次"_q;
}

// ---- 发送任务 ----
[[nodiscard]] inline QString SendTo() {
	return tr::lng_ff_create_send_to(tr::now);
}
[[nodiscard]] inline QString SendSource() {
	return tr::lng_ff_create_send_source(tr::now);
}
[[nodiscard]] inline QString SendSourcePlaceholder() {
	return u"选择一个文件夹"_q;
}
[[nodiscard]] inline QString SendTextFile() {
	return tr::lng_ff_create_send_textfile(tr::now);
}
[[nodiscard]] inline QString SendTextFilePlaceholder() {
	return u"未选择文件"_q;
}
[[nodiscard]] inline QString SendCaptionFile() {
	return tr::lng_ff_create_send_captionfile(tr::now);
}
[[nodiscard]] inline QString SendSort() {
	return tr::lng_ff_create_send_sort(tr::now);
}
[[nodiscard]] inline QString SendGroup() {
	return u"每组文件数"_q;
}
[[nodiscard]] inline QString SendGroupPlaceholder() {
	return u"1"_q;
}
[[nodiscard]] inline QString SendGroupHint() {
	return tr::lng_ff_create_send_group_hint(tr::now);
}
[[nodiscard]] inline QString SendNames() {
	return tr::lng_ff_create_send_names(tr::now);
}
[[nodiscard]] inline QString SendHint() {
	return tr::lng_ff_create_send_hint(tr::now);
}
[[nodiscard]] inline QString SendTableFilter() {
	return tr::lng_ff_create_send_table_filter(tr::now);
}
[[nodiscard]] inline QString Silent() {
	return tr::lng_ff_create_silent(tr::now);
}
[[nodiscard]] inline QString DropAuthor() {
	return tr::lng_ff_create_drop_author(tr::now);
}

// ---- 选项文案（来自 lang，但名字要短，避免调用点 `Lang::Ff...` 太长）----
[[nodiscard]] inline QString OpAny() {
	return tr::lng_ff_op_any(tr::now);
}
[[nodiscard]] inline QString OpGte() {
	return tr::lng_ff_op_gte(tr::now);
}
[[nodiscard]] inline QString OpLte() {
	return tr::lng_ff_op_lte(tr::now);
}
[[nodiscard]] inline QString OrientAll() {
	return tr::lng_ff_orient_all(tr::now);
}
[[nodiscard]] inline QString OrientLandscape() {
	return tr::lng_ff_orient_landscape(tr::now);
}
[[nodiscard]] inline QString OrientPortrait() {
	return tr::lng_ff_orient_portrait(tr::now);
}
[[nodiscard]] inline QString ResSmaller() {
	return tr::lng_ff_res_smaller(tr::now);
}
[[nodiscard]] inline QString ResLarger() {
	return tr::lng_ff_res_larger(tr::now);
}
[[nodiscard]] inline QString TypePhoto() {
	return tr::lng_ff_type_photo(tr::now);
}
[[nodiscard]] inline QString TypeVideo() {
	return tr::lng_ff_type_video(tr::now);
}
[[nodiscard]] inline QString TypeAudio() {
	return tr::lng_ff_type_audio(tr::now);
}
[[nodiscard]] inline QString TypeDocument() {
	return tr::lng_ff_type_document(tr::now);
}
[[nodiscard]] inline QString TypeAnimation() {
	return tr::lng_ff_type_animation(tr::now);
}

} // namespace Ff::Lang
