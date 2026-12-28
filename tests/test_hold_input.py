import time
import unittest

import contextlib
import io
import sys
from unittest import mock

import test_host
import nx2ctl
from test_host import wait_for


class HoldInputTest(unittest.TestCase):
    setUpClass = classmethod(test_host.PluginTest.setUpClass.__func__)
    tearDownClass = classmethod(test_host.PluginTest.tearDownClass.__func__)
    setUp = test_host.PluginTest.setUp
    tearDown = test_host.PluginTest.tearDown
    start = test_host.PluginTest.start
    command = test_host.PluginTest.command
    file_command = test_host.PluginTest.file_command
    events = test_host.PluginTest.events
    traces = test_host.PluginTest.traces
    direct_fixture = test_host.PluginTest.direct_fixture
    run_direct_client = test_host.PluginTest.run_direct_client

    def send(self, command):
        return self.command(command)[0]

    def test_hold_press_screenshot_and_release(self):
        data = self.direct_fixture()
        self.start(NX2_TEST_DIRECT="1")
        self.assertTrue(self.send("press-held A").startswith("ERR"))
        self.assertEqual(self.events(), [])

        code, out, err = self.run_direct_client(["--usb", "hold-r"])
        self.assertEqual(code, 0, out + err)
        self.assertIn("OK holding R 15000", out)
        self.assertEqual(self.events()[-1], "buttons=128")

        code, out, err = self.run_direct_client(["--usb", "press-held", "A", "100"])
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.events()[-2:], ["buttons=129", "buttons=128"])
        self.assertEqual(self.command("direct-screenshot")[1], data)
        self.assertEqual(self.events()[-1], "buttons=128")
        self.assertEqual(self.send("press RIGHT 100"), "OK pressed RIGHT 100 while holding buttons")
        self.assertEqual(self.events()[-2:], [f"buttons={128 | 16384}", "buttons=128"])

        before = self.events()
        self.assertTrue(self.send("album-screenshot").startswith("ERR"))
        self.assertTrue(self.send("test A").startswith("ERR"))
        self.assertTrue(self.send("press-held UNKNOWN").startswith("ERR"))
        self.assertTrue(self.send("press-held A 5001").startswith("ERR"))
        self.assertEqual(self.events(), before)

        code, out, err = self.run_direct_client(["--usb", "release-r"])
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.events()[-1], "buttons=0")
        self.assertEqual(self.send("release-r"), "OK released buttons")
        self.assertEqual(self.send("press A"), "OK pressed A 100")
        self.assertEqual(self.events()[-2:], ["buttons=1", "buttons=0"])

    def test_timeout_is_fixed_and_blocks_later_presses(self):
        self.start()
        for value in ("0", "19", "30001", "-1", "abc", "999999999999999"):
            self.assertTrue(self.send(f"hold-r {value}").startswith("ERR"))
        self.assertEqual(self.events(), [])

        self.assertEqual(self.send("hold-r 700"), "OK holding R 700")
        time.sleep(0.35)
        self.assertTrue(self.send("hold-r 30000").startswith("ERR"))
        self.assertTrue(self.send("press-held A").startswith("OK"))
        wait_for(lambda: self.events()[-1] == "buttons=0", timeout=0.55)

        before = self.events()
        self.assertTrue(self.send("press-held A").startswith("ERR"))
        self.assertTrue(self.send("press A").startswith("ERR"))
        self.assertEqual(self.events(), before)
        self.assertEqual(self.send("release-r"), "OK released buttons")
        self.assertEqual(self.send("press A"), "OK pressed A 100")

        self.assertEqual(self.send("hold-r 30000"), "OK holding R 30000")
        self.assertEqual(self.send("detach"), "OK detached")
        self.assertEqual(self.events()[-3:], ["buttons=0", "detach", "release-work"])

    def test_timeout_while_main_thread_is_blocked(self):
        self.start(NX2_TEST_CAPTURE_BLOCK="1")
        self.assertEqual(self.send("hold-r 300"), "OK holding R 300")
        self.usb.write(b"blocked system-screenshot\n")
        wait_for(lambda: "capture blocked" in self.traces())
        wait_for(lambda: self.events()[-1] == "buttons=0", timeout=2)

    def test_timeout_during_combined_press(self):
        self.start()
        self.assertEqual(self.send("hold-r 100"), "OK holding R 100")
        # Host sleeps are accelerated; use the longest press to cross the deadline.
        reply = self.send("press-held A 5000")
        self.assertTrue(reply.startswith("ERR"), reply)
        self.assertEqual(self.events()[-1], "buttons=0")
        self.assertNotIn("buttons=1", self.events())

    def test_usb_release_clears_held_buttons(self):
        self.start()
        self.assertTrue(self.send("hold-r").startswith("OK"))
        self.assertEqual(self.send("release-usb"), "OK releasing USB for MTP")
        wait_for(lambda: "USB released for MTP" in (self.visible / "debug.log").read_text())
        self.assertEqual(self.events()[-1], "buttons=0")
        self.assertTrue(self.file_command("press A").startswith("ERR"))
        self.assertEqual(self.file_command("release-r"), "OK released buttons")

    def test_failed_release_detaches_controller(self):
        self.start()
        self.assertTrue(self.send("hold-r").startswith("OK"))
        (self.root / "fail-hid").write_text("release")
        self.assertTrue(self.send("release-r").startswith("ERR"))
        self.assertEqual(self.events()[-1], "detach")
        self.assertIn("controller=detached", self.send("status"))

    def test_watchdog_retries_failed_release(self):
        self.start()
        self.assertTrue(self.send("hold-r 200").startswith("OK"))
        (self.root / "fail-detach").touch()
        (self.root / "fail-hid").write_text("all")
        wait_for(lambda: "detach-failed" in self.events())
        (self.root / "fail-hid").unlink()
        wait_for(lambda: self.events()[-1] == "buttons=0")
        self.assertTrue(self.send("press A").startswith("ERR"))

    def test_failed_combined_press_releases_all(self):
        self.start()
        self.assertTrue(self.send("hold-r").startswith("OK"))
        (self.root / "fail-hid").write_text("combo")
        self.assertTrue(self.send("press-held A").startswith("ERR"))
        self.assertEqual(self.events()[-1], "buttons=0")

    def test_watchdog_failure_prevents_hold(self):
        self.start(NX2_TEST_THREAD_FAIL="1")
        self.assertTrue(self.send("hold-r").startswith("ERR input watchdog"))
        self.assertEqual(self.events(), [])
        self.assertTrue(self.send("press A").startswith("ERR input watchdog"))
        self.assertEqual(self.events(), [])


    def client(self, *args, success=True):
        code, out, err = self.run_direct_client(["--usb", *args])
        if success:
            self.assertEqual(code, 0, out + err)
        else:
            self.assertNotEqual(code, 0, out + err)
        return out, err

    def button_events(self, start=0):
        return [e for e in self.events()[start:] if e.startswith("buttons=")]

    def test_client_simultaneous_and_timed_holds(self):
        self.start()
        self.client("press", "A+B+ZL", "150")
        self.assertEqual(self.button_events(), [
            "buttons=0", f"buttons={1 | 2 | 256}", "buttons=0"])

        for button, mask in (("L", 64), ("HOME", 1 << 18), ("X+Y", 4 | 8)):
            start = len(self.events())
            out, _ = self.client("hold", button, "6000")
            self.assertIn(f"OK pressed {button} 6000", out)
            self.assertEqual(self.button_events(start), [f"buttons={mask}", "buttons=0"])

    def test_client_hold_any_button_and_press_another(self):
        self.start()
        self.client("hold", "L+ZL", "10000", "--keep")
        self.assertEqual(self.events()[-1], f"buttons={64 | 256}")
        self.client("press-held", "A+B", "100")
        self.assertEqual(self.events()[-2:], [
            f"buttons={64 | 256 | 1 | 2}", f"buttons={64 | 256}"])
        self.client("press", "L", "100")
        self.assertEqual(self.events()[-1], f"buttons={64 | 256}")
        self.client("hold", "X", "1000", success=False)
        self.assertEqual(self.events()[-1], f"buttons={64 | 256}")
        self.client("release")
        self.assertEqual(self.events()[-1], "buttons=0")

        before = self.events()
        self.client("press-held", "A", success=False)
        self.assertEqual(self.events(), before)

        self.client("hold", "DOWN", "250", "--keep")
        wait_for(lambda: self.events()[-1] == "buttons=0", timeout=2)
        self.client("press", "A+B", success=False)
        self.client("release")
        self.client("press", "B")

    def test_client_complete_hold_and_press_sequence(self):
        self.start()
        self.client("hold", "R", "1500", "--press", "A+X", "--press-ms", "100")
        self.assertEqual(self.button_events(), [
            "buttons=0", "buttons=128", f"buttons={128 | 1 | 4}",
            "buttons=128", "buttons=0"])

        start = len(self.events())
        (self.root / "fail-hid").write_text("combo")
        self.client("hold", "R", "1500", "--press", "A", success=False)
        self.assertEqual(self.button_events(start)[-1], "buttons=0")

    def test_client_rejects_invalid_controls_before_usb(self):
        invalid = [
            ["press", "A+"],
            ["press", "A++B"],
            ["press", "A+a"],
            ["press", "A+UNKNOWN"],
            ["press", "A+B", "5001"],
            ["hold", "UNKNOWN", "100"],
            ["hold", "A", "19"],
            ["hold", "A", "30001"],
            ["hold", "A", "300", "--press", "B"],
            ["hold", "A", "--press-ms", "100"],
            ["hold", "A", "--keep", "--press", "B"],
            ["press-held", "A+", "100"],
        ]
        with mock.patch.object(nx2ctl, "find_usb") as find:
            for args in invalid:
                with self.subTest(args=args):
                    with mock.patch.object(sys, "argv", ["nx2ctl.py", "--usb", *args]), \
                         contextlib.redirect_stderr(io.StringIO()):
                        with self.assertRaises(SystemExit) as cm:
                            nx2ctl.main()
                        self.assertEqual(cm.exception.code, 2)
            find.assert_not_called()

    def test_plugin_rejects_invalid_combinations(self):
        self.start()
        for command in ("press A+", "press A+A", "hold A+UNKNOWN 100",
                        "hold-start A 30001", "hold A 0",
                        "hold-press R UNKNOWN 1000", "hold-press R A 200 100"):
            self.assertTrue(self.send(command).startswith("ERR"), command)
        self.assertEqual(self.events(), [])

    def test_new_controls_require_direct_usb(self):
        with mock.patch.object(nx2ctl, "find_usb", return_value=None), \
             mock.patch.object(nx2ctl, "mtp_available", return_value=True), \
             mock.patch.object(nx2ctl, "mtp_command") as mtp:
            for args in (["press", "A+B"], ["hold", "L"], ["hold", "L", "--keep"],
                         ["press-held", "A"], ["release"]):
                with mock.patch.object(sys, "argv", ["nx2ctl.py", *args]), \
                     mock.patch.object(nx2ctl.tempfile, "gettempdir", return_value=str(self.root)), \
                     contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(nx2ctl.main(), 1)
            mtp.assert_not_called()


if __name__ == "__main__":
    unittest.main()
