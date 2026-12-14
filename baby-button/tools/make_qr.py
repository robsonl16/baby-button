"""Make the sticker: two QR codes read from src/main.cpp.

  "1. Scan to connect"   joins the button's Wi-Fi
  "2. Then scan to open" opens the button's page in the phone's browser

    pip install qrcode[pil]
    python tools/make_qr.py            -> sticker.png
"""
import re
import sys
from pathlib import Path

import qrcode
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
PAGE_URL = "http://192.168.4.1/"  # ESP32 soft-AP default address
QR_PX = 400
GAP_PX = 60
LABEL_HEIGHT = 70
FONT_SIZE = 36  # needs Pillow 10.1+ for a sized default font


def wifi_escape(s: str) -> str:
    # Wi-Fi QR format: \ ; , : " must be backslash-escaped.
    return re.sub(r'([\\;,:"])', r"\\\1", s)


def wifi_payload(ssid: str, password: str) -> str:
    return f"WIFI:T:WPA;S:{wifi_escape(ssid)};P:{wifi_escape(password)};;"


def firmware_value(src: str, name: str) -> str:
    m = re.search(rf'const char \*{name} = "([^"]*)";', src)
    if not m:
        sys.exit(f"{name} not found in src/main.cpp")
    return m.group(1)


def labelled_qr(data: str, label: str) -> Image.Image:
    code = qrcode.make(data, box_size=12, border=2).get_image().convert("RGB")
    code = code.resize((QR_PX, QR_PX), Image.NEAREST)  # same size side by side
    tile = Image.new("RGB", (code.width, code.height + LABEL_HEIGHT), "white")
    tile.paste(code, (0, 0))
    draw = ImageDraw.Draw(tile)
    draw.text((code.width / 2, code.height + LABEL_HEIGHT / 2), label, fill="black",
              font=ImageFont.load_default(size=FONT_SIZE), anchor="mm")
    return tile


if __name__ == "__main__":
    assert wifi_payload('a;b', 'p"w\\') == 'WIFI:T:WPA;S:a\\;b;P:p\\"w\\\\;;'
    src = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")
    setup = wifi_payload(firmware_value(src, "SSID"), firmware_value(src, "PASSWORD"))
    tiles = [labelled_qr(setup, "1. Scan to connect"), labelled_qr(PAGE_URL, "2. Then scan to open")]
    width = sum(t.width for t in tiles) + GAP_PX * (len(tiles) + 1)
    sticker = Image.new("RGB", (width, tiles[0].height + GAP_PX), "white")
    x = GAP_PX
    for tile in tiles:
        sticker.paste(tile, (x, GAP_PX // 2))
        x += tile.width + GAP_PX
    out = ROOT / "sticker.png"
    sticker.save(out)
    print(f"1. Connect: {setup}\n2. Change the sound: {PAGE_URL}\n-> {out}")
