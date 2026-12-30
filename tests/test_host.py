#!/usr/bin/env python3
import contextlib
import io
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import nx2ctl


def wait_for(fn, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            value = fn()
            if value:
                return value
        except FileNotFoundError:
            pass
        time.sleep(0.05)
    raise AssertionError("Timed out waiting for plugin")


class PluginTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.build.name) / "plugin"
        subprocess.run([
            "cc", "-pthread", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-DALBUM_WAIT_MS=4000",
            "-I", str(ROOT / "tests/mock"), str(ROOT / "src/main.c"),
            "-o", str(cls.binary),
        ], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "kaihen/plugins").mkdir(parents=True)
        self.visible = self.root / "switch/nx2-autodev"
        self.visible.mkdir(parents=True)
        (self.root / "SWITCH2").touch()
        (self.root / "kaihen/plugin-status.txt").write_text("nx2-caps-hid-probe running\n")
        (self.root / "kaihen/hen-log.txt").write_text("HEN diagnostic\n")
        (self.visible / "command.txt").write_text("stale press A\n")
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(str(self.root / "host.sock"))
        self.sock.settimeout(15)
        self.proc = None
        self.usb = nx2ctl.DirectUSB.__new__(nx2ctl.DirectUSB)
        self.usb.buffer = bytearray()
        self.usb.write = lambda data: self.sock.sendto(data, str(self.root / "usb.sock"))
        self.usb.read_more = lambda deadline, limit=4096: self.usb.buffer.extend(self.sock.recv(4096))

    def tearDown(self):
        self.sock.close()
        if self.proc:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        self.tmp.cleanup()

    def start(self, default_mtp=False, **extra):
        if not default_mtp:
            (self.visible / "direct-usb.flag").touch()
        env = dict(os.environ, NX2_TEST_ROOT=str(self.root), **extra)
        self.proc = subprocess.Popen([str(self.binary)], env=env)
        wait_for(lambda: "USB commands ready" in (self.visible / "debug.log").read_text())

    def command(self, command):
        return self.usb.request(command, timeout=5)

    def file_command(self, command):
        ident = os.urandom(8).hex()
        (self.visible / "command.txt").write_text(f"{ident} {command}\n")

        def result():
            text = (self.visible / "response.txt").read_text()
            return text if text.startswith(ident + " ") and text.endswith("\n") else None
        return wait_for(result)[len(ident) + 1:].strip()

    def events(self):
        p = self.root / "events.txt"
        return p.read_text().splitlines() if p.exists() else []

    def test_commands_and_logs(self):
        self.start()
        self.assertEqual(self.events(), [])
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        wait_for(lambda: (self.visible / "kaihen-plugin-status.txt").read_text() ==
                 "nx2-caps-hid-probe running\n")
        wait_for(lambda: (self.visible / "kaihen-hen-log.txt").read_text() == "HEN diagnostic\n")

        self.assertIn("caps:sc=open hid:dbg=open", self.command("status")[0])
        _, image = self.command("system-screenshot")
        self.assertEqual(image, b"\xff\xd8\xff\xd9")
        self.assertEqual((self.visible / "screenshot.jpg").read_bytes(), image)

        self.assertTrue(self.command("press UNKNOWN")[0].startswith("ERR"))
        self.assertTrue(self.command("press A 9000")[0].startswith("ERR"))
        self.assertEqual(self.events(), [])
        self.assertEqual(self.command("press a 100")[0], "OK pressed a 100")
        self.assertEqual(self.events(), ["work", "attach", "buttons=0", "buttons=1", "buttons=0"])

        reply, _ = self.command("press B")
        self.assertTrue(reply.startswith("OK pressed B"))
        self.assertEqual(self.command("detach")[0], "OK detached")
        self.assertEqual(self.events()[-2:], ["detach", "release-work"])

        (self.root / "kaihen/hen-log.txt").write_text("updated\n")
        self.assertTrue(self.command("logs")[0].startswith("OK mirrored 2"))
        self.assertEqual((self.visible / "kaihen-hen-log.txt").read_text(), "updated\n")

        (self.visible / "response.txt").unlink(missing_ok=True)
        (self.visible / "command.txt").write_text("file1 press X")
        time.sleep(0.2)
        self.assertFalse((self.visible / "response.txt").exists())
        with (self.visible / "command.txt").open("a") as f:
            f.write("\n")
        response = wait_for(lambda: (self.visible / "response.txt").read_text())
        self.assertEqual(response, "file1 OK pressed X 100\n")
        self.assertFalse((self.visible / "command.txt").exists())

        # The file response is written before the command's final trace entry.
        wait_for(lambda: "after file command id=file1" in (self.visible / "debug.log").read_text())
        hidden = self.root / "kaihen/plugins/nx2-caps-hid-probe"
        self.assertEqual((hidden / "probe.log").read_bytes(), (self.visible / "probe.log").read_bytes())
        self.assertEqual((hidden / "debug.log").read_bytes(), (self.visible / "debug.log").read_bytes())
        self.assertFalse((self.visible / "token.txt").exists())
        self.assertFalse((self.visible / "address.txt").exists())

        self.assertEqual(self.command("release-usb")[0], "OK releasing USB for MTP")
        wait_for(lambda: "USB released for MTP" in (self.visible / "debug.log").read_text())
        self.assertIn("caps:sc=open", self.file_command("status"))

    def run_mtp_client(self, args):
        real_run = subprocess.run

        def fake_run(cmd, **kwargs):
            if cmd[0] == "gio":
                self.assertEqual(cmd[-1], nx2ctl.MTP_URI + "/command.txt")
                shutil.copyfile(cmd[-2], self.visible / "command.txt")
                return subprocess.CompletedProcess(cmd, 0, "", "")
            return real_run(cmd, **kwargs)

        with mock.patch.object(nx2ctl, "MTP_ROOT", self.root), \
             mock.patch.object(nx2ctl, "find_usb", return_value=None), \
             mock.patch.object(nx2ctl.subprocess, "run", side_effect=fake_run), \
             mock.patch.object(sys, "argv", ["nx2ctl.py", *args]), \
             contextlib.redirect_stdout(io.StringIO()) as out:
            code = nx2ctl.main()
        return code, out.getvalue()

    def test_pc_client_mtp_and_capture_fallback(self):
        (self.visible / "mtp-only.flag").touch()
        self.start(NX2_TEST_CAPTURE_FALLBACK="1")
        self.assertFalse((self.root / "usb.sock").exists())
        output = self.root / "shot.jpg"
        code, out = self.run_mtp_client(["--mtp", "system-screenshot", str(output)])
        self.assertEqual(code, 0, out)
        self.assertEqual(output.read_bytes(), b"\xff\xd8\xff\xd9")
        code, out = self.run_mtp_client(["--mtp", "press", "DOWN"])
        self.assertEqual(code, 0, out)
        self.assertIn("OK pressed DOWN", out)

    def test_capture_failure_does_not_press(self):
        (self.root / "Nintendo").mkdir()
        (self.root / "Nintendo/Album").write_text("not a directory")
        self.start(NX2_TEST_CAPTURE_FAIL="1")
        self.assertTrue(self.command("test A")[0].startswith("ERR album fallback failed"))
        self.assertEqual(self.events(), [])

    def test_usb_initialization_failure_keeps_mtp(self):
        self.start(NX2_TEST_USB_FAIL="1")
        self.assertIn("usbCommsInitializeEx: FAIL", (self.visible / "debug.log").read_text())
        self.assertIn("OK nx2-autodev", self.file_command("status"))


    def traces(self):
        p = self.root / "trace.txt"
        return p.read_text().splitlines() if p.exists() else []

    def test_startup_starts_usb_without_display_or_capture(self):
        self.start(NX2_TEST_CAPTURE_BLOCK="1")
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        wait_for(lambda: (self.visible / "kaihen-hen-log.txt").exists())
        self.assertIn("1.5.0", self.command("status")[0])
        self.assertEqual(self.traces(), ["usb logged"])
        self.assertFalse((self.visible / "screenshot.jpg").exists())

        # A requested screenshot may block, but its entry must already be logged.
        self.usb.write(b"blocked system-screenshot\n")
        wait_for(lambda: "capture blocked" in self.traces())
        self.assertEqual(self.traces(), ["usb logged", "capture logged", "capture blocked"])
        log = (self.visible / "debug.log").read_text()
        self.assertLess(log.index("USB command channel started"),
                        log.index("before capsscCaptureJpegScreenShot"))
        self.assertNotIn("after capsscCaptureJpegScreenShot", log)

    def test_capture_and_input_trace_completion(self):
        self.direct_fixture()
        self.start(NX2_TEST_DIRECT="1")
        self.assertTrue(self.command("system-screenshot")[0].startswith("OK screenshot"))
        self.assertTrue(self.command("test A")[0].startswith("OK screenshot"))
        self.assertEqual(self.command("detach")[0], "OK detached")
        log = (self.visible / "debug.log").read_text()
        for name in ["capsscInitialize", "hiddbgInitialize", "usbCommsInitializeEx",
                     "capsscCaptureJpegScreenShot", "hiddbgAttachHdlsVirtualDevice",
                     "hiddbgSetHdlsState", "hiddbgDetachHdlsVirtualDevice"]:
            self.assertIn("before " + name, log)
            self.assertIn("after " + name, log)
            self.assertLess(log.index("before " + name), log.index("after " + name))
        self.assertNotIn("viInitialize", self.traces())


    def test_default_startup_keeps_direct_usb_until_explicit_release(self):
        self.start(default_mtp=True)
        self.assertIn("OK nx2-autodev 1.5.0", self.command("status")[0])
        time.sleep(1.2)
        self.assertNotIn("USB released", (self.visible / "debug.log").read_text())
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        self.assertEqual(self.traces(), ["usb logged"])
        self.assertEqual(self.command("release-usb")[0], "OK releasing USB for MTP")
        wait_for(lambda: "USB released for MTP" in (self.visible / "debug.log").read_text())
        self.assertIn("direct USB will resume", self.file_command("resume-usb"))
        wait_for(lambda: self.traces().count("usb logged") == 2, timeout=10)
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")

    def test_mtp_only_flag_leaves_usb_free(self):
        (self.visible / "mtp-only.flag").touch()
        self.start(default_mtp=True)
        self.assertIn("OK nx2-autodev 1.5.0", self.file_command("status"))
        self.assertEqual(self.traces(), [])
        self.assertFalse((self.root / "usb.sock").exists())
        self.assertIn("direct USB will resume", self.file_command("resume-usb"))
        wait_for(lambda: (self.root / "usb.sock").exists(), timeout=10)
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        self.assertEqual(self.file_command("release-usb"), "OK USB released for MTP")

    def album_fixture(self):
        from PIL import Image
        import struct
        out = io.BytesIO()
        Image.new("RGB", (32, 32), (20, 100, 180)).save(out, format="JPEG")
        # Album images can exceed the caps:sc buffer and contain trailing metadata.
        data = out.getvalue() + b"metadata" + bytes(0x90000)
        (self.root / "album-fixture.bin").write_bytes(data)

        def box(kind, payload):
            return struct.pack(">I", len(payload) + 8) + kind + payload

        video = (box(b"ftyp", b"isom" + bytes(12)) +
                 box(b"mdat", bytes(range(256)) * 4096) +
                 box(b"moov", b"movie") + bytes(32))
        (self.root / "video-fixture.bin").write_bytes(video)
        directory = self.root / "Nintendo/Album/2026/12/28"
        directory.mkdir(parents=True)
        (directory / "0.jpg").write_bytes(b"\xff\xd8\xff\xd9")
        (directory / "0.mp4").write_bytes(video[:32])
        return directory, data, video

    def test_album_fallback(self):
        directory, data, video = self.album_fixture()
        self.start(NX2_TEST_CAPTURE_FAIL="1", NX2_TEST_ALBUM="1")
        self.assertNotIn("Album", (self.visible / "debug.log").read_text())
        reply, image = self.usb.request("screenshot", timeout=10)
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        self.assertEqual(image, data)
        self.assertFalse((self.visible / "screenshot.jpg").exists())
        self.assertEqual(self.events()[-2:], ["detach", "release-work"])
        self.assertIn("controller=detached", self.command("status")[0])

        reply = self.file_command("album-screenshot")
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        reply, image = self.usb.request("test B", timeout=10)
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        self.assertEqual(image, data)
        self.assertEqual((self.visible / "before.jpg").read_bytes(), data)
        self.assertEqual((directory / "0.jpg").read_bytes(), b"\xff\xd8\xff\xd9")
        self.assertEqual((directory / "0.mp4").read_bytes(), video[:32])

    def test_album_video_direct_usb(self):
        directory, _, video = self.album_fixture()
        self.start(NX2_TEST_ALBUM="1")
        reply, received = self.usb.request("video", timeout=10)
        self.assertEqual(reply, f"OK video {len(video)}")
        self.assertEqual(received, video)
        self.assertIn("capture video", self.traces())
        self.assertEqual(self.events()[-2:], ["detach", "release-work"])
        self.assertEqual(len(list(directory.glob("*.mp4"))), 2)
        self.assertEqual((directory / "0.mp4").read_bytes(), video[:32])
        self.assertFalse((self.visible / "video.mp4").exists())

    def test_album_first_capture_creates_directory(self):
        directory, data, _ = self.album_fixture()
        shutil.rmtree(self.root / "Nintendo")
        self.start(NX2_TEST_ALBUM="1")
        reply, image = self.usb.request("album-screenshot", timeout=10)
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        self.assertEqual(image, data)

    def test_album_timeout_does_not_return_old_image(self):
        directory, _, _ = self.album_fixture()
        self.start(NX2_TEST_CAPTURE_FAIL="1", NX2_TEST_ALBUM="1",
                   NX2_TEST_ALBUM_NO_NEW="1")
        reply, image = self.usb.request("test A", timeout=15)
        self.assertTrue(reply.startswith("ERR album fallback failed"), reply)
        self.assertIsNone(image)
        self.assertEqual(sorted(p.name for p in directory.iterdir()), ["0.jpg", "0.mp4"])
        presses = [e for e in self.events() if e.startswith("buttons=") and e != "buttons=0"]
        self.assertEqual(presses, [f"buttons={1 << 19}"])
        self.assertEqual(self.events()[-2:], ["detach", "release-work"])

    def test_mtp_client_album(self):
        directory, data, video = self.album_fixture()
        (self.visible / "mtp-only.flag").touch()
        self.start(NX2_TEST_CAPTURE_FAIL="1", NX2_TEST_ALBUM="1")
        for action, suffix, expected in (
            ("album-screenshot", ".jpg", data),
            ("screenshot", ".jpg", data),
            ("video", ".mp4", video),
        ):
            output = self.root / (action + suffix)
            code, out = self.run_mtp_client(["--mtp", action, str(output)])
            self.assertEqual(code, 0, out)
            self.assertEqual(output.read_bytes(), expected)
            self.assertEqual(self.events()[-2:], ["detach", "release-work"])
        self.assertEqual((directory / "0.jpg").read_bytes(), b"\xff\xd8\xff\xd9")
        self.assertEqual((directory / "0.mp4").read_bytes(), video[:32])

    def test_album_invalid_video_is_not_returned(self):
        directory, _, _ = self.album_fixture()
        (self.root / "video-fixture.bin").write_bytes(b"\x00\x00\x00\x18ftyp" + bytes(16))
        self.start(NX2_TEST_ALBUM="1")
        reply, received = self.usb.request("video", timeout=15)
        self.assertTrue(reply.startswith("ERR album video"), reply)
        self.assertIsNone(received)
        self.assertTrue((directory / "0.mp4").exists())
        self.assertEqual(self.events()[-2:], ["detach", "release-work"])


    def direct_fixture(self):
        from PIL import Image
        out = io.BytesIO()
        Image.new("RGB", (32, 32), (180, 80, 20)).save(out, format="JPEG")
        data = out.getvalue()
        (self.root / "direct-fixture.bin").write_bytes(data)
        return data

    def test_direct_screenshot_and_recording(self):
        data = self.direct_fixture()
        directory, _, _ = self.album_fixture()
        before = sorted(p.name for p in directory.iterdir())
        self.start(default_mtp=True, NX2_TEST_DIRECT="1")
        self.assertEqual(self.traces(), ["usb logged"])

        reply, image = self.command("screenshot")
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        self.assertEqual(image, data)
        self.assertEqual(self.traces()[-2:], ["direct capture", "direct closed"])

        self.assertTrue(self.command("record-frame")[0].startswith("ERR"))
        self.assertEqual(self.command("record-start")[1], data)
        self.assertEqual(self.command("record-frame")[1], data)
        self.assertEqual(self.command("record-frame")[1], data)
        self.assertEqual(self.command("record-stop")[0], "OK recording stopped")
        self.assertTrue(self.command("record-frame")[0].startswith("ERR"))

        self.assertEqual(self.command("record-start")[1], data)
        self.assertIn("OK nx2-autodev", self.command("status")[0])
        self.assertEqual(self.traces()[-1], "direct closed")

        self.assertTrue(self.command("test A")[0].startswith("OK screenshot"))
        self.assertEqual((self.visible / "before.jpg").read_bytes(), data)
        self.assertFalse((self.visible / "screenshot.jpg").exists())
        self.assertEqual(before, sorted(p.name for p in directory.iterdir()))
        self.assertNotIn("capture screenshot", self.traces())
        self.assertNotIn("capture video", self.traces())

        reply = self.file_command("screenshot")
        self.assertEqual(reply, f"OK screenshot {len(data)}")
        self.assertEqual((self.visible / "screenshot.jpg").read_bytes(), data)

    def run_direct_client(self, args):
        test = self

        class Connection:
            def __init__(self, device):
                pass
            def __enter__(self):
                test.usb.buffer.clear()
                return test.usb
            def __exit__(self, *exc):
                return False

        self.usb.drain = lambda: self.usb.buffer.clear()
        with mock.patch.object(nx2ctl, "find_usb", return_value=object()), \
             mock.patch.object(nx2ctl, "DirectUSB", Connection), \
             mock.patch.object(sys, "argv", ["nx2ctl.py", *args]), \
             contextlib.redirect_stdout(io.StringIO()) as out, \
             contextlib.redirect_stderr(io.StringIO()) as err:
            code = nx2ctl.main()
        return code, out.getvalue(), err.getvalue()

    def test_pc_client_direct_capture(self):
        from PIL import Image
        data = self.direct_fixture()
        self.start(default_mtp=True, NX2_TEST_DIRECT="1")
        shot = self.root / "shot.jpg"
        code, out, err = self.run_direct_client(["--keep-usb", "screenshot", str(shot)])
        self.assertEqual(code, 0, out + err)
        self.assertEqual(shot.read_bytes(), data)
        self.assertNotIn("USB released for MTP", (self.visible / "debug.log").read_text())

        video = self.root / "recording.avi"
        code, out, err = self.run_direct_client(["video", str(video), "--seconds", "1"])
        self.assertEqual(code, 0, out + err)
        self.assertNotIn("USB released for MTP", (self.visible / "debug.log").read_text())
        content = video.read_bytes()
        self.assertEqual(content[:4] + content[8:12], b"RIFFAVI ")
        self.assertEqual(self.events(), [])
        if shutil.which("ffmpeg"):
            decoded = subprocess.run(
                ["ffmpeg", "-v", "error", "-i", str(video), "-f", "rawvideo",
                 "-pix_fmt", "rgb24", "-"], capture_output=True, check=True)
            self.assertGreaterEqual(len(decoded.stdout), 32 * 32 * 3)
        with Image.open(shot) as im:
            self.assertEqual(im.size, (32, 32))

    def test_pc_client_video_album_fallback(self):
        _, _, video = self.album_fixture()
        self.start(default_mtp=True, NX2_TEST_ALBUM="1")
        output = self.root / "recording.avi"
        code, out, err = self.run_direct_client(["video", str(output), "--seconds", "1"])
        self.assertEqual(code, 0, out + err)
        self.assertIn("Album video fallback", err)
        self.assertEqual(output.with_suffix(".mp4").read_bytes(), video)
        self.assertNotIn("USB released for MTP", (self.visible / "debug.log").read_text())

    def test_pc_client_keeps_usb_between_captures(self):
        data = self.direct_fixture()
        self.start(default_mtp=True, NX2_TEST_DIRECT="1")
        shot = self.root / "shot.jpg"
        for _ in range(2):
            code, out, err = self.run_direct_client(["screenshot", str(shot)])
            self.assertEqual(code, 0, out + err)
            self.assertEqual(shot.read_bytes(), data)
        code, out, err = self.run_direct_client(["video", str(self.root / "again.avi"), "--seconds", "1"])
        self.assertEqual(code, 0, out + err)
        self.assertNotIn("USB released for MTP", (self.visible / "debug.log").read_text())
        self.assertEqual(self.traces().count("usb logged"), 1)

    def test_pc_client_file_transfers(self):
        data = self.direct_fixture()
        self.start(default_mtp=True, NX2_TEST_DIRECT="1")
        local = self.root / "local input.bin"
        content = bytes(range(256)) * 300 + b"\x00\nend"
        local.write_bytes(content)

        def run(*args, success=True):
            code, out, err = self.run_direct_client(list(args))
            self.assertEqual(code == 0, success, out + err)
            return out

        run("mkdir", "/switch/Мои файлы")
        remote = "sdmc:/switch/Мои файлы/test file.bin"
        run("put", str(local), remote)
        target = self.root / "switch/Мои файлы/test file.bin"
        self.assertEqual(target.read_bytes(), content)
        listing = run("ls", "/switch/Мои файлы")
        self.assertIn("test file.bin", listing)
        self.assertIn("switch/", run("ls"))

        run("put", str(local), remote, success=False)
        self.assertEqual(target.read_bytes(), content)
        downloaded = self.root / "downloaded.bin"
        run("get", remote, str(downloaded))
        self.assertEqual(downloaded.read_bytes(), content)
        run("get", remote, str(downloaded), success=False)

        local.write_bytes(b"")
        run("put", str(local), remote, "--overwrite")
        self.assertEqual(target.read_bytes(), b"")
        run("get", remote, str(downloaded), "--overwrite")
        self.assertEqual(downloaded.read_bytes(), b"")

        many = self.root / "many"
        many.mkdir()
        for i in range(700):
            (many / f"{i:04d}-{'x' * 100}.txt").touch()
        listing = run("ls", "many")
        self.assertEqual(len(listing.splitlines()), 700)

        for path in ("../escape", "switch/../escape", "kaihen/plugin-status.txt",
                     "Nintendo/Album/test.jpg", "switch/Flipendo-HP2-Switch2.nro",
                     "switch/Witcher/save", "switch/nx2-autodev/command.txt"):
            reply, _ = self.command(f"fs-upload 0 1 {nx2ctl.sd_path(path)}")
            self.assertTrue(reply.startswith("ERR"), (path, reply))
        self.assertEqual((self.root / "kaihen/plugin-status.txt").read_text(),
                         "nx2-caps-hid-probe running\n")

        # An interrupted upload must leave the original file intact.
        encoded = nx2ctl.sd_path("switch/Мои файлы/test file.bin")
        reply, _ = self.command(f"fs-upload 10 1 {encoded}")
        self.assertEqual(reply, "OK upload-ready")
        self.usb.write(b"abc")
        wait_for(lambda: "file upload timed out" in (self.visible / "debug.log").read_text(), timeout=15)
        self.assertEqual(target.read_bytes(), b"")
        self.assertEqual([p.name for p in target.parent.iterdir()], ["test file.bin"])
        wait_for(lambda: self.traces().count("usb logged") == 2, timeout=10)
        self.assertEqual(self.command("hello")[0], "OK NX2-AUTODEV USB 1")
        code, out, err = self.run_direct_client(["screenshot", str(self.root / "after.jpg")])
        self.assertEqual(code, 0, out + err)
        self.assertEqual((self.root / "after.jpg").read_bytes(), data)
        self.assertNotIn("USB released for MTP", (self.visible / "debug.log").read_text())

    def test_capture_does_not_automatically_use_mtp(self):
        with mock.patch.object(nx2ctl, "find_usb", return_value=None), \
             mock.patch.object(nx2ctl, "mtp_available", return_value=True), \
             mock.patch.object(nx2ctl, "mtp_command") as mtp, \
             mock.patch.object(sys, "argv", ["nx2ctl.py", "screenshot"]), \
             contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(nx2ctl.main(), 1)
            mtp.assert_not_called()

if __name__ == "__main__":
    unittest.main()
