# Magic Lantern for the Canon EOS R (firmware 1.8.0)

An unofficial Magic Lantern build for the EOS R. It runs alongside Canon's firmware from the memory card, like any
Magic Lantern build. Remove the card (or use one without ML) and the camera is stock again.

**Status: experimental.** Everything below was tested on one EOS R body with firmware 1.8.0. Each feature page says
what was verified on the camera and what was only checked on a PC. Use it at your own risk; keep a card without ML for
paid work.

> **AI disclosure.** Nearly all code in this fork that is not upstream Magic Lantern was written by an AI coding
> assistant (Anthropic's Claude, via the Hermes agent), directed, reviewed and camera-tested by the fork's owner.
> This applies to every commit in this fork on top of upstream `dev` (`git log 142472e95..`), whether or not its
> message says "LLM-written (disclosed)". Upstream Magic Lantern's [LLM_POLICY](../../LLM_POLICY.md) does
> not accept LLM-written changes larger than ~15 lines, so this work is published as a fork, not as upstream pull
> requests. Small fixes may be offered upstream separately.

## What's new on the EOS R

Upstream Magic Lantern for the EOS R (as of `dev` 142472e95, October 2026) offers menus, Global Draw, cropmarks and
picture style. No DIGIC 8 camera records raw video in upstream ML. This fork adds:

| Feature | Page | State |
|---|---|---|
| **Raw video** (MLV, 10/12/14-bit, audio, pre-record) | [raw-video.md](raw-video.md) | Camera-verified |
| **Lossless raw video** with Canon's own CR3 (CRX) encoder, up to 4K | [raw-video.md](raw-video.md) | Camera-verified (tested modes listed) |
| **High frame rate raw**: lossless raw at Canon's 100 / 119.88 fps, raw only or beside Canon's clip, plus taller 3x3 sets (2304x1106 ~89 fps, 2304x1290 ~78 fps) and full-sensor 3:2 (2304x1522) at 50 / 60 fps | [raw-video.md](raw-video.md#high-frame-rate-100--11988-fps) | Camera-verified |
| **4K raw uncropped**: the whole sensor width at 23.976p or 25p, 2240x3780 stretched 3x sideways (softer left to right), with button-triggered autofocus while recording | [raw-video.md](raw-video.md#4k-raw-uncropped) | Camera-verified |
| **4K tall / wide sizes**: 16:9, Tall (~3:2), Open gate (3:2), Wide and Wide 16:9 sensor readouts beyond Canon's 4K window | [4k-frame-height.md](4k-frame-height.md) | Camera-verified at 23.98p |
| **Live view that fits those frames**: 3:2 screen (rear screen and EVF) for Tall / Open gate, whole-width letterbox for Wide, whole-frame view for 16:9 | [4k-frame-height.md](4k-frame-height.md#what-the-screen-shows) | Camera-verified |
| **Frame guide**: map of recorded picture vs. screen | [4k-frame-height.md](4k-frame-height.md#frame-guide) | Camera-verified |
| **Sidebar and Touch menu styles**: touch input, smooth scrolling, five colour schemes (Classic ML menu still available) | [other-features.md](other-features.md#menu-style) | Camera-verified |
| **Silent burst** above Canon's 5 fps (up to ~7 fps, or ~7.8-8.8 fps with fewer or no live view refreshes) | [stills.md](stills.md) | Camera-verified |
| **LV silent pictures**: 4K raw DNG burst / pre-capture from movie live view | [stills.md](stills.md) | Camera-verified |
| **Rack focus** between two stored focus points | [focus-exposure-audio.md](focus-exposure-audio.md) | Camera-verified |
| Movie **Auto ETTR**, **Kelvin white balance**, raw histogram / zebras | [focus-exposure-audio.md](focus-exposure-audio.md) | Camera-verified |
| **Beeps** through Canon's sound-effect player | [focus-exposure-audio.md](focus-exposure-audio.md) | Camera-verified |
| **Doom** (optional module, bring your own WAD) | [doom.md](doom.md) | Camera-verified |
| Stock ML features ported: exposure presets, overlays, intervalometer, bracketing, Lua, ... | [other-features.md](other-features.md) | Camera-verified |

Read [known-limitations.md](known-limitations.md) before relying on any of it.

## Start here

1. [install.md](install.md): card preparation, install, uninstall.
2. [raw-video.md](raw-video.md): the main feature, plus the PC converter for lossless clips.
3. [known-limitations.md](known-limitations.md).

Building from source and the PC tools: [building.md](building.md).

## Credits

- Magic Lantern team and contributors (GPL), and **jed2nd** for the EOS R port groundwork (upstream PR #281, merged
  in this fork).
- doomgeneric (ozkl), Chocolate Doom, id Software's Doom source (GPL-2).
- LibRaw (LGPL-2.1 / CDDL): CRX decoder used by the PC converter.
- Fork owner and camera testing: riz ([rizmarino](https://github.com/rizmarino)).

License: GPL-2.0, like Magic Lantern (see [COPYING](../../COPYING)).
