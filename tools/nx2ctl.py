#!/usr/bin/env python3
"""Control the nx2-caps-hid-probe kaiHEN plugin on Switch 2 over USB."""

import argparse
import base64
import ctypes as C
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

from avi import write_avi

MTP_HOST = "Nintendo_Nintendo_Switch_2_NS2USBDIRECT001"
MTP_ROOT = Path("/run/user") / str(os.getuid()) / "gvfs" / f"mtp:host={MTP_HOST}" / "SD Card"
MTP_URI = f"mtp://{MTP_HOST}/SD Card/switch/nx2-autodev"
USB_SYSFS = Path("/sys/bus/usb/devices")
USB_VID = "057e"
USB_PID = "4e59"


def retry(fn, attempts=3):
    for i in range(attempts):
        try:
            return fn()
        except OSError:
            if i + 1 == attempts:
                raise
            time.sleep(1)


def mtp_available():
    try:
        return (MTP_ROOT / "SWITCH2").is_file()
    except OSError:
        return False


def mtp_read(name):
    path = MTP_ROOT / "switch" / "nx2-autodev" / name
    return retry(path.read_bytes)


def find_usb():
    found = []
    for d in USB_SYSFS.glob("*"):
        try:
            if (d / "idVendor").read_text().strip() == USB_VID and \
               (d / "idProduct").read_text().strip() == USB_PID:
                found.append(d)
        except OSError:
            continue
    if len(found) > 1:
        raise RuntimeError("More than one direct USB control device is connected.")
    return found[0] if found else None


class DirectUSB:
    def __init__(self, device):
        self.device = device
        self.lib = C.CDLL("libusb-1.0.so.0")
        self.ctx = C.c_void_p()
        self.handle = C.c_void_p()
        self.claimed = False
        vp = C.c_void_p
        signatures = {
            "libusb_init": ([C.POINTER(vp)], C.c_int),
            "libusb_exit": ([vp], None),
            "libusb_get_device_list": ([vp, C.POINTER(C.POINTER(vp))], C.c_ssize_t),
            "libusb_free_device_list": ([C.POINTER(vp), C.c_int], None),
            "libusb_get_bus_number": ([vp], C.c_uint8),
            "libusb_get_device_address": ([vp], C.c_uint8),
            "libusb_open": ([vp, C.POINTER(vp)], C.c_int),
            "libusb_close": ([vp], None),
            "libusb_claim_interface": ([vp, C.c_int], C.c_int),
            "libusb_release_interface": ([vp, C.c_int], C.c_int),
            "libusb_bulk_transfer": ([vp, C.c_ubyte, C.POINTER(C.c_ubyte), C.c_int,
                                      C.POINTER(C.c_int), C.c_uint], C.c_int),
            "libusb_error_name": ([C.c_int], C.c_char_p),
        }
        for name, (args, restype) in signatures.items():
            fn = getattr(self.lib, name)
            fn.argtypes = args
            fn.restype = restype
        self.buffer = bytearray()

    def error(self, action, rc):
        name = self.lib.libusb_error_name(rc).decode()
        if rc == -3:  # LIBUSB_ERROR_ACCESS
            return RuntimeError(
                f"Permission denied opening USB {USB_VID}:{USB_PID}. "
                "Install tools/99-nx2-autodev-usb.rules or use --mtp."
            )
        return RuntimeError(f"USB {action} failed: {name}")

    def __enter__(self):
        try:
            self.open()
            return self
        except BaseException:
            self.close()
            raise

    def __exit__(self, *exc):
        self.close()

    def open(self):
        d = self.device
        bus = int((d / "busnum").read_text())
        address = int((d / "devnum").read_text())
        self.iface = self.ep_in = self.ep_out = None
        for interface in sorted(d.glob(d.name + ":*")):
            if (interface / "bInterfaceClass").read_text().strip() != "ff":
                continue
            ep_in = ep_out = None
            for ep in interface.glob("ep_*"):
                if int((ep / "bmAttributes").read_text(), 16) & 3 != 2:
                    continue
                value = int((ep / "bEndpointAddress").read_text(), 16)
                if value & 0x80:
                    ep_in = value
                else:
                    ep_out = value
            if ep_in is not None and ep_out is not None:
                self.iface = int((interface / "bInterfaceNumber").read_text(), 16)
                self.ep_in, self.ep_out = ep_in, ep_out
                break
        if self.iface is None:
            raise RuntimeError("Direct USB control endpoints were not found.")

        rc = self.lib.libusb_init(C.byref(self.ctx))
        if rc:
            self.ctx = C.c_void_p()
            raise self.error("initialization", rc)
        devices = C.POINTER(C.c_void_p)()
        count = self.lib.libusb_get_device_list(self.ctx, C.byref(devices))
        if count < 0:
            raise self.error("enumeration", count)
        try:
            for i in range(count):
                dev = devices[i]
                if self.lib.libusb_get_bus_number(dev) == bus and \
                   self.lib.libusb_get_device_address(dev) == address:
                    rc = self.lib.libusb_open(dev, C.byref(self.handle))
                    if rc:
                        raise self.error("open", rc)
                    break
        finally:
            self.lib.libusb_free_device_list(devices, 1)
        if not self.handle:
            raise RuntimeError("Switch 2 disconnected from USB.")
        rc = self.lib.libusb_claim_interface(self.handle, self.iface)
        if rc:
            raise self.error("claim interface", rc)
        self.claimed = True

    def close(self):
        if self.handle:
            if self.claimed:
                self.lib.libusb_release_interface(self.handle, self.iface)
            self.lib.libusb_close(self.handle)
            self.handle = C.c_void_p()
        if self.ctx:
            self.lib.libusb_exit(self.ctx)
            self.ctx = C.c_void_p()

    def transfer(self, endpoint, data, length, timeout):
        buf = (C.c_ubyte * length)()
        if data is not None:
            C.memmove(buf, data, length)
        actual = C.c_int()
        rc = self.lib.libusb_bulk_transfer(
            self.handle, endpoint, buf, length, C.byref(actual), max(1, timeout)
        )
        return rc, bytes(buf[:actual.value]) if data is None else b"", actual.value

    def write(self, data):
        off = 0
        deadline = time.monotonic() + 5
        while off < len(data):
            remaining = int((deadline - time.monotonic()) * 1000)
            if remaining <= 0:
                raise RuntimeError("Timed out sending USB command.")
            rc, _, n = self.transfer(self.ep_out, data[off:], len(data) - off, remaining)
            if rc:
                raise self.error("write", rc)
            if not n:
                raise RuntimeError("USB write transferred no data.")
            off += n
        # The plugin reads 4096 bytes at a time. A transfer that ends on a full
        # 512-byte USB packet needs an empty packet to end it.
        if len(data) % 512 == 0 and len(data) % 4096:
            rc, _, _ = self.transfer(self.ep_out, b"", 0, 5000)
            if rc:
                raise self.error("write", rc)

    def read_more(self, deadline, limit=4096):
        remaining = int((deadline - time.monotonic()) * 1000)
        if remaining <= 0:
            raise RuntimeError("Timed out waiting for USB response. The command was not resent.")
        rc, data, _ = self.transfer(self.ep_in, None, min(4096, limit), remaining)
        if data:
            self.buffer.extend(data)
        if rc and not data:
            raise self.error("read", rc)

    def drain(self):
        for _ in range(256):
            rc, data, _ = self.transfer(self.ep_in, None, 4096, 20)
            if not data:
                break
        self.buffer.clear()

    def request(self, command, timeout=30):
        ident = uuid.uuid4().hex
        self.write(f"{ident} {command}\n".encode("ascii"))
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buffer:
            if len(self.buffer) > 1024:
                raise RuntimeError("Invalid USB response.")
            self.read_more(deadline)
        line, _, rest = self.buffer.partition(b"\n")
        self.buffer = bytearray(rest)
        text = line.decode("ascii", errors="replace")
        if not text.startswith(ident + " "):
            raise RuntimeError("USB response does not match the request.")
        reply = text[len(ident) + 1:]
        image = None
        if reply.startswith(("OK screenshot ", "OK video ", "OK data ")):
            video = reply.startswith("OK video ")
            data = reply.startswith("OK data ")
            size = int(reply.split()[2])
            limit = 65536 if data else 512 * 1024 * 1024 if video else 16 * 1024 * 1024
            if size < 0 or (size == 0 and not data) or size > limit:
                raise RuntimeError("Invalid file data size." if data else
                                   "Invalid video size." if video else "Invalid screenshot size.")
            while len(self.buffer) < size:
                # Allow large videos to transfer as long as data keeps arriving.
                # Read no more than is left: the plugin sends no empty packet to end the data.
                self.read_more(max(deadline, time.monotonic() + 30) if video else deadline,
                               size - len(self.buffer))
            image = bytes(self.buffer[:size])
            del self.buffer[:size]
        return reply, image


def command_timeout(command):
    action = command.split()[0]
    if action == "video":
        return 120
    if action in ("screenshot", "album-screenshot"):
        return 60
    if action == "test":
        return 120
    if action in ("hold", "hold-press"):
        return 60
    return 30


def direct_command(device, command):
    with DirectUSB(device) as usb:
        usb.drain()
        reply, _ = usb.request("hello", timeout=5)
        if reply != "OK NX2-AUTODEV USB 1":
            raise RuntimeError(f"Unexpected USB handshake: {reply}")
        timeout = command_timeout(command)
        return usb.request(command, timeout=timeout)


def sd_path(path):
    if path.startswith("sdmc:"):
        path = path[5:]
    path = path.strip("/")
    if not path:
        return "="
    return base64.urlsafe_b64encode(path.encode("utf-8")).decode("ascii").rstrip("=")


def read_upload_reply(usb, ident, timeout=30):
    deadline = time.monotonic() + timeout
    while b"\n" not in usb.buffer:
        if len(usb.buffer) > 1024:
            raise RuntimeError("Invalid USB response.")
        usb.read_more(deadline)
    line, _, rest = usb.buffer.partition(b"\n")
    usb.buffer = bytearray(rest)
    text = line.decode("ascii", errors="replace")
    if not text.startswith(ident + " "):
        raise RuntimeError("USB response does not match the upload.")
    reply = text[len(ident) + 1:]
    if not reply.startswith("OK "):
        raise RuntimeError(reply)
    return reply


def file_transfer(device, args):
    with DirectUSB(device) as usb:
        usb.drain()
        reply, _ = usb.request("hello", timeout=5)
        if reply != "OK NX2-AUTODEV USB 1":
            raise RuntimeError(f"Unexpected USB handshake: {reply}")

        def request(command):
            reply, data = usb.request(command, timeout=30)
            if not reply.startswith("OK"):
                raise RuntimeError(reply)
            return reply, data

        if args.action == "ls":
            offset = 0
            while True:
                reply, data = request(f"fs-list {offset} {sd_path(args.remote)}".rstrip())
                fields = reply.split()
                if len(fields) != 5 or fields[1] != "data":
                    raise RuntimeError(f"Unexpected directory response: {reply}")
                for line in (data or b"").decode("utf-8", errors="replace").split("\n"):
                    if not line:
                        continue
                    kind, size, name = line.split("\t", 2)
                    print(f"     <dir>  {name}/" if kind == "d" else f"{int(size):>10}  {name}")
                next_offset = int(fields[3])
                if fields[4] == "0":
                    break
                if next_offset <= offset:
                    raise RuntimeError("Directory listing did not advance.")
                offset = next_offset
            return 0

        if args.action == "mkdir":
            reply, _ = request(f"fs-mkdir {sd_path(args.remote)}".rstrip())
            print(reply)
            return 0

        if args.action == "get":
            target = Path(args.local)
            if target.exists() and not args.overwrite:
                raise RuntimeError(f"Local file exists: {target}. Use --overwrite to replace it.")
            encoded = sd_path(args.remote)
            temporary = None
            try:
                with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".nx2-download-", delete=False) as out:
                    temporary = Path(out.name)
                    offset = 0
                    total = None
                    while True:
                        reply, data = request(f"fs-read {offset} 65536 {encoded}".rstrip())
                        fields = reply.split()
                        if len(fields) != 4 or fields[1] != "data":
                            raise RuntimeError(f"Unexpected file response: {reply}")
                        current_total = int(fields[3])
                        if total is None:
                            total = current_total
                        elif current_total != total:
                            raise RuntimeError("The SD card file changed during download.")
                        data = data or b""
                        out.write(data)
                        offset += len(data)
                        if offset == total:
                            break
                        if not data or offset > total:
                            raise RuntimeError("Incomplete file download.")
                if args.overwrite:
                    os.replace(temporary, target)
                else:
                    # Create the destination without replacing a file that appeared meanwhile.
                    os.link(temporary, target)
                    temporary.unlink()
                temporary = None
            finally:
                if temporary is not None:
                    temporary.unlink(missing_ok=True)
            print(f"OK downloaded {offset} bytes -> {target}")
            return 0

        if args.action == "put":
            source = Path(args.local)
            with source.open("rb") as inp:
                total = os.fstat(inp.fileno()).st_size
                ident = uuid.uuid4().hex
                arguments = f"{total} {1 if args.overwrite else 0} {sd_path(args.remote)}"
                usb.write(f"{ident} fs-upload-fast {arguments}\n".encode("ascii"))
                try:
                    reply = read_upload_reply(usb, ident)
                except RuntimeError as e:
                    if str(e) != "ERR unknown file command or arguments":
                        raise
                    # Older plugins acknowledge every 4 KiB.
                    ident = uuid.uuid4().hex
                    usb.write(f"{ident} fs-upload {arguments}\n".encode("ascii"))
                    reply = read_upload_reply(usb, ident)
                    window = 4096
                else:
                    window = 4096
                    if reply.startswith("OK upload-ready "):
                        value = reply[len("OK upload-ready "):]
                        if not value.isdigit() or not 4096 <= int(value) <= 1024 * 1024:
                            raise RuntimeError(f"Unexpected upload response: {reply}")
                        window = int(value)
                        reply = "OK upload-ready"
                sent = 0
                while sent < total:
                    if reply not in ("OK upload-ready", f"OK upload-progress {sent}"):
                        raise RuntimeError(f"Unexpected upload response: {reply}")
                    size = min(window, total - sent)
                    chunk = inp.read(size)
                    if len(chunk) != size:
                        raise RuntimeError("The local file changed during upload.")
                    # Send the whole window before waiting for one acknowledgement.
                    for offset in range(0, size, 65536):
                        usb.write(chunk[offset:offset + 65536])
                    sent += size
                    reply = read_upload_reply(usb, ident)
                if reply != f"OK uploaded {total}":
                    raise RuntimeError(f"Unexpected upload response: {reply}")
            print(f"{reply} bytes -> {args.remote}")
            return 0
    raise RuntimeError("Unknown file transfer command.")


def mtp_command(command):
    if not mtp_available():
        raise RuntimeError("Switch 2 MTP storage is not mounted.")
    directory = MTP_ROOT / "switch" / "nx2-autodev"
    pending = directory / "command.txt"
    if pending.exists():
        raise RuntimeError(f"A command is already pending: {pending}")
    ident = uuid.uuid4().hex
    with tempfile.TemporaryDirectory() as tmp:
        local = Path(tmp) / "command.txt"
        local.write_text(f"{ident} {command}\n")
        result = subprocess.run(
            ["gio", "copy", "-T", str(local), f"{MTP_URI}/command.txt"],
            text=True, capture_output=True, timeout=30,
        )
        if result.returncode:
            raise RuntimeError(f"Could not send MTP command: {result.stderr.strip()}")

    timeout = command_timeout(command)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            response = (directory / "response.txt").read_text()
        except OSError:
            response = ""
        if response.startswith(ident + " ") and response.endswith("\n"):
            reply = response[len(ident) + 1:].rstrip("\n")
            image = None
            if reply.startswith("OK screenshot ") or reply.startswith("OK video "):
                video = reply.startswith("OK video ")
                image = mtp_read("video.mp4" if video else "screenshot.jpg")
                if len(image) != int(reply.split()[2]):
                    raise RuntimeError("Video size does not match the response." if video else
                                       "Screenshot size does not match the response.")
            return reply, image
        time.sleep(0.5)
    raise RuntimeError("Timed out waiting for the MTP command. It may still execute; check command.txt.")


def record_direct(device, seconds, fps):
    """Return (frames, duration), or an error if the first frame cannot be captured."""
    frames = []
    total = 0
    with DirectUSB(device) as usb:
        usb.drain()
        reply, _ = usb.request("hello", timeout=5)
        if reply != "OK NX2-AUTODEV USB 1":
            raise RuntimeError(f"Unexpected USB handshake: {reply}")
        reply, image = usb.request("record-start", timeout=30)
        if not reply.startswith("OK screenshot ") or image is None:
            return None, 0, reply
        start = time.monotonic()
        frames.append((start, image))
        total += len(image)
        try:
            while True:
                next_time = frames[-1][0] + 1 / fps
                remaining = start + seconds - time.monotonic()
                if remaining <= 0:
                    break
                time.sleep(max(0, min(remaining, next_time - time.monotonic())))
                if time.monotonic() >= start + seconds:
                    break
                reply, image = usb.request("record-frame", timeout=30)
                if not reply.startswith("OK screenshot ") or image is None:
                    raise RuntimeError(f"Direct recording stopped: {reply}")
                total += len(image)
                if total > 256 * 1024 * 1024:
                    raise RuntimeError("Direct recording exceeded 256 MiB.")
                frames.append((time.monotonic(), image))
            duration = time.monotonic() - start
        finally:
            # Closing the USB connection does not itself close the console capture
            # session; the plugin also closes an idle session after five seconds.
            if frames:
                try:
                    usb.request("record-stop", timeout=10)
                except (OSError, RuntimeError):
                    pass
    return frames, duration, "OK recording"


def validate_buttons(p, value):
    known = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS",
             "LEFT", "UP", "RIGHT", "DOWN", "LS", "RS", "HOME", "CAPTURE"}
    buttons = value.upper().split("+")
    if any(button not in known for button in buttons):
        p.error(f"Unknown button in {value!r}. Join buttons with +, for example A+B.")
    if len(set(buttons)) != len(buttons):
        p.error(f"Duplicate button in {value!r}.")


def validate_duration(p, value, maximum):
    if value is not None and not 20 <= value <= maximum:
        p.error(f"Duration must be between 20 and {maximum} ms.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--mtp", action="store_true", help="Use USB MTP file transfer")
    mode.add_argument("--usb", action="store_true", help="Use the plugin's direct USB connection")
    p.add_argument("--keep-usb", action="store_true", help=argparse.SUPPRESS)
    sub = p.add_subparsers(dest="action", required=True)
    sub.add_parser("status")
    shot = sub.add_parser("screenshot")
    shot.add_argument("output", nargs="?", default="screenshot.jpg")
    album = sub.add_parser("album-screenshot", help="Press Capture and retrieve the new Album screenshot")
    album.add_argument("output", nargs="?", default="screenshot.jpg")
    direct = sub.add_parser("direct-screenshot", help="Capture the display without using the Album")
    direct.add_argument("output", nargs="?", default="screenshot.jpg")
    system = sub.add_parser("system-screenshot", help="Capture through caps:sc without using the Album")
    system.add_argument("output", nargs="?", default="screenshot.jpg")
    for name in ("video", "record"):
        video = sub.add_parser(name, help="Record the display directly over USB")
        video.add_argument("output", nargs="?", default="video.avi")
        video.add_argument("--seconds", type=float, default=5, help="Recording duration, 1-30 seconds")
        video.add_argument("--fps", type=int, default=10, help="Maximum recording frame rate, 1-30")
    album_video = sub.add_parser("album-video", help="Hold Capture and retrieve the previous 30 seconds as MP4")
    album_video.add_argument("output", nargs="?", default="video.mp4")
    press = sub.add_parser("press", help="Press one or more buttons together, for example A+B")
    press.add_argument("button", metavar="buttons")
    press.add_argument("ms", nargs="?", type=int, help="Duration in milliseconds, 20-5000 (default 100)")
    hold = sub.add_parser("hold", help="Hold buttons for a chosen duration, then release them (plugin 1.4.0)")
    hold.add_argument("button", metavar="buttons", help="Button or combination such as L+R")
    hold.add_argument("ms", nargs="?", type=int, help="Duration in milliseconds, 20-30000")
    hold_mode = hold.add_mutually_exclusive_group()
    hold_mode.add_argument("--keep", action="store_true",
                           help="Return immediately and keep holding until release or timeout")
    hold_mode.add_argument("--press", metavar="BUTTONS",
                           help="Press these buttons during the hold, then release all buttons")
    hold.add_argument("--press-ms", type=int, help="Duration of --press in milliseconds (default 100)")
    hold_r = sub.add_parser("hold-r", help="Keep holding R until release or timeout")
    hold_r.add_argument("ms", nargs="?", type=int, help="Safety timeout in milliseconds, 20-30000 (default 15000)")
    held = sub.add_parser("press-held", help="Press buttons while keeping previously held buttons pressed")
    held.add_argument("button", metavar="buttons")
    held.add_argument("ms", nargs="?", type=int)
    sub.add_parser("release", aliases=["release-r"], help="Release all held buttons")
    test = sub.add_parser("test", help="Take a screenshot, press one button, and take another screenshot")
    test.add_argument("button", nargs="?", default="A")
    test.add_argument("-o", "--output", default="screenshot.jpg")
    sub.add_parser("detach")
    sub.add_parser("logs")
    listing = sub.add_parser("ls", help="List an SD card directory over direct USB")
    listing.add_argument("remote", nargs="?", default="/")
    mkdir = sub.add_parser("mkdir", help="Create an SD card directory over direct USB")
    mkdir.add_argument("remote")
    get = sub.add_parser("get", help="Download a file from the SD card over direct USB")
    get.add_argument("remote")
    get.add_argument("local")
    get.add_argument("--overwrite", action="store_true", help="Replace an existing local file")
    put = sub.add_parser("put", help="Upload a file to the SD card over direct USB")
    put.add_argument("local")
    put.add_argument("remote")
    put.add_argument("--overwrite", action="store_true", help="Replace an existing SD card file")
    launch = sub.add_parser("launch", help="Launch an NRO through hbmenu over direct USB")
    launch.add_argument("remote", help="Path to the NRO on the SD card, for example /switch/KaihenHello.nro")
    launch.add_argument("-o", "--output", help="Save a screenshot of the running app")
    close = sub.add_parser("close", help="Close homebrew launched by nx2ctl and return to hbmenu")
    close.add_argument("--button", type=str.upper, default="PLUS",
                       choices=["PLUS", "MINUS", "B", "A", "X", "Y"],
                       help="The app's exit button (default: PLUS)")
    close.add_argument("-o", "--output", help="Save a screenshot after returning to hbmenu")
    for parser, default in ((launch, 20), (close, 15)):
        parser.add_argument("--timeout", type=float, default=default, help="Seconds to wait for the screen to change")
        parser.add_argument("--screenshots", help="Directory for screenshots taken during navigation")
    sub.add_parser("release-usb", help="Release direct USB so the separate MTP app can use the cable")
    sub.add_parser("resume-usb", help="Restore direct USB through MTP; close the MTP app within 5 seconds")
    args = p.parse_args()

    parts = [args.action]
    output = "screenshot.jpg"
    if args.action in ("screenshot", "album-screenshot", "direct-screenshot", "system-screenshot"):
        output = args.output
    elif args.action in ("video", "record", "album-video"):
        output = args.output
    if args.action in ("video", "record"):
        if not 1 <= args.seconds <= 30:
            p.error("--seconds must be between 1 and 30")
        if not 1 <= args.fps <= 30:
            p.error("--fps must be between 1 and 30")
    elif args.action in ("press", "press-held"):
        if args.action == "press-held" or "+" in args.button:
            validate_buttons(p, args.button)
            validate_duration(p, args.ms, 5000)
        parts.append(args.button)
        if args.ms is not None:
            parts.append(str(args.ms))
    elif args.action == "hold":
        validate_buttons(p, args.button)
        validate_duration(p, args.ms, 30000)
        if args.press_ms is not None and args.press is None:
            p.error("--press-ms requires --press")
        if args.press is not None:
            validate_buttons(p, args.press)
            validate_duration(p, args.press_ms, 5000)
            total = 3000 if args.ms is None else args.ms
            duration = 100 if args.press_ms is None else args.press_ms
            if total < duration + 250:
                p.error("Hold duration must be at least --press-ms + 250 ms")
            parts = ["hold-press", args.button, args.press, str(total), str(duration)]
        else:
            parts = ["hold-start" if args.keep else "hold", args.button]
            if args.ms is not None:
                parts.append(str(args.ms))
    elif args.action == "hold-r":
        validate_duration(p, args.ms, 30000)
        if args.ms is not None:
            parts.append(str(args.ms))
    elif args.action == "test":
        parts.append(args.button)
        output = args.output

    files = args.action in ("ls", "mkdir", "get", "put")
    homebrew = args.action in ("launch", "close")
    if homebrew and not 1 <= args.timeout <= 120:
        p.error("--timeout must be between 1 and 120")
    if files or homebrew:
        parts = [args.action]
    if any(not part or any(c.isspace() for c in part) or "\0" in part for part in parts):
        p.error("Invalid command argument.")
    command = " ".join(parts)
    try:
        lock_path = Path(tempfile.gettempdir()) / f"nx2-autodev-{os.getuid()}.lock"
        lock_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        try:
            try:
                fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise RuntimeError("Another nx2ctl command is running.")
            recording = None
            if homebrew:
                if args.mtp:
                    raise RuntimeError("launch and close use the direct USB connection.")
                device = find_usb()
                if device is None:
                    raise RuntimeError("Switch 2 USB control is not available. Connect the cable and start the plugin.")
                import homebrew as homebrew_control
                return homebrew_control.run(device, args, sys.modules[__name__])
            elif (args.action in ("hold", "hold-r", "press-held", "release", "release-r")
                  or (args.action == "press" and "+" in args.button)) and (args.mtp or find_usb() is None):
                raise RuntimeError("Held-button commands require the direct USB connection.")
            elif files:
                if args.mtp:
                    raise RuntimeError("ls, get, put, and mkdir use the direct USB connection.")
                device = find_usb()
                if device is None:
                    raise RuntimeError("Switch 2 USB control is not available. Connect the cable and start the plugin.")
                return file_transfer(device, args)
            elif args.action == "resume-usb" and not args.usb:
                reply, image = mtp_command(command)
            elif args.mtp:
                if args.action == "release-usb":
                    raise RuntimeError("release-usb requires the direct USB connection.")
                if args.action == "record":
                    raise RuntimeError("Direct recording requires the direct USB connection.")
                if args.action == "video":
                    print("MTP selected; using the Album video fallback.", file=sys.stderr)
                    command = "album-video"
                reply, image = mtp_command(command)
            else:
                device = find_usb()
                if device is not None:
                    if args.action in ("video", "record"):
                        frames, duration, reply = record_direct(device, args.seconds, args.fps)
                        image = None
                        if frames is not None:
                            recording = write_avi(frames, duration)
                            reply = f"OK recording {len(frames)} frames {duration:.1f} s"
                        elif args.action == "video":
                            print(f"{reply}; using the Album video fallback.", file=sys.stderr)
                            reply, image = direct_command(device, "album-video")
                    else:
                        reply, image = direct_command(device, command)
                elif (not args.usb and args.action not in
                      ("release-usb", "screenshot", "direct-screenshot", "system-screenshot",
                       "video", "record", "album-screenshot", "album-video")
                      and mtp_available()):
                    reply, image = mtp_command(command)
                else:
                    raise RuntimeError("Switch 2 USB control is not available. Connect the cable and start the plugin.")
        finally:
            os.close(lock_fd)
        if recording is not None:
            target = Path(output)
            if target.suffix.lower() == ".mp4":
                ffmpeg = shutil.which("ffmpeg")
                if ffmpeg:
                    with tempfile.TemporaryDirectory() as tmp:
                        source = Path(tmp) / "recording.avi"
                        source.write_bytes(recording)
                        subprocess.run([ffmpeg, "-y", "-loglevel", "error", "-i", str(source),
                                        "-c:v", "libx264", "-pix_fmt", "yuv420p", str(target)],
                                       check=True, capture_output=True)
                elif shutil.which("gst-launch-1.0"):
                    with tempfile.TemporaryDirectory() as tmp:
                        source = Path(tmp) / "recording.avi"
                        source.write_bytes(recording)
                        converted = subprocess.run(
                            ["gst-launch-1.0", "-q", "-e", "filesrc", f"location={source}", "!",
                             "avidemux", "!", "jpegdec", "!", "videoconvert", "!",
                             "video/x-raw,format=I420", "!", "x264enc", "!", "h264parse", "!",
                             "mp4mux", "faststart=true", "!", "filesink", f"location={target}"],
                            capture_output=True)
                    if converted.returncode:
                        target = target.with_suffix(".avi")
                        target.write_bytes(recording)
                else:
                    target = target.with_suffix(".avi")
                    target.write_bytes(recording)
            else:
                target.write_bytes(recording)
            print(f"{reply} -> {target}")
            return 0
        if image is not None:
            if reply.startswith("OK video "):
                if len(image) < 12 or image[4:8] != b"ftyp":
                    raise RuntimeError("Received video is not an MP4.")
                if args.action == "video" and Path(output).suffix.lower() != ".mp4":
                    output = str(Path(output).with_suffix(".mp4"))
            elif not image.startswith(b"\xff\xd8"):
                raise RuntimeError("Received screenshot is not a JPEG.")
            Path(output).write_bytes(image)
            print(f"{reply} -> {output}")
        else:
            print(reply)
        return 0 if reply.startswith("OK") else 1
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
