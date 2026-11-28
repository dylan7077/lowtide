# Third-party material

| What | Where | License |
|---|---|---|
| [Spleen](https://github.com/fcambus/spleen) bitmap fonts by Frederic Cambus (8x16, 12x24, 16x32) | `tools/assets-src/fonts`, compiled into `src/assets.h` | BSD 2-Clause, see `tools/assets-src/fonts/LICENSE.spleen` |
| [pixelarticons](https://github.com/halfmage/pixelarticons) by Gerrit Halfmann | `tools/assets-src/icons`, compiled into `src/assets.h` | MIT, see `tools/assets-src/icons/LICENSE.pixelarticons` |
| [stb_image](https://github.com/nothings/stb) by Sean Barrett | `third_party/stb_image.h` | Public domain or MIT (your choice) |

The sunset mark drawn on the home screen is the Seaside IT logo. It is used with permission and is
not covered by the MIT license of this repository; replace `draw_logo()` in `src/lowtide.c` to ship
your own mark.
