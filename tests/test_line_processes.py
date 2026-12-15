"""Tests how the add-on reads tasklist's output to find LINE (addon/appModules/line/bridge.py and
addon/installTasks.py), issue #36.

tasklist writes in the console's code page, while Python decodes as UTF-8 by default since 3.15
(NVDA 2027; before, in Windows' ANSI code page). A stand-in for tasklist writes the bytes, so the
result does not depend on the programs running or on Windows' language. NVDA's modules are replaced
by stubs; LINE is not touched.

Usage: python tests/test_line_processes.py  (with -X utf8=1, an older Python decodes as 3.15 does)
"""

import builtins
import importlib.util
import os
import subprocess
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

ADDON = Path(__file__).resolve().parents[1] / "addon"
OTHER_PROGRAM = "記事本.exe"
NO_MATCH = "資訊: 沒有執行中的工作符合指定的準則。\r\n"


def _load(name, path):
	stubs = {n: types.ModuleType(n) for n in ("addonHandler", "core", "gui", "logHandler", "ui", "wx")}
	stubs["addonHandler"].initTranslation = lambda: None
	stubs["logHandler"].log = mock.Mock()
	spec = importlib.util.spec_from_file_location(name, path)
	module = importlib.util.module_from_spec(spec)
	with mock.patch.dict(sys.modules, stubs), mock.patch.object(builtins, "_", str, create=True):
		spec.loader.exec_module(module)
	return module


bridge = _load("processes_test_bridge", ADDON / "appModules" / "line" / "bridge.py")
installTasks = _load("processes_test_installTasks", ADDON / "installTasks.py")
_run = subprocess.run


def _tasklist(output):
	"""subprocess.run, with a program that writes `output` (bytes) in place of tasklist."""

	def run(args, **kwargs):
		assert args[0] == "tasklist", args
		return _run([sys.executable, "-c", "import sys; sys.stdout.buffer.write(%r)" % output], **kwargs)

	return mock.patch.object(subprocess, "run", run)


def _row(name, pid):
	return '"%s","%d","Console","1","12,345 K"\r\n' % (name, pid)


class LineProcesses(unittest.TestCase):
	def test_names_of_other_programs(self):
		listing = (
			_row("System Idle Process", 0) + _row(OTHER_PROGRAM, 11) + _row("LINE.exe", 22)
			+ _row("LineCall.exe", 33) + _row(OTHER_PROGRAM, 44) + _row("LineMediaPlayer.exe", 55)
		)
		expected = [("line.exe", 22), ("linecall.exe", 33), ("linemediaplayer.exe", 55)]
		for codePage in ("cp950", "cp936", "cp932", "utf-8"):
			with self.subTest(codePage), _tasklist(listing.encode(codePage, "replace")):
				self.assertEqual(bridge._lineProcesses(), expected)

	def test_every_byte(self):
		# For example 0x81 (ü in cp437 and cp850) means nothing in cp1252: Western Windows could fail before 3.15 too.
		listing = b"".join(b'"%c.exe","11","Console","1","1 K"\r\n' % byte for byte in range(0x80, 0x100))
		with _tasklist(listing + _row("LINE.exe", 22).encode("ascii")):
			self.assertEqual(bridge._lineProcesses(), [("line.exe", 22)])

	def test_no_programs(self):
		with _tasklist(b""):
			self.assertEqual(bridge._lineProcesses(), [])


class Uninstall(unittest.TestCase):
	def test_line_not_running(self):
		for codePage in ("cp950", "utf-8"):
			with self.subTest(codePage), _tasklist(NO_MATCH.encode(codePage)):
				self.assertEqual(installTasks._runningLineDirs(), [])

	def test_line_running(self):
		# This Python's process stands in for LINE.exe: its folder is the one reported.
		with _tasklist(_row("LINE.exe", os.getpid()).encode("cp950")):
			dirs = installTasks._runningLineDirs()
		self.assertEqual(len(dirs), 1)
		self.assertTrue(os.path.isdir(dirs[0]), dirs)


class Tasklist(unittest.TestCase):
	def test_real_output(self):
		"""Windows' own tasklist, with whatever runs now and in Windows' language."""
		self.assertIsInstance(bridge._lineProcesses(), list)
		self.assertIsInstance(installTasks._runningLineDirs(), list)


if __name__ == "__main__":
	unittest.main()
