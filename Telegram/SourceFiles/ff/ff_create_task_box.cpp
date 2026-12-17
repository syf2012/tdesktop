/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_create_task_box.h"

#include "base/object_ptr.h"
#include "base/timer.h"
#include "core/file_utilities.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "ff/ff_chat_picker.h"
#include "ff/ff_create_box_lang.h"
#include "ff/ff_design_ui.h"
#include "ff/ff_task_queue.h"
#include "ff/ff_task_type.h"
#include "ff/ff_task_queue_registry.h"
#include "ff/ff_task_filter.h"
#include "ff/ff_ui.h"
#include "ff/ff_xlsx_reader.h"
#include "history/history.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/layers/generic_box.h"
#include "ui/controls/warning_tooltip.h"
#include "ui/effects/animation_value.h"
#include "ui/painter.h"
#include "ui/rect_part.h"
#include "ui/qt_object_factory.h"
#include "ui/text/text.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"
#include "styles/style_basic.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QEvent>
#include <QtCore/QDateTime>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QStandardPaths>
#include <QtCore/QStringList>
#include <QtGui/QCursor>
#include <QtGui/QMouseEvent>

#include <rpl/rpl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

namespace Ff {
namespace {

// 与「文件类型」那一排勾选项的个数保持一致。全勾时判断"等于全集"用。
constexpr auto kFileTypeCount = 5;

// 目录结构 / 文件名规则的默认值。
//
// 必须是**纯 ASCII**，所以用 fromLatin1 而不是 u""_q —— 它们只含 `{}` 和字母，
// 没有本地化问题，写成字面量反而能保证和引擎侧比较时逐字节一致。
constexpr auto kDefaultDirStruct = "{chatName}";
constexpr auto kDefaultFileNameRule = "{originalFileName}";

// 占位符清单。**不能写进 lang.strings** —— codegen 会把 `{xxx}` 当成命名占位符
// 解析成 `tr::phrase<lngtag_xxx>`，含花括号的 key 会直接编译失败
// （`{count}` 那次也是同一个坑）。所以中文引导语走 lang，纯 ASCII 的 token
// 列表在 C++ 里拼 —— 它们本来就是"要用户手打进去的代码"，不是文案。
//
// 注意**只能用 `u"..."_q`**：这里一旦混进中文，用 `QString::fromLatin1`
// 会把 UTF-8 字节按 Latin-1 解释，界面上就是 `æè¯´æ˜Ž` 那种乱码。
[[nodiscard]] QString NamingPlaceholders() {
	return u"目录结构可用：\n"
		"{chatName} {taskName} {senderName} {messageContent}\n"
		"{messageTimeMinute} {messageTimeHour} {messageTimeDay}\n"
		"{messageTimeMonth} {messageTimeYear}\n"
		"{topicName} {replyContent} {replyTime}\n"
		"\n"
		"文件名另可用：\n"
		"{originalFileName} {randomString} {incrementNumber}"_q;
}

[[nodiscard]] QString DefaultFolder() {
	const auto downloads = QStandardPaths::writableLocation(
		QStandardPaths::DownloadLocation);
	return downloads.isEmpty()
		? QString()
		: QDir::toNativeSeparators(downloads);
}

// ---- 编辑已有任务：把存下来的参数读回控件 ----
//
// 这些函数只读本框自己写出去的那几个键。读不出来就给空值，
// 让控件保持默认 —— **不要**在这里做"补默认值"的判断，
// 默认值在哪写就在哪读，两边分开会漂。

[[nodiscard]] std::vector<not_null<PeerData*>> PeersFromParams(
		not_null<Data::Session*> data,
		const QJsonObject &params,
		const QString &key) {
	auto result = std::vector<not_null<PeerData*>>();
	for (const auto &value : params.value(key).toArray()) {
		const auto id = qint64(value.toObject().value(u"chatId"_q).toDouble());
		if (id <= 0) {
			continue;
		}
		const auto peerId = PeerId(uint64(id));
		// 找不到也**不能丢**：丢掉等于保存时这个会话从任务里消失，
		// 而且用户看不出来（他看到的只是"少选了一个"）。
		// `peerLoaded` 优先（名字是全的），退回 `peer()` 建占位把 id 保住。
		if (const auto loaded = data->peerLoaded(peerId)) {
			result.push_back(loaded);
		} else {
			result.push_back(data->peer(peerId));
		}
	}
	return result;
}

[[nodiscard]] std::vector<QString> StringArray(
		const QJsonObject &params,
		const QString &key) {
	auto result = std::vector<QString>();
	for (const auto &value : params.value(key).toArray()) {
		const auto text = value.toString();
		if (!text.isEmpty()) {
			result.push_back(text);
		}
	}
	return result;
}

// `dirStruct` 是 `[{text: "..."}, ...]`，界面上用 `/` 分隔。
// 反向拼不回来就等于用户每次编辑都得重打一遍目录结构。
[[nodiscard]] QString DirStructText(const QJsonObject &params) {
	auto parts = QStringList();
	for (const auto &value : params.value(u"dirStruct"_q).toArray()) {
		const auto text = value.toObject().value(u"text"_q).toString();
		if (!text.isEmpty()) {
			parts.push_back(text);
		}
	}
	return parts.join(QChar('/'));
}

// 改写配置里的两个列表（`replaceTextFrom` / `replaceTextTo`）。
// 界面上是"逗号分隔"，写出去时按逗号拆 —— 这里用 `, ` 拼回去，
// 用户看着就是自己当初输入的样子（多一个空格不影响再次拆分）。
[[nodiscard]] QString JoinedList(
		const QJsonObject &object,
		const QString &key) {
	auto parts = QStringList();
	for (const auto &value : object.value(key).toArray()) {
		const auto text = value.toString();
		if (!text.isEmpty()) {
			parts.push_back(text);
		}
	}
	return parts.join(u", "_q);
}

// `replaceLinkText` 是候选列表，界面上只暴露一个输入框 —— 取第一条。
[[nodiscard]] QString FirstString(
		const QJsonObject &object,
		const QString &key) {
	const auto array = object.value(key).toArray();
	return array.isEmpty() ? QString() : array.at(0).toString();
}

// 0 = 不限 / 1 = 横屏 / 2 = 竖屏。引擎只认 video/photo 两个 mode 键，
// 界面上是一个控件 —— 读哪个都行，读视频那个。
[[nodiscard]] int OrientFromParams(const QJsonObject &params) {
	const auto mode = params.value(u"videoResolutionMode"_q).toString();
	if (mode == u"landscape"_q) {
		return 1;
	} else if (mode == u"portrait"_q) {
		return 2;
	}
	return 0;
}

// 数字输入框的初值。<= 0 一律给空串（控件显示 placeholder），
// 写 "0" 会让用户以为这一项被设成了 0。
[[nodiscard]] QString NumberText(
		const QJsonObject &params,
		const QString &key) {
	const auto value = qint64(params.value(key).toDouble());
	return (value > 0) ? QString::number(value) : QString();
}

// 选中会话的显示值：单会话就是名字，多会话"第一个 +N"。
// 空 = 没选，控件会显示 placeholder。
[[nodiscard]] QString ChatValue(
		const std::vector<not_null<PeerData*>> &peers) {
	if (peers.empty()) {
		return QString();
	}
	auto result = peers.front()->name();
	if (peers.size() > 1) {
		// 不为多会话单独加一条 lang key —— 拼接已经够清楚，
		// 少一个 key 就少一次全量重编。
		result += u" +"_q + QString::number(int(peers.size()) - 1);
	}
	return result;
}

// 把"逗号分隔"的输入拆成列表。中文逗号也算 —— 用户写中文文案时
// 输入法给的是全角逗号，只认半角会让他填了半天没生效。
[[nodiscard]] std::vector<QString> SplitRewriteList(const QString &value) {
	auto result = std::vector<QString>();
	auto normalized = value;
	normalized.replace(QChar(0xFF0C), QChar(','));
	for (const auto &part : normalized.split(QChar(','), Qt::SkipEmptyParts)) {
		const auto text = part.trimmed();
		if (!text.isEmpty()) {
			result.push_back(text);
		}
	}
	return result;
}

// ---- 时间范围 ----

// 用户填的时间：只有日期、日期+分钟、日期+秒，三种都认，本地时区解释。
//
// 带秒的那组不是给用户手输的，是为了**编辑回填**：保存写的是
// `yyyy-MM-dd HH:mm:ss`（引擎 `TaskFilter::Millis()` 只认这个格式），
// 回填后再点保存必须还能解析出来，否则"编辑一下没改时间也报格式错"。
//
// `endOfDay` 只对"只有日期"的那种生效：结束时间填 2026-01-31 时用户的意思
// 是"包含 31 号一整天"，取 00:00 会把当天全部排除掉。
[[nodiscard]] std::optional<qint64> ParseWallTime(
		const QString &text,
		bool endOfDay) {
	const auto trimmed = text.trimmed();
	if (trimmed.isEmpty()) {
		return std::nullopt;
	}
	static const auto kDateOnly = std::array{
		u"yyyy-MM-dd"_q,
		u"yyyy-M-d"_q,
		u"yyyy/MM/dd"_q,
		u"yyyy/M/d"_q,
	};
	static const auto kDateTime = std::array{
		u"yyyy-MM-dd HH:mm:ss"_q,
		u"yyyy-M-d H:mm:ss"_q,
		u"yyyy/MM/dd HH:mm:ss"_q,
		u"yyyy/M/d H:mm:ss"_q,
		u"yyyy-MM-dd HH:mm"_q,
		u"yyyy-M-d H:mm"_q,
		u"yyyy/MM/dd HH:mm"_q,
		u"yyyy/M/d H:mm"_q,
	};
	for (const auto &format : kDateTime) {
		const auto parsed = QDateTime::fromString(trimmed, format);
		if (parsed.isValid()) {
			return parsed.toMSecsSinceEpoch();
		}
	}
	for (const auto &format : kDateOnly) {
		const auto parsed = QDateTime::fromString(trimmed, format);
		if (parsed.isValid()) {
			return endOfDay
				? (parsed.addDays(1).toMSecsSinceEpoch() - 1)
				: parsed.toMSecsSinceEpoch();
		}
	}
	return std::nullopt;
}

// ---- 比较操作符 ----

// 0 = 不限 / 1 = 不小于(gte) / 2 = 不大于(lte)。
// 引擎只认 gte / lte 两个值，其它一律不生效（见 TaskFilter::size）。
[[nodiscard]] int OperatorFromParams(
		const QJsonObject &params,
		const QString &key) {
	const auto value = params.value(key).toString();
	return (value == u"gte"_q) ? 1 : (value == u"lte"_q) ? 2 : 0;
}

[[nodiscard]] QString OperatorValue(int index) {
	return (index == 1) ? u"gte"_q : (index == 2) ? u"lte"_q : QString();
}

// ---- 单位 ----

// 大小：引擎 Measure() 只认 KB / MB / GB，认不出按字节。
[[nodiscard]] QString SizeUnitValue(int index) {
	return (index == 1) ? u"MB"_q : (index == 2) ? u"GB"_q : u"KB"_q;
}

[[nodiscard]] int SizeUnitIndex(const QString &unit) {
	return (unit == u"MB"_q) ? 1 : (unit == u"GB"_q) ? 2 : 0;
}

// 时长：引擎 MeasureSeconds() 认"秒" / "分钟" / "小时" 三个中文值。
[[nodiscard]] QString DurationUnitValue(int index) {
	return (index == 1)
		? u"分钟"_q
		: (index == 2)
		? u"小时"_q
		: u"秒"_q;
}

[[nodiscard]] int DurationUnitIndex(const QString &unit) {
	return (unit == u"分钟"_q) ? 1 : (unit == u"小时"_q) ? 2 : 0;
}

// ---- 数值 ----
//
// 用户会填小数：原版的输入框是 `step=0.01`，写 "1.5" MB、"0.5" 分钟都合法。
// 而引擎的 `sizeValue` / `durationValue` 是 **qint64**，`Measure()` /
// `MeasureSeconds()` 也是整数乘法 —— 直接 `toLongLong()` 会把 "0.5" 变成 0，
// 于是 `sizeValue <= 0` 命中"不筛"分支，条件**静默消失**（用户以为筛上了，
// 结果全下）。换算逻辑在 `TaskFilter::NormalizeSize` / `NormalizeDuration`，
// 和 `Measure()` 放在一起，有离线断言锁着。
[[nodiscard]] std::optional<double> ParseAmount(const QString &text) {
	const auto trimmed = text.trimmed();
	if (trimmed.isEmpty()) {
		return std::nullopt;
	}
	auto ok = false;
	const auto value = trimmed.toDouble(&ok);
	if (!ok || value <= 0.) {
		return std::nullopt;
	}
	return value;
}

// ---- 成员 ----

// 把 "@用户名 / 数字 id" 解析成 user id 列表。
//
// 用户名要走本地 peer 表：查不到就返回 false，让调用方 toast。
// **不在这里发 RPC** —— 建任务框里做异步请求，用户点了保存还得等网络，
// 失败后连框都关了，体验比"直接说找不到"差得多。
[[nodiscard]] bool ParseMemberIds(
		not_null<Data::Session*> data,
		const QString &text,
		std::vector<qint64> *out,
		QString *bad) {
	for (const auto &token : SplitRewriteList(text)) {
		auto name = token;
		if (name.startsWith(QChar('@'))) {
			name = name.mid(1);
		}
		const auto numeric = name.toLongLong();
		if (numeric > 0) {
			out->push_back(numeric);
			continue;
		}
		const auto peer = data->peerByUsername(name);
		if (!peer || !peer->isUser()) {
			*bad = token;
			return false;
		}
		out->push_back(peer->id.value);
	}
	return true;
}

// 回填：只取第一条 `chatMembers`（引擎按 chatId 匹配，UI 只支持单会话）。
//
// 注意 `includeUsers` 的元素是 `{userId: N}` **对象**，不是裸数字 ——
// 引擎侧 `UserIds()` 只认对象，写成数字会被读成 0（等于筛掉所有人）。
[[nodiscard]] QString MembersText(const QJsonObject &params) {
	const auto array = params.value(u"chatMembers"_q).toArray();
	if (array.isEmpty()) {
		return QString();
	}
	auto parts = QStringList();
	for (const auto &value
		: array[0].toObject().value(u"includeUsers"_q).toArray()) {
		parts.push_back(QString::number(
			qint64(value.toObject().value(u"userId"_q).toDouble())));
	}
	return parts.join(u", "_q);
}

// 「说明」气泡的"点别处关闭"。
//
// `Ui::WarningTooltip` 自己没有这个能力 —— 它只按 `duration` 计时关闭
// （我们给了 60 秒，因为占位符表有十几行）。于是气泡弹出后就一直盖在表单上，
// 用户实测"点开后关闭不了"，只能等一分钟或者干脆关掉整个窗口。
//
// 这里在应用级盯鼠标按下：除了「说明」按钮自己（它负责 toggle），
// 任何一次点击都关掉气泡。父对象传 `box`，窗口一关过滤器跟着没。
class TooltipClickCloser final : public QObject {
public:
	TooltipClickCloser(
		QObject *parent,
		not_null<QWidget*> ignore,
		Fn<void()> close)
	: QObject(parent)
	, _ignore(ignore)
	, _close(std::move(close)) {
	}

	bool eventFilter(QObject *watched, QEvent *event) override {
		if (event->type() == QEvent::MouseButtonPress) {
			if (const auto widget = qobject_cast<QWidget*>(watched)) {
				// 点在「说明」按钮（或它内部）上时不处理：那是 toggle。
				if (widget == _ignore || _ignore->isAncestorOf(widget)) {
					return false;
				}
			}
			_close();
		}
		return false;
	}

private:
	const not_null<QWidget*> _ignore;
	const Fn<void()> _close;

};

// 卡片里的一行"标签 + 控件"。
//
// 设计稿的行距是 14（卡片 gap），标签和控件之间隔 7 —— 后者由
// `Design::Field` 自己负责，这里只管行与行之间。
template <typename Widget>
[[nodiscard]] not_null<Design::Field*> AddFieldRow(
		not_null<Ui::VerticalLayout*> body,
		const QString &label,
		object_ptr<Widget> content,
		int topGap = BoxDesign::CardGap) {
	return body->add(
		object_ptr<Design::Field>(
			body,
			label,
			std::move(content)),
		style::margins(0, topGap, 0, 0),
		style::al_top);
}

// 一行小标签（"文件类型" / "方向（...）" / "文件大小（可选）"）。
[[nodiscard]] not_null<Design::Hint*> AddLabel(
		not_null<Ui::VerticalLayout*> body,
		const QString &text,
		int topGap) {
	return body->add(
		object_ptr<Design::Hint>(
			body,
			text,
			Design::Hint::Kind::Label),
		style::margins(0, topGap, 0, BoxDesign::LabelGap),
		style::al_top);
}

// 筛选条件卡片里"一个维度"（标签 + 选项）的间距：设计稿 gap=16。
inline constexpr auto kFilterGap = 16;

// 纯文字说明（不在卡片里的那种）。
[[nodiscard]] not_null<Design::Hint*> AddHint(
		not_null<Ui::VerticalLayout*> body,
		const QString &text,
		int topGap,
		Design::Hint::Kind kind = Design::Hint::Kind::Hint) {
	return body->add(
		object_ptr<Design::Hint>(body, text, kind),
		style::margins(0, topGap, 0, 0),
		style::al_top);
}

// 「用文件名作为文案」这类会改 params 的勾选行，统一薄封装。
[[nodiscard]] not_null<Design::CheckLine*> AddCheckLine(
		not_null<Ui::VerticalLayout*> body,
		const QString &text,
		bool checked,
		int topGap = BoxDesign::CardGap,
		const QString &note = QString()) {
	return body->add(
		object_ptr<Design::CheckLine>(body, text, checked, note),
		style::margins(0, topGap, 0, 0),
		style::al_top);
}

// ---- 尺寸/时长筛选的单位 ----

// 引擎认的 KB / MB / GB 三档（`TaskFilter::NormalizeSize` 的入参）。
[[nodiscard]] std::vector<QString> SizeUnits() {
	return { u"KB"_q, u"MB"_q, u"GB"_q };
}

// 引擎认的 秒 / 分钟 / 小时 三档。
[[nodiscard]] std::vector<QString> DurationUnits() {
	return { u"秒"_q, u"分钟"_q, u"小时"_q };
}

// 比较模式（不限 / 不小于 / 不大于），顺序和 `OperatorFromParams` 一致。
[[nodiscard]] std::vector<QString> Operators() {
	return {
		Lang::OpAny(),
		Lang::OpGte(),
		Lang::OpLte(),
	};
}

} // namespace

// ============================================================
//  批量下载 / 批量转发
// ============================================================

void CreateTaskBox(not_null<Ui::GenericBox*> box, CreateTaskArgs args) {
	using namespace Design;

	const auto editing = args.editing();
	const auto controller = args.controller;
	const auto session = &controller->session();
	const auto queue = QueueFor(session);

	// 编辑时以**原参数**为底，只覆盖本框拥有的键。
	// 从零重建会把本框不负责的键（`taskTitle` / 节流配置 / 别的入口写进去的
	// 键）静默清空 —— 用户只是改个上限，结果节流没了。
	const auto &seed = args.editingParams;

	// 评论区任务的根消息 id：新建时由入口（右键「下载该帖评论」）带进来，
	// 编辑时从原参数读回来 —— 只看 `args` 的话，编辑一条 REPLIES 任务会把
	// `repliesRootId` 清掉、退化成"下整个会话"。
	const auto repliesRoot = (args.repliesRootId > 0)
		? args.repliesRootId
		: MsgId(int(seed.value(u"repliesRootId"_q).toDouble()));

	// 转发框和下载框共用这一个函数：转发多两块卡片（执行频率、转发目标与
	// 替换），并去掉"保存与命名"。`forwardByDefault` 只表示"从转发入口
	// 进来"，编辑一条已有转发任务时它可能为 false —— 所以真正该看的是
	// "有没有转发目标 / 参数里有没有 targetChats"。
	const auto forward = args.forwardByDefault;

	auto initial = std::vector<not_null<PeerData*>>();
	if (editing) {
		initial = PeersFromParams(&session->data(), seed, u"chats"_q);
	} else if (const auto preloaded = args.peerId
		? session->data().peerLoaded(args.peerId)
		: nullptr) {
		initial.push_back(preloaded);
	}
	const auto chosen = std::make_shared<std::vector<not_null<PeerData*>>>(
		std::move(initial));
	// 转发目标也是多选：tg-ff 的 `targetChats` 是数组，一条消息要发给每个目标。
	const auto targets = std::make_shared<std::vector<not_null<PeerData*>>>(
		editing
			? PeersFromParams(&session->data(), seed, u"targetChats"_q)
			: std::vector<not_null<PeerData*>>());

	// ============================================================
	//  外壳
	// ============================================================
	//
	// `GenericBox` 自己那套（标题栏 + ScrollArea + `boxRowPadding`）做不出
	// 设计稿的 68px 标题栏和 30px 内边距，所以 `setNoContentMargin(true)`
	// 后只放一个自绘的 `Shell`：标题栏和两栏内容由它画 / 排。
	//
	// 底栏（取消 / 确认）走 `setPinnedToBottomContent` 固定在弹窗底部。
	// **必须在 `Shell` 之前建**：底栏的布局（`resizeToWidth`、
	// `setInnerBottomSkip`、`move()`）全在 `GenericBox::prepare()` 里，而
	// prepare 由 `setDelegate()` 触发、早于本函数体；之后再设置只会存指针。
	// 这里尽早挂上，至少能赶上第一次 `setDimensions` 时的重排。
	// 本弹窗的按钮是自绘在 `Shell::Footer` 里、由 pinned-to-bottom 钉住的，
	// 不走官方 `addButton()`。而 `BoxLayerWidget` 会无条件给"按钮条"留
	// 10 + 34 + 10 = 54px，于是弹窗底部多出一条什么都没有的纯白。
	//
	// **必须排在 `setNoContentMargin(true)` 之前**：那句会立刻 `updateSize()`
	// 按当前样式算一次高度，而 `setStyle()` 只重算 `_realHeightMax`、不会
	// 重算高度 —— 顺序反了就得等下一次内容尺寸变化才纠正过来。
	Design::Shell::DropUnusedButtonStrip(box);
	box->setWidth(BoxDesign::Width);
	box->setNoContentMargin(true);
	// 标题栏和底栏都必须在 `Shell` 之前挂（见 `PrepareHeader` /
	// `PrepareFooter`）。标题栏走 pinned-to-top，所以内容滚动时头部不动。
	const auto header = Design::Shell::PrepareHeader(box);
	const auto footer = Design::Shell::PrepareFooter(box);
	const auto shell = box->addRow(
		object_ptr<Design::Shell>(box, header, footer),
		style::margins());

	shell->setCaption(
		editing
			? Lang::EditTitle()
			: forward
			? Lang::ForwardTitle()
			: Lang::DownloadTitle(),
		forward ? Lang::ForwardSubtitle() : Lang::DownloadSubtitle());
	shell->setFooterHint(
		forward ? Lang::ForwardFooter() : Lang::DownloadFooter());
	shell->setConfirmText(
		editing ? Lang::Save() : Lang::Confirm());

	// ============================================================
	//  左栏 · 任务来源
	// ============================================================
	const auto sourceCard = shell->addGroup(
		shell->left(),
		forward ? Lang::GroupSourceMessage() : Lang::GroupSource());

	const auto name = AddFieldRow(
		sourceCard->body(),
		Lang::Name(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::NamePlaceholder()),
			editing
				? args.editingName
				: (!args.nameHint.isEmpty()
					? args.nameHint
					: (chosen->empty()
						? QString()
						: chosen->front()->name()))),
		0);
	const auto nameInput = name->input();

	const auto chatField = AddFieldRow(
		sourceCard->body(),
		forward ? Lang::SourceChat() : Lang::ChatLabel(),
		object_ptr<Design::Dropdown>(
			nullptr,
			Lang::ChooseChat()));
	const auto chat = static_cast<Design::Dropdown*>(
		chatField->content().get());
	chat->setValue(ChatValue(*chosen));

	// ============================================================
	//  左栏 · 筛选条件（可选）
	// ============================================================
	//
	// 键名严格对齐 TaskFilter::FromParams：
	//   fileTypes / sizeOperator / sizeValue / sizeUnit /
	//   durationOperator / durationValue / durationUnit /
	//   contentKeywords / excludeKeywords
	// 值也必须是它认的那几个字面量（"photo" / "gte" / "MB"…），
	// 否则筛选会静默失效。
	const auto filterCard = shell->addGroup(
		shell->left(),
		Lang::GroupFilter());
	auto filterBody = filterCard->body();

	AddLabel(filterBody, Lang::Types(), 0);

	// 默认全勾 = 不限。TaskFilter 的 fileTypes 是**白名单**语义，
	// 空数组才表示"不筛"；全勾时干脆不传这个键，省得白名单和全集对不上。
	const auto types = filterBody->add(
		object_ptr<Design::CheckRow>(
			filterBody,
			std::vector<std::pair<QString, QString>>{
				{ MediaType::Photo(), Lang::TypePhoto() },
				{ MediaType::Video(), Lang::TypeVideo() },
				{ MediaType::Audio(), Lang::TypeAudio() },
				{ MediaType::Document(), Lang::TypeDocument() },
				{ MediaType::Animation(), Lang::TypeAnimation() },
			},
			true,
			BoxDesign::RowGapWide),
		style::margins(),
		style::al_top);
	// 只有**存了白名单**才回填。写出去时"全勾"是不写这个键的，
	// 所以键不存在 = 不限 = 保持默认全勾，别在这里勾成一个都不剩。
	if (editing && seed.contains(u"fileTypes"_q)) {
		types->setCheckedKeys(StringArray(seed, u"fileTypes"_q));
	}

	AddLabel(filterBody, Lang::Orient(), kFilterGap);

	// 值：0 = 不限（"all"）、1 = 横屏、2 = 竖屏。
	//
	// 两个反直觉的地方照抄原版，不"修好"：
	//   1. 档位比的是**短边**，480p = 400..560 闭区间，档位之间有空档；
	//   2. **方向和档位必须同时给**才生效。所以标题里直接写明依赖。
	const auto orient = filterBody->add(
		object_ptr<Design::RadioRow>(
			filterBody,
			std::vector<std::pair<int, QString>>{
				{ 0, Lang::OrientAll() },
				{ 1, Lang::OrientLandscape() },
				{ 2, Lang::OrientPortrait() },
			},
			editing ? OrientFromParams(seed) : 0,
			BoxDesign::RadioGap),
		style::margins(),
		style::al_top);

	AddLabel(filterBody, Lang::VideoRes(), kFilterGap);

	// 值必须是引擎认的那五个字面量。中文那两个走 TaskFilter 的取值函数，
	// 别自己拼。
	const auto makeRungs = [&](not_null<Ui::VerticalLayout*> parent) {
		return parent->add(
			object_ptr<Design::CheckRow>(
				parent,
				std::vector<std::pair<QString, QString>>{
					{ TaskFilter::RungSmallerValue(), Lang::ResSmaller() },
					{ u"480p"_q, u"480p"_q },
					{ u"720p"_q, u"720p"_q },
					{ u"1080p"_q, u"1080p"_q },
					{ TaskFilter::RungLargerValue(), Lang::ResLarger() },
				},
				false,
				BoxDesign::RowGapNarrow),
			style::margins(),
			style::al_top);
	};
	const auto videoRungs = makeRungs(filterBody);

	AddLabel(filterBody, Lang::PhotoRes(), kFilterGap);
	const auto photoRungs = makeRungs(filterBody);

	// 档位是"勾哪几档就只留哪几档"，键不存在 = 不筛 = 一个都不勾。
	// 所以这里不能像 fileTypes 那样"缺键就保持默认"：默认本来就全不勾。
	if (editing) {
		videoRungs->setCheckedKeys(StringArray(seed, u"videoResolutions"_q));
		photoRungs->setCheckedKeys(StringArray(seed, u"photoResolutions"_q));
	}

	// ---- 方向 → 档位的联动 ----
	//
	// `TaskFilter::resolution()` 照抄了原版的一条反直觉规则：
	//   byMode = !mode.isEmpty() && (mode != "all")
	//   if (!byMode && !byRung) return true;      // 两个都没设 → 全放行
	// 也就是说方向选「不限」（mode = "all"）时，"是不是横屏/竖屏"这一维
	// 完全不判断了 —— 但**不代表档位彻底无效**：只要勾了档位（byRung），
	// 后面仍会按宽高筛，只是筛的时候不再区分横竖。
	//
	// 所以在这个组合下勾 720p / 1080p，行为是"横竖不分地按清晰度筛"，
	// 并不是用户看着这个词想表达的"横屏 720p"。光靠文字说明不够（用户
	// 不会先读再勾），所以这里把两排档位置灰：禁用态下既点不动、也就
	// 不会带着一个语义对不上的条件去提交。方向改回横屏 / 竖屏时立刻恢复。
	//
	// 初始态由 `OrientFromParams()` 决定 —— 编辑一条"方向=all 但档位有值"
	// 的旧任务时，档位应该一进来就是灰的。
	const auto syncRungsEnabled = [=](int value) {
		const auto enabled = (value != 0);
		videoRungs->setEnabled(enabled);
		photoRungs->setEnabled(enabled);
	};
	orient->changed = [=](int value) { syncRungsEnabled(value); };
	syncRungsEnabled(orient->current());

	// ============================================================
	//  左栏 · 数值与时间范围
	// ============================================================
	const auto measureCard = shell->addGroup(
		shell->left(),
		Lang::GroupMeasure());
	auto measureBody = measureCard->body();

	AddLabel(measureBody, Lang::SizeTitle(), 0);

	// 引擎 `TaskFilter::size()` 认 gte / lte 两个操作符、KB / MB / GB 三个单位。
	const auto sizeRow = measureBody->add(
		object_ptr<Design::MeasureRow>(
			measureBody,
			Operators(),
			editing ? OperatorFromParams(seed, u"sizeOperator"_q) : 0,
			rpl::single(Lang::ValuePlaceholder()),
			editing ? NumberText(seed, u"sizeValue"_q) : QString(),
			SizeUnits(),
			editing ? SizeUnitIndex(seed.value(u"sizeUnit"_q).toString()) : 1),
		style::margins(),
		style::al_top);

	AddLabel(measureBody, Lang::DurationTitle(), kFilterGap);

	// 引擎只对 video / audio 生效，而且要求文件本身有时长 ——
	// 给文档配时长条件不会把文档全筛掉（见 TaskFilter::duration）。
	const auto durationRow = measureBody->add(
		object_ptr<Design::MeasureRow>(
			measureBody,
			Operators(),
			editing ? OperatorFromParams(seed, u"durationOperator"_q) : 0,
			rpl::single(Lang::ValuePlaceholder()),
			editing ? NumberText(seed, u"durationValue"_q) : QString(),
			DurationUnits(),
			editing ? DurationUnitIndex(seed.value(u"durationUnit"_q).toString())
				: 0),
		style::margins(),
		style::al_top);

	// ============================================================
	//  右栏 · 范围与关键词
	// ============================================================
	const auto scopeCard = shell->addGroup(
		shell->right(),
		Lang::GroupScope());
	auto scopeBody = scopeCard->body();

	// 两个独立输入框而不是日期选择器：tdesktop 没有现成的"日期 + 时间"
	// 选择控件，硬造一个要写日历弹层；而这两个值本来就可选，输入框 + 格式
	// 提示够用。扫描侧会用 `startTime` 做提前收尾。
	const auto timeRow = scopeBody->add(
		object_ptr<Design::Row>(scopeBody),
		style::margins(),
		style::al_top);
	const auto fromField = timeRow->addField(
		Lang::FromTime(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::TimePlaceholder()),
			editing ? seed.value(u"startTime"_q).toString() : QString()));
	const auto toField = timeRow->addField(
		Lang::ToTime(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::TimePlaceholder()),
			editing ? seed.value(u"endTime"_q).toString() : QString()));
	const auto fromTime = fromField->input();
	const auto toTime = toField->input();

	// 格式说明贴着时间行：留空不限这条最容易漏看，放控件正下方而不是
	// 段落末尾。
	AddHint(
		scopeBody,
		Lang::TimeHint(),
		7);

	// ---- 指定成员 ----
	//
	// 引擎的 `members` 是**按会话**的（`ChatMembers { chatId, includeUsers }`），
	// 所以只支持单会话任务：多会话时同一个 userId 在别的群里可能是另一个人。
	const auto membersField = AddFieldRow(
		scopeBody,
		Lang::Members(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::MembersHint()),
			editing ? MembersText(seed) : QString()),
		BoxDesign::CardGap - 2);
	const auto members = membersField->input();

	const auto keywordsRow = scopeBody->add(
		object_ptr<Design::Row>(scopeBody),
		style::margins(0, BoxDesign::CardGap, 0, 0),
		style::al_top);
	const auto includes = keywordsRow->addField(
		Lang::Includes(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::IncludesPlaceholder()),
			editing
				? seed.value(u"contentKeywords"_q).toString()
				: QString()))->input();
	const auto excludes = keywordsRow->addField(
		Lang::Excludes(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::ExcludesPlaceholder()),
			editing
				? seed.value(u"excludeKeywords"_q).toString()
				: QString()))->input();

	// ============================================================
	//  左栏（转发）· 执行频率
	// ============================================================
	//
	// 原版是两个任务级设置（`setting_k_taskForwardInterval`…），tdesktop 侧
	// 没有设置页，所以按任务给。这段 UI 目前只把值收上来，**不写进 params**
	// —— 引擎侧还没有读这个键的代码，写了等于让用户以为调了有用。
	//
	// 等引擎读了这个键再接上；在那之前用一句 hint 说明状态。
	Design::IntervalRow *intervalRow = nullptr;
	if (forward) {
		const auto intervalCard = shell->addGroup(
			shell->left(),
			Lang::GroupInterval());
		intervalRow = intervalCard->body()->add(
			object_ptr<Design::IntervalRow>(
				intervalCard->body(),
				Lang::EveryOne(),
				QStringLiteral("5"),
				Lang::UntilText(),
				std::vector<QString>{ u"秒"_q, u"分钟"_q, u"小时"_q },
				Lang::OnceText()),
			style::margins(),
			style::al_top);
	}

	// ============================================================
	//  右栏 · 转发目标与替换（仅转发）
	// ============================================================
	//
	// 原样转发改不了正文（服务端复制，caption 跟着走），想改就只能把正文
	// 当新消息发出去 —— 代价是目标会话里不再显示"转发自 xxx"。
	//
	// 键名照抄原版那七个（`removeLinkInfo` / `replaceLinkText` /
	// `replaceTextFrom` / `replaceTextTo` / `replaceAllTextFile` /
	// `prefixText` / `suffixText`）：它们是前端面板写进配置的字符串，
	// 改名等于让已存配置失效。
	Design::CheckLine *rewrite = nullptr;
	Ui::InputField *rewritePrefix = nullptr;
	Ui::InputField *rewriteSuffix = nullptr;
	Ui::InputField *rewriteFrom = nullptr;
	Ui::InputField *rewriteTo = nullptr;
	Ui::InputField *rewriteLink = nullptr;
	Ui::InputField *rewriteAll = nullptr;
	Design::Dropdown *targetField = nullptr;

	if (forward) {
		const auto forwardCard = shell->addGroup(
			shell->right(),
			Lang::GroupForward());
		auto forwardBody = forwardCard->body();

		const auto targetRow = AddFieldRow(
			forwardBody,
			Lang::ForwardTo(),
			object_ptr<Design::Dropdown>(
				nullptr,
				Lang::TargetChatPlaceholder()),
			0);
		targetField = static_cast<Design::Dropdown*>(
			targetRow->content().get());
		targetField->setValue(ChatValue(*targets));

		// 七个键只在总开关为真时生效，但**读的时候不判开关** ——
		// 用户关掉再打开不该丢掉之前填的内容。
		const auto change = seed.value(u"forwardTextChange"_q).toObject();

		rewrite = AddCheckLine(
			forwardBody,
			tr::lng_ff_create_rewrite(tr::now),
			editing && seed.value(u"forwardTextChangeEnabled"_q).toBool(),
			BoxDesign::CardGap);

		// 带媒体的消息需要"下载源媒体再上传"才能换 caption（原版 `apply2`），
		// 那一条还没搬，所以现在会记失败。写在这里而不是只写进文档 ——
		// 用户开之前就该知道会有什么结果。
		forwardBody->add(
			object_ptr<Design::NoteBox>(
				forwardBody,
				tr::lng_ff_create_rewrite_hint(tr::now)),
			style::margins(0, BoxDesign::LabelGap + 3, 0, 0),
			style::al_top);

		rewritePrefix = AddFieldRow(
			forwardBody,
			tr::lng_ff_create_rewrite_prefix(tr::now),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(Lang::PrefixPlaceholder()),
				change.value(u"prefixText"_q).toString()))->input();
		// 前后缀并排（设计稿「前缀 / 后缀」是一行两列）。
		rewriteSuffix = AddFieldRow(
			forwardBody,
			tr::lng_ff_create_rewrite_suffix(tr::now),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(Lang::SuffixPlaceholder()),
				change.value(u"suffixText"_q).toString()))->input();

		// 两个列表**按下标配对**，取两边长度的较小值（原版
		// `TextHandler#listList()` 就是这么配的）。所以多写一个搜索词
		// 不会"多换一次"，只是那一对作废。
		const auto rewriteRow = forwardBody->add(
			object_ptr<Design::Row>(forwardBody),
			style::margins(0, BoxDesign::CardGap, 0, 0),
			style::al_top);
		rewriteFrom = rewriteRow->addField(
			tr::lng_ff_create_rewrite_from(tr::now),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(Lang::RewriteFromPlaceholder()),
				JoinedList(change, u"replaceTextFrom"_q)))->input();
		rewriteTo = rewriteRow->addField(
			tr::lng_ff_create_rewrite_to(tr::now),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(Lang::RewriteToPlaceholder()),
				JoinedList(change, u"replaceTextTo"_q)))->input();

		// 链接：填了就把正文里的链接区段整段换成它。
		rewriteLink = AddFieldRow(
			forwardBody,
			tr::lng_ff_create_rewrite_link(tr::now),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(Lang::RewriteLinkPlaceholder()),
				FirstString(change, u"replaceLinkText"_q)))->input();

		// 整篇替换表。填了之后**整篇替换优先于其它所有改写**
		// （引擎第 1 步早退：源文本连实体都不参与），所以搜索词 / 替换词 /
		// 链接 / 前后缀都会失效 —— 这一点写进上面的 hint 里了。
		const auto allRow = AddFieldRow(
			forwardBody,
			tr::lng_ff_create_rewrite_all(tr::now),
			object_ptr<Design::FieldWithButton>(
				nullptr,
				rpl::single(Lang::RewriteAllPlaceholder()),
				change.value(u"replaceAllTextFile"_q).toString(),
				Lang::BrowseFile()));
		rewriteAll = allRow->input();
		const auto allField = static_cast<Design::FieldWithButton*>(
			allRow->content().get());
		allField->setButtonCallback([=](not_null<Ui::InputField*> field) {
			FileDialog::GetOpenPath(
				box.get(),
				Lang::BrowseFile(),
				Lang::SendTableFilter(),
				crl::guard(box, [=](FileDialog::OpenResult &&result) {
					if (!result.paths.isEmpty()) {
						field->setText(QDir::toNativeSeparators(
							result.paths.front()));
					}
				}));
		});
	}

	// ============================================================
	//  右栏 · 保存与命名（仅下载）
	// ============================================================
	//
	// 引擎侧（`TaskNaming`）支持一整套占位符。`dirStruct` 的元素必须是
	// `{text: "..."}` 对象、**不能是裸字符串** —— `TaskNaming::DirParts()`
	// 只认对象（Java 侧同理），写字符串等于整段被跳过、所有文件平铺。
	Ui::InputField *folder = nullptr;
	Ui::InputField *dirField = nullptr;
	Ui::InputField *ruleField = nullptr;
	Ui::InputField *prefixField = nullptr;
	Ui::InputField *suffixField = nullptr;

	if (!forward) {
		const auto saveCard = shell->addGroup(
			shell->right(),
			Lang::GroupSave());
		auto saveBody = saveCard->body();

		const auto folderRow = AddFieldRow(
			saveBody,
			Lang::SaveTo(),
			object_ptr<Design::FieldWithButton>(
				nullptr,
				tr::lng_ff_create_folder(),
				editing
					? seed.value(u"saveFolder"_q).toString()
					: DefaultFolder(),
				Lang::BrowseFolder()),
			0);
		folder = folderRow->input();
		const auto folderField = static_cast<Design::FieldWithButton*>(
			folderRow->content().get());
		folderField->setButtonCallback([=](not_null<Ui::InputField*> field) {
			FileDialog::GetFolder(
				box.get(),
				Lang::BrowseFolder(),
				field->getLastText(),
				crl::guard(box, [=](const QString &result) {
					if (!result.isEmpty()) {
						field->setText(QDir::toNativeSeparators(result));
					}
				}));
		});

		dirField = AddFieldRow(
			saveBody,
			Lang::DirStruct(),
			object_ptr<Design::TextField>(
				nullptr,
rpl::single(QString::fromLatin1(kDefaultDirStruct)),
				editing
					? DirStructText(seed)
					: QString::fromLatin1(kDefaultDirStruct)))->input();

		// 「文件名规则」右侧挂一个「说明」链接：占位符清单一整段铺在框里
		// 太占地方，而且会把后面的控件挤下去。点一下才弹气泡。
		const auto ruleFieldWidget = saveBody->add(
			object_ptr<Design::Field>(
				saveBody,
				Lang::FileRule(),
				object_ptr<Design::TextField>(
					nullptr,
rpl::single(QString::fromLatin1(kDefaultFileNameRule)),
					editing
						? seed.value(u"fileNameRule"_q).toString()
						: QString::fromLatin1(kDefaultFileNameRule))),
			style::margins(0, BoxDesign::CardGap, 0, 0),
			style::al_top);
		const auto ruleFieldRow = ruleFieldWidget;
		ruleField = ruleFieldRow->input();

		// 60 秒是"读不完也不会被掐断"的上限，真正关闭靠点别处。
		constexpr auto kTipDuration = crl::time(60000);

		const auto tip = box->lifetime().make_state<Ui::WarningTooltip>();
		const auto shown = box->lifetime().make_state<bool>(false);
		const auto hideTip = [=] {
			if (*shown) {
				*shown = false;
				tip->hide(anim::type::normal);
			}
		};

		// 气泡到点会自己消失，但 `shown` 不会 —— 不同步的话下次点「说明」
		// 只会执行"关闭"，气泡再也弹不出来。
		const auto expiry = box->lifetime().make_state<base::Timer>();
		expiry->setCallback([=] { *shown = false; });

		// 点别处（含点气泡本身）关掉。见 `TooltipClickCloser`。
		QCoreApplication::instance()->installEventFilter(
			new TooltipClickCloser(box, ruleFieldRow, hideTip));

		ruleFieldRow->setAction(Lang::NamingHelp(), [=] {
			// 再点一次「说明」就收起来，不要又弹一个。
			if (*shown) {
				expiry->cancel();
				hideTip();
				return;
			}
			*shown = true;
			expiry->callOnce(kTipDuration);
			tip->show({
				.parent = box,
				.target = ruleFieldRow,
				.text = rpl::single(TextWithEntities{
					NamingPlaceholders(),
				}),
				.side = RectPart::Top,
				.duration = kTipDuration,
			});
		});

		const auto affixRow = saveBody->add(
			object_ptr<Design::Row>(saveBody),
			style::margins(0, BoxDesign::CardGap, 0, 0),
			style::al_top);
		prefixField = affixRow->addField(
			Lang::Prefix(),
			object_ptr<Design::TextField>(
				nullptr,
				rpl::single(Lang::PrefixPlaceholder()),
				editing
					? seed.value(u"fileNamePrefix"_q).toString()
					: QString()))->input();
		suffixField = affixRow->addField(
			Lang::Suffix(),
			object_ptr<Design::TextField>(
				nullptr,
				rpl::single(Lang::SuffixPlaceholder()),
				editing
					? seed.value(u"fileNameSuffix"_q).toString()
					: QString()))->input();
	}

	// ============================================================
	//  下拉 / 动作回调
	// ============================================================
	//
	// 必须放在所有控件建好之后：回调要捕获 name / targetField，
	// 而 C++ 的 lambda 只能捕获定义处已经可见的变量。
	chat->activated = [=] {
		const auto popup = Ui::CreateChild<ChatPickerPopup>(
			box.get(),
			session,
			ChatPickerPopup::Mode::Multi,
			*chosen,
			[=](std::vector<not_null<PeerData*>> peers) {
				*chosen = std::move(peers);
				chat->setValue(ChatValue(*chosen));
				// 任务名只在用户没自己填过时才跟着会话走：
				// 一旦他改过，就不该被后面勾的会话覆盖掉。
				if (nameInput->getLastText().trimmed().isEmpty()
					&& !chosen->empty()) {
					nameInput->setText(ChatValue(*chosen));
				}
			});
		popup->popupAt(chat);
	};

	if (targetField) {
		targetField->activated = [=] {
			const auto popup = Ui::CreateChild<ChatPickerPopup>(
				box.get(),
				session,
				ChatPickerPopup::Mode::Multi,
				*targets,
				[=](std::vector<not_null<PeerData*>> peers) {
					*targets = std::move(peers);
					targetField->setValue(ChatValue(*targets));
				});
			popup->popupAt(targetField);
		};
	}

	// ============================================================
	//  确认
	// ============================================================
	const auto create = [=] {
		const auto &peers = *chosen;
		const auto &targetPeers = *targets;

		// 以前这两处是直接 return —— 用户点"创建"什么都不会发生，
		// 看起来像按钮坏了。现在至少要说清楚缺什么。
		if (peers.empty()) {
			controller->showToast(tr::lng_ff_create_need_chat(tr::now));
			return;
		}
		// 评论区任务的"根消息 id"属于发起时那个会话。用户在这里把会话换掉，
		// 那个 id 就指向别人的另一条帖子 —— 跑起来只会 0 条命中。
		if (repliesRoot > 0
			&& (peers.size() != 1
				|| peers.front()->id != args.peerId)) {
			controller->showToast(tr::lng_ff_create_replies_single(tr::now));
			return;
		}
		// 「批量转发任务」进来的：目标必填。
		//
		// 必须放在"保存目录"那条判断**之前**：转发不落盘、不需要目录，
		// 先问目录会提示一个和用户意图无关的错。
		if (forward && targetPeers.empty()) {
			controller->showToast(
				tr::lng_ff_create_forward_required(tr::now));
			return;
		}
		// 转发不落盘，所以不需要保存目录；下载才要。
		if (!forward
			&& folder->getLastText().trimmed().isEmpty()) {
			controller->showToast(tr::lng_ff_create_need_folder(tr::now));
			return;
		}
		// 改写是"转发"的变体（把正文当新消息发出去），没有目标就无处可发。
		if (rewrite && rewrite->checked() && targetPeers.empty()) {
			controller->showToast(
				tr::lng_ff_create_rewrite_need_target(tr::now));
			return;
		}

		// 参数键名与 TaskFilter::FromParams / TaskNaming::FromParams 完全一致。
		// chats 是数组，TaskRunner 会按顺序逐个会话跑（串行，sink 共用）。
		//
		// `threadId` 只在"用户没换会话"时才写。新建时它恒为 0（话题入口
		// 已按用户要求去掉），值只来自编辑一条导入的 `TOPIC_*` 任务。
		const auto seedChat = [&] {
			const auto chats = seed.value(u"chats"_q).toArray();
			return chats.isEmpty() ? QJsonObject() : chats[0].toObject();
		}();
		const auto originChatId = editing
			? qint64(seedChat.value(u"chatId"_q).toDouble())
			: qint64(args.peerId.value);
		const auto samePeer = (peers.size() == 1)
			&& (originChatId != 0)
			&& (qint64(peers.front()->id.value) == originChatId);
		const auto originThread = editing
			? qint64(seedChat.value(u"threadId"_q).toDouble())
			: qint64(args.threadId);
		const auto keepTopic = (originThread > 0) && samePeer;
		auto chats = QJsonArray();
		for (const auto &peer : peers) {
			chats.push_back(QJsonObject{
				{ u"chatId"_q, double(peer->id.value) },
				{ u"threadId"_q, keepTopic ? double(originThread) : 0.0 },
				// `chatType` 在原版里**不是**"频道 / 普通会话"，而是
				// "带话题(2) / 不带(1)"：后端据此选
				// `GetMessageThreadHistory` 还是 `GetChatHistory`。
				{ u"chatType"_q, keepTopic ? 2.0 : 1.0 },
			});
		}
		// 编辑时以**原参数**为底：本框不负责的键（`taskTitle`、节流配置、
		// 别的入口写进去的键）必须原样留着。
		auto params = seed;
		params.insert(u"chats"_q, chats);
		if (!forward) {
			params.insert(u"saveFolder"_q, folder->getLastText());
		}

		// 链接任务的入口已按用户要求去掉。这里显式清掉残留的
		// `onlyMessageId`：留着它，一条普通会话任务会被引擎当成
		// "只下这一条"，跑出来 0 条还没人知道为什么。
		params.remove(u"onlyMessageId"_q);

		// 评论区任务：源是这一帖的评论（`messages.getReplies`），不是会话历史。
		// `messageId` 一起写，是为了导回原版能对上。
		if (repliesRoot > 0) {
			params.insert(u"repliesRootId"_q, double(repliesRoot.bare));
			params.insert(u"messageId"_q, double(repliesRoot.bare));
		} else {
			params.remove(u"repliesRootId"_q);
		}

		if (!forward) {
			// `dirStruct` 的元素必须是 `{text: "..."}` 对象，不能是裸字符串。
			// 空段直接丢（`//` 或末尾的 `/` 不会变出一层空目录名）。
			auto dirStruct = QJsonArray();
			for (const auto &part : dirField->getLastText().split(
					QChar('/'),
					Qt::SkipEmptyParts)) {
				const auto text = part.trimmed();
				if (!text.isEmpty()) {
					dirStruct.push_back(QJsonObject{ { u"text"_q, text } });
				}
			}
			params.insert(u"dirStruct"_q, dirStruct);

			// 留空 = 引擎自己按"原名 → 正文 → 时间 → 随机串"兜底，
			// 所以空串要照写，不能在这里补默认值。
			params.insert(
				u"fileNameRule"_q,
				ruleField->getLastText().trimmed());

			// 前后缀：引擎在 `TaskNaming::applyAffixes()` 里把它们贴在净化后
			// 的成品名上（扩展名保持在末尾）。空值删键，和别的可选字段一致。
			const auto prefix = prefixField->getLastText().trimmed();
			if (!prefix.isEmpty()) {
				params.insert(u"fileNamePrefix"_q, prefix);
			} else {
				params.remove(u"fileNamePrefix"_q);
			}
			const auto suffix = suffixField->getLastText().trimmed();
			if (!suffix.isEmpty()) {
				params.insert(u"fileNameSuffix"_q, suffix);
			} else {
				params.remove(u"fileNameSuffix"_q);
			}
		}

		if (!targetPeers.empty()) {
			// 键名与结构对齐 tg-ff 的 `targetChats`：数组，每项
			// {chatId, threadId, chatType}。TaskRunner::TargetChatIds()
			// 读的就是这个，一条消息会发给每个目标。
			auto targetChats = QJsonArray();
			for (const auto &peer : targetPeers) {
				targetChats.push_back(QJsonObject{
					{ u"chatId"_q, double(peer->id.value) },
					{ u"threadId"_q, 0.0 },
					{ u"chatType"_q, 1.0 },
				});
			}
			params.insert(u"targetChats"_q, targetChats);
			// 兼容只认单值的旧路径。
			params.insert(
				u"targetChatId"_q,
				double(targetPeers.front()->id.value));
		} else {
			// 编辑时把目标清空 = 改成纯下载任务。不删键的话原参数里的
			// 目标会留下来，任务照样往那些会话转发。
			params.remove(u"targetChats"_q);
			params.remove(u"targetChatId"_q);
		}

		// ---- 正文改写 ----
		//
		// 总开关 + `forwardTextChange` 对象。只有总开关为真 runner 才读那七个键。
		//
		// 空值一律**不写**，不写空串：引擎的 `IsSet()` 判的是"trim 后非空"，
		// 写空串和没写等价，但少写一个键少一次误读的机会。
		if (rewrite && rewrite->checked()) {
			params.insert(u"forwardTextChangeEnabled"_q, true);

			// 七个输入框和 `rewrite` 在同一个 `if (forward)` 块里**无条件**
			// 创建，所以正常路径下都非空。这里仍然走一遍空值兜底：
			//
			// 2026-11-28 之前 `rewriteAll` 取的是 `FieldWithButton::input()`，
			// 而 `Field::input()` 当时不认 `FieldWithButton` ⇒ 它恒为 nullptr，
			// 用户一开"正文改写"再点保存就崩在下面 `rewriteAll->getLastText()`。
			// 根因已在 `Field::input()` 修掉，但"条件创建 + 直接解引用"这种
			// 写法容错成本极低，兜底之后最坏也只是"这一项静默不写"。
			const auto fieldText = [](Ui::InputField *field) {
				return field
					? field->getLastText().trimmed()
					: QString();
			};

			auto change = QJsonObject();
			const auto prefix = fieldText(rewritePrefix);
			if (!prefix.isEmpty()) {
				change.insert(u"prefixText"_q, prefix);
			}
			const auto suffix = fieldText(rewriteSuffix);
			if (!suffix.isEmpty()) {
				change.insert(u"suffixText"_q, suffix);
			}

			const auto from = SplitRewriteList(fieldText(rewriteFrom));
			const auto to = SplitRewriteList(fieldText(rewriteTo));
			if (!from.empty() && !to.empty()) {
				auto fromArray = QJsonArray();
				for (const auto &value : from) {
					fromArray.push_back(value);
				}
				auto toArray = QJsonArray();
				for (const auto &value : to) {
					toArray.push_back(value);
				}
				change.insert(u"replaceTextFrom"_q, fromArray);
				change.insert(u"replaceTextTo"_q, toArray);
			}

			// 留空 = 不动链接（此时不写这两个键，而不是写空串 ——
			// 空串在引擎里是"删掉链接文字"）。
			const auto link = fieldText(rewriteLink);
			if (!link.isEmpty()) {
				change.insert(u"removeLinkInfo"_q, true);
				change.insert(
					u"replaceLinkText"_q,
					QJsonArray{ link });
			}

			// 整篇替换表：非空就写路径，引擎启动时读一次 A 列。
			const auto all = fieldText(rewriteAll);
			if (!all.isEmpty()) {
				change.insert(u"replaceAllTextFile"_q, all);
			}

			params.insert(u"forwardTextChange"_q, change);
		} else {
			// 关掉改写 = 回到原样转发。两个键都要删。
			params.remove(u"forwardTextChangeEnabled"_q);
			params.remove(u"forwardTextChange"_q);
		}

		// ---- 筛选条件 ----
		const auto chosenTypes = types->checkedKeys();
		if (!chosenTypes.empty() && int(chosenTypes.size()) < kFileTypeCount) {
			auto array = QJsonArray();
			for (const auto &key : chosenTypes) {
				array.push_back(key);
			}
			params.insert(u"fileTypes"_q, array);
		} else {
			// 全勾 = 不限，把键删掉。编辑时原参数里可能存着一个白名单，
			// 不删的话用户把类型全勾上也不会放开筛选。
			params.remove(u"fileTypes"_q);
		}
		// 一个都不勾按"不限"处理，不按"什么都不要"。
		// 前者只是少筛一层，后者会跑出一个 0 条的任务。

		// ---- 方向 / 分辨率 ----
		//
		// 方向只有一个控件，但**两个键都要写**：引擎按媒体类型分别读
		// `videoResolutionMode` / `photoResolutionMode`，缺一个那一边就不筛。
		const auto orientValue = [&] {
			switch (orient->current()) {
			case 1: return u"landscape"_q;
			case 2: return u"portrait"_q;
			}
			return u"all"_q;
		}();
		params.insert(u"videoResolutionMode"_q, orientValue);
		params.insert(u"photoResolutionMode"_q, orientValue);

		// 档位空 = 不筛，**必须删键**：编辑时原参数里存着档位，
		// 用户把勾全取消掉也不会放开筛选。
		const auto addRungs = [&](
				const QString &key,
				const std::vector<QString> &rungs) {
			if (rungs.empty()) {
				params.remove(key);
				return;
			}
			auto array = QJsonArray();
			for (const auto &rung : rungs) {
				array.push_back(rung);
			}
			params.insert(key, array);
		};
		addRungs(u"videoResolutions"_q, videoRungs->checkedKeys());
		addRungs(u"photoResolutions"_q, photoRungs->checkedKeys());

		// 下面这一组都是"填了才筛"。编辑时留空 = 取消这个条件，
		// 所以 else 分支必须把三个键一起删掉（只删 value 不删 operator，
		// 引擎会拿一个没有值的 gte 去比，结果全被筛掉）。
		//
		// 数值走 `ParseAmount` / `Normalize*`：小数要换算到更小的单位，
		// 引擎只认整数。
		const auto sizeText = sizeRow->input()->getLastText();
		const auto sizeOpIndex = sizeRow->operatorIndex();
		const auto sizeAmount = ParseAmount(sizeText);
		if (!sizeText.trimmed().isEmpty() && !sizeAmount) {
			controller->showToast(tr::lng_ff_create_bad_number(tr::now));
			return;
		}
		auto sizeNumber = qint64(0);
		auto sizeUnitText = QString();
		const auto sizeOk = sizeAmount
			&& TaskFilter::NormalizeSize(
				*sizeAmount,
				SizeUnitValue(sizeRow->unitIndex()),
				&sizeNumber,
				&sizeUnitText);
		if (sizeOpIndex != 0 && sizeOk) {
			params.insert(u"sizeOperator"_q, OperatorValue(sizeOpIndex));
			params.insert(u"sizeValue"_q, double(sizeNumber));
			params.insert(u"sizeUnit"_q, sizeUnitText);
		} else {
			params.remove(u"sizeOperator"_q);
			params.remove(u"sizeValue"_q);
			params.remove(u"sizeUnit"_q);
		}

		const auto durationText = durationRow->input()->getLastText();
		const auto durationOpIndex = durationRow->operatorIndex();
		const auto durationAmount = ParseAmount(durationText);
		if (!durationText.trimmed().isEmpty() && !durationAmount) {
			controller->showToast(tr::lng_ff_create_bad_number(tr::now));
			return;
		}
		auto durationNumber = qint64(0);
		auto durationUnitText = QString();
		const auto durationOk = durationAmount
			&& TaskFilter::NormalizeDuration(
				*durationAmount,
				DurationUnitValue(durationRow->unitIndex()),
				&durationNumber,
				&durationUnitText);
		if (durationOpIndex != 0 && durationOk) {
			params.insert(u"durationOperator"_q, OperatorValue(durationOpIndex));
			params.insert(u"durationValue"_q, double(durationNumber));
			params.insert(u"durationUnit"_q, durationUnitText);
		} else {
			params.remove(u"durationOperator"_q);
			params.remove(u"durationValue"_q);
			params.remove(u"durationUnit"_q);
		}

		// 时间范围。格式错就当场停住、不关框 —— 静默忽略等于用户以为筛上了。
		const auto fromText = fromTime->getLastText();
		const auto toText = toTime->getLastText();
		const auto from = ParseWallTime(fromText, false);
		const auto to = ParseWallTime(toText, true);
		if ((!fromText.trimmed().isEmpty() && !from)
			|| (!toText.trimmed().isEmpty() && !to)) {
			controller->showToast(tr::lng_ff_create_bad_time(tr::now));
			return;
		}
		// 起点晚于终点 ⇒ 一条都匹配不到，而用户只会看到"没有匹配到
		// 可处理的消息"。当场拦下来。
		if (from && to && *from > *to) {
			controller->showToast(tr::lng_ff_create_time_order(tr::now));
			return;
		}
		// 键名是 `startTime` / `endTime`，值是 `yyyy-MM-dd HH:mm:ss` 字符串 ——
		// 引擎的 `Millis()` 只认这一种格式，写毫秒数字会被读成 0（= 不筛）。
		const auto timeValue = [](qint64 millis) {
			return QDateTime::fromMSecsSinceEpoch(millis)
				.toString(u"yyyy-MM-dd HH:mm:ss"_q);
		};
		if (from) {
			params.insert(u"startTime"_q, timeValue(*from));
		} else {
			params.remove(u"startTime"_q);
		}
		if (to) {
			params.insert(u"endTime"_q, timeValue(*to));
		} else {
			params.remove(u"endTime"_q);
		}

		// 指定成员。多会话时拒绝：`members` 是按会话存的
		// （`ChatMembers { chatId, includeUsers }`），同一个 userId
		// 在另一个群里可能是完全不同的人。
		const auto membersText = members->getLastText().trimmed();
		if (!membersText.isEmpty()) {
			if (peers.size() != 1) {
				controller->showToast(
					tr::lng_ff_create_members_single(tr::now));
				return;
			}
			auto ids = std::vector<qint64>();
			auto bad = QString();
			if (!ParseMemberIds(&session->data(), membersText, &ids, &bad)) {
				controller->showToast(
					tr::lng_ff_create_members_unknown(tr::now)
					+ u"： "_q
					+ bad);
				return;
			}
			auto include = QJsonArray();
			for (const auto id : ids) {
				// `{userId: N}` 对象，不是裸数字 —— 见 MembersText 的注释。
				include.push_back(QJsonObject{ { u"userId"_q, double(id) } });
			}
			params.insert(u"chatMembers"_q, QJsonArray{ QJsonObject{
				{ u"chatId"_q, double(peers.front()->id.value) },
				{ u"includeUsers"_q, include },
			} });
		} else {
			params.remove(u"chatMembers"_q);
		}

		const auto includeText = includes->getLastText().trimmed();
		if (!includeText.isEmpty()) {
			params.insert(u"contentKeywords"_q, includeText);
		} else {
			params.remove(u"contentKeywords"_q);
		}
		const auto excludeText = excludes->getLastText().trimmed();
		if (!excludeText.isEmpty()) {
			params.insert(u"excludeKeywords"_q, excludeText);
		} else {
			params.remove(u"excludeKeywords"_q);
		}

		auto title = nameInput->getLastText().trimmed();
		if (title.isEmpty()) {
			title = ChatValue(peers);
		}

		// 单会话写 CHAT_DOWNLOAD / CHAT_FORWARD，多会话写 BATCH_DOWNLOAD /
		// FORWARD_HISTORY —— 类型决定 runner 造哪个 sink。
		//
		// 编辑时类型**可能变**（给下载任务加个转发目标就成转发了），
		// 所以 update() 要把新类型一起带过去。
		// 收藏夹任务单独标类型：行为一样，只是库里的 type 要能和原版对上。
		//
		// 判定本身在 `TaskTypeForCreate()` 里，是纯函数，有离线断言 ——
		// 这段逻辑决定落库值，不能只靠真机点一遍确认。
		const auto bookmark = args.bookmark
			|| (args.editingType == TaskType::BookmarkDownload)
			|| (args.editingType == TaskType::BookmarkForward);
		auto shape = CreateShape();
		shape.bookmark = bookmark;
		shape.hasTarget = !targetPeers.empty();
		shape.sourceCount = int(peers.size());
		shape.hasTopic = keepTopic;

		// 评论区任务的类型不能按 shape 重算：`TaskTypeForCreate` 只会给出
		// "整会话 / 话题 / 批量"三种，`REPLIES_*` 压根不在它的映射表里。
		const auto type = (repliesRoot > 0)
			? (targetPeers.empty()
				? TaskType::RepliesDownload
				: TaskType::RepliesForward)
			: TaskTypeForCreate(shape);
		const auto result = editing
			? queue->update(args.editingKey, title, params, type)
			: queue->save(type, title, params);
		if (!result.ok()) {
			// 失败不关框：用户还在这里，改一下就能重试。
			// 关掉再报错等于让他重新填一遍。
			controller->showToast(result.message.isEmpty()
				? tr::lng_ff_create_failed(tr::now)
				: result.message);
			return;
		}
		box->closeBox();
		if (args.created) {
			args.created(result.taskKey);
		}
	};

	shell->setConfirmCallback(create);
	shell->setCancelCallback([=] { box->closeBox(); });
	shell->setFocusTarget(nameInput);

	// 内容填完了，按最终宽度同步重排一次，让弹窗高度立刻收敛（见声明处注释）。
	shell->refreshBodyWidths();
}

namespace {

// 排序方式：值和 `ff_send_plan` 的 `sorted` 一一对应。
// 1 = 按文件名，2 = 按修改时间，3 = 按子文件夹（一个子目录一条消息）。
[[nodiscard]] std::vector<std::pair<int, QString>> SortOptions() {
	return {
		{ 1, tr::lng_ff_create_send_sort_name(tr::now) },
		{ 2, tr::lng_ff_create_send_sort_time(tr::now) },
		{ 3, tr::lng_ff_create_send_sort_folder(tr::now) },
	};
}

[[nodiscard]] std::vector<QString> SortTexts() {
	auto result = std::vector<QString>();
	for (const auto &[value, text] : SortOptions()) {
		result.push_back(text);
	}
	return result;
}

[[nodiscard]] int SortIndex(int value) {
	const auto options = SortOptions();
	for (auto i = 0; i != int(options.size()); ++i) {
		if (options[i].first == value) {
			return i;
		}
	}
	return 0;
}

[[nodiscard]] int SortValue(int index) {
	const auto options = SortOptions();
	return (index >= 0 && index < int(options.size()))
		? options[index].first
		: options.front().first;
}

} // namespace

// ============================================================
//  批量发送
// ============================================================
//
// 和下载框的两个结构性差别：
//   1. 源不是会话，是**本地文件夹**（或一张纯文本表）；目标才是会话。
//   2. 所以没有保存目录、没有筛选条件、没有命名规则 ——
//      换成：发送目标 / 素材来源 / 排序与分组 / 文案来源。
//
// 设计稿里没有这个框（Ardot 只有下载和转发两个 frame），所以按同一套
// 视觉语言补：同样的 1160px 外壳、同样的 `#f8fafc` 卡片、同样的 40px 控件。
void CreateSendTaskBox(not_null<Ui::GenericBox*> box, CreateTaskArgs args) {
	using namespace Design;

	// 分段探针：这个框在"点击按钮瞬间"就崩过多次（0xC0000005 @ 0x619821，
	// 崩溃线程 this 参数是坏值），静态分析定位不到具体行。每段打一条日志，
	// 崩了就按日志最后一条判断停在哪一段 —— 比继续猜快得多。
	// 定位完删掉。
	LOG(("FF send box: enter"));

	const auto editing = args.editing();
	const auto controller = args.controller;
	const auto session = &controller->session();
	const auto queue = QueueFor(session);

	// 编辑时以**原参数**为底。和 CreateTaskBox 一样：从零重建会把本框
	// 不负责的键（节流配置 / `immediateStart` / 别的入口写进去的键）清空。
	const auto &seed = args.editingParams;

	// 回调按值捕获 lambda 的快照，所以可变状态放 shared_ptr。
	const auto targets = std::make_shared<std::vector<not_null<PeerData*>>>();
	if (editing) {
		// 目标会话回填。`PeersFromParams` 找不到的会话会退回占位 peer，
		// 保住 id —— 否则保存时那个会话会从任务里静默消失。
		*targets = PeersFromParams(&session->data(), seed, u"chats"_q);
	}
	const auto sortMode = std::make_shared<int>(
		int(seed.value(u"sorted"_q).toDouble(1)));

	LOG(("FF send box: args ready, editing=%1").arg(editing ? 1 : 0));

	// 同 `CreateTaskBox`：先去掉官方那条用不上的按钮条（54px 纯白），
	// 再挂标题栏 / 底栏。**必须排在 `setNoContentMargin(true)` 之前。**
	Design::Shell::DropUnusedButtonStrip(box);
	box->setWidth(BoxDesign::Width);
	box->setNoContentMargin(true);
	// 同 `CreateTaskBox`：标题栏 / 底栏都必须在 `Shell` 之前挂。
	const auto header = Design::Shell::PrepareHeader(box);
	const auto footer = Design::Shell::PrepareFooter(box);
	const auto shell = box->addRow(
		object_ptr<Design::Shell>(box, header, footer),
		style::margins());

	shell->setCaption(
		editing ? Lang::EditTitle() : Lang::SendTitle(),
		Lang::SendSubtitle());
	shell->setFooterHint(Lang::SendFooter());
	shell->setConfirmText(
		editing ? Lang::Save() : Lang::Confirm());

	LOG(("FF send box: shell ready"));

	// ============================================================
	//  左栏 · 发送目标
	// ============================================================
	const auto targetCard = shell->addGroup(
		shell->left(),
		Lang::GroupTargets());
	const auto name = AddFieldRow(
		targetCard->body(),
		Lang::Name(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::NamePlaceholder()),
			args.editingName),
		0);
	const auto nameInput = name->input();

	const auto targetRow = AddFieldRow(
		targetCard->body(),
		Lang::SendTo(),
		object_ptr<Design::Dropdown>(
			nullptr,
			Lang::ChooseChat()));
	const auto targetField = static_cast<Design::Dropdown*>(
		targetRow->content().get());
	if (!targets->empty()) {
		targetField->setValue(ChatValue(*targets));
	}

	// 静默发送：`silent` → `Api::SendOptions::silent`。发送任务只有这一个
	// 选项（`dropAuthor` 是转发专属，发新消息没有"原发送者"可言）。
	const auto silent = AddCheckLine(
		targetCard->body(),
		Lang::Silent(),
		seed.value(u"silent"_q).toBool());

	// ============================================================
	//  左栏 · 素材来源
	// ============================================================
	//
	// 两个模式是**二选一**：文件夹 / 纯文本表。设计稿没有这个框，按
	// 下载框「保存到」那一行的结构给：输入框 + 右侧「选择」按钮。
	//
	// 没有做"发送方式"下拉：两个模式各占一行，填哪个就是哪个。理由是
	// 动态隐藏一行要手动触发重排，没实跑验证容易留空档 —— 用一句说明
	// 讲清楚更稳（`Lang::SendHint()`）。
	const auto sourceCard = shell->addGroup(
		shell->left(),
		Lang::GroupAssets());
	auto sourceBody = sourceCard->body();

	const auto folderField = AddFieldRow(
		sourceBody,
		Lang::SendSource(),
		object_ptr<Design::FieldWithButton>(
			nullptr,
			rpl::single(Lang::SendSourcePlaceholder()),
			seed.value(u"fileDirectory"_q).toString(),
			Lang::BrowseFolder()),
		0);
	const auto directory = folderField->input();
	const auto folderContent = static_cast<Design::FieldWithButton*>(
		folderField->content().get());
	folderContent->setButtonCallback([=](not_null<Ui::InputField*> field) {
		FileDialog::GetFolder(
			box.get(),
			Lang::BrowseFolder(),
			field->getLastText(),
			crl::guard(box, [=](const QString &result) {
				if (!result.isEmpty()) {
					field->setText(QDir::toNativeSeparators(result));
				}
			}));
	});

	// 选文件的公共动作：两行只差一个输入框，逻辑完全一样。
	const auto chooseFile = [=](
			not_null<Ui::InputField*> field,
			const QString &caption) {
		FileDialog::GetOpenPath(
			box.get(),
			caption,
			Lang::SendTableFilter(),
			crl::guard(box, [=](FileDialog::OpenResult &&result) {
				if (!result.paths.isEmpty()) {
					field->setText(QDir::toNativeSeparators(
						result.paths.front()));
				}
			}));
	};

	const auto textField = AddFieldRow(
		sourceBody,
		Lang::SendTextFile(),
		object_ptr<Design::FieldWithButton>(
			nullptr,
			rpl::single(Lang::SendTextFilePlaceholder()),
			seed.value(u"textFile"_q).toString(),
			Lang::BrowseFile()));
	const auto textFile = textField->input();
	const auto textContent = static_cast<Design::FieldWithButton*>(
		textField->content().get());
	textContent->setButtonCallback([=](not_null<Ui::InputField*> field) {
		chooseFile(field, Lang::BrowseFile());
	});

	// 文案表（可选，只有文件夹模式用）。
	const auto captionField = AddFieldRow(
		sourceBody,
		Lang::SendCaptionFile(),
		object_ptr<Design::FieldWithButton>(
			nullptr,
			rpl::single(Lang::SendTextFilePlaceholder()),
			seed.value(u"attachmentText"_q).toString(),
			Lang::BrowseFile()));
	const auto captionFile = captionField->input();
	const auto captionContent = static_cast<Design::FieldWithButton*>(
		captionField->content().get());
	captionContent->setButtonCallback([=](not_null<Ui::InputField*> field) {
		chooseFile(field, Lang::BrowseFile());
	});

	// 三个「输入框 + 右侧按钮」的字段，`Field::input()` 必须把里层
	// `InputField` 交出来。全是非零才说明 `Field::input()` 认全了
	// `FieldWithButton`（2026-11-28 崩溃的根因就是这里全是 0）。
	LOG(("FF send box: inputs dir=%1 text=%2 cap=%3"
		).arg(QString::number(quintptr(directory), 16)
		).arg(QString::number(quintptr(textFile), 16)
		).arg(QString::number(quintptr(captionFile), 16)));

	// ============================================================
	//  右栏 · 排序与分组
	// ============================================================
	const auto orderCard = shell->addGroup(
		shell->right(),
		Lang::GroupOrder());
	auto orderBody = orderCard->body();

	LOG(("FF send box: order card ready"));

	const auto sortField = AddFieldRow(
		orderBody,
		Lang::SendSort(),
		object_ptr<Design::Dropdown>(nullptr, QString()),
		0);
	const auto sort = static_cast<Design::Dropdown*>(
		sortField->content().get());
	sort->setOptions(SortTexts(), SortIndex(*sortMode));
	sort->changed = [=](int index) {
		*sortMode = SortValue(index);
	};

	LOG(("FF send box: sort dropdown ready"));

	// 每组文件数。placeholder 只放短值（"1"）：`Ui::InputField` 的
	// placeholder 不会换行，放整句会被从中间截断，看起来像坏了。
	// 解释放在字段下面的说明行里。
	LOG(("FF send box: [a] building group TextField"));
	const auto group = AddFieldRow(
		orderBody,
		Lang::SendGroup(),
		object_ptr<Design::TextField>(
			nullptr,
rpl::single(Lang::SendGroupPlaceholder()),
			seed.contains(u"ct"_q)
				? QString::number(int(seed.value(u"ct"_q).toDouble()))
				: QString()));
	LOG(("FF send box: [b] group TextField built"));
	const auto groupInput = group->input();
	LOG(("FF send box: [c] group input ok"));

	AddHint(orderBody, Lang::SendGroupHint(), 7);
	LOG(("FF send box: [d] group hint ok"));

	// ---- 文本表模式 → 整卡置灰 ----
	//
	// `SendPlan::Parse()` 走 `sendMode == "text"` 时只会用 `textFile`，`sorted`
	// 和 `ct` 一个都不读。留着能改等于骗人：用户会以为"我把排序改成按时间"
	// 对一个纯文本任务有意义。
	//
	// 判据和 `create` 回调里的一致 —— 文本表填了非空路径就是文本模式，此时
	// 文件夹那一栏本来就该是空的（两个都填会被 toast 拦掉）。
	const auto syncOrderEnabled = [=] {
		// `textFile` 正常非空（`Field::input()` 已修），但这里就是
		// 「点批量发送任务瞬间崩溃」的那个解引用点 —— 一行判空能把它降级成
		// "排序卡永远可编辑"，不值得赌。
		orderCard->setEnabled(!textFile
			|| textFile->getLastText().trimmed().isEmpty());
	};
	LOG(("FF send box: [e] subscribing textFile changes"));
	// `changes()` 是 `_changes.events()`，纯事件流，订阅时**不会**推当前值
	// （已核对 input_field.cpp:6367）—— 所以下面那次显式调用是必需的，
	// 不能省。
	if (textFile) {
		textFile->changes(
		) | rpl::on_next([=] { syncOrderEnabled(); }, textFile->lifetime());
	}
	LOG(("FF send box: [f] calling syncOrderEnabled once"));
	syncOrderEnabled();
	LOG(("FF send box: [g] order card sync done"));

	// ============================================================
	//  右栏 · 文案来源
	// ============================================================
	LOG(("FF send box: [h] building caption card"));
	const auto captionCard = shell->addGroup(
		shell->right(),
		Lang::GroupCaption());
	LOG(("FF send box: [h1] caption group added"));

	// namesAsText 优先于文案表 —— 勾了就忽略表，所以说明里写清楚。
	const auto namesAsText = AddCheckLine(
		captionCard->body(),
		Lang::SendNames(),
		seed.value(u"fileNameAsText"_q).toBool(),
		0);

	LOG(("FF send box: [i1] caption check line done"));
	// 父对象统一传 `nullptr`：`VerticalLayout::add` 会接管所有权并重设父对象，
	// 这里再显式传一次 body 属于"造好就已挂父、再被 add 捡走"，虽然 Qt 上
	// 能跑，但和同文件其它 `add` 调用写法不一致，排查时容易被误当成嫌疑。
	captionCard->body()->add(
		object_ptr<Design::NoteBox>(
			nullptr,
			Lang::SendHint()),
		style::margins(0, BoxDesign::CardGap, 0, 0),
		style::al_top);

	LOG(("FF send box: [i] caption card done"));

	// ============================================================
	//  下拉 / 确认
	// ============================================================
	targetField->activated = [=] {
		const auto popup = Ui::CreateChild<ChatPickerPopup>(
			box.get(),
			session,
			ChatPickerPopup::Mode::Multi,
			*targets,
			[=](std::vector<not_null<PeerData*>> peers) {
				*targets = std::move(peers);
				targetField->setValue(ChatValue(*targets));
			});
		popup->popupAt(targetField);
	};

	const auto create = [=] {
		if (targets->empty()) {
			controller->showToast(tr::lng_ff_create_need_target(tr::now));
			return;
		}
		// 三个字段都是 `Field::input()` 的返回值，正常非空；判空只是把它们
		// 从"空指针崩溃"降级成"当作没填 → 走下面的 toast 提示"。
		const auto folderText = directory
			? directory->getLastText().trimmed()
			: QString();
		const auto textPath = textFile
			? textFile->getLastText().trimmed()
			: QString();
		const auto captionPath = captionFile
			? captionFile->getLastText().trimmed()
			: QString();
		const auto names = namesAsText->checked();

		// 两个模式是二选一：都填了会让人猜"到底按哪个发"，直接拒掉。
		const auto textMode = !textPath.isEmpty();
		if (textMode && !folderText.isEmpty()) {
			controller->showToast(tr::lng_ff_create_send_both(tr::now));
			return;
		} else if (!textMode && folderText.isEmpty()) {
			controller->showToast(tr::lng_ff_create_send_need_any(tr::now));
			return;
		}

		if (textMode) {
			// 建任务前先读一遍：表读不出来 / 没有内容，任务建出来一条都发不出去。
			if (XlsxReader::ReadFirstColumn(textPath).empty()) {
				controller->showToast(
					tr::lng_ff_create_send_bad_table(tr::now));
				return;
			}
		} else {
			// 目录不存在同理 —— `SendPlan::FromFolder` 会静默返回空计划。
			if (!QFileInfo(folderText).isDir()) {
				controller->showToast(tr::lng_ff_create_send_bad_dir(tr::now));
				return;
			}
			// 文案表只在"不用文件名作文案"时才起作用，所以只在那时校验。
			if (!names
				&& !captionPath.isEmpty()
				&& XlsxReader::ReadFirstColumn(captionPath).empty()) {
				controller->showToast(
					tr::lng_ff_create_send_bad_table(tr::now));
				return;
			}
		}

		auto chats = QJsonArray();
		for (const auto &peer : *targets) {
			chats.push_back(QJsonObject{
				{ u"chatId"_q, double(peer->id.value) },
				{ u"threadId"_q, 0.0 },
				{ u"chatType"_q, 1.0 },
			});
		}

		// ## 从 seed 复制，而不是从零构造
		//
		// 编辑时本框不认识的键（节流配置 / `immediateStart` / 别的入口写进去
		// 的键）不能因为"改个文案"就被清空 —— 那是用户配好的东西。
		//
		// 然后把自己管的键**全部先清一遍**再按当前 UI 写：用户从"文本表"
		// 切成"文件夹"时，旧的 `textFile` 会留在 params 里和新的
		// `sendMode=fileAndText` 并存。
		auto params = seed;
		for (const auto &key : {
				u"chats"_q,
				u"silent"_q,
				u"sendMode"_q,
				u"textFile"_q,
				u"fileDirectory"_q,
				u"sorted"_q,
				u"ct"_q,
				u"fileNameAsText"_q,
				u"attachmentText"_q }) {
			params.remove(key);
		}
		params.insert(u"chats"_q, chats);
		if (silent->checked()) {
			params.insert(u"silent"_q, true);
		}
		if (textMode) {
			// 键名对齐 ff_send_plan 的 FromTextFile()。
			params.insert(u"sendMode"_q, u"text"_q);
			params.insert(u"textFile"_q, textPath);
		} else {
			// 键名对齐 ff_send_plan 的 FromFolder()。
			params.insert(u"sendMode"_q, u"fileAndText"_q);
			params.insert(u"fileDirectory"_q, folderText);
			params.insert(u"sorted"_q, double(*sortMode));

			const auto perGroup = groupInput->getLastText().trimmed().toInt();
			if (perGroup > 0) {
				// 不填就交给 ff_send_plan 的 kDefaultGroupSize(=1)。
				params.insert(u"ct"_q, double(perGroup));
			}
			if (names) {
				params.insert(u"fileNameAsText"_q, true);
			} else if (!captionPath.isEmpty()) {
				// namesAsText 优先，所以只在没勾时才写这张表。
				params.insert(u"attachmentText"_q, captionPath);
			}
		}

		auto title = nameInput->getLastText().trimmed();
		if (title.isEmpty()) {
			title = ChatValue(*targets);
		}

		const auto result = editing
			? queue->update(
				args.editingKey,
				title,
				params,
				TaskType::SendMedia)
			: queue->save(TaskType::SendMedia, title, params);
		if (!result.ok()) {
			// 失败不关框：用户还在这里，改一下就能重试。
			controller->showToast(result.message.isEmpty()
				? tr::lng_ff_create_failed(tr::now)
				: result.message);
			return;
		}
		box->closeBox();
		if (args.created) {
			args.created(result.taskKey);
		}
	};

	LOG(("FF send box: [j] create lambda defined"));
	shell->setConfirmCallback(create);
	shell->setCancelCallback([=] { box->closeBox(); });
	shell->setFocusTarget(nameInput);
	LOG(("FF send box: [k] shell callbacks wired"));

	// 同 `CreateTaskBox`：填完内容按最终宽度同步重排一次。
	LOG(("FF send box: built"));
	shell->refreshBodyWidths();
	LOG(("FF send box: [l] refreshBodyWidths done"));
}

} // namespace Ff
