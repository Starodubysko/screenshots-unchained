# Screenshots Unchained

[![Build](https://github.com/Starodubysko/screenshots-unchained/actions/workflows/build.yml/badge.svg)](https://github.com/Starodubysko/screenshots-unchained/actions/workflows/build.yml)
[![ReShade](https://img.shields.io/badge/ReShade-6.8+-E76F51.svg)](https://reshade.me)
![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D4.svg)
[![Compatibility](https://img.shields.io/badge/Compatibility-SDR%20%26%20HDR-2EA043.svg)](#sdr-setups)

ReShade 6.8+ add-on for HDR and high-bit-depth screenshot capture on SDR and
HDR monitors. Unlocking HDR rendering on SDR displays and upgrading 8-bit
DirectX 11 games to 10-bit or FP16 preserves highlight, shadow and wide-gamut
detail for ReShade shader stacks and external post-processing, while a live
tone-mapped viewfinder keeps gameplay looking normal. On physical HDR monitors,
it leaves the display signal untouched by default and saves HDR files with
optional SDR copies.

https://github.com/user-attachments/assets/50a114ad-a176-4486-8c19-f6ca4996d443

## The Why

Standard 8-bit SDR captures clip bright highlights and break down under heavy
ReShade grading or external editing. Built-in ReShade capture records the final
screen buffer after all passes, baking any SDR preview shader into the saved
file without `OpenEXR`, depth export or companion SDR copies. OS and GPU driver
recorders require a physical or virtual HDR display and include on-screen HUDs.
HDR-to-SDR bridges tone-map before ReShade runs, stripping HDR headroom before
shaders see it, while HDR modding frameworks target per-game mods or separate
injectors instead of loading inside ReShade as a single `.addon64`.

<p align="center">
<img src="https://github.com/user-attachments/assets/d27d7c11-032e-44fe-9c64-b494490333fd" alt="The myth of 'Consensual' HDR" width="440">
</p>

## Installation

1. Download `screenshots_unchained.addon64` from
[Releases](https://github.com/Starodubysko/screenshots-unchained/releases) and
copy it next to `ReShade.ini` in a game using ReShade with full add-on
support.
2. Add `LoadFromDllMain=screenshots_unchained.addon64` under `[ADDON]` in
`ReShade.ini` or launch the game twice so the add-on writes it on first run.
3. On SDR monitors, enable HDR in the game and match **Reported Peak** under
**Advanced**, defaulting to `1000` nits and adjustable from `400` to `10000`
nits.
4. Press `Right Alt + Print Screen`, customizable under **Shortcut**, to
capture into `Screenshots Unchained` next to `ReShade.ini`. Open ReShade's
**Add-ons** tab for settings or configure **Output Folder** and **Separate
Window** under **Advanced** to dock the UI in its own `ScrUnchained` tab.

> [!WARNING]
> Anti-cheat systems in multiplayer games may block or flag custom ReShade
> add-ons and API hooks; use in offline and single-player games.

## SDR Setups

<picture>
<source media="(prefers-color-scheme: dark)" srcset="assets/sdr-pipeline-dark.svg">
<source media="(prefers-color-scheme: light)" srcset="assets/sdr-pipeline-light.svg">
<img alt="Screenshots Unchained pipeline on SDR displays" src="assets/sdr-pipeline-light.svg">
</picture>

- **HDR on SDR Monitors.** Unlocks in-game HDR on DirectX 11 and 12 so games
and HDR-aware ReShade shaders keep highlight headroom; SDR-only shaders can
still clip or distort HDR values. Captures save the raw HDR frame plus a
tone-mapped **SDR Copy**, defaulting to `8-bit` `PNG`, before the live
viewfinder runs. **Curve** (**Neutral** default, **BT.2446A** or **AgX**),
**Exposure** from `-4` to `+4 EV` in `1/3`-stop steps and **Reference White**
under **Advanced** (`80` to `400` nits, `203` default) adjust only the SDR
preview and SDR exports without altering HDR files.
- **Borderless Fullscreen.** Under **Advanced**, converts exclusive-fullscreen
requests into a borderless window on SDR displays so Windows does not drop
spoofed HDR. Running games in native Borderless Window mode is still
recommended for D3D11 swapchain upgrades, non-native resolutions and
hotsampling.
- **Inspection Overlays.** **Inspection** starts in **Normal** each session and
adds exposure and gamut previews above **Advanced**: **EL Zone** maps stops from
`18%` middle gray, **Zebra** marks SDR peak clipping and **Gamut** highlights
colors outside Rec.709. Overlays and ReShade menus stay out of saved files.
- **D3D11 8-Bit Swapchain Upgrade.** For DirectX 11 SDR games, **Swapchain**
under **Advanced** upgrades 8-bit back buffers to `10-bit` `RGB10A2` by
default or `FP16` `RGBA16F` before ReShade runs, applying 32-slice blue-noise
dithering to the 8-bit display output. Set **Off** to keep native 8-bit.

## HDR Setups

<picture>
<source media="(prefers-color-scheme: dark)" srcset="assets/hdr-pipeline-dark.svg">
<source media="(prefers-color-scheme: light)" srcset="assets/hdr-pipeline-light.svg">
<img alt="Screenshots Unchained pipeline on native HDR displays" src="assets/hdr-pipeline-light.svg">
</picture>

- **Native HDR Bypass.** Detects physical HDR output, skips spoofing and
viewfinder passes by default and reads monitor peak brightness for HDR metadata.
- **Live SDR Preview.** On DirectX 11 and 12, **Live SDR Preview** shows
tone-mapped SDR output and **Inspection** overlays on native HDR monitors for
the current session without altering HDR captures.
- **Screenshot Capture.** Captures frames before ReShade menus draw and encodes
files on worker threads without freezing gameplay.
- **HDR Metadata and SDR Copies.** Embeds standard HDR10 color and brightness
metadata in `PNG` and `JPEG XL` files so browsers, viewers and editors
recognize HDR automatically, and writes linear `FP16` HDR with `203` nits
mapped to `1` in `OpenEXR`. **SDR Copy** defaults to **Off** and can save an
`8-bit`, `12-bit` or `16-bit` tone-mapped `PNG` or `JXL` alongside each HDR
capture for sharing.

## Formats and Compatibility

| Format | Purpose | Bit Depth | Options |
| :--- | :--- | :--- | :--- |
| **PNG** (`.png`) | Default lossless format with broad app and browser support | `8` or `16-bit` SDR; `16-bit` HDR PQ | Automatic HDR10 metadata |
| **JPEG XL** (`.jxl`) | `16-bit PNG` quality at a fraction of the file size | `8`, `10` or `12-bit` SDR; `10` or `16-bit` HDR PQ | **Lossless**, **Balanced** (default) or **Compact** |
| **OpenEXR** (`.exr`) | Linear FP16 output and float depth for compositing and grading | `FP16` linear SDR or HDR | **Rec.2020** (default), **Rec.709** or **ACEScg**; **PIZ** (default), **ZIP** or **PXR24**; embedded `Z` |

| API | Capabilities |
| :--- | :--- |
| **D3D12** | HDR spoofing, frame-generation support, live SDR viewfinder, **Depth Map** and screenshot capture |
| **D3D11** | HDR spoofing, live SDR viewfinder, `10-bit` or `FP16` **Swapchain** upgrade, **Depth Map** and screenshot capture |
| **Vulkan / D3D10 / OpenGL** | Screenshot capture in `PNG`, `JPEG XL` and `OpenEXR` |

- **Bit-Depth Parity.** `16-bit PNG` matches `12-bit JXL`, as well as `10-bit`
`JXL` on `RGB10A2` passthrough, in visual quality. `PNG` uses 16-bit because
the format supports only 8-bit and 16-bit containers. High-bit tone-mapped
SDR `JXL` uses `12-bit` even on `10-bit` HDR10 sources because PQ-to-sRGB
conversion runs in float and loses shadow precision at 10-bit.
- **8-Bit Dithering.** Quantizing `10-bit`, `FP16` or HDR frames to `8-bit`
turns smooth gradients into visible steps, so `8-bit` exports apply blue-noise
dithering on step-down while saving native 8-bit SDR buffers untouched.
- **SDR OpenEXR.** In SDR mode, `OpenEXR` linearizes display-referred `8-bit`
and `10-bit` buffers to `FP16` without adding HDR highlight headroom. It keeps
`FP16` swapchain shader headroom with `203` nits mapped to `1` and embeds float
`Z` depth in the same file when **Depth Map** is on.
- **Depth Map.** On DirectX 11 and 12, **Depth Map** captures linear depth
from ReShade's **Generic Depth** add-on and shows live buffer status in the UI;
verify alignment with `DisplayDepth.fx`. If depth is unavailable, turn off
in-game MSAA, check **Generic Depth** in ReShade's **Add-ons** tab and keep
effects on or set `[DEPTH] DepthCopyBeforeClears=1` in `ReShade.ini`. `OpenEXR`
embeds a 32-bit float `Z` channel rounded to 24-bit precision, where **PXR24**
keeps RGB lossless with the smallest depth files, while `PNG` and `JPEG XL`
save a companion 16-bit linear grayscale `*_depth.png`. Games write raw depth
without antialiasing and often dither alpha cutouts, so depth edges look
rougher than TAA or upscaled color. Supersample and downsample after
post-processing for clean edges.

![HDR OpenEXR, linear depth map and depth-masked bokeh with relighting](https://github.com/user-attachments/assets/32de1deb-95b2-4bea-bad9-d36b72ce5c9f)

- **Hardware Notes.** DXGI and DisplayConfig hooks work across NVIDIA, AMD and
Intel GPUs. In-game testing covers a hybrid Lenovo Legion 5 15ARP8 laptop
(NVIDIA GeForce RTX 4060 Laptop GPU with AMD Radeon iGPU) on its built-in SDR
display; physical HDR monitors and discrete AMD or Intel GPUs remain untested.
Games using proprietary AMD AGS HDR paths without DXGI fallback are not
spoofed.
- **Diagnostics.** Under **Advanced** / **Debug**, **Copy Diagnostics** copies
anonymized setup and capture telemetry, alongside toggles for **Early Load
(DllMain)**, **Spoof DXGI**, **Spoof NVAPI**, **Hide NVAPI**, **Sync ReShade
Screenshot Key** and **Bypass Viewfinder (Raw)**. Separate multiple `[ADDON]
LoadFromDllMain` filenames in `ReShade.ini` with commas.
- **Uninstall.** Delete `screenshots_unchained.addon64` from the game folder
and remove its entry from `[ADDON] LoadFromDllMain` in `ReShade.ini`.

## Build

Requires [CMake](https://cmake.org/download/) 3.20+,
[Git](https://git-scm.com/download/win) and
[Visual Studio](https://visualstudio.microsoft.com/downloads/) 2022 or newer
with the **Desktop development with C++** workload:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The compiled add-on is written to
`build\Release\screenshots_unchained.addon64`.

## Support

Thanks for stopping by! If you have the means and feel like
supporting my questionable tinkering financially, you can chip in here:

- [**Tip Jar**](https://send.monobank.ua/jar/3maQ1jeZKB) (Card, Apple Pay, Google Pay)
- **Solana** (SOL, USDC, USDT):
  ```text
  FRavTdSuQ2czFqMsuj7xW9QNJdJoUxx3rMWhdmQDRh3G
  ```

## License

[MIT](LICENSE) © 2026 Starodubysko ·
[Third-party licenses](THIRD_PARTY_LICENSES)
