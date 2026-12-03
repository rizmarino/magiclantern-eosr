# Raw video (Movie tab > RAW video (R))

ML records raw sensor data as MLV files instead of Canon's H.264. Two ways:

- **Uncompressed** (Compression: OFF): 10/12/14-bit raw, any MLV tool reads it directly. Limited by card speed to
  about 1920-2560 px wide.
- **Lossless** (Compression: Lossless): each frame goes through **Canon's own CR3 lossless encoder (CRX)**, the same
  one the camera uses for CR3 stills. Files are ~25-45 % of uncompressed, which makes 4K raw possible. Standard MLV
  tools can't decode CRX frames yet: convert them on the PC first (below).

## Quick start
1. Canon: movie mode, **Movie rec size 4K 23.98p** (or FHD), Movie digital IS off.
2. ML (Trash): Movie > **RAW video (R)**: ON. Inside (PLAY on the entry):
   Resolution **Full frame**, Bit depth **10-bit**, Compression **Lossless** (Lossless source is **Direct** by default).
3. Close the ML menu, press **REC**. Press REC again to stop. Clips go to the card root as `M<day>-<hhmm>.MLV`
   (with `.M00`, `.M01` parts for long clips).
4. On the PC: `python3 tools/eosr/lossless/crx2mlv.py M27-1522.MLV`, then open the `_RAW.MLV` in MLV App.

## Menu: Movie > RAW video (R)
| Entry | Choices | Notes |
|---|---|---|
| RAW video (R) | OFF / ON | ON: REC records MLV instead of Canon video |
| Resolution | 1920x1080, 1920x960, 1920x800, **Full frame**, 2560x1080, 2560x1440, 2880x1216, 3840x2160 | 2560 / 2880 / 3840 need Canon movie size 4K (1:1 pixels). Full frame: FHD 2256x1268, 4K 4104x2168 |
| 4K frame height | Normal, 16:9, Tall, Wide, Wide 16:9 | records more of the sensor: [4k-frame-height.md](4k-frame-height.md) |
| Frame guide, Screen view | | [4k-frame-height.md](4k-frame-height.md) |
| Bit depth | 14 / 12 / 10-bit | 10-bit is the usual choice for 4K |
| Compression | OFF / Lossless | Lossless needed for 4K Full frame and 3840x2160 |
| Lossless source | Copy / **Direct** (default) / Direct+verify | under **Advanced...**. Direct: Canon's encoder reads the frame buffer itself; needed for 29.97p. +verify stores 1 uncompressed frame per second (diagnostic) |
| Lossless copy-out | HPCopy / HPCopy+EDMAC | under **Advanced...**. Two copy engines (faster); 12-bit 4K 29.97p always uses HPCopy |
| HFR with Canon REC | OFF / ON (default ON) | in Canon's High Frame Rate movie mode, REC starts Canon's clip **and** an ML lossless raw clip at 100 / 119.88 fps: see [High frame rate](#high-frame-rate-100--11988-fps) |
| HFR rows | Canon 3 of 5, 3x3 top, 3x3 centred, 3x3 1080p ~89fps, 3x3 full ~78fps | 3x3 = square pixels. 1080p (2304x1106) and full (2304x1290) read more rows at a lower rate, NTSC only; ML turns Canon's HFR off and on itself to switch, and after one REC the set comes back by itself at the next power-on |
| HFR tall screen, Auto Canon HFR | | under **Advanced...**: square-pixel REC screen for 1080p / full (default), and ML switching Canon's HFR itself (default ON; OFF = do it in Canon's menu) |
| Pre-record | OFF / 0.5 / 1 / 2 s | 1st REC arms (PRE-REC), 2nd REC starts the clip that far back, 3rd stops. Trash cancels |
| Audio | OFF / ON | camera mic or input into the MLV, 48 kHz stereo; needs Canon Sound recording Auto or Manual |
| Audio meters | OFF / ON | L/R bars while recording |
| Crop marker | OFF / ON | frame around the recorded area (needs Global Draw ON) |
| Data rate | (info) | rate the current setting needs, and the card speed measured in the last clip |
| Advanced... | | shows the entries marked "under Advanced..." above (an entry set to something other than its default is always shown) |

## High frame rate (100 / 119.88 fps)
ML records raw at Canon's own high frame rate, **alongside** Canon's 720p H.264 clip. With HFR rows at Canon 3 of 5
(the default) this is not 1080p: the sensor
reads only 786 rows in Canon's HFR mode (2304x786, about 2256x762 real pixels, the rest is subsampling), which is the
same detail as Canon's own HFR file.

1. Canon: movie mode, **Movie rec size HFR: Enable** (119.88P; 100P needs Video system PAL). Manual focus: Canon's
   HFR recording has no AF.
2. ML: RAW video (R) ON, Bit depth **10-bit**, **HFR with Canon REC** ON (the default). HFR clips are always lossless
   with the Direct source, whatever Compression and Lossless source are set to. Audio, Pre-record and Verify are not
   used in HFR.
3. Press **REC**: Canon records its clip; about 3 s later ML starts the raw clip (`M<day>-<hhmm>.MLV`, 120000/1001 or
   100000/1000 fps in the file). Press REC again, or let Canon stop: both stop together. Wait for the screen to settle
   (about 2 s) before the next REC, or Canon records alone.
4. Convert on the PC as for any lossless clip (crx2mlv.py keeps the capture-info block that carries the 3x5
   subsampling; whether your MLV tool applies the vertical 5/3 stretch from it is untested).

Camera results (one body, PNY X-Pro 90, scenes: a white wall and normal rooms; v5.33, the recorder code of v5.34):

| Canon HFR | Clip length | Frames kept | Lossless data | Card writes during the clip |
|---|---|---|---|---|
| 100 fps (PAL) | 10-11 s | 99.3-99.5 % (7 of 1074, 5 of 990 lost) | 1.9-2.6 bits/px, 41-56 MiB/s | 123-134 MiB/s |
| 119.88 fps | 8 s | 95.8 % (942/983) | 1.9 bits/px, 50 MiB/s | 57 MiB/s |
| 119.88 fps | 16 s | 89 % (1670/1873), mostly lost after ~4 s | 1.9 bits/px, 49 MiB/s | 48 MiB/s |
| 119.88 fps | 9-13 s, bright white wall | 75-79 % | 3.0-3.1 bits/px, 76-80 MiB/s | 61-67 MiB/s |

- A frame the recorder can't keep is a gap in the frame numbers (the clip says FRAMES LOST). The sampled frames of every
  clip (4-8 per clip) decoded bit-exact; no tear check has been run on HFR clips. Lost frames come in runs of 13-27 frames about every 0.3 s once the memory buffer (about 3-4 s)
  is used up.
- **Noisy or bright scenes need more data** (a white wall took 3.1 bits/px, a normal room 1.9): use 100 fps or short
  clips for those.
- At 119.88 the card writes about 2.5x slower while recording than at 100 fps or after the clip ends (cause not
  found); the card is not the limit at 100 fps.
- The raw clip starts about 3 s after Canon's: the first seconds of Canon's clip have no raw.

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
| 4K | 4K frame heights (16:9, Tall, Wide, Wide 16:9) | 10-bit | 23.98p | clean, see [4k-frame-height.md](4k-frame-height.md) |

**Uncompressed**
| Canon mode | ML resolution | Depth | Frame rate | Result |
|---|---|---|---|---|
| FHD | 1920x1080 | 14-bit | 29.97p | clean, 3 min take (Lexar) |
| FHD | Full frame 2256x1268 | 10-bit 29.97p, 12-bit 23.98p | | clean, 20-40 s |
| 4K | 2560x1440 | 10-bit | 23.98p | clean, 40 s (needs 105 MiB/s, ~99 % of the Lexar) |
| 4K | 2560x1080 | 10-bit 29.97p, 12-bit 23.98p | | clean |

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
`tools/eosr/lossless/crx2mlv.py` turns a lossless MLV into a normal uncompressed MLV (same bit depth, audio and
metadata copied), which MLV App, mlv_dump and other MLV tools open.

    python3 crx2mlv.py M27-1522.MLV                 # -> M27-1522_RAW.MLV next to it
    python3 crx2mlv.py CLIP.MLV OUT.MLV --check 3   # also re-reads 3 frames and verifies them

- Needs Python 3 with numpy, and `crxdec` next to the script: a small decoder built on LibRaw's CRX code
  (`make LIBRAW=/path/to/LibRaw` in that folder, see [building.md](building.md)). Linux tested; any OS that builds
  LibRaw should work.
- Uses all CPU cores; about 0.3-0.6 s per 4K frame on a 4-core PC. Output is ~3x the size of the lossless clip.
- Verified: camera CRX frames -> converted MLV -> mlv_dump DNG -> LibRaw are bit-identical to the camera's own decode.
- `crx_verify_rawc.py` checks Direct+verify clips (the uncompressed test frames must match the compressed ones).

## Known limits
- **Lossless 12-bit 4K at 29.97p: not supported** (drops ~1 frame in 3). Use 10-bit for 4K 29.97p, or 23.98p for 12-bit.
  Every attempt to speed it up with a second memory transfer froze the camera in that mode.
- Lossless in photo-mode live view drops ~20 % of frames: use movie mode.
- Pre-record clips have no audio.
- FHD Full frame 10-bit 29.97p uncompressed is at the limit of most cards: use 23.98p or 1920x1080 for long clips.
- ML can't see Canon's own (H.264) recording; with RAW video ON, REC always records raw. Exception: Canon HFR mode (above), where REC goes to Canon and ML follows it.
