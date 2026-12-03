<div align=center>

<img src="extras/banner.png" alt="Banner" width="35%">

</div>
<h1 align=center>Final Fantasy Dimensions II — Nintendo Switch port</h1>

This is a wrapper/port of the Android version of *Final Fantasy Dimensions II* v1.0.7
(`com.square_enix.android_googleplay.ffl2w`, native package `com.square_enix.change`).
It loads the original game engine (`libchange.so`), patches it and runs it: the real
Android `.so` runs natively inside a minimal emulated Android environment.


### How to install

You're going to need the game from your own legally-owned copy.

1. Create a folder called `ffd2_nx` in the `switch` folder on your SD card.
2. extract **`lib/arm64-v8a/libchange.so`** / **`assets/main.obb`** 
to `/switch/ffd2_nx/`.
3. *Optional* **`res/raw/movie_00e.mp4`** and **`res/raw/movie_00j.mp4`**
either at the root or in `res/raw/` subfolder. without them the intro is simply skipped.
4. Copy **`ffd2_nx.nro`** into `/switch/ffd2_nx/`.

**Nintendo Switch 2:** use `ffd2_nx2.nro` instead of `ffd2_nx.nro`, in the same folder with the
same files, and start it from kaiHEN's Homebrew Menu (hold R while launching a game).
It runs at 1080p in handheld mode and at the TV's resolution, up to 2160p, when docked.

### Configuration

`config.txt` is created on first run:
* `screen_width` / `screen_height` — render resolution; `-1` picks 1280x720 handheld and
  1920x1080 docked.
* `language` — selects the in-game language:
  `0` ja, `1` en, `2` fr, `3` de, `4` it, `5` es, `6` zh_CN, `7` zh_TW, `8` ko.
  Defaults to English.
* `cursor_speed` — pointer speed for controller play (default `32`).


### How to build

You're going to need devkitA64 and the following devkitPro packages:
* `switch-mesa`
* `switch-libdrm_nouveau`
* `switch-sdl2`
* `switch-libpng`
* `switch-ffmpeg`

`make`

For the Switch 2 (`ffd2_nx2.nro`), build with `make SWITCH2=1`. It needs the ounce-devkit's libounce
and libkaihen, and the Switch 2 Mesa SDK (`mesa-26.3.1-switch2-horizon-sdk`) in
`portlibs/switch2` or given with `SWITCH2_MESA=<path>`.

### Credits

* fgsfds for [max_nx](https://github.com/fgsfdsfgs/max_nx), which this loader is based on
* TheOfficialFloW for the original Vita ports that pioneered this technique

### Support

If you enjoy my work and want to support me :

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/D1D1P2MOG)

### Legal

This project has no direct affiliation with Square Enix. "Final Fantasy" and "Final
Fantasy Dimensions" are trademarks of their respective owners. All Rights Reserved.
No assets or program code from the original game or its Android port are included in this project. We do not condone piracy in any way, shape or form and encourage users to legally
own the original game.
