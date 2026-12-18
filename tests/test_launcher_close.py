# SPDX-FileCopyrightText: Copyright 2026 bbport contributors
# SPDX-License-Identifier: GPL-2.0-or-later
"""The launcher's "close when the game exits" setting (#399): the window closes after a clean
exit only."""
import unittest
from unittest import mock

# The launcher module, loaded there without GTK (with launcher/ on the path).
from test_launcher_gpu import launcher
import bbport_i18n  # noqa: E402


class LauncherCloseTests(unittest.TestCase):
    def window(self, enabled, stopped=False):
        window = mock.MagicMock()
        window.close_after_game_row.get_active.return_value = enabled
        window.stopped = stopped
        return window

    def game(self, status=None):
        """A finished game process: its exit status, or None when a signal ended it."""
        process = mock.MagicMock()
        process.get_if_exited.return_value = status is not None
        process.get_exit_status.return_value = status
        return process

    def exit(self, window, process):
        launcher.LauncherWindow.on_exit(window, process, None)
        return window.close.called

    def test_off_by_default(self):
        self.assertIs(launcher.DEFAULTS["close_after_game"], False)
        item = next(item for section in launcher.SETTINGS_SCHEMA["sections"]
                    for item in section["items"] if item["key"] == "close_after_game")
        self.assertIs(item["default"], False)
        # The Windows launcher draws every item that is not Linux's own, and has no code for it.
        self.assertEqual(item["platforms"], ["linux"])
        self.assertFalse(self.exit(self.window(enabled=False), self.game(0)))

    def test_clean_exit_closes_the_window(self):
        window = self.window(enabled=True)
        self.assertTrue(self.exit(window, self.game(0)))
        # The log line and the launch button are done first: closing stores the settings.
        self.assertIsNone(window.process)
        window.append_log.assert_called_once()

    def test_crash_keeps_the_window_and_its_log(self):
        self.assertFalse(self.exit(self.window(enabled=True), self.game(139)))
        self.assertFalse(self.exit(self.window(enabled=True), self.game(23)))
        self.assertFalse(self.exit(self.window(enabled=True), self.game(None)))  # killed by a signal

    def test_game_stopped_from_the_window_keeps_it(self):
        # run.sh may still end with 0 after the launcher's SIGTERM.
        self.assertFalse(self.exit(self.window(enabled=True, stopped=True), self.game(0)))

    def test_title_translated_in_every_language(self):
        title = "Закрывать лаунчер после выхода из игры"
        for table in ("EN", "PT_BR", "ZH_CN", "FR_FR"):
            self.assertIn(title, getattr(bbport_i18n, table), table)


if __name__ == "__main__":
    unittest.main()
