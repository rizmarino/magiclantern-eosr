# Stills: silent burst and LV silent pictures (Shoot tab)

## Silent burst
Canon's **Silent shutter + High-speed continuous** shoots at 5 fps. ML raises the rate.

1. Canon: Silent shutter **Enable** (Shooting menu), Drive **High-speed continuous**.
2. ML: Shoot > **Silent burst** > Burst rate: **6.0 / 6.5 / 7.0** fps (Canon 5.0 = off). Saved.
3. Hold the shutter as usual.

| Entry | Choices | Notes |
|---|---|---|
| Burst rate | Canon 5.0, 5.5 ... 10.0 | ~7 fps is the camera's real maximum; 7.5-10 run at ~7 |
| Fast frames | All, 10, 15, 20 | frames at the faster rate per burst, then Canon 5.0 until you let go |
| No live view | OFF / Always / Refresh 1 in 3 / Refresh 1 in 2 | ~7.8-8.8 fps with One-Shot AF or MF; off by default, saved |

### No live view (~8.8 fps)
Between two silent frames Canon stops and restarts live view, and that limits the burst to ~7 fps. **Shoot > Silent burst >
No live view** leaves out some or all of those restarts, so One-Shot AF and MF bursts run faster until the buffer fills:

| Choice | Picture on the screen during the burst | Speed |
|---|---|---|
| OFF | refreshed after every photo | ~6.8 fps |
| Refresh 1 in 2 (v5.152) | refreshed after every 2nd photo | ~7.8 fps |
| Refresh 1 in 3 (v5.152) | refreshed after every 3rd photo | ~8.1 fps |
| Always (ON in v5.151) | frozen until the burst ends | ~8.8 fps |

- To follow a moving subject use one of the Refresh choices; with Always you can't see it.
- Servo AF keeps live view and uses the Burst rate setting. One-Shot and MF ignore that setting while this is on.
- The buffer fills sooner (after ~30-40 RAW photos, 4-5 s). After that the card sets the pace, as without the option.

Camera-verified: 5.5-7.0 fps measured from Canon's EXIF timestamps. On v5.151, eight RAW bursts were held for 22 to 49 s, far
past a full buffer, without an error (MF, One-Shot and Servo, No live view on and off). In the v5.152 test build, six RAW holds
of 21 to 25 s passed (Refresh 1 in 2, 1 in 3 and Always).

Limitation: **C-RAW bursts at a raised rate can freeze the camera around a full buffer**, also after you let go, while the
photos are still being saved. It happened on v5.151 at 7.0 fps. Use RAW, or Burst rate Canon 5.0, for long bursts. Three long
C-RAW holds with No live view on passed, which is too few to call it safe.

## LV silent pictures
Raw DNG stills taken from the live-view feed with no shutter at all, in movie mode: a short burst, or
**pre-capture** (frames from just before you pressed).

1. Canon: movie mode, Movie rec size **4K** (4256x2214 raw frame; FHD gives 2304x1290).
2. ML: Shoot > **LV silent pictures**: Burst or Pre-capture.
3. Half-press to arm (~2 s), full press: frames are kept while held (up to ~12). Pictures go to `S<day><hhmm>/` on
   the card root as DNG.

| Entry | Choices | Notes |
|---|---|---|
| LV silent pictures | OFF / Burst / Pre-capture | |
| Bit depth | 10-bit / 12-bit | 10-bit for 4K (12-bit is as slow as the sensor readout and tears 4K frames); 12-bit fine in FHD |
| Frames before press | 3, 5, 7, 9 | pre-capture: frames kept from before the full press (~30 fps) |
| Arm | Half-press / Always | Always: armed whenever movie live view is up (ML overlays pause, raw REC blocked) |

Limits: 13 frames at most (memory), movie-mode live view only, the exposure is the live view's (shutter speed of the
movie settings).
