// webAddresses() (drawn lines) and messageLinks() (LINE's own message text): issue #32.
#include "message_links.h"

#include <QtGui/QGuiApplication>
#include <cstdio>

int main(int argc, char **argv)
{
	QGuiApplication app(argc, argv);
	int failures = 0;
	const auto expect = [&failures](const QStringList &got, const QStringList &wanted, const char *name) {
		if (got != wanted) {
			std::fprintf(stderr, "FAIL: %s\n  got:    %s\n  wanted: %s\n", name, qUtf8Printable(got.join(u" | ")),
			             qUtf8Printable(wanted.join(u" | ")));
			++failures;
		}
	};
	using line_a11y::messageLinks;
	using line_a11y::webAddresses;
	const QString drive = QStringLiteral("https://drive.google.com/drive/mobile/folders/1IafGqXyZ0STDGj?usp=sharing");

	// Drawn lines: LINE wraps a long address; the pieces are joined (finding 57).
	expect(webAddresses({ QStringLiteral("https://drive.google.com/drive/"), QStringLiteral("mobile/folders/"),
	                      QStringLiteral("1IafGqXyZ0STDGj?usp=sharing") }),
	       { drive }, "wrapped address joined");
	// Two links on two lines stay two links (they were joined into one).
	expect(webAddresses({ QStringLiteral("https://a.example.com/x"), QStringLiteral("https://b.example.com/y") }),
	       { QStringLiteral("https://a.example.com/x"), QStringLiteral("https://b.example.com/y") }, "two lines, two links");
	expect(webAddresses({ QStringLiteral("ดูที่ https://a.example.com/x และ www.b.example.com/y.") }),
	       { QStringLiteral("https://a.example.com/x"), QStringLiteral("http://www.b.example.com/y") }, "two links in a line");
	expect(webAddresses({ QStringLiteral("https://a.example.com/xhttps://b.example.com/y") }),
	       { QStringLiteral("https://a.example.com/x"), QStringLiteral("https://b.example.com/y") }, "two links written together");
	expect(webAddresses({ QStringLiteral("https://youtu.be/abc"), QStringLiteral("hello") }),
	       { QStringLiteral("https://youtu.be/abc") }, "a lone word is not part of it");
	expect(webAddresses({ QStringLiteral("https://a.example.com/x"), QStringLiteral("https://a.example.com/x") }),
	       { QStringLiteral("https://a.example.com/x") }, "no repeats");
	expect(webAddresses({ QStringLiteral("ไม่มีลิงก์"), QStringLiteral("http://") }), {}, "none");

	// LINE's own text: whole addresses, whatever the bubble's width.
	expect(messageLinks(QStringLiteral("Moss, ") + drive + QStringLiteral(", 13.50 น.")), { drive }, "native plain address");
	expect(messageLinks(QStringLiteral("Moss, ดู https://a.example.com/x กับ https://b.example.com/y, 13.50 น.")),
	       { QStringLiteral("https://a.example.com/x"), QStringLiteral("https://b.example.com/y") }, "native two addresses");
	// Rich links: the href is the address; a shortened shown text is not another link.
	expect(messageLinks(QStringLiteral("<a href='https://a.example.com/x?p=1&amp;q=2'>https://a.example.com/x?p=1…</a>, 9.00 น.")),
	       { QStringLiteral("https://a.example.com/x?p=1&q=2") }, "href with entity, shortened text");
	expect(messageLinks(QStringLiteral("<a href='https://a.example.com/'>here</a> and https://b.example.com/, 9.00")),
	       { QStringLiteral("https://a.example.com/"), QStringLiteral("https://b.example.com/") }, "href and a plain address");
	// Mentions are not web addresses.
	expect(messageLinks(QStringLiteral("<a href='line://nv/profilePopup/mid=test'>@Moss</a> ok, 9.00")), {}, "mention");
	expect(messageLinks(QString()), {}, "no native text");

	const QString shown = line_a11y::linkMenuText(drive);
	if (shown.startsWith(u"https") || shown.size() > 70 || !shown.startsWith(u"drive.google.com") || !shown.endsWith(u"usp=sharing")) {
		std::fprintf(stderr, "FAIL: menu text %s\n", qUtf8Printable(shown));
		++failures;
	}
	return failures ? 1 : 0;
}
