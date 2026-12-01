#include "a11y_event_filter.h"

#include "a11y_announce.h"
#include "a11y_diagnostics.h"
#include "a11y_log.h"
#include "file_dialog_fill.h"
#include "accessible_list.h"
#include "accessible_quick.h"
#include "accessible_widgets.h"
#include "focus_highlight.h"
#include "full_text_view.h"
#include "line_introspect.h"
#include "qt_signal_utils.h"
#include "text_capture.h"
#include "video_controls.h"

#include <limits>
#include <algorithm>
#include <functional>
#include <memory>

#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEvent>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QScopedValueRollback>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QAccessible>
#include <QtGui/QKeyEvent>
#include <QtGui/QTextBlock>
#include <QtGui/private/qguiapplication_p.h>
#include <QtGui/qpa/qplatformaccessibility.h>
#include <QtGui/qpa/qplatformintegration.h>
#include <QtQuick/QQuickWindow>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QApplication>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QSplitter>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QWidget>

#include <windows.h>

namespace line_a11y {
namespace {

constexpr int kWatchdogIntervalMs = 1000;

// See setMenuRetry(): another try for the menu of a message, for a short while.
std::function<void()> g_menuRetry;
QElapsedTimer g_menuRetrySet;
int g_menusShown = 0;

// LINE's photo / video viewer runs in another process (LineMediaPlayer.exe). When it closes, Windows
// activates whatever window comes next, often another application, not the LINE window it was
// opened from: the user lost their place in the chat. The viewer's bridge remembers LINE's window in
// front when a viewer window appears and brings it back when that window hides.
HWND g_returnWindow = nullptr;

bool isLineWindow(HWND hwnd)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (!pid || pid == GetCurrentProcessId())
		return false;
	const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process)
		return false;
	wchar_t buf[MAX_PATH];
	DWORD n = MAX_PATH;
	const bool ok = QueryFullProcessImageNameW(process, 0, buf, &n);
	CloseHandle(process);
	return ok && QString::fromWCharArray(buf, int(n)).endsWith(QLatin1StringView("\\LINE.exe"), Qt::CaseInsensitive);
}

// The chat and friend lists, where the bridge keeps its own cursor (see LineAccessibleList::moveCursor).
bool isCursorList(const QWidget *w)
{
	return isLineListView(w) && !ancestorInheriting(w, "LcListView")
	    && (ancestorInheriting(w, "MainChatPanel") || ancestorInheriting(w, "MainFriendPanel"));
}

// The photo / video viewer's QQuickWidget (VideoRenderPanelWidget).
bool isVideoWidget(const QWidget *w)
{
	return helperProcessName() == QLatin1StringView("linemediaplayer") && inheritsClass(w, "QQuickWidget");
}

// The lists of a chat's Photos & videos / Links / Files window: LINE gives them no keyboard (the arrows
// did nothing), so the bridge moves its own cursor (LineAccessibleList::moveGridCursor).
bool isContentList(const QWidget *w)
{
	return isLineListView(w) && !ancestorInheriting(w, "LcListView")
	    && (inheritsClass(w->window(), "ContentViewerWindow") || inheritsClass(w->window(), "StickerWindow"));
}

// A sticker (or emoji) in the sticker window's grid (named by stickerName()).
bool isStickerItem(const QWidget *w)
{
	return !stickerName(w).isEmpty();
}

// The arrows in the sticker grid: the nearest sticker that way (Tab still goes one by one).
bool moveInStickerGrid(QWidget *w, int key)
{
	const QPoint from = w->geometry().center();
	QWidget *best = nullptr;
	int bestScore = std::numeric_limits<int>::max();
	for (QWidget *other : w->parentWidget()->findChildren<QWidget *>(Qt::FindDirectChildrenOnly)) {
		if (other == w || !other->isVisible() || !isStickerItem(other))
			continue;
		const QPoint d = other->geometry().center() - from;
		const bool ahead = (key == Qt::Key_Right && d.x() > 4 && qAbs(d.y()) < 8)
		    || (key == Qt::Key_Left && d.x() < -4 && qAbs(d.y()) < 8)
		    || (key == Qt::Key_Down && d.y() > 4) || (key == Qt::Key_Up && d.y() < -4);
		if (!ahead)
			continue;
		// Along the line first, then the closest column.
		const int score = (key == Qt::Key_Up || key == Qt::Key_Down) ? qAbs(d.y()) * 4 + qAbs(d.x()) : qAbs(d.x());
		if (score < bestScore) {
			bestScore = score;
			best = other;
		}
	}
	if (!best)
		return true; // at the edge: stay
	for (QWidget *p = best->parentWidget(); p; p = p->parentWidget()) {
		if (auto *scroll = qobject_cast<QScrollArea *>(p)) {
			scroll->ensureWidgetVisible(best);
			break;
		}
	}
	best->setFocus(Qt::OtherFocusReason);
	return true;
}

// The messages of a chat (not the search bar's suggestion list or the @ mention suggestions, which
// also sit in ChatMessageView).
bool isMessageList(const QWidget *w)
{
	return isLineListView(w) && ancestorInheriting(w, "ChatMessageView") && !ancestorInheriting(w, "SearchDetailPanel")
	    && !ancestorInheriting(w, "LcListView") && !inMentionSuggester(w);
}

// The chat's search bar shows a result ("41/42"): LINE has made the matching message its current row.
bool chatSearchShowsResult(const QWidget *messageList)
{
	QWidget *view = ancestorInheriting(messageList, "ChatMessageView");
	if (!view)
		return false;
	for (QWidget *b : view->findChildren<QWidget *>()) {
		if (b->isVisible() && chatSearchArrow(b) != 0)
			return true;
	}
	return false;
}

bool isViewerWindow(const QWidget *w)
{
	return helperProcessName() == QLatin1StringView("linemediaplayer") && w->isWindow()
	    && (w->windowType() == Qt::Window || w->windowType() == Qt::Dialog);
}

// The viewer's Download button (image://viewer/download.svg): LINE shows it only while the mouse is
// over the picture, so keyboard users press it through the bridge (Ctrl+S, or Save as... in a post's
// menu in Notes). LINE then asks where to save in Windows' Save As dialog.
bool saveViewerMedia(QWidget *viewer)
{
	for (QWidget *button : viewer->findChildren<QWidget *>()) {
		if (inheritsClass(button, "LcButton") && iconSource(button).endsWith(QLatin1StringView("/download.svg"))) {
			// The accessible press skips hidden buttons: emit its clicked() signals as a click does.
			a11yLog("[viewer] save: pressing Download (%s)", button->isVisible() ? "shown" : "hidden");
			QPointer<QWidget> guard(button);
			void *self = button;
			void *args[] = { nullptr, &self };
			emitSignal(button, "clicked()");
			if (guard)
				emitSignal(button, "clicked(LcButton*)", args);
			return true;
		}
	}
	a11yLog("[viewer] save: no Download button");
	return false;
}

// Video transcription in the viewer (Alt+Shift+T there, or asked for from Photos & videos / Notes):
// tells the add-on the video's length; once the add-on asks for the file (it has no cached copy),
// the video is paused and saved into the add-on's folder through the Download button's Save As.
void transcribeViewerVideo(QWidget *viewer)
{
	const int seconds = qRound(viewerVideoSeconds(viewer));
	if (seconds <= 0) {
		requestTranscription(QStringLiteral("notvoice"), -1);
		return;
	}
	pauseViewerVideo(viewer);
	requestTranscription(QStringLiteral("ok"), seconds, QStringLiteral("video"));
	QPointer<QWidget> guard(viewer);
	auto *timer = new QTimer(viewer);
	auto *since = new QElapsedTimer;
	since->start();
	QObject::connect(timer, &QTimer::timeout, viewer, [guard, timer, since] {
		if (!guard || !guard->isVisible() || since->elapsed() > 120000) {
			timer->deleteLater();
			delete since;
			return;
		}
		if (!transcriptionPlayRequested())
			return;
		timer->deleteLater();
		delete since;
		pauseViewerVideo(guard);
		if (transcriptionTarget().isEmpty()) {
			reportFileFetch(false);
			return;
		}
		fillNextFileDialog(transcriptionTarget(), [](bool ok) { reportFileFetch(ok); });
		if (!saveViewerMedia(guard))
			reportFileFetch(false);
	});
	timer->start(100);
}

void viewerShown(QWidget *w)
{
	// "Save as..." chosen in LINE (a post's menu in Notes) just before this window showed: save once
	// the picture or video has loaded.
	QPointer<QWidget> viewer(w);
	for (int delay : { 800, 1600, 2400 }) {
		QTimer::singleShot(delay, w, [viewer] {
			if (!viewer || !viewer->isVisible())
				return;
			QFile request(bridgeDirectory() + QStringLiteral("viewer-save-request"));
			if (!request.open(QIODevice::ReadOnly))
				return;
			const qint64 at = request.readAll().trimmed().toLongLong();
			request.close();
			request.remove();
			if (QDateTime::currentMSecsSinceEpoch() - at < 15000)
				saveViewerMedia(viewer);
		});
	}
	// "Transcribe" on a video in Photos & videos or Notes opened this window: once the video's length
	// shows in the player.
	QFile transcribeRequest(bridgeDirectory() + QStringLiteral("viewer-transcribe-request"));
	if (transcribeRequest.open(QIODevice::ReadOnly)) {
		const qint64 at = transcribeRequest.readAll().trimmed().toLongLong();
		transcribeRequest.close();
		transcribeRequest.remove();
		if (QDateTime::currentMSecsSinceEpoch() - at < 15000) {
			auto tries = std::make_shared<int>(0);
			auto *timer = new QTimer(w);
			QObject::connect(timer, &QTimer::timeout, w, [viewer, timer, tries] {
				if (!viewer || !viewer->isVisible() || ++*tries > 25) {
					timer->deleteLater();
					if (viewer && viewer->isVisible())
						transcribeViewerVideo(viewer); // no video: the add-on says so
					return;
				}
				if (viewerVideoSeconds(viewer) <= 0)
					return;
				timer->deleteLater();
				transcribeViewerVideo(viewer);
			});
			timer->start(200);
		}
	}
	const HWND front = GetForegroundWindow();
	if (front && isLineWindow(front)) {
		g_returnWindow = front;
		a11yLog("[viewer] %s shown over LINE window %p", w->metaObject()->className(), static_cast<void *>(front));
	}
	// A video opened from a note (post) leaves focus on the thumbnail strip, where Space and the arrows
	// do nothing for the video: start on the player (Play / Pause, Position, Playback speed), as a
	// video opened from a chat does. Tried until the window is active and the player shows.
	QPointer<QWidget> window(w);
	for (int delay : { 300, 700, 1200, 2000 }) {
		QTimer::singleShot(delay, w, [window] {
			if (!window || !window->isActiveWindow() || window->property("_lineA11yPlayerFocused").toBool())
				return;
			for (QWidget *video : window->findChildren<QWidget *>()) {
				const QWidget *panel = ancestorInheriting(video, "VideoPlayerPanel");
				if (!isVideoWidget(video) || !video->isVisible() || !panel || !panel->isVisible())
					continue;
				window->setProperty("_lineA11yPlayerFocused", true);
				if (window->focusWidget() != video) {
					a11yLog("[viewer] focus to the video player (was %s)",
					        window->focusWidget() ? window->focusWidget()->metaObject()->className() : "nothing");
					video->setFocus(Qt::OtherFocusReason);
				}
				return;
			}
		});
	}
}

void viewerHidden(QWidget *w)
{
	w->setProperty("_lineA11yPlayerFocused", false);
	const HWND back = g_returnWindow;
	g_returnWindow = nullptr;
	if (!back || !IsWindow(back) || !IsWindowVisible(back))
		return;
	// Windows activates the next window once this one is hidden: give that a moment, then go back
	// to the LINE window the viewer was opened from. Windows may pick another LINE window (the main
	// window, when a video was opened from Notes), which counts as wrong too.
	QTimer::singleShot(100, [back, name = QByteArray(w->metaObject()->className())] {
		const HWND front = GetForegroundWindow();
		if (front == back)
			return;
		const bool ok = SetForegroundWindow(back);
		a11yLog("[viewer] %s hidden: back to LINE window %p (%s)", name.constData(), static_cast<void *>(back),
		        ok ? "done" : "refused");
	});
}

// The window a photo / video was opened from with the keyboard (Notes), until LINE comes back from
// its media viewer (g_mediaReturnLeft: LINE was in the background since).
QPointer<QWidget> g_mediaReturnWindow;
QElapsedTimer g_mediaReturnTimer;
bool g_mediaReturnLeft = false;

// Marks widgets whose focus policy the bridge changed (so it only ever touches those).
constexpr const char *kMadeFocusableProperty = "_lineA11yFocusable";

// Controls LINE only lets the mouse reach: buttons, checkboxes, clickable images and texts.
bool wantsKeyboardFocus(QWidget *w)
{
	// The reply bar's Cancel reply button takes focus on a click only (Qt::ClickFocus).
	const bool clickOnly = w->focusPolicy() == Qt::ClickFocus && w->parentWidget()
	    && inheritsClass(w->parentWidget(), "MessageReplyLayer");
	if (w->isWindow() || (w->focusPolicy() != Qt::NoFocus && !clickOnly))
		return false;
	if (classifyWidget(w) == WidgetKind::Button || classifyWidget(w) == WidgetKind::List)
		return true;
	if (classifyWidget(w) == WidgetKind::Text) {
		QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(w);
		QAccessibleActionInterface *actions = iface ? iface->actionInterface() : nullptr;
		return actions && actions->actionNames().contains(QAccessibleActionInterface::pressAction());
	}
	return false;
}

// The same control twice: LINE nests a button in a button (the chat list's show / hide arrow) or lays
// equal buttons over each other (the chat list's ad). Only the outer / first one becomes a Tab stop.
bool duplicatesTabStop(QWidget *w)
{
	auto nameOf = [](QWidget *o) {
		QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(o);
		return iface ? iface->text(QAccessible::Name) : QString();
	};
	const QString name = nameOf(w);
	if (name.isEmpty())
		return false;
	for (QWidget *p = w->parentWidget(); p && !p->isWindow(); p = p->parentWidget()) {
		if (classifyWidget(p) == WidgetKind::Button && nameOf(p) == name)
			return true;
	}
	// A small arrow LINE lays over its own combo box (Create OpenChat's category): the combo box is the stop.
	const QRect rect(w->mapTo(w->window(), QPoint()), w->size());
	for (QComboBox *box : w->window()->findChildren<QComboBox *>()) {
		if (box->isVisible() && QRect(box->mapTo(w->window(), QPoint()), box->size()).contains(rect))
			return true;
	}
	QWidget *parent = w->parentWidget();
	if (!parent)
		return false;
	for (QObject *o : parent->children()) {
		if (o == w)
			break;
		auto *sibling = qobject_cast<QWidget *>(o);
		if (sibling && !sibling->isWindow() && sibling->geometry() == w->geometry()
		    && (sibling->property(kMadeFocusableProperty).toBool() || wantsKeyboardFocus(sibling)) && nameOf(sibling) == name)
			return true;
	}
	return false;
}

bool makeFocusable(QWidget *w)
{
	if (inMentionSuggester(w))
		return false;
	// The chat header's member count: the chat name stop says it (and opens the same member list).
	// Checked again later: the text can turn into a count after the widget was made focusable.
	if (isChatHeaderMemberCount(w)) {
		if (!w->property(kMadeFocusableProperty).toBool())
			return false;
		w->setFocusPolicy(Qt::NoFocus);
		w->setProperty(kMadeFocusableProperty, false);
		return true;
	}
	if (w->property(kMadeFocusableProperty).toBool() || !wantsKeyboardFocus(w) || duplicatesTabStop(w))
		return false;
	// The sticker window's hover copy of a sticker (a click on it sends): the sticker is the stop.
	if (inheritsClass(w, "AnimatedSticker") && inheritsClass(w->window(), "StickerWindow"))
		return false;
	// TabFocus only: clicking does not move focus, so mouse users see no difference (a control that
	// took focus on a click keeps doing so).
	w->setFocusPolicy(Qt::FocusPolicy(w->focusPolicy() | Qt::TabFocus));
	w->setProperty(kMadeFocusableProperty, true);
	return true;
}

// The base name of an LcButton's icon ("image://main/sorting.svg" -> "sorting").
QString iconBaseName(const QWidget *w)
{
	QString icon = iconSource(w);
	if (const qsizetype slash = icon.lastIndexOf(u'/'); slash >= 0)
		icon = icon.mid(slash + 1);
	if (const qsizetype dot = icon.lastIndexOf(u'.'); dot > 0)
		icon.truncate(dot);
	return icon;
}

bool isChatSortButton(const QWidget *w)
{
	return inheritsClass(w, "LcButton") && ancestorInheriting(w, "MainChatPanel")
	    && iconBaseName(w) == QLatin1String("sorting");
}

// `w`'s child widgets in reading order. A splitter's panes are in display order, which is not their
// creation order: the open chat's splitter creates the message input before the message list above it.
QList<QWidget *> childWidgetsInOrder(QWidget *w)
{
	QList<QWidget *> children;
	if (auto *splitter = qobject_cast<QSplitter *>(w)) {
		for (int i = 0; i < splitter->count(); ++i)
			children << splitter->widget(i);
	}
	for (QObject *child : w->children()) {
		if (child->isWidgetType() && !children.contains(static_cast<QWidget *>(child)))
			children << static_cast<QWidget *>(child);
	}
	return children;
}

void collectTabStops(QWidget *w, QList<QWidget *> &content, QList<QWidget *> &titleBar, bool inTitleBar)
{
	inTitleBar = inTitleBar || inheritsClass(w, "LcTitleBar");
	for (QWidget *c : childWidgetsInOrder(w)) {
		if (c->isWindow() || inMentionSuggester(c))
			continue;
		QList<QWidget *> &stops = inTitleBar ? titleBar : content;
		const qsizetype first = stops.size();
		if (c->focusPolicy() & Qt::TabFocus)
			stops << c;
		// A text field's own children (clear / show-password buttons) follow the field.
		collectTabStops(c, content, titleBar, inTitleBar);
		// The message input bar: from the message input (reached from the message list above it)
		// out through its buttons, nearest first (stickers ... attach file).
		if (inheritsClass(c, "MessageInputPanel"))
			std::reverse(stops.begin() + first, stops.end());
		// The selection bar under Photos & videos was created right to left: read it like the screen
		// ("2 selected", Share, Send to Keep Memo, Download, Cancel).
		if (inheritsClass(c, "LcImage") && ancestorInheriting(c, "MediaListPanel"))
			std::stable_sort(stops.begin() + first, stops.end(), [c](QWidget *a, QWidget *b) {
				return a->mapTo(c, QPoint(0, 0)).x() < b->mapTo(c, QPoint(0, 0)).x();
			});
		// The open chat's note banner and the buttons over the messages come before the message
		// list, which leads on to the message input (user request). The reply bar (Go to the
		// original message, Cancel reply) sits between the list and the input it belongs to.
		if (inheritsClass(c, "ChatMessageView"))
			std::stable_partition(stops.begin() + first, stops.end(), [](QWidget *stop) {
				return (!isLineListView(stop) || ancestorInheriting(stop, "LcListView"))
				    && !ancestorInheriting(stop, "MessageReplyLayer");
			});
		// The chat list panel: its buttons (show / hide, create chat, the ad) first, then Sort right
		// before the search field, and the chat list, which leads on to the open chat (user requests).
		if (inheritsClass(c, "MainChatPanel")) {
			auto rank = [](QWidget *stop) {
				if (isLineListView(stop) && !ancestorInheriting(stop, "LcListView"))
					return 3;
				if (inheritsClass(stop, "QLineEdit") || ancestorInheriting(stop, "QLineEdit"))
					return 2;
				return isChatSortButton(stop) ? 1 : 0;
			};
			std::stable_sort(stops.begin() + first, stops.end(),
			                 [&rank](QWidget *a, QWidget *b) { return rank(a) < rank(b); });
		}
	}
}

// Call windows (VoiceCallWindow) have no LcTitleBar: close, pin and settings are plain buttons
// along the top, created before the call controls. Order them like the screen instead: the call
// controls row by row, left to right (microphone, its options, video, speaker, its options, then
// End call below), and the buttons along the top edge last.
void orderCallWindowStops(QWidget *window, QList<QWidget *> &content, QList<QWidget *> &titleBar)
{
	if (!inheritsClass(window, "CallWindow"))
		return;
	const auto top = [window](QWidget *w) { return w->mapTo(window, QPoint(0, 0)).y(); };
	const auto centreX = [window](QWidget *w) { return w->mapTo(window, QPoint(w->width() / 2, 0)).x(); };
	QList<QWidget *> controls;
	for (QWidget *w : std::as_const(content)) {
		if (top(w) < 40)
			titleBar << w;
		else
			controls << w;
	}
	std::stable_sort(controls.begin(), controls.end(), [&top](QWidget *a, QWidget *b) { return top(a) < top(b); });
	// Rows: an options arrow sits in the lower corner of its button, 46 px below its top.
	content.clear();
	for (qsizetype start = 0; start < controls.size();) {
		qsizetype end = start + 1;
		while (end < controls.size() && top(controls[end]) < top(controls[start]) + 60)
			++end;
		QList<QWidget *> row = controls.mid(start, end - start);
		std::stable_sort(row.begin(), row.end(), [&centreX](QWidget *a, QWidget *b) { return centreX(a) < centreX(b); });
		content << row;
		start = end;
	}
}

// Qt's focus chain follows widget creation order, which in LINE puts title-bar buttons in the
// middle of a window. Order Tab stops like the widget tree (LINE's panels are built in reading
// order), with the window's title bar last.
void orderTabStops(QWidget *window)
{
	QList<QWidget *> content, titleBar;
	collectTabStops(window, content, titleBar, false);
	orderCallWindowStops(window, content, titleBar);
	// The chat folder tabs (All / Friends / Groups / ...) sit in the title bar but filter the chat
	// list: they go before the chat list's Sort button and search field (user requests).
	auto search = std::find_if(content.begin(), content.end(), [](QWidget *stop) { return isChatSortButton(stop); });
	if (search == content.end())
		search = std::find_if(content.begin(), content.end(), [](QWidget *stop) {
			return inheritsClass(stop, "QLineEdit") && ancestorInheriting(stop, "MainChatPanel");
		});
	if (search != content.end()) {
		QList<QWidget *> folders;
		titleBar.removeIf([&folders](QWidget *stop) {
			if (!ancestorInheriting(stop, "TabBar"))
				return false;
			// The scroll area holding the tabs would be a nameless stop before them.
			if (inheritsClass(stop, "LcScrollArea"))
				stop->setFocusPolicy(Qt::NoFocus);
			else
				folders << stop;
			return true;
		});
		const qsizetype at = search - content.begin();
		for (qsizetype i = 0; i < folders.size(); ++i)
			content.insert(at + i, folders.at(i));
	}
	// While replying: the message list, the reply bar (Go to the original message, Cancel reply),
	// then the message input it belongs to.
	auto lastReplyStop = std::find_if(content.rbegin(), content.rend(), [](QWidget *stop) {
		return ancestorInheriting(stop, "MessageReplyLayer") != nullptr;
	});
	auto input = std::find_if(content.begin(), content.end(), [](QWidget *stop) { return isMessageInput(stop); });
	if (lastReplyStop != content.rend() && input != content.end()) {
		QWidget *field = *input;
		QWidget *replyStop = *lastReplyStop;
		content.erase(input);
		const qsizetype after = content.indexOf(replyStop);
		content.insert(after + 1, field);
	}
	const QList<QWidget *> order = content + titleBar;
	for (qsizetype i = 1; i < order.size(); ++i)
		QWidget::setTabOrder(order[i - 1], order[i]);
}

// Makes the mouse-only controls in `root` focusable; re-orders the window's Tab stops when
// anything changed.
void makeFocusableIn(QWidget *root)
{
	bool changed = makeFocusable(root);
	for (QWidget *w : root->findChildren<QWidget *>())
		changed = makeFocusable(w) || changed;
	if (changed && root->window())
		orderTabStops(root->window());
}

// Stable, language-independent tags for the NVDA add-on's commands. Qt's UIA AutomationId is the
// widget's objectName (LINE leaves these empty), e.g. "lineMR_gnb-chat", "lineMR_list_messages".
QString tagFor(QWidget *w)
{
	if (isLineListView(w)) {
		// Lists inside a row (photo grids in a message) are part of that row.
		if (ancestorInheriting(w, "LcListView"))
			return QString();
		if (isMessageList(w))
			return QStringLiteral("list_messages");
		if (ancestorInheriting(w, "MainChatPanel"))
			return QStringLiteral("list_chats");
		if (ancestorInheriting(w, "MainFriendPanel"))
			return QStringLiteral("list_friends");
		return QString();
	}
	if (isMessageInput(w))
		return QStringLiteral("input_message");
	// The search boxes above the chat and friend lists (the add-on's Alt+F).
	if (qobject_cast<const QLineEdit *>(w) && inheritsClass(w, "LcTextField")) {
		if (ancestorInheriting(w, "MainChatPanel"))
			return QStringLiteral("search_chats");
		if (ancestorInheriting(w, "MainFriendPanel"))
			return QStringLiteral("search_friends");
		// The search bar of the open chat (the add-on reads the result LINE moves to).
		if (ancestorInheriting(w, "ChatMessageView"))
			return QStringLiteral("search_messages");
	}
	if (const int arrow = chatSearchArrow(w); arrow != 0)
		return arrow < 0 ? QStringLiteral("search_previous") : QStringLiteral("search_next");
	if (inheritsClass(w, "LcButton")) {
		const QString icon = iconBaseName(w);
		if (icon.startsWith(QLatin1String("gnb")) || icon.startsWith(QLatin1String("chatroom-")))
			return icon;
		// Call windows (VoiceCallWindow): the add-on's answer / hang-up commands press these.
		if (icon == QLatin1String("call_end_bt") || icon == QLatin1String("call-end-icon") || icon == QLatin1String("hangup"))
			return QStringLiteral("call-end");
		if (icon == QLatin1String("btn_call_answer"))
			return QStringLiteral("call-answer");
	}
	return QString();
}

// LINE's combo boxes (Settings: language, font, lock delay) have no name; their label is the
// LcText right above them.
void labelComboBox(QWidget *box)
{
	if (!inheritsClass(box, "QComboBox") || !box->accessibleName().isEmpty() || !box->isVisible())
		return;
	// Create OpenChat draws "หมวดหมู่" (Category) and the value over its combo box: the text at the left.
	const QRect boxRect(box->mapTo(box->window(), QPoint()), box->size());
	QWidget *inside = nullptr;
	for (QWidget *t : box->window()->findChildren<QWidget *>()) {
		if (!inheritsClass(t, "LcText") || !t->isVisible())
			continue;
		const QRect r(t->mapTo(box->window(), QPoint()), t->size());
		if (boxRect.contains(r.center()) && (!inside || r.left() < inside->mapTo(box->window(), QPoint()).x()))
			inside = t;
	}
	const QString insideText = inside ? extractLcTextString(inside) : QString();
	if (!insideText.isEmpty() && insideText != cleanText(static_cast<QComboBox *>(box)->currentText()))
		box->setAccessibleName(insideText);
	else if (const QString text = labelAboveText(box); !text.isEmpty())
		box->setAccessibleName(text);
	else if (const QString text = nearbyLabelText(box); !text.isEmpty())
		box->setAccessibleName(text);
	// The text profile editor's font list has no label at all.
	else if (inheritsClass(box->window(), "CustomProfileEditorWindow"))
		box->setAccessibleName(label("Font"));
}

void tagWidget(QWidget *w)
{
	if (inMentionSuggester(w))
		return;
	labelComboBox(w);
	// The text profile editor's colour swatches sit in a scroll area that would be a nameless stop.
	if (inheritsClass(w, "LcScrollArea") && inheritsClass(w->window(), "CustomProfileEditorWindow"))
		w->setFocusPolicy(Qt::NoFocus);
	if (!w->objectName().isEmpty())
		return;
	if (const QString tag = tagFor(w); !tag.isEmpty())
		w->setObjectName(QStringLiteral("lineMR_") + tag);
}

void tagWidgetsIn(QWidget *root)
{
	tagWidget(root);
	for (QWidget *w : root->findChildren<QWidget *>())
		tagWidget(w);
}

bool isActivationKey(const QKeyEvent *e)
{
	if (e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
		return false;
	return e->key() == Qt::Key_Space || e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter;
}

// First Tab stop of `window`'s content (title bar excluded) that can take focus now.
QWidget *firstContentTabStop(QWidget *window)
{
	QList<QWidget *> content, titleBar;
	collectTabStops(window, content, titleBar, false);
	orderCallWindowStops(window, content, titleBar);
	for (QWidget *w : content) {
		if (w->isVisible() && w->isEnabled())
			return w;
	}
	return nullptr;
}

// ---- Pages opened by a press ---------------------------------------------------------------------
//
// A press that opens a panel inside the window (profile, settings page, search) leaves focus on the
// pressed control, so NVDA says nothing about the new page. Panels shown shortly after a press are
// remembered, and focus moves to the first control of the outermost one.

QPointer<QWidget> g_pressed;
QElapsedTimer g_pressTimer;
QPointer<QWidget> g_newContent;

bool pressIsRecent()
{
	return g_pressed && g_pressTimer.isValid() && g_pressTimer.elapsed() < 1500;
}

// The last context menu item press, and the window it opened.
QElapsedTimer g_menuPressTimer;
QPointer<QWidget> g_windowAfterMenu;
// The same for a Qt Quick window (Create chat -> the friend picker).
QPointer<QQuickWindow> g_quickWindowAfterMenu;
// The pressed menu item was one of a set of options (Sort: Time received / Unread).
bool g_menuOptionPressed = false;
// "Reply" was pressed: the message input gets focus after the menu closes.
bool g_replyMenuPressed = false;
// Enter in the chat list or "Reply": for 3 s the user is going to the message input. Focus moving
// there is not LINE pulling the user out of a list, and LINE moving focus into the messages (once
// the chat has loaded) is sent on to the input. Tab, Escape, a click or an accessibility action
// cancel it.
QElapsedTimer g_editorFocusTimer;
QElapsedTimer g_chatOpenTimer;
QPointer<QWidget> g_chatOpenWindow;
// Shift+Enter in the chat list: the row menu's "Open in new window" is pressed for the user (the press
// would otherwise end the way to the message input).
QElapsedTimer g_chatWindowByKey;
bool g_openingChatByEnter = false;

bool editorFocusPending()
{
	return g_editorFocusTimer.isValid() && g_editorFocusTimer.elapsed() < 3000;
}

bool menuPressIsRecent()
{
	return g_menuPressTimer.isValid() && g_menuPressTimer.elapsed() < 3000;
}

void noteShownAfterPress(QWidget *w)
{
	QWidget *pressed = g_pressed;
	if (w->isWindow() || w->window() != pressed->window() || w == pressed || w->isAncestorOf(pressed)
	    || pressed->isAncestorOf(w) || w->width() < 80 || w->height() < 40 || ancestorInheriting(w, "LcTitleBar"))
		return;
	if (g_newContent && (g_newContent == w || g_newContent->isAncestorOf(w)))
		return;
	if (!g_newContent || w->isAncestorOf(g_newContent))
		g_newContent = w;
}

void moveFocusToNewContent()
{
	QWidget *content = g_newContent;
	g_newContent = nullptr;
	if (!content || !content->isVisible() || !content->window()->isActiveWindow())
		return;
	QWidget *focus = QApplication::focusWidget();
	if (focus && content->isAncestorOf(focus))
		return;
	// When the pressed control went away with the old page (Create OpenChat's ต่อไป), Qt moved focus
	// to the next stop, often the title bar's Close: that was not on purpose.
	const bool movedByQt = (g_pressed && !g_pressed->isVisible()) || (focus && ancestorInheriting(focus, "LcTitleBar"));
	if (focus && focus->isVisible() && focus != g_pressed.data() && !focus->isAncestorOf(content) && !movedByQt)
		return; // LINE (or the user) already put focus somewhere on purpose
	QList<QWidget *> stops, titleBar;
	collectTabStops(content, stops, titleBar, false);
	// A page built around a list (friends, chats, search results) starts in the list.
	std::stable_partition(stops.begin(), stops.end(), [](QWidget *stop) { return isLineListView(stop); });
	// A form page (Create OpenChat's nickname) starts in its text field, whose description tells what
	// the page is for; the picture buttons come first in the Tab order.
	if (inheritsClass(content, "PagePanel"))
		std::stable_partition(stops.begin(), stops.end(), [](QWidget *stop) { return isLineInputWidget(stop); });
	for (QWidget *stop : std::as_const(stops) + titleBar) {
		if (stop->isVisible() && stop->isEnabled()) {
			static int logged = 0;
			if (logged++ < 10)
				a11yLog("[keyboard] new %s after a press: focus to %s", content->metaObject()->className(),
				        stop->metaObject()->className());
			stop->setFocus(Qt::TabFocusReason);
			return;
		}
	}
}

void pressWithKeyboard(QWidget *w)
{
	QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(w);
	QAccessibleActionInterface *actions = iface ? iface->actionInterface() : nullptr;
	if (!actions)
		return;
	actions->doAction(QAccessibleActionInterface::pressAction()); // also notes the press
	// When the press switches the view (e.g. "Log in with smartphone >" swaps the login panel),
	// the pressed control disappears and Qt hands focus to whatever follows it in the chain.
	// Start at the top of the new view instead.
	QPointer<QWidget> pressed(w);
	QPointer<QWidget> window(w->window());
	QTimer::singleShot(200, window, [pressed, window] {
		if (!window || !window->isActiveWindow() || (pressed && pressed->isVisible()))
			return;
		if (g_newContent && g_newContent->isVisible() && g_newContent->window() == window)
			return; // moveFocusToNewContent() starts at the new page's own first control
		if (QWidget *first = firstContentTabStop(window))
			first->setFocus(Qt::TabFocusReason);
	});
}

bool isListNavigationKey(int key)
{
	switch (key) {
	case Qt::Key_Up:
	case Qt::Key_Down:
	case Qt::Key_PageUp:
	case Qt::Key_PageDown:
	case Qt::Key_Home:
	case Qt::Key_End:
		return true;
	default:
		return false;
	}
}

// The message input of the chat shown in `window`, if any.
QWidget *messageInputIn(QWidget *window)
{
	for (QWidget *w : window->findChildren<QWidget *>()) {
		if (isMessageInput(w) && w->isVisible())
			return w;
	}
	return nullptr;
}

// In the open chat Tab / Shift+Tab go message list, (while replying) Go to the original message
// and Cancel reply, message input, then the message bar's buttons. LINE moves focus in the open
// chat itself on Tab (the reply bar's buttons went straight to the input, and its changing order
// could put the message bar's buttons between the messages and the input), so the bridge does it.
// Null when `w` is not one of these or the move leaves them (Shift+Tab from the list).
QWidget *chatTabTarget(QWidget *w, bool backward)
{
	QWidget *bar = nullptr;
	for (QWidget *candidate : w->window()->findChildren<QWidget *>()) {
		if (inheritsClass(candidate, "MessageReplyLayer") && candidate->isVisible()) {
			bar = candidate;
			break;
		}
	}
	QList<QWidget *> stops;
	for (QWidget *view : w->window()->findChildren<QWidget *>()) {
		if (isMessageList(view) && view->isVisible()) {
			stops << view;
			break;
		}
	}
	for (QObject *child : bar ? bar->children() : QObjectList()) {
		auto *stop = qobject_cast<QWidget *>(child);
		if (stop && stop->isVisible() && stop->isEnabled() && (stop->focusPolicy() & Qt::TabFocus))
			stops << stop;
	}
	if (QWidget *input = messageInputIn(w->window()); input && input->isEnabled())
		stops << input;
	if (stops.isEmpty() || !isMessageList(stops.first()) || !isMessageInput(stops.last()))
		return nullptr; // not a chat with both
	QWidget *input = stops.last();
	const qsizetype at = stops.indexOf(w);
	// After the input: the message bar's buttons (Stickers ...), as without the reply bar. LINE's
	// own Tab from the input went back to Cancel reply, and Shift+Tab from Stickers skipped the input.
	QWidget *afterInput = nullptr;
	for (QWidget *c = input->nextInFocusChain(); c && c != input; c = c->nextInFocusChain()) {
		if (c->window() == w->window() && c->isVisible() && c->isEnabled() && (c->focusPolicy() & Qt::TabFocus)
		    && !input->isAncestorOf(c) && !(bar && bar->isAncestorOf(c)) && c != stops.first()) {
			afterInput = c;
			break;
		}
	}
	if (w == input && !backward)
		return afterInput;
	if (w == afterInput && backward)
		return input;
	const qsizetype next = backward ? at - 1 : at + 1;
	if (at < 0 || next < 0 || next >= stops.size())
		return nullptr;
	return stops.at(next);
}

// Enter in the chat list / Reply: focus the message input, waiting up to 0.8 s for it to appear.
void focusMessageEditor(QPointer<QWidget> window, int attempts = 8)
{
	if (!editorFocusPending() || !window || !window->isVisible())
		return;
	// A window LINE is still activating (a chat opened in its own window) gets a few more tries.
	if (QWidget *input = messageInputIn(window); input && input->isEnabled() && window->isActiveWindow()) {
		input->setFocus(Qt::OtherFocusReason);
		static int logged = 0;
		if (logged++ < 10)
			a11yLog("[keyboard] to the message input, focus=%d", input->hasFocus());
		return;
	}
	if (attempts > 0)
		QTimer::singleShot(100, window, [window, attempts] { focusMessageEditor(window, attempts - 1); });
}

// Inside the chat shown on the right: its message view, header or message input (which LINE
// places outside ChatMessagePanel in group chats).
bool isInOpenChat(const QWidget *w)
{
	return isMessageInput(w) || inheritsAnyClass(w, { "ChatMessageView", "ChatMessagePanel" })
	    || ancestorInheriting(w, "ChatMessagePanel") || ancestorInheriting(w, "ChatMessageView")
	    || ancestorInheriting(w, "BaseChatPanel");
}

// ---- Context menus (LcContextMenu) --------------------------------------------------------------
//
// LINE's context menus (Applications key / right click) are mouse-only: no item takes focus, so
// NVDA hears nothing and the arrows do nothing. The bridge focuses the first item when a menu
// opens; Up/Down/Home/End move between items, Enter/Space press, Escape closes.

bool isContextMenu(const QWidget *w)
{
	return inheritsClass(w, "LcContextMenu");
}

bool isContextMenuItem(const QWidget *w)
{
	return inheritsAnyClass(w, { "LcContextMenuItem", "LcCheckableContextMenuItem", "LcCheckboxContextMenuItem" })
	    || isExtraMenuItem(w);
}

QWidget *contextMenuOf(QWidget *w)
{
	if (!w)
		return nullptr;
	return isContextMenu(w) ? w : ancestorInheriting(w, "LcContextMenu");
}

// The menu's usable items, top to bottom (items of a sub-menu belong to that sub-menu).
QList<QWidget *> menuItems(QWidget *menu)
{
	QList<QWidget *> items;
	for (QWidget *w : menu->findChildren<QWidget *>()) {
		if (isContextMenuItem(w) && w->isVisible() && w->isEnabled() && contextMenuOf(w->parentWidget()) == menu)
			items << w;
	}
	std::stable_sort(items.begin(), items.end(), [menu](QWidget *a, QWidget *b) {
		return a->mapTo(menu, QPoint(0, 0)).y() < b->mapTo(menu, QPoint(0, 0)).y();
	});
	return items;
}

void logMenu(QWidget *menu)
{
	static int logged = 0;
	if (logged++ >= 5)
		return;
	QWidget *popup = QApplication::activePopupWidget();
	a11yLog("[menu] %s shown: window=%d flags=0x%x active=%d popup=%s", menu->metaObject()->className(),
	        int(menu->isWindow()), unsigned(menu->window()->windowFlags()), int(menu->window()->isActiveWindow()),
	        popup ? popup->metaObject()->className() : "-");
	for (QWidget *item : menuItems(menu)) {
		QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(item);
		a11yLog("[menu]   %s \"%s\" clicked()=%d triggered()=%d", item->metaObject()->className(),
		        iface ? qUtf8Printable(iface->text(QAccessible::Name)) : "", int(isSignalConnected(item, "clicked()")),
		        int(isSignalConnected(item, "triggered()")));
	}
}

void focusMenuItem(QWidget *item)
{
	if (!item)
		return;
	if (item->focusPolicy() == Qt::NoFocus)
		item->setFocusPolicy(Qt::TabFocus);
	QWidget *window = item->window();
	// A popup gets the keyboard without being activated; other menu windows must be activated.
	if (!window->isActiveWindow() && window->windowType() != Qt::Popup)
		window->activateWindow();
	item->setFocus(Qt::PopupFocusReason);
}

// Moves focus within `menu` by key (Up/Down wrap around, Home/End go to the ends).
void moveInMenu(QWidget *menu, int key)
{
	const QList<QWidget *> items = menuItems(menu);
	if (items.isEmpty())
		return;
	qsizetype i = items.indexOf(QApplication::focusWidget());
	if (key == Qt::Key_Home || (i < 0 && key == Qt::Key_Down))
		i = 0;
	else if (key == Qt::Key_End || (i < 0 && key == Qt::Key_Up))
		i = items.size() - 1;
	else if (key == Qt::Key_Down)
		i = (i + 1) % items.size();
	else if (key == Qt::Key_Up)
		i = (i + items.size() - 1) % items.size();
	focusMenuItem(items[i]);
}

void pressMenuItem(QWidget *item)
{
	QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(item);
	if (QAccessibleActionInterface *actions = iface ? iface->actionInterface() : nullptr)
		actions->doAction(QAccessibleActionInterface::pressAction()); // also closes the menu
}

// Is `menu` the chat background's menu (Select all / Set wallpaper), not a message's? LINE shows it
// when a right click misses the part of a message it reacts to.
bool isChatBackgroundMenu(QWidget *menu)
{
	// "Set wallpaper" in the languages LINE offers.
	static const QStringList kWallpaper = { QStringLiteral("วอลล์เปเปอร์"), QStringLiteral("wallpaper"),
		                                    QStringLiteral("壁紙"), QStringLiteral("壁纸"), QStringLiteral("桌布"),
		                                    QStringLiteral("背景") };
	// Select all / Set wallpaper. A photo's menu has "Use as wallpaper" too, among many other items.
	const QList<QWidget *> items = menu ? menuItems(menu) : QList<QWidget *>();
	if (items.isEmpty() || items.size() > 2)
		return false;
	for (QWidget *item : items) {
		QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(item);
		const QString name = iface ? iface->text(QAccessible::Name) : QString();
		for (const QString &word : kWallpaper) {
			if (name.contains(word, Qt::CaseInsensitive))
				return true;
		}
	}
	return false;
}

// ---- Call windows --------------------------------------------------------------------------------

bool isCallWindow(const QWidget *w)
{
	const QLatin1StringView cls(w->metaObject()->className());
	return cls.contains(QLatin1StringView("Call"), Qt::CaseInsensitive)
	    || cls.contains(QLatin1StringView("Voip"), Qt::CaseInsensitive);
}

void windowShown(QWidget *w)
{
	static QSet<QByteArray> loggedClasses;
	const QByteArray cls = w->metaObject()->className();
	if (!loggedClasses.contains(cls)) {
		loggedClasses.insert(cls);
		a11yLog("[window] first %s shown: flags=0x%x active=%d", cls.constData(), unsigned(w->windowFlags()),
		        int(w->isActiveWindow()));
	}
	// LineCall stacks identical one-button alerts ("No camera found ...", 8 at once seen in a video
	// call): each OK closed one, so the button seemed broken. A copy of an alert that is already shown
	// is closed with its own OK.
	if (inheritsClass(w, "AlertWindow")) {
		QPointer<QWidget> alert(w);
		QTimer::singleShot(300, w, [alert] {
			auto textOf = [](QWidget *window) {
				QStringList texts;
				for (QWidget *t : window->findChildren<QWidget *>()) {
					if (t->isVisible() && inheritsClass(t, "LcText"))
						texts << extractLcTextString(t);
				}
				return texts.join(QLatin1Char('\n'));
			};
			if (!alert || !alert->isVisible())
				return;
			QList<QWidget *> buttons;
			for (QWidget *b : alert->findChildren<QWidget *>()) {
				if (b->isVisible() && inheritsClass(b, "LcButton") && !b->property("source").toString().contains(QLatin1StringView("system")))
					buttons << b;
			}
			const QString text = textOf(alert);
			if (buttons.size() != 1 || text.isEmpty())
				return;
			for (QWidget *other : QApplication::topLevelWidgets()) {
				if (other == alert || !other->isVisible() || !inheritsClass(other, "AlertWindow") || textOf(other) != text)
					continue;
				a11yLog("[window] closed a duplicate alert");
				if (QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(buttons.first()))
					if (QAccessibleActionInterface *action = iface->actionInterface())
						action->doAction(QAccessibleActionInterface::pressAction());
				return;
			}
		});
	}
	if (inheritsClass(w, "StickerWindow")) {
		QPointer<QWidget> window(w);
		QTimer::singleShot(500, w, [window] {
			if (window)
				refreshStickerPackageNames(window);
		});
	}
	// A long message's full text ("See more"): one list row, read in one go. A text view laid over
	// it reads by line like Notepad (full_text_view.h); while LINE keeps painting, try again, then
	// start on the text row (the first row is a blank spacer).
	if (inheritsClass(w, "ChatDetailTextMessageWindow")) {
		QPointer<QWidget> window(w);
		auto attach = std::make_shared<std::function<void(int)>>();
		*attach = [window, attach](int tries) {
			if (!window || !window->isVisible() || attachFullTextView(window))
				return;
			if (tries > 0) {
				QTimer::singleShot(300, window, [attach, tries] { (*attach)(tries - 1); });
				return;
			}
			for (auto *view : window->findChildren<QAbstractItemView *>()) {
				auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(view));
				if (!list || !view->isVisible())
					continue;
				if (!window->isActiveWindow())
					window->activateWindow();
				view->setFocus(Qt::OtherFocusReason);
				list->focusEdgeRow(false);
				break;
			}
		};
		QTimer::singleShot(300, w, [attach] { (*attach)(5); });
	}
	if (!isCallWindow(w))
		return;
	// The call window is checked from this dump (an incoming call cannot be produced on demand).
	QPointer<QWidget> window(w);
	QTimer::singleShot(1500, w, [window] {
		if (!window || !window->isVisible())
			return;
		writeWindowDump(window, QStringLiteral("call-window.txt"));
		// LINE may show the incoming-call window without activating it, so focus never gets there.
		if (!window->isActiveWindow()) {
			const QString text = cleanText(capturedTextInReadingOrder(captureWidgetText(window, true)));
			a11yLog("[call] %s not active; announcing %d chars", window->metaObject()->className(), int(text.size()));
			announce(window, text, true);
		}
	});
}

// Up / Down in the message input while LINE shows sticker suggestions for the text (StickerSuggester
// above the input): moves the caret by a line itself (Shift selects), also nowhere at the first / last
// line, since LINE would move focus into the suggestions (not made accessible yet). False if no
// suggestions show, so the key goes to the input as usual.
bool moveCaretPastStickerSuggester(QWidget *input, const QKeyEvent *key)
{
	auto *edit = qobject_cast<QTextEdit *>(input);
	if (!edit)
		return false;
	bool suggesting = false;
	for (QWidget *c : input->window()->findChildren<QWidget *>()) {
		if (inheritsClass(c, "StickerSuggester") && c->isVisible()) {
			suggesting = true;
			break;
		}
	}
	if (!suggesting)
		return false;
	edit->moveCursor(key->key() == Qt::Key_Up ? QTextCursor::Up : QTextCursor::Down,
	                 key->modifiers() & Qt::ShiftModifier ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor);
	static int logged = 0;
	if (logged++ < 3)
		a11yLog("[keyboard] caret moved past LINE's sticker suggestions (key 0x%x)", key->key());
	return true;
}

class A11yEventFilter;
A11yEventFilter *g_filter = nullptr;

class A11yEventFilter : public QObject {
public:
	// An accessibility action (UIA SetFocus / Invoke, e.g. Alt+M): the user goes there on purpose.
	void endBrowsing()
	{
		m_browsingList = nullptr;
		g_editorFocusTimer.invalidate();
	}
	bool browsing(const QWidget *list) const
	{
		return list && m_browsingList.data() == list && m_listKeyTimer.isValid() && m_listKeyTimer.elapsed() < 5000;
	}

	// LINE is pulling focus into the open chat while the user browses a list (the bridge sends
	// it back right away): such focus changes are not announced.
	bool suppressFocusOn(const QWidget *w) const
	{
		if (inMentionSuggester(w))
			return false;
		return m_browsingList && w != m_browsingList.data() && m_listKeyTimer.isValid()
		    && m_listKeyTimer.elapsed() < 5000 && isInOpenChat(w);
	}

	explicit A11yEventFilter(QObject *parent)
		: QObject(parent)
	{
		auto *watchdog = new QTimer(this);
		connect(watchdog, &QTimer::timeout, this, [this] { watchdogTick(); });
		watchdog->start(kWatchdogIntervalMs);
		// LINE installs its no-op handler during start-up; catch it quickly.
		for (int delay : { 0, 100, 250, 500, 2000 })
			QTimer::singleShot(delay, this, [] { enforceAccessibilityHandler("startup"); });
	}

	bool eventFilter(QObject *watched, QEvent *event) override
	{
		switch (event->type()) {
		case QEvent::WindowActivate:
			enforceAccessibilityHandler("WindowActivate");
			break;
		case QEvent::FocusIn:
			enforceAccessibilityHandler("FocusIn");
			break;
		case QEvent::ApplicationStateChange:
			if (g_mediaReturnWindow && static_cast<QApplicationStateChangeEvent *>(event)->applicationState() != Qt::ApplicationActive)
				g_mediaReturnLeft = true;
			break;
		default:
			break;
		}
		if (!watched->isWidgetType()) {
			if (isQuickWindow(watched)) {
				auto *window = static_cast<QQuickWindow *>(watched);
				if (event->type() == QEvent::Show) {
					if (menuPressIsRecent()) {
						a11yLog("[menu] after the press: %s shown", window->metaObject()->className());
						g_quickWindowAfterMenu = window;
					}
					quickWindowShown(window);
				}
				else if (event->type() == QEvent::KeyPress) {
					auto *key = static_cast<QKeyEvent *>(event);
					// Held arrows repeat (lists); held Space / Enter must not click again.
					const bool repeats = key->key() == Qt::Key_Up || key->key() == Qt::Key_Down
					                     || key->key() == Qt::Key_PageUp || key->key() == Qt::Key_PageDown;
					if ((!key->isAutoRepeat() || repeats) && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier))
					    && handleQuickKey(window, key->key()))
						return true;
				}
			}
			return false;
		}
		auto *w = static_cast<QWidget *>(watched);
		// LINE's @ mention suggestions are LINE's own (its interfaces, focus, keys). While they show,
		// the message input's keys go to LINE's filters too: Up/Down/Enter choose a member there.
		if (inMentionSuggester(w)
		    || ((event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) && isMessageInput(w)
		        && mentionSuggesterShown(w))) {
			if (event->type() == QEvent::FocusIn || event->type() == QEvent::KeyPress) {
				m_browsingList = nullptr;
				g_editorFocusTimer.invalidate();
			}
			static int logged = 0;
			if (event->type() == QEvent::KeyPress && logged++ < 3)
				a11yLog("[mention] key 0x%x left to LINE", static_cast<QKeyEvent *>(event)->key());
			return false;
		}
		switch (event->type()) {
		case QEvent::Polish:
			repairCachedInterface(w);
			break;
		case QEvent::Show:
			if (w->isWindow())
				breadcrumb("show window %s", w->metaObject()->className());
			repairCachedInterface(w);
			makeFocusableIn(w);
			// Their stops were made focusable the first time; the order may have changed since.
			if (inheritsClass(w, "MessageReplyLayer")
			    || (inheritsClass(w, "LcImage") && ancestorInheriting(w, "MediaListPanel")))
				orderTabStops(w->window());
			tagWidgetsIn(w);
			if (w->isWindow() && !isContextMenu(w) && menuPressIsRecent()) {
				a11yLog("[menu] after the press: %s shown, active=%d, title \"%s\"", w->metaObject()->className(),
				        int(w->isActiveWindow()), qUtf8Printable(w->windowTitle()));
				// A confirmation (AlertWindow, shown inactive): the user has to answer it.
				g_windowAfterMenu = w;
				QPointer<QWidget> window(w);
				QTimer::singleShot(150, w, [window] {
					if (!window || !window->isVisible() || window->isActiveWindow())
						return;
					window->raise();
					window->activateWindow();
				});
			}
			if (w->isWindow())
				windowShown(w);
			else if (pressIsRecent())
				noteShownAfterPress(w);
			if (isViewerWindow(w))
				viewerShown(w);
			if (isContextMenu(w))
				menuShown(w);
			break;
		case QEvent::WindowActivate:
			// Back from LINE's media viewer: LINE activates its main window, not the Notes window the
			// photo / video was opened from.
			if (g_mediaReturnWindow && w->isWindow()) {
				QPointer<QWidget> back = g_mediaReturnWindow;
				if (w == back || g_mediaReturnTimer.elapsed() > 600000) {
					g_mediaReturnWindow = nullptr;
				} else if (g_mediaReturnLeft) {
					g_mediaReturnWindow = nullptr;
					a11yLog("[viewer] %s activated after the viewer: back to %s", w->metaObject()->className(),
					        back->metaObject()->className());
					QTimer::singleShot(0, back, [back] {
						if (back && back->isVisible()) {
							back->raise();
							back->activateWindow();
						}
					});
				}
			}
			// A dialog window LINE opens with nothing focused, or (first activation) with focus on a
			// title-bar button such as Close: start at its first control.
			if (w->isWindow() && !isContextMenu(w)) {
				const auto unfocused = [](QWidget *window, bool first) {
					QWidget *f = window->focusWidget();
					if (!f)
						return true;
					if (!first)
						return false;
					// A call window's close / pin buttons along the top (it has no title bar).
					if (inheritsClass(window, "CallWindow"))
						return f->mapTo(window, QPoint(0, 0)).y() < 40;
					return ancestorInheriting(f, "LcTitleBar") && !inheritsAnyClass(window, { "AllInOneWindow", "ChatWindow" });
				};
				const bool first = !w->property("_lineA11yActivated").toBool();
				w->setProperty("_lineA11yActivated", true);
				if (unfocused(w, first)) {
					QPointer<QWidget> window(w);
					QTimer::singleShot(150, w, [window, first, unfocused] {
						if (window && window->isActiveWindow() && unfocused(window, first))
							if (QWidget *stop = firstContentTabStop(window))
								stop->setFocus(Qt::TabFocusReason);
					});
				}
			}
			break;
		case QEvent::Hide:
			if (w->isWindow())
				breadcrumb("hide window %s", w->metaObject()->className());
			if (isContextMenu(w))
				removeExtraMenuItems(w);
			if (isContextMenu(w) && w == m_menu.data())
				menuHidden();
			if (isViewerWindow(w))
				viewerHidden(w);
			// Photos & videos: Cancel in the selection bar hides the bar, and Qt moved focus to the title
			// bar. Back to the grid the photos were ticked in.
			if (inheritsClass(w, "LcImage") && ancestorInheriting(w, "MediaListPanel")) {
				QPointer<QWidget> bar(w);
				QTimer::singleShot(150, w, [bar] {
					QWidget *focus = QApplication::focusWidget();
					if (!bar || bar->isVisible() || !bar->window()->isActiveWindow()
					    || (focus && focus->isVisible() && !ancestorInheriting(focus, "LcTitleBar")))
						return;
					for (QAbstractItemView *grid : ancestorInheriting(bar, "MediaListPanel")->findChildren<QAbstractItemView *>()) {
						if (grid->isVisible() && isLineListView(grid)) {
							grid->setFocus(Qt::OtherFocusReason);
							return;
						}
					}
				});
			}
			break;
		case QEvent::FocusIn:
			if (isVideoWidget(w))
				videoWidgetFocused(w);
			// Entering the chat or friend list starts at LINE's current row (unless the bridge is
			// sending focus back while the user browses).
			if (isLineListView(w) && w != m_browsingList.data()
			    && (ancestorInheriting(w, "MainChatPanel") || ancestorInheriting(w, "MainFriendPanel"))) {
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
					list->resetCursor();
			}
			// Notes: start on a post, not on the blank row behind the search field.
			if (isPostList(w)) {
				QPointer<QWidget> view(w);
				QTimer::singleShot(0, w, [view] {
					auto *list = view ? dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(view)) : nullptr;
					const QModelIndex current = view ? static_cast<QAbstractItemView *>(view.data())->currentIndex() : QModelIndex();
					QAccessibleInterface *item = list && current.isValid() ? list->itemAt(current.row()) : nullptr;
					if (list && (!item || item->text(QAccessible::Name).isEmpty()))
						list->focusEdgeRow(false);
				});
			}
			// Enter in the chat list / Reply: LINE moves focus into the messages once the chat has
			// loaded (or the closed menu gives it back): on to the message input.
			if (const Qt::FocusReason reason = static_cast<QFocusEvent *>(event)->reason();
			    isMessageList(w) && editorFocusPending() && reason != Qt::TabFocusReason
			    && reason != Qt::BacktabFocusReason && reason != Qt::MouseFocusReason) {
				m_browsingList = nullptr;
				const QPointer<QWidget> window(w->window());
				QTimer::singleShot(0, this, [window] { focusMessageEditor(window); });
				break;
			}
			if (isMessageList(w)) {
				if (preserveChatOpenScroll(w)) {
					m_browsingList = nullptr;
					break;
				}
				// Entering with Alt+M starts at the newest message; Shift+Tab stays in the viewport. Coming back
				// (focus sent back by the bridge, menu closed, window activated, click) keeps the place.
				const Qt::FocusReason reason = static_cast<QFocusEvent *>(event)->reason();
				const bool returning = (w == m_browsingList.data() && m_listKeyTimer.isValid()
				                        && m_listKeyTimer.elapsed() < 5000)
				    || reason == Qt::PopupFocusReason || reason == Qt::ActiveWindowFocusReason
				    || reason == Qt::MouseFocusReason
				    // After a search LINE's current row is the match: start there.
				    || chatSearchShowsResult(w);
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w))) {
					if (chatSearchShowsResult(w)) list->resetCursor();
					// Shift+Tab preserves LINE's viewport, including the unread position.
					const bool tab = reason == Qt::TabFocusReason;
					if (reason == Qt::BacktabFocusReason)
						list->focusVisibleRowOnBacktab();
					else if (returning)
						list->focusLastVisibleRow();
					else if (!tab || !list->focusRememberedRow())
						list->focusEdgeRow(true);
				}
				// LINE hands focus on from the message list to the message input; reading
				// messages needs it to stay (Tab still moves on).
				m_browsingList = w;
				m_listKeyTimer.start();
			}
			// Arrowing through the chat list opens each chat, and once it has loaded (up to a few
			// seconds later) LINE moves focus into the chat: keep the user in the list instead.
			// Going to the message input on purpose (Enter, Reply) is not LINE stealing focus.
			if (isMessageInput(w) && editorFocusPending())
				m_browsingList = nullptr;
			if (m_browsingList && m_browsingList->isVisible() && w != m_browsingList.data() && isInOpenChat(w)
			    && m_listKeyTimer.isValid() && m_listKeyTimer.elapsed() < 5000) {
				static int logged = 0;
				if (logged++ < 10)
					a11yLog("[keyboard] LINE moved focus to %s while browsing; back to the list",
					        w->metaObject()->className());
				QPointer<QWidget> list = m_browsingList;
				QTimer::singleShot(0, this, [list] {
					if (list && list->isVisible())
						list->setFocus(Qt::OtherFocusReason);
				});
			}
			break;
		case QEvent::MouseButtonPress:
			if (!g_openingChatByEnter)
				g_chatOpenTimer.invalidate();
			m_browsingList = nullptr; // the user went somewhere on purpose
			if (event->spontaneous()) // not the bridge's own clicks (opening a chat, menu items)
				g_editorFocusTimer.invalidate();
			// A click opens a chat itself: the chat list cursor follows LINE's current row again.
			if (QWidget *view = isLineListView(w) ? w : w->parentWidget(); view && isLineListView(view)) {
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(view));
				    list && (!isMessageList(view) || event->spontaneous()))
					list->resetCursor(); // Real pointer navigation releases reading intent; menu clicks retain it.
			}
			break;
		case QEvent::ContextMenu: {
			static int logged = 0;
			if (logged++ < 10)
				a11yLog("[menu] context menu event (reason %d) for %s", int(static_cast<QContextMenuEvent *>(event)->reason()),
				        w->metaObject()->className());
		}
			// Applications key / Shift+F10 on a message: open the message's menu, not the chat
			// background's (see LineAccessibleList::openRowMenu).
			if (static_cast<QContextMenuEvent *>(event)->reason() == QContextMenuEvent::Keyboard
			    && isMessageList(w)) {
				if (m_cursorMenuKey.isValid() && m_cursorMenuKey.elapsed() < 1000)
					return true; // the Applications key already opened it
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				    list && list->openRowMenu())
					return true;
			}
			// In the chat and friend lists: the menu of the row NVDA read (the bridge's cursor), not
			// of LINE's current row (the open chat). The Applications key already opened it on its
			// key press (below); Shift+F10 arrives only here.
			if (static_cast<QContextMenuEvent *>(event)->reason() == QContextMenuEvent::Keyboard
			    && (isCursorList(w) || isContentList(w) || isPostList(w))) {
				if (m_cursorMenuKey.isValid() && m_cursorMenuKey.elapsed() < 1000)
					return true;
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				    list && (isContentList(w) || isPostList(w) ? list->openContentMenu() : list->openCursorMenu()))
					return true;
			}
			break;
		case QEvent::ShortcutOverride:
			// LINE's viewer shortcuts (Right = next media, Space) would take the player's keys.
			if (isVideoWidget(w) && videoWantsShortcut(w, static_cast<QKeyEvent *>(event))) {
				event->accept();
				return true;
			}
			break;
		case QEvent::KeyPress: {
			g_chatOpenTimer.invalidate();
			auto *key = static_cast<QKeyEvent *>(event);
			breadcrumb("key 0x%x in %s", key->key(), w->metaObject()->className());
			if (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab || key->key() == Qt::Key_Escape)
				g_editorFocusTimer.invalidate(); // the user goes elsewhere
			if ((key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab)
			    && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
				const bool backward = key->key() == Qt::Key_Backtab || (key->modifiers() & Qt::ShiftModifier);
				if (QWidget *target = chatTabTarget(w, backward)) {
					m_browsingList = nullptr; // the user leaves the list on purpose
					target->setFocus(backward ? Qt::BacktabFocusReason : Qt::TabFocusReason);
					return true;
				}
			}
			// The video player's keys (Play / Pause, seeking; video_controls.h).
			if (isVideoWidget(w) && handleVideoKey(w, key))
				return true;
			if (isStickerItem(w) && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))
			    && (key->key() == Qt::Key_Left || key->key() == Qt::Key_Right || key->key() == Qt::Key_Up
			        || key->key() == Qt::Key_Down)
			    && moveInStickerGrid(w, key->key()))
				return true;
			if (QWidget *menu = contextMenuOf(w); menu && menu->isVisible() && handleMenuKey(menu, key))
				return true;
			// LINE's reaction picker (opened by the message menu's "React"): arrows move between the
			// reactions, Escape closes it (focus goes back to the message).
			if (QWidget *dock = ancestorInheriting(w, "ReactionDockWidget");
			    dock && w->hasFocus() && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))) {
				if (key->key() == Qt::Key_Escape) {
					dock->hide();
					return true;
				}
				if (isActivationKey(key)) {
					if (!key->isAutoRepeat()) {
						const bool signal = line_a11y::isSignalConnected(w, "clicked()");
						a11yLog("[reaction] chose \"%s\" (%s)", qUtf8Printable(w->accessibleName()), signal ? "clicked()" : "click");
						if (signal)
							QMetaObject::invokeMethod(w, "clicked");
						else
							sendMouseClick(w);
					}
					return true;
				}
				QList<QWidget *> choices;
				for (QWidget *c : dock->findChildren<QWidget *>()) {
					if (c->isVisible() && c->property(kMadeFocusableProperty).toBool())
						choices << c;
				}
				std::sort(choices.begin(), choices.end(), [dock](QWidget *a, QWidget *b) {
					return a->mapTo(dock, QPoint()).x() < b->mapTo(dock, QPoint()).x();
				});
				const qsizetype at = choices.indexOf(w);
				qsizetype to = -1;
				if (key->key() == Qt::Key_Left || key->key() == Qt::Key_Up)
					to = at - 1;
				else if (key->key() == Qt::Key_Right || key->key() == Qt::Key_Down)
					to = at + 1;
				else if (key->key() == Qt::Key_Home)
					to = 0;
				else if (key->key() == Qt::Key_End)
					to = choices.size() - 1;
				if (at >= 0 && to != -1) {
					if (to >= 0 && to < choices.size())
						choices.at(to)->setFocus(Qt::TabFocusReason);
					return true;
				}
			}
			// LINE's own application event filters (after this one) switch to the previous / next
			// chat on Up/Down in the message input: the input gets them directly instead.
			if ((key->key() == Qt::Key_Up || key->key() == Qt::Key_Down)
			    && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier)) && w->hasFocus()
			    && isMessageInput(w)) {
				static int logged = 0;
				if (logged++ < 3)
					a11yLog("[keyboard] key 0x%x in the message input bypasses LINE's filters", key->key());
				// While LINE suggests stickers for the line at the caret ("1234", "ขอบคุณ"...), the input
				// moves focus into the suggestions on Up: reading a text upwards lost focus there. Move
				// the caret here; only at the first / last line the key goes to LINE.
				if (moveCaretPastStickerSuggester(w, key))
					return true;
				static_cast<QObject *>(w)->event(event);
				return true;
			}
			// The full-text view (full_text_view.h): LINE's filters eat the arrows too. Tab and Escape
			// go the usual way (next control, LINE closes the window).
			// Enter there opens a web address on the caret's line (or one wrapped onto it).
			if (w->hasFocus() && w->objectName() == QLatin1StringView("lineMR_fulltext")
			    && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && !key->isAutoRepeat()) {
				if (auto *edit = qobject_cast<QPlainTextEdit *>(w)) {
					const QTextBlock line = edit->textCursor().block();
					QStringList lines;
					for (QTextBlock b = line; b.isValid() && lines.size() < 4; b = b.next())
						lines << b.text();
					QString url = firstWebAddress(lines);
					if (url.isEmpty() && line.previous().isValid())
						url = firstWebAddress({ line.previous().text(), line.text() });
					if (!url.isEmpty() && openInBrowser(url)) {
						a11yLog("[fulltext] link (%s) opened in the browser", qUtf8Printable(QUrl(url).host()));
						return true;
					}
				}
			}
			if (w->hasFocus() && w->objectName() == QLatin1StringView("lineMR_fulltext")
			    && key->key() != Qt::Key_Tab && key->key() != Qt::Key_Backtab && key->key() != Qt::Key_Escape) {
				static_cast<QObject *>(w)->event(event);
				return true;
			}
			// Private transport keys, not user gesture bindings: NVDA scripts expose the
			// remappable Alt+R/Delete/Shift+Delete commands and only send these from messages.
			const auto commandModifiers = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier;
			if (isMessageList(w) && key->modifiers() == commandModifiers
			    && ((key->key() >= Qt::Key_F9 && key->key() <= Qt::Key_F11) || key->key() == Qt::Key_F7
			        || key->key() == Qt::Key_F6)) {
				if (!key->isAutoRepeat()) {
					// F9 reply, F10 delete, F11 unsend, F7 translate (Alt+T), F6 react (Alt+Shift+R).
					const int command = key->key() == Qt::Key_F7 ? 3 : key->key() == Qt::Key_F6 ? 4 : key->key() - Qt::Key_F9;
					if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
						list->openMessageCommand(command);
				}
				return true;
			}
			// The add-on's Download from YouTube command (Alt+Shift+Y).
			if (isMessageList(w) && key->modifiers() == commandModifiers && key->key() == Qt::Key_F5) {
				if (!key->isAutoRepeat()) {
					if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
						list->downloadYouTube();
				}
				return true;
			}
			// The add-on's Save message command (Ctrl+S).
			if (isMessageList(w) && key->modifiers() == commandModifiers && key->key() == Qt::Key_F8) {
				if (!key->isAutoRepeat()) {
					if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
						list->saveMessage();
				}
				return true;
			}
			// The add-on's Transcribe command (Alt+Shift+T): voice messages and videos in a chat, videos in
			// Photos & videos and Notes (opened in the viewer first) and in the viewer itself.
			if (key->modifiers() == commandModifiers && key->key() == Qt::Key_F12) {
				if (isMessageList(w)) {
					if (!key->isAutoRepeat()) {
						if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
							list->transcribeVoiceMessage(list->cursorRow());
					}
					return true;
				}
				if (isContentList(w) || isPostList(w)) {
					if (!key->isAutoRepeat()) {
						if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
							list->openVideoForTranscription();
					}
					return true;
				}
				if (isViewerWindow(w->window())) {
					if (!key->isAutoRepeat())
						transcribeViewerVideo(w->window());
					return true;
				}
			}
			if (!isLineListView(w) || !isListNavigationKey(key->key()))
				m_browsingList = nullptr;
			if (isLineListView(w) && isListNavigationKey(key->key())) {
				static int logged = 0;
				if (logged++ < 3)
					a11yLog("[keyboard] navigation key in %s", qPrintable(w->objectName()));
			}
			if (isMessageList(w) && isListNavigationKey(key->key())) {
				m_browsingList = w;
				m_listKeyTimer.start();
				// Home / End: the oldest loaded / the newest message (LINE loads older messages when
				// the top is reached, so Home again goes further back).
				if ((key->key() == Qt::Key_Home || key->key() == Qt::Key_End)
				    && !(key->modifiers() & (Qt::AltModifier | Qt::ShiftModifier))) {
					if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w)))
						list->focusEdgeRow(key->key() == Qt::Key_End);
					return true;
				}
				// The arrows move from the bridge's row too (LINE keeps a position of its own).
				if (!(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))) {
					if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
					    list && list->stepRow(key->key()))
						return true;
				}
			}
			// Notes: LINE's arrows move from a row of its own (Enter then hit another post) and stop on
			// the blank row behind the search field: the bridge steps through the posts itself.
			if (isPostList(w) && isListNavigationKey(key->key())
			    && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))) {
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w))) {
					if (key->key() == Qt::Key_Home || key->key() == Qt::Key_End
					    || !static_cast<QAbstractItemView *>(w)->currentIndex().isValid())
						list->focusEdgeRow(key->key() == Qt::Key_End);
					else
						list->stepRow(key->key());
					return true;
				}
			}
			if (isContentList(w) && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))) {
				auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				if (list && (isListNavigationKey(key->key()) || key->key() == Qt::Key_Left || key->key() == Qt::Key_Right)
				    && list->moveGridCursor(key->key()))
					return true;
				// Space in Photos & videos ticks the item (several can then be downloaded or shared at
				// once, issue #9); Enter opens it.
				if (list && !key->isAutoRepeat() && key->key() == Qt::Key_Space && list->toggleMediaTick())
					return true;
				// Space / Enter: what a click does (a photo or video opens in LINE's viewer; a sticker
				// package shows its stickers, and the first one takes focus).
				if (list && !key->isAutoRepeat()
				    && (key->key() == Qt::Key_Space || key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)
				    && list->clickCursorRow()) {
					if (inheritsClass(w->window(), "StickerWindow")) {
						QPointer<QWidget> window(w->window());
						QTimer::singleShot(400, window, [window] {
							if (!window)
								return;
							QWidget *first = nullptr;
							for (QWidget *item : window->findChildren<QWidget *>()) {
								if (item->isVisible() && isStickerItem(item)
								    && (!first || item->mapTo(window, QPoint()).y() < first->mapTo(window, QPoint()).y()
								        || (item->mapTo(window, QPoint()).y() == first->mapTo(window, QPoint()).y()
								            && item->mapTo(window, QPoint()).x() < first->mapTo(window, QPoint()).x())))
									first = item;
							}
							if (first)
								first->setFocus(Qt::OtherFocusReason);
						});
					}
					return true;
				}
			}
			if (isLineListView(w)
			    && (key->key() == Qt::Key_Space || key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)
			    && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier))) {
				auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				// Messages: never left to LINE. LINE acts on a row it keeps itself, which is not the one
				// NVDA read (34): Enter on a text message opened a video the user had saved before.
				if (list && isMessageList(w)) {
					if (!key->isAutoRepeat() && !list->openSeeMore() && !list->openLink() && !list->openMessageContent())
						a11yLog("[keyboard] message row %d: nothing to open", list->cursorRow());
					return true;
				}
				if (list && !key->isAutoRepeat()
				    && (list->openSearchResult() || list->toggleCursorRow() || list->openPostMedia()))
					return true;
			}
			// The Applications key on a message: its menu (see the context menu event above). Handled on
			// the key press, which also arrives for posted keys.
			if (isMessageList(w) && key->key() == Qt::Key_Menu
			    && !key->isAutoRepeat()) {
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				    list && list->openRowMenu()) {
					m_cursorMenuKey.start();
					return true;
				}
			}
			if (key->key() == Qt::Key_S && key->modifiers() == Qt::ControlModifier && !key->isAutoRepeat()
			    && isViewerWindow(w->window()) && inheritsClass(w->window(), "MediaViewerWindow")
			    && saveViewerMedia(w->window()))
				return true;
			if ((isCursorList(w) || isContentList(w) || isPostList(w)) && key->key() == Qt::Key_Menu && !key->isAutoRepeat()) {
				if (auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				    list && (isContentList(w) || isPostList(w) ? list->openContentMenu() : list->openCursorMenu())) {
					m_cursorMenuKey.start();
					return true;
				}
			}
			// Applications key: LINE opens the menu where the current row is; make sure it is on screen.
			if (isLineListView(w) && key->key() == Qt::Key_Menu) {
				auto *view = static_cast<QAbstractItemView *>(w);
				if (view->currentIndex().isValid())
					view->scrollTo(view->currentIndex());
			}
			// The friend list opens the friend's chat on every step too, and LINE then moves focus
			// into it (a second arrow went on to the title bar): it gets the same cursor.
			const bool friendList = isLineListView(w) && ancestorInheriting(w, "MainFriendPanel");
			if (isLineListView(w) && (friendList || ancestorInheriting(w, "MainChatPanel"))) {
				auto *list = dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(w));
				const bool plain = !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier));
				if (isListNavigationKey(key->key())) {
					m_browsingList = w;
					m_listKeyTimer.start();
					// The bridge's cursor moves; LINE's current row (the open chat) stays.
					if (plain && list && list->moveCursor(key->key()))
						return true;
				} else if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter || key->key() == Qt::Key_Space)
				           && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
					if (key->isAutoRepeat())
						return true;
					// Shift+Enter: the chat in its own window (its menu's "Open in new window"), then its input.
					// With the chat room hidden LINE's menu has no such item: there Enter already does it.
					if (!friendList && key->key() != Qt::Key_Space && (key->modifiers() & Qt::ShiftModifier)
					    && !chatRoomHidden(w->window())) {
						m_browsingList = nullptr;
						// Armed first: the menu is pressed and the window shown inside LINE's menu loop.
						g_chatWindowByKey.start();
						if (!list || !list->openCursorRowInNewWindow())
							g_chatWindowByKey.invalidate();
						return true;
					}
					// Friends: click the row and let LINE decide (a section header folds, a friend's
					// chat opens and LINE moves focus there itself).
					if (friendList) {
						if (list && list->openCursorRow()) {
							m_browsingList = nullptr;
							return true;
						}
						break;
					}
					// Enter / Space: open the chat under the cursor, go to it and start typing. LINE moves
					// focus into the messages once the chat has loaded: FocusIn sends it on to the input.
					// Arm before the synthetic click: opening can synchronously focus the messages.
					// With the chat room hidden the chat opens in its own window (a click only selected
					// the row, and LINE's own Enter then opened the window on a second press).
					const bool roomHidden = chatRoomHidden(w->window());
					g_chatOpenWindow = w->window();
					g_chatOpenTimer.start();
					m_browsingList = nullptr;
					const bool opened = [&] {
						QScopedValueRollback<bool> opening(g_openingChatByEnter, true);
						return list && list->openCursorRow(roomHidden);
					}();
					if (roomHidden) {
						g_editorFocusTimer.start();
						return true; // the new window's message list FocusIn goes on to the input
					}
					m_browsingList = nullptr;
					g_editorFocusTimer.start();
					const QPointer<QWidget> window(w->window());
					if (opened) {
						QTimer::singleShot(0, this, [window] { focusMessageEditor(window); });
						return true;
					}
					if (QWidget *input = messageInputIn(w->window())) {
						input->setFocus(Qt::OtherFocusReason);
						return true;
					}
					// The open chat is hidden (no input): LINE's Enter shows it, then the input.
					QTimer::singleShot(0, this, [window] { focusMessageEditor(window); });
				}
			}
			if (w->property(kMadeFocusableProperty).toBool() && w->hasFocus() && isActivationKey(key)) {
				if (!key->isAutoRepeat())
					pressWithKeyboard(w);
				return true;
			}
			break;
		}
		default:
			break;
		}
		return false;
	}

private:
	void menuShown(QWidget *menu)
	{
		breadcrumb("menu shown %s", menu->metaObject()->className());
		++g_menusShown;
		logMenu(menu);
		QWidget *focus = QApplication::focusWidget();
		if (!contextMenuOf(focus))
			m_menuReturnFocus = focus;
		m_menu = menu;
		// LINE fills and lays out the menu right after showing it.
		QPointer<QWidget> guard(menu);
		QTimer::singleShot(50, menu, [guard] {
			if (!guard || !guard->isVisible())
				return;
			// The bridge's right click on a message missed: close the background's menu (which also ends
			// LINE's menu loop) and click the message's next part.
			std::function<void()> retry;
			if (g_menuRetrySet.isValid() && g_menuRetrySet.elapsed() < 1500)
				retry = std::move(g_menuRetry);
			g_menuRetry = nullptr;
			if (retry && isChatBackgroundMenu(guard)) {
				a11yLog("[menu] the chat background's menu: trying another point");
				guard->hide();
				QTimer::singleShot(50, qApp, retry);
				return;
			}
			// A received message's menu opened from the keyboard: "Show <sender>'s profile" (last).
			addProfileMenuItem(guard);
			const QList<QWidget *> items = menuItems(guard);
			// The bridge opened this menu to choose an item itself (a file's "Save as...").
			if (QWidget *choice = takePendingMenuChoice(items)) {
				pressMenuItem(choice);
				return;
			}
			if (!items.isEmpty())
				focusMenuItem(items.first());
			else
				focusFirstMenuItemLater(guard, 1);
			static int logged = 0;
			QWidget *now = QApplication::focusWidget();
			if (logged++ < 5)
				a11yLog("[menu] focused first of %d items; focus now %s", int(items.size()),
				        now ? now->metaObject()->className() : "-");
		});
	}

	// LINE fills some menus (photo and video messages) later than 50 ms after showing them: without
	// a focused item the arrows stayed in the message list and nothing was read. Retries for ~1 s.
	static void focusFirstMenuItemLater(QPointer<QWidget> menu, int attempt)
	{
		QTimer::singleShot(100, qApp, [menu, attempt] {
			if (!menu || !menu->isVisible() || contextMenuOf(QApplication::focusWidget()) == menu)
				return;
			const QList<QWidget *> items = menuItems(menu);
			if (!items.isEmpty()) {
				a11yLog("[menu] %d items appeared after %d ms: focusing the first", int(items.size()), 50 + attempt * 100);
				focusMenuItem(items.first());
				return;
			}
			if (attempt < 10)
				focusFirstMenuItemLater(menu, attempt + 1);
			else
				a11yLog("[menu] %s still has no items after 1 s", menu->metaObject()->className());
		});
	}

	void menuHidden()
	{
		m_menu = nullptr;
		const bool reply = g_replyMenuPressed;
		g_replyMenuPressed = false;
		QPointer<QWidget> back = m_menuReturnFocus;
		m_menuReturnFocus = nullptr;
		// The menu is a window of its own: give the keyboard back to the window it was opened from,
		// to the widget the chosen item focused there (e.g. "Reply" focuses the message input) or
		// else to where the menu was opened.
		QTimer::singleShot(0, this, [back, reply] {
			if (!back || !back->isVisible())
				return;
			// The chosen item opened a window (a confirmation): it keeps the keyboard.
			if (g_windowAfterMenu && g_windowAfterMenu->isVisible() && g_windowAfterMenu->window() != back->window()) {
				a11yLog("[menu] closed; %s keeps the focus", g_windowAfterMenu->metaObject()->className());
				// Shift+Enter in the chat list ("Open in new window"): the chat window shows inactive while
				// the menu is open, so the input could not take focus then. Once it is activated: the input.
				if (editorFocusPending() && inheritsClass(g_windowAfterMenu->window(), "ChatWindow")) {
					const QPointer<QWidget> chat(g_windowAfterMenu->window());
					QTimer::singleShot(200, chat, [chat] { focusMessageEditor(chat, 20); });
				}
				return;
			}
			if (g_quickWindowAfterMenu && g_quickWindowAfterMenu->isVisible()) {
				a11yLog("[menu] closed; %s keeps the focus", g_quickWindowAfterMenu->metaObject()->className());
				g_quickWindowAfterMenu->requestActivate();
				return;
			}
			// A Sort option: LINE re-sorts the chat (or friend) list beside the Sort button, which looked
			// the same from the button. Go to the list's top so the new order is heard.
			if (g_menuOptionPressed && g_menuPressTimer.isValid() && g_menuPressTimer.elapsed() < 3000) {
				g_menuOptionPressed = false;
				if (focusSortedListTop(back))
					return;
			}
			QWidget *window = back->window();
			QWidget *target = window->focusWidget();
			if (!target || !target->isVisible() || contextMenuOf(target))
				target = back;
			if (!window->isActiveWindow())
				window->activateWindow();
			target->setFocus(Qt::PopupFocusReason);
			if (reply) {
				const QPointer<QWidget> replyWindow(window);
				QTimer::singleShot(200, window, [replyWindow] { focusMessageEditor(replyWindow); });
			}
			static int logged = 0;
			if (logged++ < 5)
				a11yLog("[menu] closed; focus to %s", target->metaObject()->className());
		});
	}

	// After a Sort option: the chat or friend list in the panel of `button`, focused, its cursor on the
	// first row once LINE has re-sorted it. False if `button` is not in such a panel.
	static bool focusSortedListTop(QWidget *button)
	{
		if (!inheritsClass(button, "LcButton"))
			return false; // a row's menu (opened from the list itself)
		QWidget *panel = ancestorInheriting(button, "MainChatPanel");
		if (!panel)
			panel = ancestorInheriting(button, "MainFriendPanel");
		if (!panel)
			return false;
		QAbstractItemView *view = nullptr;
		for (QAbstractItemView *candidate : panel->findChildren<QAbstractItemView *>()) {
			if (candidate->isVisible() && isCursorList(candidate)) {
				view = candidate;
				break;
			}
		}
		if (!view)
			return false;
		if (!view->window()->isActiveWindow())
			view->window()->activateWindow();
		view->setFocus(Qt::PopupFocusReason);
		QPointer<QAbstractItemView> guard(view);
		QTimer::singleShot(300, view, [guard] {
			auto *list = guard && guard->hasFocus()
			    ? dynamic_cast<LineAccessibleList *>(QAccessible::queryAccessibleInterface(guard.data()))
			    : nullptr;
			if (list)
				list->moveCursor(Qt::Key_Home);
		});
		a11yLog("[menu] closed after a sort option; focus to the top of %s", view->parentWidget()
		        ? view->parentWidget()->metaObject()->className() : "the list");
		return true;
	}

	bool handleMenuKey(QWidget *menu, const QKeyEvent *key)
	{
		if (key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
			return false;
		switch (key->key()) {
		case Qt::Key_Up:
		case Qt::Key_Down:
		case Qt::Key_Home:
		case Qt::Key_End:
			moveInMenu(menu, key->key());
			return true;
		case Qt::Key_Escape:
			menu->hide();
			return true;
		case Qt::Key_Return:
		case Qt::Key_Enter:
		case Qt::Key_Space: {
			QWidget *item = QApplication::focusWidget();
			if (!item || !isContextMenuItem(item) || contextMenuOf(item) != menu)
				return false;
			if (!key->isAutoRepeat())
				pressMenuItem(item);
			return true;
		}
		default:
			return false;
		}
	}

	void watchdogTick()
	{
		++m_ticks;
		// Qt calls the most recently installed application filter first, and LINE installs its
		// own filters (which consume keys such as the arrows in the chat list): stay in front.
		if (QCoreApplication *app = QCoreApplication::instance()) {
			app->removeEventFilter(this);
			app->installEventFilter(this);
		}
		enforceAccessibilityHandler("watchdog");
		keepVideoKeyFilterFirst();
		// Keep the bridge factory last in Qt's list (factories are consulted last-first).
		QAccessible::removeFactory(lineAccessibleFactory);
		QAccessible::installFactory(lineAccessibleFactory);
		// Widgets LINE shows without a Show event reaching us (re-parented, re-laid out).
		if (m_ticks % 3 == 0) {
			for (QWidget *top : QApplication::topLevelWidgets()) {
				if (top->isVisible()) {
					makeFocusableIn(top);
					tagWidgetsIn(top);
				}
			}
		}
	}

	quint64 m_ticks = 0;
	QPointer<QWidget> m_browsingList;
	QElapsedTimer m_listKeyTimer;
	// When the Applications key opened a chat / friend list row's menu (its context menu event follows).
	QElapsedTimer m_cursorMenuKey;
	QPointer<QWidget> m_menu;
	QPointer<QWidget> m_menuReturnFocus;
};

} // namespace

namespace {

// Forwards to Qt's own handling (QPlatformAccessibility, i.e. UI Automation), except focus
// changes LINE makes while the user browses a list (see A11yEventFilter::suppressFocusOn()).
void bridgeUpdateHandler(QAccessibleEvent *event)
{
	if (isPlayerValueEvent(event))
		return;
	if (event->type() == QAccessible::Focus && g_filter) {
		QObject *o = event->object();
		if (o && o->isWidgetType() && g_filter->suppressFocusOn(static_cast<QWidget *>(o)))
			return;
	}
	noteAccessibleEvent(event);
	if (QPlatformIntegration *pi = QGuiApplicationPrivate::platformIntegration()) {
		if (QPlatformAccessibility *pa = pi->accessibility())
			pa->notifyAccessibilityUpdate(event);
	}
}

} // namespace

void enforceAccessibilityHandler(const char *reason)
{
	// Replaces LINE's no-op handler (which swallows every event) with the bridge's forwarder.
	const QAccessible::UpdateHandler previous = QAccessible::installUpdateHandler(bridgeUpdateHandler);
	if (previous && previous != bridgeUpdateHandler) {
		static int logged = 0;
		if (logged++ < 20)
			a11yLog("[handler] removed foreign QAccessible update handler %p (%s)",
			        reinterpret_cast<void *>(previous), reason);
	}
	QAccessible::setActive(true);
}

void installEventFilter(QCoreApplication *app)
{
	g_filter = new A11yEventFilter(app);
	app->installEventFilter(g_filter);
}

void notePress(QWidget *pressed)
{
	g_pressed = pressed;
	g_pressTimer.start();
	g_newContent = nullptr;
	if (pressed)
		QTimer::singleShot(450, pressed->window(), [] { moveFocusToNewContent(); });
}

void noteMenuPress(QWidget *item, const char *how)
{
	g_menuPressTimer.start();
	g_windowAfterMenu = nullptr;
	g_quickWindowAfterMenu = nullptr;
	QAccessibleInterface *iface = item ? QAccessible::queryAccessibleInterface(item) : nullptr;
	g_menuOptionPressed = iface && iface->state().checkable;
	const QString name = iface ? cleanText(iface->text(QAccessible::Name)).remove(u'&').trimmed() : QString();
	g_replyMenuPressed = QStringList { QStringLiteral("Reply"), QStringLiteral("回覆"), QStringLiteral("回复"),
	                                  QStringLiteral("回復"), QStringLiteral("返信"), QStringLiteral("ตอบกลับ") }.contains(name);
	if (g_replyMenuPressed) {
		endListBrowsing(); // Reply intentionally moves from message navigation to composing.
		g_editorFocusTimer.start();
	} else if (g_chatWindowByKey.isValid() && g_chatWindowByKey.elapsed() < 3000) {
		g_chatWindowByKey.invalidate();
		g_editorFocusTimer.start();
	} else {
		g_editorFocusTimer.invalidate();
	}
	a11yLog("[menu] pressed \"%s\" (%s)", iface ? qUtf8Printable(iface->text(QAccessible::Name)) : "", how);
}

void setMenuRetry(std::function<void()> retry)
{
	g_menuRetry = std::move(retry);
	g_menuRetrySet.start();
}

int contextMenusShown()
{
	return g_menusShown;
}

// Suppress bridge scrolling during the intermediate message focus when Enter opens a chat.
// The next user key/click cancels this window; explicit navigation is not delayed.
bool preserveChatOpenScroll(const QWidget *list)
{
	return list && g_chatOpenWindow && list->window() == g_chatOpenWindow.data()
	    && g_chatOpenTimer.isValid() && g_chatOpenTimer.elapsed() < 2000 && isMessageList(list);
}

bool isBrowsingList(const QWidget *list)
{
	return g_filter && g_filter->browsing(list);
}

void endListBrowsing()
{
	if (g_filter)
		g_filter->endBrowsing();
}

void noteMediaOpenedFrom(QWidget *window)
{
	g_mediaReturnWindow = window;
	g_mediaReturnTimer.start();
	g_mediaReturnLeft = false;
}

} // namespace line_a11y
