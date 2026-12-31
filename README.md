<p align="center">
  <img src="docs/eos-r/img/ui/hero.png" alt="Magic Lantern on the EOS R: Classic, Sidebar and Touch menu styles" width="100%">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/camera-Canon%20EOS%20R-c8102e?style=for-the-badge" alt="Camera: Canon EOS R">
  <img src="https://img.shields.io/badge/firmware-1.8.0-444?style=for-the-badge" alt="Firmware 1.8.0">
  <img src="https://img.shields.io/badge/status-experimental-f2a93b?style=for-the-badge" alt="Status: experimental">
  <img src="https://img.shields.io/badge/license-GPL--2.0-5aa9ff?style=for-the-badge" alt="License GPL-2.0">
</p>

<p align="center">
  <b><a href="docs/eos-r/install.md">Install</a></b> ·
  <b><a href="docs/eos-r/raw-video.md">Raw video</a></b> ·
  <b><a href="#the-new-menu">The new menu</a></b> ·
  <b><a href="docs/eos-r/known-limitations.md">Known limitations</a></b> ·
  <b><a href="docs/eos-r/building.md">Build from source</a></b>
</p>

> [!IMPORTANT]
> **This is an unofficial fork for the Canon EOS R (firmware 1.8.0).** It is not an official Magic Lantern release;
> please don't report its bugs upstream. Most of the EOS R code was written by an AI coding assistant and
> camera-tested by the fork's owner (full disclosure in [docs/eos-r/README.md](docs/eos-r/README.md)). Everything was
> tested on one EOS R body, so keep a card without ML for paid work.

## What it adds to the EOS R

Upstream Magic Lantern for the EOS R offers menus, Global Draw, cropmarks and picture style. No DIGIC 8 camera
records raw video in upstream ML. This fork adds:

| | Feature | Details | State |
|---|---|---|---|
| 🎬 | **Raw video**: MLV, 10/12/14-bit, audio, pre-record | [raw-video.md](docs/eos-r/raw-video.md) | Camera-verified |
| 🗜️ | **Lossless raw video** with Canon's own CR3 (CRX) encoder, up to 4K | [raw-video.md](docs/eos-r/raw-video.md) | Camera-verified (tested modes listed) |
| 🐢 | **High frame rate raw**: lossless raw at 100 / 119.88 fps, raw only or beside Canon's clip, plus taller 3x3 modes (2304x1106 ~89 fps, 2304x1290 ~78 fps) and full-sensor 3:2 (2304x1522) at 50 / 60 fps | [raw-video.md](docs/eos-r/raw-video.md#high-frame-rate-100--11988-fps) | Camera-verified |
| ↔️ | **4K raw uncropped**: the whole sensor width at 23.976p or 25p, 2240x3780 stretched 3x sideways (softer left to right), with button-triggered autofocus while recording | [raw-video.md](docs/eos-r/raw-video.md#4k-raw-uncropped) | Camera-verified |
| 📐 | **4K tall / wide**: 16:9, Tall (~3:2), Open gate (3:2), Wide and Wide 16:9 readouts beyond Canon's 4K window | [4k-frame-height.md](docs/eos-r/4k-frame-height.md) | Camera-verified at 23.98p |
| ⚡ | **Fast readout**: ~12 % less rolling shutter in 4K and the tall frames (dual-pixel AF data off, manual focus) | [raw-video.md](docs/eos-r/raw-video.md#fast-readout-experimental) | Camera-verified at 23.98p |
| 🖼️ | **Live view that fits those frames** (3:2 screen on the rear screen and EVF, letterbox for Wide) and a **frame guide** | [4k-frame-height.md](docs/eos-r/4k-frame-height.md#what-the-screen-shows) | Camera-verified |
| 👆 | **New menu**: Sidebar and **Touch** styles, touch input, smooth scrolling, five colour schemes (Classic is one setting away) | [below](#the-new-menu) · [other-features.md](docs/eos-r/other-features.md#menu-style) | Camera-verified |
| 📸 | **Silent burst** above Canon's 5 fps (up to ~7 fps, or ~7.8-8.8 fps with fewer or no live view refreshes) and **LV silent pictures** (4K raw DNG burst / pre-capture) | [stills.md](docs/eos-r/stills.md) | Camera-verified |
| 🎯 | **Rack focus** between two stored focus points | [focus-exposure-audio.md](docs/eos-r/focus-exposure-audio.md) | Camera-verified |
| ☀️ | Movie **Auto ETTR**, **Kelvin white balance**, raw histogram / zebras, **beeps** | [focus-exposure-audio.md](docs/eos-r/focus-exposure-audio.md) | Camera-verified |
| 🧰 | Stock ML features ported: exposure presets, overlays, intervalometer, bracketing, Lua scripting, modules | [other-features.md](docs/eos-r/other-features.md) | Camera-verified |
| 👾 | **Doom** (optional module, bring your own WAD) | [doom.md](docs/eos-r/doom.md) | Camera-verified |

Read [known-limitations.md](docs/eos-r/known-limitations.md) before relying on any of it.

## The new menu

The stock ML menu fits a page of small text and a row of icon tabs on the screen. On the EOS R it now comes in three
styles (**Prefs > Menu style**). Keys, settings and the menu tree are the same in all of them; only the drawing
changes.

- **Sidebar**: every tab named down the left, each value under its setting, and a choice panel instead of cycling
  through values.
- **Touch**: Sidebar's layout with big rows, tabs and buttons for the R's touch screen. Tap a tab, a row, a switch
  or `>`. Drag the list or the tab column and it follows your finger; a flick glides on and settles on a whole row.

<p align="center">
  <img src="docs/eos-r/img/ui/touch-scroll.gif" alt="Touch style: dragging and flicking the list, scrolling the tab column, tapping a tab" width="720">
  <br><sub>Drag, let go, flick, flick back, scroll the tabs, tap <b>Prefs</b>. The white circle is the finger.</sub>
</p>

<table>
  <tr>
    <td width="50%" align="center"><img src="docs/eos-r/img/ui/touch-choices.png" alt="ISO choice panel"><br><b>Tap a choice.</b> Settings with a few values open a panel with the current one marked.</td>
    <td width="50%" align="center"><img src="docs/eos-r/img/ui/touch-number-edit.png" alt="Number edited with minus and plus buttons"><br><b>Numbers get &minus; and +.</b> Tap them, or turn the dial as before.</td>
  </tr>
  <tr>
    <td width="50%" align="center"><img src="docs/eos-r/img/ui/touch-switch-dim.png" alt="Greyed switches while Global Draw is off"><br><b>Switches always show the setting.</b> Grey means it can't work right now, and the help line says why.</td>
    <td width="50%" align="center"><img src="docs/eos-r/img/ui/touch-submenu.png" alt="HFR raw submenu"><br><b>Submenus</b> open with <code>&gt;</code>. <b>Back</b> and <b>INFO</b> are the two buttons at the top.</td>
  </tr>
</table>

<p align="center">
  <img src="docs/eos-r/img/ui/schemes.png" alt="The five colour schemes: Teal, Amber, Blue, Night red, High contrast" width="100%">
</p>

**Turn it on:** press Trash to open ML's menu, then **Prefs > Menu style > Touch**. **Prefs > Smooth scrolling** and
**Prefs > Touch in menu** turn the gliding and the touch input off again. While the ML menu is open, touches stay in
ML (no touch AF or touch shutter behind it); with the EVF in use, taps are ignored.

<sub>The menu pictures are drawn on a PC by the same menu code the camera runs (`src/menu_sidebar_r.c`), with ML's
fonts; the Classic screen in the banner is a redraw for comparison. On the camera, smooth scrolling runs at about
9-18 frames per second.</sub>

## Get started

1. [install.md](docs/eos-r/install.md): card preparation, install, uninstall.
2. [raw-video.md](docs/eos-r/raw-video.md): the main feature, plus the PC converter for lossless clips. Lossless,
   HFR and 4K tall/wide clips must be converted before MLV App can open them (Windows: drag them onto
   `crx2mlv-gui.exe`, download from the [crx2mlv release](https://github.com/rizmarino/magiclantern-eosr/releases/tag/crx2mlv-win-v1.0)),
   or opened directly in [MLV App with CRX support](https://github.com/rizmarino/MLV-App/releases/tag/eosr-crx-build1).
3. [known-limitations.md](docs/eos-r/known-limitations.md).

Building from source and the PC tools: [building.md](docs/eos-r/building.md). Credits:
[docs/eos-r/README.md](docs/eos-r/README.md#credits).

---

## About Magic Lantern

Magic Lantern (ML) is a software enhancement that offers increased
functionality to the excellent Canon DSLR cameras.
  
It's an open framework, licensed under GPL, for developing extensions to the
official firmware.

Magic Lantern is not a *hack*, or a modified firmware, **it is an
independent program that runs alongside Canon's own software**. 
Each time you start your camera, Magic Lantern is loaded from your memory
card. Our only modification was to enable the ability to run software
from the memory card.

ML is being developed by photo and video enthusiasts, adding
functionality such as: HDR images and video, timelapse, motion
detection, focus assist tools, manual audio controls much more.

For more details on Magic Lantern please see [http://www.magiclantern.fm/](http://www.magiclantern.fm/)

There is a sibling repo for our patched version of Qemu that adds support
for emulating camera ROMs. This allows testing without access to a physical
camera, and automating tests across a suite of cameras.  
https://github.com/reticulatedpines/qemu-eos  
https://github.com/reticulatedpines/qemu-eos/tree/qemu-eos-v4.2.1 (current ML team supported branch)
