"""Grab the X3's current framebuffer over serial and save it as a PNG.

usage: python tools/grab_screen.py COM12 out.png
(close any serial monitor first)
"""
import re
import sys
import time

import serial
from PIL import Image

port, out = sys.argv[1], sys.argv[2]
s = serial.Serial()
s.port, s.baudrate, s.timeout = port, 115200, 2
s.dtr = False  # don't toggle the lines: on the C3's USB-JTAG that resets the chip
s.rts = False
s.open()
with s:
    w = h = None
    deadline = time.time() + 30
    while w is None and time.time() < deadline:
        s.reset_input_buffer()
        s.write(b"s")
        t = time.time() + 3
        while time.time() < t:
            line = s.readline().decode(errors="replace").strip()
            if line.startswith("FB-BEGIN"):
                _, w, h = line.split()
                w, h = int(w), int(h)
                break
    if w is None:
        sys.exit("timed out waiting for FB-BEGIN")
    rows = {}
    t = time.time() + 20
    while time.time() < t:
        line = s.readline().decode(errors="replace").strip()
        if line == "FB-END":
            break
        m = re.fullmatch(r"R(\d{3}):([0-9a-f]+)", line)
        if m and len(m.group(2)) == w // 4:
            rows[int(m.group(1))] = bytes.fromhex(m.group(2))
missing = [y for y in range(h) if y not in rows]
if missing:
    sys.exit(f"{len(missing)} rows garbled (first: {missing[:5]}); run again")
img = Image.frombytes("1", (w, h), b"".join(rows[y] for y in range(h)))  # MSB first, 1 = white
img.save(out)
print("saved", out)
