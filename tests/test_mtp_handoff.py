import os
import struct
import time
import unittest

import test_host
from test_host import wait_for


def nro(identifier, title=None):
    data = bytearray(0x3000)
    data[0x10:0x14] = b"NRO0"
    struct.pack_into("<I", data, 0x18, 0x3000)
    struct.pack_into("<7I", data, 0x20, 0, 0x1000, 0x1000, 0x1000, 0x2000, 0x1000, 0)
    data[0x40:0x60] = bytes([identifier]) * 32
    if title is not None:
        nacp = bytearray(0x3000)
        encoded = title.encode()
        nacp[:len(encoded)] = encoded
        assets = b"ASET" + b"\0" * 4 + struct.pack("<6Q", 0, 0, 56, len(nacp), 0, 0)
        data += assets + nacp
    return bytes(data)


class MtpHandoffTest(unittest.TestCase):
    setUpClass = classmethod(test_host.PluginTest.setUpClass.__func__)
    tearDownClass = classmethod(test_host.PluginTest.tearDownClass.__func__)
    setUp = test_host.PluginTest.setUp
    tearDown = test_host.PluginTest.tearDown
    start = test_host.PluginTest.start
    command = test_host.PluginTest.command
    file_command = test_host.PluginTest.file_command
    traces = test_host.PluginTest.traces

    def publish(self, name, data):
        target = self.root / name
        temporary = self.root / (name + ".tmp")
        temporary.write_bytes(data[:0x80])
        os.replace(temporary, target)

    def log(self):
        return (self.visible / "debug.log").read_text()

    def install(self, renamed=False):
        self.mtp = nro(1, "NS2xUSBDirect" if renamed else None)
        self.other = nro(2)
        if renamed:
            directory = self.root / "switch/custom"
            directory.mkdir()
            (directory / "transfer.nro").write_bytes(self.mtp)
        else:
            (self.root / "switch/NS2xUSBDirect.nro").write_bytes(self.mtp)
        self.publish("mock-other", self.other)

    def starts(self):
        return self.traces().count("usb logged")

    def test_automatic_release_and_reconnect(self):
        self.install(renamed=True)
        self.start(NX2_TEST_MTP="1")
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        self.assertEqual(self.command("hold-start R 10000")[0].split()[0], "OK")

        for cycle in range(2):
            self.publish("mock-mtp", self.mtp)
            wait_for(lambda: self.log().count("USB automatically released for MTP") == cycle + 1)
            self.assertIn("OK nx2-autodev 1.5.0", self.file_command("status"))
            time.sleep(0.7)
            self.assertEqual(self.starts(), cycle + 1)
            (self.root / "mock-mtp").unlink()
            wait_for(lambda: self.starts() == cycle + 2)
            self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")

        events = (self.root / "events.txt").read_text().splitlines()
        self.assertEqual(events[-1], "buttons=0")

    def test_manual_release_remains_manual(self):
        self.install()
        self.start(NX2_TEST_MTP="1")
        self.assertEqual(self.command("release-usb")[0], "OK releasing USB for MTP")
        wait_for(lambda: "USB released for MTP" in self.log())
        self.publish("mock-mtp", self.mtp)
        wait_for(lambda: "USB automatically released for MTP" in self.log())
        (self.root / "mock-mtp").unlink()
        wait_for(lambda: "USB remains manually released" in self.log())
        time.sleep(0.2)
        self.assertEqual(self.starts(), 1)
        self.assertIn("direct USB will resume in 5 seconds", self.file_command("resume-usb"))
        wait_for(lambda: self.starts() == 2, timeout=10)

    def test_manual_resume_waits_for_mtp_exit(self):
        self.install()
        self.publish("mock-mtp", self.mtp)
        self.start(NX2_TEST_MTP="1")
        self.assertEqual(self.file_command("release-usb"), "OK USB released for MTP")
        self.assertIn("after the MTP app closes", self.file_command("resume-usb"))
        time.sleep(0.7)
        # The initial startup may briefly open USB before monitoring begins.
        before = self.starts()
        time.sleep(0.3)
        self.assertEqual(self.starts(), before)
        (self.root / "mock-mtp").unlink()
        wait_for(lambda: self.starts() == before + 1, timeout=10)
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")

    def test_process_exit_restores_usb(self):
        self.install()
        self.start(NX2_TEST_MTP="1")
        self.publish("mock-mtp", self.mtp)
        wait_for(lambda: "USB automatically released for MTP" in self.log())
        self.publish("mock-no-process", self.other)
        wait_for(lambda: self.starts() == 2)

    def test_launch_releases_usb_before_pressing_button(self):
        self.install()
        self.start(NX2_TEST_MTP="1")
        self.assertEqual(self.command("launch-mtp")[0], "OK launching MTP app")
        wait_for(lambda: "detach after MTP launch" in self.log())
        log = self.log()
        self.assertLess(log.index("USB released before launching MTP application"),
                        log.index("before hiddbgSetHdlsState"))
        self.publish("mock-mtp", self.mtp)
        time.sleep(0.7)
        self.assertEqual(self.starts(), 1)
        (self.root / "mock-mtp").unlink()
        wait_for(lambda: self.starts() == 2)

    def test_button_wait_releases_usb(self):
        self.install()
        self.start(NX2_TEST_MTP="1")
        self.usb.write(b"press1 press A 5000\n")
        wait_for(lambda: (self.root / "events.txt").exists() and
                 "buttons=1" in (self.root / "events.txt").read_text())
        self.publish("mock-mtp", self.mtp)
        wait_for(lambda: "USB automatically released for MTP" in self.log(), timeout=2)
        self.assertEqual(self.starts(), 1)
        (self.root / "mock-mtp").unlink()
        wait_for(lambda: self.starts() == 2)


if __name__ == "__main__":
    unittest.main()
