# BioShock (2007) native HDR

A small `dxgi.dll` proxy that gives the **original 2007 BioShock** (not the Remaster) a real HDR output. HDR only: nothing else in the game is changed.

The engine already lights its scenes in floating point, well above SDR white, then clips everything to 8 bit right before display. This mod removes that clip, keeps the image in FP16 and presents it as scRGB. It is not inverse tone mapping: the highlight detail comes from the game itself.

| Original (SDR) | This mod (HDR) |
|---|---|
| ![Original SDR image](https://raw.githubusercontent.com/Ataraxsys/bioshock-2007-hdr/main/docs/sdr.png) | ![HDR image](https://raw.githubusercontent.com/Ataraxsys/bioshock-2007-hdr/main/docs/hdr.png) |

These are SDR screenshots, so they can't show the brightness of the HDR image, only the detail it recovers: the clock face, its neon tubes and the reflections on the floor are no longer clipped to white. The left one was taken with the mod's `Insert` toggle.

- UI and videos are SDR in the game's files and stay SDR, at `PaperWhiteNits`.
- Highlights roll off towards `PeakNits`.
- `Insert` switches the HDR highlights off and on in game, to compare. The key can be changed with `ToggleKey` in `BioshockHDR.ini`.
- The in-game brightness slider keeps working.
- If the window can't do HDR, the original SDR image is shown.

## Install

1. Download the zip from the [releases](../../releases) and extract it into `Builds/Release/`, next to `Bioshock.exe`.
2. Set `PeakNits` in `BioshockHDR.ini` to your display's peak brightness.
3. **Linux:** HDR must be enabled on the desktop, and the game must run on **Proton's Wayland driver** (Heroic: enable *Wine-Wayland* and *HDR*; otherwise `PROTON_ENABLE_WAYLAND=1 PROTON_ENABLE_HDR=1`). Plain X11/Xwayland is SDR only.
   **With gamescope:** add `--hdr-enabled` to its options **and** enable WoW64 mode (Heroic: *WoW64*; otherwise `PROTON_USE_WOW64=1`). The game is 32-bit, while gamescope's HDR Vulkan layer is often installed as 64-bit only; without WoW64 the game stays in SDR.
4. Start the game. The first line of `BioshockHDR.log` should be `HDR output: yes`.

To uninstall, delete `dxgi.dll` and `BioshockHDR.ini`.

## Status

Developed with the GOG version, GE-Proton 11 and KDE Plasma on an AMD GPU, using the game's DirectX 10 renderer (DirectX 9 is not supported). Only the beginning of the game has been tested. **Windows is untested.** HDR output has been confirmed both directly on Wayland and through gamescope.

## Build

`src/build.sh out.dll` (needs `i686-w64-mingw32-gcc`). `src/shaders.h` is the compiled form of `src/output.hlsl` (`vs_4_0` / `ps_4_0`).

## Credits and license

This project started from the [Luma mod for BioShock Remastered](https://www.nexusmods.com/bioshock/mods/94) and applies the same idea to the 2007 game: skip the step where the engine reduces its HDR image to SDR. Thanks to its author, and to ShortFuse and Musa, whom that mod credits for their help.

Written with Claude Code. The [Luma Framework](https://github.com/Filoppi/Luma-Framework) by Filippo Tarpini, whose mod does this for the BioShock Remasters, was studied while making this. No Luma code is copied here, but its license also covers reimplementations made with access to its source, so this project is distributed under the same terms: see [LICENSE-Luma.md](LICENSE-Luma.md). **Non-commercial use only**; keep the credits and that notice.

Unofficial fan project, not affiliated with 2K or Take-Two. Contains no game files; you need your own copy of the game.
