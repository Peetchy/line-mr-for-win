#pragma once

#include <algorithm>

#include <QtCore/QRegularExpression>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtGui/QTextDocumentFragment>

#include "native_message_text.h"

namespace line_a11y {

// The web addresses ("https://...", "www....") in `lines`, in order, without repeats. `lines` are
// text lines as LINE draws them, top to bottom: an address that ends its line and goes on in the
// next ones without spaces was wrapped by LINE and is joined, unless the next line starts an
// address of its own (two links on two lines are two links). "www." addresses get "http://".
inline QStringList webAddresses(const QStringList &lines)
{
	// (Thai text may follow an address without a space.)
	static const QRegularExpression address(QStringLiteral("(?:https?://|www\\.)[^\\s<>\"\\x{0E00}-\\x{0E7F}]+"),
	                                        QRegularExpression::CaseInsensitiveOption);
	static const QRegularExpression continuation(QStringLiteral("^[^\\s<>\"\\x{0E00}-\\x{0E7F}]+$"));
	static const QRegularExpression urlPart(QStringLiteral("[/?=&%#_.\\-\\d]"));
	static const QRegularExpression addressStart(QStringLiteral("(?:https?://|www\\.)"),
	                                             QRegularExpression::CaseInsensitiveOption);
	// Two addresses written together ("https://a.comhttps://b.com"): the second starts anew.
	static const QRegularExpression glued(QStringLiteral("(?<=\\S)(?=https?://)"), QRegularExpression::CaseInsensitiveOption);
	QStringList found;
	for (qsizetype i = 0; i < lines.size(); ++i) {
		const QString line = lines[i].trimmed().replace(glued, QStringLiteral(" "));
		for (auto it = address.globalMatch(line); it.hasNext();) {
			const QRegularExpressionMatch m = it.next();
			QString url = m.captured(0);
			// LINE wraps a long address after "/" or anywhere ("https://drive.google.com/drive/",
			// "mobile/folders/", "1IafGq...STD", "Gj?usp=sharing"): the rest is the next lines without
			// spaces that look like part of an address (a lone word after a short address is not).
			if (m.capturedEnd(0) == line.size()) {
				for (qsizetype j = i + 1; j < lines.size(); ++j) {
					const QString next = lines[j].trimmed();
					if (!continuation.match(next).hasMatch() || !urlPart.match(next).hasMatch()
					    || next.contains(addressStart))
						break;
					url += next;
					i = j;
				}
			}
			// Punctuation after an address belongs to the sentence; "…" ends an address LINE cut short.
			while (!url.isEmpty()) {
				const QChar last = url.back();
				if (QStringLiteral(".,;:!?'”’…").contains(last)
				    || (last == u')' && url.count(u'(') < url.count(u')')))
					url.chop(1);
				else
					break;
			}
			if (url.startsWith(QLatin1StringView("www."), Qt::CaseInsensitive))
				url.prepend(QLatin1StringView("http://"));
			if (url.size() > 8 && !found.contains(url))
				found << url;
		}
	}
	return found;
}

// The web addresses of a message from LINE's own text of the row (Qt::AccessibleTextRole, LINE
// 26.6+): whole addresses, never cut where LINE wraps the bubble. Links may come as
// <a href='...'>shown text</a>: the href is the address, and a shown text that is only the start
// of it (LINE shortens long ones) is not another link. Mentions (line://) are not web addresses.
inline QStringList messageLinks(const QString &raw)
{
	if (raw.isEmpty())
		return {};
	static const QRegularExpression href(QStringLiteral("href\\s*=\\s*['\"]([^'\"]+)['\"]"),
	                                     QRegularExpression::CaseInsensitiveOption);
	QStringList hrefs;
	for (auto it = href.globalMatch(raw); it.hasNext();) {
		const QString value = QTextDocumentFragment::fromHtml(it.next().captured(1)).toPlainText().trimmed();
		for (const QString &url : webAddresses({ value })) {
			if (!hrefs.contains(url))
				hrefs << url;
		}
	}
	QStringList links = hrefs;
	for (const QString &url : webAddresses({ nativeMessageText(raw) })) {
		const bool part = std::any_of(hrefs.cbegin(), hrefs.cend(), [&url](const QString &h) { return h.startsWith(url); });
		if (!part && !links.contains(url))
			links << url;
	}
	return links;
}

// How a link is offered in the "which link" menu: without "https://" and "www.", long ones cut in
// the middle so the site and the end both stay.
inline QString linkMenuText(const QString &url)
{
	static const QRegularExpression scheme(QStringLiteral("^(?:https?://)?(?:www\\.)?"),
	                                       QRegularExpression::CaseInsensitiveOption);
	QString text = url;
	text.remove(scheme);
	constexpr qsizetype kMax = 70;
	if (text.size() > kMax)
		text = text.left(kMax - 20) + QStringLiteral("…") + text.right(19);
	return text;
}

} // namespace line_a11y
