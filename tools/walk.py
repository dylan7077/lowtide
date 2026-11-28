"""Drive ctui on the printer with injected taps and capture every screen."""
import os
import subprocess
import sys
import time

from PIL import Image, ImageDraw

HOST = os.environ.get("PRINTER", "root@printer.local")
OUT = sys.argv[1]
os.makedirs(OUT, exist_ok=True)


def ssh(cmd):
    return subprocess.run(["ssh", HOST, cmd], capture_output=True, timeout=30)


def tap(x, y, wait=1.0):
    ssh(f"/user-resource/lowtide/lowtide tap {x} {y}")
    time.sleep(wait)


def swipe(x, y1, y2, wait=1.0):
    ssh(f"/user-resource/lowtide/lowtide swipe {x} {y1} {y2}")
    time.sleep(wait)


shots = []


def shot(name):
    raw = ssh("cat /dev/fb0").stdout[: 480 * 272 * 4]
    im = Image.frombytes("RGBA", (480, 272), raw, "raw", "BGRA").convert("RGB")
    im.save(os.path.join(OUT, name + ".png"))
    shots.append((name, im))


def row(r):  # centre of list row r in real pixels
    return 200, 60 + 44 * r


def tile(i):  # centre of main-menu tile i
    return (2 + (i % 2) * 120 + 58) * 2, (19 + (i // 2) * 29 + 13) * 2


BACK = (20, 16)
STOP = (455, 16)
CANCEL = (132, 188)

shot("01-home")
ssh("curl -s -X POST 'http://127.0.0.1/printer/gcode/script?script=M140%20S40'"); time.sleep(2.5); shot("01b-home-hot")
ssh("curl -s -X POST 'http://127.0.0.1/printer/gcode/script?script=M140%20S0'"); time.sleep(1.5)
tap(240, 150); shot("02-menu")
tap(*tile(0), wait=2.0); shot("03-files")
tap(*BACK); tap(*tile(1)); shot("05-filament")
tap(*row(4)); shot("06-confirm-unload")
tap(*CANCEL); swipe(200, 230, 120); shot("07-filament-scrolled")
tap(*BACK); tap(*tile(2)); shot("08-temperature")
tap(*BACK); tap(*tile(3)); shot("09-motion")
tap(*BACK); tap(*tile(4)); shot("10-lights")
tap(*row(0), wait=2.5); shot("11-lights-toggled")
tap(*row(0), wait=2.5); shot("12-lights-restored")
tap(*BACK); tap(*tile(5)); shot("13-macros")
tap(*BACK); tap(*tile(6), wait=1.5); shot("14-console")
tap(*BACK); tap(*tile(7)); shot("14b-system")
tap(*BACK); tap(*BACK); shot("15-home-again")
tap(*STOP); shot("16-confirm-stop")
tap(*CANCEL); shot("17-stop-cancelled")

# contact sheet, 3 columns
cols, w, h, pad = 3, 480, 272, 26
rows_n = (len(shots) + cols - 1) // cols
sheet = Image.new("RGB", (cols * (w + 8) + 8, rows_n * (h + pad + 8) + 8), (40, 40, 38))
d = ImageDraw.Draw(sheet)
for i, (name, im) in enumerate(shots):
    x = 8 + (i % cols) * (w + 8)
    y = 8 + (i // cols) * (h + pad + 8)
    d.text((x, y + 4), name, fill=(230, 230, 220))
    sheet.paste(im, (x, y + pad))
sheet.save(os.path.join(OUT, "sheet.png"))
print("captured", len(shots))
