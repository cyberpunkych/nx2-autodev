# nx2-caps-hid-probe

kaiHEN plugin for automated testing on Nintendo Switch 2. It opens `caps:sc`
and `hid:dbg`, starts USB communication, and accepts commands for
screenshots, recordings, and controller button presses. It captures the screen
and presses buttons only when commanded. Direct USB control and controller
input have worked on Switch 2 with earlier versions. Direct display capture
and recording in version 1.3.2 still need a hardware test.

`debug.log` records the beginning and end of service calls. Each entry is
flushed and synced to the SD card before the plugin continues. Idle polling
records only its first calls to avoid excessive writes.

## Build

```sh
./build.sh
```

Output:

```
dist/nx2-caps-hid-probe.nso
dist/sdcard/kaihen/plugins/nx2-caps-hid-probe.nso
dist/sdcard/kaihen/plugins/nx2-caps-hid-probe/nx2-caps-hid-probe.nso
```

## Install on the Switch 2 SD card

The local ounce-devkit image ships `libkaihen` 20261201.1. That release's
`libkaihen/PLUGINS.md` starts each `.nso` in `/kaihen/plugins`.

1. Copy `dist/nx2-caps-hid-probe.nso` to
   `sdmc:/kaihen/plugins/nx2-caps-hid-probe.nso`.
2. Current kaiHEN `main` docs also accept
   `sdmc:/kaihen/plugins/nx2-caps-hid-probe/nx2-caps-hid-probe.nso`.
   On that layout, a `.nso` dropped in `/kaihen/plugins` is moved into the
   matching folder at boot.
3. No `kaihen.ini` setting is required for this plugin. Do not add
   `flags/manual.flag` on a kaiHEN that uses that file; it keeps the plugin
   from starting at boot.
4. Start kaiHEN. Plugins start after HEN. No game launch is needed.

Release 20261201.1 docs do not describe a HEN reload menu, button, or
command. On that release, start kaiHEN again with the acquisition tool after
copying the plugin. Current `main` docs name homebrew command
`ReloadHenFromApplication`; they still name no reload button.

## Log

`sdmc:/kaihen/plugins/nx2-caps-hid-probe/probe.log`

Also check `sdmc:/kaihen/plugin-status.txt` to confirm the plugin started.

## Pass / fail

- **PASS:** the log contains `caps:sc: PASS`, `hid:dbg: PASS`, and
  `overall: PASS`.
- **FAIL:** `overall: FAIL`, or either service line is `FAIL` with a result
  code. A missing log means the plugin did not start or could not write the
  SD card.

## Visible logs

The plugin writes identical `probe.log` and `debug.log` files to
`sdmc:/kaihen/plugins/nx2-caps-hid-probe/` and `sdmc:/switch/nx2-autodev/`.
Each write is independent, so failure at one location does not prevent the other.

Every five seconds, the plugin also copies kaiHEN's own diagnostic files:

| Source | Copy visible over MTP |
| --- | --- |
| `sdmc:/kaihen/plugin-status.txt` | `sdmc:/switch/nx2-autodev/kaihen-plugin-status.txt` |
| `sdmc:/kaihen/hen-log.txt` | `sdmc:/switch/nx2-autodev/kaihen-hen-log.txt` |

kaiHEN writes `hen-log.txt` only when `sdmc:/kaihen/config/kaihen.ini` contains:

```ini
[log]
sd = 1
```

This setting takes effect when HEN next starts. The plugin does not change
kaiHEN's configuration.

## Commands

All commands use the USB cable. The plugin does not open a Wi-Fi or TCP listener.
When enabled, it presents a direct USB device (`057e:4e59`), so the PC can control
the console without keeping the MTP app open.

```sh
python3 tools/nx2ctl.py status
python3 tools/nx2ctl.py screenshot shot.jpg
python3 tools/nx2ctl.py video recording.avi --seconds 5 --fps 10
python3 tools/nx2ctl.py direct-screenshot shot.jpg
python3 tools/nx2ctl.py album-screenshot shot.jpg
python3 tools/nx2ctl.py album-video clip.mp4
python3 tools/nx2ctl.py press A 100
python3 tools/nx2ctl.py test A -o after.jpg
python3 tools/nx2ctl.py detach
python3 tools/nx2ctl.py logs
```

`test` takes a screenshot, presses one button, waits, and takes another
screenshot. The before image is saved on the card as
`sdmc:/switch/nx2-autodev/before.jpg`.
The virtual controller stays attached between presses until `detach`.

### Combined buttons and holding buttons

Plugin 1.4.0 supports the following commands over direct USB. Join button names
with `+` to use several buttons together. Durations are in milliseconds.

```sh
python3 tools/nx2ctl.py --usb press A+B 200
python3 tools/nx2ctl.py --usb hold L 2000
python3 tools/nx2ctl.py --usb hold R 5000 --press A
python3 tools/nx2ctl.py --usb hold R 15000 --keep
python3 tools/nx2ctl.py --usb press-held A 100
python3 tools/nx2ctl.py --usb release
```

- `press` presses one or more buttons for 20–5000 ms (default 100) and then releases them.
- `hold` holds one or more buttons for 20–30000 ms (default 1000) and returns after releasing them.
- `hold --press` holds the first buttons, waits 200 ms, presses the additional buttons, and keeps the first buttons held until the total duration ends. Use `--press-ms` to set the additional press duration (default 100 ms).
- `hold --keep` returns immediately and keeps the buttons held (default 15000 ms). You can take direct screenshots and use `press-held` during this time. `press-held` fails if no buttons are held.
- `release` releases all buttons and leaves the controller attached. `detach` releases all buttons and detaches the controller.

An independent watchdog on the console releases all buttons when the time limit
expires, including when the PC disconnects. Additional presses do not extend a
hold. Releasing USB for MTP also releases held buttons. After an automatic
timeout of a `--keep` hold, send `release` before sending further button presses.
Album capture is unavailable while buttons are held.

### Launching and closing homebrew

Open hbmenu on the console first, using its default English light or dark theme.

```sh
python3 tools/nx2ctl.py launch /switch/KaihenHello.nro -o running.jpg
python3 tools/nx2ctl.py close -o hbmenu.jpg
```

`launch` navigates hbmenu with the virtual controller and checks direct
screenshots before opening a folder or launching the requested NRO. It stops
if it cannot recognize the screen or if multiple entries have the same name.
`close` sends Plus to the app previously launched by `nx2ctl` and waits for
hbmenu. Use `close --button B` if the app uses a different exit button.
Both commands detach the virtual controller when finished and keep direct USB
available. Add `--screenshots <directory>` to save the screenshots from each step.

These commands work with plugin 1.3.2 and require Pillow and Tesseract OCR with
English language data on the PC. `close` does not forcibly terminate an app
that ignores its exit button.

### Direct screenshots and recording

Version 1.3.0 captures the composed display at 1280×720 through the Switch 2
`gsv:t` and VI2 services, encodes a JPEG in memory, and sends it to the PC over
the plugin's direct USB connection. This does not press Capture, write to the
Album, or require changes to the running application or kaiHEN.

The capture session opens only when the PC requests a screenshot or recording.
A recording keeps that session open and sends successive frames to the PC,
which saves a silent MJPEG AVI. `record` is an alias for direct recording.
If the PC stops sending recording commands, the plugin closes the capture
session after five seconds.

The capture protocol and JPEG encoder come from
[OunceDVR](https://github.com/calbeeb/OunceDVR), commit `5b9dfc5`, under the MIT
license in `src/third_party/LICENSE-OunceDVR`. OunceDVR describes this interface
for firmware 23.0.1 and uses it primarily for the HOME menu. Its behavior in
games and homebrew with this plugin has not been tested on the console.
The plugin uses only the display capture part of OunceDVR.

If direct capture fails, `screenshot` and `video` use the Album fallback.
`direct-screenshot` and `record` return an error instead.
`system-screenshot` uses the older `caps:sc` JPEG capture command.

### Album fallback

```sh
python3 tools/nx2ctl.py album-screenshot shot.jpg
python3 tools/nx2ctl.py album-video clip.mp4
```

The plugin records the files already in `sdmc:/Nintendo/Album`, including its
subdirectories, and then sends a virtual Capture press. A 100 ms press saves a
screenshot. Holding Capture for 1500 ms saves the previous 30 seconds as an MP4
video. The plugin releases Capture, detaches the virtual controller, and waits
for a new file of the requested type. It never deletes Album files.

Over direct USB, the plugin reads the new media directly from the Album and
transfers it to the PC. With the explicit `--mtp` option, the plugin copies the
media to `sdmc:/switch/nx2-autodev/screenshot.jpg` or
`sdmc:/switch/nx2-autodev/video.mp4`, and the PC client reads that copy.

Direct USB requires libusb and permission to open the device. If Linux denies
access, install the supplied rule once:

```sh
sudo cp tools/99-nx2-autodev-usb.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=usb
```

### File transfer and direct USB

Version 1.3.2 starts direct USB after signalling to kaiHEN that the plugin is
ready. The connection remains available for repeated commands, screenshots,
recordings, and SD card file transfers. No other console app needs to be opened.

```sh
python3 tools/nx2ctl.py ls /switch
python3 tools/nx2ctl.py mkdir /switch/my-app
python3 tools/nx2ctl.py put app.nro /switch/my-app/app.nro
python3 tools/nx2ctl.py get /switch/my-app/app.nro app-copy.nro
```

Plugin 1.4.0 acknowledges uploads every 256 KiB and writes the SD card in
buffers of the same size, while each USB read remains 4 KiB. During file
transfers, the plugin waits directly for USB data. The PC client automatically
uses 4 KiB acknowledgements with older plugins.

Console paths are relative to the SD card root. Existing files are preserved
unless `--overwrite` is added to `put` or `get`. Uploads are written to a
temporary file and moved into place after the complete file arrives. If an
upload stops for ten seconds, the plugin discards the temporary file and
restarts direct USB automatically. The plugin refuses uploads and directory
creation in `/kaihen` and `/Nintendo`, and protects the MTP command files.

The libounce `usbCommsInitializeEx` API supports multiple interfaces with bulk
endpoints. The lower-level `usbds` API can also create the interrupt endpoint
that a native MTP interface needs. This version uses the existing direct USB
interface for both control and file transfers, so the PC accesses files through
`nx2ctl`. The console does not appear as a mounted MTP device in this mode.

### Automatic MTP switching

Plugin 1.5.0 detects NS2xUSBDirect, OunceMTP, and Kai-MTP when they are loaded.
It finds these applications in the SD card root, `/switch`, and the immediate
subdirectories of `/switch`, using their filenames or application titles.
The plugin releases direct USB while the MTP application is loaded and restores
it after the application closes. This works with the existing NS2xUSBDirect
application and does not require changes to kaiHEN or hbloader.

When `nx2ctl launch` opens an MTP application, plugin 1.5.0 releases USB before
pressing A. If the application does not start within 15 seconds, direct USB is
restored.

### Manual MTP switching

- Run `python3 tools/nx2ctl.py release-usb`. Once the port is free,
  open NS2xUSBDirect on the console to use MTP.
- Run `python3 tools/nx2ctl.py --mtp resume-usb` and close the MTP app within
  five seconds to restore direct USB.
- Create an empty `sdmc:/switch/nx2-autodev/mtp-only.flag` to leave the USB port
  free at startup.

### Startup memory

The plugin starts with the same 4 MiB heap as version 1.2.2. It allocates
additional memory only when a direct screenshot or recording is requested,
normally 6 MiB and at most 12 MiB, and returns that memory when the capture
session closes. If the additional memory is unavailable, direct capture fails
and the default screenshot and video commands use the Album fallback.
The direct capture services open only on command. The plugin does not
initialize the display or change controller settings during startup.

The MTP command file contains one line, `<id> <command>`, ending in a newline.
The plugin deletes the command before executing it and writes the result to
`response.txt`. Commands left over from before startup are discarded.

## Host tests

```sh
python3 tests/test_host.py -v
```
