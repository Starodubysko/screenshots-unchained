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
it leaves the display signal untouched and saves HDR files with optional SDR
copies.

https://github.com/user-attachments/assets/ca2129a3-a395-4a2a-a563-5da310086236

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
copy it into the game folder where ReShade (with full add-on support) is
installed, next to `ReShade.ini`.
2. Add `LoadFromDllMain=screenshots_unchained.addon64` under `[ADDON]` in
`ReShade.ini` or launch the game twice so the add-on writes it on first run.
3. On SDR monitors, enable HDR in the game and match **Reported Peak** (`1000`
nits default).
4. Press `Right Alt + Print Screen` to capture. Open ReShade's **Add-ons** tab
for settings (enable **Separate Window** under **Advanced** for a dockable tab).

> [!WARNING]
> Anti-cheat systems in multiplayer games may block or flag custom ReShade
> add-ons and API hooks; offline and single-player games are recommended.

## SDR Setups

<picture>
<source media="(prefers-color-scheme: dark)" srcset="assets/sdr-pipeline-dark.svg">
<source media="(prefers-color-scheme: light)" srcset="assets/sdr-pipeline-light.svg">
<img alt="Screenshots Unchained pipeline on SDR displays" src="assets/sdr-pipeline-light.svg">
</picture>

- **HDR on SDR Monitors.** Unlocks in-game HDR on DirectX 11 and 12 so games
and HDR-aware ReShade shaders render with full highlight headroom (SDR-only
shaders can clip or distort HDR values). Captures save the raw HDR frame plus a
tone-mapped **SDR Copy** (`PNG` default) before the live viewfinder applies
**Neutral**, **BT.2390** or **AgX** curves, **Exposure** (`1/3`-stop steps) and
**Reference White** (`203` nits default; adjusts SDR preview and SDR exports
without altering HDR files).
- **Borderless Fullscreen.** Converts exclusive-fullscreen requests into a
borderless window on SDR displays so Windows does not drop spoofed HDR.
- **Inspection Overlays.** Under **Advanced**, **Inspection** previews exposure
and gamut with **EL Zone** (stops from `18%` middle gray), **Zebra** (SDR peak
clipping) and **Gamut** (colors outside Rec.709). Overlays and ReShade menus
stay out of saved files.
- **D3D11 8-Bit Swapchain Upgrade.** For DirectX 11 SDR games, **Swapchain**
upgrades 8-bit back buffers to `10-bit` (`RGB10A2`) or `FP16` (`RGBA16F`)
before ReShade runs and applies 32-slice blue-noise dithering to the 8-bit
display output.

## HDR Setups

<picture>
<source media="(prefers-color-scheme: dark)" srcset="assets/hdr-pipeline-dark.svg">
<source media="(prefers-color-scheme: light)" srcset="assets/hdr-pipeline-light.svg">
<img alt="Screenshots Unchained pipeline on native HDR displays" src="assets/hdr-pipeline-light.svg">
</picture>

- **Native HDR Bypass.** Detects physical HDR output, skips spoofing and
viewfinder passes and reads monitor peak brightness for HDR metadata.
- **Screenshot Capture.** Captures frames before ReShade menus draw and encodes
files on worker threads without freezing gameplay.
- **HDR Metadata and SDR Copies.** Embeds standard HDR10 color and brightness
metadata in `PNG` and `JPEG XL` files so browsers, viewers and editors
recognize HDR automatically and writes linear `FP16` scene color to `OpenEXR`.
**SDR Copy** defaults to **Off** and can save a tone-mapped `PNG` or `JXL`
alongside each HDR capture for sharing.

## Formats and Compatibility

| Format | Purpose | Bit Depth | Options |
| :--- | :--- | :--- | :--- |
| **PNG** (`.png`) | Lossless files with broad app and browser support (default) | `8` or `16-bit` SDR; `16-bit` HDR PQ | Automatic HDR10 metadata |
| **JPEG XL** (`.jxl`) | `16-bit PNG` quality at a fraction of the file size | `8`, `10` or `12-bit` SDR; `10` or `16-bit` HDR PQ | **Lossless**, **Balanced** (default) or **Compact** |
| **OpenEXR** (`.exr`) | Linear HDR scene color and depth for external grading | `FP16` linear HDR | **Rec.2020** (default), **Rec.709** or **ACEScg**; **PIZ** (default), **ZIP** or **PXR24**; `Z` depth |

| API | Capabilities |
| :--- | :--- |
| **D3D12** | HDR spoofing, frame-generation support, live SDR viewfinder, depth export and screenshot capture |
| **D3D11** | HDR spoofing, live SDR viewfinder, 8-bit SDR **Swapchain** upgrade (`10-bit` or `FP16`), depth export and screenshot capture |
| **Vulkan / D3D10 / OpenGL** | Screenshot capture (`PNG`, `JPEG XL` and `OpenEXR`) |

- **Bit-Depth Parity.** `16-bit PNG` matches `12-bit JXL` (and `10-bit JXL` on
`RGB10A2` passthrough) in visual quality; `PNG` uses 16-bit because the format
supports 8-bit and 16-bit containers only. Tone-mapped SDR `JXL` uses `12-bit`
even on `10-bit` HDR10 sources because PQ-to-sRGB conversion runs in float and
loses shadow precision at 10-bit.
- **8-Bit Dithering.** Quantizing `10-bit`, `FP16` or HDR frames directly to
`8-bit` turns smooth gradients into visible steps, so `8-bit` exports apply
blue-noise dithering on step-down while saving native 8-bit SDR buffers
untouched.
- **Depth Channel.** On DirectX 11 and 12, **Include Depth (Z)** adds a linear
32-bit float `Z` channel from ReShade's **Generic Depth** add-on rounded to
24-bit float precision; **PXR24** keeps RGB lossless and saves the smallest
depth files.
- **Hardware Notes.** DXGI and DisplayConfig hooks work across NVIDIA, AMD and
Intel GPUs. In-game testing covers a hybrid Lenovo Legion 5 15ARP8 laptop
(NVIDIA GeForce RTX 4060 Laptop GPU with AMD Radeon iGPU) on its built-in SDR
display; physical HDR monitors and discrete AMD or Intel GPUs remain untested.
Games using proprietary AMD AGS HDR paths without DXGI fallback are not
spoofed.
- **Diagnostics.** Under **Advanced** / **Debug**, **Copy Diagnostics** copies
anonymized setup and capture telemetry. Separate multiple
`[ADDON] LoadFromDllMain` filenames in `ReShade.ini` with commas or toggle
**Early Load (DllMain)** in the UI.
- **Uninstall.** Delete `screenshots_unchained.addon64` from the game folder
and remove its entry from `[ADDON] LoadFromDllMain` in `ReShade.ini`.

## Build

Requires [CMake](https://cmake.org/download/) 3.20+,
[Git](https://git-scm.com/download/win) and
[Visual Studio](https://visualstudio.microsoft.com/downloads/) 2022 or newer
(**Desktop development with C++**):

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
