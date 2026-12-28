"""Launch and close homebrew through hbmenu, verifying each step with screenshots."""

import difflib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

LOCAL_OCR = Path.home() / ".local/share/nx2ctl/tesseract"
STATE = Path(os.environ.get("XDG_STATE_HOME", str(Path.home() / ".local/state"))) / "nx2ctl" / "launched.json"


def normalize(text):
    return re.sub(r"\s+", " ", text.strip().lstrip("★☆*").strip()).casefold()


def same_name(actual, expected):
    return normalize(actual) == normalize(expected)


def join(directory, name):
    return f"{directory}/{name}" if directory else name


def parent(path):
    return path.rsplit("/", 1)[0] if "/" in path else ""


def parse_path(path):
    if path.startswith("sdmc:"):
        path = path[5:]
    path = path.strip("/")
    parts = path.split("/")
    if len(parts) < 2 or parts[0] != "switch" or not parts[-1].lower().endswith(".nro"):
        raise RuntimeError("Specify an .nro file under sdmc:/switch.")
    for part in parts:
        if (not part or part.startswith(".") or
                any(ord(c) < 32 or c in '\\:*?"<>|' for c in part)):
            raise RuntimeError("Invalid homebrew path.")
    lower = path.casefold()
    if "flipendo-hp2-switch2.nro" in lower or "witcher" in lower:
        raise RuntimeError("This homebrew path is protected.")
    return path


class OCR:
    def __init__(self):
        self.env = dict(os.environ, OMP_THREAD_LIMIT="1")
        system = shutil.which("tesseract")
        if system:
            self.binary = system
        elif (LOCAL_OCR / "usr/bin/tesseract").is_file():
            self.binary = str(LOCAL_OCR / "usr/bin/tesseract")
            self.env["LD_LIBRARY_PATH"] = str(LOCAL_OCR / "usr/lib/x86_64-linux-gnu")
            self.env["TESSDATA_PREFIX"] = str(LOCAL_OCR / "usr/share/tesseract-ocr/5/tessdata")
        else:
            raise RuntimeError("Launching and closing homebrew requires Pillow and Tesseract OCR on the PC.")
        try:
            import PIL.Image  # noqa: F401
        except ImportError as e:
            raise RuntimeError("Launching and closing homebrew requires Pillow on the PC.") from e

    def read(self, image, box):
        from PIL import Image, ImageOps, ImageStat
        crop = image.crop(box).convert("L")
        if ImageStat.Stat(crop).stddev[0] < 8:
            return ""
        if ImageStat.Stat(crop).median[0] < 128:
            crop = ImageOps.invert(crop)
        crop = crop.resize((crop.width * 2, crop.height * 2), Image.Resampling.LANCZOS)
        out = io.BytesIO()
        crop.save(out, format="PNG")
        result = subprocess.run(
            [self.binary, "stdin", "stdout", "-l", "eng", "--psm", "7"],
            input=out.getvalue(), capture_output=True, env=self.env, timeout=15,
        )
        if result.returncode:
            raise RuntimeError("OCR failed: " + result.stderr.decode(errors="replace").strip())
        return result.stdout.decode("utf-8", errors="replace").strip()


class Screen:
    def __init__(self, data, ocr):
        from PIL import Image
        self.data = data
        self.image = Image.open(io.BytesIO(data)).convert("RGB")
        if self.image.size != (1280, 720):
            self.image = self.image.resize((1280, 720))
        self.ocr = ocr
        self.cache = {}

    def text(self, name):
        boxes = {
            "logo": (38, 32, 180, 64),
            "loader": (38, 64, 180, 88),
            "path": (30, 670, 460, 710),
            "title": (480, 140, 1240, 195),
            "action": (1128, 674, 1250, 706),
        }
        if name not in self.cache:
            box = boxes[name]
            if name == "path":
                # Exclude the footer buttons to the right of the directory path.
                left, top, right, bottom = 30, 670, 840, 710
                crop = self.image.crop((left, top, right, bottom)).convert("L")
                pixels = crop.load()
                background = sorted(crop.getdata())[crop.width * crop.height // 2]
                last = None
                end = right
                for x in range(crop.width):
                    ink = any(abs(pixels[x, y] - background) > 90 for y in range(crop.height))
                    if ink:
                        if last is not None and x - last > 35:
                            end = left + last + 12
                            break
                        last = x
                else:
                    if last is not None:
                        end = min(right, left + last + 12)
                box = (left, top, max(left + 1, end), bottom)
            elif name == "title" and self.title_is_starred():
                box = (523, 140, 1240, 195)
            self.cache[name] = self.ocr.read(self.image, box)
        return self.cache[name]

    def title_is_starred(self):
        # The favorite marker is a five-pointed star immediately before the title.
        crop = self.image.crop((490, 150, 523, 183)).convert("L")
        background = self.image.convert("L").getpixel((480, 140))
        mask = crop.point(lambda x: 255 if abs(x - background) > 90 else 0)
        bbox = mask.getbbox()
        if not bbox:
            return False
        width, height = bbox[2] - bbox[0], bbox[3] - bbox[1]
        if not (25 <= width <= 32 and 25 <= height <= 32):
            return False
        from PIL import Image, ImageChops, ImageDraw, ImageStat
        import math
        template = Image.new("L", (30, 30))
        points = []
        for i in range(10):
            angle = -math.pi / 2 + i * math.pi / 5
            radius = 15 if i % 2 == 0 else 6.5
            points.append((15 + radius * math.cos(angle), 15 + radius * math.sin(angle)))
        ImageDraw.Draw(template).polygon(points, fill=255)
        actual = mask.crop(bbox).resize((30, 30))
        return ImageStat.Stat(ImageChops.difference(actual, template)).mean[0] < 65

    def has_menu_logo(self):
        return (normalize(self.text("logo")) == "hbmenu" and
                "hbloader" in normalize(self.text("loader")))

    def menu_path(self):
        if not self.has_menu_logo():
            return None
        # hbmenu darkens the background when a dialog is open.
        r, g, b = self.image.getpixel((10, 10))
        light = min(r, g, b) >= 215
        dark = all(abs(c - expected) <= 12 for c, expected in zip((r, g, b), (45, 45, 50)))
        if not (light or dark):
            return None
        path = self.text("path").replace(" ", "")
        if not path.startswith("sdmc:/") or "..." in path or "…" in path:
            return None
        return path[len("sdmc:"):].strip("/")

    def blank(self):
        from PIL import ImageStat
        return max(ImageStat.Stat(self.image.resize((160, 90))).stddev) < 5


class Session:
    def __init__(self, usb, encode, screenshots=None):
        self.usb = usb
        self.encode = encode
        self.ocr = OCR()
        self.screenshots = Path(screenshots) if screenshots else Path(tempfile.gettempdir()) / f"nx2ctl-homebrew-{os.getuid()}"
        self.screenshots.mkdir(parents=True, exist_ok=True)
        for old in self.screenshots.glob("step-[0-9][0-9][0-9].jpg"):
            old.unlink()
        self.count = 0
        self.screen = None
        self.directories = {}
        self.metadata_cache = {}

    def request(self, command):
        reply, data = self.usb.request(command, timeout=30)
        if not reply.startswith("OK"):
            raise RuntimeError(reply)
        return reply, data

    def capture(self):
        reply, data = self.request("direct-screenshot")
        if not reply.startswith("OK screenshot ") or not data:
            raise RuntimeError(f"Unexpected screenshot response: {reply}")
        self.count += 1
        (self.screenshots / f"step-{self.count:03d}.jpg").write_bytes(data)
        self.screen = Screen(data, self.ocr)
        return self.screen

    def press(self, button):
        self.request(f"press {button} 120")
        time.sleep(0.7)
        return self.capture()

    def list(self, directory):
        if directory not in self.directories:
            entries = {}
            offset = 0
            while True:
                reply, data = self.request(f"fs-list {offset} {self.encode(directory)}")
                fields = reply.split()
                if len(fields) != 5 or fields[1] != "data":
                    raise RuntimeError(f"Unexpected directory response: {reply}")
                for line in (data or b"").decode("utf-8").split("\n"):
                    if line:
                        kind, size, name = line.split("\t", 2)
                        entries[name] = (kind, int(size))
                following = int(fields[3])
                if fields[4] == "0":
                    break
                if following <= offset:
                    raise RuntimeError("Directory listing did not advance.")
                offset = following
            self.directories[directory] = entries
        return self.directories[directory]

    def read(self, path, offset, length):
        reply, data = self.request(f"fs-read {offset} {length} {self.encode(path)}")
        if not reply.startswith("OK data ") or data is None or len(data) != length:
            raise RuntimeError(f"Could not read homebrew metadata: {path}")
        return data

    def metadata(self, path):
        if path in self.metadata_cache:
            return self.metadata_cache[path]
        entries = self.list(parent(path))
        name = path.rsplit("/", 1)[-1]
        if name not in entries or entries[name][0] != "f":
            raise RuntimeError(f"Homebrew file not found: sdmc:/{path}")
        total = entries[name][1]
        if total < 0x80:
            raise RuntimeError(f"Invalid NRO file: sdmc:/{path}")
        header = self.read(path, 0, 0x80)
        if header[0x10:0x14] != b"NRO0":
            raise RuntimeError(f"Invalid NRO file: sdmc:/{path}")
        size = struct.unpack_from("<I", header, 0x18)[0]
        names = [name]
        if 0x80 <= size and size + 56 <= total:
            assets = self.read(path, size, 56)
            if assets[:4] == b"ASET":
                offset, length = struct.unpack_from("<QQ", assets, 24)
                if offset and length >= 0x3000 and size + offset + length <= total:
                    nacp = self.read(path, size + offset, 0x3000)
                    localized = []
                    for i in range(16):
                        raw = nacp[i * 0x300:i * 0x300 + 0x200].split(b"\0", 1)[0]
                        value = raw.decode("utf-8", errors="replace")
                        if value and value not in localized:
                            localized.append(value)
                    if localized:
                        # Some hbmenu versions display the filename even when metadata exists.
                        names = localized + ([name] if name not in localized else [])
        self.metadata_cache[path] = names
        return names

    def folder_app(self, directory, name):
        folder = join(directory, name)
        entries = self.list(folder)
        same = name + ".nro"
        if same in entries and entries[same][0] == "f":
            return join(folder, same)
        if directory == "switch":
            nros = [n for n, (kind, _) in entries.items()
                    if kind == "f" and not n.startswith(".") and n.lower().endswith(".nro")]
            if len(nros) == 1:
                return join(folder, nros[0])
        return None

    def require_menu(self):
        screen = self.screen or self.capture()
        path = screen.menu_path()
        if path is None:
            raise RuntimeError("The screen is not hbmenu, or a dialog is open. No confirmation button was sent.")
        return path

    def wait_menu(self, expected=None, timeout=15):
        deadline = time.monotonic() + timeout
        while True:
            screen = self.screen
            path = screen.menu_path()
            if path is not None and (expected is None or path == expected):
                return path
            if time.monotonic() >= deadline:
                wanted = f"sdmc:/{expected}" if expected is not None else "hbmenu"
                raise RuntimeError(f"Timed out waiting for {wanted}.")
            time.sleep(0.7)
            self.capture()

    def ordered_entries(self, directory):
        result = []
        for entry, (kind, _) in self.list(directory).items():
            if entry.startswith("."):
                continue
            path = join(directory, entry)
            app = None
            if kind == "d":
                app = self.folder_app(directory, entry)
                names = [entry]
                action = "open"
            elif entry.lower().endswith(".nro"):
                app = path
                names = [entry]
                action = "launch"
            else:
                continue
            if app:
                action = "launch"
                try:
                    names = self.metadata(app)
                except RuntimeError:
                    names = [entry]
                if kind == "d":
                    names = names + [entry]
            actual = app or path
            try:
                starred = "." + actual.rsplit("/", 1)[-1] + ".star" in self.list(parent(actual))
            except RuntimeError:
                starred = False
            display = entry
            result.append({
                "names": names,
                "action": action,
                "sort": (not starred, action != "open", display.lower()),
            })
        return sorted(result, key=lambda item: item["sort"])

    def select(self, directory, names, action):
        def matches(screen):
            return (screen.menu_path() == directory and
                    any(same_name(screen.text("title"), n) for n in names) and
                    normalize(screen.text("action")) == action)

        def signature(screen):
            return normalize(screen.text("title"))

        if self.require_menu() != directory:
            raise RuntimeError(f"Expected hbmenu directory sdmc:/{directory}.")
        if matches(self.screen):
            return

        # Use the expected menu order to move several entries at a time.
        # Every movement is followed by a screenshot.
        ordered = self.ordered_entries(directory)
        target_indices = [i for i, entry in enumerate(ordered)
                          if entry["action"] == action and
                          any(same_name(a, b) for a in entry["names"] for b in names)]
        if len(target_indices) == 1:
            target_index = target_indices[0]
            seen = set()
            for _ in range(len(ordered) + 1):
                title = self.screen.text("title")
                action_now = normalize(self.screen.text("action"))
                current = [i for i, entry in enumerate(ordered)
                           if entry["action"] == action_now and
                           any(same_name(title, n) for n in entry["names"])]
                if not current and title:
                    # Approximate recognition is used only to choose a direction.
                    # Opening an entry still requires an exact match.
                    scores = []
                    for i, entry in enumerate(ordered):
                        if entry["action"] == action_now:
                            score = max(difflib.SequenceMatcher(None, normalize(title), normalize(n)).ratio()
                                        for n in entry["names"])
                            scores.append((score, i))
                    scores.sort(reverse=True)
                    if scores and scores[0][0] >= 0.85 and (
                            len(scores) == 1 or scores[0][0] - scores[1][0] >= 0.08):
                        current = [scores[0][1]]
                if len(current) != 1 or current[0] in seen:
                    break
                index = current[0]
                seen.add(index)
                distance = target_index - index
                if distance == 0:
                    break
                if distance >= 7:
                    button = "UP"
                elif distance <= -7:
                    button = "DOWN"
                else:
                    button = "RIGHT" if distance > 0 else "LEFT"
                self.press(button)
                if self.require_menu() != directory:
                    raise RuntimeError("The hbmenu directory changed during navigation.")
                if matches(self.screen):
                    return

        # Search toward the end, then back across the starting point to the beginning.
        limit = max(1, len(self.list(directory))) + 1
        for direction in ("RIGHT", "LEFT"):
            for _ in range(limit if direction == "RIGHT" else limit * 2):
                before = signature(self.screen)
                self.press(direction)
                if self.require_menu() != directory:
                    raise RuntimeError("The hbmenu directory changed during navigation.")
                if matches(self.screen):
                    return
                if signature(self.screen) == before:
                    time.sleep(0.5)
                    self.capture()
                    if self.require_menu() != directory:
                        raise RuntimeError("The hbmenu directory changed during navigation.")
                    if matches(self.screen):
                        return
                    if signature(self.screen) == before:
                        break
        raise RuntimeError(f"Could not find {names[0]!r} in sdmc:/{directory}. Nothing was opened.")

    def navigate(self, destination):
        for _ in range(32):
            current = self.require_menu()
            if current == destination:
                return
            if current == "" or destination.startswith(current + "/"):
                rest = destination[len(current) + 1:] if current else destination
                folder = rest.split("/")[0]
                entries = self.list(current)
                if folder not in entries or entries[folder][0] != "d":
                    raise RuntimeError(f"Directory not found: sdmc:/{join(current, folder)}")
                if self.folder_app(current, folder):
                    raise RuntimeError(f"hbmenu launches an app from sdmc:/{join(current, folder)} instead of opening that folder.")
                self.select(current, [folder], "open")
                self.press("A")
                self.wait_menu(join(current, folder))
            else:
                self.press("B")
                self.wait_menu(parent(current))
        raise RuntimeError("Too many steps navigating hbmenu.")

    def launch(self, path, output=None, timeout=20):
        path = parse_path(path)
        names = self.metadata(path)
        self.capture()
        self.require_menu()

        # hbmenu displays some folders as shortcuts to the app inside them.
        parts = path.split("/")
        directory, selected = parent(path), names
        for i in range(1, len(parts) - 1):
            container = "/".join(parts[:i])
            shortcut = self.folder_app(container, parts[i])
            if shortcut:
                if shortcut != path:
                    raise RuntimeError(f"hbmenu cannot open sdmc:/{join(container, parts[i])} because that folder launches another app.")
                directory = container
                selected = names + [parts[i]]
                break

        # Refuse to open an entry if another visible entry has the same displayed name.
        target_entry = parts[directory.count("/") + 1]
        for entry, (kind, size) in self.list(directory).items():
            if entry.startswith(".") or entry == target_entry:
                continue
            other = None
            if kind == "d":
                app = self.folder_app(directory, entry)
                if app:
                    try:
                        other = self.metadata(app) + [entry]
                    except RuntimeError:
                        continue
                else:
                    other = [entry]
            elif entry.lower().endswith(".nro"):
                try:
                    other = self.metadata(join(directory, entry))
                except RuntimeError:
                    continue
            if other and any(same_name(a, b) for a in selected for b in other):
                raise RuntimeError(f"Another hbmenu entry has the same name as {selected[0]!r}: {entry}.")

        self.navigate(directory)
        self.select(directory, selected, "launch")
        # Take a fresh screenshot immediately before launching.
        self.capture()
        if (self.require_menu() != directory or
                not any(same_name(self.screen.text("title"), n) for n in selected) or
                normalize(self.screen.text("action")) != "launch"):
            raise RuntimeError("The selected hbmenu entry changed. Nothing was launched.")

        normalized = [re.sub(r"[^a-z0-9]", "", n.lower()) for n in names]
        is_mtp = any(marker in n for n in normalized
                     for marker in ("usbdirect", "ouncemtp", "kaimtp", "ns2mtp", "nx2mtp"))
        if is_mtp:
            status, _ = self.request("status")
            version = re.match(r"OK nx2-autodev (\d+)\.(\d+)\.(\d+)", status)
            if version and tuple(map(int, version.groups())) >= (1, 5, 0):
                save_state({"path": path, "name": selected[0]})
                self.request("launch-mtp")
                self.mtp_handoff = True
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    for device in Path("/sys/bus/usb/devices").glob("*"):
                        try:
                            vendor = (device / "idVendor").read_text().strip()
                            product = (device / "idProduct").read_text().strip()
                            product_name = (device / "product").read_text().strip()
                        except OSError:
                            continue
                        # The original Switch can also expose 057e:201d.
                        if (vendor, product) == ("057e", "201d"):
                            if product_name == "Nintendo Switch 2":
                                if output:
                                    print("MTP is active; a direct USB screenshot is unavailable.", file=sys.stderr)
                                return f"OK launched sdmc:/{path}; MTP USB device detected"
                    time.sleep(0.5)
                raise RuntimeError(f"MTP USB device did not appear after launching sdmc:/{path}.")

        save_state({"path": path, "name": selected[0]})
        self.press("A")
        deadline = time.monotonic() + timeout
        while True:
            screen = self.screen
            if not screen.has_menu_logo() and not screen.blank():
                time.sleep(0.8)
                screen = self.capture()
                if not screen.has_menu_logo() and not screen.blank():
                    if output:
                        Path(output).write_bytes(screen.data)
                    return f"OK launched sdmc:/{path}"
            if time.monotonic() >= deadline:
                raise RuntimeError(f"Could not verify that sdmc:/{path} started.")
            time.sleep(0.7)
            self.capture()

    def close(self, button="PLUS", output=None, timeout=15):
        state = load_state()
        self.capture()
        if self.screen.menu_path() is not None:
            STATE.unlink(missing_ok=True)
            if output:
                Path(output).write_bytes(self.screen.data)
            return "OK already in hbmenu"
        if not state:
            raise RuntimeError("No homebrew launched by nx2ctl is recorded. No button was sent.")
        parse_path(state["path"])
        if self.screen.has_menu_logo():
            raise RuntimeError("hbmenu has an open dialog or an unrecognized screen. No button was sent.")
        if self.screen.blank():
            raise RuntimeError("The screen is blank. No button was sent.")
        self.press(button)
        self.wait_menu(timeout=timeout)
        STATE.unlink(missing_ok=True)
        if output:
            Path(output).write_bytes(self.screen.data)
        return f"OK closed sdmc:/{state['path']} and returned to hbmenu"


def save_state(state):
    STATE.parent.mkdir(parents=True, exist_ok=True)
    STATE.write_text(json.dumps(state))


def load_state():
    try:
        return json.loads(STATE.read_text())
    except FileNotFoundError:
        return None


def run(device, args, client):
    session = None
    with client.DirectUSB(device) as usb:
        usb.drain()
        reply, _ = usb.request("hello", timeout=5)
        if reply != "OK NX2-AUTODEV USB 1":
            raise RuntimeError(f"Unexpected USB handshake: {reply}")
        try:
            session = Session(usb, client.sd_path, args.screenshots)
            if args.action == "launch":
                result = session.launch(args.remote, args.output, args.timeout)
            else:
                result = session.close(args.button.upper(), args.output, args.timeout)
        except BaseException:
            if session is not None:
                print(f"Navigation screenshots: {session.screenshots}", file=sys.stderr)
            raise
        finally:
            if session is None or not getattr(session, "mtp_handoff", False):
                try:
                    reply, _ = usb.request("detach", timeout=10)
                    if not reply.startswith("OK"):
                        print(f"warning: {reply}", file=sys.stderr)
                except (OSError, RuntimeError) as e:
                    print(f"warning: could not detach controller: {e}", file=sys.stderr)
    print(result)
    return 0
