/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ff/ff_design_ui.h"

#include "base/debug_log.h"
#include "base/timer.h"
#include "ff/ff_create_box_lang.h"
#include "ff/ff_ui.h"
#include "lang/lang_keys.h"
#include "ui/layers/generic_box.h"
#include "ui/painter.h"
#include "ui/qt_object_factory.h"
#include "ui/rp_widget.h"
#include "ui/text/text.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/popup_menu.h"
#include "ui/wrap/vertical_layout.h"
#include "styles/style_basic.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"

#include <QtGui/QEnterEvent>
#include <QtGui/QMouseEvent>

#include <array>
#include <optional>

namespace Ff::Design {
namespace {

// 设计稿字体缓存。
//
// `style::TextStyle` 是聚合体、内部持有 `style::font`（引用语义、按 scale
// 解析），所以可以在进程内造一份长期有效的实例。按 (字号, 字重) 缓存，
// 不每次 paint 都构造一遍 —— `Ui::Text::String` 也依赖它稳定。
struct TextStyleCache {
	std::array<std::optional<style::TextStyle>, kMaxCachedSize + 1> regular;
	std::array<std::optional<style::TextStyle>, kMaxCachedSize + 1> bold;
};

TextStyleCache &Cache() {
	static auto result = TextStyleCache();
	return result;
}

[[nodiscard]] style::TextStyle MakeStyle(int size, bool bold) {
	// family 0 = 系统默认字族；flags 的 bit0 是 Bold（见 style_core_font.h）。
	const auto flags = style::FontFlags::from_raw(bold ? 1 : 0);
	return style::TextStyle{
		style::font(size, flags, 0),
		st::kLinkUnderlineNever,
		0, // lineHeight 0 = 用字体自带行高
		false,
		st::defaultQuoteStyle,
		st::defaultQuoteStyle,
	};
}

// 原生输入框的派生样式。
//
// 设计稿的字段是 40px 高、白底圆角 8、13px 内边距、placeholder 内联 —— 而
// `st::defaultInputField` 是 55px、placeholder 悬浮成 label 上移 20px、圆角 0。
// 直接改全局样式会把全应用所有输入框带偏，所以这里单独派生一份**值拷贝**。
//
// 关键几项：
//   * heightMin = 40 —— 撑满设计稿高度。
//   * placeholderScale = 0 —— 关掉"聚焦后缩成小 label 上移"的动画。
//     `Ui::InputField` 画浮动 label 的前提是 scale > 0，给 0 就只剩原位那份。
//   * border = 0 / borderRadius = 0 —— 40px 的整框描边交给外层 TextField 画
//     （原生只画一条底边线，画不出圆角矩形）。
//
// 纵向留白只算**一处** `textMargins`，`placeholderMargins` 必须归零：
// `InputField::placeholderPaintMargins()` 是 `fullTextMargins()
// + placeholderMargins`，两处都给 11 就变成 22，placeholder 基线掉到
// 22 + 4(documentMargin) + 30(ascent) ≈ 56 —— 超过 40px 的框高，文字看着
// 贴在框外/贴底（2026-11-16 用户截图就是这个）。`_inner` 的 geometry 只用
// `textMargins`，两处不一致还会让 placeholder 和光标/正文错开一截。
//
// 11 这个数也不是写死的：单行 40px、框内 1px 描边（内容区 38）、行高
// `font->height`（14px 字体约 19）⇒ 上下各 (38 - 19) / 2 ≈ 9.5。
// 直接按行高算，换字体/换缩放也不会偏。
//
// 留白一定要 clamp 到 >= 0：小屏缩放或大字号下 `lineHeight` 可能反超
// `content`，那时算出来是负数 —— `_inner` 的 geometry 会被撑成非法高度，
// 聚焦后 `ensureCursorVisible()` 一滚，文字就"跳"一下（用户反馈的
// "鼠标聚焦时会动"）。所以先 `spare = max(content - lineHeight, 0)`，
// 再把它**上下对半**分（见下面代码注释）。
[[nodiscard]] const style::InputField &FieldStyle() {
	static const auto result = [] {
		auto copy = st::defaultInputField;
		const auto lineHeight = std::max(copy.style.font->height, 1);
		const auto content = BoxDesign::FieldHeight - 2; // 去掉 1px 描边
		// 上下留白**对称**：`content - lineHeight` 是偶数时正好一半一半，
		// 奇数时上少下多一像素（视觉重心略高，符合"文字略高于几何中心"的
		// 排版惯例）。之前 skip 只算一半、bottom 用剩余值，两者在
		// `lineHeight` 为奇数时会差出 1px，配合 150ms 焦点动画看起来像
		// "文字在跳"。
		const auto spare = std::max(content - lineHeight, 0);
		const auto skip = spare / 2;
		copy.heightMin = BoxDesign::FieldHeight;
		copy.heightMax = BoxDesign::FieldHeight;
		copy.textMargins = style::margins(
			0,
			skip,
			0,
			spare - skip);
		copy.placeholderMargins = style::margins();
		copy.placeholderScale = 0.;
		copy.placeholderShift = 0;
		copy.placeholderShiftLeft = 0;
		copy.placeholderFgActive = copy.placeholderFg;
		copy.border = 0;
		copy.borderActive = 0;
		copy.borderRadius = 0;
		copy.textBg = st::transparent;
		copy.textBgActive = st::transparent;
		copy.widthMin = 32;
		// 原生那套 150ms 焦点动画（placeholder 颜色渐变 + 底部下划线从
		// 点击处向两侧展开）在 40px 圆角框里只会让人看到"一闪/一动"。
		// 聚焦视觉完全交给外层 TextField 的描边，这里把动画时长钉成 0，
		// 焦点切换就是瞬时的、没有任何中间帧。
		copy.duration = 0;
		return copy;
	}();
	return result;
}

// 勾选框方框的绘制（16px，r=3）。未选：主题次要文字色描边；
// 选中：官方填充按钮那一对（`activeButtonBg` 实心 + `activeButtonFg` 勾）。
// 注意**不是**设计稿的 #2563eb —— 那个色在深色主题下没有对应物，
// 用 `activeButtonBg` 才能和软件里其它勾选框一致。
void PaintCheck(QPainter &p, QRect box, bool checked, bool hovered) {
	p.save();
	p.setRenderHint(QPainter::Antialiasing);
	const auto r = QRectF(box).adjusted(0.5, 0.5, -0.5, -0.5);
	if (checked) {
		p.setPen(Qt::NoPen);
		// 选中态的"底 + 勾"用官方那一对（`activeButtonBg` / `activeButtonFg`），
		// 不要用 `AccentHex` + `BgHex`：`AccentHex` 是**强调文字**色
		// （`windowActiveTextFg`），深色主题下是浅蓝，配上 `BgHex`（深色）的
		// 勾就成了"浅蓝底深勾"，和软件里任何一个勾选框都反过来。
		p.setBrush(st::activeButtonBg->c);
		p.drawRoundedRect(r, BoxDesign::OptionRadius, BoxDesign::OptionRadius);

		// 对勾：8x5.6 的两段线（设计稿的 vector）。
		auto pen = QPen(st::activeButtonFg->c);
		pen.setWidthF(1.8);
		pen.setCapStyle(Qt::RoundCap);
		pen.setJoinStyle(Qt::RoundJoin);
		p.setPen(pen);
		const auto cx = box.center().x() + 0.5;
		const auto cy = box.center().y() + 0.5;
		p.drawLine(
			QPointF(cx - 3.4, cy + 0.2),
			QPointF(cx - 1.0, cy + 2.6));
		p.drawLine(
			QPointF(cx - 1.0, cy + 2.6),
			QPointF(cx + 3.6, cy - 2.4));
	} else {
		auto pen = QPen(hovered
			? Hex(BoxDesign::AccentHex)
			: Hex(BoxDesign::OptionBorderHex));
		pen.setWidthF(1.2);
		p.setPen(pen);
		p.setBrush(Hex(BoxDesign::BgHex));
		p.drawRoundedRect(r, BoxDesign::OptionRadius, BoxDesign::OptionRadius);
	}
	p.restore();
}

// 单选框圆圈（16px，选中时蓝环 + 蓝点）。
void PaintRadio(QPainter &p, QRect box, bool checked, bool hovered) {
	p.save();
	p.setRenderHint(QPainter::Antialiasing);
	const auto r = QRectF(box).adjusted(0.5, 0.5, -0.5, -0.5);
	if (checked) {
		// 环和点都用官方"已激活"填充色（同勾选框），理由见 `PaintCheck`。
		auto pen = QPen(st::activeButtonBg->c);
		pen.setWidthF(1.6);
		p.setPen(pen);
		p.setBrush(Hex(BoxDesign::BgHex));
		p.drawEllipse(r);
		p.setPen(Qt::NoPen);
		p.setBrush(st::activeButtonBg->c);
		p.drawEllipse(r.adjusted(4.2, 4.2, -4.2, -4.2));
	} else {
		auto pen = QPen(hovered
			? Hex(BoxDesign::AccentHex)
			: Hex(BoxDesign::OptionBorderHex));
		pen.setWidthF(1.2);
		p.setPen(pen);
		p.setBrush(Hex(BoxDesign::BgHex));
		p.drawEllipse(r);
	}
	p.restore();
}

void DrawChevron(QPainter &p, QPointF center, const QColor &color) {
	auto pen = QPen(color);
	pen.setWidthF(1.4);
	pen.setCapStyle(Qt::RoundCap);
	pen.setJoinStyle(Qt::RoundJoin);
	p.setPen(pen);
	// 设计稿是 14x14 的折线，折点在中心偏下。
	p.drawLine(
		QPointF(center.x() - 3.5, center.y() - 1.8),
		QPointF(center.x(), center.y() + 1.9));
	p.drawLine(
		QPointF(center.x(), center.y() + 1.9),
		QPointF(center.x() + 3.5, center.y() - 1.8));
}

} // namespace

// ============================================================
//  字体 / 颜色 / 文本
// ============================================================

const style::TextStyle &Regular(int size) {
	auto &cache = Cache();
	const auto index = std::clamp(size, 1, kMaxCachedSize);
	if (!cache.regular[index]) {
		cache.regular[index] = MakeStyle(index, false);
	}
	return *cache.regular[index];
}

const style::TextStyle &Bold(int size) {
	auto &cache = Cache();
	const auto index = std::clamp(size, 1, kMaxCachedSize);
	if (!cache.bold[index]) {
		cache.bold[index] = MakeStyle(index, true);
	}
	return *cache.bold[index];
}

const style::TextStyle &Semibold(int size) {
	// tdesktop 的 semibold 就是同字号 + Bold 标记
	// （见 style_basic.cpp：`_semiboldFont = { px13, FontFlags::from_raw(1), 0 }`）。
	return Bold(size);
}

namespace {

// `BoxDesign` 里那批 hex 是设计稿的浅色 slate 色阶，**不跟随主题**。
// 用户要求"弹窗配色和软件其他配色一致"（2026-11-16），但把 18 个常量
// 逐个换成 `st::` 会牵动上百个调用点、还得为每处决定"该对应哪个主题色"。
// 更稳的做法是：把 `Hex()` 这一个入口变成主题感知的**语义映射器** ——
// 所有 `Hex(BoxDesign::XxxHex)` 调用点一行都不用改。
//
// 2026-11-28：**浅色主题也要映射**。之前浅色分支直接返回设计稿 hex，
// 结果弹窗是一套独立的 slate/蓝 配色（#1e293b 正文、#2563eb 主色、
// #f8fafc 卡片底），和软件里其它弹窗（`st::windowFg` / `st::boxBg` /
// `st::windowActiveTextFg`）完全不是一套东西，用户反馈"没改"。
// 现在两种主题都按**角色**取主题色，只是透明度档位不同：
// 深色底上要更重的 alpha 才看得出层次，浅色底上要更轻。
//
// 映射按**角色**而不是按色相来挑，这样两种主题下对比度都可控：
//   标题/正文   → windowFg（主文字色）
//   标签/次要   → windowSubTextFg（次要文字色）
//   主色        → windowActiveTextFg（主题强调色）
//   页面底      → boxBg（弹窗底色）
//   卡片底      → windowBgOver（比底色略浮起一层）
//   描边/分隔线 → windowFg 半透明（主题里唯一能稳定当边框用的色）
QColor ThemeColor(int hex) {
	// 判据用"当前弹窗底色的亮度"而不是主题枚举：这个版本没有暴露
	// `ThemeType`，而且第三方主题（含自定义 .tdesktop-theme）也不一定落在
	// 内置枚举里。底色比 50% 灰暗就是深色主题 —— 和 Telegram 自己判断
	// 图标反色用的思路一致，对任意主题都成立。
	const auto background = st::boxBg->c;
	const auto luma = (background.red() * 299
		+ background.green() * 587
		+ background.blue() * 114) / 1000;
	const auto dark = (luma < 128);

	const auto alpha = [](QColor color, int a) {
		color.setAlpha(a);
		return color;
	};
	// 同一个角色，深色底给重一档、浅色底给轻一档。
	const auto level = [&](int darkAlpha, int lightAlpha) {
		return dark ? darkAlpha : lightAlpha;
	};

	switch (hex) {
	case 0x1e293b: // TitleHex：标题
	case 0x334155: // ValueHex：输入值 / 正文
		return st::windowFg->c;
	case 0x64748b: // LabelHex：字段标签
	case 0x5b6b85: // NoteFgHex：提示框文字
	case 0x475569: // CancelFgHex：取消按钮文字
		return st::windowSubTextFg->c;
	case 0x94a3b8: // MutedHex（文字）/ OptionBorderHex（描边），设计稿同值
		// 不压透明度：`windowSubTextFg` 本身已经是"次要层"的主题色，再乘
		// 一个系数会让副标题发灰看不清、勾选框描边也糊掉。
		return st::windowSubTextFg->c;
	case 0x9aa6b5: // PlaceholderHex：比 MutedHex（#94a3b8）更淡一档
		// placeholder 本来就该比副标题更浅，保留一点透明度做层次；
		// 但给到 80% 而不是更低 —— 太淡的 placeholder 基本看不见，
		// 而它又是空输入框唯一的信息。
		return alpha(st::windowSubTextFg->c, 0xcc);
	case 0x2563eb: // AccentHex：主色
		return st::windowActiveTextFg->c;
	case 0xf8fafc: // CardHex：卡片底
		return st::windowBgOver->c;
	case 0xeff5ff: // TintHex：浅色按钮底
	case 0xeef4ff: // NoteHex：提示框底
		// 用强调色低透明度铺一层"淡色底"。深色下 18% 才看得出"另一层"，
		// 浅色下 10% 就够（再重就成了肉眼可见的蓝块，和设计稿的极淡底
		// 不是一个观感）。
		return alpha(st::windowActiveTextFg->c, level(0x2e, 0x1a));
	case 0xdce2ea: // BorderHex：输入框描边
		return alpha(st::windowFg->c, level(0x33, 0x26));
	case 0xedf0f4: // DividerHex：分隔线
		return alpha(st::windowFg->c, level(0x1f, 0x16));
	case 0xf1f5f9: // CloseBgHex：关闭钮底
		return alpha(st::windowFg->c, level(0x14, 0x0f));
	case 0xffffff: // BgHex：页面 / 输入框底
		return st::boxBg->c;
	}
	return QColor(
		(hex >> 16) & 0xFF,
		(hex >> 8) & 0xFF,
		hex & 0xFF);
}

} // namespace

QColor Hex(int hex) {
	return ThemeColor(hex);
}

int TextWidth(const QString &text, const style::TextStyle &st) {
	if (text.isEmpty()) {
		return 0;
	}
	auto string = Ui::Text::String(st, text, kDefaultTextOptions, 0);
	return string.maxWidth();
}

void DrawText(
		Painter &p,
		const QString &text,
		const style::TextStyle &st,
		const QColor &color,
		const QRect &rect,
		Qt::Alignment align,
		int lines) {
	if (text.isEmpty() || rect.width() <= 0) {
		return;
	}
	// 这里**不能**再构造一个 `Painter`。Qt 规定同一个 paint device 上同时
	// 只能有一个活跃的 QPainter —— 外层 `p` 还活着时再造一个绑定同
	// device 的 painter 是未定义行为（实测卡死 + 闪退）。
	//
	// `Ui::Text::String` 的文字色取自当前 pen（`Renderer` 把它存成
	// `_originalPen`，见 text_renderer.cpp:190），所以把 pen 设成目标色即可。
	p.setPen(color);

	auto string = Ui::Text::String(st, text, kDefaultTextOptions, 0);
	const auto width = std::min(string.maxWidth(), rect.width());
	const auto x = (align & Qt::AlignRight)
		? rect.left() + rect.width() - width
		: (align & Qt::AlignHCenter)
		? rect.left() + (rect.width() - width) / 2
		: rect.left();
	const auto height = string.countHeight(rect.width());
	const auto y = (align & Qt::AlignTop)
		? rect.top()
		: (rect.top() + std::max((rect.height() - height) / 2, 0));
	string.drawElided(p, x, y, rect.width(), lines, style::al_left);
}

// ============================================================
//  TextField
// ============================================================

TextField::TextField(
	QWidget *parent,
	rpl::producer<QString> placeholder,
	const QString &value)
: RpWidget(parent)
, _input(this, FieldStyle(), std::move(placeholder), value) {
	// 构造体内第一行。日志里有这行 = `FieldStyle()` + `InputField` 构造
	// 都过了；没这行但外面有 `[a]` = 崩在**成员初始化列表**里
	// （即 `Ui::InputField` 构造或 `FieldStyle()`），范围直接锁死。
	// 打的是指针值本身，方便分辨"构造成功但返回空"这种情况。
	LOG(("FF textfield: ctor body, input=%1"
		).arg(QString::number(quintptr(_input.data()), 16)));
	_input->setParent(this);
	_input->show();

	// 焦点态由外层画（原生那套 55px 底部下划线在这里是关掉的：
	// FieldStyle() 把 border / borderActive 都给 0）。之前外层**从不**
	// 切聚焦描边，用户点进去唯一能看到的反馈就是 placeholder 的
	// 颜色渐变 + 光标闪烁，观感就是"样式坏了 / 一动就变样"。
	// 这里订阅 focusedChanges 自己重绘，并把原生动画时长钉成 0
	// （见 FieldStyle 里的 duration），保证聚焦是**瞬时**的、没有位移。
	_input->focusedChanges(
	) | rpl::on_next([=](bool focused) {
		if (_focused != focused) {
			_focused = focused;
			update();
		}
	}, lifetime());

	// 禁用时不用额外处理：焦点其实在 `_input` 内部的 QTextEdit 里，Qt 禁用
	// 父控件会给它派发 focusOutEvent → `_focusedChanges.fire(false)` →
	// 上面那个订阅自动把 `_focused` 清掉。
}

int TextField::resizeGetHeight(int newWidth) {
	const auto inner = std::max(
		newWidth - 2 * BoxDesign::FieldPadding,
		10);
	// 高度固定 40（`FieldStyle()` 把 heightMin/Max 都钉死了），所以直接
	// 按 40 摆，**不要**读 `_input->height()` 再算偏移 —— 首次布局时它还是
	// 0，算出来 `(40 - 0) / 2 = 20`，输入框被往下推 20px，文字看起来贴着
	// 下边框（2026-11-26 截图就是这么错的）。
	_input->resize(inner, BoxDesign::FieldHeight);
	_input->moveToLeft(BoxDesign::FieldPadding, 0);
	return BoxDesign::FieldHeight;
}

void TextField::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	// 禁用态（整卡置灰）整体压暗，和 CheckRow / Dropdown 同一套。
	// 里面那个 `_input` 是原生 InputField，Qt 自己的 disabled 调色板会
	// 把文字画成灰色，正好接得上。
	const auto disabled = !_input->isEnabled();
	if (disabled) {
		p.setOpacity(0.4);
	}
	p.setRenderHint(QPainter::Antialiasing);
	// 描边要往里缩 0.5px，所以整框少 1px —— 聚焦时的样式变化只在颜色
	// 上，**不加粗、不内缩**，否则每次点进点出整个框都会"抖"一下。
	const auto r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
	// 禁用态不画主色描边：`_focused` 可能还停在 true 上，而 `_input` 是被
	// 父级 `findChildren` 逐个原生禁用的，`TextField` 自己收不到通知 ——
	// 所以每次绘制时顺手问一下实际状态最可靠。
	const auto focused = _focused && !disabled;
	auto pen = QPen(Hex(
		focused ? BoxDesign::AccentHex : BoxDesign::BorderHex));
	pen.setWidth(1);
	p.setPen(pen);
	p.setBrush(Hex(BoxDesign::BgHex));
	p.drawRoundedRect(r, BoxDesign::FieldRadius, BoxDesign::FieldRadius);
}

// ============================================================
//  Button
// ============================================================

Button::Button(QWidget *parent, const QString &text, int width, ButtonKind kind)
: RpWidget(parent)
, _text(text)
, _fixedWidth(width)
, _kind(kind) {
	setCursor(Qt::PointingHandCursor);
	// 自然宽度 = 目标宽度。设了它，`VerticalLayout` 的 `resizeToNaturalWidth`
	// 才不会把这个按钮压成 1px（老 `CheckboxRow` 就踩过这个坑）。
	setNaturalWidth(width);
}

int Button::NaturalWidth(const QString &text, ButtonKind kind) {
	if (kind == ButtonKind::Link) {
		// 纯文字：只留一点点内边距，别按按钮那套 +32 撑开 —— 那会在文字
		// 右边留一块可点但看不见的空白，和「说明」链接的观感对不上。
		return TextWidth(text, Regular(BoxDesign::LabelFontSize)) + 8;
	}
	const auto &style = (kind == ButtonKind::Secondary)
		? Regular(BoxDesign::ButtonFontSize)
		: Semibold(BoxDesign::ButtonFontSize);
	return TextWidth(text, style) + 32;
}

void Button::setText(const QString &text) {
	if (_text == text) {
		return;
	}
	_text = text;
	update();
}

int Button::resizeGetHeight(int newWidth) {
	Q_UNUSED(newWidth);
	// `Invisible` 只提供命中区、视觉由父控件画（目前只有标题栏的关闭钮）。
	// 它的高度必须跟着声明宽度走（30x30），**不能**套 40 的按钮高 ——
	// 多出来的 10px 会让「× 下方那段空白」也能关掉弹窗，而且命中区会
	// 越过标题栏分隔线。
	if (_kind == ButtonKind::Invisible && _fixedWidth > 0) {
		return _fixedWidth;
	}
	// `Link` 是输入框右侧的文字动作：高度跟输入框一致（40），`DrawText` 会
	// 把文字垂直居中，视觉上和输入框里的文字同一条基线。
	if (_kind == ButtonKind::Link) {
		return BoxDesign::FieldHeight;
	}
	return BoxDesign::ButtonHeight;
}

void Button::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	if (_kind == ButtonKind::Invisible) {
		// 视觉由父控件画，见 `ButtonKind::Invisible` 的注释。
		return;
	}
	auto p = Painter(this);
	p.setRenderHint(QPainter::Antialiasing);
	if (!isEnabled()) {
		// 自绘控件不认 Qt 的 enabled 状态（`QWidget::setEnabled(false)` 只让
		// 它不派发鼠标事件），置灰得自己画 —— `GroupCard::setEnabled` 那边的
		// 注释说"它们自己的 paintEvent 按 isEnabled() 压暗"，但 `Button`
		// 之前一直没做，禁用组里的按钮看起来还是正常的。
		p.setOpacity(0.4);
	}
	if (_kind == ButtonKind::Link) {
		// 纯文字链接：无底色、无边框，只有文字可点。和 `Field::setAction`
		// 画出来的「说明」同一套观感（`Regular(LabelFontSize)` + 强调色）。
		DrawText(
			p,
			_text,
			Regular(BoxDesign::LabelFontSize),
			Hex(BoxDesign::AccentHex),
			rect(),
			Qt::AlignCenter);
		return;
	}

	auto bg = QColor();
	auto fg = QColor();
	auto border = QColor();
	auto bold = true;
	switch (_kind) {
	case ButtonKind::Primary:
		// 走官方填充按钮那一套（`activeButtonBg` / `activeButtonBgOver` /
		// `activeButtonBgRipple` / `activeButtonFg`）。
		//
		// 原来底用 `Hex(AccentHex)`（= `windowActiveTextFg`）、字用
		// `Hex(BgHex)`（= `boxBg`），浅色下碰巧是对的（蓝底白字），但深色
		// 主题下 `windowActiveTextFg` 是**浅蓝**、`boxBg` 是**深蓝黑** ——
		// 深字压浅蓝，对比度不够，而且和软件里任何官方填充按钮都不是
		// 一个色。`activeButtonFg` = `windowFgActive` 才是"填充底上的文字"。
		//
		// hover / press 也直接用官方的两个档位，不再对底色 `darker()` ——
		// `darker()` 是等比压暗，深色主题下会把蓝压成灰。
		bg = _pressed
			? st::activeButtonBgRipple->c
			: _hovered
			? st::activeButtonBgOver->c
			: st::activeButtonBg->c;
		fg = st::activeButtonFg->c;
		break;
	case ButtonKind::Secondary:
		bg = Hex(BoxDesign::BgHex);
		fg = Hex(BoxDesign::CancelFgHex);
		border = Hex(BoxDesign::BorderHex);
		bold = false;
		break;
	case ButtonKind::Tint:
		bg = Hex(BoxDesign::TintHex);
		fg = Hex(BoxDesign::AccentHex);
		break;
	case ButtonKind::Invisible:
	case ButtonKind::Link:
		return; // 上面已早退，这里只为让 switch 完整。
	}
	// Primary 的 hover / press 已经在上面按官方档位取好了，这里不能再压暗
	// 一次（会变成"暗两档"，和 `activeButtonBgOver` 对不上）。
	if (_kind != ButtonKind::Primary) {
		if (_pressed) {
			bg = bg.darker(108);
		} else if (_hovered) {
			bg = bg.darker(104);
		}
	}
	if (border.alpha() > 0) {
		auto pen = QPen(_hovered ? border.darker(106) : border);
		pen.setWidth(1);
		p.setPen(pen);
	} else {
		p.setPen(Qt::NoPen);
	}
	p.setBrush(bg);
	const auto r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
	p.drawRoundedRect(r, BoxDesign::ButtonRadius, BoxDesign::ButtonRadius);

	const auto &style = bold
		? Semibold(BoxDesign::ButtonFontSize)
		: Regular(BoxDesign::ButtonFontSize);
	DrawText(p, _text, style, fg, rect(), Qt::AlignCenter);
}

void Button::mousePressEvent(QMouseEvent *e) {
	if (e->button() == Qt::LeftButton && rect().contains(e->pos())) {
		_pressed = true;
		update();
	}
	RpWidget::mousePressEvent(e);
}

void Button::mouseReleaseEvent(QMouseEvent *e) {
	const auto was = _pressed;
	_pressed = false;
	update();
	RpWidget::mouseReleaseEvent(e);
	if (was && e->button() == Qt::LeftButton && rect().contains(e->pos())) {
		if (activated) {
			activated();
		}
	}
}

void Button::enterEventHook(QEnterEvent *e) {
	_hovered = true;
	update();
	RpWidget::enterEventHook(e);
}

void Button::leaveEventHook(QEvent *e) {
	_hovered = false;
	update();
	RpWidget::leaveEventHook(e);
}

// ============================================================
//  FieldWithButton
// ============================================================

FieldWithButton::FieldWithButton(
	QWidget *parent,
	rpl::producer<QString> placeholder,
	const QString &value,
	const QString &buttonText)
: RpWidget(parent)
, _field(this, std::move(placeholder), value) {
	_field->setParent(this);
	_field->show();

	// 「选择文件」「浏览文件夹」这类**次要动作**用纯文字链接，不再用药丸
	// 按钮（`Tint`）—— 和 `Field::setAction` 画出来的「说明」是同一套观感，
	// 一行里不会有两个抢眼的蓝块。
	//
	// 宽度按文字算（`NaturalWidth` 给的是文字宽 + 8），不要留固定 88 的空白：
	// 那会在文字右边多出一块"可点但看不见"的区域，点空白也能弹文件框。
	_button = Ui::CreateChild<Button>(
		this,
		buttonText,
		Button::NaturalWidth(buttonText, ButtonKind::Link),
		ButtonKind::Link);
	_button->show();
}

not_null<Ui::InputField*> FieldWithButton::input() const {
	return _field->input();
}

not_null<Ui::RpWidget*> FieldWithButton::button() const {
	return not_null<Ui::RpWidget*>(_button);
}

void FieldWithButton::setButtonCallback(
		Fn<void(not_null<Ui::InputField*>)> callback) {
	const auto button = _button;
	const auto field = _field.data();
	button->activated = [=] {
		if (callback) {
			callback(field->input());
		}
	};
}

int FieldWithButton::resizeGetHeight(int newWidth) {
	const auto buttonWidth = _button->width();
	const auto fieldWidth = std::max(
		newWidth - buttonWidth - 8,
		60);
	_field->resizeToWidth(fieldWidth);
	_field->moveToLeft(0, 0);
	_button->moveToLeft(fieldWidth + 8, 0);
	return BoxDesign::FieldHeight;
}

// ============================================================
//  Dropdown
// ============================================================

Dropdown::Dropdown(QWidget *parent, const QString &placeholder, int width)
: RpWidget(parent)
, _placeholder(placeholder)
, _fixedWidth(width) {
	setCursor(Qt::PointingHandCursor);
	if (width > 0) {
		setNaturalWidth(width);
	}
}

void Dropdown::setValue(const QString &value) {
	if (_value == value) {
		return;
	}
	_value = value;
	update();
}

void Dropdown::setIndex(int index) {
	if (_index == index) {
		return;
	}
	_index = index;
	update();
}

void Dropdown::setOptions(std::vector<QString> options, int initialIndex) {
	_options = std::move(options);
	if (_options.empty()) {
		return;
	}
	const auto index = std::clamp(initialIndex, 0, int(_options.size()) - 1);
	_index = index;
	_value = _options[index];
	update();
}

void Dropdown::showOptions() {
	if (_options.empty()) {
		return;
	}
	// 菜单挂在 Dropdown 自己身上（`CreateChild`），所以它**继承 dropdown
	// 的 enabled 状态**。下拉框本体现在走自绘禁用（见 setDropdownEnabled），
	// 不会原生禁用，这里再兜一层，防止将来有人误调原生 setEnabled。
	if (!_enabled) {
		return;
	}
	const auto menu = Ui::CreateChild<Ui::PopupMenu>(this);
	for (auto i = 0; i != int(_options.size()); ++i) {
		menu->addAction(_options[i], crl::guard(this, [=] {
			if (_index == i) {
				return;
			}
			_index = i;
			_value = _options[i];
			update();
			if (changed) {
				changed(i);
			}
		}));
	}
	// 锚在控件左下角，不要用 `QCursor::pos()`：光标可能停在控件右侧的
	// 空白里，菜单会弹到框外去，看起来像"点了没反应"。
	const auto global = mapToGlobal(QPoint(0, height()));
	menu->popup(global);
}

void Dropdown::setDropdownEnabled(bool enabled) {
	if (_enabled == enabled) {
		return;
	}
	_enabled = enabled;
	if (!_enabled) {
		_hovered = false;
	}
	setCursor(enabled ? Qt::PointingHandCursor : Qt::ArrowCursor);
	update();
}

void Dropdown::setFixedWidth(int width) {
	_fixedWidth = width;
	if (width > 0) {
		setNaturalWidth(width);
		resizeToWidth(width);
	}
}

int Dropdown::resizeGetHeight(int newWidth) {
	Q_UNUSED(newWidth);
	return BoxDesign::FieldHeight;
}

void Dropdown::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	if (!_enabled) {
		// 禁用态整体压暗 —— 和 CheckRow / RadioRow / CheckLine 同一套
		// （`p.setOpacity(0.4)`），不依赖 QGraphicsOpacityEffect。
		p.setOpacity(0.4);
	}
	p.setRenderHint(QPainter::Antialiasing);
	const auto r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
	auto pen = QPen((_enabled && _hovered)
		? Hex(BoxDesign::AccentHex)
		: Hex(BoxDesign::BorderHex));
	pen.setWidth(1);
	p.setPen(pen);
	p.setBrush(Hex(BoxDesign::BgHex));
	p.drawRoundedRect(r, BoxDesign::FieldRadius, BoxDesign::FieldRadius);

	const auto arrowSpace = 30;
	auto text = QRect(
		BoxDesign::FieldPadding,
		0,
		std::max(width() - BoxDesign::FieldPadding - arrowSpace, 10),
		height());
	if (_value.isEmpty()) {
		DrawText(
			p,
			_placeholder,
			Regular(BoxDesign::ValueFontSize),
			Hex(BoxDesign::PlaceholderHex),
			text);
	} else {
		DrawText(
			p,
			_value,
			Regular(BoxDesign::ValueFontSize),
			Hex(BoxDesign::ValueHex),
			text);
	}
	DrawChevron(
		p,
		QPointF(width() - 20, height() / 2.0),
		Hex(BoxDesign::MutedHex));
}

void Dropdown::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	if (!_enabled
		|| e->button() != Qt::LeftButton
		|| !rect().contains(e->pos())) {
		return;
	}
	// 有选项列表的（比较模式 / 单位 / 排序）走内置菜单；没有的交给外部
	// （会话多选、日期选择那种要弹自己的浮层）。
	if (!_options.empty()) {
		showOptions();
	} else if (activated) {
		activated();
	}
}

void Dropdown::enterEventHook(QEnterEvent *e) {
	_hovered = true;
	update();
	RpWidget::enterEventHook(e);
}

void Dropdown::leaveEventHook(QEvent *e) {
	_hovered = false;
	update();
	RpWidget::leaveEventHook(e);
}

// ============================================================
//  CheckRow
// ============================================================

CheckRow::CheckRow(
	QWidget *parent,
	std::vector<std::pair<QString, QString>> items,
	bool checkedByDefault,
	int gap)
: RpWidget(parent)
, _gap(gap) {
	_items.reserve(items.size());
	for (auto &[key, text] : items) {
		// 自然宽度 = 方框 + 间距 + 文字。**自己量**：`Ui::Checkbox` 没重写
		// `sizeHint()`，靠它量出来是 1px（老 CheckboxRow 踩过这个坑）。
		const auto natural = BoxDesign::OptionBox
			+ BoxDesign::OptionGap
			+ TextWidth(text, Regular(BoxDesign::OptionFontSize))
			+ 2; // 抗像素取整
		_items.push_back(Item{
			.key = std::move(key),
			.text = std::move(text),
			.checked = checkedByDefault,
			.natural = natural,
		});
	}
}

std::vector<QString> CheckRow::checkedKeys() const {
	auto result = std::vector<QString>();
	for (const auto &item : _items) {
		if (item.checked) {
			result.push_back(item.key);
		}
	}
	return result;
}

void CheckRow::setCheckedKeys(const std::vector<QString> &keys) {
	for (auto &item : _items) {
		item.checked = (std::find(keys.begin(), keys.end(), item.key)
			!= keys.end());
	}
	update();
}

int CheckRow::resizeGetHeight(int newWidth) {
	if (_items.empty()) {
		return 0;
	}
	// 按**内容自然宽度**排，放不下就换行（不平分：平分会把 "1080p"
	// 挤成 "10."）。
	constexpr auto kRowHeight = 22;
	auto x = 0;
	auto y = 0;
	auto lineCount = 1;
	for (auto &item : _items) {
		const auto natural = std::max(item.natural, 1);
		if (x > 0 && x + natural > newWidth) {
			x = 0;
			y += kRowHeight + BoxDesign::LabelGap;
			++lineCount;
		}
		const auto width = std::min(natural, newWidth);
		item.rect = QRect(x, y, width, kRowHeight);
		x += width + _gap;
	}
	return y + kRowHeight;
}

void CheckRow::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	if (!_enabled) {
		// 禁用态统一 40% 不透明。`setOpacity` 影响后面所有绘制，
		// 不用给每个 item 单独算颜色。
		p.setOpacity(0.4);
	}
	for (auto i = 0; i != int(_items.size()); ++i) {
		const auto &item = _items[i];
		const auto box = QRect(
			item.rect.left(),
			item.rect.top() + (item.rect.height() - BoxDesign::OptionBox) / 2,
			BoxDesign::OptionBox,
			BoxDesign::OptionBox);
		PaintCheck(p, box, item.checked, _hovered == i);
		DrawText(
			p,
			item.text,
			Regular(BoxDesign::OptionFontSize),
			Hex(BoxDesign::ValueHex),
			QRect(
				box.right() + 1 + BoxDesign::OptionGap,
				item.rect.top(),
				std::max(item.rect.width()
					- BoxDesign::OptionBox
					- BoxDesign::OptionGap, 10),
				item.rect.height()));
	}
}

void CheckRow::setEnabled(bool enabled) {
	if (_enabled == enabled) {
		return;
	}
	_enabled = enabled;
	if (!_enabled) {
		// 禁用时别留着高亮：鼠标可能还停在上面，视觉上会像"还能点"。
		_hovered = -1;
		setCursor(Qt::ArrowCursor);
	}
	update();
}

void CheckRow::toggle(int index) {
	if (index < 0 || index >= int(_items.size())) {
		return;
	}
	auto &item = _items[index];
	if (!_enabled) {
		return;
	}
	item.checked = !item.checked;
	update();
	if (changed) {
		changed(item.key, item.checked);
	}
}

void CheckRow::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	if (!_enabled || e->button() != Qt::LeftButton) {
		return;
	}
	for (auto i = 0; i != int(_items.size()); ++i) {
		if (_items[i].rect.contains(e->pos())) {
			toggle(i);
			return;
		}
	}
}

void CheckRow::mouseMoveEvent(QMouseEvent *e) {
	RpWidget::mouseMoveEvent(e);
	if (!_enabled) {
		return;
	}
	auto hovered = -1;
	for (auto i = 0; i != int(_items.size()); ++i) {
		if (_items[i].rect.contains(e->pos())) {
			hovered = i;
			break;
		}
	}
	if (hovered != _hovered) {
		_hovered = hovered;
		setCursor(hovered >= 0
			? Qt::PointingHandCursor
			: Qt::ArrowCursor);
		update();
	}
}

void CheckRow::leaveEventHook(QEvent *e) {
	_hovered = -1;
	update();
	RpWidget::leaveEventHook(e);
}

// ============================================================
//  CheckLine
// ============================================================

CheckLine::CheckLine(
	QWidget *parent,
	const QString &text,
	bool checked,
	const QString &note)
: RpWidget(parent)
, _text(text)
, _note(note)
, _checked(checked) {
	setCursor(Qt::PointingHandCursor);
}

void CheckLine::setNote(const QString &note) {
	if (_note == note) {
		return;
	}
	_note = note;
	resizeToWidth(width());
	update();
}

void CheckLine::setChecked(bool checked) {
	if (_checked == checked) {
		return;
	}
	_checked = checked;
	update();
}

int CheckLine::resizeGetHeight(int newWidth) {
	const auto textWidth = std::max(
		newWidth - BoxDesign::OptionBox - BoxDesign::OptionGap,
		10);
	// 按文字实际换行后的高度算 —— 这一行的文案可能很长（"改写正文后重发
	// （不再显示「转发」）"），固定 22px 会把第二行切掉。
	auto string = Ui::Text::String(
		Regular(BoxDesign::OptionFontSize),
		_text,
		kDefaultTextOptions,
		0);
	_lineHeight = std::max(string.countHeight(textWidth), BoxDesign::OptionBox);

	if (_note.isEmpty()) {
		_noteHeight = 0;
		return _lineHeight;
	}
	const auto noteWidth = std::max(newWidth - BoxDesign::OptionGap, 10);
	auto note = Ui::Text::String(
		Regular(BoxDesign::HintFontSize),
		_note,
		kDefaultTextOptions,
		0);
	// 说明缩进到文字起始位置（和勾选框文字对齐），右边留满宽。
	auto indented = std::max(noteWidth - BoxDesign::OptionBox, 10);
	_noteHeight = note.countHeight(indented);
	return _lineHeight + 4 + _noteHeight;
}

void CheckLine::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	const auto box = QRect(
		0,
		(_lineHeight - BoxDesign::OptionBox) / 2,
		BoxDesign::OptionBox,
		BoxDesign::OptionBox);
	PaintCheck(p, box, _checked, false);
	DrawText(
		p,
		_text,
		Regular(BoxDesign::OptionFontSize),
		Hex(BoxDesign::ValueHex),
		QRect(
			BoxDesign::OptionBox + BoxDesign::OptionGap,
			0,
			width() - BoxDesign::OptionBox - BoxDesign::OptionGap,
			_lineHeight));
	if (_note.isEmpty()) {
		return;
	}
	const auto left = BoxDesign::OptionBox + BoxDesign::OptionGap;
	DrawText(
		p,
		_note,
		Regular(BoxDesign::HintFontSize),
		Hex(BoxDesign::MutedHex),
		QRect(
			left,
			_lineHeight + 4,
			width() - left,
			_noteHeight),
		Qt::AlignLeft | Qt::AlignTop,
		_noteHeight > BoxDesign::HintFontSize + 6 ? 8 : 1);
}

void CheckLine::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	if (e->button() != Qt::LeftButton || !rect().contains(e->pos())) {
		return;
	}
	_checked = !_checked;
	update();
	if (changed) {
		changed(_checked);
	}
}

// ============================================================
//  RadioRow
// ============================================================

RadioRow::RadioRow(
	QWidget *parent,
	std::vector<std::pair<int, QString>> items,
	int initialValue,
	int gap)
: RpWidget(parent)
, _current(initialValue) {
	_items.reserve(items.size());
	for (auto &[value, text] : items) {
		const auto natural = BoxDesign::OptionBox
			+ BoxDesign::OptionGap
			+ TextWidth(text, Regular(BoxDesign::OptionFontSize))
			+ 2;
		_items.push_back(Item{
			.value = value,
			.text = std::move(text),
			.natural = natural,
		});
	}
	// `_gap` 记在自然宽度里：RadioRow 按顺序排，行不通就换行，间距由
	// 调用方传入的 gap 决定。
	Q_UNUSED(gap);
}

void RadioRow::setCurrent(int value) {
	if (_current == value) {
		return;
	}
	_current = value;
	update();
}

int RadioRow::resizeGetHeight(int newWidth) {
	if (_items.empty()) {
		return 0;
	}
	constexpr auto kRowHeight = 22;
	auto x = 0;
	auto y = 0;
	auto firstLine = true;
	for (auto &item : _items) {
		const auto natural = std::max(item.natural, 1);
		// 单选按钮之间固定 26px（设计稿「不限 / 横屏 / 竖屏」那一排）。
		const auto gap = firstLine ? 0 : BoxDesign::RadioGap;
		if (x > 0 && x + gap + natural > newWidth) {
			x = 0;
			y += kRowHeight + BoxDesign::LabelGap;
			firstLine = true;
		}
		const auto left = x + (firstLine ? 0 : gap);
		const auto width = std::min(natural, newWidth);
		item.rect = QRect(left, y, width, kRowHeight);
		x = left + width;
		firstLine = false;
	}
	return y + kRowHeight;
}

void RadioRow::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	if (!_enabled) {
		p.setOpacity(0.4);
	}
	for (auto i = 0; i != int(_items.size()); ++i) {
		const auto &item = _items[i];
		const auto box = QRect(
			item.rect.left(),
			item.rect.top() + (item.rect.height() - BoxDesign::OptionBox) / 2,
			BoxDesign::OptionBox,
			BoxDesign::OptionBox);
		PaintRadio(p, box, item.value == _current, _hovered == i);
		DrawText(
			p,
			item.text,
			Regular(BoxDesign::OptionFontSize),
			Hex(BoxDesign::ValueHex),
			QRect(
				box.right() + 1 + BoxDesign::OptionGap,
				item.rect.top(),
				std::max(item.rect.width()
					- BoxDesign::OptionBox
					- BoxDesign::OptionGap, 10),
				item.rect.height()));
	}
}

void RadioRow::setEnabled(bool enabled) {
	if (_enabled == enabled) {
		return;
	}
	_enabled = enabled;
	if (!_enabled) {
		_hovered = -1;
		setCursor(Qt::ArrowCursor);
	}
	update();
}

void RadioRow::select(int index) {
	if (index < 0 || index >= int(_items.size())) {
		return;
	}
	const auto value = _items[index].value;
	if (_current == value) {
		return;
	}
	_current = value;
	update();
	if (changed) {
		changed(value);
	}
}

void RadioRow::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	if (!_enabled || e->button() != Qt::LeftButton) {
		return;
	}
	for (auto i = 0; i != int(_items.size()); ++i) {
		if (_items[i].rect.contains(e->pos())) {
			select(i);
			return;
		}
	}
}

void RadioRow::mouseMoveEvent(QMouseEvent *e) {
	RpWidget::mouseMoveEvent(e);
	if (!_enabled) {
		return;
	}
	auto hovered = -1;
	for (auto i = 0; i != int(_items.size()); ++i) {
		if (_items[i].rect.contains(e->pos())) {
			hovered = i;
			break;
		}
	}
	if (hovered != _hovered) {
		_hovered = hovered;
		setCursor(hovered >= 0
			? Qt::PointingHandCursor
			: Qt::ArrowCursor);
		update();
	}
}

void RadioRow::leaveEventHook(QEvent *e) {
	_hovered = -1;
	update();
	RpWidget::leaveEventHook(e);
}

// ============================================================
//  Hint
// ============================================================

Hint::Hint(QWidget *parent, const QString &text, Kind kind)
: RpWidget(parent)
, _text(text)
, _kind(kind) {
}

void Hint::setText(const QString &text) {
	if (_text == text) {
		return;
	}
	_text = text;
	resizeToWidth(width());
	update();
}

int Hint::resizeGetHeight(int newWidth) {
	_width = std::max(newWidth, 10);
	const auto &style = (_kind == Kind::Hint)
		? Regular(BoxDesign::HintFontSize)
		: (_kind == Kind::Label)
		? Regular(BoxDesign::LabelFontSize)
		: Regular(BoxDesign::LabelFontSize);
	if (_text.isEmpty()) {
		_height = 0;
		_lines = 0;
		return 0;
	}
	auto string = Ui::Text::String(style, _text, kDefaultTextOptions, 0);
	_height = string.countHeight(_width);
	_lines = std::max(_height / std::max(string.minHeight(), 1), 1);
	return _height;
}

void Hint::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	if (_text.isEmpty()) {
		return;
	}
	auto p = Painter(this);
	if (!isEnabled()) {
		p.setOpacity(0.4);
	}
	const auto &style = (_kind == Kind::Hint)
		? Regular(BoxDesign::HintFontSize)
		: Regular(BoxDesign::LabelFontSize);
	const auto color = (_kind == Kind::Hint)
		? Hex(BoxDesign::MutedHex)
		: (_kind == Kind::Label)
		? Hex(BoxDesign::LabelHex)
		: Hex(BoxDesign::NoteFgHex);
	DrawText(
		p,
		_text,
		style,
		color,
		rect(),
		Qt::AlignLeft | Qt::AlignTop,
		8);
}

// ============================================================
//  Row
// ============================================================

Row::Row(QWidget *parent)
: RpWidget(parent) {
}

not_null<Ui::RpWidget*> Row::add(
		object_ptr<Ui::RpWidget> widget,
		int weight) {
	const auto raw = widget.data();
	widget->setParent(this);
	widget->show();
	_items.push_back(Item{
		.widget = raw,
		.weight = std::max(weight, 1),
	});
	return raw;
}

not_null<Field*> Row::addField(
		const QString &label,
		object_ptr<Ui::RpWidget> content,
		int weight,
		bool inlineLabel) {
	auto field = object_ptr<Field>(
		this,
		label,
		std::move(content),
		inlineLabel);
	const auto raw = field.data();
	add(std::move(field), weight);
	return raw;
}

void Row::setGap(int gap) {
	_gap = std::max(gap, 0);
	resizeToWidth(width());
}

int Row::resizeGetHeight(int newWidth) {
	if (_items.empty()) {
		return 0;
	}
	auto total = 0;
	for (const auto &item : _items) {
		total += item.weight;
	}
	const auto gaps = _gap * (int(_items.size()) - 1);
	const auto available = std::max(newWidth - gaps, 10);
	auto x = 0;
	auto height = 0;
	for (auto i = 0; i != int(_items.size()); ++i) {
		const auto &item = _items[i];
		const auto width = std::max(
			available * item.weight / total,
			20);
		item.widget->resizeToWidth(width);
		item.widget->moveToLeft(x, 0);
		height = std::max(height, item.widget->height());
		x += width + _gap;
	}
	return height;
}

// ============================================================
//  NoteBox
// ============================================================
//
// 设计稿里「改写正文后重发」下面那块浅蓝说明。用自绘而不是 `Ui::FlatLabel`：
// FlatLabel 的底色来自 palette，做不出这个固定淡蓝底 + 圆角 + 内边距的块。

NoteBox::NoteBox(QWidget *parent, const QString &text)
: RpWidget(parent)
, _text(text) {
}

void NoteBox::setText(const QString &text) {
	if (_text == text) {
		return;
	}
	_text = text;
	resizeToWidth(width());
	update();
}

int NoteBox::resizeGetHeight(int newWidth) {
	if (_text.isEmpty()) {
		_textHeight = 0;
		return 0;
	}
	const auto inner = std::max(
		newWidth - 2 * kNotePaddingH,
		10);
	auto string = Ui::Text::String(
		Regular(BoxDesign::HintFontSize),
		_text,
		kDefaultTextOptions,
		0);
	_textHeight = string.countHeight(inner);
	return _textHeight + 2 * kNotePaddingV;
}

void NoteBox::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	if (!isEnabled()) {
		p.setOpacity(0.4);
	}
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(Qt::NoPen);
	p.setBrush(Hex(BoxDesign::NoteHex));
	p.drawRoundedRect(
		QRectF(rect()),
		kNoteRadius,
		kNoteRadius);
	if (_text.isEmpty()) {
		return;
	}
	DrawText(
		p,
		_text,
		Regular(BoxDesign::HintFontSize),
		Hex(BoxDesign::NoteFgHex),
		QRect(
			kNotePaddingH,
			kNotePaddingV,
			width() - 2 * kNotePaddingH,
			_textHeight),
		Qt::AlignLeft | Qt::AlignTop,
		8);
}

// ============================================================
//  Field
// ============================================================
//
// 标签 + 控件。标签高度按字号算（`LabelFontSize + 4`），控件从
// `LabelFontSize + 4 + LabelGap` 开始 —— 设计稿里标签行高约 17、间距 7。
//
// `inlineLabel` 模式（「文件名规则 ... 说明」）：标签和动作链接在同一行，
// 控件在下面。链接可点区域就是文字本身，不做整行可点。

Field::Field(
	QWidget *parent,
	const QString &label,
	object_ptr<Ui::RpWidget> content,
	bool inlineLabel)
: RpWidget(parent)
, _label(label)
, _content(std::move(content))
, _inlineLabel(inlineLabel) {
	_content->setParent(this);
	_content->show();
	// 字段里装的是包了原生 InputField 的控件时，把里层交出去，免得调用方
	// 还要自己 dynamic_cast 再取 input()。
	//
	// **三种包装都要覆盖**：`TextField`（裸输入框）、`FieldWithButton`
	// （输入框 + 右侧按钮）、`FieldWithUnit`（输入框 + 右侧单位）。
	//
	// 漏掉一种，调用方 `field->input()` 就拿到 nullptr，之后
	// `input->getLastText()` / `input->changes()` 直接在空指针上取成员。
	// 2026-11-28 的崩溃就是这么来的：`textFile` 的内容是
	// `FieldWithButton`，`input()` 一路返回 nullptr 却没人检查，直到
	// `textFile->changes()` 第一次解引用才炸 —— 崩在 rpl 订阅里，
	// 看起来像 rpl 的问题，实际是这个函数少认了一种类型。
	if (const auto field = dynamic_cast<TextField*>(_content.data())) {
		_input = field->input();
	} else if (const auto withButton
		= dynamic_cast<FieldWithButton*>(_content.data())) {
		_input = withButton->input().get();
	} else if (const auto withUnit
		= dynamic_cast<FieldWithUnit*>(_content.data())) {
		_input = withUnit->input().get();
	} else if (auto input = dynamic_cast<Ui::InputField*>(_content.data())) {
		_input = input;
	}
	// 兜底：上面是"枚举包装类型"，以后再加一种包装（比如 `输入框 + 下拉`）
	// 就又会漏一次 —— 而漏掉的后果是空指针崩溃，不是编译错误。
	//
	// 递归找第一个后代 `InputField`，任何"包着输入框"的控件都能命中，不用
	// 改这里。装在字段里的 `Dropdown` 这类没有输入框的控件找不到，仍然
	// 返回 null —— 和上面枚举的语义一致。
	//
	// **不能**写 `findChild<Ui::InputField*>()`：`findChild` 内部走
	// `qobject_cast`，要求目标类有 `Q_OBJECT` 宏，而 `Ui::InputField` 是
	// tdesktop 的自绘控件、没有 moc 元信息，直接编译期
	// `static_assert: 'No Q_OBJECT in the class passed to QObject::findChild'`。
	// 所以只能拿 `QWidget*` 列表自己 `dynamic_cast`（RTTI 一路都开着）。
	if (!_input) {
		const auto children = _content->findChildren<QWidget*>();
		for (const auto &child : children) {
			if (const auto input = dynamic_cast<Ui::InputField*>(child)) {
				_input = input;
				break;
			}
		}
	}
}

not_null<Ui::RpWidget*> Field::content() const {
	return _content.data();
}

Ui::InputField *Field::input() const {
	return _input;
}

void Field::setLabel(const QString &label) {
	if (_label == label) {
		return;
	}
	_label = label;
	update();
}

void Field::setAction(const QString &text, Fn<void()> callback) {
	_action = text;
	_actionCallback = std::move(callback);
	_actionRect = QRect();
	update();
}

int Field::resizeGetHeight(int newWidth) {
	const auto contentTop = _label.isEmpty()
		? 0
		: (kLabelHeight + BoxDesign::LabelGap);
	_content->resizeToWidth(newWidth);
	_content->moveToLeft(0, contentTop);

	if (!_action.isEmpty()) {
		const auto width = TextWidth(
			_action,
			Regular(BoxDesign::LabelFontSize));
		_actionRect = QRect(
			std::max(newWidth - width, 0),
			0,
			width,
			kLabelHeight);
	} else {
		_actionRect = QRect();
	}
	return contentTop + _content->height();
}

void Field::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	if (_label.isEmpty()) {
		return;
	}
	auto p = Painter(this);
	// 整卡置灰时标签一起变淡（`GroupCard::setEnabled` 会对每个子控件调
	// 原生 setEnabled，所以这里读 isEnabled() 就是最准的状态）。
	if (!isEnabled()) {
		p.setOpacity(0.4);
	}
	const auto labelWidth = _action.isEmpty()
		? width()
		: std::max(_actionRect.left() - 12, 10);
	DrawText(
		p,
		_label,
		Regular(BoxDesign::LabelFontSize),
		Hex(BoxDesign::LabelHex),
		QRect(0, 0, labelWidth, kLabelHeight));
	if (_action.isEmpty()) {
		return;
	}
	// 两个分支同色是**故意的**，不是漏改：官方 `defaultLinkButton` 的
	// `color` 和 `overColor` 就是同一个 `windowActiveTextFg`
	// （widgets.style:696-701），hover 反馈靠的是换字重/下划线，不是变色。
	// 这个三元留着是为了以后真要加 hover 色时有个落点。
	DrawText(
		p,
		_action,
		Regular(BoxDesign::LabelFontSize),
		Hex(_actionHovered
			? BoxDesign::AccentHex
			: BoxDesign::AccentHex),
		_actionRect,
		Qt::AlignRight | Qt::AlignVCenter);
}

void Field::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	if (e->button() == Qt::LeftButton
		&& !_actionRect.isEmpty()
		&& _actionRect.contains(e->pos())
		&& _actionCallback) {
		_actionCallback();
	}
}

void Field::mouseMoveEvent(QMouseEvent *e) {
	RpWidget::mouseMoveEvent(e);
	const auto hovered = !_actionRect.isEmpty()
		&& _actionRect.contains(e->pos());
	if (hovered != _actionHovered) {
		_actionHovered = hovered;
		setCursor(hovered ? Qt::PointingHandCursor : Qt::ArrowCursor);
		update();
	}
}

void Field::leaveEventHook(QEvent *e) {
	if (_actionHovered) {
		_actionHovered = false;
		update();
	}
	RpWidget::leaveEventHook(e);
}

// ============================================================
//  FieldWithUnit / MeasureRow / IntervalRow
// ============================================================

FieldWithUnit::FieldWithUnit(
	QWidget *parent,
	rpl::producer<QString> placeholder,
	const QString &value,
	std::vector<QString> units,
	int initialIndex,
	int unitWidth)
: RpWidget(parent)
, _field(this, std::move(placeholder), value) {
	_field->setParent(this);
	_field->show();

	_unit = Ui::CreateChild<Dropdown>(this, QString(), unitWidth);
	// 单位块点开由宿主弹菜单（它才知道每档对应的引擎字面量）。
	//
	// 但 `_options` **必须在这里就喂进去**：`Dropdown::showOptions()` 第一行
	// 是 `if (_options.empty()) return;`，没喂就等于点它毫无反应 —— 之前的
	// 实现只 `setValue` / `setIndex` 而没 `setOptions`，于是「单位下拉框
	// 点了没反应」（2026-11-27 反馈）。只调 `setValue` 也不会补 `_options`。
	if (!units.empty()) {
		const auto index = std::clamp(
			initialIndex,
			0,
			int(units.size()) - 1);
		_unit->setOptions(units, index);
	}
	_unit->show();
}

not_null<Ui::InputField*> FieldWithUnit::input() const {
	return _field->input();
}

int FieldWithUnit::unitIndex() const {
	return _unit->index();
}

void FieldWithUnit::setUnitIndex(int index) {
	_unit->setIndex(index);
}

void FieldWithUnit::setLeadingSpace(int width) {
	if (_leading == width) {
		return;
	}
	_leading = width;
	resizeToWidth(this->width());
}

int FieldWithUnit::resizeGetHeight(int newWidth) {
	const auto unitWidth = _unit->width();
	const auto fieldWidth = std::max(
		newWidth - unitWidth - BoxDesign::OptionGap - _leading,
		60);
	_field->resizeToWidth(fieldWidth);
	_field->moveToLeft(_leading, 0);
	_unit->moveToLeft(fieldWidth + _leading + BoxDesign::OptionGap, 0);
	return BoxDesign::FieldHeight;
}

void FieldWithUnit::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	// 单位块本身由 `Dropdown` 画（同一个 40px 圆角 + chevron），这里不用补。
}

void FieldWithUnit::mouseReleaseEvent(QMouseEvent *e) {
	RpWidget::mouseReleaseEvent(e);
	// `Dropdown` 自己是子控件，点它会先被它吃掉 —— 所以这里只在
	// `activated` 里转出去。留空实现是为了以后加"整块可点"时有个位置。
}

MeasureRow::MeasureRow(
	QWidget *parent,
	std::vector<QString> operators,
	int initialOperator,
	rpl::producer<QString> placeholder,
	const QString &value,
	std::vector<QString> units,
	int initialUnit)
: RpWidget(parent) {
	_op = Ui::CreateChild<Dropdown>(this, QString(), _opWidth);
	_op->setOptions(std::move(operators), initialOperator);
	_op->show();

	_value = Ui::CreateChild<FieldWithUnit>(
		this,
		std::move(placeholder),
		value,
		std::move(units),
		initialUnit);
	_value->show();
}

not_null<Ui::InputField*> MeasureRow::input() const {
	return _value->input();
}

int MeasureRow::operatorIndex() const {
	return _op->index();
}

int MeasureRow::unitIndex() const {
	return _value->unitIndex();
}

void MeasureRow::setOperatorIndex(int index) {
	_op->setIndex(index);
}

void MeasureRow::setUnitIndex(int index) {
	_value->setUnitIndex(index);
}

int MeasureRow::resizeGetHeight(int newWidth) {
	const auto unitWidth = 92;
	const auto gap = BoxDesign::OptionGap;
	const auto valueWidth = std::max(
		newWidth - _opWidth - gap - unitWidth - gap,
		60);
	_op->moveToLeft(0, 0);
	// 数值框的"单位"由 `MeasureRow` 自己排，所以这里给 `FieldWithUnit`
	// 的宽度 = 数值 + 间隙 + 单位。
	_value->resizeToWidth(valueWidth + gap + unitWidth);
	_value->moveToLeft(_opWidth + gap, 0);
	return BoxDesign::FieldHeight;
}

IntervalRow::IntervalRow(
	QWidget *parent,
	const QString &everyOne,
	const QString &valuePlaceholder,
	const QString &untilText,
	std::vector<QString> units,
	const QString &tail,
	int initialIndex)
: RpWidget(parent)
, _everyOne(everyOne)
, _untilText(untilText)
, _tail(tail)
, _from(this, rpl::single(valuePlaceholder))
, _to(this, rpl::single(valuePlaceholder)) {
	_from->setParent(this);
	_from->show();
	_to->setParent(this);
	_to->show();

	_unit = Ui::CreateChild<Dropdown>(this, QString(), _unitWidth);
	// 和 `FieldWithUnit` 同一个坑（2026-11-27 修过一次，这里漏了）：
	// `Dropdown::showOptions()` 第一行是 `if (_options.empty()) return;`，
	// 只调 `setValue` / `setIndex` **不会**补 `_options`，于是点它毫无反应，
	// 而且 `activated` 也没设 —— 两个分支都走不通，表现得像"被禁用"。
	// 「执行频率」那一行的单位下拉点不动就是这个原因（2026-11-28 反馈）。
	if (!units.empty()) {
		const auto index = std::clamp(initialIndex, 0, int(units.size()) - 1);
		_unit->setOptions(std::move(units), index);
	}
	_unit->show();
}

not_null<Ui::InputField*> IntervalRow::from() const {
	return _from->input();
}

not_null<Ui::InputField*> IntervalRow::to() const {
	return _to->input();
}

int IntervalRow::unitIndex() const {
	return _unit->index();
}

int IntervalRow::resizeGetHeight(int newWidth) {
	const auto everyWidth = TextWidth(
		_everyOne,
		Regular(BoxDesign::OptionFontSize));
	const auto untilWidth = TextWidth(
		_untilText,
		Regular(BoxDesign::OptionFontSize));
	const auto tailWidth = TextWidth(
		_tail,
		Regular(BoxDesign::OptionFontSize));
	constexpr auto kNumberWidth = 86;
	constexpr auto kGap = 8;

	auto x = 0;
	_every = QRect(x, 0, everyWidth, BoxDesign::FieldHeight);
	x += everyWidth + kGap;

	_from->resizeToWidth(kNumberWidth);
	_from->moveToLeft(x, 0);
	x += kNumberWidth + kGap;

	_until = QRect(x, 0, untilWidth, BoxDesign::FieldHeight);
	x += untilWidth + kGap;

	_to->resizeToWidth(kNumberWidth);
	_to->moveToLeft(x, 0);
	x += kNumberWidth + kGap;

	_unit->moveToLeft(x, 0);
	x += _unitWidth + kGap;

	_tailRect = QRect(x, 0, tailWidth, BoxDesign::FieldHeight);
	return BoxDesign::FieldHeight;
}

void IntervalRow::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	DrawText(
		p,
		_everyOne,
		Regular(BoxDesign::OptionFontSize),
		Hex(BoxDesign::LabelHex),
		_every);
	DrawText(
		p,
		_untilText,
		Regular(BoxDesign::OptionFontSize),
		Hex(BoxDesign::LabelHex),
		_until);
	DrawText(
		p,
		_tail,
		Regular(BoxDesign::OptionFontSize),
		Hex(BoxDesign::LabelHex),
		_tailRect);
}

// ============================================================
//  GroupCard
// ============================================================

GroupCard::GroupCard(QWidget *parent, const QString &title)
: RpWidget(parent)
, _title(title)
, _body(this) {
	_body->setParent(this);
	_body->show();
	_titleHeight = 18;
}

int GroupCard::resizeGetHeight(int newWidth) {
	const auto inner = std::max(
		newWidth - 2 * BoxDesign::CardPadding,
		10);
	// 标题行 + 卡片内间距 + 内容区。
	const auto bodyTop = BoxDesign::CardPadding
		+ _titleHeight
		+ BoxDesign::CardGap;
	_body->resizeToWidth(inner);
	_body->moveToLeft(BoxDesign::CardPadding, bodyTop);
	const auto height = bodyTop + _body->height() + BoxDesign::CardPadding;
	_height = height;
	return height;
}

void GroupCard::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	// **不铺底色**（2026-11-28 反馈「分组区域灰色背景不太美观」）。
	//
	// 原来铺的是 `CardHex` → `st::windowBgOver`，浅色主题下是 #f1f1f1，
	// 和弹窗页面底（`boxBg` = 白）只差一点点 —— 既不像卡片也不像分隔，
	// 看起来只是一块脏。现在分组靠**标题**和留白区分，和软件里设置页的
	// 分组观感一致。
	//
	// 留白（`CardPadding`）保留：标题和内容的左边缘仍然对齐，只是不再有
	// 一个矩形把它们框起来。

	// 标题在禁用态一起变浅，否则"蓝标题 + 灰内容"看起来像只有内容坏了。
	const auto titleColor = _enabled
		? Hex(BoxDesign::AccentHex)
		: Hex(BoxDesign::MutedHex);
	DrawText(
		p,
		_title,
		Semibold(BoxDesign::GroupTitleFontSize),
		titleColor,
		QRect(
			BoxDesign::CardPadding,
			BoxDesign::CardPadding - 1,
			width() - 2 * BoxDesign::CardPadding,
			_titleHeight),
		Qt::AlignLeft | Qt::AlignVCenter);
}

void GroupCard::setEnabled(bool enabled) {
	// 重入护栏，放在最前面（包括 `_enabled == enabled` 判断之前）：嵌套调用
	// 一律直接丢弃，由最外层那次决定最终态。`_body->setGraphicsEffect()` /
	// 子控件 `setEnabled()` 都会触发 Qt 内部的 polish + updateGeometry，
	// 而本函数是被 `InputField::changes()` 驱动的 —— 布局跑到一半又可能挪
	// 焦点、引发新的 changes。真递归下去就是消息循环被压死（表现为"打开
	// 批量发送任务直接卡死"，2026-11-16）。
	if (_updatingEnabled) {
		return;
	}
	if (_enabled == enabled) {
		return;
	}
	_enabled = enabled;

	_updatingEnabled = true;
	struct Guard final {
		bool &flag;
		~Guard() { flag = false; }
	} guard{ _updatingEnabled };

	// 视觉：内容区整体压暗 —— 靠**每个自绘控件在自己的 paintEvent 里
	// `p.setOpacity(0.4)`**，不用 `QGraphicsOpacityEffect`。
	//
	// effect 会让整棵子树走离屏渲染（先画到 QPixmap 再合成），而本函数被
	// `InputField::changes()` 逐字符驱动，弹窗一打开回填初始值就连锁触发。
	// 更糟的是 `setGraphicsEffect()` 本身要 take/install 一遍，顺带
	// polish + updateGeometry 整棵子树 —— 这就是"打开批量发送就卡死"的
	// 主因（2026-11-16）。
	//
	// 现在每个控件自己变淡（CheckRow / RadioRow / CheckLine / Dropdown /
	// TextField / Field 都有这套），零重排、零离屏，视觉同样是"整体变淡"。
	_body->update();
	update();

	// 交互：Qt 的 `QWidget::setEnabled(false)` 对自绘控件不生效 ——
	// `CheckRow` / `RadioRow` / `Dropdown` 在各自的 mouse 事件里判断自己的
	// 标志位，不认识 Qt 那个。所以每个自绘控件都单独通知一遍；**只对真正
	// 的原生控件（InputField 等）调 Qt 的 setEnabled**。
	//
	// 特别注意 `Dropdown`：给它调原生 `setEnabled(false)` 会让它彻底收不到
	// 鼠标事件（Qt 原生语义），弹窗里的下拉从此点不动 —— 这就是
	// "下拉框不能下拉"的根因（2026-11-16）。
	//
	// 2026-11-27 补充：`findChildren` 返回**所有后代**，除了叶子控件还有
	// `MeasureRow` / `IntervalRow` / `FieldWithUnit` / `Row` 这类**容器**。
	// 原先它们落进 `else` 被原生 `setEnabled()` 禁掉了 —— 而 Qt 的禁用是
	// **继承性**的，容器一灰，内部本该自己管 `_enabled` 的 `Dropdown`
	// 就再也收不到鼠标事件，表现为「操作符 / 单位下拉框点不动」而同一张
	// 卡片里别的控件正常。容器自身没有可点区域，所以**只跳过、不原生禁用**，
	// 交互交给它内部的叶子各自处理（递归遍历照样会覆盖到它们）。
	const auto children = _body->findChildren<QWidget*>();
	for (const auto &child : children) {
		if (const auto row = dynamic_cast<CheckRow*>(child)) {
			row->setEnabled(enabled);
		} else if (const auto radio = dynamic_cast<RadioRow*>(child)) {
			radio->setEnabled(enabled);
		} else if (const auto line = dynamic_cast<CheckLine*>(child)) {
			line->setEnabled(enabled);
		} else if (const auto dropdown = dynamic_cast<Dropdown*>(child)) {
			dropdown->setDropdownEnabled(enabled);
		} else if (dynamic_cast<MeasureRow*>(child)
			|| dynamic_cast<IntervalRow*>(child)
			|| dynamic_cast<FieldWithUnit*>(child)
			|| dynamic_cast<Row*>(child)) {
			// 容器：不碰 Qt 的 enabled 标志，见上面说明。
		} else {
			// 真正的原生叶子（`TextField` / `Field` / `Button` /
			// `FieldWithButton` / `Hint` / `NoteBox` 等）：正常原生禁用，
			// 它们自己的 `paintEvent` 也按 `isEnabled()` 压暗。
			child->setEnabled(enabled);
		}
		// 禁用/启用会让 TextField / Dropdown 的描边颜色变化，但它们读的是
		// 子控件的实时状态（见 TextField::paintEvent），收不到任何通知 ——
		// 逐个重绘一遍，不然置灰瞬间会留一格旧描边。
		child->update();
	}
	_body->update();
	update();
}

// ============================================================
//  Shell
// ============================================================

// 底栏：一条分隔线 + 左侧提示 + 右侧「取消 / 确认」。
//
// 单独成一个控件、由 `setPinnedToBottomContent` 挂在弹窗底部，**不进
// ScrollArea** —— 否则内容一长按钮就被滚出可视区（2026-11-26 截图里
// 取消/确认被裁在框外就是这么来的）。
//
// `kFooterBlank`：按钮上下各留这么多。底栏总高 = ButtonHeight + 2 * 它
// （40 + 36 = 76）。别直接拿 `BoxDesign::FooterHeight` 当高度再减半 ——
// 那是设计稿给的标称值，减出来 16 对 40px 按钮偏紧，实测看起来像
// "按钮压到卡片底边"（2026-11-27 反馈）。
inline constexpr auto kFooterBlank = 18;

// 官方 `defaultBox` 的一份副本，只把"按钮条"清零。
//
// `BoxLayerWidget::setStyle()` 存的是**指针**（box_layer_widget.cpp），所以
// 这个对象必须是静态存储期 —— 挂一个栈上的临时量，弹窗一显示就读到悬空
// 内存。函数内 static 的初始化发生在第一次调用时，那时样式早就初始化完了。
//
// 只动 `buttonHeight` / `buttonPadding` 两项，`bg` / `margin` / `title`
// 全部沿用官方 `defaultBox`，保证观感和软件里其它弹窗一致。
const style::Box &CompactBoxStyle() {
	static const style::Box result = [] {
		auto copy = st::defaultBox;
		copy.buttonHeight = 0;
		copy.buttonPadding = QMargins(0, 0, 0, 0);
		return copy;
	}();
	return result;
}

class Shell::Footer final : public Ui::RpWidget {
public:
	explicit Footer(QWidget *parent)
	: RpWidget(parent)
	, _cancel(this, QString(), BoxDesign::CancelWidth, ButtonKind::Secondary)
	, _confirm(this, QString(), BoxDesign::ConfirmWidth, ButtonKind::Primary) {
		_cancel->show();
		_confirm->show();

		// 高度钉死。底栏只在 `GenericBox::prepare()` 里被 `resizeToWidth`
		// 过一次，之后没有任何地方再管它的尺寸 —— 一旦被外部策略拉伸，
		// `resizeGetHeight` 的返回值就不作数了，表现为按钮下方多出一大块
		// 空白（2026-11-28 截图：分隔线在 827、按钮 846~883、弹窗底边 975，
		// 也就是底栏占了 ~150px 而它只该占 76px）。钉死之后无论谁 resize，
		// 高度都是 76，`paintEvent` 里按 `height()` 算的提示文字位置也稳。
		setFixedHeight(BoxDesign::ButtonHeight + 2 * kFooterBlank);

		// 再自己保证"贴住父控件底边"。
		//
		// `GenericBox` 那边是靠 `rpl::combine(heightValue(), ...)` 里的
		// `outer` 来定位的（generic_box.cpp:51-58），如果那个 `outer` 是
		// 旧值，底栏就会停在半空 —— 正是截图里的样子。这里在父控件每次
		// resize 后补一次，并**延到下一轮事件循环**执行，保证排在 box 自己
		// 的 `move()` 之后，不会被它用旧 outer 覆盖回去。
		if (const auto p = parentWidget()) {
			p->installEventFilter(this);
		}
	}

	[[nodiscard]] not_null<Button*> cancel() const {
		return _cancel.data();
	}
	[[nodiscard]] not_null<Button*> confirm() const {
		return _confirm.data();
	}

	void setHint(const QString &text) {
		if (_hint == text) {
			return;
		}
		_hint = text;
		update();
	}

protected:
	bool eventFilter(QObject *watched, QEvent *e) override {
		if (e->type() == QEvent::Resize && watched == parentWidget()) {
			crl::on_main(this, [=] { pinToBottom(); });
		}
		return RpWidget::eventFilter(watched, e);
	}

	int resizeGetHeight(int newWidth) override {
		const auto side = BoxDesign::FooterSide;
		// 按钮在底栏里垂直居中，上下留白 = (Height - ButtonHeight) / 2。
		// 用户截图里「按钮压到卡片底边」说明实际下留白不足 —— 把底栏
		// 高度抬到 `ButtonHeight + 2 * kFooterBlank`，两边的留白都是
		// `kFooterBlank` 的整数倍，不会再出现算剩 1~2px 的边角情况。
		const auto height = BoxDesign::ButtonHeight + 2 * kFooterBlank;
		const auto top = kFooterBlank;
		_confirm->moveToLeft(
			std::max(newWidth - side - _confirm->width(), 0),
			top);
		_cancel->moveToLeft(
			std::max(newWidth - side - _confirm->width()
				- BoxDesign::ButtonGap - _cancel->width(), 0),
			top);
		return height;
	}

	void paintEvent(QPaintEvent *e) override {
		Q_UNUSED(e);
		// 兜底贴底（2026-11-28）。
		//
		// 布局收敛前 `move()` 可能拿到的是旧的 `outer`，底栏就停在离弹窗
		// 底边十几像素的地方 —— 截图里「底栏底 828 / 弹窗底 900」那 72px
		// 里有一截就是这么来的。绘制这一刻所有尺寸都已确定，顺手校正一次；
		// 只在真的偏了才 `move()`，不会触发新的重绘。
		stickToBottom();

		// 一次性几何探针（2026-11-28）：四个数放一起才能分清空白来自哪。
		//   layerH - parentH  ⇒ `BoxLayerWidget` 预留的按钮条（应为 0，
		//                       非 0 说明 `DropUnusedButtonStrip` 没生效）
		//   parentH - y - h   ⇒ 底栏自己没贴底（应为 0）
		// 用**成员**而不是 `static`：`static` 是整个类共享一个，开第二个
		// 弹窗时就不会再记了，正好漏掉"只有某些弹窗有问题"的情况。
		if (!_paintLogged) {
			_paintLogged = true;
			const auto parent = parentWidget();
			const auto layer = parent ? parent->parentWidget() : nullptr;
			LOG(("FF footer: y=%1 h=%2 parentH=%3 layerH=%4 winH=%5"
				).arg(y()
				).arg(height()
				).arg(parent ? parent->height() : -1
				).arg(layer ? layer->height() : -1
				).arg(window() ? window()->height() : -1));
		}
		auto p = Painter(this);
		p.setRenderHint(QPainter::Antialiasing);
		p.fillRect(rect(), Hex(BoxDesign::BgHex));
		// 顶部那条 1px 分隔线。
		p.fillRect(
			QRect(0, 0, width(), 1),
			Hex(BoxDesign::DividerHex));

		if (!_hint.isEmpty()) {
			DrawText(
				p,
				_hint,
				Regular(BoxDesign::SubtitleFontSize),
				Hex(BoxDesign::MutedHex),
				QRect(
					BoxDesign::FooterSide,
					0,
					std::max(_cancel->x() - BoxDesign::FooterSide - 20, 10),
					// 用**实际**高度而不是标称的 `FooterHeight`：
					// 底栏高度由 `resizeGetHeight` 按 `kFooterBlank` 算出来，
					// 标称值只用于设计稿对照，写死会让提示文字偏上。
					height()));
		}
	}

private:
	// 只做"贴底"这一半，不碰宽度。
	//
	// 拆出来是给 `paintEvent` 兜底用的：在绘制里 `resizeToWidth()` 会连带
	// 触发一整轮布局（`resizeGetHeight` → 子控件重排），那是在绘制栈里做
	// 布局，容易把 `GenericBox` 的高度订阅搅成死循环。`move()` 没有这个
	// 问题。
	void stickToBottom() {
		const auto p = parentWidget();
		if (!p) {
			return;
		}
		const auto target = std::max(p->height() - height(), 0);
		if (y() != target) {
			if (_pinLogs < 3) {
				++_pinLogs;
				LOG(("FF footer pin: y %1 -> %2, h=%3 parentH=%4"
					).arg(y()
					).arg(target
					).arg(height()
					).arg(p->height()));
			}
			move(0, target);
		}
	}

	// 把底栏贴到父控件（= 弹窗）底边，并跟上它的宽度。
	// 见构造里 `installEventFilter` 的说明。
	void pinToBottom() {
		const auto p = parentWidget();
		if (!p) {
			return;
		}
		// **宽度也要跟**：`GenericBox::prepare()` 只 `resizeToWidth()` 一次
		// （generic_box.cpp:26），之后弹窗被窗口挤窄也没人管底栏 —— 底栏
		// 停在旧宽度上，右侧就留一条没画背景的空白，顶部那条 1px 分隔线
		// 也画不到头。`resizeGetHeight` 里按钮是按 `newWidth` 摆的，所以
		// 重设宽度会顺带把按钮位置也纠正过来。
		// 判 `> 0`：布局早期父控件宽度可能还是 0，跟着缩成 0 宽会让按钮
		// 全叠在左边，再被下一次 resize 撑回来 —— 一帧闪烁，没必要。
		const auto parentWidth = p->width();
		if (parentWidth > 0 && width() != parentWidth) {
			resizeToWidth(parentWidth);
		}
		stickToBottom();
	}

	QString _hint;
	object_ptr<Button> _cancel;
	object_ptr<Button> _confirm;
	int _pinLogs = 0;
	bool _paintLogged = false;

};

Shell::Footer *Shell::SetupFooter(not_null<Ui::GenericBox*> box) {
	// 必须在**弹窗 init 函数体里**调用（`CreateTaskBox` / `CreateSendBox`
	// 都是这么做的）。
	//
	// `GenericBox::prepare()` 的顺序是：先 `_init(this)` 跑 init 函数体，
	// **之后**才去读 `_pinnedToBottomContent` 并做
	// `resizeToWidth` / `setInnerBottomSkip` / `move()` 订阅
	// （generic_box.cpp:16-58）。所以 init 里挂底栏是有效的。
	//
	// 反过来，init 跑完之后再调就真的无效了 —— 那时 prepare 已经走完，
	// `doSetPinnedToBottomContent()` 只存指针，不会补做任何布局。
	return box->setPinnedToBottomContent(
		object_ptr<Footer>(box)).get();
}

not_null<Ui::RpWidget*> Shell::PrepareFooter(not_null<Ui::GenericBox*> box) {
	return SetupFooter(box);
}

void Shell::DropUnusedButtonStrip(not_null<Ui::GenericBox*> box) {
	box->setStyle(CompactBoxStyle());
}

// 标题栏：标题 + 副标题 + 关闭钮 + 底部 1px 分隔线。
//
// 单独成一个控件、由 `setPinnedToTopContent` 钉在弹窗顶部，**不进
// ScrollArea** —— 否则内容一长，标题和关闭钮就被滚出可视区（2026-11-28
// 反馈「弹窗头部要固定，滚动时不能动」）。
//
// 钉住的机制：`GenericBox::prepare()` 把它的高度喂给 `setInnerTopSkip`，
// ScrollArea 的 viewport 从它下面开始 —— 两者不重叠，所以不需要抬 z 序。
// 但也因此它**必须不透明**：一旦透出底色，滚动的内容会从标题后面穿过去。
class Shell::Header final : public Ui::RpWidget {
public:
	explicit Header(QWidget *parent)
	: RpWidget(parent)
	, _close(this, QString(), BoxDesign::CloseSize, ButtonKind::Invisible) {
		_close->show();
		_close->activated = [=] {
			if (_onClose) {
				_onClose();
			}
		};
		// 高度钉死。和底栏同一个坑：`GenericBox::prepare()` 只对它做**一次**
		// `resizeToWidth`（generic_box.cpp:23），之后没有任何地方再管尺寸。
		setFixedHeight(BoxDesign::HeaderHeight);

		// 宽度跟上弹窗。见 `syncWidth`。
		if (const auto p = parentWidget()) {
			p->installEventFilter(this);
		}
	}

	void setCaption(const QString &title, const QString &subtitle) {
		if (_title == title && _subtitle == subtitle) {
			return;
		}
		_title = title;
		_subtitle = subtitle;
		update();
	}

	void setCloseCallback(Fn<void()> callback) {
		_onClose = std::move(callback);
	}

protected:
	bool eventFilter(QObject *watched, QEvent *e) override {
		if (e->type() == QEvent::Resize && watched == parentWidget()) {
			crl::on_main(this, [=] { syncWidth(); });
		}
		return RpWidget::eventFilter(watched, e);
	}

	int resizeGetHeight(int newWidth) override {
		// 关闭钮和**标题矩形**垂直居中对齐 —— 标题栏里有两行（标题 +
		// 副标题），按整个标题栏居中会让 × 落在两行之间。
		_close->moveToLeft(
			std::max(newWidth - BoxDesign::HeaderSide - BoxDesign::CloseSize, 0),
			BoxDesign::HeaderTop + std::max(
				(BoxDesign::TitleFontSize + 10 - BoxDesign::CloseSize) / 2,
				0));
		return BoxDesign::HeaderHeight;
	}

	void paintEvent(QPaintEvent *e) override {
		Q_UNUSED(e);
		auto p = Painter(this);
		p.setRenderHint(QPainter::Antialiasing);
		// 不透明底：内容从下面滚过去时不能透出来。
		p.fillRect(rect(), Hex(BoxDesign::BgHex));

		const auto titleRect = QRect(
			BoxDesign::HeaderSide,
			BoxDesign::HeaderTop,
			std::max(width() - 2 * BoxDesign::HeaderSide
				- BoxDesign::CloseSize - 20, 10),
			BoxDesign::TitleFontSize + 10);
		DrawText(
			p,
			_title,
			Semibold(BoxDesign::TitleFontSize),
			Hex(BoxDesign::TitleHex),
			titleRect);

		if (!_subtitle.isEmpty()) {
			DrawText(
				p,
				_subtitle,
				Regular(BoxDesign::SubtitleFontSize),
				Hex(BoxDesign::MutedHex),
				QRect(
					BoxDesign::HeaderSide,
					BoxDesign::HeaderTop + BoxDesign::TitleFontSize + 10
						+ BoxDesign::TitleGap,
					titleRect.width(),
					BoxDesign::SubtitleFontSize + 10));
		}

		// 关闭钮：30x30 浅底 + ×。视觉在这里画 —— `_close` 只提供可点区域
		// 和 hover 状态（`ButtonKind::Invisible` 自己不画）。
		const auto closeRect = QRect(
			_close->x(),
			_close->y(),
			BoxDesign::CloseSize,
			BoxDesign::CloseSize);
		p.setPen(Qt::NoPen);
		p.setBrush(Hex(BoxDesign::CloseBgHex));
		p.drawRoundedRect(
			QRectF(closeRect),
			BoxDesign::CloseRadius,
			BoxDesign::CloseRadius);
		auto pen = QPen(Hex(BoxDesign::LabelHex));
		pen.setWidthF(1.4);
		pen.setCapStyle(Qt::RoundCap);
		p.setPen(pen);
		const auto center = closeRect.center();
		const auto shift = 4.0;
		p.drawLine(
			QPointF(center.x() - shift, center.y() - shift),
			QPointF(center.x() + shift, center.y() + shift));
		p.drawLine(
			QPointF(center.x() - shift, center.y() + shift),
			QPointF(center.x() + shift, center.y() - shift));

		// 标题栏下的分隔线。用 `height()` 而不是 `HeaderHeight`：高度已经
		// 钉死，两者等价，但用实际值不会因为将来改常量而画错位置。
		p.fillRect(
			QRect(0, height() - 1, width(), 1),
			Hex(BoxDesign::DividerHex));
	}

private:
	// 宽度跟上弹窗。`GenericBox::prepare()` 只 `resizeToWidth` 一次
	// （generic_box.cpp:23），之后弹窗被窗口挤窄就没人管 —— 头部停在旧
	// 宽度上，右侧留一条没画背景的空白，滚过去的内容会从那里透出来。
	//
	// 判 `> 0`：布局早期父控件宽度可能还是 0，跟着缩成 0 宽会让标题和 ×
	// 全挤到左边，再被下一次 resize 撑回来 —— 一帧闪烁，没必要。
	void syncWidth() {
		const auto p = parentWidget();
		if (!p) {
			return;
		}
		const auto parentWidth = p->width();
		if (parentWidth > 0 && width() != parentWidth) {
			resizeToWidth(parentWidth);
		}
	}

	QString _title;
	QString _subtitle;
	object_ptr<Button> _close;
	Fn<void()> _onClose;
};

Shell::Header *Shell::SetupHeader(not_null<Ui::GenericBox*> box) {
	// 和 `SetupFooter` 同样的时序要求：必须在 `Box(...)` 的 init 函数体里、
	// `Shell` 构造之前调用。
	return box->setPinnedToTopContent(
		object_ptr<Header>(box)).get();
}

not_null<Ui::RpWidget*> Shell::PrepareHeader(not_null<Ui::GenericBox*> box) {
	return SetupHeader(box);
}

Shell::Shell(
	not_null<Ui::GenericBox*> box,
	not_null<Ui::RpWidget*> header,
	not_null<Ui::RpWidget*> footer)
: RpWidget(box)
, _left(this)
, _right(this) {
	_left->setParent(this);
	_left->show();
	_right->setParent(this);
	_right->show();

	// 设计稿是固定 1160 宽。`GenericBox` 外面那层 `VerticalLayout` 对非
	// justify 行走 `resizeToNaturalWidth()`，不声明自然宽度就会被压到
	// `widthNoMargins()`（首次布局时是 0），两栏的 `moveToLeft` 把右栏
	// 推到窗口外，`GenericBox` 监听 `heightValue()` 反复 `updateDimensions()`
	// —— 布局来回振荡，进程直接卡死（2026-11-26 实测）。
	setNaturalWidth(BoxDesign::Width);

	// 标题栏和底栏都由调用方在 `setDelegate()` 之前挂好（见
	// `SetupHeader` / `SetupFooter` 的注释），这里只接上文字与回调。
	_header = static_cast<Header*>(header.get());
	_footer = static_cast<Footer*>(footer.get());
	_footer->cancel()->setText(Lang::Cancel());
	_footer->confirm()->setText(Lang::Confirm());
	_footer->cancel()->activated = [=] {
		if (_onCancel) {
			_onCancel();
		}
	};
	_footer->confirm()->activated = [=] {
		if (_onConfirm) {
			_onConfirm();
		}
	};

	// 关闭钮的视觉（浅灰底 + ×）由 `Header::paintEvent` 画，`Button` 只提供
	// hover/press 状态和可点区域。这里转发的是 `_onCancel` 的**当前值** ——
	// 回调体在点击时才读，所以 `setCancelCallback` 晚于这里调用也没问题。
	_header->setCloseCallback([=] {
		if (_onCancel) {
			_onCancel();
		}
	});
}

void Shell::setCaption(const QString &title, const QString &subtitle) {
	_title = title;
	_subtitle = subtitle;
	if (_header) {
		_header->setCaption(title, subtitle);
	}
}

const QString &Shell::title() const {
	return _title;
}

const QString &Shell::subtitle() const {
	return _subtitle;
}

void Shell::setFooterHint(const QString &text) {
	_hint = text;
	if (_footer) {
		_footer->setHint(text);
	}
	update();
}

void Shell::setConfirmText(const QString &text) {
	if (_footer) {
		_footer->confirm()->setText(text);
	}
}

void Shell::setCancelText(const QString &text) {
	if (_footer) {
		_footer->cancel()->setText(text);
	}
}

void Shell::setConfirmCallback(Fn<void()> callback) {
	_onConfirm = std::move(callback);
}

void Shell::setCancelCallback(Fn<void()> callback) {
	_onCancel = std::move(callback);
}

void Shell::setFocusTarget(not_null<Ui::InputField*> field) {
	_focusTarget = field;
}

void Shell::focusFirst() const {
	if (_focusTarget) {
		_focusTarget->setFocus();
	}
}

not_null<Ui::VerticalLayout*> Shell::left() const {
	return _left.data();
}

not_null<Ui::VerticalLayout*> Shell::right() const {
	return _right.data();
}

not_null<GroupCard*> Shell::addGroup(
		not_null<Ui::VerticalLayout*> column,
		const QString &title) {
	return column->add(
		object_ptr<GroupCard>(column, title),
		style::margins(0, 0, 0, BoxDesign::GroupGap),
		style::al_top);
}

int Shell::resizeGetHeight(int newWidth) {
	// 必须用**真实**宽度，不能用 `BoxDesign::Width` 常量。
	//
	// 这层控件跑在 `GenericBox` 的 `ScrollArea` 里，viewport 宽度 = 弹窗宽
	// 减去滚动条/边框，比 1160 小。按常量算栏宽会让两栏加起来超出可用宽度，
	// 内容压到框外；而一旦内容溢出又会出现滚动条、viewport 再变窄、再算一遍
	// —— 宽度来回振荡，`GenericBox` 那边监听 `heightValue()` 反复
	// `updateDimensions()`，整个进程就卡死在这里（2026-11-26 实测）。
	const auto width = (newWidth > 0) ? newWidth : BoxDesign::Width;
	const auto side = BoxDesign::BodySide;
	const auto gap = BoxDesign::ColumnGap;
	// 两栏平分剩余宽度（设计稿 1160 下正好是 524）。
	const auto column = std::max((width - 2 * side - gap) / 2, 120);

	_left->resizeToWidth(column);
	_right->resizeToWidth(column);

	// 标题栏已经**钉在弹窗顶部**（`setPinnedToTopContent`），不在这个控件
	// 里 —— 所以两栏从 y=0 开始排，高度也不含标题栏。
	_left->moveToLeft(side, BoxDesign::BodyTop);
	_right->moveToLeft(side + column + gap, BoxDesign::BodyTop);

	// 高度 = 两栏内容 + 上下留白。**不含**标题栏和底栏 —— 它们分别在
	// `setPinnedToTopContent` / `setPinnedToBottomContent` 那边算
	// （`BoxContent::setInnerTopSkip` / `setInnerBottomSkip`）。
	return BoxDesign::BodyTop
		+ std::max(_left->height(), _right->height())
		+ BoxDesign::BodyBottom;
}

void Shell::refreshBodyWidths() {
	// 内容全部填完之后立刻重排一次：`resizeToWidth` 是同步的
	// （`RpWidget::resizeToWidth` 里 `resizeGetHeight` 一返回就 `resize()`），
	// 所以这里调完 `_left->height()` 就是最终值，随后的 `updateDimensions()`
	// 一次就能把弹窗高度定下来，不用等 Qt 的 LayoutRequest / resize 事件。
	//
	// 不这么做的话：`box->addRow()` 时 init 还没跑完，`Shell` 的宽度可能还是
	// 0（`resizeGetHeight(0)` 会退回 `BoxDesign::Width` 算栏宽），两栏内容
	// 全在错误宽度上量过一遍高度；等真正的 resize 事件到达前，弹窗高度就是
	// 错的 —— 表现为首帧错位、底栏/内容重叠。
	resizeToWidth(width() > 0 ? width() : BoxDesign::Width, true);
}

void Shell::paintEvent(QPaintEvent *e) {
	Q_UNUSED(e);
	auto p = Painter(this);
	p.setRenderHint(QPainter::Antialiasing);
	// 只铺页面底。标题 / 副标题 / 关闭钮 / 分隔线全在 `Header` 里 ——
	// 那个控件钉在弹窗顶部，不跟着这里滚。
	p.fillRect(rect(), Hex(BoxDesign::BgHex));
}

} // namespace Ff::Design
