"""Grab the printer's screen as a PNG:  python tools/screenshot.py out.png [root@printer]"""
import subprocess
import sys

from PIL import Image

out = sys.argv[1] if len(sys.argv) > 1 else "screen.png"
host = sys.argv[2] if len(sys.argv) > 2 else "root@printer.local"
raw = subprocess.run(["ssh", host, "cat /dev/fb0"], capture_output=True, check=True).stdout
img = Image.frombytes("RGBA", (480, 272), raw[: 480 * 272 * 4], "raw", "BGRA").convert("RGB")
img.resize((960, 544), Image.NEAREST).save(out)
print("saved", out)
