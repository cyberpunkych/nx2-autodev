"""Write timestamped JPEG frames as an MJPEG AVI file."""

import struct


def jpeg_size(data):
    if len(data) < 4 or data[:2] != b"\xff\xd8":
        raise RuntimeError("Received recording frame is not a JPEG.")
    pos = 2
    while pos + 4 <= len(data):
        if data[pos] != 0xFF:
            raise RuntimeError("Invalid JPEG marker.")
        while pos < len(data) and data[pos] == 0xFF:
            pos += 1
        if pos >= len(data):
            break
        marker = data[pos]
        pos += 1
        if marker in (0xD8, 0xD9) or 0xD0 <= marker <= 0xD7:
            continue
        if pos + 2 > len(data):
            break
        length = int.from_bytes(data[pos:pos + 2], "big")
        if length < 2 or pos + length > len(data):
            break
        if marker in (0xC0, 0xC1, 0xC2) and length >= 7:
            height, width = struct.unpack(">HH", data[pos + 3:pos + 7])
            return width, height
        pos += length
    raise RuntimeError("Could not read JPEG dimensions.")


def chunk(tag, data):
    return tag + struct.pack("<I", len(data)) + data + (b"\0" if len(data) & 1 else b"")


def write_avi(frames, duration):
    """frames contains (timestamp, JPEG) pairs. Duplicate frames to preserve timing."""
    if not frames:
        raise RuntimeError("No recording frames were received.")
    width, height = jpeg_size(frames[0][1])
    for _, data in frames:
        if jpeg_size(data) != (width, height):
            raise RuntimeError("Recording resolution changed between frames.")

    start = frames[0][0]
    elapsed = max(duration, frames[-1][0] - start, 0.001)
    fps = max(1, min(30, round(len(frames) / elapsed)))
    duration = max(duration, frames[-1][0] - start, 1 / fps)
    count = max(1, round(duration * fps))
    movi = bytearray(b"movi")
    index = bytearray()
    source = 0
    largest = 0
    for i in range(count):
        t = start + i / fps
        while source + 1 < len(frames) and frames[source + 1][0] <= t:
            source += 1
        data = frames[source][1]
        largest = max(largest, len(data))
        index += struct.pack("<4sIII", b"00dc", 0x10, len(movi), len(data))
        movi += chunk(b"00dc", data)

    avih = struct.pack("<14I", round(1000000 / fps), largest * fps, 0, 0x10,
                       count, 0, 1, largest, width, height, 0, 0, 0, 0)
    strh = struct.pack("<4s4sIHH8I4h", b"vids", b"MJPG", 0, 0, 0, 0,
                       1, fps, 0, count, largest, 0xFFFFFFFF, 0,
                       0, 0, width, height)
    strf = struct.pack("<IiiHH4sIiiII", 40, width, height, 1, 24, b"MJPG",
                       width * height * 3, 0, 0, 0, 0)
    strl = chunk(b"LIST", b"strl" + chunk(b"strh", strh) + chunk(b"strf", strf))
    hdrl = chunk(b"LIST", b"hdrl" + chunk(b"avih", avih) + strl)
    body = b"AVI " + hdrl + chunk(b"LIST", bytes(movi)) + chunk(b"idx1", bytes(index))
    return b"RIFF" + struct.pack("<I", len(body)) + body
