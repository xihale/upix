"""Unit tests for Daemon.pid(), Daemon.signal(), and Daemon.kill9()."""

import os
import signal
import sys
import tempfile
import unittest
from unittest import mock

_SERVE_DIR = os.path.dirname(os.path.abspath(__file__))
_STRESS_DIR = os.path.join(os.path.dirname(_SERVE_DIR), "serve_stress")
if _SERVE_DIR not in sys.path:
    sys.path.insert(0, _SERVE_DIR)

from lib import Daemon  # noqa: E402


class TestDaemonPidAndSignal(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.daemon = Daemon(
            binary="upix-cli",
            work_dir=self._tmp.name,
            models_dir=self._tmp.name,
            model="NomosUni-SPAN-x2",
        )
        os.makedirs(os.path.dirname(self.daemon.pidfile), exist_ok=True)

    def tearDown(self):
        self._tmp.cleanup()

    def _write_pidfile(self, content):
        with open(self.daemon.pidfile, "wb") as f:
            if isinstance(content, str):
                content = content.encode("utf-8")
            f.write(content)

    def test_pid_single_line(self):
        self._write_pidfile("12345\n")
        self.assertEqual(self.daemon.pid(), 12345)

    def test_pid_single_line_no_newline(self):
        self._write_pidfile("4242")
        self.assertEqual(self.daemon.pid(), 4242)

    def test_pid_two_line_with_gpu_id(self):
        self._write_pidfile("54321\ngpu_id=0\n")
        self.assertEqual(self.daemon.pid(), 54321)

    def test_pid_two_line_with_negative_gpu_id(self):
        self._write_pidfile("98765\ngpu_id=-1\n")
        self.assertEqual(self.daemon.pid(), 98765)

    def test_pid_crlf_and_whitespace(self):
        self._write_pidfile("  6789 \t\r\ngpu_id=1\r\n")
        self.assertEqual(self.daemon.pid(), 6789)

    def test_pid_missing_file_returns_zero(self):
        self.assertEqual(self.daemon.pid(), 0)

    def test_pid_empty_and_malformed_return_zero(self):
        for content in ("", "\n", "   \n", "\n12345\n", "abc\n", "123abc\n", b"\xff\xfe\n"):
            with self.subTest(content=content):
                self._write_pidfile(content)
                self.assertEqual(self.daemon.pid(), 0)

    def test_pid_non_positive_returns_zero(self):
        for content in ("0\n", "-1\n", "-999\ngpu_id=0\n"):
            with self.subTest(content=content):
                self._write_pidfile(content)
                self.assertEqual(self.daemon.pid(), 0)

    def test_signal_valid_pid_calls_os_kill(self):
        self._write_pidfile("43210\ngpu_id=0\n")
        with mock.patch("lib.os.kill") as mock_kill:
            self.daemon.signal(signal.SIGTERM)
        mock_kill.assert_called_once_with(43210, signal.SIGTERM)

    def test_signal_invalid_pid_raises_and_never_calls_os_kill(self):
        cases = [None, "", "abc\n", "0\n", "-5\n"]
        for content in cases:
            with self.subTest(content=content):
                if content is None:
                    if os.path.exists(self.daemon.pidfile):
                        os.unlink(self.daemon.pidfile)
                else:
                    self._write_pidfile(content)
                with mock.patch("lib.os.kill") as mock_kill:
                    with self.assertRaises(RuntimeError):
                        self.daemon.signal(signal.SIGKILL)
                mock_kill.assert_not_called()

    def test_kill9_tolerates_missing_pidfile_and_kills_proc(self):
        proc = mock.MagicMock()
        proc.poll.return_value = None
        self.daemon.proc = proc
        with mock.patch("lib.os.kill") as mock_kill:
            self.daemon.kill9()
        mock_kill.assert_not_called()
        proc.kill.assert_called_once_with()

    def test_stress_alive_rejects_non_positive_pids(self):
        if _STRESS_DIR not in sys.path:
            sys.path.insert(0, _STRESS_DIR)
        import suite_lifecycle2

        for pid in (0, -1, -42):
            with self.subTest(pid=pid):
                with mock.patch("suite_lifecycle2.os.kill") as mock_kill:
                    self.assertFalse(suite_lifecycle2._alive(pid))
                mock_kill.assert_not_called()


if __name__ == "__main__":
    unittest.main()
