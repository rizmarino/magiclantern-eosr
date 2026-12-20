# 4K tall/wide (R): more of the sensor in 4K

Canon's 4K mode reads a fixed 4256x2214 window of the sensor (about 1.7x crop) and records 3840x2160 of it.
Movie > **4K tall/wide (R)** makes the sensor read **more rows** (16:9, Tall, Open gate) or **more rows and columns**
(Wide, Wide 16:9) at the same crop factor, and records it as lossless raw (MLV).

![Movie tab with 4K tall/wide (R) set to Wide](img/menu-movie-4k-tall-wide.png)
![4K tall/wide (R) choices](img/menu-movie-4k-tall-wide-choices.png)

| Choice | Recorded picture | Aspect | vs. Canon 4K (3840x2160) | On the rear screen |
|---|---|---|---|---|
| OFF | Canon's normal 4K | | | |
| **16:9** | **4104x2312** | 16:9 | +7 % width, +7 % height | middle 3840x2160, or Screen view: Whole frame |
| **Tall** | **4104x2648** | 1.55:1 (about 3:2) | +7 % width, +23 % height | 3:2 picture, 3840x2520 of it |
| **Open gate** | **3840x2560** | 3:2 | +19 % height | 3:2 picture, 3840x2520 of it |
| **Wide** | **4320x2168** | 1.99:1 | +12.5 % width | letterbox of the whole width |
| **Wide 16:9** | **4320x2430** | 16:9 | +12.5 % width, +12.5 % height | middle 3840x2160, or Screen view: Whole frame |

All camera-tested in lossless 10-bit 23.98p (clean clips, 0 torn frames, bit-exact decode on the PC). Open gate is the
centre 3840x2560 of the Tall readout. Convert the clips on the PC like any lossless clip ([raw-video.md](raw-video.md)).

The menu images on this page are PC renders of ML's own menu drawing code (Sidebar style, default Amber colours); the
entries are copied by hand from the R build.

## Requirements
- Movie mode, Movie rec size **4K 23.98p** (the only frame rate that fits these sizes).
- **RAW video (R) and HFR raw (R) OFF**: only one of the three Movie entries can be ON. 4K tall/wide always records
  10-bit lossless MLV; REC records the raw clip, not Canon's video.
- Global Draw may stay ON (since v5.124): zebras, peaking and histograms work on the taller frame, pause during
  the switch (~2-5 s) and while a clip records, and come back after it. The crop marker is hidden in tall/wide (the
  Frame guide shows the recorded area).
- Canon **AF method: 1-point AF** (or another method with a magnify icon on screen). The switch goes through Canon's
  magnified view; Face+Tracking has no magnify, and the menu then says "paused: Canon refused zoom".
- Movie Servo AF **Disable** and Movie digital IS **Disable** recommended.

## How it switches
About 2 s after you close the ML menu in idle 4K movie live view, ML zooms in and out once by itself and shows the
recorded size, for example **"4K Tall 4104x2648, 3:2 screen"** or **"4K Wide 4320x2168, letterbox"**. Record as
usual. Changing the mode, MENU or PLAY, a Canon screen opening, or leaving 4K movie live view goes back to normal 4K
first. Recording is blocked for the second the switch takes ("4K height: switching, wait").

If the camera ever freezes during a switch: battery out, and the next start turns 4K tall/wide off by itself
("4K height OFF: froze at last switch").

## What the screen shows
![What the rear screen shows in each mode](img/screen-views.png)

- **Tall and Open gate: a 3:2 picture.** ML resizes Canon's live view so the rear screen shows 3840x2520 of the
  picture in 3:2 (Tall: 94 % x 95 % of it, centred; Open gate: the full width, 20 rows cut at the top and bottom).
  The EVF shows the same 3:2 picture undistorted, 1096x720 in Canon's EVF picture area with black bars left and
  right, and follows the eye sensor both ways while you shoot and record (camera-verified in Open gate and Tall). Start
  the mode with your eye away from the EVF: if the EVF is in use
  when ML switches, the 3:2 screen is skipped and the centre view comes up ("3:2 screen off: not on the LCD").
- **Wide: a letterbox of the whole width.** The rear screen shows all 4320 columns, with black bars above and below,
  like Canon's own 16:9 view on the 3:2 screen.
- **16:9 and Wide 16:9:** Canon's view keeps its own 3840x2160 window, so by default (Screen view **Centre 1:1**) the
  screen shows the middle of the recording. **Screen view: Whole frame** scales a 4096x2304 cut of the picture to the
  screen instead: all of 16:9 (4096 of 4104 columns), 95 % per axis in Wide 16:9.

The switch message ends with ", 3:2 screen", ", letterbox", ", whole view" or ", centre view". If the resized view
does not come up exactly as planned, ML falls back by itself until you change the mode: Wide first tries a
4096-px letterbox, then the centre view; Tall and Open gate go to the centre view. The Screen view line says why
(the details are in `ML/LOGS/TALL4K.TXT`). The recording is the same in every view.

![4K tall/wide (R) submenu, Screen view](img/menu-t4-sub-screen-view.png)

## Frame guide
Movie > 4K tall/wide (R) > **Frame guide** (OFF / bottom left / bottom right / top left / top right): a small map in a
corner of the screen while a mode is on. Yellow = recorded picture, white = what the screen shows, with the recorded
pixels beyond each screen edge (e.g. "L/R +0 T/B +4" in Wide, "L/R +132 T/B +64" in Tall).

![4K tall/wide (R) submenu, Frame guide](img/menu-t4-sub-frame-guide.png)

Audio and Pre-record in this submenu are the same settings as in RAW video (R). Fewer frames fit in memory for
pre-record at these sizes (~0.5 s).

**Readout** shows the sensor readout time of the chosen picture (e.g. Tall 38.2 ms, 14.44 us per row); it starts with
`~` (an estimate) until that height is held. See [Readout](raw-video.md#readout-rolling-shutter).

**Fast readout** (same setting as RAW video (R) > Fast readout, manual focus only) switches the 16:9, Tall and Open
gate frames to the faster 4K line in the same switch, ~12 % less rolling shutter (Tall measured 33.8 ms instead of
38.9 for the 2694 recorded rows). Not in Wide / Wide 16:9. With the lens on AF, or at 24.00p, the frame comes up at Canon's line speed and the
menu says why. Canon's focus guide doesn't show with Fast readout (it uses the AF data that Fast readout
switches off); Wide and Wide 16:9 keep it. See [Fast readout](raw-video.md#fast-readout-experimental).

## Notes per mode
- **Wide** keeps Canon's 4K window start and adds all 216 extra columns on the right of the picture, because Canon's
  dual-pixel AF assumes that start (a centred window broke AF). So Wide's picture is not centred on the lens axis:
  ~108 px of the frame centre shift to the left. AF works normally (camera-verified).
- **16:9 / Tall / Open gate / Wide 16:9** keep the extra rows centred.
- The picture size stays a 1.7x crop of the full sensor: these modes add area at the 4K crop, they don't widen the
  field of view to full frame.

## Limitations
- 23.98p only; 29.97p is beyond the sensor's readout time at these sizes.
- Canon's grid and AF frame keep their 16:9 positions on the 3:2 screen and the letterbox; AF measures where the frame
  is drawn (camera-checked in Open gate). In Wide the AF frame can sit a few percent off near the left and right
  edges. The 3:2 screen also fits the EVF (above); the Wide letterbox is rear-screen only, and its EVF picture and
  HDMI in every mode are squeezed (estimate, not checked on the camera).
- **Wide:** a faint green tint on the rightmost ~3 % of the **screen** (Canon's live-view shading correction stops
  there). Recordings are clean.
- **Wide 16:9 + Whole frame**: a coloured band (~3 % wide) at the right edge of the **screen**. Recordings are clean.
- Not tested with Canon 10-bit / C-Log modes (ML refuses whole view when Canon 10-bit is on).
