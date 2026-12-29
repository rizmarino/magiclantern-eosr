# Raw video (Movie tab: 1080p raw, 4K raw cropped, 4K raw uncropped, HFR)

ML records raw sensor data as MLV files instead of Canon's H.264. Two ways:

- **Uncompressed** (Compression: OFF): 10/12/14-bit raw, any MLV tool reads it directly. Limited by card speed to
  about 1920-2560 px wide.
- **Lossless** (Compression: Lossless): each frame goes through **Canon's own CR3 lossless encoder (CRX)**, the same
  one the camera uses for CR3 stills. Files are ~25-45 % of uncompressed, which makes 4K raw possible. Standard MLV
  tools can't decode CRX frames yet: convert them on the PC first (below). Opened unconverted, MLV App shows
  full-frame pink/green static.

## Quick start
1. Canon: movie mode, **Movie rec size 4K 23.98p** (or FHD), Movie digital IS off.
2. ML (Trash): Movie > **4K raw cropped (full sharpness)**: ON (or **1080p raw** for FHD). Inside (PLAY on the entry):
   Resolution **3840x2160**, Bit depth **10-bit**, Compression **Lossless** (Lossless source is **Direct** by default).
3. Close the ML menu, press **REC**. Press REC again to stop. Clips go to the card root as `M<day>-<hhmm>.MLV`
   (with `.M00`, `.M01` parts for long clips).
4. On the PC: convert the clip ([below](#pc-side-converting-lossless-clips): on Windows drag it onto the converter
   window), then open the `_RAW.MLV` in MLV App.

## The Movie tab
Four raw modes. Turning one ON turns the others off; SET on the one that is ON turns raw off.

| Entry | Set Canon to | What REC records |
|---|---|---|
| **1080p raw** | Full HD, 23.98p, 25p or 29.97p | the whole sensor width at 2256x1268, or a 1920 crop of it |
| **4K raw cropped (full sharpness)** | 4K (23.98p for the tall / wide sizes) | every sensor pixel from the middle of the sensor (~1.7x crop): 3840x2160 up to 4104x2648 ([tall / wide sizes](4k-frame-height.md)) |
| **4K raw uncropped (less sharp)** | Full HD, NTSC | the whole sensor width at 23.976p or 25p, 2240x3780 stretched 3x sideways ([below](#4k-raw-uncropped)) |
| **HFR** | Full HD | slow motion at 100 / 119.88 fps, 89 / 78 fps with more rows, or 3:2 at 50 / 60 fps ([below](#high-frame-rate-100--11988-fps)) |

Turning a mode on sets Canon to match, starting about 2 s after the ML menu closes (camera-tested in NTSC, v5.144):

| Mode | Canon movie size | Canon High Frame Rate |
|---|---|---|
| 1080p raw | Full HD; 23.98p, 25p or 29.97p stays, any other rate becomes 23.98p | off |
| 4K raw cropped | 4K 23.98p | off |
| 4K raw uncropped, HFR | Full HD | on |

In PAL the rate is 25p. The compression you chose (ALL-I / IPB) stays; IPB Light becomes IPB. ML does this once, when you
turn the mode on, and Canon needs about 1.5 s to switch. Canon itself goes back to Full HD 59.94p IPB when High Frame Rate
goes off, so ALL-I has to be set again after an HFR or uncropped clip (seen on the camera). Change the size or rate in Canon's menu afterwards (4K 29.97p, for example) and it stays. Nothing is
sent at power-on. If Canon doesn't fit the mode, the menu line says what to set, and REC shows the same message and
records nothing.

![Movie tab with the four raw modes (PC render of ML's menu code)](img/menu-movie-raw-modes.png)
![Movie > 1080p raw submenu (PC render of ML's menu code)](img/menu-raw-sub.png)

## Menu: 1080p raw and 4K raw cropped
| Entry | Choices | Notes |
|---|---|---|
| Resolution (1080p raw) | 1920x1080, 1920x960, 1920x800, **Full width 2256x1268** | 1920 sizes: centre crops |
| Resolution (4K raw cropped) | **3840x2160**, Full 4104x2168, 16:9 4104x2312, Tall 4104x2648, Wide 4320x2168, Wide 16:9 4320x2430, Open gate 3840x2560, 1920x1080 (2x crop) | all 1:1 sensor pixels. 16:9 to Open gate: see [4k-frame-height.md](4k-frame-height.md) |
| Bit depth | 14 / 12 / 10-bit | one setting for all raw modes; 10-bit is the usual choice for 4K |
| Compression | OFF / Lossless | Lossless needed for 3840x2160 and larger |
| Lossless source | Copy / **Direct** (default) / Direct+verify | under **Advanced...**. Direct: Canon's encoder reads the frame buffer itself; needed for 29.97p. +verify stores 1 uncompressed frame per second (diagnostic) |
| Lossless copy-out | HPCopy / HPCopy+EDMAC | under **Advanced...**. Two copy engines (faster); 12-bit 4K 29.97p always uses HPCopy |
| Pre-record | OFF / 0.5 / 1 / 2 s | 1st REC arms (PRE-REC), 2nd REC starts the clip that far back, 3rd stops. Trash cancels |
| Audio | OFF / ON | camera mic or input into the MLV, 48 kHz stereo; needs Canon Sound recording Auto or Manual |
| Audio meters | OFF / ON | L/R bars while recording |
| Crop marker | OFF / ON | frame around the recorded area (needs Global Draw ON) |
| Frame guide, Screen view | | 4K raw cropped only, for the tall / wide sizes |
| Fast readout | **OFF** / ON (MF only) | 4K raw cropped only, 23.98p: shorter sensor line with the dual-pixel AF data switched off, ~12-13 % less rolling shutter; manual focus only (see [Fast readout](#fast-readout-experimental)) |
| Data rate | (info) | rate the current setting needs, and the card speed measured in the last clip |
| Readout | (info) | sensor readout time of the recorded picture and the row time (see [Readout](#readout-rolling-shutter)) |
| Advanced... | | shows the entries marked "under Advanced..." above (an entry set to something other than its default is always shown) |

### Only tested settings are offered
Resolution, Compression and Bit depth list only the choices that recorded cleanly (at least 99 % of frames kept) on
the camera in Canon's current movie size and frame rate, or that need less than such a clip (same Canon size and
compression, a crop no bigger, no more bits, no higher frame rate). ML reads Canon's size and rate in movie live
view, so set Canon's Movie rec size first, then open the ML menu.

| Canon mode | Lossless | Uncompressed |
|---|---|---|
| 4K 23.98p / 24p | every size, 10 or 12-bit | 1920 crops, any depth |
| 4K 25p / 29.97p | 1920 crops and 3840x2160, 10-bit | 1920 crops, any depth |
| FHD 23.98p / 24p | every size, any depth | 1920 crops any depth; Full frame 10 or 12-bit |
| FHD 25p / 29.97p | every size, any depth | 1920 crops any depth; Full frame 10-bit |
| 50p / 59.94p | nothing tested: REC is refused (a 59.94p test clip recorded no frames) | same |

- Lossless source **Copy** is offered in 4K 23.98p / 24p only; elsewhere Direct.
- HFR and 4K raw uncropped offer 12-bit and 10-bit (14-bit was never tested there).
- Your saved settings stay as you picked them. When Canon's mode changes under them (12-bit at 4K 23.98p, then
  Canon set to 29.97p), the menu lines show what REC will use with a note, and REC records the nearest tested setting
  with a message ("RAW 4K 29.97p: tested setting / 10-bit"). Back in a mode where your choice was tested, it is used
  again.
- An entry with one tested choice left can't be changed; SET shows "Only 10-bit is tested at 4K 29.97p".

## 4K raw uncropped
The whole sensor width at 23.976p or 25p. The sensor is read at full detail up and down, but every 3 columns come out as one
pixel, so a clip is **2240x3780** and has to be stretched 3x sideways (6720x3780, 16:9). The clip
carries that stretch as capture info, which MLV App's code reads (not checked in its window; else set it by hand). The picture is as sharp as cropped 4K up and down, and close to 1080p from left to right: about
half the fine-detail contrast of cropped 4K (measured on one scene).

1. Canon: movie mode, video system NTSC, Movie rec size **Full HD**.
2. ML: Movie > **4K raw uncropped (less sharp)** ON. Close the ML menu and
   wait ~5 s: ML turns Canon's High Frame Rate on. The menu line then says "Ready".
3. Press **REC** to start and again to stop. No audio, no Canon MP4.

- **Frame rate**: 23.976p or 25p, both exact, both with Canon on NTSC. After a change close the menu and wait ~5 s.
- **Shutter**: Canon's dial stops at 1/125 in this mode. Shutter = 1/25, 1/30, 1/50 or 1/60 sets a slower one for the
  clip; Canon's display doesn't change.
- After one finished clip the mode comes back by itself at the next power-on. After a freeze it doesn't: turn it off
  and on.
- Camera-tested at 10-bit: a 62.6 s daylight clip, 1503 frames, none lost, 112 MiB/s. 12-bit is close to the
  card's limit: on the same card one clip lost 44 of 1457 frames; after a low-level format two clips of about a minute lost
  none (up to 135 MiB/s). If frames drop, back the card up and format it in the camera (low-level), or use 10-bit.
- 25p and exact 23.976p camera-tested in v5.149 / v5.150: no frame lost in clips of 10 to 61 s.
- Switching from a normal HFR clip to this mode and back works without a restart (camera-tested, v5.143).

![Movie > 4K raw uncropped submenu (PC render of ML's menu code)](img/menu-uncropped-sub.png)

(Rendered before **Autofocus in REC** and **Frame rate** were added.)

### Autofocus while recording
Canon's own autofocus gets no data in this readout, so ML focuses by itself: it moves the lens and looks for the
sharpest picture (contrast AF). It focuses **once per press** and then holds; it doesn't follow a moving subject.
**Autofocus in REC** in the submenu turns it off (default ON).

1. Lens on **AF**, Canon's Movie Servo AF **Disable**. AF method **1-point AF** (the others are untested).
2. Before REC, put Canon's AF point on the subject. Moving it during the clip does nothing until the next clip.
3. Press **REC**, then **AF-ON** or **half-press** once. Hold the camera still until the box changes colour.

| Box on screen | Meaning |
|---|---|
| white | where ML will focus |
| yellow | searching |
| green | in focus |
| red | not found; press again |

- **Time**: 3.4-5.5 s for the searches that found focus (5 of 6 in the v5.148 camera test); a failed one took about 11 s.
  The search is visible in the clip, so focus first and cut the start, or wait for green before the action.
- **One subject in the box**: with a near and a far object in it, the search can miss. The box is a tenth of the
  picture each way. Plain walls have nothing to focus on.
- If the picture is already sharp, don't press: the search moves the lens away first.
- Pressing REC during a search ends the clip normally.
- Tested with one lens, the EF 24-70mm f/4L IS USM. The step sizes come from that lens; others may be slower or miss more.
- Log: `ML/LOGS/CAF.TXT`.

## High frame rate (100 / 119.88 fps)
Movie > **HFR**.

ML records lossless raw at Canon's own high frame rate. **Canon recording** chooses whether Canon also records its
720p H.264 clip:

- **Raw only** (recommended): REC records only ML's raw clip. ML switches the camera into Canon's HFR readout itself
  and back to standby after the clip (~0.15-0.4 s). No Canon MP4, so all of the card's speed goes to raw, and there
  is no 7:29 clip limit.
- **Canon MP4 + raw** (default): REC goes to Canon, which records its clip; ML records raw alongside. Canon's MP4
  takes card speed, so more raw frames are lost (below).

The raw clip starts about 2.5-3 s after the REC press in both cases (the readout switch and ML's buffers).

With HFR rows at Canon 3 of 5 (the default) this is not 1080p: the sensor gives 2304x786 in Canon's HFR mode, 3
columns x 5 rows per output pixel, so the picture needs a vertical 5/3 stretch. These are binned pixels, not single
photosites: a noise test against a 1:1 4K clip showed each output pixel combines about 5 sensor pixels (3 across,
the rows partly mixed; the same in 3x3 top), so the picture is cleaner than line skipping but can still alias on
fine horizontal detail.

1. Canon: movie mode, Movie rec size **Full HD** (119.88P; 100P needs Video system PAL). ML turns High Frame Rate on.
   Focus before REC: Canon's HFR recording has no AF, and ML's own AF works in 4K raw uncropped only.
2. ML: Movie > **HFR** ON, **Canon recording: Raw only**, Bit depth **10-bit**. HFR clips are always lossless with the Direct source. No audio, no pre-record.
3. For **3x3 1080p**, **3x3 full** or **3:2**: pick it, close the menu and
   wait for "ready" on the HFR rows line (ML restarts Canon's HFR by itself, ~3 s). If the menu line says "not
   applied: power off/on, pick first", restart the camera and pick it again. After one
   clip with a taller set, it comes back by itself at the next power-on.
4. Press **REC** to start and again to stop (`M<day>-<hhmm>.MLV`; the frame rate is in the file). With Canon MP4 +
   raw, letting Canon stop also stops ML. Between clips ML waits ~3 s for the camera to settle.
5. Convert on the PC as for any lossless clip (the converter keeps the capture-info block that carries the 3x5
   subsampling; whether your MLV tool applies the vertical 5/3 stretch from it is untested).

![Movie > HFR submenu (PC render of ML's menu code)](img/menu-hfr-sub.png)

(Rendered before the 3:2 rows and **Shutter (3:2)** were added.)

| Entry | Choices | Notes |
|---|---|---|
| HFR rows | Canon 3 of 5, 3x3 top, 3x3 centred, 3x3 1080p ~89fps, 3x3 full ~78fps, 3:2 50 fps, 3:2 60 fps | 3x3 = square pixels (2304x786). 1080p (2304x1106, 89.18 fps) and full (2304x1290, 77.70 fps) read more rows at a lower rate, NTSC only (step 3). 3:2 (2304x1522, 50.00 / 59.93 fps) reads the full sensor width and height, raw only, NTSC only; ML turns Canon's HFR off and on itself to switch |
| Bit depth | 14 / 12 / 10-bit | one setting for all raw modes; 14-bit records as 12 |
| Shutter (3:2) | Canon dial, 1/25 to 1/60 | 3:2 rows only, one setting with 4K raw uncropped's Shutter; the frame rate limits it (~1/50 at 50 fps, ~1/60 at 60 fps) |
| Canon recording | Canon MP4 + raw / Raw only | Raw only: no Canon clip, more card speed for raw, no 7:29 limit; works with every HFR rows setting |
| HFR tall screen | Canon (stretched) / Square pixels | under **Advanced...**: REC screen and Canon MP4 for 1080p / full in square pixels (default), centred with black bars |
| Canon MP4 (HFR) | Keep / Delete after REC | Canon MP4 + raw only (greyed with Raw only). Delete removes Canon's 1280x720 MP4 after a clip whose MLV had no errors. Canon playback lists the deleted clip as unplayable until the next power-on |
| Auto Canon HFR | OFF / ON | under **Advanced...**: ML switches Canon's HFR off and on itself when you change modes or HFR rows (default ON; OFF = do it in Canon's menu, except for 4K raw uncropped) |
| Data rate | (info) | lossless estimate at 100 / 119.88 fps and the card speed measured in the last clip |
| Readout | (info) | readout time of the recorded rows during HFR REC (9.00 us per row) |

Camera results (one body, PNY X-Pro 90 128 GB, December 2026, v5.103-v5.105):

| Canon recording | HFR rows, rate | Depth | Clips | Frames kept | Card writes during the clip |
|---|---|---|---|---|---|
| Raw only | Canon 3 of 5, 119.88 | 10-bit | 5 clips, 60 s-2:21 | 99.8-99.9 % (e.g. 16909/16933 in 2:21) | 151-156 MiB/s |
| Raw only | Canon 3 of 5, 119.88 | 12-bit | 4 clips, 6 s-64 s | 98.9-99.7 % (7591/7615 in 64 s) | 143-152 MiB/s |
| Raw only | Canon 3 of 5, 100 (PAL) | 12-bit | 32 s, 63 s | 99.9 % (3194/3198, 6303/6310) | ~170 MiB/s |
| Raw only | 3x3 top, 100 (PAL) | 12-bit | 20 s | 99.7 % (2050/2056) | 168 MiB/s |
| Raw only | 3x3 top / centred, 119.88, detailed scene | 12-bit | 24 s each | 94 % (card limit: 6.1-6.4 bits/px needs ~160 MiB/s) | 155-160 MiB/s |
| Raw only | 3x3 1080p, 89.18 | 12-bit / 10-bit | 7 s, 66 s / 30 s | 99.9 % (5911/5917; 2692/2695) | 176-180 MiB/s |
| Raw only | 3x3 full, 77.70 | 12-bit / 10-bit | 31 s each | 99.9 % (2400/2403; 2386/2389) | 179-183 MiB/s |
| Raw only | 3:2, 50.00 (v5.149) | 10-bit | 9 s-67 s | 100 % (3333/3333 in 67 s) | 59 MiB/s |
| Raw only | 3:2, 59.93 (v5.149) | 10-bit | 9 s-59 s | 99.8-100 % (3557/3557 in 59 s) | 70 MiB/s |
| Canon MP4 + raw | Canon 3 of 5, 119.88 | 12-bit | 12 s | 77 % (1100/1426) | 75 MiB/s |
| Canon MP4 + raw | 3x3 top, 100 (PAL) | 12-bit | 7 s | 69 % (542/788) | 69 MiB/s |

- **3:2 at 50 fps**: the camera's screen tears in its bottom quarter while recording a pan. Panning frames checked from two
  clips had no break. 60 fps doesn't do it.
- Lost frames are gaps in the frame numbers (the clip's end message says how many). Raw only clips lost 3-24
  frames each, starting within ~25 ms of the clip start. No clip had a repeated frame (checked: no two consecutive frames
  identical in ~14,000 frames of 1080p / full).
- **Detailed or noisy scenes need more data**: a flat wall is ~3.6 bits/px at 12-bit, a busy room 5.8-6.5. At 119.88
  fps and 12-bit a busy scene reaches the card's ~160 MiB/s; use 10-bit (about 20 % less) for those.
- With Canon MP4 + raw, Canon's clip roughly halves the card speed left for raw; use Raw only unless you need the MP4.
- The first ~2.5-3 s after the REC press have no raw (with Canon MP4 + raw, the start of Canon's clip has no raw).

## Readout (rolling shutter)
The sensor reads the picture row by row, so in a pan vertical lines lean. The **Readout** line in each Movie submenu
shows how long the recorded picture takes from top to bottom, and the time per row (it reads Canon's line time in movie
live view; close the ML menu once in the mode you want). Each clip also logs the figure next to ML's own measurement
in `ML/LOGS/RECTEST.TXT` (`readout:` line).

| Mode | Time per row | Picture top to bottom |
|---|---|---|
| Canon 4K, ML 4K 3840x2160 / Full frame | 14.44 us | 31.2 / 31.3 ms |
| 4K tall/wide: 16:9 / Open gate / Tall | 14.44 us | 33.4 / 37.0 / 38.2 ms |
| 4K tall/wide: Wide / Wide 16:9 | 15.00 us | 32.5 / 36.5 ms |
| FHD (3 sensor rows per row) | 12.10 us | 15.3 ms |
| HFR 119.88 / 100 (786 rows) | 9.00 us | 6.9 ms |

Measured on the camera (ML's survey of 225 clips and an independent flicker test agree with Canon's timing table
within 1 ms). The lean depends on the time per sensor row, not on the picture height: the taller 4K modes take longer
but lean like normal 4K (Wide ~4 % more); 4K 1:1 leans ~3.6x more than FHD for the same lens and pan.

## Fast readout (experimental)
Movie > 4K raw cropped > **Fast readout** reads Canon's 4K rows faster:
Canon's 4K line carries the dual-pixel AF data next to the picture; with it switched off the line runs shorter
(Canon 28.88 us per 2 rows, ML 25.40 us). Rolling shutter drops by about 10 %:

| Mode | Normal (14.45 us per row) | Fast readout (~12.5 us per row) |
|---|---|---|
| 4K 3840x2160 / Full frame | 31.2 / 31.3 ms | 27.0 ms (measured) / ~27.1 ms |
| 4K tall/wide: 16:9 / Open gate / Tall (recorded 2414 / 2560 / 2694 rows) | 34.9 / 37.0 / 38.9 ms | 30.5 / 32.2 / 33.8 ms (measured) |
| Wide / Wide 16:9 | 32.5 / 36.5 ms | not available (their line is already longer, for the extra width) |

Measured = ML's sensor survey during recorded clips on the camera (v5.119); the others are worked out from the row time.

- **Manual focus only**: with the AF data off Canon's autofocus has nothing to work with, and Canon's **focus guide**
  (the MF arrows) goes away too; use Overlay > Focus peaking instead. Fast readout switches on only
  while the lens (or Canon's focus mode) is on MF, and goes back to the normal readout when you switch to AF
  (after the clip, if you are recording). The menu line says why it isn't on.
- 4K 23.98p only (the faster line is timed for that frame rate). The frame rate stays exactly 23.976 fps.
- Like 4K tall/wide, ML switches it on by itself ~2 s after the ML menu closes in 4K movie live view: the screen
  zooms in and back out once. MENU / PLAY / Q go back to normal 4K first (the key then works as usual). Magnify for a
  focus check keeps it on.
- If the camera ever stops during that switch, Fast readout is OFF at the next power-on (with a message).
- Status: camera-tested (v5.119 / v5.120) in normal 4K, 16:9, Open gate and Tall at 23.98p: lossless clips recorded clean (no extra dropped
  frames), magnify and the AF / MF hand-back work, every switch restored Canon's line exactly. Measured on the sensor
  during the clips: 4K 14.45 -> 12.48 us per row (31.2 -> ~27.0 ms, ~13 % less), 16:9 34.9 -> 30.5 ms, Open gate 37.0 ->
  32.2 ms, Tall 38.9 -> 33.8 ms (recorded rows). The picture shows the same: the shear of fast pans gives 14.18 -> 12.39 us per row (12.6 % less). A shorter line (HD 1240) froze the camera in tests, so this is
  the fastest one offered.
- Log: `ML/LOGS/FASTRO.TXT` (normal 4K) and `ML/LOGS/TALL4K.TXT` (with the taller frames); each clip's `readout:`
  line in `RECTEST.TXT` says `fast readout` and has ML's own measurement.

## Camera-tested modes
Tested on one body, PNY X-Pro 90 (V90) and Lexar 1667x cards. "Clean" = all frames recorded, PC check found no torn
or stale rows and the frames decode bit-exact.

**Lossless**
| Canon mode | ML resolution | Depth | Frame rate | Result |
|---|---|---|---|---|
| 4K | Full frame 4104x2168 | 10-bit | 23.98p | clean (99/99, 244/245) |
| 4K | 3840x2160 | 10-bit | 23.98p, 29.97p | clean (29.97p: 3 drops in 483 frames) |
| 4K | 3840x2160 | 12-bit | 23.98p | clean (373/374) |
| FHD | Full frame 2256x1268 | 12-bit, 14-bit | 29.97p | clean |
| FHD | 1920x1080 | 10-bit | 23.98p | all 207 frames recorded; one decoded and looked at (v5.142) |
| FHD, HFR on | 4K raw uncropped 2240x3780 | 10-bit | 23.98p | 1503/1503 in 62.6 s; frames from the start and end decoded clean |
| 4K | tall / wide sizes: 16:9, Tall, Wide, Wide 16:9, Open gate | 10-bit | 23.98p | clean, see [4k-frame-height.md](4k-frame-height.md) |

**Uncompressed**
| Canon mode | ML resolution | Depth | Frame rate | Result |
|---|---|---|---|---|
| FHD | 1920x1080 | 14-bit | 29.97p | clean, 3 min take (Lexar) |
| FHD | Full frame 2256x1268 | 10-bit 29.97p, 12-bit 23.98p | | clean, 20-40 s |
| 4K | 2560x1440 | 10-bit | 23.98p | clean, 40 s (needs 105 MiB/s, ~99 % of the Lexar); this size is no longer in the menu |
| 4K | 2560x1080 | 10-bit 29.97p, 12-bit 23.98p | | clean; no longer in the menu |

Many clips lose 1-3 frames in the first ~0.1 s; the clip's on-screen message then says FRAMES LOST and the MLV keeps
the gap (frame numbers skip).

## Card speed
The camera writes at most ~170-180 MiB/s to the fastest cards (Canon's own limit). Measured in ML:

| Card | Uncompressed recorder | Lossless recorder |
|---|---|---|
| PNY X-Pro 90 128 GB (V90) | ~150 MiB/s | ~170-180 MiB/s while writing |
| Lexar 1667x 64 GB | 110-112 MiB/s | |

What the modes need (uncompressed MiB/s = width x height x bits / 8 x fps / 2^20):

| Mode | 10-bit | 12-bit | 14-bit |
|---|---|---|---|
| FHD Full frame 2304x1290, 29.97p | 106 | 127 | 149 |
| 2560x1440, 23.98p | 105 | 126 | 147 |
| 4K Full frame 4256x2214, 23.98p | 269 (lossless: ~75-105 measured) | 323 | 377 |

Lossless needs depend on the scene: 2.6-3.9 bits per pixel measured at 10-bit (25-38 % of raw), so a detailed or
noisy scene needs more. The Data rate menu line shows the last clip's figures.

## PC side: converting lossless clips
Every lossless clip has to be converted into a normal uncompressed MLV (same bit
depth, audio and metadata copied) before MLV App, mlv_dump and other MLV tools can open it. Uncompressed clips open
as they are.

**Or skip converting: MLV App with CRX support** (Windows). [This MLV App build](https://github.com/rizmarino/MLV-App/releases/tag/eosr-crx-build1) opens lossless clips
directly, straight from the card. Playback is slower than for converted clips (every frame goes through the CRX
decoder: measured ~16 frames/s at 2304x1106 and ~7 at 3840x2160 on a 4-core laptop CPU), so for real-time playback
convert first. Source: the `eosr-crx` branch of
[rizmarino/MLV-App](https://github.com/rizmarino/MLV-App/tree/eosr-crx).

Converting: two converters give byte-identical output.

**Windows: `crx2mlv-gui.exe`** (Windows 10/11 x64, no install). Download `crx2mlv-windows-x64.zip` from the
[crx2mlv release](https://github.com/rizmarino/magiclantern-eosr/releases/tag/crx2mlv-win-v1.0), unzip it anywhere (e.g. a folder in Documents) and start `crx2mlv-gui.exe`. The exe isn't
code-signed: the first start may show "Windows protected your PC"; click *More info* > *Run anyway*. Building it
yourself: [building.md](building.md).
1. Start it and drag clips onto the list, or drag the whole card (or use *Add card / folder*). Each clip shows its
   size, bit depth and frame count; clips that aren't lossless are listed as skipped.
2. Pick the **Output folder** (remembered; a PC drive, not the card). Select clips to convert only those, otherwise
   *Convert all* takes every lossless clip in the list. *.M00, .M01* parts are joined automatically.
3. **Convert**. The status line shows the clip, frame and time left; *Verify 5 frames* re-reads part of each output
   and checks it. Cancel deletes the unfinished file. Open the `_RAW.MLV` files in MLV App.

`crx2mlv.exe` is the same converter on the command line (`crx2mlv.exe CLIP.MLV [OUT.MLV] [--check N]`, or several
clips with `--out DIR`).

**Linux / macOS: `tools/eosr/lossless/crx2mlv.py`**

    python3 crx2mlv.py M27-1522.MLV                 # -> M27-1522_RAW.MLV next to it
    python3 crx2mlv.py CLIP.MLV OUT.MLV --check 3   # also re-reads 3 frames and verifies them

- Needs Python 3 with numpy, and `crxdec` next to the script: a small decoder built on LibRaw's CRX code
  (`make LIBRAW=/path/to/LibRaw` in that folder, see [building.md](building.md)). Linux tested.
- Speed: the Windows converter did 4K at ~30 frames/s and 2304x1290 HFR at ~20 frames/s on a 6-core Ryzen 5 5600X
  (reading from the card); the Python one is slower (~0.3-0.6 s per 4K frame per core).
- Output is 2-6x the size of the lossless clip (the better the scene compressed, the bigger the factor): leave room.
- Verified: camera CRX frames -> converted MLV -> mlv_dump DNG -> LibRaw are bit-identical to the camera's own decode.
- `crx_verify_rawc.py` checks Direct+verify clips (the uncompressed test frames must match the compressed ones).

## Known limits
- **Lossless 12-bit 4K at 29.97p: not supported** (drops ~1 frame in 3). Use 10-bit for 4K 29.97p, or 23.98p for 12-bit.
  Every attempt to speed it up with a second memory transfer froze the camera in that mode.
- Lossless in photo-mode live view drops ~20 % of frames: use movie mode.
- Pre-record clips have no audio.
- FHD Full frame 10-bit 29.97p uncompressed is at the limit of most cards: use 23.98p or 1920x1080 for long clips.
- ML can't see Canon's own (H.264) recording; with a raw mode ON, REC records raw. With
  HFR, REC records raw only (Canon recording: Raw only) or goes to Canon and ML follows it (Canon MP4 + raw).
