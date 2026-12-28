import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import homebrew


class FakeScreen:
    def __init__(self, console):
        self.console = console
        self.data = b"image"
        self.path = console.path
        self.app = console.app
        self.dialog = console.dialog
        self.title = console.entries[console.path][console.index] if console.path is not None else ""

    def menu_path(self):
        return None if self.app or self.dialog else self.path

    def has_menu_logo(self):
        return not self.app

    def blank(self):
        return False

    def text(self, name):
        if name == "title":
            return self.title
        if name == "action":
            return "Open" if self.title == "nested" else "Launch"
        raise AssertionError(name)


class FakeConsole:
    def __init__(self):
        self.path = "switch"
        self.index = 0
        self.app = False
        self.dialog = False
        self.entries = {
            "switch": ["nested", "Other.nro", "KaihenHello.nro"],
            "switch/nested": ["Nested.nro"],
        }
        self.files = {
            "switch": {"nested": ("d", 0), "Other.nro": ("f", 128), "KaihenHello.nro": ("f", 128)},
            "switch/nested": {"Nested.nro": ("f", 128), "Second.nro": ("f", 128)},
        }
        self.buttons = []
        self.launched = []

    def press(self, button):
        self.buttons.append(button)
        if self.app:
            if button == "PLUS":
                self.app = False
                self.path = "switch"
                self.index = 0
        elif button == "RIGHT":
            self.index = min(self.index + 1, len(self.entries[self.path]) - 1)
        elif button == "LEFT":
            self.index = max(self.index - 1, 0)
        elif button == "B":
            self.path = homebrew.parent(self.path)
            self.index = 0
        elif button == "A":
            title = self.entries[self.path][self.index]
            if title == "nested":
                self.path = "switch/nested"
                self.index = 0
            else:
                self.app = True
                self.launched.append(title)


class HomebrewTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.console = c = FakeConsole()
        s = self.session = homebrew.Session.__new__(homebrew.Session)
        s.screen = None

        def capture():
            s.screen = FakeScreen(c)
            return s.screen

        def press(button):
            c.press(button)
            return capture()

        s.capture = capture
        s.press = press
        s.list = lambda directory: c.files[directory]
        s.metadata = lambda path: [path.rsplit("/", 1)[-1]]
        state = mock.patch.object(homebrew, "STATE", Path(self.tmp.name) / "state.json")
        state.start()
        self.addCleanup(state.stop)
        sleep = mock.patch.object(homebrew.time, "sleep")
        sleep.start()
        self.addCleanup(sleep.stop)

    def test_launch_and_close(self):
        self.assertIn("OK launched", self.session.launch("sdmc:/switch/KaihenHello.nro"))
        self.assertEqual(self.console.launched, ["KaihenHello.nro"])
        self.assertIn("returned to hbmenu", self.session.close())
        self.assertFalse(self.console.app)
        self.assertIsNone(homebrew.load_state())

    def test_launch_in_subdirectory(self):
        self.session.launch("/switch/nested/Nested.nro")
        self.assertEqual(self.console.launched, ["Nested.nro"])

    def test_search_left(self):
        self.console.index = 2
        self.session.launch("/switch/Other.nro")
        self.assertEqual(self.console.launched, ["Other.nro"])

    def test_launch_mtp_uses_automatic_handoff(self):
        c = self.console
        c.entries["switch"][1] = "NS2xUSBDirect.nro"
        c.files["switch"]["NS2xUSBDirect.nro"] = c.files["switch"].pop("Other.nro")
        commands = []

        def request(command):
            commands.append(command)
            if command == "status":
                return "OK nx2-autodev 1.5.0 caps:sc=open", None
            if command == "launch-mtp":
                return "OK launching MTP app", None
            raise AssertionError(command)

        self.session.request = request
        device = Path(self.tmp.name) / "usb" / "1-1"
        device.mkdir(parents=True)
        (device / "idVendor").write_text("057e\n")
        (device / "idProduct").write_text("201d\n")
        (device / "product").write_text("Nintendo Switch 2\n")
        real_path = Path

        def path(value):
            return real_path(self.tmp.name) / "usb" if value == "/sys/bus/usb/devices" else real_path(value)

        with mock.patch.object(homebrew, "Path", side_effect=path):
            result = self.session.launch("/switch/NS2xUSBDirect.nro")
        self.assertIn("MTP USB device detected", result)
        self.assertEqual(commands, ["status", "launch-mtp"])
        self.assertTrue(self.session.mtp_handoff)
        self.assertNotIn("A", c.buttons[1:])

    def test_dialog_prevents_confirmation(self):
        self.console.dialog = True
        with self.assertRaises(RuntimeError):
            self.session.launch("/switch/KaihenHello.nro")
        self.assertEqual(self.console.buttons, [])

    def test_duplicate_name_prevents_launch(self):
        self.session.metadata = lambda path: ["Same"]
        with self.assertRaises(RuntimeError):
            self.session.launch("/switch/KaihenHello.nro")
        self.assertEqual(self.console.buttons, [])

    def test_close_does_not_exit_hbmenu_or_unknown_app(self):
        self.assertEqual(self.session.close(), "OK already in hbmenu")
        self.console.app = True
        with self.assertRaises(RuntimeError):
            self.session.close()
        self.assertEqual(self.console.buttons, [])

    def test_invalid_and_protected_paths(self):
        for path in ("/switch/../game.nro", "/game.nro", "/switch/file.txt",
                     "/switch/Flipendo-HP2-Switch2.nro", "/switch/Witcher/game.nro"):
            with self.assertRaises(RuntimeError):
                self.session.launch(path)
        self.assertEqual(self.console.buttons, [])


if __name__ == "__main__":
    unittest.main()
