<p align="center">
  <img src="docs/img/home.gif" width="640" alt="lowtide home screen on a Centauri Carbon">
</p>

<h1 align="center">lowtide</h1>

<p align="center">
  A featherweight touchscreen UI for Klipper on the Elegoo Centauri Carbon (OpenCentauri COSMOS).<br>
  One static C binary. No toolkit, no display server.
</p>

<p align="center">
  <a href="https://github.com/dylan7077/lowtide/releases/latest"><img src="https://img.shields.io/github/v/release/dylan7077/lowtide?color=black" alt="release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-black" alt="MIT"></a>
  <img src="https://img.shields.io/badge/target-armv7%20%C2%B7%20musl-black" alt="armv7 musl">
</p>

| **0.36 MB** | **0.9 %** | **20 ms** | **178 KB** |
|:---:|:---:|:---:|:---:|
| RAM | idle CPU | tap to frame | binary |

## Benchmarks

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/bench-dark.svg">
  <img src="docs/img/bench-light.svg" alt="lowtide vs GrumpyScreen: memory, idle CPU, tap latency, cold start, binary size">
</picture>

Measured on the printer itself (Allwinner R528, 2x Cortex-A7, 128 MB) with [`bench/uibench`](bench/uibench.c):
real touch events in, `/dev/fb0` watched for the result. Same script, same screen, for every UI.
Raw numbers in [`bench/results`](bench/results). Rendering headroom: **190 fps** full-screen redraw,
**395 fps** for an animated frame (it only redraws at 5 fps).

## Screens

| | |
|:---:|:---:|
| <img src="docs/img/menu.png" width="420"> | <img src="docs/img/print.png" width="420"> |
| <img src="docs/img/lane.png" width="420"> | <img src="docs/img/temperature.png" width="420"> |

Status, temperatures and a live graph · print progress with the file's thumbnail as dithered pixel art ·
AFC / CANVAS lane editor · console · macros · lights · screensaver.

## Install

On the printer (COSMOS 26.x, SSH as root):

```sh
curl -fsSL https://github.com/dylan7077/lowtide/releases/latest/download/install.sh | sh
```

Settings live in `/user-resource/lowtide/lowtide.env` (`LOWTIDE_TITLE=...`).
`sh uninstall.sh` puts GrumpyScreen back. Nothing in the COSMOS image is modified: lowtide takes the
unused `guppyscreen` screen slot.

## Build

```sh
make toolchain   # Bootlin armv7-eabihf musl toolchain, checksum-verified
make             # build/lowtide
make bench       # build/uibench
```

## How it stays small

- **Pixel fonts and icons, baked in.** [Spleen](https://github.com/fcambus/spleen) 8x16 / 12x24 / 16x32 and
  [pixelarticons](https://github.com/halfmage/pixelarticons), generated into one header (~50 KB).
- **No framebuffer copy.** Each frame is diffed row by row (FNV-1a) and only changed rows are written with `pwrite`.
- **Sized for the panel.** 4.3" at 128 ppi: body text is 3 mm tall (~20 arcmin at arm's length),
  touch targets 8.7-11.5 mm, contrast above 4.5:1.
- **Adapts to the printer.** Lanes, LEDs, sensors, commands and macros are discovered from Moonraker.

## License

MIT. Fonts, icons and stb_image keep their own licenses, see [THIRD_PARTY.md](THIRD_PARTY.md).
The sunset mark is the Seaside IT logo, used with permission.
