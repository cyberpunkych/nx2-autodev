import unittest

import test_host
from test_host import wait_for
import nx2ctl


class FastTransferTest(unittest.TestCase):
    setUpClass = classmethod(test_host.PluginTest.setUpClass.__func__)
    tearDownClass = classmethod(test_host.PluginTest.tearDownClass.__func__)
    setUp = test_host.PluginTest.setUp
    tearDown = test_host.PluginTest.tearDown
    start = test_host.PluginTest.start
    command = test_host.PluginTest.command
    traces = test_host.PluginTest.traces
    run_direct_client = test_host.PluginTest.run_direct_client

    window = 256 * 1024

    def upload(self, content, name="game.nro", success=True, overwrite=False):
        source = self.root / "source.bin"
        source.write_bytes(content)
        args = ["--usb", "put", str(source), f"/switch/{name}"]
        if overwrite:
            args.append("--overwrite")
        code, out, err = self.run_direct_client(args)
        self.assertEqual(code == 0, success, out + err)
        return out, err

    def writes(self):
        p = self.root / "upload-writes.txt"
        return [int(x) for x in p.read_text().splitlines()] if p.exists() else []

    def test_windowed_upload_and_buffered_writes(self):
        self.start(NX2_TEST_TRACE_UPLOAD="1")
        content = bytes(range(256)) * (2 * self.window // 256) + b"last partial window"
        sent = []
        original = self.usb.write

        def record(data):
            sent.append(len(data))
            original(data)

        self.usb.write = record
        self.upload(content)
        self.assertEqual((self.root / "switch/game.nro").read_bytes(), content)
        self.assertEqual(self.writes(), [self.window, self.window, len(b"last partial window")])
        # The first two writes are the hello and upload commands.
        self.assertEqual(sent[2:], [65536] * 8 + [len(b"last partial window")])

        downloaded = self.root / "download.bin"
        code, out, err = self.run_direct_client(
            ["--usb", "get", "/switch/game.nro", str(downloaded)])
        self.assertEqual(code, 0, out + err)
        self.assertEqual(downloaded.read_bytes(), content)

    def test_empty_and_exact_window_uploads(self):
        self.start(NX2_TEST_TRACE_UPLOAD="1")
        self.upload(b"", "empty")
        self.upload(b"x" * self.window, "exact")
        self.assertEqual((self.root / "switch/empty").read_bytes(), b"")
        self.assertEqual((self.root / "switch/exact").read_bytes(), b"x" * self.window)
        self.assertEqual(self.writes(), [self.window])

    def test_acknowledgement_only_after_complete_window(self):
        self.start()
        encoded = nx2ctl.sd_path("/switch/partial")
        self.usb.write(f"up fs-upload-fast {self.window + 3} 0 {encoded}\n".encode())
        self.assertEqual(self.sock.recv(4096), f"up OK upload-ready {self.window}\n".encode())
        for _ in range(63):
            self.usb.write(b"a" * 4096)
        self.sock.settimeout(0.2)
        with self.assertRaises(TimeoutError):
            self.sock.recv(4096)
        self.sock.settimeout(15)
        self.usb.write(b"a" * 4096)
        self.assertEqual(self.sock.recv(4096), f"up OK upload-progress {self.window}\n".encode())
        self.usb.write(b"end")
        self.assertEqual(self.sock.recv(4096), f"up OK uploaded {self.window + 3}\n".encode())
        self.assertEqual((self.root / "switch/partial").read_bytes(), b"a" * self.window + b"end")

    def test_write_failure_preserves_existing_file(self):
        self.start(NX2_TEST_TRACE_UPLOAD="1")
        target = self.root / "switch/game.nro"
        target.write_bytes(b"original")
        (self.root / "fail-upload").touch()
        _, err = self.upload(b"new data", success=False, overwrite=True)
        self.assertIn("could not write uploaded file", err)
        self.assertEqual(target.read_bytes(), b"original")
        wait_for(lambda: not list((self.root / "switch").glob(".nx2-upload-*")))
        (self.root / "fail-upload").unlink()
        wait_for(lambda: self.traces().count("usb logged") == 2, timeout=10)
        self.upload(b"replacement", overwrite=True)
        self.assertEqual(target.read_bytes(), b"replacement")

    def test_oversized_window_aborts_upload(self):
        self.start()
        target = self.root / "switch/game.nro"
        target.write_bytes(b"original")
        encoded = nx2ctl.sd_path("/switch/game.nro")
        self.usb.write(f"up fs-upload-fast 3 1 {encoded}\n".encode())
        self.assertEqual(self.sock.recv(4096), f"up OK upload-ready {self.window}\n".encode())
        self.usb.write(b"four")
        wait_for(lambda: "file upload sent too much data" in (self.visible / "debug.log").read_text())
        self.assertEqual(target.read_bytes(), b"original")
        self.assertEqual(list((self.root / "switch").glob(".nx2-upload-*")), [])

    def test_client_falls_back_for_older_plugin(self):
        self.start()
        original = self.usb.write
        commands = []

        def old_plugin(data):
            if b" fs-upload-fast " in data:
                ident = data.split(b" ", 1)[0]
                self.sock.sendto(ident + b" ERR unknown file command or arguments\n",
                                 str(self.root / "host.sock"))
                commands.append("fast")
                return
            if b" fs-upload " in data:
                commands.append("legacy")
            original(data)

        self.usb.write = old_plugin
        content = b"legacy" * 2000
        self.upload(content)
        self.assertEqual(commands, ["fast", "legacy"])
        self.assertEqual((self.root / "switch/game.nro").read_bytes(), content)

    def test_protected_destination_is_not_retried(self):
        self.start()
        original = self.usb.write
        commands = []

        def record(data):
            commands.append(data)
            original(data)

        self.usb.write = record
        source = self.root / "source.bin"
        source.write_bytes(b"data")
        code, _, err = self.run_direct_client(
            ["--usb", "put", str(source), "/kaihen/test", "--overwrite"])
        self.assertEqual(code, 1)
        self.assertIn("protected SD card path", err)
        self.assertFalse(any(b" fs-upload " in c for c in commands))


class PacketBoundaryTest(unittest.TestCase):
    """USB transfers that end on a full 512-byte packet short of 4096 bytes."""

    def setUp(self):
        self.usb = nx2ctl.DirectUSB.__new__(nx2ctl.DirectUSB)
        self.usb.buffer = bytearray()
        self.usb.ep_in, self.usb.ep_out = 0x81, 0x01

    def test_write_ends_with_empty_packet(self):
        sent = []

        def transfer(endpoint, data, length, timeout):
            sent.append(length)
            return 0, b"", length

        self.usb.transfer = transfer
        for size, expected in ((512, [512, 0]), (4608, [4608, 0]), (513, [513]), (1088, [1088]),
                               (4096, [4096]), (65536, [65536]), (0, [])):
            sent.clear()
            self.usb.write(b"x" * size)
            self.assertEqual(sent, expected, size)

    def test_read_asks_only_for_remaining_data(self):
        content = bytes(range(256)) * 18  # 4608 bytes
        queue = []

        def transfer(endpoint, data, length, timeout):
            if data is not None:
                ident = data.split(b" ", 1)[0]
                queue.extend([ident + b" OK data 4608 4608\n", content[:4096], content[4096:]])
                return 0, b"", length
            chunk = queue.pop(0)
            if len(chunk) < length and len(chunk) % 512 == 0:
                self.fail("the read would wait for the timeout")
            return 0, chunk, len(chunk)

        self.usb.transfer = transfer
        self.assertEqual(self.usb.request("fs-read 0 65536 x"), ("OK data 4608 4608", content))


if __name__ == "__main__":
    unittest.main()
