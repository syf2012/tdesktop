/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/object_ptr.h"
#include "ff/ff_ui.h"
#include "ui/rp_widget.h"

#include <QtCore/QString>
#include <QtGui/QColor>

#include <memory>
#include <vector>




namespace style {
struct FlatLabel;
struct InputField;
struct TextStyle;
} // namespace style

namespace Ui {
class InputField;
class VerticalLayout;
class GenericBox;
class RpWidget;
} // namespace Ui

class Painter;
class QEnterEvent;

namespace Ff::Design {

class Button;
class CheckRow;
class CheckLine;
class RadioRow;

// 设计稿只用到三档字重：Regular / Bold；字号 11/12/13/14/19。
// 设一个上限免得把任意字号都缓存一遍。
inline constexpr auto kMaxCachedSize = 24;

// 标签行高 / 提示块内边距（只有 design_ui 内部和 Field 用）。
inline constexpr auto kLabelHeight = 17;
inline constexpr auto kNotePaddingH = 12;
inline constexpr auto kNotePaddingV = 10;
inline constexpr auto kNoteRadius = 8;

// 设计稿的字体。`style::font` 只支持整数像素 —— 所以 12.5 取 12、13.5 取 13。
[[nodiscard]] const style::TextStyle &Regular(int size);
[[nodiscard]] const style::TextStyle &Bold(int size);
// 设计稿里"Bold"实际是 600 字重，tdesktop 的 semibold 正好对应。
[[nodiscard]] const style::TextStyle &Semibold(int size);

[[nodiscard]] QColor Hex(int hex);

// 文本排版，垂直居中，超宽省略。`lines` > 1 时按行数截断。
// 传 `Painter&` 而不是 `QPainter&`：`Ui::Text::String::drawElided` 只收
// `Painter`，而 `Painter` 只能从 `QPaintDevice*` 构造 —— 在已有 `QPainter`
// 的作用域里再造一个绑定同 device 的 painter 是未定义行为（实测闪退）。
void DrawText(
	Painter &painter,
	const QString &text,
	const style::TextStyle &st,
	const QColor &color,
	const QRect &rect,
	Qt::Alignment align = Qt::AlignLeft | Qt::AlignVCenter,
	int lines = 1);

// 用设计稿的排版引擎量宽度（不用 QFontMetrics 估）。
[[nodiscard]] int TextWidth(const QString &text, const style::TextStyle &st);

// ------------------------------------------------------------
//  输入框
// ------------------------------------------------------------

// 40px 白底圆角输入框。内部是原生 `Ui::InputField`（保留 IME / 选中 /
// 右键菜单），外面画 40px 的整框描边 —— 原生只画一条底边线。
//
// 用法：
//     auto field = Design::TextField(parent, placeholder, value);
//     field->input()->getLastText();
class TextField final : public Ui::RpWidget {
public:
	TextField(
		QWidget *parent,
		rpl::producer<QString> placeholder,
		const QString &value = QString());

	[[nodiscard]] not_null<Ui::InputField*> input() const {
		return _input;
	}

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	object_ptr<Ui::InputField> _input;
	bool _focused = false;

};

// ------------------------------------------------------------
//  按钮
// ------------------------------------------------------------

enum class ButtonKind {
	Primary,   // #2563eb 实心，白字（确认）
	Secondary, // 白底 + #dce2ea 描边（取消）
	Tint,      // #eff5ff 浅底，蓝字（旧「选择文件夹」那种药丸按钮）
	// 纯文字、无底色无边框，强调色，只有文字可点。
	//
	// 「选择文件」「浏览文件夹」这类**次要动作**用它：和 `Field::setAction`
	// 画出来的「说明」链接同一套观感（`Regular(LabelFontSize)` + 强调色），
	// 放在输入框右侧，不再是一个抢眼的药丸按钮。
	Link,
	// 只提供可点区域 / hover / press 状态，**自己不画**。
	//
	// 弹窗右上角的关闭钮就是这种：它的浅灰圆角底和 × 由 `Shell::Header`
	// 统一画（要跟标题对齐，放在子控件里画就得再同步一遍坐标）。子控件
	// 盖在父控件上面，所以这里必须真的不画 —— 画一层白底就把父控件的底色
	// 整个遮住了（第一版就是这么错的）。
	Invisible,
};

class Button final : public Ui::RpWidget {
public:
	Button(
		QWidget *parent,
		const QString &text,
		int width,
		ButtonKind kind);

	Fn<void()> activated;

	void setText(const QString &text);

	// 按文案算一个合适的宽度（左右各留 16px）。
	[[nodiscard]] static int NaturalWidth(
		const QString &text,
		ButtonKind kind);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void enterEventHook(QEnterEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	QString _text;
	const int _fixedWidth;
	const ButtonKind _kind;
	bool _hovered = false;
	bool _pressed = false;

};

// 输入框 + 右侧浅色按钮（设计稿「保存到」那一行）。
class FieldWithButton final : public Ui::RpWidget {
public:
	FieldWithButton(
		QWidget *parent,
		rpl::producer<QString> placeholder,
		const QString &value,
		const QString &buttonText);

	[[nodiscard]] not_null<Ui::InputField*> input() const;
	[[nodiscard]] not_null<Ui::RpWidget*> button() const;

	// 按钮点击。写在这里而不是构造参数：回调要拿到自己的 input()。
	void setButtonCallback(Fn<void(not_null<Ui::InputField*>)> callback);

protected:
	int resizeGetHeight(int newWidth) override;

private:
	object_ptr<TextField> _field;
	Button *_button = nullptr;

};

// ------------------------------------------------------------
//  下拉
// ------------------------------------------------------------

// 设计稿的紧凑下拉框：40px 白底圆角 + 右侧 chevron，框里只有当前值。
class Dropdown final : public Ui::RpWidget {
public:
	Dropdown(
		QWidget *parent,
		const QString &placeholder,
		int width = 0); // 0 = 撑满父宽

	void setValue(const QString &value);
	void setFixedWidth(int width);
	[[nodiscard]] const QString &value() const {
		return _value;
	}

	// 有选项时按序号取值（比较模式 / 单位这类三档下拉用）。
	void setIndex(int index);
	[[nodiscard]] int index() const {
		return _index;
	}

	// 接上选项列表：点开自动弹菜单，选中写回 `value()`、记下标并触发
	// `changed`。比较模式 / 单位这类"少数几档"的下拉全靠它，省掉每个
	// 调用点各写一遍 PopupMenu 的重复。
	void setOptions(std::vector<QString> options, int initialIndex = 0);
	Fn<void(int index)> changed;

	Fn<void()> activated;

	// 自绘控件的禁用必须自己实现，**不能**靠 Qt 原生 `setEnabled(false)`：
	// 原生禁用的副作用是彻底不派发鼠标事件（连 hover 都没有），而
	// `GroupCard::setEnabled` 会遍历子控件挨个调用 —— Dropdown 一旦被
	// 原生禁用就再也弹不出菜单，"下拉框不能下拉"就是这么来的
	// （2026-11-16）。这里只置灰 + 吞掉点击，hover 正常。
	//
	// 注意这是一个**新名字**，故意不叫 setEnabled 的重载 —— 见上面的
	// 理由，`GroupCard` 里必须对 Dropdown 走这一条，走不到下面的原生。
	void setDropdownEnabled(bool enabled);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void enterEventHook(QEnterEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	void showOptions();

	const QString _placeholder;
	QString _value;
	std::vector<QString> _options;
	int _fixedWidth = 0;
	int _index = 0;
	bool _hovered = false;
	bool _enabled = true;

};

// ------------------------------------------------------------
//  勾选 / 单选
// ------------------------------------------------------------

// 一排复选框（16px 方框，r=3）。放不下自动换行 —— 按自然宽度排，不平分：
// 平分时 5 个分辨率档位挤在 500px 里每人 100px，"1080p" 会被截成 "10."。
class CheckRow final : public Ui::RpWidget {
public:
	CheckRow(
		QWidget *parent,
		std::vector<std::pair<QString, QString>> items,
		bool checkedByDefault,
		int gap = BoxDesign::RowGapNarrow);

	[[nodiscard]] std::vector<QString> checkedKeys() const;
	void setCheckedKeys(const std::vector<QString> &keys);

	// 禁用：变 40% 透明、不吃点击、不显示手型光标。
	// 用在"方向为不限时分辨率档位无效"这类条件依赖上 —— 直接隐藏控件会让
	// 用户在改回方向后找不到它，置灰能一眼看出"这个我本来就能改，只是现在
	// 不生效"。
	void setEnabled(bool enabled);

	Fn<void(const QString &key, bool checked)> changed;

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	struct Item {
		QString key;
		QString text;
		bool checked = false;
		int natural = 0;
		QRect rect;
	};
	std::vector<Item> _items;
	const int _gap = 0;
	int _hovered = -1;
	bool _enabled = true;

	void toggle(int index);

};

// 单个复选框（设计稿「改写正文后重发」那一行）。
class CheckLine final : public Ui::RpWidget {
public:
	CheckLine(
		QWidget *parent,
		const QString &text,
		bool checked = false,
		const QString &note = QString());

	[[nodiscard]] bool checked() const {
		return _checked;
	}
	void setChecked(bool checked);

	// 补充说明（设计稿里挂在勾选行下面的小段文字）。空 = 不显示。
	void setNote(const QString &note);

	Fn<void(bool checked)> changed;

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;

private:
	const QString _text;
	QString _note;
	int _lineHeight = 0;
	int _noteHeight = 0;
	bool _checked = false;

};

// 一排单选按钮（16px 圆圈，互斥）。和 CheckRow 并列：方向是"三选一"。
class RadioRow final : public Ui::RpWidget {
public:
	RadioRow(
		QWidget *parent,
		std::vector<std::pair<int, QString>> items,
		int initialValue,
		int gap = BoxDesign::RadioGap);

	[[nodiscard]] int current() const {
		return _current;
	}
	void setCurrent(int value);

	// 同 `CheckRow::setEnabled`。
	void setEnabled(bool enabled);

	// 用户切换选项时回调（参数是新的 `value`，不是下标）。
	// `setCurrent()` 不触发 —— 那是程序在回填编辑态。
	Fn<void(int value)> changed;

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	struct Item {
		int value = 0;
		QString text;
		int natural = 0;
		QRect rect;
	};
	std::vector<Item> _items;
	int _current = 0;
	int _hovered = -1;
	bool _enabled = true;

	void select(int index);

};

// ------------------------------------------------------------
//  分组卡片 / 弹窗外壳
// ------------------------------------------------------------

// 纯文字行。设计稿里有三种用途，字号 / 颜色不同，靠 `HintKind` 区分：
//   Label — 字段标签（12px `#64748b`），输入框上面那一行
//   Hint  — 格式说明（11px `#94a3b8`），"格式：2026-01-31 或 ..."
//   Text  — 正文说明（12px `#5b6b85`），放在提示块外的一段话
class Hint final : public Ui::RpWidget {
public:
	enum class Kind {
		Label,
		Hint,
		Text,
	};

	Hint(QWidget *parent, const QString &text, Kind kind);

	void setText(const QString &text);
	[[nodiscard]] int lines() const {
		return _lines;
	}

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	QString _text;
	const Kind _kind;
	int _width = 0;
	int _height = 0;
	int _lines = 1;

};

// 提示块（`#eef4ff` 底、`#5b6b85` 字、12px、圆角 8、内边距 12/10）。
// 设计稿「转发目标与替换」里那两段说明就是这个样式。
class NoteBox final : public Ui::RpWidget {
public:
	explicit NoteBox(QWidget *parent, const QString &text = QString());

	void setText(const QString &text);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	QString _text;
	int _textHeight = 0;

};

// 一个完整字段：上面 12.5px 标签，下面 40px 控件。
//
// 设计稿里每个输入都是"标签 + 控件"两块，标签不参与控件绘制 —— 所以
// 这里统一套一层，body() 里放 TextField / Dropdown / 任意 RpWidget。
// `inline` 是「文件名规则 ... 说明」那种标签右挂链接的排法。
class Field final : public Ui::RpWidget {
public:
	Field(
		QWidget *parent,
		const QString &label,
		object_ptr<Ui::RpWidget> content,
		bool inlineLabel = false);

	[[nodiscard]] not_null<Ui::RpWidget*> content() const;
	// 字段里装的是**带输入框**的控件时返回它的输入框，否则 null。
	//
	// 认全四种：`TextField` / `FieldWithButton` / `FieldWithUnit` /
	// 裸 `Ui::InputField`。装 `Dropdown` 这类无输入框的控件时返回 null，
	// 调用方必须自己保证不空解引用。
	//
	// 2026-11-28：原先只认 `TextField` 和裸 `Ui::InputField`，
	// `FieldWithButton` 一律返回 null —— 批量发送弹窗的 `textFile` /
	// `directory` / `captionFile` 因此全是空指针，直到第一次解引用才崩。
	//
	// 现在枚举之后还有一层"遍历后代 + `dynamic_cast<Ui::InputField*>`"的
	// 兜底，所以再加新包装类型也不会漏。枚举留着是为了**明确意图**和避免
	// "装了两个输入框时抓错一个"，兜底只负责不让它变成空指针。
	// （不能用 `findChild<Ui::InputField*>()`：`InputField` 没有 `Q_OBJECT`。）
	[[nodiscard]] Ui::InputField *input() const;
	// 标签右侧的动作链接（设计稿只有「说明」用）。传空文案 = 不显示。
	void setAction(const QString &text, Fn<void()> callback);
	void setLabel(const QString &label);
	[[nodiscard]] const QString &label() const {
		return _label;
	}

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void leaveEventHook(QEvent *e) override;

private:
	QString _label;
	object_ptr<Ui::RpWidget> _content;
	Ui::InputField *_input = nullptr;
	bool _inlineLabel = false;
	QString _action;
	Fn<void()> _actionCallback;
	QRect _actionRect;
	bool _actionHovered = false;

};

// 一行里横排若干控件，宽度按 `weights` 分配。
//
// 为什么需要它：`Ui::RpWidget` 不接受 layout，而设计稿里"两个字段并排"
// （开始/结束时间、前缀/后缀、搜索词/替换词）出现了六次。用 `Ui::RpWidget`
// 手写六遍 `resizeGetHeight` 只会把同一段代码抄六次。
//
// 用法：`row->addField(label, widget)` 或 `row->add(widget, weight)`。
class Row final : public Ui::RpWidget {
public:
	explicit Row(QWidget *parent);

	// 追加一个控件，占 `weight` 份宽。
	not_null<Ui::RpWidget*> add(
		object_ptr<Ui::RpWidget> widget,
		int weight = 1);

	// 追加一个"标签 + 控件"的字段，占 `weight` 份宽。
	not_null<Field*> addField(
		const QString &label,
		object_ptr<Ui::RpWidget> content,
		int weight = 1,
		bool inlineLabel = false);

	// 控件之间是否留 `FieldWithUnit` 那种 8px 间隙（默认留 12）。
	void setGap(int gap);

protected:
	int resizeGetHeight(int newWidth) override;

private:
	struct Item {
		Ui::RpWidget *widget = nullptr;
		int weight = 1;
	};
	std::vector<Item> _items;
	int _gap = 12;

};

// 40px 输入框 + 右侧单位，同一个圆角框里并排
// （设计稿「文件大小」`[比较模式 132][数值 flex][单位 92]` 那一行）。
//
// 单位本身**不是**下拉：设计稿里它右侧有 chevron，但筛选只有 KB/MB/GB
// 三档且不允许自定义。所以这里只画一个带 chevron 的"看起来像下拉"的块，
// 点击由上层弹菜单 —— 这样宿主（`MeasureHost` / `IntervalRow`）能把
// 每档的引擎字面量（"MB" / "秒"）和显示文案分开给。
class FieldWithUnit final : public Ui::RpWidget {
public:
	FieldWithUnit(
		QWidget *parent,
		rpl::producer<QString> placeholder,
		const QString &value,
		std::vector<QString> units,
		int initialIndex = 0,
		int unitWidth = 92);

	[[nodiscard]] not_null<Ui::InputField*> input() const;
	[[nodiscard]] int unitIndex() const;
	void setUnitIndex(int index);
	// 单位块被点：上层弹自己的菜单，选中后调 `setUnitIndex`。
	Fn<void()> unitClicked;

	// 数值框左侧留出的宽度（给比较模式下拉用）。`FieldWithUnit` 自己不画
	// 这块，只把输入区让出来。
	void setLeadingSpace(int width);

protected:
	int resizeGetHeight(int newWidth) override;

protected:
	void paintEvent(QPaintEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;

private:
	object_ptr<TextField> _field;
	Dropdown *_unit = nullptr;
	int _leading = 0;
	bool _unitHovered = false;

};

// 一行数值筛选：[比较模式 132] [数值 flex] [单位 92]。
//
// 单独一个类而不是复用 `Row`：`Row` 按权重平分，而这里两端是固定宽、
// 中间撑满 —— 平分会把「不小于」折行、把「MB」拉宽。
class MeasureRow final : public Ui::RpWidget {
public:
	MeasureRow(
		QWidget *parent,
		std::vector<QString> operators,
		int initialOperator,
		rpl::producer<QString> placeholder,
		const QString &value,
		std::vector<QString> units,
		int initialUnit);

	[[nodiscard]] not_null<Ui::InputField*> input() const;
	[[nodiscard]] int operatorIndex() const;
	[[nodiscard]] int unitIndex() const;
	void setOperatorIndex(int index);
	void setUnitIndex(int index);

protected:
	int resizeGetHeight(int newWidth) override;

private:
	Dropdown *_op = nullptr;
	FieldWithUnit *_value = nullptr;
	int _opWidth = 132;

};

// 一行"每 [数值] 至 [数值] [单位] 执行一次"（设计稿「执行频率」）。
class IntervalRow final : public Ui::RpWidget {
public:
	IntervalRow(
		QWidget *parent,
		const QString &everyOne,
		const QString &valuePlaceholder,
		const QString &untilText,
		std::vector<QString> units,
		const QString &tail,
		int initialIndex = 0);

	[[nodiscard]] not_null<Ui::InputField*> from() const;
	[[nodiscard]] not_null<Ui::InputField*> to() const;
	[[nodiscard]] int unitIndex() const;

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	QString _everyOne;
	QString _untilText;
	QString _tail;
	object_ptr<TextField> _from;
	object_ptr<TextField> _to;
	Dropdown *_unit = nullptr;
	const int _unitWidth = 74;
	QRect _every;
	QRect _until;
	QRect _tailRect;

};

// 一张分组卡片：`#f8fafc` 圆角底 + 蓝色标题 + 内容区（左右 18px 内边距）。
class GroupCard final : public Ui::RpWidget {
public:
	GroupCard(QWidget *parent, const QString &title);

	// 内容区（往里 add 字段即可）。
	[[nodiscard]] not_null<Ui::VerticalLayout*> body() const {
		return _body;
	}

	// 整卡置灰：标题变浅、内容区 40% 透明、所有子控件禁用（不吃点击）。
	// 用在"文本表模式下排序与分组整块无效"这类情形 —— 隐藏会让用户在切回来
	// 之后找不到这一组设置。
	//
	// 只禁用**已经在 body 里**的子控件；之后再往里 add 的不管（现在没有
	// 这种用法，填完就定格了）。
	void setEnabled(bool enabled);

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	const QString _title;
	object_ptr<Ui::VerticalLayout> _body;
	int _titleHeight = 0;
	int _height = 0;
	bool _enabled = true;
	bool _updatingEnabled = false;

};

// 整块弹窗：标题栏 68 / 双栏内容 / 底栏 72（底栏固定在底部，不随内容滚动）。
//
// 为什么不用 `GenericBox::addRow` 那一套：`GenericBox` 会把内容塞进
// `ScrollArea`，行外还会套 `st::boxRowPadding`（左右 24px），标题栏高度也
// 不受设计稿控制。这里 `setNoContentMargin(true)` + 一个自绘根控件。
//
// **底栏走 `setPinnedToBottomContent`，不在 `Shell` 里**：它要是跟着内容进
// ScrollArea，内容一长按钮就被滚出屏幕（2026-11-26 截图：取消/确认被裁在
// 框外）。而且底栏参与 `resizeGetHeight` 会让"弹窗高度 ↔ 内容高度"互相
// 牵扯，也是卡死的成因之一。
//
// 注意 `setPinnedToBottomContent()` 的时机：`GenericBox::prepare()` 在
// `setDelegate()` 里跑（早于 `Box(...)` 的 init 函数体），而底栏的
// `resizeToWidth` / `setInnerBottomSkip` / `move()` 订阅**全在 prepare 里**，
// `doSetPinnedToBottomContent()` 只存指针不补布局。所以 `Shell` 构造函数里
// 挂底栏等于白挂 —— 底栏宽度停在 0、不参与命中测试，`initScroll` 之后它会被
// `BoxContent::raise()` 之外的层级关系盖住甚至看不见。结论：**必须由调用方在
// 构造 `Shell` 之前**就 `box->setPinnedToBottomContent(...)`（见
// `CreateTaskBox`），再把指针交给这里。
class Shell final : public Ui::RpWidget {
public:
	Shell(
		not_null<Ui::GenericBox*> box,
		not_null<Ui::RpWidget*> header,
		not_null<Ui::RpWidget*> footer);

	[[nodiscard]] not_null<Ui::VerticalLayout*> left() const;
	[[nodiscard]] not_null<Ui::VerticalLayout*> right() const;

	[[nodiscard]] not_null<GroupCard*> addGroup(
		not_null<Ui::VerticalLayout*> column,
		const QString &title);

	// **必须在构造 `Shell` 之前**调用（即 `Box(...)` 的 init 最开头）。
	// `GenericBox::prepare()` 才是给底栏做 `resizeToWidth` /
	// `setInnerBottomSkip` / `move()` 订阅的地方，而它由 `setDelegate()` 触发，
	// 早于 `Box(...)` 的 init 函数体；之后 `setPinnedToBottomContent()` 只存
	// 指针、不补布局 ⇒ 底栏宽度停在 0，等于没挂。见 `CreateTaskBox`。
	static not_null<Ui::RpWidget*> PrepareFooter(not_null<Ui::GenericBox*> box);

	// 标题栏（标题 + 副标题 + 关闭钮 + 分隔线），用 `setPinnedToTopContent`
	// 钉在弹窗顶部 —— **不进 ScrollArea**，所以内容滚动时头部不动。
	//
	// 和 `PrepareFooter` 一样，**必须在构造 `Shell` 之前**、在 `Box(...)` 的
	// init 函数体里调用：`GenericBox::prepare()` 先跑 init、再读
	// `_pinnedToTopContent`（generic_box.cpp:17-27）。
	static not_null<Ui::RpWidget*> PrepareHeader(not_null<Ui::GenericBox*> box);

	// 去掉弹窗底部那条"幻影按钮条"。**必须在构造 `Shell` 之前调用。**
	//
	// `BoxLayerWidget::countFullHeight()` 是
	//   contentTop() + 内容高 + buttonsHeight()
	// 而 `buttonsHeight()` = `buttonPadding.top() + buttonHeight
	// + buttonPadding.bottom()`（官方 `defaultBox` 是 10 + 34 + 10 = 54px），
	// 并且是**无条件**加的 —— 哪怕这个弹窗一次 `addButton()` 都没调过。
	// 官方弹窗都把按钮交给这一层（`box->addButton()`），这 54px 正好被
	// 按钮用掉；任务弹窗的按钮是自绘在 `Shell::Footer` 里、由
	// `setPinnedToBottomContent` 钉住的，于是这 54px 变成弹窗底部一条
	// 什么都没有的纯白（2026-11-28 截图：底栏底 828 / 弹窗底 900）。
	//
	// 只对**不用**官方按钮的弹窗调用。用了 `box->addButton()` 的弹窗调了
	// 会把按钮条压成 0 高、按钮挤到底边上。
	static void DropUnusedButtonStrip(not_null<Ui::GenericBox*> box);

	// 标题 + 副标题（设计稿标题栏那两行）。
	void setCaption(const QString &title, const QString &subtitle);
	[[nodiscard]] const QString &title() const;
	[[nodiscard]] const QString &subtitle() const;
	// 底栏左侧的提示文字。
	void setFooterHint(const QString &text);
	void setConfirmText(const QString &text);
	void setCancelText(const QString &text);

	void setConfirmCallback(Fn<void()> callback);
	void setCancelCallback(Fn<void()> callback);

	// 把焦点给第一个输入框（如果有）。
	void setFocusTarget(not_null<Ui::InputField*> field);
	void focusFirst() const;

	// 内容全部填完之后调一次：按当前宽度同步重排两栏，让高度立刻收敛。
	// 不调也能出图，只是首帧可能是按 0 宽 / 常量宽量过的高度。
	void refreshBodyWidths();

protected:
	int resizeGetHeight(int newWidth) override;
	void paintEvent(QPaintEvent *e) override;

private:
	// 底栏（分隔线 + 提示 + 取消/确认），由调用方的 `setPinnedToBottomContent`
	// 承载，这里只持有指针负责填文字/接回调。
	class Footer;
	// 标题栏（标题 + 副标题 + 关闭钮 + 分隔线），由调用方的
	// `setPinnedToTopContent` 承载，所以滚动时不动。
	class Header;

	static Footer *SetupFooter(not_null<Ui::GenericBox*> box);
	static Header *SetupHeader(not_null<Ui::GenericBox*> box);

	QString _title;
	QString _subtitle;
	QString _hint;

	object_ptr<Ui::VerticalLayout> _left;
	object_ptr<Ui::VerticalLayout> _right;
	Header *_header = nullptr;
	Footer *_footer = nullptr;
	Ui::InputField *_focusTarget = nullptr;

	Fn<void()> _onConfirm;
	Fn<void()> _onCancel;

};

} // namespace Ff::Design
