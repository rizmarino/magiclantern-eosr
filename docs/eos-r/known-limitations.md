# Known limitations and issues (EOS R)

Tested on one EOS R (firmware 1.8.0, build 7.3.9) with two cards. Expect differences on other bodies, lenses and
cards, and please report them with the card's `ML/LOGS/` and any `CRASHnn.LOG`.

## Limitations (by design or not solvable so far)
- **Lossless 12-bit 4K 29.97p** drops ~1 frame in 3: 4K raw cropped offers 10-bit only there (since v5.118 the menu
  lists only camera-tested combinations, see [raw-video.md](raw-video.md#only-tested-settings-are-offered)).
- **4K tall / wide sizes** (16:9, Tall, Open gate, Wide, Wide 16:9): 23.98p only, lossless 10-bit, an AF method with
  magnify (1-point AF).
- **ML overlays pause while a raw clip records** (zebras, peaking, histograms; they come back when it stops): with them
  drawing, 4K Tall lost half its frames (v5.121). The REC line, crop marker and Frame guide stay.
- **4K tall/wide, Wide**: faint green tint on the rightmost ~3 % of the live view; **Wide 16:9 + Screen view Whole
  frame**: coloured band at the right edge of the live view. Recordings are clean in both.
- **4K tall/wide, 3:2 screen** (seen in Open gate): faint green band along the bottom of the live view. Recordings are
  clean.
- **4K tall/wide, 3:2 screen and Wide letterbox**: Canon's grid and AF frame keep their 16:9 positions. The 3:2 screen
  also fits the EVF (black bars left and right); the Wide letterbox's EVF picture and HDMI are not adapted.
- **Wide** modes: the picture is not centred on the lens axis (extra columns on the right; needed for AF).
- Tall / wide 4K sizes stay at the 4K crop (~1.7x). **4K raw uncropped** has the full sensor width, but only a third of
  the columns (softer left to right), at 23.976p or 25p with Canon on NTSC, without audio.
- **Autofocus in 4K raw uncropped** is ML's own contrast AF: one search per press (3.4-5.5 s when it finds focus), visible in the
  clip, no tracking. It can miss with two distances in the box. Tested with one lens
  ([raw-video.md](raw-video.md#autofocus-while-recording)).
- Lossless in photo-mode live view drops ~20 % of frames: use movie mode.
- Pre-record clips have no audio. Many clips drop 1-3 frames in the first ~0.1 s (marked in the clip).
- **C-RAW bursts that fill the buffer** at a raised silent-burst rate can freeze the camera, also just after you let go while
  photos are still being saved (seen again on v5.151). Use RAW, or Burst rate Canon 5.0, for long bursts.
- **No live view** (silent burst): with Always (~8.8 fps) the screen stays frozen on a picture until the burst ends; the Refresh
  choices (~7.8-8.1 fps) update it every 2nd or 3rd photo. One-Shot AF and MF only.
- LV silent pictures: 13 frames max; 12-bit tears in 4K.
- **High frame rate raw** (Canon HFR, [raw-video.md](raw-video.md)): 2304x786 at 100 / 119.88 fps (binned, ~5 sensor
  pixels per output pixel), or 2304x1106 / 2304x1290 at 89 / 78 fps, or 3:2 2304x1522 at 50 / 60 fps (NTSC only). Raw only keeps ~99.8 % of frames; with Canon's MP4 as well, ~70-77 %. Raw starts ~2.5-3 s after the REC
  press; no audio, no AF. 12-bit at 119.88 fps in a detailed scene is at the card's limit (use 10-bit).
- **HFR 3:2 at 50 fps**: the screen tears in its bottom quarter during pans while recording; the clip is not affected in the frames checked.
- No dual ISO (no per-line ISO control found), no FPS override (other than recording Canon's own HFR), no follow focus / focus end point, no ML beeps in
  movie mode. Motion detect and trap focus use the frame centre only.
- With a raw mode ON, REC records raw or, if Canon's movie size doesn't fit the mode, nothing (with HFR, Canon records
  too unless Canon recording is Raw only). No raw at 1080p 50p / 59.94p.
  Canon forgets ALL-I (goes to IPB) when its High Frame Rate goes off.
- Doom: one game per power-on; disable the module when not playing.
- Lossless clips need the PC converter (Windows `crx2mlv-gui.exe` from the
  [crx2mlv release](https://github.com/rizmarino/magiclantern-eosr/releases/tag/crx2mlv-win-v1.0), or
  `tools/eosr/lossless/crx2mlv.py`) before MLV App / mlv_dump can read them: unconverted, MLV App shows static.
  Exception: [MLV App with CRX support](https://github.com/rizmarino/MLV-App/releases/tag/eosr-crx-build1) (Windows) opens them directly, with slower playback.
  See [raw-video.md](raw-video.md#pc-side-converting-lossless-clips).

## Fixed
- **Freeze or Err 70 when a RAW burst filled the buffer** (fixed in v5.151): Canon ran out of memory that ML was using. Seen in
  v5.151 test builds; v5.150 and v5.148 may be affected too. On those versions, let go before the burst slows down, or update.
- **Raw mode greyed out after power-on** (fixed in v5.150): the saved mode worked but its menu line looked off until it was
  turned off and on again.
- **Camera stuck after a clip, battery pull needed** (fixed in v5.147): in v5.143, and most likely v5.144, a half-press or AF-ON
  while recording 4K raw uncropped, or HFR with Raw only, could leave Canon's autofocus waiting for ever, so the camera never went
  back to standby. Update, or don't touch those buttons while recording.

## Known issues (rare, not fixed)
- Photo -> movie switch crashed once in ~26 tries (Global Draw, vectorscope and RAW zebras on): Canon assert
  `EvfState.c:1790`. Cause not found.
- The ML menu froze once for ~26 s after a SET in movie mode, then recovered (Canon `ImageController.c:981`).
- A 4K tall/wide switch occasionally refuses with "cpu1 check failed" and retries once by itself; after a refusal,
  turn the mode off and on.
- Wide 16:9 stalled once after a Canon dialog had ended the taller frame; a power cycle cleared it.

## Memory
Canon needs two kinds of memory for a RAW burst that fills the buffer. Since v5.151 ML keeps its screen buffers and modules out
of Canon's way and lends Canon 256 KB more, so about 245 KB stays free at the tightest moment (measured on the camera; test
builds without these changes came down to 1 KB). Builds that use more memory need the full-buffer burst test again: several holds
of 25 s or more. ML loads at most 16 modules from `ML/modules` (the kit ships 6).
