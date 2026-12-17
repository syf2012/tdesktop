/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/

// ff/ 纯逻辑层的自检程序。
//
// 为什么不塞进 Telegram 的构建：tdesktop 没有 gtest，它的 test/ 目录是
// "跑在应用里的场景式 harness"（要 UI、要登录态），不适合这种纯函数单测。
// 这个文件只依赖 QtCore，可以单独编成一个控制台程序：
//
//   cmake -S Telegram/SourceFiles/ff/tests -B out-ff-tests -DCMAKE_PREFIX_PATH=<Qt6>
//   cmake --build out-ff-tests --config Debug
//   out-ff-tests/ff_selftest.exe
//
// 用例矩阵照搬 tg-ff 的 MessageFilterTest / NameRuleTest，一条条对：
// 那两个类决定了"哪些文件会落盘、落到哪个路径叫什么名字"，改错一处就是
// 静默地少下一批文件，所以每个边界都钉在这里。

#include "ff/ff_file_names.h"
#include "ff/ff_page_cursor.h"
#include "ff/ff_plain_text.h"
#include "ff/ff_task_filter.h"
#include "ff/ff_task_naming.h"
#include "ff/ff_task_status.h"

#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>

#include <cstdio>
#include <initializer_list>
#include <optional>
#include <set>

namespace {

int Failures = 0;
int Checks = 0;

void Report(bool ok, const QByteArray &what, const QByteArray &detail = {}) {
	++Checks;
	if (ok) {
		return;
	}
	++Failures;
	std::printf("FAIL  %s\n", what.constData());
	if (!detail.isEmpty()) {
		std::printf("      %s\n", detail.constData());
	}
}

void Expect(bool ok, const char *what) {
	Report(ok, QByteArray(what));
}

void ExpectEq(const QString &actual, const QString &expected, const char *what) {
	Report(
		actual == expected,
		QByteArray(what),
		"expected [" + expected.toUtf8() + "] actual [" + actual.toUtf8() + "]");
}

void ExpectEq(int actual, int expected, const char *what) {
	Report(
		actual == expected,
		QByteArray(what),
		"expected " + QByteArray::number(expected)
			+ " actual " + QByteArray::number(actual));
}

// 用码点构造汉字：源文件编码 / 编译器 /utf-8 任一环节出问题，写死的汉字会变乱码，
// 而这类比较失败是静默的。测试文件自己也别赌。
QString Cp(std::initializer_list<uint> codes) {
	auto result = QString();
	result.reserve(int(codes.size()));
	for (const auto code : codes) {
		result.append(QChar(static_cast<char16_t>(code)));
	}
	return result;
}

QString SavedMessagesName() {
	return Cp({ 0x6536, 0x85CF, 0x5939 }); // 收藏夹
}

QString UnknownName() {
	return Cp({ 0x672A, 0x77E5 }); // 未知
}

QString RungSmaller() {
	return Cp({ 0x66F4, 0x5C0F }); // 更小
}

QString RungLarger() {
	return Cp({ 0x66F4, 0x5927 }); // 更大
}

QString UnitSecond() {
	return Cp({ 0x79D2 }); // 秒
}

QString UnitMinute() {
	return Cp({ 0x5206, 0x949F }); // 分钟
}

QString UnitHour() {
	return Cp({ 0x5C0F, 0x65F6 }); // 小时
}

QString KeywordDownload() {
	return Cp({ 0x4E0B, 0x8F7D }); // 下载
}

qint64 EpochSeconds(const QString &text) {
	return QDateTime::fromString(
		text,
		QStringLiteral("yyyy-MM-dd HH:mm:ss")).toSecsSinceEpoch();
}

QString FormatAt(qint64 seconds, const QString &pattern, Qt::TimeSpec spec) {
	return QDateTime::fromSecsSinceEpoch(seconds, spec).toString(pattern);
}

Ff::MessageView Message() {
	auto result = Ff::MessageView();
	result.chatId = 7;
	result.messageId = 1;
	result.senderId = 100;
	result.senderName = QStringLiteral("sender");
	result.dateSeconds = EpochSeconds(QStringLiteral("2024-01-15 12:00:00"));
	result.mediaType = Ff::MediaType::Video();
	result.text = QStringLiteral("hello");
	result.width = 1280;
	result.height = 720;
	result.size = 1024 * 1024;
	result.durationSeconds = 30;
	result.fileName = QStringLiteral("a.mp4");
	return result;
}

Ff::MessageLink Link(const QString &text, const QString &url) {
	auto result = Ff::MessageLink();
	result.text = text;
	result.url = url;
	return result;
}

// ------------------------------------------------------------------ 筛选

void TestFilterBasics() {
	auto none = Ff::TaskFilter();
	Expect(none.matches(Message()), "none: message passes");
	Expect(none.matchesFile(Message()), "none: file passes");

	auto onlyVideo = Ff::TaskFilter::Params();
	onlyVideo.fileTypes = { Ff::MediaType::Video() };
	const auto filter = Ff::TaskFilter(onlyVideo);
	auto text = Message();
	text.mediaType = Ff::MediaType::Text();
	Expect(filter.matches(text), "message level ignores fileTypes");
	Expect(!filter.matchesFile(text), "file level rejects text");

	// 文件类型：空数组 = 不筛
	auto emptyTypes = Ff::TaskFilter::Params();
	Expect(
		Ff::TaskFilter(emptyTypes).matchesFile(text),
		"empty fileTypes means all");
}

void TestFilterKeywords() {
	auto params = Ff::TaskFilter::Params();
	params.includes = { QStringLiteral("ORDER") };
	const auto filter = Ff::TaskFilter(params);

	auto message = Message();
	message.text = QStringLiteral("new ORDER");
	Expect(filter.matches(message), "keyword hit");

	message.text = QStringLiteral("<b>ORDER</b>");
	Expect(filter.matches(message), "keyword compares raw html");

	message.text = QStringLiteral("hello");
	Expect(!filter.matches(message), "keyword miss");

	message.text = QString();
	Expect(!filter.matches(message), "keyword with empty text is a miss");
}

void TestFilterWindow() {
	auto params = Ff::TaskFilter::Params();
	params.fromMillis = EpochSeconds(QStringLiteral("2024-01-01 00:00:00")) * 1000;
	params.toMillis = EpochSeconds(QStringLiteral("2024-01-31 23:59:59")) * 1000;
	const auto filter = Ff::TaskFilter(params);

	auto message = Message();
	message.dateSeconds = EpochSeconds(QStringLiteral("2024-01-01 00:00:00"));
	Expect(filter.matches(message), "window: left edge inclusive");
	message.dateSeconds = EpochSeconds(QStringLiteral("2024-01-31 23:59:59"));
	Expect(filter.matches(message), "window: right edge inclusive");
	message.dateSeconds = EpochSeconds(QStringLiteral("2023-12-31 23:59:59"));
	Expect(!filter.matches(message), "window: before start");
	message.dateSeconds = EpochSeconds(QStringLiteral("2024-02-01 00:00:00"));
	Expect(!filter.matches(message), "window: after end");

	// 时间格式写错 → 当作不限
	const auto parsed = Ff::TaskFilter::FromParams(QJsonObject{
		{ QStringLiteral("startTime"), QStringLiteral("2024/01/01") },
	});
	Expect(parsed.fromMillis() == 0, "bad time format becomes unlimited");
	Expect(parsed.matches(Message()), "bad time format does not drop messages");
}

void TestFilterInteractions() {
	auto params = Ff::TaskFilter::Params();
	params.interactions = { KeywordDownload() };
	const auto filter = Ff::TaskFilter(params);

	auto message = Message();
	message.links = { Link(Cp({ 0x70B9, 0x51FB }) + KeywordDownload(),
		QStringLiteral("https://example.com/dl")) };
	Expect(filter.matches(message), "interaction: button text hit");

	message.links = { Link(QStringLiteral("view"),
		QStringLiteral("https://example.com/download")) };
	Expect(!filter.matches(message), "interaction: url does not count");

	message.links = {};
	Expect(filter.matches(message), "interaction: no buttons passes");

	message.links = { Link(QString(), QStringLiteral("https://e.com")) };
	Expect(!filter.matches(message), "interaction: empty text is skipped");

	message.links = { Link(KeywordDownload(), QString()) };
	Expect(!filter.matches(message), "interaction: empty url is skipped");

	message.links = {
		Link(QString(), QString()),
		Link(QStringLiteral("dl ") + KeywordDownload(),
			QStringLiteral("https://e.com")),
	};
	Expect(filter.matches(message), "interaction: skips bad, keeps good");
}

void TestFilterSize() {
	auto params = Ff::TaskFilter::Params();
	params.sizeOperator = QStringLiteral("lte");
	params.sizeValue = 10;
	params.sizeUnit = QStringLiteral("MB");
	const auto filter = Ff::TaskFilter(params);

	const auto tenMb = 10LL * 1024 * 1024;
	auto message = Message();
	message.size = tenMb;
	Expect(filter.matchesFile(message), "size lte: edge passes");
	message.size = tenMb - 1;
	Expect(filter.matchesFile(message), "size lte: below passes");
	message.size = tenMb + 1;
	Expect(!filter.matchesFile(message), "size lte: above rejected");

	// sizeValue = 0 表示不筛
	auto zero = Ff::TaskFilter::Params();
	zero.sizeOperator = QStringLiteral("lte");
	zero.sizeValue = 0;
	zero.sizeUnit = QStringLiteral("MB");
	message.size = 999999999;
	Expect(
		Ff::TaskFilter(zero).matchesFile(message),
		"size 0 means filter off");

	// 认不出的单位当字节
	auto bytes = Ff::TaskFilter::Params();
	bytes.sizeOperator = QStringLiteral("lte");
	bytes.sizeValue = 100;
	bytes.sizeUnit = QStringLiteral("TB");
	message.size = 100;
	Expect(Ff::TaskFilter(bytes).matchesFile(message), "unknown unit is bytes");
	message.size = 101;
	Expect(
		!Ff::TaskFilter(bytes).matchesFile(message),
		"unknown unit is bytes (over)");
}

void TestFilterDuration() {
	auto params = Ff::TaskFilter::Params();
	params.durationOperator = QStringLiteral("lte");
	params.durationValue = 1;
	params.durationUnit = UnitMinute();
	const auto filter = Ff::TaskFilter(params);

	auto message = Message();
	message.durationSeconds = 60;
	Expect(filter.matchesFile(message), "duration: 60s <= 1min");
	message.durationSeconds = 61;
	Expect(!filter.matchesFile(message), "duration: 61s > 1min");

	message.mediaType = Ff::MediaType::Photo();
	message.durationSeconds = 9999;
	Expect(filter.matchesFile(message), "duration skipped for photo");

	message.mediaType = Ff::MediaType::Video();
	message.durationSeconds = 0;
	Expect(filter.matchesFile(message), "unknown duration skips");

	auto hours = Ff::TaskFilter::Params();
	hours.durationOperator = QStringLiteral("lte");
	hours.durationValue = 1;
	hours.durationUnit = UnitHour();
	message.durationSeconds = 3600;
	Expect(Ff::TaskFilter(hours).matchesFile(message), "duration: 1 hour");
	message.durationSeconds = 3601;
	Expect(
		!Ff::TaskFilter(hours).matchesFile(message),
		"duration: over 1 hour");

	auto seconds = Ff::TaskFilter::Params();
	seconds.durationOperator = QStringLiteral("gte");
	seconds.durationValue = 30;
	seconds.durationUnit = UnitSecond();
	message.durationSeconds = 30;
	Expect(
		Ff::TaskFilter(seconds).matchesFile(message),
		"duration: seconds unit");
}

void TestFilterResolution() {
	auto landscape = Ff::TaskFilter::Params();
	landscape.videoMode = QStringLiteral("landscape");
	landscape.videoResolutions = { QStringLiteral("720p") };
	const auto byLandscape = Ff::TaskFilter(landscape);

	auto message = Message();
	message.width = 1280;
	message.height = 720;
	Expect(byLandscape.matchesFile(message), "720p landscape by short side");
	message.width = 1920;
	message.height = 1080;
	Expect(!byLandscape.matchesFile(message), "1080 short side rejected");
	message.width = 2560;
	message.height = 1440;
	Expect(!byLandscape.matchesFile(message), "1440 short side rejected");

	auto portrait = Ff::TaskFilter::Params();
	portrait.videoMode = QStringLiteral("portrait");
	portrait.videoResolutions = { QStringLiteral("720p") };
	message.width = 720;
	message.height = 1280;
	Expect(
		Ff::TaskFilter(portrait).matchesFile(message),
		"720p portrait by short side");

	// 档位只在同时配了方向时生效（原版死路径，照抄）
	auto all = Ff::TaskFilter::Params();
	all.videoMode = QStringLiteral("all");
	all.videoResolutions = { QStringLiteral("720p") };
	const auto byAll = Ff::TaskFilter(all);
	message.width = 3840;
	message.height = 2160;
	Expect(byAll.matchesFile(message), "rungs inert when mode is all");
	message.width = 320;
	message.height = 240;
	Expect(byAll.matchesFile(message), "rungs inert when mode is all (small)");

	auto rungsOnly = Ff::TaskFilter::Params();
	rungsOnly.videoResolutions = { QStringLiteral("720p") };
	message.width = 3840;
	message.height = 2160;
	Expect(
		Ff::TaskFilter(rungsOnly).matchesFile(message),
		"rungs inert without mode field");

	// 档位边界
	Expect(Ff::TaskFilter::RungMatches(400, QStringLiteral("480p")), "480p 400");
	Expect(Ff::TaskFilter::RungMatches(560, QStringLiteral("480p")), "480p 560");
	Expect(!Ff::TaskFilter::RungMatches(399, QStringLiteral("480p")), "480p 399");
	Expect(!Ff::TaskFilter::RungMatches(561, QStringLiteral("480p")), "480p 561");
	Expect(Ff::TaskFilter::RungMatches(399, RungSmaller()), "smaller 399");
	Expect(!Ff::TaskFilter::RungMatches(400, RungSmaller()), "smaller 400");
	Expect(Ff::TaskFilter::RungMatches(1161, RungLarger()), "larger 1161");
	Expect(!Ff::TaskFilter::RungMatches(1160, RungLarger()), "larger 1160");

	// 档位之间的空洞：600 谁都不匹配
	Expect(!Ff::TaskFilter::RungMatches(600, QStringLiteral("480p")), "gap 480p");
	Expect(!Ff::TaskFilter::RungMatches(600, QStringLiteral("720p")), "gap 720p");
	Expect(!Ff::TaskFilter::RungMatches(600, RungSmaller()), "gap smaller");
	Expect(!Ff::TaskFilter::RungMatches(600, RungLarger()), "gap larger");

	// 五个档位全勾 = 不限
	auto everything = Ff::TaskFilter::Params();
	everything.videoMode = QStringLiteral("landscape");
	everything.videoResolutions = {
		RungSmaller(),
		QStringLiteral("480p"),
		QStringLiteral("720p"),
		QStringLiteral("1080p"),
		RungLarger(),
	};
	message.width = 1000;
	message.height = 999;
	Expect(
		Ff::TaskFilter(everything).matchesFile(message),
		"all five rungs means any");

	// 方向
	auto onlyLandscape = Ff::TaskFilter::Params();
	onlyLandscape.videoMode = QStringLiteral("landscape");
	const auto byOrientation = Ff::TaskFilter(onlyLandscape);
	message.width = 1920;
	message.height = 1080;
	Expect(byOrientation.matchesFile(message), "landscape ok");
	message.width = 1080;
	message.height = 1920;
	Expect(!byOrientation.matchesFile(message), "portrait rejected");
	message.width = 720;
	message.height = 720;
	Expect(!byOrientation.matchesFile(message), "square is not landscape");

	// 没有宽高
	message.mediaType = Ff::MediaType::Video();
	message.width = 0;
	message.height = 0;
	Expect(
		!Ff::TaskFilter(rungsOnly).matchesFile(message),
		"no dimensions fails");

	// 分辨率只对 video / photo 生效
	message.mediaType = Ff::MediaType::Document();
	Expect(
		Ff::TaskFilter(rungsOnly).matchesFile(message),
		"document not blocked by resolution");

	// photo / video 互不串台
	auto both = Ff::TaskFilter::Params();
	both.videoMode = QStringLiteral("landscape");
	both.photoMode = QStringLiteral("landscape");
	both.videoResolutions = { QStringLiteral("1080p") };
	both.photoResolutions = { QStringLiteral("480p") };
	const auto byMedia = Ff::TaskFilter(both);
	message.mediaType = Ff::MediaType::Video();
	message.width = 1920;
	message.height = 1080;
	Expect(byMedia.matchesFile(message), "video 1080p ok");
	message.width = 1280;
	message.height = 720;
	Expect(!byMedia.matchesFile(message), "video 720p rejected");
	message.mediaType = Ff::MediaType::Photo();
	message.width = 640;
	message.height = 480;
	Expect(byMedia.matchesFile(message), "photo 480p ok");
	message.width = 1920;
	message.height = 1080;
	Expect(!byMedia.matchesFile(message), "photo 1080p rejected");
}

void TestFilterMembers() {
	auto params = Ff::TaskFilter::Params();
	auto entry = Ff::ChatMembers();
	entry.chatId = 7;
	entry.includeUsers = { 100 };
	entry.excludeUsers = { 300 };
	params.members = { entry };
	const auto filter = Ff::TaskFilter(params);

	auto message = Message();
	message.senderId = 100;
	Expect(filter.matchesFile(message), "members: included sender");
	message.senderId = 999;
	Expect(!filter.matchesFile(message), "members: not included");
	message.senderId = 300;
	Expect(!filter.matchesFile(message), "members: excluded sender");

	// 其它会话的名单不影响这条
	message.chatId = 8;
	message.senderId = 999;
	Expect(filter.matchesFile(message), "members: other chat unaffected");
}

void TestFilterFromParams() {
	// 一条 JSON 把大部分键串起来，验证键名没写错。
	const auto filter = Ff::TaskFilter::FromParams(QJsonObject{
		{ QStringLiteral("fileTypes"), QJsonArray{
			Ff::MediaType::Video(),
			Ff::MediaType::Photo(),
		} },
		{ QStringLiteral("sizeOperator"), QStringLiteral("gte") },
		{ QStringLiteral("sizeValue"), 1 },
		{ QStringLiteral("sizeUnit"), QStringLiteral("MB") },
		{ QStringLiteral("contentKeywords"), QStringLiteral("a, b") },
		{ QStringLiteral("excludeKeywords"), QStringLiteral("spam") },
		{ QStringLiteral("chatMembers"), QJsonArray{
			QJsonObject{
				{ QStringLiteral("chatId"), 7 },
				{ QStringLiteral("includeUsers"), QJsonArray{
					QJsonObject{ { QStringLiteral("userId"), 100 } },
				} },
			},
		} },
	});

	auto message = Message();
	Expect(filter.matchesFile(message), "from params: everything matches");
	message.size = 1;
	Expect(!filter.matchesFile(message), "from params: size gate");
	message.size = 1024 * 1024;
	message.text = QStringLiteral("x");
	// 关键词是**消息级**的闸，matchesFile 不看它。
	Expect(filter.matchesFile(message), "from params: file level skips keywords");
	Expect(!filter.matches(message), "from params: keywords gate");
}

// ------------------------------------------------------------------ 命名

class FakeNames final : public Ff::ChatNames {
public:
	[[nodiscard]] std::optional<Ff::ChatNameInfo> chat(
			qint64 chatId) const override {
		if (chatId == 1) {
			return Ff::ChatNameInfo{
				QStringLiteral("Saved Messages"),
				true,
			};
		} else if (chatId == 7) {
			return Ff::ChatNameInfo{ QStringLiteral("group"), false };
		}
		return std::nullopt;
	}

	[[nodiscard]] std::optional<QString> topicName(
			qint64 chatId,
			qint64 threadId) const override {
		if (chatId == 7 && threadId == 99) {
			return Cp({ 0x516C, 0x544A }); // 公告
		}
		return std::nullopt;
	}

};

Ff::TaskNaming::Params NamingParams() {
	auto result = Ff::TaskNaming::Params();
	result.saveFolder = QStringLiteral("D:/save");
	return result;
}

void TestNamingFolder() {
	const auto names = FakeNames();
	auto params = NamingParams();

	// 空根目录 → 空串（tg-ff 抛异常，这里返回空串）
	auto blank = params;
	blank.saveFolder = QStringLiteral("  ");
	Expect(
		Ff::TaskNaming(blank, &names).folder(nullptr, Message()).isEmpty(),
		"naming: blank saveFolder yields empty");

	// 没配目录结构 → 原样返回根目录
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, Message()),
		QStringLiteral("D:/save"),
		"naming: no dirStruct returns root verbatim");

	// 目录段：{chatName} + {messageTimeDay}，Windows 分隔符
	params.dirParts = {
		QStringLiteral("{chatName}"),
		QStringLiteral("{messageTimeDay}"),
	};
	const auto message = Message();
	const auto day = FormatAt(
		message.dateSeconds,
		QStringLiteral("yyyyMMdd"),
		Qt::UTC);
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\group\\") + day,
		"naming: dir parts expand with windows separators");

	// 目录段的时间是 UTC
	params.dirParts = { QStringLiteral("{messageTimeMinute}") };
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\") + FormatAt(
			message.dateSeconds,
			QStringLiteral("yyyyMMddHHmm"),
			Qt::UTC),
		"naming: dir part time is UTC");

	// 收藏夹
	params.dirParts = { QStringLiteral("{chatName}") };
	auto saved = message;
	saved.chatId = 1;
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, saved),
		QStringLiteral("D:\\save\\") + SavedMessagesName(),
		"naming: saved messages name");

	// 未知会话 → 段整个跳过
	params.dirParts = {
		QStringLiteral("{chatName}"),
		QStringLiteral("fixed"),
	};
	auto unknown = message;
	unknown.chatId = 12345;
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, unknown),
		QStringLiteral("D:\\save\\fixed"),
		"naming: unknown chat drops segment");

	// 空白段跳过
	params.dirParts = {
		QStringLiteral("   "),
		QStringLiteral("a"),
		QString(),
		QStringLiteral("b"),
	};
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\a\\b"),
		"naming: blank dir parts skipped");

	// 只剩表情的段名 → unnamed
	const auto emoji = uint(0x1F600);
	params.dirParts = { QString::fromUcs4(&emoji, 1) };
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\unnamed"),
		"naming: emoji-only segment becomes unnamed");

	// {taskName} / {senderName}
	params = NamingParams();
	params.taskTitle = QStringLiteral("taskA");
	params.dirParts = { QStringLiteral("{taskName}-{senderName}") };
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\taskA-sender"),
		"naming: taskName and senderName");
	auto noSender = message;
	noSender.senderName = QString();
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, noSender),
		QStringLiteral("D:\\save\\taskA-") + UnknownName(),
		"naming: dir part defaults sender to unknown");

	// {messageContent} 截断
	params = NamingParams();
	params.maxContent = 5;
	params.dirParts = { QStringLiteral("{messageContent}") };
	auto longText = message;
	longText.text = QStringLiteral("<b>0123456789</b>");
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, longText),
		QStringLiteral("D:\\save\\01234"),
		"naming: messageContent truncated");

	// {topicName}：优先 extra
	params = NamingParams();
	params.extra = QJsonObject{
		{ QStringLiteral("messageThreadId"), 99 },
		{ QStringLiteral("topicName"), QStringLiteral("from extra") },
	};
	params.dirParts = { QStringLiteral("{topicName}") };
	auto inTopic = message;
	inTopic.threadId = 99;
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, inTopic),
		QStringLiteral("D:\\save\\from extra"),
		"naming: topicName from extra");

	// {topicName}：回落缓存（要先在 chats 里选中）
	params = NamingParams();
	params.chatIds = { 7 };
	params.dirParts = { QStringLiteral("{topicName}") };
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, inTopic),
		QStringLiteral("D:\\save\\") + Cp({ 0x516C, 0x544A }),
		"naming: topicName from cache");

	// 没在 chats 里 → 不查缓存
	params = NamingParams();
	params.dirParts = {
		QStringLiteral("{topicName}"),
		QStringLiteral("x"),
	};
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, inTopic),
		QStringLiteral("D:\\save\\x"),
		"naming: topicName needs chat selected");

	// {replyContent} / {replyTime}
	params = NamingParams();
	params.dirParts = {
		QStringLiteral("{replyContent}"),
		QStringLiteral("{replyTime}"),
		QStringLiteral("x"),
	};
	auto reply = Ff::MessageView();
	reply.reply = true;
	reply.text = QStringLiteral("quoted");
	reply.dateSeconds = EpochSeconds(QStringLiteral("2024-02-03 04:05:06"));
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(&reply, message),
		QStringLiteral("D:\\save\\quoted\\") + FormatAt(
			reply.dateSeconds,
			QStringLiteral("yyyyMMddHHmm"),
			Qt::UTC) + QStringLiteral("\\x"),
		"naming: reply placeholders");
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\x"),
		"naming: reply placeholders empty without context");
	auto notReply = reply;
	notReply.reply = false;
	ExpectEq(
		Ff::TaskNaming(params, &names).folder(&notReply, message),
		QStringLiteral("D:\\save\\x"),
		"naming: reply placeholders need reply flag");

	// ---- FromParams：dirStruct 的元素必须是 {text: "..."} 对象 ----
	//
	// 这里钉的是一个**真实踩过的坑**：创建框曾经把 dirStruct 写成
	// `QJsonArray{ "{chatName}" }`（裸字符串），而 DirParts() 只认对象，
	// 于是整段被静默跳过 —— 所有文件平铺在保存目录里，{chatName} 一次都没生效。
	// 引擎侧不报错、不告警，只能靠这条断言守住"写的人必须给对象"。
	auto json = QJsonObject{
		{ QStringLiteral("saveFolder"), QStringLiteral("D:/save") },
	};
	json.insert(
		QStringLiteral("dirStruct"),
		QJsonArray{ QStringLiteral("{chatName}") });
	ExpectEq(
		Ff::TaskNaming::FromParams(json, &names).folder(nullptr, message),
		QStringLiteral("D:/save"),
		"naming: bare-string dirStruct is ignored (writer must send objects)");

	json.insert(
		QStringLiteral("dirStruct"),
		QJsonArray{ QJsonObject{
			{ QStringLiteral("text"), QStringLiteral("{chatName}") },
		} });
	ExpectEq(
		Ff::TaskNaming::FromParams(json, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\group"),
		"naming: object dirStruct expands");

	// 多段：创建框把用户输入的 "a/b" 按 / 拆成两段
	json.insert(
		QStringLiteral("dirStruct"),
		QJsonArray{
			QJsonObject{ { QStringLiteral("text"), QStringLiteral("a") } },
			QJsonObject{ { QStringLiteral("text"), QStringLiteral("b") } },
		});
	ExpectEq(
		Ff::TaskNaming::FromParams(json, &names).folder(nullptr, message),
		QStringLiteral("D:\\save\\a\\b"),
		"naming: multiple object dirStruct parts");
}

void TestNamingFile() {
	const auto names = FakeNames();
	const auto message = Message();

	auto params = NamingParams();
	params.fileNameRule = QStringLiteral(
		"{messageTime}_{senderName}_{originalFileName}");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		FormatAt(
			message.dateSeconds,
			QStringLiteral("yyyyMMddHHmm"),
			Qt::UTC) + QStringLiteral("_sender_a.mp4"),
		"naming: file name rule");

	// {messageContent} 换行折成空格并 trim
	params.fileNameRule = QStringLiteral("{messageContent}.txt");
	auto folded = message;
	folded.text = QStringLiteral("<b>line1</b><br/>line2");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(folded),
		QStringLiteral("line1 line2.txt"),
		"naming: file content folds newlines");

	// {incrementNumber} 从 0 开始
	params.fileNameRule = QStringLiteral("{incrementNumber}.mp4");
	auto counter = Ff::TaskNaming(params, &names);
	ExpectEq(counter.fileName(message), QStringLiteral("0.mp4"), "increment 0");
	ExpectEq(counter.fileName(message), QStringLiteral("1.mp4"), "increment 1");
	ExpectEq(counter.fileName(message), QStringLiteral("2.mp4"), "increment 2");

	// {randomString} 8 位，同种子同结果
	params.fileNameRule = QStringLiteral("{randomString}");
	const auto first = Ff::TaskNaming(params, &names, 42).fileName(message);
	const auto second = Ff::TaskNaming(params, &names, 42).fileName(message);
	ExpectEq(first, second, "naming: same seed same random name");
	ExpectEq(int(first.size()), 8, "naming: random name is 8 chars");

	// 没配规则 → 原名
	params = NamingParams();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("a.mp4"),
		"naming: fallback to original name");

	// 没原名 → 正文
	auto noName = message;
	noName.fileName = QString();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(noName),
		QStringLiteral("hello"),
		"naming: fallback to text");

	// 没原名没正文 → 时间（本地时区）
	auto empty = noName;
	empty.text = QString();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(empty),
		FormatAt(
			empty.dateSeconds,
			QStringLiteral("yyyyMMddHHmm"),
			Qt::LocalTime),
		"naming: fallback to local time");

	// 什么都没有 → 随机串
	auto nothing = empty;
	nothing.dateSeconds = 0;
	ExpectEq(
		int(Ff::TaskNaming(params, &names).fileName(nothing).size()),
		8,
		"naming: fallback to random");

	// 规则展开成空 → 兜底
	params.fileNameRule = QStringLiteral("{senderName}");
	auto noSender = message;
	noSender.senderName = QString();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(noSender),
		QStringLiteral("a.mp4"),
		"naming: empty expansion falls back");

	// 最终还要净化
	params.fileNameRule = QStringLiteral("a/b:c?.mp4");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("a_b_c_.mp4"),
		"naming: file name sanitized");

	// ---- 前后缀（弹窗「保存与命名」那两格） ----
	//
	// 关键点：后缀必须插在**扩展名之前**，不能贴在 .mp4 后面变成
	// `a.mp4_v2`（Windows 打不开）。所以成品名要拆主名再拼。
	params = NamingParams();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("a.mp4"),
		"affix: no affix untouched");

	params.fileNamePrefix = QStringLiteral("v1_");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("v1_a.mp4"),
		"affix: prefix before base");

	params.fileNamePrefix = QString();
	params.fileNameSuffix = QStringLiteral("_hd");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("a_hd.mp4"),
		"affix: suffix before extension");

	params.fileNamePrefix = QStringLiteral("v1_");
	params.fileNameSuffix = QStringLiteral("_hd");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("v1_a_hd.mp4"),
		"affix: both sides");

	// 无扩展名的名字（兜底到正文时就是这样）：整体贴上，不拆。
	params = NamingParams();
	params.fileNameSuffix = QStringLiteral("_hd");
	auto noName2 = message;
	noName2.fileName = QString();
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(noName2),
		QStringLiteral("hello_hd"),
		"affix: no extension appends at end");

	// 前后缀里的非法字符要被剔掉。注意成品名最后还会整体过一遍
	// `Sanitize`，所以拼接处的连续下划线会被折叠成一个
	// （`ab_` + `a` + `_cd` → `ab_a_cd`），这是预期行为，不是 bug。
	params.fileNamePrefix = QStringLiteral("a:b*_");
	params.fileNameSuffix = QStringLiteral("_c?d");
	ExpectEq(
		Ff::TaskNaming(params, &names).fileName(message),
		QStringLiteral("ab_a_cd.mp4"),
		"affix: illegal chars stripped, runs collapsed");

	// 从 params 读（弹窗写的就是这两个键）
	params = NamingParams();
	params.fileNamePrefix = QString();
	params.fileNameSuffix = QString();
	auto json = QJsonObject{
		{ QStringLiteral("fileNamePrefix"), QStringLiteral("P_") },
		{ QStringLiteral("fileNameSuffix"), QStringLiteral("_S") },
	};
	ExpectEq(
		Ff::TaskNaming::FromParams(json, &names).fileName(message),
		QStringLiteral("P_a_S.mp4"),
		"affix: parsed from params keys");

	// perFileNames / dirDepth
	params = NamingParams();
	params.fileNameRule = QStringLiteral("{originalFileName}");
	Expect(
		Ff::TaskNaming(params, &names).perFileNames(),
		"naming: perFileNames on originalFileName");
	params.fileNameRule = QStringLiteral("{messageTime}");
	Expect(
		!Ff::TaskNaming(params, &names).perFileNames(),
		"naming: perFileNames off");

	params = NamingParams();
	ExpectEq(Ff::TaskNaming(params, &names).dirDepth(), 0, "dirDepth empty");
	params.dirParts = { QStringLiteral("a"), QStringLiteral("b") };
	ExpectEq(Ff::TaskNaming(params, &names).dirDepth(), 2, "dirDepth two");

	// 缺省 messageContentMaxLength = 200
	params = NamingParams();
	params.fileNameRule = QStringLiteral("{messageContent}");
	auto longMessage = message;
	longMessage.text = QString(500, QChar('x'));
	ExpectEq(
		int(Ff::TaskNaming(params, &names).fileName(longMessage).size()),
		int(Ff::TaskNaming::kDefaultMaxContent),
		"naming: default max content is 200");
}

// ------------------------------------------------------------------ 文件名净化

void TestFileNames() {
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("  ")),
		QStringLiteral("unnamed"),
		"sanitize: blank becomes unnamed");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("a:b*c?.mp4")),
		QStringLiteral("a_b_c_.mp4"),
		"sanitize: illegal chars");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("a..b.txt")),
		QStringLiteral("a.b.txt"),
		"sanitize: collapse dots");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("CON.txt")),
		QStringLiteral("_CON.txt"),
		"sanitize: reserved name");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("x.mp4"), 6),
		QStringLiteral("x.mp4"),
		"sanitize: short enough");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("abcdefgh.mp4"), 8),
		QStringLiteral("abcd.mp4"),
		"sanitize: keeps extension when truncating");
	ExpectEq(
		Ff::FileName::Sanitize(QStringLiteral("see: https://x.com/y")),
		QStringLiteral("see"),
		"sanitize: strips url tail");
	ExpectEq(
		Ff::FileName::Extension(QStringLiteral("a.mp4")),
		QStringLiteral("mp4"),
		"extension: mp4");
	ExpectEq(
		Ff::FileName::Extension(QStringLiteral("a.b/c")),
		QString(),
		"extension: slashes are not separators here");
	ExpectEq(
		Ff::FileName::Extension(QStringLiteral("noext")),
		QString(),
		"extension: none");

	// ---- UniqueIn：磁盘上已有的同名要避让 ----
	auto dir = QTemporaryDir();
	Expect(dir.isValid(), "uniqueIn: temp dir valid");
	const auto path = dir.path();
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("a.mp4")),
		QStringLiteral("a.mp4"),
		"uniqueIn: free name kept");
	{
		auto file = QFile(path + QStringLiteral("/a.mp4"));
		Expect(file.open(QIODevice::WriteOnly), "uniqueIn: create a.mp4");
		(void)file.write("x");
	}
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("a.mp4")),
		QStringLiteral("a_1.mp4"),
		"uniqueIn: existing file bumped");

	// ---- UniqueIn：本批次已认领、磁盘上还没有，也必须避让 ----
	//
	// 这是移植过程中**新引入**的风险：下载是"先把一整页排进队列，再慢慢落盘"，
	// 所以两次调用之间磁盘状态没变。只查文件系统的版本会让同页同名的两条
	// 拿到同一个路径，后落盘的静默覆盖前一个，而两条都记成功。
	auto reserved = std::set<QString>();
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("b.mp4"), &reserved),
		QStringLiteral("b.mp4"),
		"uniqueIn: first claim keeps name");
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("b.mp4"), &reserved),
		QStringLiteral("b_1.mp4"),
		"uniqueIn: second claim bumped");
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("b.mp4"), &reserved),
		QStringLiteral("b_2.mp4"),
		"uniqueIn: third claim bumped");
	// Windows 文件系统不区分大小写，`B.MP4` 和 `b.mp4` 是同一个文件。
	ExpectEq(
		Ff::FileName::UniqueIn(path, QStringLiteral("B.MP4"), &reserved),
		QStringLiteral("B_3.MP4"),
		"uniqueIn: claim is case-insensitive");
	// 认领表是按目录存的，别的目录同名不算撞。
	auto other = QTemporaryDir();
	Expect(other.isValid(), "uniqueIn: second temp dir valid");
	ExpectEq(
		Ff::FileName::UniqueIn(other.path(), QStringLiteral("b.mp4"), &reserved),
		QStringLiteral("b.mp4"),
		"uniqueIn: claims are per directory");
}

// ------------------------------------------------------------------ 富文本

void TestPlainText() {
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("a<br/>b")),
		QStringLiteral("a\nb"),
		"plain: br becomes newline");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("<b>bold</b>")),
		QStringLiteral("bold"),
		"plain: tags stripped");
	ExpectEq(
		Ff::PlainText::Plain(
			QStringLiteral("<a href=\"https://x.com\">text</a>")),
		QStringLiteral("text"),
		"plain: anchor keeps text");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("<a href=\"https://x.com\"></a>")),
		QStringLiteral("https://x.com"),
		"plain: anchor falls back to url");
	ExpectEq(
		Ff::PlainText::TextAndUrl(
			QStringLiteral("<a href=\"https://x.com\">text</a>")),
		QStringLiteral("text (https://x.com)"),
		"textAndUrl: joins both");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("&lt;b&gt; &amp;lt;")),
		QStringLiteral("<b> &lt;"),
		"plain: unescape once");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("&#65;&#x42;")),
		QStringLiteral("AB"),
		"plain: numeric entities");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("a\r\nb\rc")),
		QStringLiteral("a\nb\nc"),
		"plain: normalizes newlines");
	ExpectEq(
		Ff::PlainText::Plain(QStringLiteral("plain text")),
		QStringLiteral("plain text"),
		"plain: already plain");
}

// 翻页游标。这层逻辑一旦错，表现是"少下一批文件"或者"永远翻不完"，
// 两种都不会报错，所以每个出口都钉死。
void TestPageCursor() {
	// 正常推进：next 一定是本页最老 id 减 1 —— 减 1 而不是原值，
	// 是为了让下一页的 aroundId 把这一条排除掉，不重复处理。
	{
		const auto plan = Ff::PlanNextPage(1000, 100, -1, 1700000000, 0);
		Expect(!plan.done, "cursor: mid-history advances");
		Expect(plan.nextAroundId == 999, "cursor: next = oldestId - 1");
	}

	// skippedBefore == 0：前面一条都没有了。
	{
		const auto plan = Ff::PlanNextPage(7, 7, 0, 1700000000, 0);
		Expect(plan.done, "cursor: skippedBefore 0 means top");
		Expect(!plan.windowReached, "cursor: top is not a window stop");
	}

	// skippedBefore 未知（-1）不能被当成到顶，否则会提前收工少下东西。
	{
		const auto plan = Ff::PlanNextPage(42, 100, -1, 1700000000, 0);
		Expect(!plan.done, "cursor: unknown skippedBefore is not top");
	}

	// 空页。
	{
		const auto plan = Ff::PlanNextPage(0, 0, -1, 0, 0);
		Expect(plan.done, "cursor: empty page is done");
	}

	// 时间窗是闭区间：date == from 要保留，严格更老才收尾。
	{
		const auto older = Ff::PlanNextPage(500, 10, -1, 999, 1000000);
		Expect(older.done, "cursor: window start stops");
		Expect(older.windowReached, "cursor: window stop is flagged");

		const auto equal = Ff::PlanNextPage(500, 10, -1, 1000, 1000000);
		Expect(!equal.done, "cursor: date == from is kept");
		Expect(equal.nextAroundId == 499, "cursor: window equal advances");
	}

	// fromMillis == 0 = 不限时间，不能因为 date 是 0 就收尾。
	{
		const auto plan = Ff::PlanNextPage(500, 10, -1, 0, 0);
		Expect(!plan.done, "cursor: no window never stops on date");
	}

	// id 用尽。
	{
		const auto plan = Ff::PlanNextPage(1, 3, -1, 1700000000, 0);
		Expect(plan.done, "cursor: id exhausted");
	}
}

void TestTaskStatus() {
	using Ff::TaskStatus;

	// 终态只有三个。
	Expect(Ff::IsTerminalStatus(TaskStatus::Completed), "status: completed is terminal");
	Expect(Ff::IsTerminalStatus(TaskStatus::Failed), "status: failed is terminal");
	Expect(Ff::IsTerminalStatus(TaskStatus::Canceled), "status: canceled is terminal");
	Expect(!Ff::IsTerminalStatus(TaskStatus::Init), "status: init is not terminal");
	Expect(!Ff::IsTerminalStatus(TaskStatus::Pending), "status: pending is not terminal");
	Expect(!Ff::IsTerminalStatus(TaskStatus::Running), "status: running is not terminal");
	Expect(!Ff::IsTerminalStatus(TaskStatus::Paused), "status: paused is not terminal");

	// **只有 Pending 会被 `TaskQueue::tryStartNext()` 挑走。**
	//
	// 这一条守的是一个曾经存在的不一致：`IsQueuedStatus()` 把 Paused 也算
	// 进来，而调度器从头到尾只挑 `== Pending`。谁用它做"能不能被调度"
	// 的判断，就会看到"暂停的任务显示成排队中，却永远不开始"。
	Expect(Ff::IsQueuedStatus(TaskStatus::Pending), "status: pending is queued");
	Expect(
		!Ff::IsQueuedStatus(TaskStatus::Paused),
		"status: paused is NOT queued (must resume() first)");
	Expect(!Ff::IsQueuedStatus(TaskStatus::Init), "status: init is not queued");
	Expect(!Ff::IsQueuedStatus(TaskStatus::Running), "status: running is not queued");
	Expect(
		!Ff::IsQueuedStatus(TaskStatus::Completed),
		"status: completed is not queued");

	// 七个状态必须能和 code 一一往返 —— 落库/读库全靠这一对函数，
	// 漏一个就是"重启之后任务从列表里消失"。
	const auto all = std::initializer_list<TaskStatus>{
		TaskStatus::Init,
		TaskStatus::Pending,
		TaskStatus::Running,
		TaskStatus::Paused,
		TaskStatus::Completed,
		TaskStatus::Failed,
		TaskStatus::Canceled,
	};
	for (const auto status : all) {
		const auto code = Ff::TaskStatusCode(status);
		const auto back = Ff::TaskStatusFromCode(code);
		Expect(back.has_value(), "status: code parses back");
		Expect(
			back.has_value() && *back == status,
			"status: code round trip keeps value");
	}

	// 未知 code 返回 nullopt，不能猜一个默认值 ——
	// 猜成 Init 的话，一个不认识的状态会被当成"新建任务"重新跑一遍。
	Expect(
		!Ff::TaskStatusFromCode(QStringLiteral("WAT")).has_value(),
		"status: unknown code -> nullopt");
	Expect(
		!Ff::TaskStatusFromCode(QString()).has_value(),
		"status: empty code -> nullopt");
}

} // namespace

int main() {
	TestFilterBasics();
	TestFilterKeywords();
	TestFilterWindow();
	TestFilterInteractions();
	TestFilterSize();
	TestFilterDuration();
	TestFilterResolution();
	TestFilterMembers();
	TestFilterFromParams();
	TestNamingFolder();
	TestNamingFile();
	TestFileNames();
	TestPlainText();
	TestPageCursor();
	TestTaskStatus();

	std::printf(
		"%s: %d checks, %d failures\n",
		Failures ? "FAILED" : "OK",
		Checks,
		Failures);
	return Failures ? 1 : 0;
}
