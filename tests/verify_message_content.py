"""Checks that Enter (and optionally Ctrl+S) on messages does what a mouse click does, in the
running LINE (logged in, bridge installed). See tests/message-content-tests.md for the test plan.

For each kind of message found in the open chat (by LINE's own row text, in LINE's five
languages): long text, file (Word, PDF, Excel, ...), photo, video, voice message, link, the bridge's
cursor is put on the row (UIA SetFocus), Enter is posted to LINE and the result is checked:

  long text  the full-text view opens (focus on lineMR_fulltext); closed with Escape
  file       a window whose title holds the file's name appears (Word, Acrobat, Excel ...);
             closed again (WM_CLOSE to that window only)
  photo      LINE's viewer (LineMediaPlayer MediaViewerWindow) shows; closed with Escape
  video      the viewer shows; closed with Escape
  voice      the bridge clicked the play button (bridge.log); the message plays aloud
  link       the bridge opened the link (bridge.log "opened in the browser" or the link menu);
             a browser tab stays open
  --save     Ctrl+S (the bridge's Control+Alt+Shift+F8) on a file / photo / video / voice
             message opens LINE's Save As (cancelled). Needs LINE in front: real keys.

Afterwards: LINE's helper folders (Data/plugin/LineCall|LineMediaPlayer/<version>) hold no
platformthemes folder and LINE installed no helper again meanwhile (a new <version>_<n> folder):
LINE 26.7 reinstalls a helper whose folder holds files its manifest does not list.

Rows are acted on in the chat that is open; nothing is sent, deleted or changed. Downloaded
files land in LINE's download folder (Downloads by default), as with a mouse.

Usage: python tests/verify_message_content.py [--kinds long,file,photo,video,voice,link]
                                              [--save] [--max N] [--chat TEXT]
"""

import argparse
import ctypes
import ctypes.wintypes as wt
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))

import comtypes.client  # noqa: E402
import uia_inspect  # noqa: E402
from uia_inspect import UIA  # noqa: E402

TOOLS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools")
LOG = os.path.expandvars(r"%LOCALAPPDATA%\LineMR\logs\bridge.log")

user32 = ctypes.WinDLL("user32", use_last_error=True)
user32.PostMessageW.argtypes = (wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM)
user32.SendMessageW.argtypes = (wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM)
user32.GetWindowTextW.argtypes = (wt.HWND, wt.LPWSTR, ctypes.c_int)
user32.GetClassNameW.argtypes = (wt.HWND, wt.LPWSTR, ctypes.c_int)
user32.IsWindowVisible.argtypes = (wt.HWND,)
user32.GetWindowThreadProcessId.argtypes = (wt.HWND, ctypes.POINTER(wt.DWORD))
user32.GetForegroundWindow.restype = wt.HWND

# LINE's own words in its row texts (AccessibleTextRole): Thai, English, Japanese, Chinese.
WORDS = {
	"file": r"ไฟล์|Files?|ファイル|文件|檔案",
	"photo": r"รูป|Photos?|写真|照片|图片|圖片",
	"video": r"ข้อความวิดีโอ|Video message|動画|视频|影片",
	"voice": r"ข้อความเสียง|Voice message|ボイスメッセージ|语音消息|語音訊息",
}
EXPIRED = re.compile(r"หมดเวลาเก็บไฟล์|Expired|期限切れ|已过期|已過期|已逾期")
URL = re.compile(r"https?://|www\.", re.I)
# A field of the row text is the kind word itself (LINE: "Sender, ไฟล์, name.docx, 9.02 น.").
FIELD = {kind: re.compile(r"(^|, )(%s)(, |$)" % words) for kind, words in WORDS.items()}
FILE_NAME = re.compile(r", ([^,]+\.[A-Za-z0-9]{1,5})(, |$)")
LONG_ROW_PX = 300
PLUGIN_ROOT = os.path.expandvars(r"%LOCALAPPDATA%\LINE\Data\plugin")
HELPERS = ("LineCall", "LineMediaPlayer")


def helperFolders():
	"""{folder: has platformthemes} for every installed helper version."""
	found = {}
	for helper in HELPERS:
		root = os.path.join(PLUGIN_ROOT, helper)
		try:
			versions = os.listdir(root)
		except OSError:
			continue
		for v in versions:
			folder = os.path.join(root, v)
			if os.path.isfile(os.path.join(folder, helper + ".exe")):
				found[folder] = os.path.isdir(os.path.join(folder, "platformthemes"))
	return found


def logSize():
	return os.path.getsize(LOG)


def logSince(size):
	with open(LOG, "rb") as f:
		f.seek(size)
		return f.read().decode("utf-8", "replace")


def windows():
	"""Visible top-level windows: (hwnd, pid, class, title)."""
	found = []
	proc = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)

	def cb(hwnd, _):
		if user32.IsWindowVisible(hwnd):
			pid = wt.DWORD()
			user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
			title = ctypes.create_unicode_buffer(256)
			user32.GetWindowTextW(hwnd, title, 256)
			cls = ctypes.create_unicode_buffer(128)
			user32.GetClassNameW(hwnd, cls, 128)
			found.append((hwnd, pid.value, cls.value, title.value))
		return True

	user32.EnumWindows(proc(cb), 0)
	return found


def postKey(hwnd, vk):
	scan = user32.MapVirtualKeyW(vk, 0)
	user32.PostMessageW(hwnd, 0x0100, vk, 1 | (scan << 16))
	user32.PostMessageW(hwnd, 0x0101, vk, 1 | (scan << 16) | (3 << 30))


def realChord(vks):
	"""Presses the keys together with SendInput (goes to the window in front)."""
	for vk in vks:
		user32.keybd_event(vk, 0, 0, 0)
		time.sleep(0.02)
	for vk in reversed(vks):
		user32.keybd_event(vk, 0, 2, 0)
		time.sleep(0.02)


class Line:
	def __init__(self):
		self.uia = comtypes.client.CreateObject(UIA.CUIAutomation, interface=UIA.IUIAutomation)
		self.pids = set(uia_inspect.find_line_pids())
		if not self.pids:
			sys.exit("LINE.exe is not running")

	def tagged(self, tag):
		return self.uia.GetRootElement().FindFirst(
			UIA.TreeScope_Descendants, self.uia.CreatePropertyCondition(UIA.UIA_AutomationIdPropertyId, "lineMR_" + tag))

	def focusedTag(self):
		try:
			return self.uia.GetFocusedElement().CurrentAutomationId
		except Exception:
			return None

	def rows(self):
		lst = self.tagged("list_messages")
		if not lst:
			return []
		walker = self.uia.RawViewWalker
		out = []
		child = walker.GetFirstChildElement(lst)
		while child:
			r = child.CurrentBoundingRectangle
			out.append((child, child.CurrentName or "", r.bottom - r.top))
			child = walker.GetNextSiblingElement(child)
		return out

	def focusRow(self, index):
		"""The bridge's cursor on row `index`; True when UIA focus is on it. (Row names grow once
		LINE has drawn the row: "รูป, 17.19 น." becomes "คุณ, รูป, 17.19 น.".)"""
		for _ in range(3):
			rows = self.rows()
			if index >= len(rows):
				return False
			row = rows[index][0]
			subprocess.run([sys.executable, os.path.join(TOOLS, "focus_line.py")], capture_output=True)
			time.sleep(0.3)
			# The first focus enters the list (on the newest row), the second moves the cursor.
			row.SetFocus()
			time.sleep(0.4)
			row.SetFocus()
			time.sleep(0.5)
			if self.uia.CompareElements(self.uia.GetFocusedElement(), row):
				return True
			# Another application's window in front (UIA focus is there): the bridge's own log
			# shows which row was acted on (wrongRow()).
			if not self.inFront():
				return True
		return False

	def inFront(self):
		pid = wt.DWORD()
		user32.GetWindowThreadProcessId(user32.GetForegroundWindow(), ctypes.byref(pid))
		return pid.value in self.pids

	def rowName(self, index):
		rows = self.rows()
		return rows[index][1] if index < len(rows) else ""

	def mainWindow(self):
		for hwnd, pid, cls, title in windows():
			if pid in self.pids and title == "LINE" and cls.startswith("Qt"):
				el = self.uia.ElementFromHandle(hwnd)
				if el.CurrentClassName == "AllInOneWindow":
					return hwnd
		return None

	def windowOfClass(self, cls, pidNames=("LINE.exe", "LineMediaPlayer.exe")):
		el = self.uia.GetRootElement().FindFirst(
			UIA.TreeScope_Children, self.uia.CreatePropertyCondition(UIA.UIA_ClassNamePropertyId, cls))
		if el and not el.CurrentIsOffscreen:
			return el.CurrentNativeWindowHandle
		return None


def waitFor(test, seconds):
	end = time.time() + seconds
	while time.time() < end:
		result = test()
		if result:
			return result
		time.sleep(0.25)
	return None


def kindOf(name, height):
	if EXPIRED.search(name):
		return None
	for kind in ("voice", "video", "file", "photo"):
		if FIELD[kind].search(name):
			return kind
	if URL.search(name):
		return "link"
	if height >= LONG_ROW_PX:
		return "long"
	return None


def check(line, kind, index, name, args):
	"""Enter on the row; returns (ok, detail)."""
	main = line.mainWindow()
	if not main or not line.focusRow(index):
		return False, "could not put the cursor on the row"
	before = {w[0] for w in windows()}
	size = logSize()
	postKey(main, 0x0D)
	time.sleep(0.5)
	if wrongRow(logSince(size), index):
		return False, "the bridge acted on another row: " + lastLine(logSince(size))
	if kind == "long":
		# The view exists only while it is attached over the long message's window; it lies over the
		# list's viewport, outside the window's UIA children, so it is found as the focus.
		# With another application in front (an NVDA dialog), UIA focus is there: the bridge's log
		# tells that the view was laid over the window.
		ok = waitFor(lambda: line.focusedTag() == "lineMR_fulltext"
		             or (not line.inFront() and "lines in a text view" in logSince(size)), 8)
		log = logSince(size)
		window = line.windowOfClass("ChatDetailTextMessageWindow")
		if window:
			postKey(window, 0x1B)
			time.sleep(0.8)
		if ok:
			return True, "full-text view opened"
		if '"See more"' in log:
			return False, "the bridge clicked See more, but the full-text view did not get focus"
		if "link(s)" in log:
			return None, "LINE shows the whole message (no See more); Enter opened its link"
		return None, "no See more found (LINE may show the whole message): " + lastLine(log)
	if kind == "file":
		m = FILE_NAME.search(name)
		stem = os.path.splitext(m.group(1).strip())[0] if m else None
		if not stem:
			return False, "no file name in the row text"

		def opened():
			for hwnd, pid, cls, title in windows():
				if hwnd not in before and stem.lower() in title.lower():
					return hwnd, title
			return None

		found = waitFor(opened, args.file_wait)
		log = logSince(size)
		if found:
			user32.PostMessageW(found[0], 0x0010, 0, 0)  # WM_CLOSE: only the window that opened
			return True, "opened: " + found[1]
		return False, "no window with %r appeared within %d s; bridge: %s" % (stem, args.file_wait, lastLine(log))
	if kind in ("photo", "video"):
		viewer = waitFor(lambda: line.windowOfClass("MediaViewerWindow"), 8)
		log = logSince(size)
		if viewer:
			time.sleep(1.0)
			postKey(viewer, 0x1B)
			time.sleep(1.0)
			return True, "LINE's viewer opened"
		return False, "the viewer did not open; bridge: " + lastLine(log)
	if kind == "voice":
		ok = waitFor(lambda: re.search(r"Voice message in message row \d+: click at", logSince(size)), 3)
		if ok:
			# Pause it again (the same button), so the test does not play the whole message.
			time.sleep(2.0)
			if line.focusRow(index):
				postKey(main, 0x0D)
			return True, "play button clicked"
		return False, "bridge: " + lastLine(logSince(size))
	if kind == "link":
		ok = waitFor(lambda: re.search(r"opened in the browser|refused|[2-9]\d* link\(s\) from", logSince(size)), 4)
		log = logSince(size)
		if ok and "refused" not in log:
			# Two or more links: the bridge's menu (Escape closes it; with no menu, Escape would
			# close the chat).
			menu = bool(re.search(r"\b([2-9]|\d\d+) link\(s\) from", log))
			if menu:
				time.sleep(0.5)
				postKey(main, 0x1B)
			return True, "link menu shown" if menu else "opened in the browser"
		return False, "bridge: " + lastLine(log)
	return False, "unknown kind"


def checkSave(line, kind, index):
	"""Ctrl+S (the bridge's Control+Alt+Shift+F8, which NVDA's Ctrl+S script sends) -> LINE's Save As."""
	main = line.mainWindow()
	if not main or not line.focusRow(index):
		return False, "could not put the cursor on the row"
	if user32.GetForegroundWindow() != main:
		return None, "LINE is not in front: real keys would go elsewhere"
	before = {w[0] for w in windows()}
	size = logSize()
	realChord([0x11, 0x12, 0x10, 0x77])  # Control+Alt+Shift+F8

	def saveDialog():
		for hwnd, pid, cls, title in windows():
			if hwnd not in before and cls == "#32770" and pid in line.pids:
				return hwnd
		return None

	dialog = waitFor(saveDialog, 6)
	if dialog:
		user32.PostMessageW(dialog, 0x0111, 2, 0)  # IDCANCEL
		time.sleep(0.8)
		return True, "Save As opened (cancelled)"
	return False, "no Save As; bridge: " + lastLine(logSince(size))


def wrongRow(log, index):
	"""The bridge acted on another row than the one asked for (its log names model rows, which are
	the list's UIA children in order)."""
	rows = {int(n) for n in re.findall(r"message row (\d+)", log)}
	return bool(rows) and index not in rows


def lastLine(log):
	lines = [l for l in log.splitlines() if "[message-text]" not in l]
	return lines[-1][13:] if lines else "(nothing logged)"


def main():
	sys.stdout.reconfigure(encoding="utf-8")
	ap = argparse.ArgumentParser()
	ap.add_argument("--kinds", default="long,file,photo,video,voice,link")
	ap.add_argument("--save", action="store_true", help="also Ctrl+S on files, photos, videos, voice (real keys)")
	ap.add_argument("--max", type=int, default=3, help="rows per kind (newest first)")
	ap.add_argument("--file-wait", type=int, default=20, help="seconds for a file's program to show")
	ap.add_argument("--chat", help="refuse unless the message input names this chat")
	args = ap.parse_args()
	line = Line()
	inp = line.tagged("input_message")
	if args.chat and (not inp or args.chat not in (inp.CurrentName or "")):
		sys.exit("the open chat is not %r" % args.chat)
	rows = line.rows()
	if not rows:
		sys.exit("no chat is open (no tagged message list)")
	print("chat:", inp.CurrentName if inp else "?", "-", len(rows), "rows")
	wanted = args.kinds.split(",")
	picked = {kind: [] for kind in wanted}
	for index in range(len(rows) - 1, -1, -1):
		_el, name, height = rows[index]
		kind = kindOf(name, height)
		if kind in picked and len(picked[kind]) < args.max:
			picked[kind].append((index, name))
	results = []
	helpersBefore = helperFolders()
	for kind in wanted:
		if not picked[kind]:
			results.append((None, kind, "-", "no such message in this chat"))
			continue
		for index, name in picked[kind]:
			ok, detail = check(line, kind, index, name, args)
			results.append((ok, kind, name, detail))
			print("%-4s %-6s %s | %s" % (mark(ok), kind, name[:70], detail), flush=True)
			time.sleep(1.0)
			if args.save and kind in ("file", "photo", "video", "voice"):
				ok, detail = checkSave(line, kind, index)
				results.append((ok, kind + "+S", name, detail))
				print("%-4s %-6s %s | %s" % (mark(ok), kind + "+S", name[:70], detail), flush=True)
				time.sleep(1.0)
	helpersAfter = helperFolders()
	added = sorted(set(helpersAfter) - set(helpersBefore))
	dirty = sorted(f for f, themes in helpersAfter.items() if themes)
	if added or dirty:
		results.append((False, "helper", "-", "LINE installed %s again; platformthemes in %s" % (
			", ".join(os.path.basename(f) for f in added) or "nothing",
			", ".join(os.path.basename(f) for f in dirty) or "none")))
	else:
		results.append((True, "helper", "-", "LINE's helper folders untouched (%d)" % len(helpersAfter)))
	print("%-4s %-6s %s" % (mark(results[-1][0]), "helper", results[-1][3]))
	failed = [r for r in results if r[0] is False]
	print()
	for ok, kind, name, detail in results:
		if ok is None and name == "-":
			print("--   %-6s %s" % (kind, detail))
	print("%d passed, %d failed, %d not judged" % (sum(r[0] is True for r in results), len(failed),
	                                                sum(r[0] is None for r in results)))
	sys.exit(1 if failed else 0)


def mark(ok):
	return {True: "ok", False: "FAIL", None: "--"}[ok]


if __name__ == "__main__":
	main()
