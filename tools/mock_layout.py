"""Layout mock for the van-dash screen (792x528, 1-bit). Design preview only:
the firmware renders the real thing on the device.

usage: python tools/mock_layout.py out_dir
"""
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

W, H = 792, 528
FONT = "C:/Windows/Fonts/bahnschrift.ttf"


def f(size, bold=False):
    ft = ImageFont.truetype(FONT, size)
    try:
        ft.set_variation_by_name("Bold" if bold else "SemiBold")
    except Exception:
        pass
    return ft


def stale_box(d, x, y, text="STALE"):
    ft = f(20, True)
    w = d.textlength(text, font=ft) + 16
    d.rectangle([x, y, x + w, y + 28], fill=0)
    d.text((x + 8, y + 3), text, font=ft, fill=255)


def render(s, path):
    im = Image.new("1", (W, H), 255)
    d = ImageDraw.Draw(im)

    # ---- top bar
    d.rectangle([0, 0, W, 34], fill=0)
    d.text((12, 5), "VAN POWER", font=f(22, True), fill=255)
    d.text((W - 12, 5), s["status"], font=f(20), fill=255, anchor="ra")

    # ---- left: SoC
    LX, LW = 16, 300
    if s["soc"] is None:
        d.text((LX, 50), "--%", font=f(120, True), fill=0)
        stale_box(d, LX + 190, 170)
    else:
        d.text((LX - 4, 40), f"{s['soc']:.0f}", font=f(150, True), fill=0)
        num_w = d.textlength(f"{s['soc']:.0f}", font=f(150, True))
        d.text((LX + num_w + 2, 62), "%", font=f(56, True), fill=0)
    # battery bar
    by = 212
    d.rectangle([LX, by, LX + LW - 14, by + 40], outline=0, width=4)
    d.rectangle([LX + LW - 14, by + 12, LX + LW - 4, by + 28], fill=0)
    if s["soc"] is not None:
        d.rectangle([LX + 8, by + 8, LX + 8 + (LW - 30) * s["soc"] / 100, by + 32], fill=0)
    y = 270
    for label, val in s["left"]:
        d.text((LX, y), label, font=f(20), fill=0)
        d.text((LX + LW - 4, y - 4), val, font=f(28, True), fill=0, anchor="ra")
        y += 40

    # divider
    d.line([LX + LW + 14, 48, LX + LW + 14, 410], fill=0, width=2)

    # ---- right top: net
    RX = LX + LW + 32
    RW = W - RX - 16
    d.text((RX, 44), s["net_label"], font=f(22, True), fill=0)
    d.text((RX, 70), s["net_w"], font=f(76, True), fill=0)
    d.text((RX + RW, 92), s["net_a"], font=f(40, True), fill=0, anchor="ra")
    d.line([RX, 166, RX + RW, 166], fill=0, width=2)

    # ---- right middle: flows
    y = 176
    for kind, name, watts, amps, note, stale in s["flows"]:
        d.text((RX, y + 4), kind, font=f(15, True), fill=0)
        d.text((RX + 40, y - 2), name, font=f(28, True), fill=0)
        d.text((RX + 40, y + 28), note, font=f(16), fill=0)
        if stale:
            stale_box(d, RX + 200, y + 6, stale)
        else:
            d.text((RX + 318, y - 2), watts, font=f(40, True), fill=0, anchor="ra")
            d.text((RX + RW, y + 6), amps, font=f(28), fill=0, anchor="ra")
        y += 59
        d.line([RX, y - 9, RX + RW, y - 9], fill=0, width=1)

    # ---- bottom strip: BMS
    d.rectangle([0, 420, W, H], fill=0)
    d.text((14, 428), "JK BMS", font=f(18, True), fill=255)
    if s["bms"] is None:
        d.text((14, 456), s["bms_status"], font=f(30, True), fill=255)
    else:
        x = 14
        for label, val in s["bms"]:
            d.text((x, 452), label, font=f(16), fill=255)
            d.text((x, 470), val, font=f(36, True), fill=255)
            x += max(118, d.textlength(val, font=f(36, True)) + 28)
    d.text((W - 14, 428), s["bms_status"] if s["bms"] else "", font=f(18), fill=255, anchor="ra")

    im.save(path)


normal = dict(
    status="updated 14s ago   12:41",
    soc=87,
    left=[("Battery", "13.28 V"), ("Time left", "31h 20m"), ("Used", "-12.4 Ah")],
    net_label="CHARGING",
    net_w="+186 W",
    net_a="+14.0 A",
    flows=[
        ("IN", "Solar", "262 W", "19.7 A", "bulk  1.42 kWh", None),
        ("IN", "DC-DC", "ON", "", "13.9 > 14.2 V", None),
        ("IN", "Mains", "0 W", "0.0 A", "off", None),
        ("OUT", "Loads", "76 W", "5.7 A", "~ while DC-DC on", None),
    ],
    bms=[("Cell min", "3.312"), ("Cell max", "3.320"), ("Delta", "8 mV"), ("Temp", "18°C"), ("MOS", "21°C")],
    bms_status="connected",
)

stale = dict(
    status="updated 3m ago   12:44",
    soc=None,
    left=[("Battery", "--"), ("Time left", "--"), ("Used", "--")],
    net_label="NET (shunt stale)",
    net_w="-- W",
    net_a="-- A",
    flows=[
        ("IN", "Solar", "", "", "", "STALE 4m"),
        ("IN", "DC-DC", "OFF", "", "engine off", None),
        ("IN", "Mains", "", "", "", "STALE 12m"),
        ("OUT", "Loads", "", "", "needs shunt", "STALE"),
    ],
    bms=None,
    bms_status="RELEASED for phone app - 14 min   (press OK to reclaim)",
)

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
render(normal, out / "layout-normal.png")
render(stale, out / "layout-stale.png")
print("wrote", out / "layout-normal.png", out / "layout-stale.png")
