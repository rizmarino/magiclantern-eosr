# Other ML features on the EOS R

Standard Magic Lantern features, ported to the R and checked on the camera. They work as described in the general
Magic Lantern documentation (https://wiki.magiclantern.fm); R-specific notes below.

| Tab | Features |
|---|---|
| Expo | ISO, shutter, aperture, exposure presets, Kelvin WB (see [focus-exposure-audio.md](focus-exposure-audio.md)), Auto ETTR (movie) |
| Overlay | Global Draw, zebras, focus peaking, false colour, histogram, waveform, spotmeter, vectorscope, cropmarks, Clear overlays, colour scheme, RAW histogram / zebras (movie) |
| Shoot | Intervalometer, advanced bracketing (HDR / DOF), motion detect, silent burst, LV silent pictures |
| Focus | Trap focus (MF, hold half-press), rack focus, Lua `lens.focus` steps; [autofocus while recording](raw-video.md#autofocus-while-recording) in 4K raw uncropped (Movie tab) |
| Display | Info bars with auto-hide, rear screen and EVF |
| Scripts | Lua scripting (examples: calc, editor, pong, sokoban) |
| Modules | adv_int (advanced intervalometer), arkanoid, bench (card benchmark), file_man, lua, doom |
| Debug | Free memory, battery report, temperatures, image buffers, screenshot, task list |

## Menu style
Prefs > **Menu style**: **Sidebar** (default), **Touch** or Classic. Keys and settings are the same in all three.

- **Sidebar** puts the tabs as names down the left and each value under its setting.
- **Touch** is the Sidebar layout with bigger rows, tabs and buttons, and reacts to the touch screen: tap a tab, a
  row, a switch (on/off) or `>` (submenu); **Close/Back/Done** and **INFO** are the buttons at the top. Settings with a
  few values open a choice panel (tap one, or tap outside to close it); numbers show **-** and **+** buttons. Drag the
  list or the tab column to scroll. Dragging the tab column doesn't change tab; tap one to open it.

Prefs > **Touch in menu** (ON): taps act in the Touch style. While the ML menu is open, touches stay in ML, so touch AF
and touch shutter don't fire behind it. A touch that starts while the menu is closing, or up to 1 s after, does
nothing (a touch reaching Canon at that moment froze the camera once in testing). With the EVF in use, taps are
ignored.

Prefs > **Smooth scrolling** (ON, Touch style only): the list and the tab column follow the finger, glide on after a
flick and settle on a whole row; a touch on a moving list stops it. Joystick / dial moves glide too. OFF: a drag
moves whole rows and dragging the tab column changes tab. On the camera it runs at about 9-18 frames per second.

Prefs > **Menu colours**: Teal, **Amber** (default), Blue, Night red, High contrast (Display > Color scheme leaves them
as they are).

Switches always show the setting's value. A grey switch means the setting can't work right now (for example zebras
while Global Draw is off); the help line says why.

![Touch style: dragging and flicking the list, scrolling the tab column, tapping a tab](img/ui/touch-scroll.gif)

![Prefs tab in the Sidebar style, Amber](img/menu-prefs-amber.png)

![The five colour schemes in the Touch style](img/ui/schemes.png)

The images are PC renders of ML's own menu drawing code (`src/menu_sidebar_r.c`) with ML's fonts. If the Sidebar or
Touch menu ever stops while it is drawing, the next start goes back to Classic by itself and says so. Debug > **Touch
log** writes every touch event (and frame times while scrolling) to `ML/LOGS/TOUCH.TXT`; it is OFF at every power-on.

## R-specific notes
- **Trash** opens/closes the ML menu (the R has no dedicated ML button). PLAY opens an entry's submenu.
- The ML menu can't be made transparent over live view on the R, so features that rely on "PLAY hides the menu, then
  arrows adjust" in stock ML work differently: set values in the menu, then close it.
- Motion detect and trap focus measure the frame centre only.
- No ML beeps in movie mode.
- Not available on the R: follow focus, focus end point, FPS override, bitrate control, dual ISO (no per-line ISO
  control found in the R's sensor registers), Canon H.264 crop modes.
