/* filmroll: a Canon camera as a film camera (built into this ML fork).
 * Made on the EOS M; 100D, 650D, 700D and others build from the same code.
 *
 * The camera side of the film OS (ml-dev/filmos): rolls, the roll log the
 * PC lab reads, film settings, the viewfinder HUD, and the fos_port_*
 * functions through which the film OS takes the screen and the buttons.
 *
 *  - the film OS is the camera's own interface: the film shelf at start
 *    up, home and its settings pages instead of the Magic Lantern menu.
 *    The ML menu is gone: what used to open it (two-finger tap, long
 *    press on DOWN, modules) opens home.
 *  - an SLR-viewfinder HUD in LiveView: a bar under the picture with the meter's needle,
 *    red LED readout that lights on half-shutter, frame counter, wind
 *  - PLAY opens the prints the camera has developed, never Canon's
 *    playback of undeveloped frames
 *  - a finished roll is developed in the camera (fos_dev.c): its RAWs
 *    become prints in ML/DARKROOM, shown on their own palettes
 *  - manual lenses: the f-stop is dialled in and logged for the lab
 *
 * Loading a roll sets picture style, contrast / saturation / colour tone,
 * white balance and ISO for that stock, and starts a roll log next to the
 * images (DCIM/xxxCANON/ROLL_nnn.TXT) that the PC film lab reads
 * (the desktop darkroom, Darkrooms). Film keys must match films/films.py.
 *
 * Shots are detected by watching the file number, so every frame is
 * logged even in burst mode.
 */

#ifdef MODULE
/* ML/modules/filmos.mo is built for one camera (fork/module/Makefile), so it
 * takes that camera's definitions, as autoexec.bin does */
#include "internals.h"
#include "internals-common.h"
#include "features.h"
#include "consts.h"
#include "gui.h"        /* ahead of dryos.h's gui-common.h, as in autoexec.bin */
#endif
#include <dryos.h>
#include <module.h>
#include <property.h>
#include <menu.h>
#include <config.h>
#include <lens.h>
#include <picstyle.h>
#include <beep.h>
#include <bmp.h>
#include <fio-ml.h>
#include <fileprefix.h>
#include <notify_box.h>
#include <zebra.h>
#include <propvalues.h>
#include <gui-common.h>
#include <tasks.h>
#include <mem.h>
#include <powersave.h>
#include <shoot.h>      /* set_flash_firing */
#ifdef CONFIG_BATTERY_INFO
#include <battery.h>
#endif
#ifdef MODULE
/* built as ML/modules/filmos.mo (build_fork.sh --module): the core keeps
 * these three names for its shim (filmhook.c), the module's own go by others */
#define handle_filmroll_keys     fr_handle_keys
#define filmroll_menu_requested  fr_menu_requested
#define filmroll_overlays_active fr_overlays_active
#endif
#include "filmroll.h"
#include "fos.h"
#include "fos_dev.h"
#include "fos_crx.h"
#include "fos_wcopy.h"

#include <stdarg.h>

#ifdef CONFIG_R
/* The EOS R (DIGIC 8) runs a newer Magic Lantern than the base the other cameras build on
 * (riz's magiclantern-eosr):
 *  - the picture-style setters are picstyle_set_current_* there (they check the property's size
 *    and the value's range, and change the selected style, as lens_set_* did);
 *  - its ML layer is RGBA: the film OS's colours go into ML's indexed -> RGBA table
 *    (bmp_set_palette_argb), not into DIGIC 4/5 palette registers, which the R doesn't have;
 *  - bmp_vram_real() is a Canon buffer ML never shows: the film OS draws into bmp_vram();
 *  - no meter reading is known yet (no AE_VALUE): the HUD's needle stays off;
 *  - its RAWs are CR3, and Image quality is encoded as on the other DIGIC 8 bodies (lens.c). */
#define lens_set_contrast    picstyle_set_current_contrast
#define lens_set_sharpness   picstyle_set_current_sharpness
#define lens_set_saturation  picstyle_set_current_saturation
#define lens_set_color_tone  picstyle_set_current_color_tone
extern void bmp_set_palette_argb(const uint32_t *pal);
#define FOS_VRAM() bmp_vram()
/* ML's redraw task converts the indexed layer to the screen only when asked (bmp_printf and friends ask;
 * a plain write into bmp_vram() doesn't): without this the screen showed half-drawn pages, with live
 * view through the parts still cleared (0.2.4-eosr.1, camera 2026-11-28) */
extern uint32_t ml_refresh_display_needed;
#define FOS_PUSH() (ml_refresh_display_needed = 1)
#define FOS_RAW_EXT "CR3"
#ifndef AE_VALUE
/* No AE_VALUE on the R: the meter reads LiveView instead (lv_meter below, eosr.29), which with exposure
 * simulation on shows the picture at the exposure set. 0 = no reading, then the needle stays off. */
static int lv_meter_ev8(int *valid);
static int lv_meter_valid = 0;
static int fos_lv_ae_value() { return lv_meter_ev8(&lv_meter_valid); }
#define get_ae_value() fos_lv_ae_value()
#define FOS_LV_METER 1
#endif
#else
#define FOS_VRAM() bmp_vram_real()
#define FOS_PUSH() ((void) 0)
#define FOS_RAW_EXT "CR2"
#endif

extern int ml_started;
extern void set_backlight_level(int level);
extern void CancelDateTimer();

/* user settings */
static CONFIG_INT("filmroll.film",      film_sel,         0);
static CONFIG_INT("filmroll.exp",       exp_sel,          0);
static CONFIG_INT("filmroll.hud",       hud_enabled,      1);
static CONFIG_INT("filmroll.focus",     focus_screen,     1);
static CONFIG_INT("filmroll.leds",      leds_on_half,     1);
static CONFIG_INT("filmroll.wind",      wind_mode,        1);   /* 0 off, 1 reminder (2, from before 0.2: locked the shutter; a reminder now) */
static CONFIG_INT("filmroll.playlock",  play_lock,        1);
static CONFIG_INT("filmroll.wifi",      wifi_prints,      1);   /* each print's JPEG also beside its RAW (Canon's Wi-Fi sends it) */
static CONFIG_INT("filmroll.startup",   startup_picker,   2);   /* 0 off, 1 when no film, 2 always */
static CONFIG_INT("filmroll.bootanim",  boot_anim,        1);
static CONFIG_INT("filmroll.debug",     debug_log,        1);
static CONFIG_INT("filmroll.mode",      film_mode,        0);   /* 0 Basic, 1 Realistic (FS_MODE) */
static CONFIG_INT("filmroll.lens_wide", lens_widest,      6);   /* index into fos_fstops: f/1.8 */
static CONFIG_INT("filmroll.fstop",     manual_fstop,     6);
static CONFIG_INT("filmroll.ap_keys",   aperture_keys,    0);   /* 0 wheel in Av, 1 up/down, 2 menu only */
static CONFIG_INT("filmroll.scr_std",   scr_std,          0);   /* screen colour: 0 Canon, 1 Rec.709 */
static CONFIG_INT("filmroll.scr_sat",   scr_sat,          0);   /* -6..6 */
static CONFIG_INT("filmroll.scr_warm",  scr_warm,         0);
static CONFIG_INT("filmroll.scr_bright", scr_bright,      0);
static CONFIG_INT("filmroll.scr_flip",  scr_flip,         0);   /* 0 Canon's hinge, 1 normal, 2 upside down, 3 mirrored */
static CONFIG_INT("filmroll.expsim",    expsim_set,      -1);   /* LiveView's exposure simulation: 1 on, 0 off, -1 as Canon has it */
static CONFIG_INT("filmroll.hud_style", hud_style,        0);   /* FOS_HUD_*: classic, minimal, rangefinder, clean */
static CONFIG_INT("filmroll.hud_batt",  hud_batt,         1);   /* the battery on the HUD */
static CONFIG_INT("filmroll.size",      print_size,       1);   /* FOS_SIZE_*: the darkroom's prints (S, M, L) */
static CONFIG_INT("filmroll.stamp",     date_stamp,       0);   /* the date in the corner of each print */
static CONFIG_INT("filmroll.recent",    recent_films,     0);   /* the films loaded last (FS_RECENT) */
static CONFIG_INT("filmroll.iso_lock",  iso_lock,         0);   /* the film's ISO held while a roll is in (FS_ISO_LOCK) */
static CONFIG_INT("filmroll.fav",       fav_films,        0);   /* the starred films: the first four (FS_FAV) */
static CONFIG_INT("filmroll.fav_fifth", fav_fifth,        0);   /* and the fifth (FS_FAV2) */
static CONFIG_INT("filmroll.fade",      page_fade,        1);   /* the short fade between screens */
static CONFIG_INT("filmroll.canon_off", canon_hidden,     0);   /* the EOS M: Canon's LiveView graphics kept off the HUD (#67) */
static CONFIG_INT("filmroll.lang",      lang_set,         0);   /* the language: 0 Auto, a FOS_LANG_ + 1 (FS_LANG) */

/* roll state, kept across power cycles */
static CONFIG_INT("filmroll.loaded",    roll_loaded,      0);
static CONFIG_INT("filmroll.roll",      roll_number,      0);
static CONFIG_INT("filmroll.roll_film", roll_film,        0);
static CONFIG_INT("filmroll.roll_exp",  roll_exposures,   36);
static CONFIG_INT("filmroll.shot",      frames_shot,      0);
static CONFIG_INT("filmroll.lastfile",  last_file_number, -1);
static CONFIG_INT("filmroll.logdir",    roll_folder,      0);
static CONFIG_INT("filmroll.needwind",  need_wind,        0);

static char log_path[64];

static volatile int leds_until = 0;     /* keep LEDs lit until this ms clock */
static volatile int hud_dirty = 1;

#define ROLL_FINISHED (roll_loaded && frames_shot >= roll_exposures)
#define ROLL_IN_PROGRESS (roll_loaded && frames_shot < roll_exposures)

static volatile int end_due = 0;        /* the roll was just finished: ms when to ask about it */
static volatile int dev_busy = 0;       /* developing: keep the camera awake */

/* the last frames, for the roll page (also read back from the log) */
static struct { int no; char time[6]; char fstop[6]; } recent[FOS_RECENT];
static int nrecent = 0;
static char loaded_at[20];
static int recent_valid = 0;
static int last_shot_ms = -100000;      /* when poll_frames last saw a new frame */
static volatile int last_key_ms = 0;    /* when a button other than the shutter was last pressed (handle_filmroll_keys) */

/* ---------------------------------------------------------------- debug log */

/* field-test trace in ML/FILMROLL.LOG; turn off in System once things work */
static void save_state(const char *why);    /* the roll's state written at once (below) */

static void dbg(const char *fmt, ...)
{
    if (!debug_log)
        return;

    char buf[192];
    int n = snprintf(buf, sizeof(buf), "%7d  ", get_ms_clock());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);

    FILE *f = FIO_CreateFileOrAppend("ML/FILMROLL.LOG");
    if (!f)
        return;
    my_fprintf(f, "%s\n", buf);
    FIO_CloseFile(f);
}

/* The camera waiting for a picture, the screen the film OS opens from.
 * On the EOS M that is LiveView; a DSLR (100D, 650D, 700D ...) is mostly
 * shot through its optical viewfinder, so there it is also Canon's shooting
 * screen with LiveView off. */
#if defined(CONFIG_EOSM) || defined(CONFIG_EOSM2) || defined(CONFIG_R)
#define FOS_LV_ONLY 1
#else
#define FOS_LV_ONLY 0
#endif
/* Movie mode as the film OS sees it. On the 50D the movie switch is a menu
 * setting (Live View function settings -> Movie display): once it is on,
 * is_movie_mode() is true for every LiveView frame, recording or not, so the
 * HUD never drew there (#211). Only a recording keeps the screen from the film
 * OS on the 50D. Canon's settings (expsim_step) still follow is_movie_mode(). */
static int film_movie_mode()
{
#ifdef CONFIG_50D
    return RECORDING ? 1 : 0;
#else
    return is_movie_mode();
#endif
}

static int shooting_screen()
{
    return (lv || !FOS_LV_ONLY) && display_idle() && !film_movie_mode();
}

/* Canon's screen is held while the HUD or the plate is up (hud_step), so
 * Canon can't draw over it: always on a DSLR. On the EOS M Canon's LiveView
 * graphics show around the HUD as they always did, its focus frame among
 * them, unless Advanced > Hide Canon's graphics is on: its exposure scale
 * kept coming through the HUD (#67). */
#define HUD_HOLDS (!FOS_LV_ONLY || canon_hidden)

/* Cameras with a dial on top and another on the back: on the film shelf the
 * top one changes shelves and the back one goes along the films (#17). The
 * others have one, which goes along the films. */
#if defined(CONFIG_50D) || defined(CONFIG_60D) || defined(CONFIG_70D) || defined(CONFIG_5D2) || defined(CONFIG_5D3) || defined(CONFIG_6D)
#define FOS_TWO_DIALS 1
#else
#define FOS_TWO_DIALS 0
#endif

#define DBG_STATE(what) dbg("%s: ml=%d lv=%d idle=%d movie=%d/%d mode=%d gui=%d", what, \
                            ml_started, lv, display_idle(), film_movie_mode(), is_movie_mode(), shooting_mode, CURRENT_GUI_MODE)

/* ---------------------------------------------------------------- log file */

static void update_log_path()
{
    snprintf(log_path, sizeof(log_path), "%s:/DCIM/%03d%s/ROLL_%03d.TXT",
             get_shooting_card()->drive_letter, roll_folder, get_dcim_dir_suffix(),
             roll_number);
}

static void log_append(const char *text)
{
    /* At start-up, filmroll_init runs before the settings are loaded (it logs
     * "roll 0 loaded 0"), so the path wasn't set, and frames shot after a
     * restart before any film OS page was opened had nowhere to go (#17). */
    if (!log_path[0] && roll_loaded)
        update_log_path();
    FILE *f = FIO_CreateFileOrAppend(log_path);
    if (!f)
    {
        NotifyBox(3000, "filmroll: can't write %s", log_path);
        return;
    }
    my_fprintf(f, "%s", text);
    FIO_CloseFile(f);
}

static void format_now(char *buf, int size)
{
    struct tm now;
    LoadCalendarFromRTC(&now);
    snprintf(buf, size, "%04d-%02d-%02d %02d:%02d:%02d",
             now.tm_year + 1900, now.tm_mon + 1, now.tm_mday,
             now.tm_hour, now.tm_min, now.tm_sec);
}

static void write_header(const char *note)
{
    char when[32];
    char header[320];
    format_now(when, sizeof(when));
    snprintf(header, sizeof(header),
             "# ML film mode roll log (filmroll module)%s\n"
             "roll = %03d\nfilm = %s\nexposures = %d\nloaded = %s\n\n",
             note, roll_number, fos_films[COERCE(roll_film, 0, fos_nfilms - 1)].key, roll_exposures, when);
    log_append(header);
}

/* the roll page wants the loading time and the last frames: after a power
 * cycle they only exist in the log, so read them back once */
static void read_back_log()
{
    recent_valid = 1;
    nrecent = 0;
    loaded_at[0] = 0;
    int size = 0;
    char *buf = (char *) read_entire_file(log_path, &size);
    if (!buf && log_path[1] == ':')
    {
        char alt[64];
        snprintf(alt, sizeof(alt), "%s", log_path);
        if (alt[0] == 'A') alt[0] = 'B';
        else if (alt[0] == 'B') alt[0] = 'A';
        if (alt[0] != log_path[0])
        {
            buf = (char *) read_entire_file(alt, &size);
            if (buf)
            {
                snprintf(log_path, sizeof(log_path), "%s", alt);
            }
        }
    }
    if (!buf)
        return;
    for (char *line = buf; line && *line; )
    {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (!strncmp(line, "loaded = ", 9))
            fos_copy(loaded_at, sizeof(loaded_at), line + 9, 16);
        else if (line[0] >= '0' && line[0] <= '9')
        {
            /* "12  IMG_0012.CR2  2026-08-08 09:15:15  f/2.8" */
            char *tok[5];
            int n = 0;
            for (char *p = line; *p && n < 5; )
            {
                while (*p == ' ') p++;
                if (!*p) break;
                tok[n++] = p;
                while (*p && *p != ' ') p++;
                if (*p) *p++ = 0;
            }
            if (n >= 4)
            {
                /* newest first, keep FOS_RECENT */
                for (int i = MIN(nrecent, FOS_RECENT - 1); i > 0; i--)
                    recent[i] = recent[i - 1];
                recent[0].no = atoi(tok[0]);
                fos_copy(recent[0].time, sizeof(recent[0].time), tok[3], 5);
                snprintf(recent[0].fstop, sizeof(recent[0].fstop), "%s",
                         n >= 5 && !strncmp(tok[4], "f/", 2) ? tok[4] + 2 : "?");
                nrecent = MIN(nrecent + 1, FOS_RECENT);
            }
        }
        line = next;
    }
    fio_free(buf);
}

/* ---------------------------------------------------------------- camera settings */

static int iso_to_raw(int iso)
{
    int raw = 72;                       /* ISO 100 */
    for (int i = 100; i < iso; i *= 2)
        raw += 8;                       /* one stop */
    return raw;
}

static void apply_film(int index)
{
    const struct fos_film *f = &fos_films[COERCE(index, 0, fos_nfilms - 1)];

#ifndef CONFIG_PROP_REQUEST_CHANGE
    /* Magic Lantern can't change Canon's settings on this camera (the 1300D: off in its features.h),
     * so the roll keeps the camera's ISO, white balance and picture style: the look comes when the
     * roll is developed. Asking anyway would only wait a second for an answer that never comes. */
    (void)f;
    return;
#endif

    int ps = f->picstyle;
    prop_request_change_wait(PROP_PICTURE_STYLE, &ps, 4, 1000);
    msleep(100);

    /* these change the current picture style, so it must be selected first */
    lens_set_contrast(f->contrast);
    msleep(50);
    lens_set_sharpness(f->sharpness);
    msleep(50);
    if (f->picstyle != PS_MONO)
    {
        lens_set_saturation(f->saturation);
        msleep(50);
        lens_set_color_tone(f->color_tone);
        msleep(50);
    }

    lens_set_kelvin(f->kelvin);
    lens_set_wbs_gm(f->wbs_gm);
    lens_set_wbs_ba(f->wbs_ba);
    lens_set_rawiso(iso_to_raw(f->iso));
}

/* Exposure simulation (Viewfinder > Exposure simulation, #66). On, LiveView
 * shows the exposure the frame will get: at a slow film's ISO (loading a roll
 * sets it) and with a manual lens stopped down, too dark to focus. Off, Canon
 * shows LiveView at a brightness you can focus by, whatever the exposure. It
 * is Canon's own setting (PROP_LIVE_VIEW_VIEWTYPE), which Magic Lantern's
 * ExpSim item sets; that menu is gone (see the top), so it is here. Until it
 * is set here Canon's is left as it is; once it is, it goes back in when it
 * changes, when LiveView starts and after a roll is loaded. The HUD's meter
 * is Canon's reading of the exposure (get_ae_value), not of the picture on
 * the screen; that Canon keeps metering with it off wants checking on a
 * camera (the log has the reading each time it is set). Magic Lantern can't
 * set it on the 600D, 1100D and 1300D (no CONFIG_EXPSIM): there the item isn't shown. */
static volatile int expsim_due = 0;     /* set it at the next chance */

static int expsim_get()
{
#ifdef CONFIG_EXPSIM
    return expsim_set >= 0 ? expsim_set : get_expsim() != 0;
#else
    return -1;
#endif
}

/* ---- flash
 * Canon's Flash firing, from its Flash control menu: whether a flash that is raised or on the hot
 * shoe fires. Magic Lantern reads it (strobo_firing: 0 it fires, 1 it doesn't, 2 the camera decides,
 * in its automatic modes) and sets it with set_flash_firing, as its own Flash / No flash and its
 * Lua API do. It is asked for only when the Flash item is turned in Settings, never by itself, and
 * Canon keeps it: M-Film has no copy. Whether a flash is raised or charged Magic Lantern doesn't
 * know, so the viewfinder says nothing of it. Not tried on a camera yet (the EOS M has no flash of
 * its own). No CONFIG_PROP_REQUEST_CHANGE (the 1300D): the item isn't shown. */
static volatile int flash_due = -1;     /* what to ask for at the next chance: 1 fires, 0 doesn't, -1 nothing */

static int flash_get()
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    return flash_due >= 0 ? flash_due : strobo_firing != 1;
#else
    return -1;
#endif
}

/* called from the main loop: between pictures, and not on a half-press, as the exposure simulation is */
static void flash_step()
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    int want = flash_due;
    if (want < 0 || get_halfshutter_pressed() || !job_state_ready_to_take_pic()) return;
    flash_due = -1;
    if ((strobo_firing != 1) == want) return;
    if (strobo_firing == 2)
    {
        dbg("flash: the camera decides in this mode, left as it is");
        return;
    }
    dbg("flash: firing %s asked, Canon's was %d", want ? "on" : "off", strobo_firing);
    set_flash_firing(want ? 0 : 1);
#endif
}

/* called from the main loop */
static void expsim_step()
{
#ifdef CONFIG_EXPSIM
    static int was_lv = 0, tries = 0, wait_until = 0;
    int now = get_ms_clock();
    if (lv && !was_lv)
    {
        expsim_due = 1;
        wait_until = now + 1000;        /* LiveView started: once it has settled */
    }
    was_lv = lv;
    if (!expsim_due) return;
    if (expsim_set < 0)
    {
        expsim_due = 0;
        return;
    }
    /* photo LiveView only (the 5D Mark II's movie display is its own), between pictures,
     * and not on a half-press: not while Canon focuses and meters (a roll just loaded,
     * the first thing done is often to half-press) */
    if (!lv || is_movie_mode() || get_halfshutter_pressed() || !job_state_ready_to_take_pic() || now - wait_until < 0)
        return;
    int want = expsim_set ? 1 : 0;
    if (get_expsim() != want && tries < 5)
    {
        tries++;
        set_expsim(want);
        dbg("expsim: %s, Canon's now %d (try %d), meter %d", want ? "on" : "off", get_expsim(), tries, get_ae_value());
        if (get_expsim() != want)
        {
            wait_until = get_ms_clock() + 1000;
            return;
        }
    }
    expsim_due = 0;
    tries = 0;
#endif
}

/* each frame is saved with a full-size RAW (RAW, or RAW+JPEG), so the
 * darkroom can develop it; a JPEG, mRAW or sRAW alone it can't */
#ifdef CONFIG_R
/* On riz's R, ML's pic_quality (PROP_PIC_QUALITY2) read 0x03030100, JPEG L, at every start while every frame came
 * out as a full RAW CR3 (eosr.3, 2026-11-28: 1X5A0736-0739, EXIF Quality RAW): so on the R the warnings go by
 * what reaches the card instead. A few seconds after a frame its file is looked for: a JPG without a CR3 is a
 * frame the darkroom can't develop. The property's value goes in the log with each check, to find the right one. */
static int raw_check_file = -1, raw_check_due = 0, raw_check_until = 0;

static void raw_check_later(int file_number)
{
    int now = get_ms_clock();
    raw_check_file = file_number;
    raw_check_due = now + 3000;
    raw_check_until = now + 20000;      /* a long burst can keep Canon writing */
}

static void raw_check_step()
{
    if (raw_check_file < 0 || get_ms_clock() - raw_check_due < 0) return;
    char cr3[96], jpg[96];
    snprintf(cr3, sizeof(cr3), "%s/%s%04d.CR3", get_dcim_dir(), get_file_prefix(), raw_check_file);
    snprintf(jpg, sizeof(jpg), "%s/%s%04d.JPG", get_dcim_dir(), get_file_prefix(), raw_check_file);
    int raw = is_file(cr3), jpeg = !raw && is_file(jpg);
    if (!raw && !jpeg && get_ms_clock() - raw_check_until < 0)
    {
        raw_check_due = get_ms_clock() + 1000;      /* not written yet */
        return;
    }
    dbg("capture: file %d %s (pic_quality %x)", raw_check_file, raw ? "CR3" : jpeg ? "JPG only" : "not found", pic_quality);
    if (jpeg)
    {
        beep();
        NotifyBox(5000, "Frame %d is JPEG only: set RAW", frames_shot);
    }
    raw_check_file = -1;
}
#endif

static int saves_raw()
{
#ifdef CONFIG_R
    return 1;                                                   /* checked on the card instead (raw_check_step) */
#else
    return (pic_quality & 0x60000) && !(pic_quality & 0xF);     /* raw bits, raw size 0 */
#endif
}

/* Film is shot blind: the darkroom develops the RAWs, and there is no
 * image review to peek at. ML doesn't change these Canon settings itself
 * (writing the picture quality property can upset Canon's firmware), so
 * it asks for them. RAW+JPEG is fine: the darkroom uses the RAW. */
static void film_capture_check()
{
    if (!roll_loaded) return;
    int raw = saves_raw();
    int review_off = image_review_time == 0;
    if (raw && review_off) return;
    dbg("capture: quality %x, review %d", pic_quality, image_review_time);
    NotifyBox(6000, "Film: in Canon's menu set %s%s%s", raw ? "" : "Image quality RAW",
              !raw && !review_off ? " and " : "", review_off ? "" : "Image review Off");
}

#ifdef FOS_LV_METER
/* ---------------------------------------------------------------- LiveView meter (EOS R, eosr.29)
 *
 * Centre-weighted average of LiveView's luma on a 40 x 27 grid (the middle third counts three times), against
 * mid grey (sRGB 118 = 18 %), in 1/8 EV, + = too bright, as AE_VALUE is on the other cameras. Only with exposure
 * simulation on (lv_luma_is_accurate): otherwise LiveView is Canon's auto brightness and says nothing. Once
 * every 200 ms at most; a grid of uncached reads costs about a millisecond. Clipped at +-5 EV. */
extern float logf(float);                   /* newlib's libm, linked into the module (powf is declared already) */
/* the latest reading, for the frame's log line; METER.TXT: a correction in 1/8 EV (+ reads brighter),
 * to set the needle against Canon's scale without a build (eosr.30) */
static int meter_now_ev8 = 0, meter_now_ok = 0, meter_now_t = 0, meter_ymin = 0, meter_ymax = 0;
static int meter_offset = 0x7fffffff;

static void meter_offset_read()
{
    meter_offset = 0;
    int size = 0;
    char *b = (char *) read_entire_file("ML/DARKROOM/METER.TXT", &size);
    if (!b) return;
    char t[16];
    int n = size < 15 ? size : 15;
    memcpy(t, b, n); t[n] = 0;
    fio_free(b);
    meter_offset = COERCE(atoi(t), -40, 40);
    dbg("meter: correction %+d/8 EV (METER.TXT)", meter_offset);
}

static int lv_meter_ev8(int *valid)
{
    static int last_t = 0, last_ev8 = 0, last_ok = 0, logged = 0;
    if (meter_offset == 0x7fffffff) meter_offset_read();
    int now = get_ms_clock();
    if (now - last_t < 200) { *valid = last_ok; return last_ev8; }
    last_t = now;
    last_ok = 0;
    if (!lv || !lv_luma_is_accurate()) { *valid = 0; return last_ev8 = 0; }
    struct vram_info *v = get_yuv422_vram();
    if (!v || !v->vram || v->width < 64 || v->height < 64) { *valid = 0; return last_ev8 = 0; }
    const uint16_t *vr = (const uint16_t *) v->vram;
    const int W = v->width, H = v->height, NX = 40, NY = 27;
    /* linear light (sRGB to linear, x 4096) summed with the weights */
    static uint16_t lin[256];
    if (!lin[255])
        for (int i = 0; i < 256; i++)
        {
            float c = i / 255.0f;
            float l = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
            lin[i] = (uint16_t) (l * 4096 + 0.5f);
        }
    int64_t sum = 0;
    int wsum = 0, ymin = 255, ymax = 0;
    for (int j = 0; j < NY; j++)
    {
        int y = (2 * j + 1) * H / (2 * NY);
        for (int i = 0; i < NX; i++)
        {
            int x = (2 * i + 1) * W / (2 * NX);
            int Y = (vr[x + y * W] >> 8) & 0xFF;
            int w = (i >= NX / 3 && i < 2 * NX / 3 && j >= NY / 3 && j < 2 * NY / 3) ? 3 : 1;
            sum += (int64_t) lin[Y] * w;
            wsum += w;
            if (Y < ymin) ymin = Y;
            if (Y > ymax) ymax = Y;
        }
    }
    float mean = (float) sum / (float) wsum;            /* 4096 = white */
    float grey = lin[118];
    float m = mean > 0.5f ? logf(mean / grey) * 1.4426950f : -6.0f;     /* log2: logf / ln 2 */
    /* LiveView is the picture as Canon renders it (picture style, its curve): a stop under reads 1.5 stops
     * darker, one over only 1.2 brighter and the next 0.55 (highlights roll off). Undone from eosr.30's
     * calibration (an even wall, Canon's scale at -2..+2 in stops, the pictures' own previews measured as
     * this does): metric -3.06 -1.52 0 +1.16 +1.71 for -2 -1 0 +1 +2 stops, 0 within 0.1 of Canon's 0. */
    static const float cm[5] = { -3.06f, -1.52f, 0.0f, 1.16f, 1.71f }, ce[5] = { -2, -1, 0, 1, 2 };
    float ev;
    if (m <= cm[0]) ev = ce[0] + (m - cm[0]) / 1.54f;
    else if (m >= cm[4]) ev = ce[4] + (m - cm[4]) / 0.55f;
    else
    {
        int k = 0;
        while (k < 3 && m > cm[k + 1]) k++;
        ev = ce[k] + (m - cm[k]) / (cm[k + 1] - cm[k]);
    }
    if (ev > 5) ev = 5;
    if (ev < -5) ev = -5;
    last_ev8 = COERCE((int) (ev * 8 + (ev >= 0 ? 0.5f : -0.5f)) + meter_offset, -40, 40);
    last_ok = 1;
    *valid = 1;
    meter_now_ev8 = last_ev8; meter_now_ok = 1; meter_now_t = now; meter_ymin = ymin; meter_ymax = ymax;
    /* the first few, then each frame's own (record_frame); every reading in the log was too many */
    if (logged < 5)
    {
        logged++;
        dbg("meter: %+d/8 EV (picture %+d/8; luma %d..%d, %dx%d), ap raw %d tv raw %d iso raw %d", last_ev8,
            (int) (m * 8), ymin, ymax, W, H,
            lens_info.raw_aperture, lens_info.raw_shutter, lens_info.raw_iso);
    }
    return last_ev8;
}
#endif

/* ---------------------------------------------------------------- aperture */

/* manual (adapted) lenses report no aperture; the user dials it in instead */
static int lens_is_manual()
{
    return !lens_info.raw_aperture;
}

/* index into fos_fstops for the aperture in use */
static int current_fstop()
{
    if (lens_is_manual())
        return COERCE(manual_fstop, lens_widest, fos_nfstops - 1);

#ifdef CONFIG_R
    /* from the raw APEX value: ML's f x10 is cut, not rounded (f/1.8 is 17 there), and 170 lies just
     * between 1.6 and 1.8, where the first won: every f/1.8 lens showed f/1.6 (eosr.28 probe) */
    int f100 = (int) (100.0f * powf(2.0f, (lens_info.raw_aperture - 8) / 16.0f) + 0.5f);
#else
    int f100 = lens_info.aperture * 10;         /* lens_info.aperture is f x10 */
#endif
    int best = 0;
    for (int i = 1; i < fos_nfstops; i++)
        if (ABS(fos_fstops[i] - f100) < ABS(fos_fstops[best] - f100))
            best = i;
    return best;
}

static void step_manual_fstop(int dir)
{
    manual_fstop = COERCE(current_fstop() + dir, lens_widest, fos_nfstops - 1);
}

/* ---------------------------------------------------------------- rolls */

/* start a roll: state and log now, camera settings once the film OS has
 * let go of the screen (apply_film blocks for a while) */
static void load_roll(int film, int exposures)
{
    roll_film = COERCE(film, 0, fos_nfilms - 1);
    roll_exposures = exposures;
    roll_folder = get_shooting_card()->folder_number;

    /* next roll number whose log doesn't exist yet, so a reset counter
     * (new settings file, card from another camera) never mixes two rolls */
    for (int tries = 0; tries < 999; tries++)
    {
        roll_number = roll_number % 999 + 1;
        update_log_path();
        if (!is_file(log_path))
        {
            if (log_path[1] == ':')
            {
                char alt[64];
                snprintf(alt, sizeof(alt), "%s", log_path);
                if (alt[0] == 'A') alt[0] = 'B';
                else if (alt[0] == 'B') alt[0] = 'A';
                if (is_file(alt))
                    continue;
            }
            break;
        }
    }
    frames_shot = 0;
    need_wind = 0;
    last_file_number = get_shooting_card()->file_number;
    roll_loaded = 1;
    update_log_path();
    write_header("");

    char when[32];
    format_now(when, sizeof(when));
    fos_copy(loaded_at, sizeof(loaded_at), when, 16);
    nrecent = 0;
    recent_valid = 1;

    hud_dirty = 1;
    dbg("roll %03d loaded: %s, %d exp", roll_number, fos_films[COERCE(roll_film, 0, fos_nfilms - 1)].key, roll_exposures);
    save_state("roll loaded");
}

/* The roll's state (loaded, frames, the last file number) is in the module's settings, which ML writes
 * at a clean power off. A crash or a battery pulled lost a rewind and brought the roll back loaded at 0,
 * logging its frames again (eosr.23, roll 018 three times): written at once now, as it changes. */
static void save_state(const char *why)
{
    module_save_configs();
    dbg("state: saved (%s)", why);
}

static void rewind_roll()
{
    if (!roll_loaded) return;
    char when[32], line[80];
    format_now(when, sizeof(when));
    snprintf(line, sizeof(line), "\n# rewound %s after %d of %d frames\n", when, frames_shot, roll_exposures);
    log_append(line);
    roll_loaded = 0;
    need_wind = 0;
    hud_dirty = 1;
    dbg("roll %03d rewound at %d/%d", roll_number, frames_shot, roll_exposures);
    save_state("rewound");
}

static void record_frame(int file_number)
{
    if (frames_shot >= roll_exposures)
    {
        beep();
        return;
    }

#ifdef FOS_LV_METER
    /* the meter as the frame was taken, beside it in the log: what the picture is checked against (eosr.30) */
    if (meter_now_ok && get_ms_clock() - meter_now_t < 3000)
        dbg("meter at frame %d (file %d): %+d/8 EV, %d ms before (luma %d..%d), ap raw %d tv raw %d iso raw %d",
            frames_shot + 1, file_number, meter_now_ev8, get_ms_clock() - meter_now_t, meter_ymin, meter_ymax,
            lens_info.raw_aperture, lens_info.raw_shutter, lens_info.raw_iso);
    else
        dbg("meter at frame %d (file %d): no reading (exposure simulation off?)", frames_shot + 1, file_number);
#endif
    frames_shot++;

    char when[32];
    char aperture[8];
    char line[112];
    format_now(when, sizeof(when));
    fos_format_fstop(aperture, sizeof(aperture), current_fstop());
    snprintf(line, sizeof(line), "%d  %s%04d." FOS_RAW_EXT "  %s  f/%s\n",
             frames_shot, get_file_prefix(), file_number, when, aperture);
    log_append(line);

    /* the warning at loading is easy to miss, and then a whole roll can't
     * be developed: say it with each frame */
#ifdef CONFIG_R
    raw_check_later(file_number);
#endif
    if (!saves_raw())
    {
        dbg("frame %d: quality %x, no RAW", frames_shot, pic_quality);
        beep();
        NotifyBox(5000, "Frame %d is a JPEG: the darkroom can't develop it. Set Image quality RAW", frames_shot);
    }

    for (int i = MIN(nrecent, FOS_RECENT - 1); i > 0; i--)
        recent[i] = recent[i - 1];
    recent[0].no = frames_shot;
    fos_copy(recent[0].time, sizeof(recent[0].time), when + 11, 5);
    snprintf(recent[0].fstop, sizeof(recent[0].fstop), "%s", aperture);
    nrecent = MIN(nrecent + 1, FOS_RECENT);

    leds_until = get_ms_clock() + 2500;
    hud_dirty = 1;

    if (frames_shot == roll_exposures)
    {
        need_wind = 0;
        beep_times(2);
        end_due = get_ms_clock() + 1500;        /* then ask: develop it now? */
        return;
    }

    if (wind_mode)
        need_wind = 1;
}

static int boot_file = -1;              /* Canon's file counter when M-Film started (filmroll_init) */

/* a file of this number (the RAW or a JPEG) on this card, in the current DCIM folder */
static int frame_on_card(int file_number)
{
    char p[96];
    snprintf(p, sizeof(p), "%s/%s%04d." FOS_RAW_EXT, get_dcim_dir(), get_file_prefix(), file_number);
    if (is_file(p)) return 1;
    snprintf(p, sizeof(p), "%s/%s%04d.JPG", get_dcim_dir(), get_file_prefix(), file_number);
    return is_file(p);
}

/* log every new file number since the last poll */
static void poll_frames()
{
    if (!roll_loaded)
        return;

    int now = get_shooting_card()->file_number;
    if (now == last_file_number)
        return;

    int prev = last_file_number;
    last_file_number = now;

    int count = now - prev;
    if (count < 0)
        count += 9999;                  /* IMG_9999 -> IMG_0001 */
    if (prev < 0 || count > 50)
        return;                         /* card swap or counter reset: just resync */

    /* Canon started a new folder; start a log there too so each folder
     * develops on its own (frame numbers keep counting). It does that when
     * the file number goes past 9999, so the files up to IMG_9999 of this
     * batch are still in the old folder, and go in its log (#17). */
    int folder = get_shooting_card()->folder_number;
    int first_new = folder == roll_folder ? count + 1   /* none */
                  : now < prev ? 9999 - prev + 1        /* the first after IMG_9999 */
                  : 1;

    last_shot_ms = get_ms_clock();
    /* Numbers up to boot_file were taken before this power-on, while M-Film wasn't watching. Canon's file
     * counter is the camera's, not the card's: shots on another card (eosr.36, 2026-12-21: four on the PNY
     * while this card was out) move it on too, and were booked to the loaded roll with nothing to develop.
     * So those are booked only if their file is on this card; a shot since power-on is booked as before (its
     * file may not be written yet when the counter moves). Within one folder; across a new one, as before. */
    int early = 0;
    if (boot_file >= 0 && prev >= 0 && folder == roll_folder)
    {
        early = boot_file - prev;
        if (early < 0) early += 9999;
        if (early > 50) early = 0;      /* boot_file is behind prev (every poll after the catch-up), or not read */
        if (early > count) early = count;
    }
    dbg("frames: file %d -> %d, logging %d%s", prev, now, count, early ? " (from before power-on: only those on this card)" : "");
    int skipped = 0;
    for (int i = 1; i <= count; i++)
    {
        if (i == first_new)
        {
            roll_folder = folder;
            update_log_path();
            write_header(" - continued from the previous DCIM folder");
        }
        const int n = (prev + i - 1) % 9999 + 1;
        if (i <= early && !frame_on_card(n))
        {
            skipped++;
            continue;
        }
        record_frame(n);
    }
    if (skipped)
        dbg("frames: %d of %d not on this card (shot on another card?): not booked to roll %d", skipped, count, roll_number);
}

/* ---------------------------------------------------------------- the film OS host */

static volatile int ui_running = 0;     /* the film OS owns the screen and the buttons */
static volatile int ui_abort = 0;
static volatile int canon_handover = 0; /* the film OS closed with Canon's screen still held, for the HUD or the plate (hud_step) */
/* the bitmap buffer on the screen as we last drew in it (vram_moved); 0 once
 * Canon has its screen back, when its own flips are none of ours */
static const uint8_t *vram_shown = 0;
static int ui_after = 0;                /* what to do once it has let go */
static const char *ui_left_for = 0;     /* why fos_port_abort had it leave, for the log; 0 if it left by itself */
static int ui_last_mode_poke = 0;
static int ui_last_palette = 0;

enum { AFTER_APPLY = 1, AFTER_CANON_MENU = 2 };

/* buttons, from the GUI task to the film OS task */
#define KEYQ 32
static volatile int keyq[KEYQ];
static volatile int keyq_in = 0, keyq_out = 0;

static void keyq_push(int k)
{
    int next = (keyq_in + 1) % KEYQ;
    if (next != keyq_out)
    {
        keyq[keyq_in] = k;
        keyq_in = next;
    }
}

/* Our palette is fos_pal (RGB); the bitmap overlay wants Y, Cb, Cr and
 * an opacity code, which we copy from Canon's own white. One entry is
 * remembered so we notice when other code puts Canon's palette back. */
#define PALETTE_PROBE 200
static uint32_t palette_probe = 0;

/* a photograph on the screen: its colours in 1..photo_n, at photo_k/256 */
static int photo_mode = 0, photo_n = 0, photo_k = 256;
static uint8_t photo_pal[FOS_PRINT_COLOURS][3];

#ifdef CONFIG_R
static uint32_t r_pal[256];             /* ARGB, read by ML's redraw task while it is set */

static void palette_ours()
{
    if (!DISPLAY_IS_ON) return;
    /* the same colours as the other cameras get, Screen colour settings included: made as
     * Y/Cb/Cr with white at 255, then back to RGB (fos_screen_rgb) */
    r_pal[0] = 0;                       /* transparent, as ML's COLOR_EMPTY */
    for (int i = 1; i < 255; i++)
    {
        uint32_t yuv;
        if (!photo_mode)
            yuv = fos_screen_yuv(i, 255, scr_std, scr_sat, scr_warm, scr_bright);
        else
        {
            const uint8_t *c = i <= photo_n ? photo_pal[i - 1] :
                               i >= FOS_FIXED_BASE && i < FOS_FIXED_BASE + FOS_FIXED_N ? fos_fixed_rgb[i - FOS_FIXED_BASE] : 0;
            uint32_t rgb = c ? (uint32_t) (c[0] * photo_k >> 8) << 16 | (uint32_t) (c[1] * photo_k >> 8) << 8 | (uint32_t) (c[2] * photo_k >> 8) : 0;
            yuv = fos_screen_yuv_rgb(rgb, 255, scr_std, scr_sat, scr_warm, scr_bright);
        }
        r_pal[i] = 0xFF000000 | fos_screen_rgb(yuv, 255);
    }
    r_pal[255] = 0xFF000000;
    palette_probe = r_pal[PALETTE_PROBE];
    bmp_set_palette_argb(r_pal);
}

static void palette_canon()
{
    bmp_set_palette_argb(0);            /* ML's own colours back (the HUD draws with them) */
}
#else
static void palette_ours()
{
    if (!DISPLAY_IS_ON) return;
    /* Canon's white tells the opacity and where white sits in luma
     * (its own conversion puts it at 235, not 255) */
    uint32_t white = LCD_Palette[3 * COLOR_WHITE + 2];
    uint32_t opaque = white & 0xFF000000;
    if ((opaque >> 24) < 2) opaque = 0x03000000;
    int white_y = (white >> 16) & 0xFF;
    if (white_y < 180) white_y = 235;
    for (int i = 1; i < 255; i++)
    {
        uint32_t entry;
        if (!photo_mode)
            entry = opaque | fos_screen_yuv(i, white_y, scr_std, scr_sat, scr_warm, scr_bright);
        else
        {
            const uint8_t *c = i <= photo_n ? photo_pal[i - 1] :
                               i >= FOS_FIXED_BASE && i < FOS_FIXED_BASE + FOS_FIXED_N ? fos_fixed_rgb[i - FOS_FIXED_BASE] : 0;
            uint32_t rgb = c ? (uint32_t) (c[0] * photo_k >> 8) << 16 | (uint32_t) (c[1] * photo_k >> 8) << 8 | (uint32_t) (c[2] * photo_k >> 8) : 0;
            entry = opaque | fos_screen_yuv_rgb(rgb, white_y, scr_std, scr_sat, scr_warm, scr_bright);
        }
        if (i == PALETTE_PROBE) palette_probe = entry;
        EngDrvOut(LCD_Palette[3 * i], entry);
        EngDrvOut(LCD_Palette[3 * i + 0x300], entry);
    }
}

static void palette_canon()
{
    for (int i = 1; i < 255; i++)
    {
        EngDrvOut(LCD_Palette[3 * i], LCD_Palette[3 * i + 2]);
        EngDrvOut(LCD_Palette[3 * i + 0x300], LCD_Palette[3 * i + 2]);
    }
}
#endif

/* Canon letting go of the hold on its screen (WINSYS_BMP_DIRTY_BIT_NEG):
 * taken again, so it doesn't draw over ours (#64). Unless it keeps
 * happening: on the 100D (#73) 0.1.6 took it again and again, Canon kept
 * flipping its buffers in answer, and the film OS did nothing but redraw,
 * with Canon still getting the buttons. After a few times in a row the hold
 * is left alone until the camera is restarted, and the camera works as it
 * did on 0.1.5, where the hold was taken once. 1 if it was taken again. */
static int hold_given_up = 0;

static int hold_again(const char *who)
{
    static int times = 0, lost = 0, since = 0;
    if (hold_given_up) return 0;
    int now = get_ms_clock();
    if (!since || now - since > 3000) { since = now ? now : 1; lost = 0; }
    if (++lost > 4)
    {
        hold_given_up = 1;
        dbg("%s: Canon took its screen back %d times in 3 s: this camera doesn't keep the hold, "
            "not taking it again until a restart (#73)", who, lost);
        return 0;
    }
    canon_gui_disable_front_buffer();
    if (times++ % 50 == 0) dbg("%s: Canon took its screen back, held again (seen %d time%s so far)", who, times, times == 1 ? "" : "s");
    return 1;
}

/* Take the display from Canon's GUI the same way the ML menu does:
 * switch Canon to the ML menu GUI mode (LiveView stops drawing its
 * overlays and stops handling keys), wait for it to land, stop Canon from
 * flipping its own bitmap buffer, then turn the bitmap layer back on for
 * us. In that order: ML's menu does the same (piggyback_canon_menu), and
 * 0.1.6, which held the buffer from before the switch so Canon's own menu
 * wouldn't show for a moment outside LiveView (#19), left the 100D with the
 * hold never sticking and the buttons going to Canon (#73). The wait ends
 * as soon as Canon reports the mode, rather than after a fixed 200 ms, so
 * Canon's menu shows for less of a moment than on 0.1.5. On a DSLR shot
 * through its viewfinder the display may be off, and may come on only after
 * Canon reports the mode; the film OS leaves when it finds it off
 * (fos_port_abort). So where it is still off after that wait, it is waited
 * for too, as ML does after asking for Canon's menu (enter_menu_mode): before
 * the hold, so Canon has put its own screen up, and for 1 s at most. */
static void film_ui_open()
{
    NotifyBoxHide();
    if (lv) bmp_off();
    int on_before = DISPLAY_IS_ON, waited = 0;
    SetGUIRequestMode(GUIMODE_ML_MENU);
    int t0 = get_ms_clock(), landed = 0;
    for (int i = 0; i < 30; i++)
    {
        msleep(10);
        if (CURRENT_GUI_MODE == GUIMODE_ML_MENU) { landed = 1; break; }
    }
    msleep(landed ? 50 : 0);                    /* and a moment for its screen to settle */
    if (!DISPLAY_IS_ON)
    {
        int t1 = get_ms_clock();                /* by the clock: a sleep may take longer than asked */
        while (!DISPLAY_IS_ON && get_ms_clock() - t1 < 1000 &&
               !ui_abort && !ml_shutdown_requested && !get_halfshutter_pressed())
            msleep(10);
        waited = get_ms_clock() - t1;
        msleep(DISPLAY_IS_ON ? 50 : 0);
    }
    int on = DISPLAY_IS_ON;
    canon_gui_disable_front_buffer();
    CancelDateTimer();
    clrscr();
    bmp_on();
    ui_last_mode_poke = get_ms_clock();
    dbg("film os: open; Canon GUI mode %d (asked %d) after %d ms, hold %s; display %s before, %s at the hold (waited %d ms)",
        CURRENT_GUI_MODE, GUIMODE_ML_MENU, ui_last_mode_poke - t0, hold_given_up ? "given up" : "taken",
        on_before ? "on" : "off", on ? "on" : "off", waited);
}

static void film_ui_close()
{
    /* a page left at once (the shutter button, a Canon dialog) is still on
     * the screen: off it before Canon's palette comes back, or it shows in
     * Canon's colours while the GUI mode changes (#19). In LiveView bmp_off
     * hides it. */
    if (!lv) clrscr();
    palette_canon();
    if (lv) bmp_off();
    SetGUIRequestMode(0);
    msleep(100);
    /* back to the HUD or the plate: Canon's screen stays held, so it doesn't
     * show between ours (#19, #64). hud_step gives it back if ours doesn't
     * come; Canon's menu (AFTER_CANON_MENU) gets it now. */
    canon_handover = 0;
    if (HUD_HOLDS && hud_enabled && roll_loaded && DISPLAY_IS_ON && !film_movie_mode() && !(ui_after & AFTER_CANON_MENU))
    {
        canon_gui_disable_front_buffer();
        clrscr();
        canon_handover = 1;
        if (lv) bmp_on();
        return;
    }
    vram_shown = 0;
    canon_gui_enable_front_buffer(0);
    clrscr();
    redraw();
    if (lv) bmp_on();
}

static void screen_dim(int on);
#ifdef CONFIG_R
static void screen_pace_open();
static void screen_pace_close();
#endif

/* frame times are kept while the film OS runs and logged when it closes:
 * writing the card in the middle of an animation would stall it */
static struct fos_stat stat_all;

static void ui_task(int open)
{
    keyq_in = keyq_out = 0;
    ui_abort = 0;
    ui_after = 0;
    ui_left_for = 0;
    film_ui_open();
    DBG_STATE("film os: open");
    memset(&stat_all, 0, sizeof(stat_all));

    int t0 = get_ms_clock();
#ifdef CONFIG_R
    screen_pace_open();
#endif
    fos_ui_run(open);
    int ran = get_ms_clock() - t0, on = DISPLAY_IS_ON, gui = CURRENT_GUI_MODE;
#ifdef CONFIG_R
    screen_pace_close();        /* lets go of the screen first; logs this session's screen numbers */
#endif
    const char *why = ui_left_for ? ui_left_for : "by itself";

    film_ui_close();
    ui_running = 0;
    hud_dirty = 1;
    dbg("film os: left after %d ms: %s; display %s, Canon GUI mode %d", ran, why, on ? "on" : "off", gui);
    DBG_STATE("film os: closed");
    if (stat_all.frames)
    {
        struct fos_stat *s = &stat_all;
        /* the labels painted in the frames are their time too: a frame that read the card for one
         * is the one that stutters, so it is in the total, the rate and the worst. coarse: the
         * frames whose canisters were drawn coarse (the line fits dbg's 192 with five-figure counts) */
        int n = s->frames, total = s->draw_ms + s->paint_ms + s->present_ms + s->rest_ms;
        dbg("film os: %d frames in %d ms = %d/s; per frame %d ms draw (%d canisters) + %d label paint + %d present + %d rest, worst %d, open %d ms, quality %d, %d coarse",
            n, total, total ? n * 1000 / total : 0, s->draw_ms / n, s->cans_ms / n, s->paint_ms / n, s->present_ms / n,
            s->rest_ms / n, s->worst_ms, s->open_ms, fos_can_quality, s->coarse);
    }
    /* every label painted, the ones painted while the shelf rested too: what one costs on this camera */
    if (stat_all.labels)
        dbg("film os: %d labels painted in %d ms (%d ms of it in the frames)",
            stat_all.labels, stat_all.labels_ms, stat_all.paint_ms);

    if (ui_after & AFTER_APPLY)
    {
        apply_film(roll_film);
        expsim_due = 1;
        beep();
        film_capture_check();
    }
    if (dev_busy)
    {
        /* left in the middle of developing */
        dev_busy = 0;
        powersave_permit();
    }
    screen_dim(0);
    if (ui_after & AFTER_CANON_MENU)
        fake_simple_button(BGMT_MENU);
}

static void open_ui(int screen)
{
    if (ui_running)
        return;
    if (!fos_fonts_ready())
    {
        NotifyBox(5000, "Film OS: ML/DATA/" FOS_FONT_FILE " is missing");
        return;
    }
    ui_running = 1;
    /* the same priority as ML's own menu redraw: Canon's tasks still come
     * first, and the film OS rests between frames */
    task_create("film_os", 0x1a, 0x4000, ui_task, (void *) screen);
}

/* ---- what the film OS asks of the camera (see fos.h) */

int fos_port_ms()
{
    return get_ms_clock();
}

int fos_port_us()
{
    return get_us_clock();
}

static void ui_overdrawn_check(int at_once);

#ifdef CONFIG_R
/* ---- whole frames to the screen (eosr.23). ML's redraw_task (0x1e) converts the indexed layer to the RGBA screen
 * below this task's priority (0x1a): a fade or the shutter wrote the next frame while a conversion was half done,
 * so frames reached the screen torn, and most never reached it ('glitchy and jerky', riz). Now each frame waits
 * for the one before it to be on screen, is written while conversions are held, and is pushed once when the UI
 * loop rests (fos_port_sleep). bmp.c r_frame_begin/r_frame_end. ML/DARKROOM/NOPACE.TXT: off. */
extern int r_frame_begin(int max_wait_ms);
extern void r_frame_end(void);
extern uint32_t r_refresh_count, r_refresh_us_sum, r_conv_us_sum, r_ximr_us_sum, r_refresh_words_sum;
extern int r_store_pairs;
#define NOPACE_FILE "ML/DARKROOM/NOPACE.TXT"
#define PACE_WAIT_MAX 150
static int pace_on = 1;
static int frame_open, frame_rows;
static int sess_pairs;                  /* this session's stores (r_store_pairs), for the log */

struct screen_snap { uint32_t passes, us, conv, ximr, words; };
static void screen_snap(struct screen_snap *s)
{
    s->passes = r_refresh_count; s->us = r_refresh_us_sum; s->conv = r_conv_us_sum;
    s->ximr = r_ximr_us_sum; s->words = r_refresh_words_sum;
}

/* a run of whole-screen frames (a fade, the shutter, a full redraw) and what the screen made of it; kept in memory
 * and logged when the film OS closes (a log line in the middle of an animation would stall it) */
#define RUNS 12
static struct { int frames, ms, waited, gave_up; struct screen_snap d; } runs[RUNS];
static int n_runs, runs_dropped;
static int run_frames, run_t0, run_last, run_waited, run_gave_up;
static struct screen_snap run_s0;

static struct { int frames, waits, wait_ms, wait_max, gave_up; struct screen_snap s0; } sess;

static void run_close()
{
    if (!run_frames) return;
    if (run_frames >= 2 && n_runs < RUNS)
    {
        struct screen_snap s;
        screen_snap(&s);
        runs[n_runs].frames = run_frames;
        runs[n_runs].ms = get_ms_clock() - run_t0;
        runs[n_runs].waited = run_waited;
        runs[n_runs].gave_up = run_gave_up;
        runs[n_runs].d.passes = s.passes - run_s0.passes;
        runs[n_runs].d.us = s.us - run_s0.us;
        runs[n_runs].d.conv = s.conv - run_s0.conv;
        runs[n_runs].d.ximr = s.ximr - run_s0.ximr;
        runs[n_runs].d.words = s.words - run_s0.words;
        n_runs++;
    }
    else if (run_frames >= 2) runs_dropped++;
    run_frames = 0;
}

static void frame_begin()
{
    int w = r_frame_begin(PACE_WAIT_MAX);
    frame_open = 1;
    frame_rows = 0;
    if (w < 0) { sess.gave_up++; run_gave_up++; w = PACE_WAIT_MAX; }
    else if (w > 0) sess.waits++;
    sess.wait_ms += w;
    if (w > sess.wait_max) sess.wait_max = w;
    run_waited += w;
}

static void frame_end()
{
    if (!frame_open) return;
    frame_open = 0;
    int full = frame_rows >= FOS_H, now = get_ms_clock();
    /* before the push: the run's own conversions are all done (frame_begin waited). Whole-screen frames far apart
     * (two redraws, not an animation) are runs of their own. */
    if (!full || (run_frames && now - run_last > 200)) run_close();
    r_frame_end();
    sess.frames++;
    if (full)
    {
        if (!run_frames)
        {
            run_t0 = now;
            run_waited = run_gave_up = 0;
            screen_snap(&run_s0);
        }
        run_frames++;
        run_last = now;
    }
}

static void screen_pace_open()
{
    static int session = 0;
    memset(&sess, 0, sizeof(sess));
    n_runs = runs_dropped = run_frames = 0;
    frame_open = 0;
    r_store_pairs = sess_pairs = pace_on && (session++ & 1);     /* A/B: every other film OS session */
    screen_snap(&sess.s0);
}

/* after the film OS has closed: the screen numbers of this session, then each whole-screen run */
static void screen_pace_close()
{
    frame_end();
    run_close();
    r_store_pairs = 0;
    struct screen_snap s;
    screen_snap(&s);
    int p = s.passes - sess.s0.passes;
    dbg("screen: %s, stores %s; %d frames pushed, %d passes, %d ms a pass (convert %d, Ximr %d), %d KB changed a pass",
        pace_on ? "whole frames" : "frames as drawn (" NOPACE_FILE ")", sess_pairs ? "paired" : "single",
        sess.frames, p, p ? (int) (s.us - sess.s0.us) / p / 1000 : 0, p ? (int) (s.conv - sess.s0.conv) / p / 1000 : 0,
        p ? (int) (s.ximr - sess.s0.ximr) / p / 1000 : 0, p ? (int) (s.words - sess.s0.words) / p * 4 / 1024 : 0);
    dbg("screen: frames waited for the screen %d times, %d ms in all, longest %d ms, gave up %d times",
        sess.waits, sess.wait_ms, sess.wait_max, sess.gave_up);
    for (int i = 0; i < n_runs; i++)
    {
        int q = runs[i].d.passes;
        dbg("screen: run %d: %d whole-screen frames in %d ms, %d passes = %d/s; a pass %d ms (convert %d, Ximr %d), waited %d ms%s",
            i + 1, runs[i].frames, runs[i].ms, q, runs[i].ms ? q * 1000 / runs[i].ms : 0,
            q ? (int) runs[i].d.us / q / 1000 : 0, q ? (int) runs[i].d.conv / q / 1000 : 0,
            q ? (int) runs[i].d.ximr / q / 1000 : 0, runs[i].waited, runs[i].gave_up ? ", gave up" : "");
    }
    if (runs_dropped) dbg("screen: %d more runs not kept", runs_dropped);
}
#endif

/* A frame that is late already is not held back by a rest every time. The film OS asks for the least
 * there is then (1 ms), and the least msleep has is one of the camera's 10 ms ticks: on a moving shelf
 * that was 11 ms of every 74 (an EOS M's log: 48 drawing, 12 on the screen, 11 resting, 13 frames a
 * second). The tasks below ours wait for us to rest, so they still get their tick every REST_EVERY
 * ms; the ones above take the processor when they want it, rest or no rest. While a roll develops
 * every rest is kept: that goes on for minutes, and nothing is on the screen to stutter. */
#define REST_EVERY 200
static int rest_due(int ms, int now)
{
    static int rested_at = 0;
    if (ms <= 1 && !dev_busy && now - rested_at < REST_EVERY) return 0;
    rested_at = now;
    return 1;
}

void fos_port_sleep(int ms)
{
#ifdef CONFIG_R
    frame_end();
#endif
    if (rest_due(ms, get_ms_clock())) msleep(ms);
    int now = get_ms_clock();

    /* the Canon dialog under us times out unless poked (CONFIG_MENU_TIMEOUT_FIX) */
    if (lv && now - ui_last_mode_poke > 2000)
    {
        SetGUIRequestMode(GUIMODE_ML_MENU);
        ui_last_mode_poke = now;
    }
    /* other code (ML's powersave, clear overlays) may put Canon's palette
     * back: check one entry every frame, rewrite all of them now and then */
    static int last_wake = 0;
    if (dev_busy && now - last_wake > 5000)
    {
        idle_wakeup_reset_counters(-10);
        last_wake = now;
    }
#ifndef CONFIG_R
    uint32_t probe = shamem_read(LCD_Palette[3 * PALETTE_PROBE]);
    if ((probe && probe != palette_probe) || now - ui_last_palette > 1000)
    {
        palette_ours();
        ui_last_palette = now;
    }
#endif
    /* Canon can let go of the hold on its screen by itself (a dialog of its
     * own changing under us): take it again, and look for what it drew now;
     * not on a camera that never keeps it (#73, hold_again) */
    int let_go = !canon_gui_front_buffer_disabled() && hold_again("film os");
    ui_overdrawn_check(let_go);
#ifdef CONFIG_R
    frame_end();                /* rows put back over what Canon drew: on screen now, not after the next frame */
#endif
}

int fos_port_key()
{
    if (keyq_out == keyq_in)
        return FK_NONE;
    int k = keyq[keyq_out];
    keyq_out = (keyq_out + 1) % KEYQ;
    return k;
}

int fos_port_abort()
{
    ui_left_for = ui_abort ? "shutter or REC button" : ml_shutdown_requested ? "power off" :
                  get_halfshutter_pressed() ? "half-press" : !DISPLAY_IS_ON ? "display off" : 0;
    if (ui_left_for)
        return 1;
    /* a Canon dialog took over (low battery, card door...): give the mode
     * request time to land, then let go if Canon keeps something else up */
    static int mismatch_since = 0;
    int now = get_ms_clock();
    if (CURRENT_GUI_MODE == GUIMODE_ML_MENU)
        mismatch_since = 0;
    else if (!mismatch_since)
        mismatch_since = now;
    else if (now - mismatch_since > 1500)
    {
        dbg("film os: Canon GUI mode %d, leaving", CURRENT_GUI_MODE);
        mismatch_since = 0;
        ui_left_for = "Canon's GUI mode";
        return 1;
    }
    return 0;
}

/* Canon drawing over our screen. On some DSLRs Canon keeps drawing its own
 * screen straight onto the one we show, with its buffer held or not: over
 * the top plate on the 50D, 500D, 550D, 600D and 6D (#43 #44 #64 #17), over
 * the film OS on the 60D (its exposure scale, #25 #49), the 550D (its
 * battery icon, #50) and the 600D (#64). Each row we put on the screen
 * leaves a sum of what it holds (the film OS's rows as they're presented,
 * the plate's as they're copied: the two never show at once, so they share
 * it). Every 50 ms half the rows are read back; once a row no longer
 * matches, all of them are, and the rows Canon drew on are put back at
 * once, from what we drew (the film OS's canvas, the plate's rows). If it
 * never matches for 2 s (Canon drawing all the time, or a camera that
 * doesn't read back what we wrote), the check rests for 5 s, then 10, up to
 * a minute, so it can't keep painting without end. The log counts how many
 * times it found Canon's drawing and says on which rows, every 50th time. */
static uint16_t shown_sum[FOS_H];        /* 16 bits a row: 1 KB less at boot, and a 1 in 65,536 miss */

static uint16_t row_sum(const uint8_t *row)
{
    const uint32_t *w = (const uint32_t *) row, *end = w + FOS_W / 4;
    uint32_t a = 0, b = 0;
    /* every other 4 pixels, four of them a turn: the same sum as one a turn, and a third fewer
     * instructions (the loop's own count and branch were as much as its work), on every row put on
     * the screen and on half the rows every 50 ms */
    for (; w + 8 <= end; w += 8)
    {
        a += w[0]; b += a;
        a += w[2]; b += a;
        a += w[4]; b += a;
        a += w[6]; b += a;
    }
    for (; w < end; w += 2) { a += w[0]; b += a; }
    uint32_t h = a ^ (b << 1);
    return (uint16_t) (h ^ (h >> 16));
}

struct overdraw_check { const char *what; int half, in_a_row, rest, resting_until, times; };

/* 1 if the buffer on the screen isn't the one we last drew in: Canon put
 * its other one in front (its screen, not ours, until we draw it there).
 * Logged, so a tester's log tells that apart from Canon drawing over ours;
 * not after Canon had its screen back (vram_shown 0), when flipping its
 * buffers is its own business. */
static int vram_moved(const uint8_t *vram)
{
    static int times = 0;
    if (vram == vram_shown) return 0;
    if (vram_shown && times++ % 50 == 0)
        dbg("screen: Canon put its other buffer on the screen, %x -> %x (seen %d time%s so far)",
            (uint32_t) (uintptr_t) vram_shown, (uint32_t) (uintptr_t) vram, times, times == 1 ? "" : "s");
    vram_shown = vram;
    return 1;
}

/* how many rows of vram Canon has drawn over since their sums were taken:
 * the first and the last in *y0, *y1, each marked in stale (a bit a row)
 * if it is given */
static int overdrawn(struct overdraw_check *o, const uint8_t *vram, uint8_t *stale, int *y0, int *y1)
{
    int now = get_ms_clock();
    if (o->resting_until && now - o->resting_until < 0) return 0;
    o->resting_until = 0;
    o->half ^= 1;
    int y = o->half;
    for (; y < FOS_H; y += 2)
        if (row_sum(vram + y * BMPPITCH) != shown_sum[y])
            break;
    int n = 0;
    if (y < FOS_H)
        for (y = 0; y < FOS_H; y++)
            if (row_sum(vram + y * BMPPITCH) != shown_sum[y])
            {
                if (!n++) *y0 = y;
                *y1 = y;
                if (stale) stale[y >> 3] |= 1 << (y & 7);
            }
    if (!n)
    {
        o->in_a_row = 0;
        o->rest = 0;
        return 0;
    }
    if (++o->in_a_row > 40)
    {
        o->in_a_row = 0;
        o->rest = o->rest ? MIN(o->rest * 2, 60000) : 5000;
        o->resting_until = (now + o->rest) ? now + o->rest : 1;
        dbg("%s: drawn over for 2 s on end (rows %d-%d), not checking for %d s", o->what, *y0, *y1, o->rest / 1000);
        return 0;
    }
    if (o->times++ % 50 == 0)
        dbg("%s: Canon drew over rows %d-%d (%d of them), put back; seen %d time%s so far, logged every 50th",
            o->what, *y0, *y1, n, o->times, o->times == 1 ? "" : "s");
    return n;
}

static void ui_overdrawn_check(int at_once)
{
    static struct overdraw_check check = { .what = "film os" };
    static int last = 0;
    int now = get_ms_clock();
    if (now - last < 50 && !at_once) return;
    last = now;
    uint8_t *vram = FOS_VRAM();
    if (!vram || !DISPLAY_IS_ON) return;
    int y0 = 0, y1 = 0;
    if (vram_moved(vram))
    {
        /* all of ours into the buffer now in front; not again within 300 ms,
         * so a camera flipping its buffers every frame (the 100D on 0.1.6,
         * #73) leaves the film OS time for its buttons */
        static int moved_at = 0;
        if (now - moved_at > 300)
        {
            moved_at = now ? now : 1;
            fos_ui_overdrawn(0, FOS_H);
        }
    }
    else if (overdrawn(&check, vram, 0, &y0, &y1))
        fos_ui_overdrawn(y0, y1 + 1);
}

void fos_port_present(const uint8_t *rows, int pitch, int y0, int y1)
{
    uint8_t *vram = FOS_VRAM();
    if (!vram || !DISPLAY_IS_ON)
        return;
    y0 = COERCE(y0, 0, FOS_H);
    y1 = COERCE(y1, y0, FOS_H);
#ifdef CONFIG_R
    if (pace_on && ui_running && !frame_open) frame_begin();
#endif
    for (int y = y0; y < y1; y++)
    {
        memcpy(vram + y * BMPPITCH, rows + (y - y0) * pitch, FOS_W);
        shown_sum[y] = row_sum(vram + y * BMPPITCH);
    }
#ifdef CONFIG_R
    if (frame_open)
    {
        frame_rows += y1 - y0;
        return;                 /* pushed whole at the frame's end (fos_port_sleep) */
    }
#endif
    FOS_PUSH();
}

void fos_port_palette()
{
    /* once: Canon's own entries, to check the colour conversion against */
    static int logged = 0;
#ifdef CONFIG_R
    logged = 1;                         /* no palette registers to log */
#endif
    if (!logged && debug_log)
    {
        logged = 1;
#ifndef CONFIG_R
        dbg("canon palette 1-7: %08x %08x %08x %08x %08x %08x %08x",
            LCD_Palette[3 * 1 + 2], LCD_Palette[3 * 2 + 2], LCD_Palette[3 * 3 + 2], LCD_Palette[3 * 4 + 2],
            LCD_Palette[3 * 5 + 2], LCD_Palette[3 * 6 + 2], LCD_Palette[3 * 7 + 2]);
        dbg("canon palette 8-15: %08x %08x %08x %08x %08x %08x %08x %08x",
            LCD_Palette[3 * 8 + 2], LCD_Palette[3 * 9 + 2], LCD_Palette[3 * 10 + 2], LCD_Palette[3 * 11 + 2],
            LCD_Palette[3 * 12 + 2], LCD_Palette[3 * 13 + 2], LCD_Palette[3 * 14 + 2], LCD_Palette[3 * 15 + 2]);
#endif
    }
    photo_mode = 0;
    palette_ours();
    ui_last_palette = get_ms_clock();
}

void fos_port_photo(const uint8_t (*pal)[3], int n, int k)
{
    photo_n = COERCE(n, 0, FOS_PRINT_COLOURS);
    memcpy(photo_pal, pal, photo_n * 3);
    photo_k = COERCE(k, 0, 256);
    photo_mode = 1;
    palette_ours();
    ui_last_palette = get_ms_clock();
}

void fos_port_log(const char *msg)
{
    dbg("%s", msg);
}

int fos_port_dev_cap()
{
    return 0;
}

/* ---- the card */

const char *fos_port_card()
{
    static char root[8];
    snprintf(root, sizeof(root), "%s:/", get_shooting_card()->drive_letter);
    return root;
}

/* how long the card takes, so a log tells the card's part of a develop from the CPU's: the reads, the
 * seeks and the writes since the last line, said when a file closes once the reads have come to a
 * megabyte (a RAW file) or the writes to a quarter of one (a print's JPEG).  The read's time is in
 * two parts, the card's own and the copy out of the buffer Canon's DMA fills. */
static int read_bytes, read_calls, seek_calls, write_bytes, write_calls;
static uint64_t read_us, copy_us, seek_us, write_us;

void *fos_port_open(const char *path, int write)
{
    /* the path names its card; fos_lab looks on the other one itself */
    if (!path || !*path) return 0;
    return write ? FIO_CreateFile(path) : FIO_OpenFile(path, O_RDONLY | O_SYNC);
}

/* Canon reads files by DMA: into memory the CPU caches, it goes through
 * an uncached buffer. Taken at start (card_buffer), while there is memory
 * for it: on a 5D Mark II, asked for only when the darkroom first read a
 * roll's log, it wasn't there, and every read came back empty (#10). */
#ifdef FEATURE_FILMOS_CORE
#define BOUNCE (256 * 1024)     /* a RAW chunk (192 KB, fos_dev.c) in one read; a quarter of it if there is no room */
#else
#define BOUNCE (128 * 1024)    /* a CR3 read (fos_crx.c, 64 KB) and its row tables in one go (eosr) */
#endif
static uint8_t *bounce = 0;
static int bounce_size = 0;

static int card_buffer()
{
    for (int size = BOUNCE; !bounce && size >= 4096; size /= 2)
    {
        bounce = fio_malloc(size);
        if (bounce) bounce_size = size;
        else dbg("read: no %d-byte buffer for card reads", size);
    }
    return bounce != 0;
}

static int card_read(void *f, void *buf, int size);

int fos_port_read(void *f, void *buf, int size)
{
    int got = card_read(f, buf, size);
    if (got > 0) read_bytes += got;
    read_calls++;
    return got;
}

static int card_read(void *f, void *buf, int size)
{
    if (buf != CACHEABLE(buf))
    {
        uint64_t t0 = get_us_clock();
        int got = FIO_ReadFile(f, buf, size);
        read_us += get_us_clock() - t0;
        return got;
    }
    if (!card_buffer()) return -1;
    int done = 0;
    while (done < size)
    {
        int n = MIN(size - done, bounce_size);
        uint64_t t0 = get_us_clock();
        int got = FIO_ReadFile(f, UNCACHEABLE(bounce), n);
        uint64_t t1 = get_us_clock();
        read_us += t1 - t0;
        if (got <= 0) break;
        /* in words whatever buf's alignment: memcpy would read the uncached buffer a byte at a time */
        fos_wcopy((uint8_t *) buf + done, UNCACHEABLE(bounce), got);
        copy_us += get_us_clock() - t1;
        done += got;
        if (got < n) break;
    }
    return done;
}

int fos_port_write(void *f, const void *buf, int size)
{
    uint64_t t0 = get_us_clock();
    int put = FIO_WriteFile(f, buf, size);
    write_us += get_us_clock() - t0;
    if (put > 0) write_bytes += put;
    write_calls++;
    return put;
}

int fos_port_seek(void *f, int offset)
{
    uint64_t t0 = get_us_clock();
    int at = FIO_SeekSkipFile(f, offset, SEEK_SET);
    seek_us += get_us_clock() - t0;
    seek_calls++;
    return at == offset ? 0 : -1;
}

void fos_port_close(void *f)
{
    if (f) FIO_CloseFile(f);
    if (read_bytes >= 1024 * 1024)
    {
        int ms = (int) (read_us / 1000), all = (int) ((read_us + copy_us + seek_us) / 1000);
        dbg("card: %d KB read in %d ms: card %d ms in %d reads (%d KB/s), copy %d ms, %d seeks %d ms",
            read_bytes / 1024, all, ms, read_calls, ms > 0 ? (int) ((int64_t) read_bytes / ms * 1000 / 1024) : 0,
            (int) (copy_us / 1000), seek_calls, (int) (seek_us / 1000));
        read_bytes = read_calls = seek_calls = 0;
        read_us = copy_us = seek_us = 0;
    }
    if (write_bytes >= 256 * 1024)
    {
        int ms = (int) (write_us / 1000);
        dbg("card: %d KB written in %d ms, %d writes (%d KB/s)", write_bytes / 1024, ms, write_calls,
            ms > 0 ? (int) ((int64_t) write_bytes / ms * 1000 / 1024) : 0);
        write_bytes = write_calls = 0;
        write_us = 0;
    }
}

/* A drive this camera has no card slot for (the R has the one SD, B:): not asked. Each failed FindFirst kept one of
 * Canon's 10 listing slots until power-off (fio-ml.c: ML now empties those), A: included. */
static int no_such_drive(const char *path)
{
#ifdef CONFIG_DUAL_SLOT
    return 0;
#else
    return path && path[1] == ':' && path[0] != get_shooting_card()->drive_letter[0];
#endif
}

static int list_calls, list_fails;

/* Canon's table of open listings (fio-ml.c, EOS R): failed listings used to keep a slot each until power-off, and
 * ten of them broke every listing after (eosr.10 .. eosr.21). Logged where listings go wrong and when the darkroom
 * starts, so a log shows whether it still fills up. */
static void findfile_log(const char *when)
{
#ifdef CONFIG_R
    int dead = 0, live = 0, emptied = 0;
    if (fio_findfile_stats(&dead, &live, &emptied) < 0)
        dbg("fio: %s: no listing table check on this firmware", when);
    else
        dbg("fio: %s: listing table %d dead, %d open of 10; %d dead emptied since start", when, dead, live, emptied);
#endif
}

/* ML/DARKROOM/NOSWEEP.TXT on the card: leave Canon's table as it is (eosr.21 and before), to tell the two apart */
#define NOSWEEP_FILE "ML/DARKROOM/NOSWEEP.TXT"
static void findfile_setup()
{
#ifdef CONFIG_R
    uint32_t size = 0;
    int off = FIO_GetFileSize(NOSWEEP_FILE, &size) == 0;
    fio_findfile_sweep_set(!off);
    dbg("fio: emptying dead listing slots %s", off ? "OFF (" NOSWEEP_FILE ")" : "on");
    findfile_log("start");
    pace_on = FIO_GetFileSize(NOPACE_FILE, &size) != 0;
    dbg("screen: whole frames %s", pace_on ? "on (stores single and paired in turn, one film OS session each)" : "OFF (" NOPACE_FILE ")");
#endif
}

/* After the first darkroom run of a boot the EOS R can't list any folder (B:/, B:/ML/, B:/DCIM/: eosr.12 log, no
 * recovery in 7 s), though a file that is there still opens. is_dir() is a listing, so every folder then "isn't
 * there", and making it made it again: ML/DARKROOM, DCIM/Nov1128 Velvia50 twice on the card (fsck: duplicated).
 * Cause (eosr.22): Canon's listing table filled up with failed listings (findfile_log); this check stays as the
 * guard in case it ever fills another way. */
static int listing_dead()
{
    struct fio_file file;
    struct fio_dirent *d = FIO_FindFirstEx(fos_port_card(), &file);
    if (IS_ERROR(d)) return 1;
    FIO_FindClose(d);
    return 0;
}

/* FOS_TRY_LJDEC: off in every build.  The first camera test of this (EOS M 2.0.2, 2026-12-19) stopped
 * the darkroom at the first frame: the log ends at the frame's "dev: ... raw" line with none of the
 * lines below, the film OS no longer answered its keys, and the camera had to be switched off.  So one
 * of the steps before the first line never came back; each now says so before it starts, for a build
 * made on purpose to find which.  No build registers it until that is known and put right. */
#if defined(FEATURE_FILMOS_CORE) && defined(FOS_TRY_LJDEC)
/* Canon's own lossless JPEG decoder, a test of M-Film Core on the EOS M 2.0.2: the engine that wrote
 * the CR2 can read it back, which ML's mlv_play and pic_view already do for lossless MLV and DNG
 * frames (modules/silent/lossless.c, the addresses there).  The darkroom asks for it on the first two
 * frames it develops after the camera starts, at 14 and then 16 bits, and compares what it wrote with
 * its own decode as that goes along; the print is still made from its own decode.  Nothing here waits
 * forever: a decode that has not finished in 10 s is left alone, its memory with it, and not asked for
 * again until the camera restarts. */
#include <exmem.h>
#include <raw.h>

struct ljdec_args
{
    void *address;
    int depth_type;
    int is_not_16bpp;
    int x_2;
    int x_1;
    int x_mul;
    int y_2;
    int ysize_raw;
    int y_mul;
};

static void (*ljdec_setup)(struct ljdec_args *args, void (*read_cbr)(int *), void (*done_cbr)(int *), int *ctx, int *a5);
static void (*ljdec_start)(struct memSuite *src);
static void (*ljdec_cleanup)(void);
static struct semaphore *ljdec_sem;
static int ljdec_off;                       /* no decoder, or one that did not finish */
static struct memSuite *ljdec_dst;
static const uint8_t *ljdec_out;
static int ljdec_bpp;

static void ljdec_done(int *ctx) { (void) ctx; give_semaphore(ljdec_sem); }
static void ljdec_read(int *ctx) { (void) ctx; }

/* a suite of one block of size bytes: shoot memory, or one of the RAW buffers if that is too broken up */
static struct memSuite *ljdec_block(int size, int *srm)
{
    *srm = 0;
    struct memSuite *m = shoot_malloc_suite_contig(size);
    if (m) return m;
    m = srm_malloc_suite(1);
    if (m && (int) GetSizeOfMemoryChunk(GetFirstChunkFromSuite(m)) >= size) { *srm = 1; return m; }
    if (m) srm_free_suite(m);
    return 0;
}

static int ljdec_dst_srm;

static int ljdec_decode(const char *path, int off, int len, int w, int h, int bpp, int *read_ms_out, int *dec_ms)
{
    if (ljdec_off || ljdec_dst || len <= 0 || w <= 0 || h <= 0 || (w & 7)) return -1;
    if (!ljdec_setup)
    {
        if (!is_camera("EOSM", "2.0.2")) { ljdec_off = 1; return -1; }
        ljdec_setup   = (void *) 0xFF42DBD0;
        ljdec_start   = (void *) 0xFF42DC98;
        ljdec_cleanup = (void *) 0xFF42DDFC;
        ljdec_sem = create_named_semaphore("fos_ljdec", SEM_CREATE_LOCKED);
        if (!ljdec_sem) { ljdec_off = 1; return -1; }
    }
    int out_size = bpp == 16 ? w * h * 2 : w * h * 14 / 8;
    int src_srm = 0;
    int t0 = get_ms_clock();
    dbg("ljpeg: asking for a %d KB block for the RAW strip", len / 1024);
    struct memSuite *src = ljdec_block(len, &src_srm);
    if (!src) { dbg("ljpeg: no %d KB block for the RAW strip", len / 1024); return -1; }
    dbg("ljpeg: got it (%s); asking for a %d KB block for the decoded frame", src_srm ? "a RAW buffer" : "shoot memory", out_size / 1024);
    struct memSuite *dst = ljdec_block(out_size, &ljdec_dst_srm);
    if (!dst)
    {
        dbg("ljpeg: no %d KB block for the decoded frame", out_size / 1024);
        if (src_srm) srm_free_suite(src); else shoot_free_suite(src);
        return -1;
    }
    void *in = GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(src));
    void *out = GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(dst));
    int got = -1;
    dbg("ljpeg: got it (%s); reading the strip to %x, the frame goes to %x", ljdec_dst_srm ? "a RAW buffer" : "shoot memory", in, out);
    FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    if (f)
    {
        if (FIO_SeekSkipFile(f, off, SEEK_SET) == off) got = FIO_ReadFile(f, in, len);
        FIO_CloseFile(f);
    }
    int t1 = get_ms_clock();
    if (got != len)
    {
        dbg("ljpeg: read %d of %d bytes", got, len);
        if (src_srm) srm_free_suite(src); else shoot_free_suite(src);
        if (ljdec_dst_srm) srm_free_suite(dst); else shoot_free_suite(dst);
        return -1;
    }
    struct ljdec_args a;
    memset(&a, 0, sizeof(a));
    a.address = out;
    a.depth_type = 4;
    a.is_not_16bpp = bpp == 16 ? 0 : 1;
    a.x_1 = w;
    a.ysize_raw = h;
    int ctx = 0;
    dbg("ljpeg: read; setting Canon's decoder up");
    ljdec_setup(&a, ljdec_read, ljdec_done, &ctx, &ctx);
    dbg("ljpeg: set up; starting it");
    ljdec_start(src);
    dbg("ljpeg: started; waiting for it");
    if (take_semaphore(ljdec_sem, 10000) != 0)
    {
        /* still running, or never started: its memory may still be written, so it is not given back */
        ljdec_off = 1;
        dbg("ljpeg: Canon's decoder did not finish in 10 s (%d bits); not asked again", bpp);
        return -1;
    }
    ljdec_cleanup();
    if (src_srm) srm_free_suite(src); else shoot_free_suite(src);
    int t2 = get_ms_clock();
    dbg("ljpeg: %d KB strip read in %d ms, Canon's decoder %d ms, %d x %d at %d bits", len / 1024, t1 - t0, t2 - t1, w, h, bpp);
    ljdec_dst = dst;
    ljdec_out = out;
    ljdec_bpp = bpp;
    *read_ms_out = t1 - t0;
    *dec_ms = t2 - t1;
    return 0;
}

/* sample i of what the decoder wrote, in memory order: 16 bits, or Canon's 14 packed 8 to 14 bytes */
static int ljdec_px(int i)
{
    if (!ljdec_out || i < 0) return -1;
    if (ljdec_bpp == 16) return ((const uint16_t *) ljdec_out)[i];
    const struct raw_pixblock *p = (const struct raw_pixblock *) (ljdec_out + (i >> 3) * 14);
    switch (i & 7)
    {
        case 0: return p->a;
        case 1: return p->b_lo | (p->b_hi << 12);
        case 2: return p->c_lo | (p->c_hi << 10);
        case 3: return p->d_lo | (p->d_hi << 8);
        case 4: return p->e_lo | (p->e_hi << 6);
        case 5: return p->f_lo | (p->f_hi << 4);
        case 6: return p->g_lo | (p->g_hi << 2);
        default: return p->h;
    }
}

static void ljdec_release(void)
{
    if (ljdec_dst)
    {
        if (ljdec_dst_srm) srm_free_suite(ljdec_dst); else shoot_free_suite(ljdec_dst);
    }
    ljdec_dst = 0;
    ljdec_out = 0;
}

static const struct fos_hwdec ljdec = { ljdec_decode, ljdec_px, ljdec_release };
#endif

/* A DCIM folder holds up to 9999 frames; a folder whose entries go round in
 * a circle (a card damaged by a power cut) would keep the film OS listing it
 * for ever, so it stops well past that (#266) */
#define LIST_MAX 20000
static int listed_size;

int fos_port_list(const char *dir, int (*fn)(void *ctx, const char *name, int is_dir), void *ctx)
{
    if (no_such_drive(dir)) return -1;
    char path[FIO_MAX_PATH_LENGTH];
    int len = snprintf(path, sizeof(path), "%s", dir);
    if (len > 0 && len < (int) sizeof(path) - 1 && path[len - 1] != '/') strcat(path, "/");
    struct fio_file file;
    struct fio_dirent *d = FIO_FindFirstEx(path, &file);
    list_calls++;
    if (IS_ERROR(d))
    {
        list_fails++;
        dbg("list: can't list %s (code %x; listing %d, %d failed so far)", path, (uint32_t) (uintptr_t) d, list_calls, list_fails);
        findfile_log("after it");
        return -1;
    }
    int n = 0, seen = 0;
    do
    {
        if (++seen > LIST_MAX)
        {
            dbg("list: %s has more than %d entries, stopped there", dir, LIST_MAX);
            break;
        }
        if (file.name[0] == '.') continue;
        n++;
        listed_size = (file.mode & ATTR_DIRECTORY) ? 0 : (int) file.size;
        if (!fn(ctx, file.name, (file.mode & ATTR_DIRECTORY) != 0)) break;
    }
    while (FIO_FindNextEx(d, &file) == 0);
    FIO_FindClose(d);
    return n;
}

int fos_port_listed_size()
{
    return listed_size;
}

int fos_port_size(const char *path)
{
    uint32_t size = 0;
    if (!path || !*path || FIO_GetFileSize(path, &size) != 0) return -1;
    return (int) size;
}

/* Make a folder, and the folders above it. Never a top-level folder (B:/ML, B:/DCIM): those are there on any card
 * this runs from, and is_dir() (a FindFirst) can fail on one for a moment, or on an empty one on exFAT. Creating
 * it then made ML a second time, eleven times over, in the root of an exFAT card (2026-11-28, fsck: 'ML' filename
 * is duplicated), which took the module with it. Every folder this does make is logged. */
static int top_level(const char *p, int len)    /* p[0..len) is "B:/NAME" or "NAME" with no slash in NAME */
{
    int start = (len > 2 && p[1] == ':') ? 2 : 0;
    while (start < len && (p[start] == '/' || p[start] == '\\')) start++;
    for (int i = start; i < len; i++)
        if (p[i] == '/' || p[i] == '\\') return 0;
    return 1;
}

static void mkdir_logged(const char *dir)
{
    dbg("mkdir: %s", dir);
    FIO_CreateDirectory(dir);
}

#define KNOWN_DIRS 24
static char known_dir[KNOWN_DIRS][64];
static int n_known_dir;

static int is_known_dir(const char *p)
{
    for (int i = 0; i < n_known_dir; i++)
        if (!strcmp(known_dir[i], p)) return 1;
    return 0;
}

static void remember_dir(const char *p)
{
    if (n_known_dir < KNOWN_DIRS && strlen(p) < sizeof(known_dir[0]) && !is_known_dir(p)) strcpy(known_dir[n_known_dir++], p);
}

int fos_port_mkdir(const char *path)
{
    if (!path || !*path || no_such_drive(path)) return -1;

    char sub[FIO_MAX_PATH_LENGTH];
    int len = snprintf(sub, sizeof(sub), "%s", path);
    if (len <= 0 || len >= (int) sizeof(sub)) return -1;

    /* Strip trailing slashes */
    while (len > 0 && (sub[len - 1] == '/' || sub[len - 1] == '\\'))
    {
        sub[--len] = 0;
    }
    if (is_dir(path))
    {
        remember_dir(sub);
        return 0;
    }
    if (is_known_dir(sub)) return 0;        /* seen before: a listing that fails now is not a folder gone */
    if (listing_dead())
    {
        dbg("mkdir: no folder listing now, not making %s", sub);
        return -1;
    }
    if (top_level(sub, len))
    {
        dbg("mkdir: not making the top-level folder %s", sub);
        return -1;
    }

    /* Create parent directories recursively */
    for (char *p = sub + 1; *p; p++)
    {
        if (*p == '/' || *p == '\\')
        {
            char c = *p;
            *p = 0;
            if ((p - sub > 2 || (p - sub == 2 && sub[1] != ':')) && !top_level(sub, (int) (p - sub)))
            {
                if (!is_dir(sub))
                {
                    mkdir_logged(sub);
                }
            }
            *p = c;
        }
    }
    mkdir_logged(sub);
    int ok = is_dir(sub);
    if (ok) remember_dir(sub);
    return ok ? 0 : -1;
}

/* Canon's FIO_RemoveFile, for a file or an empty folder. Whether it takes a
 * folder on every camera isn't known, so what counts is that the path is
 * gone afterwards, as a folder and as a file. */
int fos_port_remove(const char *path)
{
    FIO_RemoveFile(path);
    if (is_dir(path)) return -1;
    FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    if (f) FIO_CloseFile(f);
    return f ? -1 : 0;
}

/* Why is the film OS's computing about 60 times slower on the camera than on a PC (eosr.6: the CR3 decode took 45 s
 * a frame, a 720 x 480 JPEG 0.6 s)? eosr.7's benchmark showed the memory is cached and as fast as malloc's. Now, once
 * per start, in the log: a loop with no memory in it, a loop over 4 KB and over 64 KB, and memcpy (core code), each
 * in 400 slices of ~2000 iterations. The fastest slice against the average tells whether the task is held up by
 * others (fast minimum, slow average) or the processor / memory is slow all the time (every slice slow). */
#define BENCH_SLICES 400
static void bench_run(const char *what, int kind, uint32_t *w, int words)
{
    int min = 1 << 30, max = 0, total = 0, slow = 0, times[BENCH_SLICES];
    uint32_t x = 12345;
    for (int sl = 0; sl < BENCH_SLICES; sl++)
    {
        int t0 = get_us_clock();
        if (kind == 0)
            for (int i = 0; i < 2000; i++) { x = x * 1664525u + 1013904223u; __asm__ volatile ("" : "+r"(x)); }
        else if (kind == 1)
            for (int i = 0; i < 2000; i++) { int j = (i * 7) % words; w[j] += x; x += w[j]; }
        /* (the loop above divides: by a variable, in software, on this processor, so what it measured was the divide.
         * These two have none: 2000 reads, and 2000 read-modify-writes, over `words` words, a power of 2) */
        else if (kind == 3)
            for (int i = 0; i < 2000; i++) x += ((volatile uint32_t *) w)[i & (words - 1)];
        else if (kind == 4)
            for (int i = 0; i < 2000; i++) ((volatile uint32_t *) w)[i & (words - 1)] += x;
        else
            memcpy(w, w + words / 2, words * 2);
        int us = get_us_clock() - t0;
        times[sl] = us;
        total += us;
        if (us < min) min = us;
        if (us > max) max = us;
    }
    for (int sl = 0; sl < BENCH_SLICES; sl++) if (times[sl] > 2 * min + 2) slow++;
    dbg("membench: %s: slice min %d us, avg %d us, max %d us, %d of %d slices over 2 x min (%d)", what, min, total / BENCH_SLICES,
        max, slow, BENCH_SLICES, (int) (x & 1));
}

void *fos_port_alloc(int size);
/* ---- the darkroom's own task
 *
 * On the R Canon's tasks took two thirds of the time of a frame from the film OS task (priority 0x1a: eosr.8's
 * benchmark, a slice of a loop 2.7 times slower on average than at its fastest, and a card read of any size 18 ms).
 * So each slice of developing (300 ms) runs in a task of its own at a higher priority, the film OS task waiting;
 * it lets the others have the processor for 2 ms every 40 ms (fos_port_yield), so Canon's tasks, and ML's redraw,
 * are held up for 40 ms at most. The priority is DEV_PRIO_DEFAULT, or what ML/DARKROOM/PRIO.TXT says (a number,
 * 0x.. or decimal; 0 = the film OS task as before): to find the best by trying, without a build. */
#define DEV_PRIO_DEFAULT 0x14
#define DEV_PRIO_FILE "ML/DARKROOM/PRIO.TXT"
static int dev_prio = DEV_PRIO_DEFAULT;
static struct semaphore *heavy_sem = 0;
struct heavy_job { void (*fn)(void *); void *arg; volatile int done; };

static void heavy_task(void *p)
{
    struct heavy_job *j = p;
    j->fn(j->arg);
    j->done = 1;
    give_semaphore(heavy_sem);
}

static void run_at(int prio, void (*fn)(void *), void *arg)
{
    if (!heavy_sem) heavy_sem = create_named_semaphore("film_dev", SEM_CREATE_LOCKED);
    struct heavy_job j = { fn, arg, 0 };
    if (!heavy_sem || !task_create("film_dev", prio, 0x4000, heavy_task, &j))
    {
        fn(arg);                        /* no task: here, as before */
        return;
    }
    while (!j.done) take_semaphore(heavy_sem, 1000);
}

void fos_port_heavy(void (*fn)(void *), void *arg)
{
    if (dev_prio >= 0x10 && dev_prio < 0x1a && dev_busy) run_at(dev_prio, fn, arg);
    else fn(arg);
}

void fos_port_yield(void)
{
    if (dev_prio >= 0x10 && dev_prio < 0x1a) msleep(2);
}

#ifdef CONFIG_R
/* ---- Canon's CRX decoder for a CR3's small raw (eosr.33) and its full raw (eosr.35); fos_dev.h, struct fos_crxhw
 *
 * A Small print is made from the CR3's small raw (1624 x 1080, lossless CRX), and Canon's own decoder
 * decodes that in ~2 ms where M-Film's takes ~1 s: ALGSMGR_StartDecodeForInner, the call Canon's in-camera
 * RAW processing makes (pm_fmTwainDevelop), with memory of our own. Camera-proven in main ML's v5.126
 * probe (src/crxdec_r.c, ~/ml/ghidra/notes/crxdec-desk.md section 10): bit-exact against LibRaw, in
 * playback and in photo LiveView. Every gate below guards a Canon assert (a crash): a CMP1 that isn't the
 * R's small raw, a width table that differs, a decoder already busy. An engine error or a decode over
 * algsmgr's own 1000 ms timer still asserts inside Canon's code: nothing here can catch that. The per-Id
 * init flag (mgr+0x140) is never cleared (each re-init leaks Canon's codec memory): Canon's pitch, 1624.
 * The sample is read by FIO into uncached shoot memory (DMA), the output is read cached after a D-cache
 * clean + invalidate of each row. A timeout (no callback in 3 s) leaks both buffers (the engine may still
 * write them) and the decoder isn't asked again until the camera restarts.
 *
 * The full raw (eosr.35: Medium, Large and Full prints), 6888 x 4546: the same call (pm_fmDevelop's) at
 * Canon's pitch, 6896 samples (DsDefine +0x28), Id 6 (init flag mgr+0x13C); camera-proven bit-exact in main
 * ML's v5.128 probe (25-27 ms, playback and photo LiveView). Its output, 54,861,128 B, is bigger than any
 * piece of shoot memory (32 MB at most), so it goes where Canon's own RAW processing puts it: Canon's develop
 * buffer "Mem1Place" (SRM request 0x4C; main ML src/crxmem_r.c, ~/ml/ghidra/notes/crxdec-mem-desk.md),
 * asked for only when SRM's bitmap says the grant is immediate (otherwise the request parks, or asserts),
 * held for one frame's rows and always given back (release: the frame's end, or a frame stopped or failed).
 * It is in the 2nd GB, uncached only, where only 32-bit word reads are safe (a byte read froze the camera),
 * so each row is copied out a word at a time into a row buffer before fos_dev_unpack14 sees it. The ~33 MB
 * sample goes into contiguous shoot memory (its cached alias cleaned + invalidated first, so no dirty line
 * can be written back over what the card's DMA put there) and is freed as soon as the callback says the
 * decode is done, before the darkroom takes the big print's memory. A decode timeout leaks the sample AND
 * keeps Mem1Place (the engine may still write it): Canon's RAW processing then needs a restart.
 * ML/DARKROOM/NOHWDEC.TXT: Canon's decoder not used at all (small and full raw by M-Film's own);
 * ML/DARKROOM/NOSMALL.TXT: Small prints from the full raw, as before eosr.33. Read at each darkroom run. */
#include <exmem.h>
#define CH_MGR    0x5A80                   /* algsmgr's manager pointer (DAT_e066b110) [decomp] */
#define CH_CTX    0x11AC8                  /* the CRaw core's ctx pointer [decomp] */
#define CH_W      1624
#define CH_H      1080
#define CH_PITCH  (CH_W * 14 / 8)          /* Canon's pitch for the small raw (DsDefine +0x240): 2842 B a line */
#define CH_OUT    (CH_PITCH * CH_H)        /* 3,069,360 B */
#define CH_FW     6888                     /* the full raw */
#define CH_FH     4546
#define CH_FPX    6896                     /* Canon's pitch for it (DsDefine +0x28), in samples */
#define CH_FPITCH (CH_FPX * 14 / 8)        /* 12,068 B a line */
#define CH_FOUT   (CH_FPITCH * CH_FH)      /* 54,861,128 B */
#define CH_FCB    (CH_FW * 14 / 8 * CH_FH) /* the size its callback reports: 54,797,484 (camera, v5.128) */
#define CH_SRM    0x5124                   /* *(0x5124) = the RscMgr / SRM object [ROM DAT_e04ebccc] */
#define CH_BITMAP 0x35F28                  /* SRM's allocated-id bitmap, 4 words [ROM DAT_e04504b8] */
#define CH_WAITP  0x6FBC                   /* -> SRM's waiter array, a word an id */
#define CH_REQ4C  ((void (*)(int, void *, void *)) 0xE04EB8D5)          /* Mem1Place request [ROM] */
#define CH_FREE4C ((void (*)(uint32_t, void *, void *)) 0xE04EB91F)     /* Mem1Place give-back [ROM] */
/* Canon's decode memory "DecMem1" (eosr.36, NOT camera-proven): for a full-raw sample too big for any piece of shoot
 * memory (32 MB at most; detailed / high-ISO frames run 33-35 MB and more). SRM request 0x37 with reqNum 1 = map id
 * 0x13, 0x76E63000 +0x3480000 (55,050,240 B; CPU 0x36E63000.., 1st GB, so it has a cached alias), the buffer Canon's
 * ImageCodec decodes a just-shot frame into; static (never written) in photo LiveView and movie modes in the
 * 2026-10-31 memory survey. ~/ml/ghidra/notes/crxdec-mem-desk.md route C, decompiles e04eb59a / e04eb5f6 /
 * e0447f98 (grant) / e04480ee (give-back): in SRM modes 0/2/3 the grant is immediate when e0445c88 finds no id of
 * 0x13's conflict list (RAM table 0x7038 + 4 * mode) allocated, else the request parks on BOTH waiter slots 0x13
 * and 0x12 (and asserts if either is already taken). The gates below repeat that check, so it is asked for only
 * when the grant is immediate; it is held from the card read to the decode's callback (~0.5 s) and given back on
 * every path. The callback is (ctx, address array, count). ML/DARKROOM/NODECMEM.TXT turns this route off. */
#define CH_CONFTBL 0x7038                  /* + 4 * mode -> per-id conflict lists {n, ids..} (e0445c88) [ROM + decomp] */
#define CH_MAPTBL  0x7050                  /* + 4 * mode -> per-id map records {address, size} (e0445f5c) */
#define CH_DM_ID   0x13
#define CH_DM_ADDR 0x76E63000
#define CH_DM_SIZE 0x3480000
#define CH_REQ37   ((void (*)(int, int, void *, void *)) 0xE04EB59B)              /* DecMem1 request (0, reqNum, cbr, ctx) */
#define CH_FREE37  ((void (*)(uint32_t *, int, void *, void *)) 0xE04EB5F7)      /* give-back (address array, n, cbr, ctx) */
#define NODECMEM_FILE "ML/DARKROOM/NODECMEM.TXT"
#define NOHWDEC_FILE "ML/DARKROOM/NOHWDEC.TXT"
#define NOSMALL_FILE "ML/DARKROOM/NOSMALL.TXT"
typedef int (*ch_inner_t)(void *smp, uint32_t smp_size, void *out, uint32_t pitch_px, uint32_t x, uint32_t y,
                          void *cmp1, uint32_t cmp1_size, void (*cb)(void *, uint32_t, uint32_t), void *ctx,
                          uint32_t alt, uint32_t flag2);
#define CH_START_INNER ((ch_inner_t) 0xE066B3EF)   /* ALGSMGR_StartDecodeForInner (Thumb) */

static int ch_nohw, ch_nosmall;            /* the card's switches, read at each darkroom run */
static int ch_dead;                        /* a decode timed out this boot: not asked again */
static int ch_tries;                       /* decodes started this boot: the first few log their steps */
static int ch_nomem1;                      /* Mem1Place: a request parked, a give-back unconfirmed or a decode timed
                                            * out this boot: not asked again (the full raw by M-Film's decoder) */
static int ch_parked;                      /* a parked request: its late grant is given back when seen */
static int ch_mlog;                        /* Mem1Place grants this boot: the first few log take and give */
static struct semaphore *ch_sem, *ch_msem;
static volatile uint32_t ch_a, ch_b, ch_n;
static volatile uint64_t ch_t;
static volatile uint32_t ch_ma, ch_ms, ch_mn, ch_mfn;
static struct memSuite *ch_S, *ch_O;       /* the sample's and the (small raw's) output's shoot memory */
static uint32_t ch_out;                    /* the small raw's output, cached alias, while a frame holds it */
static uint32_t ch_mem1;                   /* Mem1Place, while a frame holds the full raw's rows in it */
static uint32_t *ch_rowbuf;                /* a full-raw row, copied out of Mem1Place */
static int ch_dmoff;                       /* NODECMEM.TXT: DecMem1 not asked (read at each darkroom run) */
static int ch_nodm;                        /* DecMem1 parked, unconfirmed or held by a timed-out decode this boot: not asked again */
static int ch_dmparked;                    /* a parked DecMem1 request: its late grant is given back when seen */
static int ch_dmlog;                       /* DecMem1 grants this boot: the first few log take and give */
static uint32_t ch_dm;                     /* DecMem1, while a frame's sample is in it */
static volatile uint32_t ch_dma, ch_dmc, ch_dmn, ch_dmfn;
static struct semaphore *ch_dsem;
static int ch_rows, ch_copy_us;            /* the full raw's rows copied out, and the time that took */

static void ch_cb(void *ctx, uint32_t a, uint32_t b)       /* in algsmgr's decode task */
{
    ch_a = a; ch_b = b; ch_t = get_us_clock(); ch_n++;
    give_semaphore(ch_sem);
}

/* both from the RscMgr task: record and wake, nothing else */
static void ch_mcb(void *ctx, uint32_t a, uint32_t s) { ch_ma = a; ch_ms = s; ch_mn++; give_semaphore(ch_msem); }
static void ch_mfcb(void *ctx, uint32_t z) { ch_mfn++; give_semaphore(ch_msem); }
/* DecMem1's grant hands an address array on the RscMgr task's stack: its first entry is copied at once */
static void ch_dmcb(void *ctx, const uint32_t *a, uint32_t n) { ch_dma = (a && n) ? a[0] : 0; ch_dmc = n; ch_dmn++; give_semaphore(ch_dsem); }
static void ch_dmfcb(void *ctx, uint32_t z) { ch_dmfn++; give_semaphore(ch_dsem); }

static uint32_t ch_be32(const uint8_t *p) { return (uint32_t) p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static int ch_ram(uint32_t p) { return p >= 0x1000 && p < 0x40000000 && !(p & 3); }
static int ch_bit(int id) { return (MEM(CH_BITMAP + 4 * (id >> 5)) >> (id & 31)) & 1; }

/* the darkroom's 40 ms rule in a loop of our own */
static void ch_tick(int *t)
{
    if (get_ms_clock() - *t >= 40) { fos_port_yield(); *t = get_ms_clock(); }
}

/* clean + invalidate the D-cache lines of a range (DCCIMVAC), then a DSB (as a word: the module is built for armv5te) */
static void ch_dcache_ci(uint32_t a, uint32_t n)
{
    for (uint32_t p = a & ~31; p < a + n; p += 32) asm volatile("mcr p15, 0, %0, c7, c14, 1" : : "r"(p) : "memory");
    asm volatile(".inst 0xf57ff04f" : : : "memory");       /* dsb sy */
}

/* a contiguous shoot-memory block, its uncached address 4 KiB aligned */
static struct memSuite *ch_alloc(uint32_t size, uint32_t *unc)
{
    struct memSuite *s = shoot_malloc_suite_contig(size + 8192);
    if (!s) return 0;
    uint32_t a = (uint32_t) GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(s));
    *unc = ((uint32_t) UNCACHEABLE(a) + 4095) & ~4095;
    return s;
}

/* Mem1Place back to Canon (main ML crxmem_give): 0 = Canon confirmed */
static int ch_mem_give(uint32_t a, const char *when)
{
    while (take_semaphore(ch_msem, 1) == 0) ;
    ch_mfn = 0;
    CH_FREE4C(a, ch_mfcb, (void *) 0xF05);
    int to = take_semaphore(ch_msem, 2000);
    if (to)
    {
        ch_nomem1 = 1;
        dbg("crxhw: Mem1Place %x give-back (%s) not confirmed in 2 s: restart before Canon RAW processing", a, when);
    }
    else if (ch_mlog <= 3)
        dbg("crxhw: Mem1Place %x given back (%s); bitmap %x %x", a, when, MEM(CH_BITMAP), MEM(CH_BITMAP + 4));
    return to ? -1 : 0;
}

/* a request that parked earlier and was granted since: give it back */
static void ch_parked_check(void)
{
    if (!ch_parked || !ch_mn) return;
    ch_parked = 0;
    dbg("crxhw: the parked Mem1Place request was granted late (%x): giving it back", ch_ma);
    ch_mem_give(ch_ma, "late grant");
}

/* SRM's state says a Mem1Place request is granted at once (main ML crxmem_take's gates): 0, or why not */
static int ch_mem_gates(char *why, int why_size)
{
    uint32_t o = MEM(CH_SRM), w = MEM(CH_WAITP);
    if (!ch_ram(o)) { snprintf(why, why_size, "no SRM (%x)", o); return -1; }
    int mode = MEM(o + 0x150);
    if (RECORDING) { snprintf(why, why_size, "recording"); return -1; }
    if (mode != 0 && mode != 2 && mode != 3 && mode != 5) { snprintf(why, why_size, "SRM mode %d", mode); return -1; }
    if (ch_bit(0x12) || ch_bit(0x2C) || ch_bit(0x31))
    { snprintf(why, why_size, "Canon's develop buffer in use (%x %x)", MEM(CH_BITMAP), MEM(CH_BITMAP + 4)); return -1; }
    if (w && (!ch_ram(w) || MEM(w + 0x48))) { snprintf(why, why_size, "a waiter on Canon's develop buffer"); return -1; }
    return 0;
}

/* Canon's develop buffer (main ML crxmem_take): 0 = ch_mem1 holds it */
static int ch_mem_take(char *why, int why_size)
{
    if (ch_mem_gates(why, why_size) < 0) return -1;
    uint32_t o = MEM(CH_SRM);
    int mode = MEM(o + 0x150);
    while (take_semaphore(ch_msem, 1) == 0) ;
    ch_mn = 0; ch_ma = ch_ms = 0;
    uint64_t t0 = get_us_clock();
    CH_REQ4C(0, ch_mcb, (void *) 0xF05);
    if (take_semaphore(ch_msem, 2000) != 0)
    {
        ch_parked = 1; ch_nomem1 = 1;
        dbg("crxhw: Mem1Place request parked (no answer in 2 s; SRM mode %d, bitmap %x %x): restart before Canon RAW processing",
            mode, MEM(CH_BITMAP), MEM(CH_BITMAP + 4));
        snprintf(why, why_size, "Canon's develop buffer request parked");
        return -1;
    }
    int us = (int) (get_us_clock() - t0);
    ch_mlog++;
    if (ch_mlog <= 3)
        dbg("crxhw: Mem1Place %x +%x in %d us; SRM mode %d, bitmap %x %x %x %x", ch_ma, ch_ms, us, mode,
            MEM(CH_BITMAP), MEM(CH_BITMAP + 4), MEM(CH_BITMAP + 8), MEM(CH_BITMAP + 12));
    if ((ch_ma & 0xFFF) || ch_ms < CH_FOUT || ch_ma < 0x40000000 || ch_ma > 0xBFFFFFFF - ch_ms)
    {
        snprintf(why, why_size, "odd grant %x +%x", ch_ma, ch_ms);
        ch_mem_give(ch_ma, "odd grant");
        return -1;
    }
    ch_mem1 = ch_ma;
    return 0;
}

/* a pointer SRM's tables may hold: RAM, or the ROM their lists live in */
static int ch_ptr(uint32_t p) { return (p >= 0x1000 && p < 0x40000000) || (p >= 0xE0000000 && p < 0xE4000000); }

/* a DecMem1 request that parked earlier and was granted since: give it back */
static void ch_dm_parked_check(void);
static int ch_dm_give(const char *when);

/* SRM's state says a DecMem1 request (reqNum 1) is granted at once (e0447f98 + e0445c88): 0, or why not */
static int ch_dm_gates(uint32_t need, char *why, int why_size)
{
    uint32_t o = MEM(CH_SRM), w = MEM(CH_WAITP);
    if (ch_dmoff) { snprintf(why, why_size, "off, " NODECMEM_FILE); return -1; }
    if (ch_nodm) { snprintf(why, why_size, "not asked again this boot: restart"); return -1; }
    if (!ch_ram(o)) { snprintf(why, why_size, "no SRM (%x)", o); return -1; }
    int mode = MEM(o + 0x150);
    if (RECORDING) { snprintf(why, why_size, "recording"); return -1; }
    if (mode != 0 && mode != 2 && mode != 3) { snprintf(why, why_size, "SRM mode %d", mode); return -1; }
    /* where it is and how big, as SRM will hand it out (e0445f5c) */
    uint32_t mt = MEM(CH_MAPTBL + 4 * mode), r = ch_ptr(mt) && !(mt & 3) ? MEM(mt + 4 * CH_DM_ID) : 0;
    if (!ch_ptr(r) || (r & 3) || MEM(r) != CH_DM_ADDR || MEM(r + 4) < need)
    { snprintf(why, why_size, "map %x: %x +%x", r, ch_ptr(r) && !(r & 3) ? MEM(r) : 0, ch_ptr(r) && !(r & 3) ? MEM(r + 4) : 0); return -1; }
    /* e0445c88: every id on 0x13's list (itself included) free, or the request parks */
    uint32_t ct = MEM(CH_CONFTBL + 4 * mode), l = ch_ptr(ct) && !(ct & 3) ? MEM(ct + 4 * CH_DM_ID) : 0;
    if (ch_bit(CH_DM_ID)) { snprintf(why, why_size, "in use (%x)", MEM(CH_BITMAP)); return -1; }
    if (l)
    {
        if (!ch_ptr(l)) { snprintf(why, why_size, "conflict list %x", l); return -1; }
        int n = *(const volatile uint8_t *) l;
        if (n > 16) { snprintf(why, why_size, "conflict list of %d", n); return -1; }
        for (int i = 1; i <= n; i++)
        {
            int id = ((const volatile uint8_t *) l)[i];
            if (id >= 128 || ch_bit(id)) { snprintf(why, why_size, "id %x in use", id); return -1; }
        }
    }
    /* a waiter on 0x13 or 0x12 makes a parking request assert; there should be none */
    if (w && (!ch_ram(w) || MEM(w + 4 * CH_DM_ID) || MEM(w + 0x48))) { snprintf(why, why_size, "a waiter on Canon's decode memory"); return -1; }
    return 0;
}

/* DecMem1 for a sample of need bytes: 0 = ch_dm holds it (uncached address, 4 KiB aligned) */
static int ch_dm_take(uint32_t need, char *why, int why_size)
{
    ch_dm_parked_check();
    if (!ch_dsem) ch_dsem = create_named_semaphore("fos_dmem", 0);
    if (!ch_dsem) { snprintf(why, why_size, "no semaphore"); return -1; }
    if (ch_dm_gates(need, why, why_size) < 0) return -1;
    uint32_t o = MEM(CH_SRM);
    int mode = MEM(o + 0x150);
    while (take_semaphore(ch_dsem, 1) == 0) ;
    ch_dmn = 0; ch_dma = ch_dmc = 0;
    uint64_t t0 = get_us_clock();
    CH_REQ37(0, 1, ch_dmcb, (void *) 0xF06);
    if (take_semaphore(ch_dsem, 2000) != 0)
    {
        ch_dmparked = 1; ch_nodm = 1; ch_nomem1 = 1;
        dbg("crxhw: DecMem1 request parked (no answer in 2 s; SRM mode %d, bitmap %x %x): restart before Canon RAW processing",
            mode, MEM(CH_BITMAP), MEM(CH_BITMAP + 4));
        snprintf(why, why_size, "Canon's decode memory request parked");
        return -1;
    }
    int us = (int) (get_us_clock() - t0);
    ch_dmlog++;
    if (ch_dmlog <= 3)
        dbg("crxhw: DecMem1 %x (%d) in %d us; SRM mode %d, bitmap %x %x %x %x", ch_dma, ch_dmc, us, mode,
            MEM(CH_BITMAP), MEM(CH_BITMAP + 4), MEM(CH_BITMAP + 8), MEM(CH_BITMAP + 12));
    if (ch_dma != CH_DM_ADDR || ch_dmc != 1)
    {
        snprintf(why, why_size, "odd DecMem1 grant %x (%d)", ch_dma, ch_dmc);
        if (ch_dma && ch_dmc) { ch_dm = ch_dma; ch_dm_give("odd grant"); }
        return -1;
    }
    ch_dm = ch_dma;
    return 0;
}

/* DecMem1 back to Canon (e04eb5f6 copies the array): 0 = Canon confirmed */
static int ch_dm_give(const char *when)
{
    if (!ch_dm) return 0;
    uint32_t a[1] = { ch_dm };
    ch_dm = 0;
    while (take_semaphore(ch_dsem, 1) == 0) ;
    ch_dmfn = 0;
    CH_FREE37(a, 1, ch_dmfcb, (void *) 0xF06);
    int to = take_semaphore(ch_dsem, 2000);
    if (to)
    {
        ch_nodm = 1;
        dbg("crxhw: DecMem1 %x give-back (%s) not confirmed in 2 s: restart before Canon RAW processing", a[0], when);
    }
    else if (ch_dmlog <= 3)
        dbg("crxhw: DecMem1 %x given back (%s); bitmap %x %x", a[0], when, MEM(CH_BITMAP), MEM(CH_BITMAP + 4));
    return to ? -1 : 0;
}

static void ch_dm_parked_check(void)
{
    if (!ch_dmparked || !ch_dmn) return;
    ch_dmparked = 0;
    dbg("crxhw: the parked DecMem1 request was granted late (%x): giving it back", ch_dma);
    ch_dm = ch_dma;
    ch_dm_give("late grant");
}

/* everything a frame holds goes: shoot memory, the row buffer, DecMem1 and Mem1Place back to Canon */
static void ch_free(const char *when)
{
    if (ch_O) shoot_free_suite(ch_O);
    if (ch_S) shoot_free_suite(ch_S);
    ch_O = ch_S = 0;
    ch_out = 0;
    if (ch_rowbuf) { fos_port_free(ch_rowbuf); ch_rowbuf = 0; }
    if (ch_dm) ch_dm_give(when);
    if (ch_mem1) { uint32_t a = ch_mem1; ch_mem1 = 0; ch_mem_give(a, when); }
}

/* the full raw into Canon's develop buffer: the common gates passed (ch_decode) */
static int ch_full(void *f, unsigned off, unsigned len, const uint8_t *cmp1, int cmp1_len, uint32_t m, uint32_t c,
                   int *read_ms, int *dec_us, char *why, int why_size)
{
#define CH_NO(...) do { snprintf(why, why_size, __VA_ARGS__); goto no; } while (0)
    uint32_t st = MEM(m + 0x10), sbuf = 0;
    if (ch_nomem1) { snprintf(why, why_size, "Canon's develop buffer not asked again: restart"); return -1; }
    if (len < (1 << 20) || len > CH_DM_SIZE - 16384) { snprintf(why, why_size, "sample of %d B", (int) len); return -1; }
    if (MEM(m + 0x58) != CH_FW) { snprintf(why, why_size, "width table %d", MEM(m + 0x58)); return -1; }
    if (MEM(m + 0x118) || MEM(st + 0x1C)) { snprintf(why, why_size, "decoder busy"); return -1; }
    if (!MEM(m + 0x13C) && MEM(c + 8) + MEM(c + 0xC) - MEM(c + 0x14) < 0x2000) { snprintf(why, why_size, "codec work area nearly full"); return -1; }
    if (!f) { snprintf(why, why_size, "no file"); return -1; }
    if (ch_mem_gates(why, why_size) < 0) return -1;         /* before reading 33 MB for nothing */
    if (!ch_msem) ch_msem = create_named_semaphore("fos_mem1", 0);
    if (!ch_msem) { snprintf(why, why_size, "no semaphore"); return -1; }

    uint32_t slen = (len + 4095) & ~4095;
    if (!(ch_S = ch_alloc(slen + 4096, &sbuf)))
    {
        /* bigger than any piece of shoot memory (32 MB): Canon's decode memory DecMem1, if SRM grants it at once */
        char w2[64];
        if (ch_dm_take(slen + 4096, w2, sizeof(w2)) < 0) CH_NO("no %d KB for the sample; DecMem1: %s", (int) (slen >> 10), w2);
        sbuf = ch_dm;
    }
    uint32_t cbuf = sbuf + slen;
    /* no dirty cached line over the sample: written back later, it would land on what the card's DMA put there */
    int t = get_ms_clock();
    for (uint32_t o = 0; o < slen + 4096; o += 256 * 1024)
    {
        ch_dcache_ci((uint32_t) CACHEABLE(sbuf) + o, MIN(256 * 1024, slen + 4096 - o));
        ch_tick(&t);
    }
    if (ch_tries < 3 || (ch_dm && ch_dmlog <= 3))
        dbg("crxhw: full raw: sample %d B to %x (%s); reading", (int) len, sbuf, ch_dm ? "DecMem1" : "shoot memory");
    /* the sample, by DMA into the uncached buffer, 4 MB at a time, from the frame's own open file (the darkroom
     * seeks before its next read); the CMP1 beside it */
    int t0 = get_ms_clock();
    uint32_t got = 0;
    if (FIO_SeekSkipFile(f, off, SEEK_SET) == (int) off)
        while (got < len)
        {
            uint32_t k = MIN(len - got, 4 << 20);
            if (FIO_ReadFile(f, (void *) (sbuf + got), k) != (int) k) break;
            got += k;
            ch_tick(&t);
        }
    *read_ms = get_ms_clock() - t0;
    if (got != len) CH_NO("read %d of %d B", (int) got, (int) len);
    for (int i = 0; i < cmp1_len; i++) ((volatile uint8_t *) cbuf)[i] = cmp1[i];
    /* the output: Canon's develop buffer, asked for only now (held as briefly as can be) */
    if (ch_mem_take(why, why_size) < 0) goto no;
    /* busy again? (Canon's playback may have started one meanwhile) */
    if (MEM(m + 0x118) || MEM(st + 0x1C)) CH_NO("decoder busy");
    if (ch_tries < 3) dbg("crxhw: full raw read in %d ms; Canon's decoder starts (init %d, work %x of %x+%x)", *read_ms,
                          MEM(m + 0x13C), MEM(c + 0x14), MEM(c + 8), MEM(c + 0xC));
    ch_tries++;
    while (take_semaphore(ch_sem, 1) == 0) ;
    ch_n = 0;
    uint64_t u0 = get_us_clock();
    int rc = CH_START_INNER((void *) sbuf, len, (void *) ch_mem1, CH_FPX, 0, 0, (void *) cbuf, cmp1_len, ch_cb, (void *) 0xF05, 0, 0);
    if (rc & 1) CH_NO("start refused (%d)", rc);
    if (take_semaphore(ch_sem, 3000) != 0)          /* > algsmgr's own 1000 ms timer */
    {
        ch_dead = 1; ch_nomem1 = 1;
        if (ch_dm) ch_nodm = 1;
        dbg("crxhw: full raw: no callback in 3 s: Mem1Place %x kept, sample left alone%s: restart before Canon RAW processing", ch_mem1,
            ch_dm ? " (DecMem1 kept)" : "");
        ch_S = 0; ch_mem1 = 0; ch_dm = 0;           /* leaked: the engine may still write them */
        snprintf(why, why_size, "no callback in 3 s: restart the camera");
        return -1;
    }
    *dec_us = (int) (ch_t - u0);
    if (ch_a != ch_mem1 || ch_b != CH_FCB) CH_NO("error callback %x %d", ch_a, ch_b);
    /* decoded: the sample's memory goes now, before the darkroom takes the big print's */
    if (ch_S) { shoot_free_suite(ch_S); ch_S = 0; }
    if (ch_dm) ch_dm_give("decoded");
    if (!(ch_rowbuf = fos_port_alloc(CH_FPITCH))) CH_NO("no memory for a row");
    ch_rows = 0; ch_copy_us = 0;
    return 0;
no:
    msleep(10);
    ch_free("not decoded");
    return -1;
#undef CH_NO
}

static int ch_decode(void *f, unsigned off, unsigned len, const uint8_t *cmp1, int cmp1_len, int w, int h,
                     int *read_ms, int *dec_us, char *why, int why_size)
{
#define CH_NO(...) do { snprintf(why, why_size, __VA_ARGS__); goto no; } while (0)
    uint32_t sbuf = 0, obuf = 0;
    ch_parked_check();
    if (ch_nohw) { snprintf(why, why_size, "off, " NOHWDEC_FILE); return -1; }
    if (ch_dead) { snprintf(why, why_size, "it timed out earlier: restart the camera"); return -1; }
    if (ch_S || ch_O || ch_mem1 || ch_dm) { snprintf(why, why_size, "still holding a frame"); return -1; }
    /* the CMP1: the R's small or full raw exactly (its width picks the decoder; another asserts) */
    const int full = w == CH_FW && h == CH_FH;
    if (!full && (w != CH_W || h != CH_H))
    { snprintf(why, why_size, "not the R's small or full raw"); return -1; }
    if (cmp1_len < 32 || cmp1_len > 64 || ch_be32(cmp1 + 8) != (uint32_t) w || ch_be32(cmp1 + 12) != (uint32_t) h
        || cmp1[0x18] != 14 || cmp1[0x19] >> 4 != 4 || (cmp1[0x1A] & 0xF))
    { snprintf(why, why_size, full ? "not the R's full raw" : "not the R's small raw"); return -1; }
    uint32_t m = MEM(CH_MGR), c = MEM(CH_CTX);
    if (!ch_ram(m) || !ch_ram(c) || !ch_ram(MEM(m + 0x10))) { snprintf(why, why_size, "no algsmgr (%x %x)", m, c); return -1; }
    if (!ch_sem) ch_sem = create_named_semaphore("fos_crxhw", 0);
    if (!ch_sem) { snprintf(why, why_size, "no semaphore"); return -1; }
    if (full) return ch_full(f, off, len, cmp1, cmp1_len, m, c, read_ms, dec_us, why, why_size);

    if (len < 4096 || len > (8 << 20)) { snprintf(why, why_size, "sample of %d B", (int) len); return -1; }
    uint32_t st = MEM(m + 0x10);
    if (MEM(m + 0x5C) != CH_W || MEM(m + 0x58) == CH_W) { snprintf(why, why_size, "width table %d %d", MEM(m + 0x58), MEM(m + 0x5C)); return -1; }
    if (MEM(m + 0x118) || MEM(st + 0x1C)) { snprintf(why, why_size, "decoder busy"); return -1; }
    if (!MEM(m + 0x140) && MEM(c + 8) + MEM(c + 0xC) - MEM(c + 0x14) < 0x2000) { snprintf(why, why_size, "codec work area nearly full"); return -1; }
    while (take_semaphore(ch_sem, 1) == 0) ;

    uint32_t slen = (len + 4095) & ~4095;
    if (!(ch_S = ch_alloc(slen + 4096, &sbuf))) CH_NO("no %d KB for the sample", (int) (slen >> 10));
    if (!(ch_O = ch_alloc(CH_OUT, &obuf))) CH_NO("no %d KB for the output", (int) (CH_OUT >> 10));
    uint32_t cbuf = sbuf + slen;
    /* the sample, by DMA into the uncached buffer, from the frame's own open file (the darkroom seeks before
     * its next read); the CMP1 beside it */
    if (ch_tries < 3) dbg("crxhw: sample %d B to %x, output %d B to %x; reading", (int) len, sbuf, CH_OUT, obuf);
    int t0 = get_ms_clock(), got = -1;
    if (!f) CH_NO("no file");
    if (FIO_SeekSkipFile(f, off, SEEK_SET) == (int) off) got = FIO_ReadFile(f, (void *) sbuf, len);
    *read_ms = get_ms_clock() - t0;
    if (got != (int) len) CH_NO("read %d of %d B", got, (int) len);
    for (int i = 0; i < cmp1_len; i++) ((volatile uint8_t *) cbuf)[i] = cmp1[i];
    /* no dirty cached lines over the output: the engine's DMA writes under them (yields between pieces) */
    for (uint32_t o = 0; o < CH_OUT; o += 256 * 1024)
    {
        ch_dcache_ci((uint32_t) CACHEABLE(obuf) + o, MIN(256 * 1024, CH_OUT - o));
        fos_port_yield();
    }
    /* busy again? (Canon's playback may have started one meanwhile) */
    if (MEM(m + 0x118) || MEM(st + 0x1C)) CH_NO("decoder busy");
    if (ch_tries < 3) dbg("crxhw: read in %d ms; Canon's decoder starts (init %d, work %x of %x+%x)", *read_ms,
                          MEM(m + 0x140), MEM(c + 0x14), MEM(c + 8), MEM(c + 0xC));
    ch_tries++;
    ch_n = 0;
    uint64_t u0 = get_us_clock();
    int rc = CH_START_INNER((void *) sbuf, len, (void *) obuf, CH_W, 0, 0, (void *) cbuf, cmp1_len, ch_cb, (void *) 0xF05, 0, 0);
    if (rc & 1) CH_NO("start refused (%d)", rc);
    if (take_semaphore(ch_sem, 3000) != 0)          /* > algsmgr's own 1000 ms timer */
    {
        ch_dead = 1;
        ch_S = ch_O = 0;                            /* leaked: the engine may still write them */
        snprintf(why, why_size, "no callback in 3 s: memory left alone, not asked again");
        return -1;
    }
    *dec_us = (int) (ch_t - u0);
    if (ch_a != obuf || ch_b != CH_OUT) CH_NO("error callback %x %d", ch_a, ch_b);
    ch_out = (uint32_t) CACHEABLE(obuf);
    return 0;
no:
    msleep(10);
    ch_free("not decoded");
    return -1;
#undef CH_NO
}

static int ch_row(int y, uint16_t *out)
{
    if (ch_mem1 && ch_rowbuf)
    {
        /* the full raw: row y out of Canon's develop buffer, 32-bit word reads only (no bytes, no memcpy there) */
        if (y < 0 || y >= CH_FH) return -1;
        uint64_t t = get_us_clock();
        const volatile uint32_t *s = (const volatile uint32_t *) (ch_mem1 + (uint32_t) y * CH_FPITCH);
        uint32_t *d = ch_rowbuf;
        int i = 0;
        for (; i + 4 <= CH_FPITCH / 4; i += 4)
        {
            uint32_t a0 = s[i], a1 = s[i + 1], a2 = s[i + 2], a3 = s[i + 3];
            d[i] = a0; d[i + 1] = a1; d[i + 2] = a2; d[i + 3] = a3;
        }
        for (; i < CH_FPITCH / 4; i++) d[i] = s[i];
        ch_copy_us += (int) (get_us_clock() - t);
        ch_rows++;
        fos_dev_unpack14((const uint8_t *) ch_rowbuf, out, CH_FW);
        return 0;
    }
    if (!ch_out || y < 0 || y >= CH_H) return -1;
    uint32_t a = ch_out + y * CH_PITCH;
    ch_dcache_ci(a, CH_PITCH);
    fos_dev_unpack14((const uint8_t *) a, out, CH_W);
    return 0;
}

static void ch_release(void)
{
    if (ch_mem1 && ch_mlog <= 3)
    {
        int ms = ch_copy_us / 1000, kb = ch_rows * (CH_FPITCH / 4) / 256;
        dbg("crxhw: full raw: %d rows copied out of Mem1Place in %d ms (%d KB/s)", ch_rows, ms, ms ? kb * 1000 / ms : 0);
    }
    ch_free(ch_rows >= CH_FH ? "frame done" : "frame stopped");
}

static const struct fos_crxhw ch_crxhw = { ch_decode, ch_row, ch_release };

int fos_port_small_raw(void) { return !ch_nosmall; }

static void ch_switches(void)
{
    uint32_t size = 0;
    ch_nohw = FIO_GetFileSize(NOHWDEC_FILE, &size) == 0;
    ch_nosmall = FIO_GetFileSize(NOSMALL_FILE, &size) == 0;
    ch_dmoff = FIO_GetFileSize(NODECMEM_FILE, &size) == 0;
    fos_dev_crxhw(&ch_crxhw);
    ch_parked_check();
    if (ch_dsem) ch_dm_parked_check();
    dbg("darkroom: Small prints from %s%s", ch_nosmall ? "the full raw (" NOSMALL_FILE ")" : "the CR3's small raw, by ",
        ch_nosmall ? "" : ch_dead ? "M-Film's decoder (Canon's timed out this boot)"
                        : ch_nohw ? "M-Film's decoder (" NOHWDEC_FILE ")" : "Canon's decoder");
    dbg("darkroom: Medium and Large prints from the full raw, by %s",
        ch_nohw ? "M-Film's decoder (" NOHWDEC_FILE ")" : ch_dead ? "M-Film's decoder (Canon's timed out this boot)"
        : ch_nomem1 ? "M-Film's decoder (Canon's develop buffer: restart the camera)" : "Canon's decoder, into Canon's develop buffer");
    if (!ch_nohw && !ch_dead && !ch_nomem1)
        dbg("darkroom: full-raw samples over 32 MB: %s", ch_dmoff ? "M-Film's decoder (" NODECMEM_FILE ")"
            : ch_nodm ? "M-Film's decoder (Canon's decode memory: restart the camera)"
            : "read into Canon's decode memory DecMem1 (eosr.36, not camera-proven)");
}
#endif

static void dev_prio_read()
{
    int size = 0, found = 0;
    char num[24] = "";
    char *t = (char *) read_entire_file(DEV_PRIO_FILE, &size);
    dev_prio = DEV_PRIO_DEFAULT;
    if (t)
    {
        found = size > 0;
        memcpy(num, t, size < 23 ? (size > 0 ? size : 0) : 23);
        fio_free(t);
    }
    if (found)
    {
        char *rest = 0;
        dev_prio = (int) strtol(num, &rest, 0);
        if (rest && *rest) fos_crx_set_buf_kb((int) strtol(rest, 0, 0));    /* "0x12 128": and the CR3 reads' size in KB */
        if (dev_prio != 0 && (dev_prio < 0x10 || dev_prio > 0x19)) dev_prio = DEV_PRIO_DEFAULT;
    }
    dbg("darkroom: develops in a task of priority %#x (%s)", dev_prio, found ? DEV_PRIO_FILE : "the default");
#ifdef CONFIG_R
    ch_switches();
#endif
    findfile_log("darkroom");
}

static uint32_t *bench_w;
static void bench_task(void *arg)
{
    bench_run((const char *) arg, 0, bench_w, 16384);
}

static void mem_bench()
{
    static int done = 0;
    if (done) return;
    done = 1;
    uint32_t *w = tmp_malloc(64 * 1024);
    dbg("membench: module code at %x (fos_port_alloc), block at %x", (uint32_t) (uintptr_t) fos_port_alloc, (uint32_t) (uintptr_t) w);
    if (!w) return;
    memset(w, 1, 64 * 1024);
    bench_w = w;
    bench_run("register loop, 2000 iterations a slice", 0, w, 16384);
    bench_run("4 KB loop, 2000 iterations a slice", 1, w, 1024);
    bench_run("64 KB loop, 2000 iterations a slice", 1, w, 16384);
    bench_run("memcpy of 32 KB a slice", 2, w, 16384);
    /* is the data cache working? 2000 reads / read-modify-writes of a 4 KB and a 64 KB block, in the cached alias
     * (the address malloc gave) and the uncached one: a cache hit is a few ns, a memory access ~100 */
    bench_run("2000 reads of 4 KB, cached", 3, w, 1024);
    bench_run("2000 reads of 64 KB, cached", 3, w, 16384);
    bench_run("2000 reads of 4 KB, uncached", 3, (uint32_t *) UNCACHEABLE(w), 1024);
    bench_run("2000 read-modify-writes of 4 KB, cached", 4, w, 1024);
    bench_run("2000 read-modify-writes of 4 KB, uncached", 4, (uint32_t *) UNCACHEABLE(w), 1024);
    /* the same register loop in tasks of higher priority: which of them Canon's tasks no longer hold up */
    /* (not below 0x10: eosr.15 froze the camera at 0x0a, after 0x0e and 0x0c had run) */
    static const int prios[] = { 0x18, 0x16, 0x14, 0x12, 0x10 };
    static char what[5][48];
    for (int i = 0; i < 5; i++)
    {
        snprintf(what[i], sizeof(what[i]), "register loop at priority %#x", prios[i]);
        run_at(prios[i], bench_task, what[i]);
    }
    tmp_free(w);
}

/* ---- a block freed twice (eosr.37): eosr.36 left one ML ASSERT on the camera (mem.c memcheck_remove, task film_dev,
 * roll 030 frame 10; ML refused the second free, the prints were whole), with no caller in it. Now the port's frees
 * look at Magic Lantern's header first: a block already freed is logged with who freed it before and whose it was
 * (fos_mguard.h) and left alone, so there is no ASSERT and no ML console over the screen. */
#define MG_CACHEABLE(p) CACHEABLE(p)
#define MG_UNCACHEABLE(p) UNCACHEABLE(p)
#include "fos_mguard.h"
static int mg_reports;
static int disp_changes, disp_last_ms;          /* display_watch: for the double free's lines */

void fos_port_free(void *p);

static void mg_task(const struct mg_ev *e, char *s, int n)
{
    if (e) snprintf(s, n, "%x (fos_port_free %d), task %s, %d ms ago", (uint32_t) e->caller,
                    (int) (e->caller - (uintptr_t) &fos_port_free), e->task ? e->task : "?", get_ms_clock() - e->ms);
    else snprintf(s, n, "not in M-Film's last %d allocations and frees", MG_HIST);
}

static void port_free(void *p, void *caller)
{
    if (!p) return;
    if (mg_freed(p))
    {
        if (mg_reports++ < 10)
        {
            char a[96];
            dbg("mem: double free of %x from %x (task %s), skipped; fos_port_free at %x", (uint32_t) (uintptr_t) p,
                (uint32_t) (uintptr_t) caller, get_current_task_name(), (uint32_t) (uintptr_t) &fos_port_free);
            mg_task(mg_find(p, 1), a, sizeof(a));
            dbg("mem: %x freed before by %s", (uint32_t) (uintptr_t) p, a);
            const struct mg_ev *al = mg_find(p, 0);
            mg_task(al, a, sizeof(a));
            dbg("mem: %x allocated (%d B) by %s; display changes so far %d, the last %d ms ago", (uint32_t) (uintptr_t) p,
                al ? al->size : -1, a, disp_changes, disp_changes ? get_ms_clock() - disp_last_ms : -1);
        }
        return;
    }
    mg_note(p, caller, get_current_task_name(), get_ms_clock(), -1);
    free(p);
}

void *fos_port_alloc(int size)
{
    void *p = tmp_malloc(size);
    if (!p) dbg("alloc: %d bytes failed", size);
    mg_note(p, __builtin_return_address(0), get_current_task_name(), get_ms_clock(), size);
    return p;
}

/* free memory, for the darkroom's breadcrumbs (fos_dev.c) */
void fos_port_memdesc(char *s, int n)
{
    snprintf(s, n, "malloc %d KB, AllocateMemory %d KB", GetFreeMemForMalloc() / 1024, GetFreeMemForAllocateMemory() / 1024);
}

void fos_port_free(void *p)
{
    port_free(p, __builtin_return_address(0));
}

/* memory that stays, for the chosen language's file: cached, as the fonts' is */
void *fos_port_keep(int size)
{
    void *p = malloc(size);
    if (!p) dbg("keep: %d bytes failed", size);
    mg_note(p, __builtin_return_address(0), get_current_task_name(), get_ms_clock(), size);
    return p;
}

void fos_port_unkeep(void *p)
{
    port_free(p, __builtin_return_address(0));
}

void fos_port_roll(struct fos_roll *r)
{
    if (roll_loaded && !recent_valid)
    {
        update_log_path();
        read_back_log();
    }
    memset(r, 0, sizeof(*r));
    r->loaded = roll_loaded;
    r->number = roll_number;
    r->film = COERCE(roll_film, 0, fos_nfilms - 1);
    r->exposures = roll_exposures;
    r->shot = frames_shot;
    r->need_wind = need_wind;
    snprintf(r->loaded_at, sizeof(r->loaded_at), "%s", loaded_at);
    r->nrecent = nrecent;
    for (int i = 0; i < nrecent && i < FOS_RECENT; i++)
    {
        r->recent[i].no = recent[i].no;
        memcpy(r->recent[i].time, recent[i].time, sizeof(r->recent[i].time));
        memcpy(r->recent[i].fstop, recent[i].fstop, sizeof(r->recent[i].fstop));
    }
}

/* Screen orientation on the swivel screens (60D, 600D, 650D, 700D, 70D, #49).
 * Canon turns the whole screen, its own and ours, by the hinge's switch. A
 * broken switch leaves it the wrong way round, and Canon's menu has nothing
 * to set it by hand; ML's Display menu does it once, until the switch says
 * otherwise. With an orientation set here, Canon's NormalDisplay /
 * ReverseDisplay / MirrorDisplay put it back whenever the camera changes it
 * (Canon's 0 normal, 1 reverse, 2 mirror, as in ML's display_orientation_toggle).
 * Back on Auto, the screen goes back to the way Canon last turned it. */
#if defined(CONFIG_VARIANGLE_DISPLAY) && defined(DISPLAY_ORIENTATION)
#define CAN_FLIP 1
extern void NormalDisplay();
extern void ReverseDisplay();
extern void MirrorDisplay();

static void flip_to(int o)
{
    if (o == 0) NormalDisplay();
    else if (o == 1) ReverseDisplay();
    else MirrorDisplay();
}

static void flip_step(int now_please)
{
    static int canon_had = -1, we_set = -1, last = 0, times = 0;
    if (!DISPLAY_IS_ON) return;
    int o = DISPLAY_ORIENTATION;
    if (o < 0 || o > 2) return;
    if (!scr_flip)
    {
        /* back to Auto: the way Canon last turned it */
        if (canon_had >= 0 && o != canon_had) flip_to(canon_had);
        canon_had = we_set = -1;
        return;
    }
    int want = COERCE(scr_flip - 1, 0, 2);
    if (o == want) return;
    int now = get_ms_clock();
    if (!now_please && last && now - last < 300) return;   /* give Canon's change time to land */
    last = now ? now : 1;
    /* not the way we last set it: Canon turned it, and that is the hinge's
     * latest word (the first time, its word from before). Auto goes back to that */
    if (o != we_set) canon_had = o;
    if (times++ < 20) dbg("screen: orientation %d (Canon's %d), set %d", o, canon_had, want);
    we_set = want;
    flip_to(want);
}
#else
#define CAN_FLIP 0
static void flip_step(int now_please) { (void) now_please; }
#endif

static int *setting_var(int s)
{
    switch (s)
    {
        case FS_HUD:        return &hud_enabled;
        case FS_LEDS:       return &leds_on_half;
        case FS_FOCUS:      return &focus_screen;
        case FS_WIND:       return &wind_mode;
        case FS_APKEYS:     return &aperture_keys;
        case FS_LENS_WIDE:  return &lens_widest;
        case FS_FSTOP:      return &manual_fstop;
        case FS_STARTUP:    return &startup_picker;
        case FS_PLAYLOCK:   return &play_lock;
        case FS_WIFI:       return &wifi_prints;
        case FS_BOOTANIM:   return &boot_anim;
        case FS_DEBUG:      return &debug_log;
        case FS_MODE:       return &film_mode;
        case FS_FILM:       return &film_sel;
        case FS_EXP:        return &exp_sel;
        case FS_SCR_STD:    return &scr_std;
        case FS_SCR_SAT:    return &scr_sat;
        case FS_SCR_WARM:   return &scr_warm;
        case FS_SCR_BRIGHT: return &scr_bright;
        case FS_SCR_FLIP:   return &scr_flip;
        case FS_EXPSIM:     return &expsim_set;
        case FS_HUD_STYLE:  return &hud_style;
        case FS_HUD_BATT:   return &hud_batt;
        case FS_SIZE:       return &print_size;
        case FS_STAMP:      return &date_stamp;
        case FS_RECENT:     return &recent_films;
        case FS_ISO_LOCK:   return &iso_lock;
        case FS_FAV:        return &fav_films;
        case FS_FAV2:       return &fav_fifth;
        case FS_FADE:       return &page_fade;
        case FS_CANON_OFF:  return &canon_hidden;
        case FS_LANG:       return &lang_set;
    }
    return 0;
}

/* The language of Canon's own menu, for Settings > Language: Auto. Canon keeps it in a property that
 * Magic Lantern names and nothing in it reads; which number is which language is not known yet, so
 * this only writes the number in the log (the handler is heard only in a build whose film OS is in
 * autoexec.bin), and Auto is English until the numbers are. */
#ifdef FEATURE_FILMOS_CORE
static int canon_lang = -1;
PROP_HANDLER(PROP_LANGUAGE)
{
    canon_lang = buf[0];
}
#else
#define canon_lang (-1)
#endif

static int cam_lang()
{
    static int said = -2;
    if (canon_lang != said)
    {
        said = canon_lang;
        dbg("language: Canon's menu language is %d", canon_lang);
    }
    return -1;
}

int fos_port_get(int s)
{
    int *v = setting_var(s);
    if (s == FS_FSTOP) return current_fstop();
    if (s == FS_SCR_FLIP && !CAN_FLIP) return -1;
    if (s == FS_EXPSIM) return expsim_get();
    if (s == FS_FLASH) return flash_get();
    if (s == FS_CAM_LANG) return cam_lang();
#ifndef CONFIG_PROP_REQUEST_CHANGE
    if (s == FS_ISO_LOCK) return -1;                    /* the 1300D: Magic Lantern can't set the ISO */
#endif
    if (s == FS_WIND) return wind_mode ? 1 : 0;
    if (s == FS_HUD_STYLE) return COERCE(hud_style, 0, FOS_HUD_STYLES - 1);
    if (s == FS_SIZE) return COERCE(print_size, 0, FOS_SIZES - 1);
    if (s == FS_CANON_OFF && !FOS_LV_ONLY) return -1;   /* a DSLR always holds Canon's screen under ours */
    return v ? *v : 0;
}

void fos_port_set(int s, int value)
{
    int *v = setting_var(s);
    if (v) *v = value;
    hud_dirty = 1;
    if (s == FS_SCR_FLIP) flip_step(1);
    if (s == FS_EXPSIM) expsim_due = 1;
    if (s == FS_FLASH) flash_due = value ? 1 : 0;
    /* screen colour: the whole film OS changes at once */
    if (s == FS_SCR_STD || s == FS_SCR_SAT || s == FS_SCR_WARM || s == FS_SCR_BRIGHT)
    {
        palette_ours();
        ui_last_palette = get_ms_clock();
    }
}

/* The screen's backlight to its lowest while the darkroom works by itself
 * (INFO on the developing screen), as Magic Lantern's own power saving dims
 * it in LiveView. It is Canon's LCD brightness setting, which the camera
 * keeps: so what it was goes into a file on the card before it is turned
 * down, and comes back when the film OS closes or, had the camera lost
 * power meanwhile (a battery run flat by a long roll), when it next starts. */
#define DIM_FILE "ML/SETTINGS/FILMDIM.BIN"
static int dim_saved = 0;               /* the brightness from before, 0: not dimmed */
static int dim_which = 0;               /* the screen dimmed: 0 the rear screen (LCD), 1 the R's EVF */
static int dim_check_at = 0;            /* ms when the main loop logs what the camera made of the request */
static int dim_asked = 0;               /* the level asked for then */

/* eosr.39: on the R ML's backlight_level is the wrong property (0x02040000 reads 0 there, so nothing ever dimmed,
 * and ML refuses that write anyway). The R's own (ML core propvalues.c, from Canon's Brightness menu in ROM):
 * 0x80000087 the rear screen 1..7, 0x800000BD the EVF 1..5, 4 bytes each. The screen in use is dimmed: the EVF
 * when the eye sensor has the picture there (DispVram type 0x10), else the rear screen. Other cameras as before. */
static int dim_max(int which) { return which ? 5 : 7; }
static const char *dim_name(int which) { return which ? "EVF" : "rear screen"; }

static int dim_level(int which)
{
#ifdef CONFIG_R
    return (int) (which ? evf_brightness_r : lcd_brightness_r);
#else
    (void) which;
    return backlight_level;
#endif
}

static void dim_set(int which, int level)
{
#ifdef CONFIG_R
    uint32_t v = (uint32_t) level;
    prop_request_change(which ? PROP_EVF_BRIGHTNESS_R : PROP_LCD_BRIGHTNESS_R, &v, 4);
#else
    (void) which;
    set_backlight_level(level);
#endif
}

/* the screen showing the picture now: 0 rear, 1 EVF, -1 neither (HDMI, or not known) */
static int dim_screen_now(int *type)
{
#ifdef CONFIG_R
    int t = DISP_VRAM_STRUCT_PTR ? (int) DV_DISP_TYPE : -1;
    *type = t;
    return t < 0 ? -1 : (t & 0x10) ? 1 : (t & 1) ? 0 : -1;
#else
    *type = 0;
    return 0;
#endif
}

static void screen_dim(int on)
{
    if (on && !dim_saved)
    {
        int type = 0, which = dim_screen_now(&type), level = which < 0 ? 0 : dim_level(which);
        /* every reason it doesn't dim goes in the log (it used to fail silently on the R) */
        if (which < 0) { dbg("screen: not dimmed: the picture is on neither screen (type %x)", type); return; }
        if (level < 1 || level > dim_max(which))
        {
            dbg("screen: not dimmed: %s brightness reads %d, not 1..%d (not delivered?)", dim_name(which), level, dim_max(which));
            return;
        }
        if (level == 1) { dbg("screen: not dimmed: %s brightness is already 1", dim_name(which)); return; }
        uint8_t keep[2] = { (uint8_t) level, (uint8_t) which };
        FILE *f = FIO_CreateFile(DIM_FILE);
        if (!f) { dbg("screen: not dimmed: can't write " DIM_FILE " (nowhere to keep %d)", level); return; }
        FIO_WriteFile(f, keep, 2);
        FIO_CloseFile(f);
        dim_saved = level;
        dim_which = which;
        dim_set(which, 1);
        dim_asked = 1;
        dim_check_at = get_ms_clock() + 700;
        dbg("screen: dimmed: %s brightness %d -> 1 (type %x)", dim_name(which), dim_saved, type);
    }
    else if (on)
        dbg("screen: not dimmed: already dimmed (%s from %d)", dim_name(dim_which), dim_saved);
    else if (dim_saved)
    {
        int level = COERCE(dim_saved, 1, dim_max(dim_which));
        dim_set(dim_which, level);
        dim_asked = level;
        dim_check_at = get_ms_clock() + 700;
        /* switching off: Canon may keep its settings before the request lands, so the file stays for the next
         * start to check (screen_dim_recover writes the level again only if it didn't) */
        if (!ml_shutdown_requested) FIO_RemoveFile(DIM_FILE);
        dbg("screen: brightness back: %s %d%s", dim_name(dim_which), level, ml_shutdown_requested ? " (switching off: " DIM_FILE " kept)" : "");
        dim_saved = 0;
    }
}

/* from the main loop: what the camera made of the last request */
static void screen_dim_check()
{
    if (!dim_check_at || get_ms_clock() - dim_check_at < 0) return;
    dim_check_at = 0;
    int now = dim_level(dim_which);
    dbg("screen: %s brightness now %d (asked %d)%s", dim_name(dim_which), now, dim_asked,
        now == dim_asked ? "" : ": the camera didn't take it");
}

/* at start: the camera went off dimmed. Old files (one byte) are the rear screen's level. */
static void screen_dim_recover()
{
    int size = 0;
    uint8_t *keep = (uint8_t *) read_entire_file(DIM_FILE, &size);
    if (!keep) return;
    int which = size >= 2 && keep[1] == 1 ? 1 : 0;
    int level = size >= 1 ? keep[0] : 0;
    fio_free(keep);
    if (level < 2 || level > dim_max(which)) { FIO_RemoveFile(DIM_FILE); return; }
    int now = dim_level(which);
    if (now < 1 || now > dim_max(which))
    {
        /* not delivered (yet): ML refuses a write to a property it hasn't seen, so the file waits for next time */
        dbg("screen: start: %s brightness reads %d: not put back to %d yet (" DIM_FILE " kept)", dim_name(which), now, level);
        return;
    }
    if (now == level)
    {
        dbg("screen: start: %s brightness already back at %d", dim_name(which), level);
        FIO_RemoveFile(DIM_FILE);
        return;
    }
    dbg("screen: start: the camera went off dimmed (%s %d, was %d)", dim_name(which), now, level);
    dim_saved = level;
    dim_which = which;
    screen_dim(0);
}

void fos_port_action(int action, int a, int b)
{
    switch (action)
    {
        case FA_LOAD:
            if (ROLL_IN_PROGRESS) rewind_roll();
            load_roll(a, fos_exposure_choices[COERCE(b, 0, FOS_NEXP - 1)]);
            ui_after |= AFTER_APPLY;
            break;
        case FA_REWIND:
            rewind_roll();
            break;
        case FA_BUSY:
            if (a && !dev_busy) { save_state("darkroom"); powersave_prohibit(); mem_bench(); dev_prio_read(); }
            if (!a && dev_busy) powersave_permit();
            dev_busy = a;
            dbg("darkroom: %s; memory free: malloc %d KB, AllocateMemory %d KB", a ? "developing" : "done",
                GetFreeMemForMalloc() / 1024, GetFreeMemForAllocateMemory() / 1024);
            break;
        case FA_DIM:
            screen_dim(a);
            break;
        case FA_REAPPLY:
            if (roll_loaded) ui_after |= AFTER_APPLY;
            break;
        case FA_CANON_MENU:
            ui_after |= AFTER_CANON_MENU;
            break;
    }
}

void fos_port_clock(char *buf, int size)
{
    /* screens ask every frame; the RTC is read once a second */
    static char cached[8];
    static int last = -100000;
    int now_ms = get_ms_clock();
    if (now_ms - last > 1000)
    {
        struct tm now;
        LoadCalendarFromRTC(&now);
        snprintf(cached, sizeof(cached), "%02d:%02d", now.tm_hour, now.tm_min);
        last = now_ms;
    }
    snprintf(buf, size, "%s", cached);
}

int fos_port_lens_manual()
{
    return lens_is_manual();
}

const char *fos_port_lens_name()
{
    return lens_info.name[0] ? lens_info.name : "Lens";
}

/* M-Film's version (VERSION at the top of the repository; build_fork.sh writes fos_version.h) */
#if defined(__has_include)
#if __has_include("fos_version.h")
#include "fos_version.h"
#endif
#endif
#ifndef MFILM_VERSION
#define MFILM_VERSION "dev"
#endif

const char *fos_port_model()
{
    /* "Canon EOS 650D": as the camera reports itself */
    return camera_model[0] ? camera_model : "Canon camera";
}

const char *fos_port_version()
{
    return MFILM_VERSION;
}

/* The battery. The LP-E6 cameras' battery reports its charge (Magic Lantern
 * reads it once a second: battery.c); on the others Canon gives the level of
 * its own icon and nothing finer (0 nearly flat, 1 low, more: fine), which
 * Magic Lantern's own LiveView bar draws as 5, 30 and 100 %. */
int fos_port_battery(int *exact)
{
    int bars = battery_level_bars;
    if (exact) *exact = 0;
#ifdef CONFIG_BATTERY_INFO
    int pct = GetBatteryLevel();
    if (pct > 0 && pct <= 100)          /* 0 until the battery has answered */
    {
        if (exact) *exact = 1;
        return pct;
    }
#endif
    return bars == 0 ? 5 : bars == 1 ? 30 : 100;
}


void fos_port_stat(const struct fos_stat *s)
{
    stat_all.frames += s->frames;
    stat_all.draw_ms += s->draw_ms;
    stat_all.present_ms += s->present_ms;
    stat_all.rest_ms += s->rest_ms;
    stat_all.cans_ms += s->cans_ms;
    stat_all.paint_ms += s->paint_ms;
    stat_all.labels += s->labels;
    stat_all.labels_ms += s->labels_ms;
    stat_all.coarse += s->coarse;
    if (s->worst_ms > stat_all.worst_ms) stat_all.worst_ms = s->worst_ms;
    if (s->open_ms) stat_all.open_ms = s->open_ms;
}

/* ---------------------------------------------------------------- viewfinder HUD */

static volatile int hud_showing = 0;    /* HUD drawn on the LiveView screen */

static int hud_visible()
{
    return hud_enabled && roll_loaded && lv && display_idle() && !film_movie_mode() && !ui_running;
}

/* a DSLR shooting through the viewfinder: the back screen shows Canon's
 * settings display, and the top plate (fos_hud_plate) goes over it */
static int plate_visible()
{
    return !FOS_LV_ONLY && hud_enabled && roll_loaded && !lv && display_is_on() && display_idle()
        && !film_movie_mode() && !ui_running;
}

/* Magic Lantern's own LiveView overlays never draw: the film OS (or
 * Canon's clean screen) is all you see */
int filmroll_overlays_active()
{
    return 1;
}

/* the HUD draws with Canon's palette */
static struct fos_hud_palette hud_pal;

static void hud_palette_init()
{
    hud_pal.clear = COLOR_EMPTY;
    hud_pal.black = COLOR_BLACK;
    hud_pal.white = COLOR_WHITE;
    hud_pal.red = COLOR_RED;
    hud_pal.dark_red = COLOR_DARK_RED;
    for (int i = 0; i <= 100; i++)
        hud_pal.gray[i] = COLOR_GRAY(i);
}

/* the shutter speed as the LEDs show it: 1/125 is 125, slow ones keep the " */
static void shutter_led(char *buf, int size)
{
    if (!lens_info.raw_shutter)
    {
        snprintf(buf, size, "--");
        return;
    }
    const char *s = lens_format_shutter(lens_info.raw_shutter);
    int n = 0;
    for (; *s && n < size - 1; s++)
        if ((*s >= '0' && *s <= '9') || *s == '.' || *s == '"')
            buf[n++] = *s;
    buf[n] = 0;
}

static int hud_stale = 0;               /* some rows are stale, nothing else changed: copy just those */

#if !FOS_LV_ONLY
/* On a DSLR the HUD and the plate are put together off-screen, a band of
 * rows at a time, and only the rows that differ from what is on the screen
 * go to it. Drawn straight onto the screen, each redraw showed for a moment
 * what it starts with: the plate's black, then its digits, the HUD's strip
 * without its scale. The plate was redrawn so every 400 ms for its blink,
 * and on each of Canon's overdraws: the meter and the settings flickering
 * to black and back (#44, #64). Rows Canon drew over, or that were wiped,
 * are stale: they go to the screen whatever their sum. The EOS M draws its
 * HUD straight onto the screen as before: its boot memory is short
 * (MEMORY.md), and no flicker has been reported there. */
#define BAND 48                         /* rows at a time: 34 KB, from malloc the first time */
static uint8_t *band;
static uint32_t *put_sum;               /* each row as we last put it on the screen, all its pixels (in band's block) */
static uint8_t *stale;                  /* a bit a row (in band's block) */

static void hud_all_stale()
{
    if (stale) memset(stale, 0xFF, FOS_H / 8);
}

/* the pixels of a row in [x0, x1) pairs, to tell when it changed */
static uint32_t span_sum(const uint8_t *row, const int *x, int n)
{
    uint32_t a = 1, b = 0;
    for (int i = 0; i < n; i += 2)
    {
        int j = x[i], end = x[i + 1];
        for (; j < end && (j & 3); j++) { a += row[j]; b += a; }
        for (; j + 4 <= end; j += 4) { a += *(const uint32_t *) (row + j); b += a; }
        for (; j < end; j++) { a += row[j]; b += a; }
    }
    return a ^ (b << 16) ^ (b >> 16);
}

/* What Canon drew on LiveView while it had let go of its screen, wiped
 * around the HUD: its own parts stay as they are and go back from band
 * (all stale). clrscr() would show LiveView without the HUD until then,
 * and on the 50D that came ten times a second: in LiveView with Canon's
 * display not the clean one, ML's own kill-flicker gives Canon its screen
 * back every 100 ms (powersave.c), and hud_step takes it again. */
static void hud_wipe_around()
{
    uint8_t *vram = bmp_vram();
    if (!vram) return;
    if (!band) { clrscr(); return; }        /* drawn straight onto the screen anyway */
    for (int y = 0; y < FOS_H; y++)
    {
        int x[4], n = fos_hud_spans(COERCE(hud_style, 0, FOS_HUD_STYLES - 1), y, x), at = 0;
        uint8_t *row = vram + y * BMPPITCH;
        for (int i = 0; i < n; i += 2)
        {
            if (x[i] > at) memset(row + at, hud_pal.clear, x[i] - at);
            at = x[i + 1];
        }
        if (at < FOS_W) memset(row + at, hud_pal.clear, FOS_W - at);
    }
}
#else
static void hud_all_stale() {}
static void hud_wipe_around() { clrscr(); }     /* drawn straight onto the screen: all of it again (hud_dirty) */
#endif

/* The HUD (plate 0) or the plate onto the screen: the rows that changed and
 * the stale ones, or every row (all). only_stale: nothing on it changed, so
 * only the bands with stale rows need putting together. Returns how many
 * rows it copied, -1 if it drew straight onto the screen (no memory). */
static int hud_put(const struct fos_hud *h, int plate, int all, int only_stale)
{
    uint8_t *vram = bmp_vram();
    if (!vram) return 0;
#if FOS_LV_ONLY
    (void) plate; (void) all; (void) only_stale;
    fos_hud_draw(vram, BMPPITCH, h, &hud_pal);
    FOS_PUSH();
    return -1;
#else
    static int no_band = 0;
    if (!band && !no_band)
    {
        band = malloc(BAND * FOS_W + FOS_H * sizeof(uint32_t) + FOS_H / 8);
        if (band)
        {
            put_sum = (uint32_t *) (band + BAND * FOS_W);
            stale = (uint8_t *) (put_sum + FOS_H);
            hud_all_stale();
        }
        else
        {
            no_band = 1;
            dbg("hud: no memory to put it together off-screen, drawing it straight onto the screen");
        }
    }
    if (!band)
    {
        if (plate) fos_hud_plate(vram, BMPPITCH, h, &hud_pal);
        else fos_hud_draw(vram, BMPPITCH, h, &hud_pal);
        return -1;
    }

    if (vram_moved(vram)) hud_all_stale();
    int copied = 0;
    for (int y0 = 0; y0 < FOS_H; y0 += BAND)
    {
        int n = MIN(BAND, FOS_H - y0);
        if (only_stale && !all)
        {
            int any = 0;
            for (int y = y0; y < y0 + n; y += 8) any |= stale[y >> 3];
            if (!any) continue;
        }
        memset(band, hud_pal.clear, n * FOS_W);
        if (plate) fos_hud_plate_rows(band, FOS_W, y0, n, h, &hud_pal);
        else fos_hud_draw_rows(band, FOS_W, y0, n, h, &hud_pal);
        for (int y = y0; y < y0 + n; y++)
        {
            int x[4] = { 0, FOS_W }, nx = plate ? 2 : fos_hud_spans(h->style, y, x);
            const uint8_t *src = band + (y - y0) * FOS_W;
            uint32_t sum = span_sum(src, x, nx);
            uint8_t bit = 1 << (y & 7);
            if (!all && !(stale[y >> 3] & bit) && sum == put_sum[y]) continue;
            uint8_t *dst = vram + y * BMPPITCH;
            for (int i = 0; i < nx; i += 2)
                memcpy(dst + x[i], src + x[i], x[i + 1] - x[i]);
            put_sum[y] = sum;
            stale[y >> 3] &= ~bit;
            if (plate) shown_sum[y] = row_sum(dst);     /* for the check, as it reads back */
            copied++;
        }
    }
    return copied;
#endif
}

#if !FOS_LV_ONLY
/* The top plate's watchdog (Canon drawing over our screen, above): checked
 * every 50 ms while the plate is up, from hud_step and the main loop. */
static volatile int plate_on_screen = 0;

static void plate_sums()
{
    uint8_t *vram = bmp_vram();
    if (!vram) return;
    for (int y = 0; y < FOS_H; y++)
        shown_sum[y] = row_sum(vram + y * BMPPITCH);
}

/* 1 if Canon drew over the plate: its rows are stale, for hud_step to put back */
static int plate_overdrawn()
{
    static struct overdraw_check check = { .what = "hud: the plate" };
    /* not up, or about to be drawn or put back anyway: the main loop's check
     * between hud_steps calls hud_step, whose own check would otherwise find
     * the same rows again, count them twice and read the screen twice */
    if (!plate_on_screen || hud_dirty || hud_stale) return 0;
    uint8_t *vram = bmp_vram();
    int y0 = 0, y1 = 0;
    if (!vram || !overdrawn(&check, vram, stale, &y0, &y1)) return 0;
    if (stale) hud_stale = 1;
    else hud_dirty = 1;                             /* drawn straight onto the screen: all of it again */
    return 1;
}
#endif

static void hud_draw(int lit, int blink, int plate, int all, int only_stale)
{
    struct fos_hud h;
    memset(&h, 0, sizeof(h));
    h.lit = lit;
    h.blink = blink;
    h.fstop = current_fstop();
    h.widest = lens_is_manual() ? lens_widest : 0;
    if (lit)
    {
        int ev8 = get_ae_value();               /* meter reading, 1/8 EV, + = too bright */
#ifdef FOS_NO_METER
        h.meter = 0;
#elif defined(FOS_LV_METER)
        h.meter = lv_meter_valid;
#else
        h.meter = 1;
#endif
        h.want = h.fstop + (ev8 * 3 + (ev8 >= 0 ? 4 : -4)) / 8;
    }
    shutter_led(h.shutter, sizeof(h.shutter));
    h.frame = frames_shot + 1;
    h.exposures = roll_exposures;
    h.finished = ROLL_FINISHED;
    h.need_wind = need_wind;
    h.focus_screen = focus_screen;
    h.film = fos_films[COERCE(roll_film, 0, fos_nfilms - 1)].name;
    h.iso = fos_films[COERCE(roll_film, 0, fos_nfilms - 1)].box_iso;
    h.style = COERCE(hud_style, 0, FOS_HUD_STYLES - 1);
    h.flash = get_ms_clock() - leds_until < 0;
    h.batt = hud_batt ? fos_port_battery(&h.batt_exact) : -1;
    int put = hud_put(&h, plate, all, only_stale);
#if !FOS_LV_ONLY
    if (put < 0 && plate) plate_sums();
#else
    (void) put;
#endif
}

static void hud_clear()
{
    uint8_t *vram = bmp_vram();
    if (vram)
        fos_hud_clear(vram, BMPPITCH, COERCE(hud_style, 0, FOS_HUD_STYLES - 1), &hud_pal);
    FOS_PUSH();
    hud_all_stale();
}

#ifdef CONFIG_R
/* eosr.39: on the R, Canon's screen is not held by canon_gui_disable_front_buffer() (on DIGIC 8 that is a flag ML
 * keeps for itself, function_overrides.c), so "Hide Canon's graphics" hid nothing: with the HUD up, a half-press or
 * AF-ON brought Canon's exposure readout and icons up over it. On the R the screen is put together from Ximr layers
 * (compositor.c; ROM refreshVrmsSurface 0xE0701F4A -> setXimrParameter 0xE0701CBE turns each layer on or off from
 * VMIX_LayersEnable[] at RAM 0x6F2BC every time Canon draws): layer 0 is Canon's GUI (LiveViewApp: the readout,
 * icons, Q), layer 1 its LiveView AF frame (StartLiveViewAFFrameApp 0xE02E8AC2 turns it on, Stop 0xE02E8A3C off,
 * through 0xE02BEC68; nothing else in the ROM writes the table after VMIX_InitializeScreen set every layer on),
 * ML's own layer comes after them. So while the HUD holds Canon's screen, layer 0 goes off and the AF frame stays.
 * Back on whenever the hold goes (Canon's menu, playback, a button, the film OS, the setting off); RAM only, so a
 * restart has it on whatever happened. */
extern struct MARV *VMIX_Layers[];
extern uint32_t VMIX_LayersEnable[];
extern struct dialog *LiveViewApp_dialog;
static int canon_layer_off = 0;         /* we turned Canon's GUI layer off */
static volatile int hud_key_seen = 0;   /* a button's event code while it was off (handle_filmroll_keys), for the log */

static void canon_layer(int hide, const char *why)
{
    static int refused = 0, again = 0;
    if (hide && !canon_layer_off)
    {
        /* ML draws into Canon's layer when it couldn't make its own: then ours would go too */
        if (!VMIX_Layers[0] || !rgb_vram_info || VMIX_Layers[0] == rgb_vram_info || VMIX_LayersEnable[0] != 1)
        {
            if (refused++ < 3)
                dbg("hud: Canon's graphics not hidden: layer 0 %x (on %d), ours %x", (int) VMIX_Layers[0],
                    (int) VMIX_LayersEnable[0], (int) rgb_vram_info);
            return;
        }
        VMIX_LayersEnable[0] = 0;
        canon_layer_off = 1;
        if (LiveViewApp_dialog) redraw();   /* Canon's LiveView screen again, without it */
        dbg("hud: Canon's graphics hidden (Ximr layer 0 off, %s); its AF frame (layer 1) %s", why,
            VMIX_LayersEnable[1] ? "on" : "off now");
    }
    else if (hide && VMIX_LayersEnable[0] != 0)
    {
        VMIX_LayersEnable[0] = 0;           /* turned on again by someone else: off again */
        if (again++ % 50 == 0) dbg("hud: Canon's graphics layer was on again, off (seen %d times)", again);
    }
    else if (!hide && canon_layer_off)
    {
        if (VMIX_LayersEnable[0] == 0) VMIX_LayersEnable[0] = 1;
        canon_layer_off = 0;
        if (LiveViewApp_dialog) redraw();
        dbg("hud: Canon's graphics back (Ximr layer 0 on, %s)", why);
    }
}

/* the proof for the log: what a half-press, AF-ON or another button found, the first few a boot */
static void canon_layer_log()
{
    static int was_half = 0, halves = 0, keys = 0;
    int half = get_halfshutter_pressed() ? 1 : 0;
    if (half && !was_half && halves < 6)
    {
        halves++;
        dbg("hud: half-press: Canon's graphics %s (layer 0 on %d, AF frame layer 1 on %d), HUD %d",
            canon_layer_off ? "hidden by M-Film" : "not hidden", (int) VMIX_LayersEnable[0], (int) VMIX_LayersEnable[1], hud_showing);
    }
    was_half = half;
    int k = hud_key_seen;
    if (k)
    {
        static int seen[8];
        hud_key_seen = 0;
        int i;
        for (i = 0; i < keys && seen[i] != k; i++) ;
        if (i == keys && keys < 8)          /* each event code once a boot */
        {
            seen[keys++] = k;
            dbg("hud: button %x: Canon's graphics %s (layer 0 on %d, AF frame layer 1 on %d)", k,
                canon_layer_off ? "hidden by M-Film" : "not hidden", (int) VMIX_LayersEnable[0], (int) VMIX_LayersEnable[1]);
        }
    }
}
#endif

/* one HUD refresh; called from the main loop */
static void hud_step()
{
    static int last_sig = -1;
    static int last_all = 0;
    static int drawn = 0;
    static int was_visible = -1;
    static int plate_drawn = 0;

    int plate = plate_visible();
    int visible = hud_visible() || plate;
    if (visible * 2 + plate != was_visible)
    {
        dbg("hud: visible %d plate %d (enabled %d roll %d lv %d movie %d ui %d)",
            visible, plate, hud_enabled, roll_loaded, lv, film_movie_mode(), ui_running);
        was_visible = visible * 2 + plate;
        hud_all_stale();                    /* someone else's screen was there */
    }
    hud_showing = visible;

    /* On a DSLR Canon keeps drawing its own screen (the settings display, or
     * its LiveView overlays) and flipping it over ours: the two flicker in
     * turn, and a change of aperture or shutter brings Canon's back. While the
     * HUD or the plate is up, stop Canon flipping its buffer, as the ML menu
     * does, and wipe what it left. Canon gets the screen back as soon as ours
     * goes (a Canon menu, playback, the display off). The film OS's own pages
     * take the buffer themselves (film_ui_open), and leave it held for ours
     * when they close (film_ui_close). The EOS M does the same where it is
     * asked to (HUD_HOLDS). */
    /* Canon's screen comes back only once ours has been gone a moment: the
     * display isn't idle for a blink while a frame is taken, and giving the
     * screen back then (and taking it again) flashed Canon's screen, and its
     * picture of the frame, over ours (#17). The film OS's pages take the
     * screen at once, and so does anything that isn't a blink. */
    static int canon_held = 0, gone_since = 0;
    if (canon_handover && !ui_running)      /* once the film OS has gone, or the hold would be dropped below */
    {
        canon_handover = 0;
        canon_held = 1;
        dbg("hud: Canon's screen still held from the film OS");
    }
    if (visible && HUD_HOLDS)
    {
        gone_since = 0;
        if (!canon_held)
        {
            canon_gui_disable_front_buffer();
            if (!plate) clrscr();           /* the plate covers all of it */
            canon_held = 1;
            hud_all_stale();
            hud_dirty = 1;
            dbg("hud: Canon's screen held");
        }
        else if (!canon_gui_front_buffer_disabled() && hold_again("hud"))
        {
            /* Canon let go of the hold by itself, and would draw over ours
             * from now on (#64): taken again, and all of ours put back. On a
             * camera that never keeps it (#73) the overdraw check alone puts
             * back what Canon draws, as on 0.1.5. */
            if (!plate) hud_wipe_around();
            hud_all_stale();
            hud_stale = 1;
            hud_dirty |= FOS_LV_ONLY;       /* drawn straight onto the screen there */
        }
    }
    else if (canon_held)
    {
        int now = get_ms_clock();
        if (!gone_since)
        {
            gone_since = now ? now : 1;
            if (!visible) dbg("hud: ours gone, Canon's screen still held (lv %d idle %d on %d gui %d job %d half %d)",
                lv, display_idle(), DISPLAY_IS_ON, CURRENT_GUI_MODE, lens_info.job_state, get_halfshutter_pressed());
        }
        /* and while a frame is being taken and saved (job_state), or just was:
         * the screen comes back to ours by itself, so Canon's needn't show for
         * the second or so in between (#17) */
        int saving = lens_info.job_state != 0;
        int shooting = saving || get_halfshutter_pressed() || now - last_shot_ms < 2500;
        /* a button (Q, MENU, INFO, the dial...) pressed as ours went, or since: that's
         * Canon's screen being asked for, not a blink, so it gets it at once */
        int asked = last_key_ms && last_key_ms - gone_since > -200;
        /* however long that takes: a slow card kept the 6D saving for more than
         * the 4 s this waited at most, and Canon's screen showed until it was
         * done (#17). 20 s at most, should the camera never say it has finished. */
        int longest = saving ? 20000 : 4000;
        int unasked = visible && !HUD_HOLDS;        /* the EOS M's setting turned off */
        if (ui_running || asked || unasked || (now - gone_since > 700 && !shooting) || now - gone_since > longest)
        {
            dbg("hud: Canon's screen given back after %d ms%s", now - gone_since,
                ui_running ? " (to the film OS)" : asked ? " (a button)" : unasked ? " (not hidden any more)" :
                now - gone_since > longest ? " (waited long enough)" : "");
            canon_held = 0;
            gone_since = 0;
            if (!ui_running) { vram_shown = 0; canon_gui_enable_front_buffer(1); }
            if (unasked) hud_dirty = 1;
        }
    }
#ifdef CONFIG_R
    /* the R's Canon GUI layer follows the hold (above); the film OS's pages cover the screen themselves */
    canon_layer(canon_held && !ui_running, "the HUD holds Canon's screen");
    canon_layer_log();
#endif

    /* the plate off (LiveView on, or a Canon menu over it): hand the screen back */
    if (plate_drawn && !plate)
    {
#if !FOS_LV_ONLY
        uint8_t *vram = bmp_vram();
        if (vram && display_idle() && !ui_running) fos_hud_plate_clear(vram, BMPPITCH, &hud_pal);
#endif
        plate_drawn = 0;
#if !FOS_LV_ONLY
        plate_on_screen = 0;
#endif
        hud_all_stale();
        last_sig = -1;
    }

    if (!visible)
    {
        /* HUD switched off or roll rewound: wipe it once we're back on the LiveView screen */
        if (drawn && (!hud_enabled || !roll_loaded) && lv && display_idle() && !ui_running)
        {
            hud_clear();
            drawn = 0;
        }
        last_sig = -1;
        return;
    }
    drawn = 1;
#if !FOS_LV_ONLY
    plate_overdrawn();
#endif

    int now = get_ms_clock();
    /* A dial turned: the readout lights for a moment, as a camera's does when
     * its shutter or aperture is changed. With "LEDs on half-press" it stayed
     * dim until the shutter button was pressed, so a change only showed
     * clearly once a picture was taken (#23).
     * Only for a value the photographer sets (the shutter in M and Tv, the
     * aperture in M and Av), or one that changed as a button or dial was used:
     * the camera's own metering changing them is not a dial. */
    static int seen_shutter = -1, seen_fstop = -1, dial_until = 0;
    int fstop_now = current_fstop();
    int by_hand = last_key_ms && now - last_key_ms < 600;
    int shutter_set = shooting_mode == SHOOTMODE_M || shooting_mode == SHOOTMODE_TV || by_hand;
    int fstop_set = shooting_mode == SHOOTMODE_M || shooting_mode == SHOOTMODE_AV || by_hand;
    if (seen_shutter >= 0 && ((lens_info.raw_shutter != seen_shutter && shutter_set) || (fstop_now != seen_fstop && fstop_set)))
        dial_until = now + 2000;
    seen_shutter = lens_info.raw_shutter;
    seen_fstop = fstop_now;
    int lit = !leds_on_half || get_halfshutter_pressed() || now < leds_until || now - dial_until < 0;
    int blink = (now / 400) % 2;
    int ev8 = lit ? get_ae_value() : 0;

    int sig = lit | blink << 1 | need_wind << 2 | (frames_shot & 0xFF) << 3
            | lens_info.raw_shutter << 11 | (ev8 & 0xFF) << 19 | (current_fstop() & 0x1F) << 27;
    if (now - leds_until < 0) sig ^= 0x400;     /* the clean viewfinder's count goes when this does */

    /* put together on change (the rows that changed go to the screen), the
     * stale rows put back, and every second all of it, to win over Canon's
     * overlays where the check doesn't see them */
    int changed = sig != last_sig || hud_dirty;
    int all = now - last_all > 1000;
    if (changed || all || hud_stale)
    {
        hud_dirty = 0;
        hud_stale = 0;
        last_sig = sig;
        if (all || FOS_LV_ONLY) last_all = now;     /* the EOS M draws all of it each time */
        hud_draw(lit, blink, plate, all, !changed);
        plate_drawn = plate;
#if !FOS_LV_ONLY
        plate_on_screen = plate;
#endif
    }
}

/* ---------------------------------------------------------------- keys */

/* while the film OS is up it gets the dial and the buttons; anything it
 * doesn't use goes on to Canon, like the ML menu does */
static int ui_key(struct event *event, int key)
{
    int dir = 0;
    switch (key)
    {
        case MODULE_KEY_PRESS_HALFSHUTTER:
        case MODULE_KEY_PRESS_FULLSHUTTER:
        case MODULE_KEY_REC:
            ui_abort = 1;               /* back to the camera, ready to shoot */
            return 1;
        case MODULE_KEY_UNPRESS_HALFSHUTTER:
        case MODULE_KEY_UNPRESS_FULLSHUTTER:
            return 1;                   /* Canon must see the shutter let go */

        case MODULE_KEY_WHEEL_LEFT:     dir = FOS_TWO_DIALS ? FK_DIAL_L : FK_WHEEL_L; break;    /* the top dial, or the only one */
        case MODULE_KEY_WHEEL_RIGHT:    dir = FOS_TWO_DIALS ? FK_DIAL_R : FK_WHEEL_R; break;
        case MODULE_KEY_WHEEL_UP:       dir = FK_WHEEL_L; break;
        case MODULE_KEY_WHEEL_DOWN:     dir = FK_WHEEL_R; break;

        case MODULE_KEY_PRESS_LEFT:     keyq_push(FK_LEFT); return 0;
        case MODULE_KEY_PRESS_RIGHT:    keyq_push(FK_RIGHT); return 0;
        case MODULE_KEY_PRESS_UP:       keyq_push(FK_UP); return 0;
        case MODULE_KEY_PRESS_DOWN:     keyq_push(FK_DOWN); return 0;
        case MODULE_KEY_UNPRESS_UDLR:
            keyq_push(FK_RELEASE | FK_LEFT);
            keyq_push(FK_RELEASE | FK_RIGHT);
            keyq_push(FK_RELEASE | FK_UP);
            keyq_push(FK_RELEASE | FK_DOWN);
            return 0;

        case MODULE_KEY_PRESS_SET:
        case MODULE_KEY_Q:
        case MODULE_KEY_JOY_CENTER:     keyq_push(FK_SET); return 0;
        case MODULE_KEY_UNPRESS_SET:    return 0;
        case MODULE_KEY_MENU:           keyq_push(FK_MENU); return 0;
        case MODULE_KEY_INFO:           keyq_push(FK_INFO); return 0;
        case MODULE_KEY_PLAY:           keyq_push(FK_PLAY); return 0;
        case MODULE_KEY_TRASH:
        case MODULE_KEY_TOUCH_2_FINGER: keyq_push(FK_HOME); return 0;

        case 0:
            return 1;                   /* not a button: Canon's business */
        default:
            return 0;
    }

    /* newer firmware may group several wheel clicks into one event */
    int count = MAX(1, MIN(event->arg, 8));
    for (int i = 0; i < count; i++)
        keyq_push(dir);
    return 0;
}

static unsigned int lv_key(unsigned int key)
{
    /* what used to open the Magic Lantern menu opens home instead */
    if (key == MODULE_KEY_TRASH || key == MODULE_KEY_TOUCH_2_FINGER)
    {
        if (shooting_screen())
        {
            dbg("key: home");
            open_ui(FOS_OPEN_HOME);
        }
        return 0;
    }

    /* PLAY: the developed prints, never Canon's playback of what the
     * darkroom hasn't seen yet */
    if (key == MODULE_KEY_PLAY && play_lock && shooting_screen())
    {
        dbg("key: PLAY -> prints");
        open_ui(FOS_OPEN_PRINTS);
        return 0;
    }

    /* only on the plain LiveView screen: never steal keys from Canon's menus or dialogs */
    if (!lv || !roll_loaded || !display_idle())
        return 1;

    if (key == MODULE_KEY_PRESS_HALFSHUTTER || key == MODULE_KEY_UNPRESS_HALFSHUTTER)
        hud_dirty = 1;

    /* aperture ring for manual lenses: the wheel in Av mode (where it has
     * nothing to adjust without a lens), or up/down if the user prefers */
    if (lens_is_manual() && !ROLL_FINISHED)
    {
        int dir = 0;
        if (aperture_keys == 0 && shooting_mode == SHOOTMODE_AV)
            dir = (key == MODULE_KEY_WHEEL_RIGHT) ? 1 : (key == MODULE_KEY_WHEEL_LEFT) ? -1 : 0;
        else if (aperture_keys == 1)
            dir = (key == MODULE_KEY_PRESS_UP) ? 1 : (key == MODULE_KEY_PRESS_DOWN) ? -1 : 0;
        if (dir)
        {
            step_manual_fstop(dir);
            leds_until = get_ms_clock() + 2000;
            hud_dirty = 1;
            return 0;
        }
    }

    if (ROLL_FINISHED)
    {
        if (key == MODULE_KEY_PRESS_SET)
        {
            open_ui(FOS_OPEN_END);
            return 0;
        }
        return 1;
    }

    if (need_wind)
    {
        if (key == MODULE_KEY_PRESS_SET)
        {
            need_wind = 0;
            leds_until = get_ms_clock() + 1500;
            hud_dirty = 1;
            return 0;
        }
    }

    return 1;
}

int handle_filmroll_keys(struct event *event)
{
#ifdef FEATURE_FILMOS_RETRACT
    /* test builds only (retract.c): the power-off request is held there while the lens is pulled in */
    extern int retract_event(struct event *event);
    retract_event(event);
#endif
    int key = module_translate_key(event->param, MODULE_KEY_PORTABLE);
    if (key && key != MODULE_KEY_PRESS_HALFSHUTTER && key != MODULE_KEY_UNPRESS_HALFSHUTTER &&
        key != MODULE_KEY_PRESS_FULLSHUTTER && key != MODULE_KEY_UNPRESS_FULLSHUTTER)
    {
        int now = get_ms_clock();
        last_key_ms = now ? now : 1;
    }
#ifdef CONFIG_R
    if (!ui_running && canon_layer_off && event->param && !hud_key_seen) hud_key_seen = event->param;   /* AF-ON's code, for the log */
#endif
    if (ui_running)
    {
#ifdef BGMT_UNPRESS_LEFT
        /* the EOS M reports each direction's release on its own, and the
         * portable key codes have no name for those */
        switch (event->param)
        {
            case BGMT_UNPRESS_LEFT:  keyq_push(FK_RELEASE | FK_LEFT);  return 0;
            case BGMT_UNPRESS_RIGHT: keyq_push(FK_RELEASE | FK_RIGHT); return 0;
            case BGMT_UNPRESS_UP:    keyq_push(FK_RELEASE | FK_UP);    return 0;
            case BGMT_UNPRESS_DOWN:  keyq_push(FK_RELEASE | FK_DOWN);  return 0;
        }
#endif
        return ui_key(event, key);
    }

    if (!key)
        return 1;

    /* newer firmware may group several wheel clicks into one event */
    int count = 1;
    if (key == MODULE_KEY_WHEEL_LEFT || key == MODULE_KEY_WHEEL_RIGHT)
        count = MAX(1, event->arg);

    int pass = 1;
    for (int i = 0; i < count; i++)
        pass = lv_key(key);
    return pass;
}

/* ---------------------------------------------------------------- the ML menu, replaced */

#ifdef MODULE
int filmroll_menu_requested()
{
    if (shooting_screen())
        open_ui(FOS_OPEN_HOME);
    return 1;
}
#else
void filmroll_menu_requested()
{
    if (shooting_screen())
        open_ui(FOS_OPEN_HOME);
}
#endif

static void filmroll_init()
{
    if (roll_loaded)
        update_log_path();
    fos_ui_init();
    hud_palette_init();
    boot_file = get_shooting_card()->file_number;
    dbg("init: M-Film " MFILM_VERSION ", fork build %s %s, roll %d loaded %d shot %d/%d, startup %d hud %d, file %d (last %d)",
        __DATE__, __TIME__, roll_number, roll_loaded, frames_shot, roll_exposures,
        startup_picker, hud_enabled, boot_file, last_file_number);
}

/* The film OS's fonts are a file on the card (see fos_gfx.h): kept in
 * memory taken after boot, not in autoexec.bin */
static void load_fonts()
{
    int size = 0;
    uint8_t *raw = read_entire_file("ML/DATA/" FOS_FONT_FILE, &size);
    if (!raw)
    {
        dbg("fonts: ML/DATA/%s not found", FOS_FONT_FILE);
        return;
    }
    uint8_t *blob = malloc(size);       /* cached memory, for drawing */
    if (blob)
    {
        memcpy(blob, raw, size);
        if (!fos_fonts_load(blob, size))
        {
            free(blob);
            blob = 0;
        }
    }
    fio_free(raw);
    dbg("fonts: %d bytes, %s", size, blob ? "loaded" : "not usable");
}

/* the films beyond the built-in ones, from the card; the file stays in
 * memory (the films point into it) */
static void load_films()
{
    int size = 0;
    uint8_t *raw = read_entire_file("ML/DATA/" FOS_FILM_FILE, &size);
    if (!raw)
    {
        dbg("films: ML/DATA/%s not found, the built-in ones only", FOS_FILM_FILE);
        return;
    }
    uint8_t *blob = malloc(size);
    if (blob)
    {
        memcpy(blob, raw, size);
        if (!fos_films_load(blob, size))
        {
            free(blob);
            blob = 0;
        }
    }
    fio_free(raw);
#if defined(FEATURE_FILMOS_CORE) && defined(FOS_TRY_LJDEC)
    fos_dev_hwdec(&ljdec);              /* Canon's decoder, tried on the first two frames developed */
#endif
    dbg("films: %d (%d bytes, %s)", fos_nfilms, size, blob ? "loaded" : "not usable");
}

/* the film OS is the camera's start screen */
static void startup_task()
{
    /* wait (up to ~15 s) for ML to finish booting and LiveView to settle */
    for (int i = 0; i < 150; i++)
    {
        if (ml_started && shooting_screen())
            break;
        if (i % 10 == 0 && ml_started)
            DBG_STATE("startup waiting");
        msleep(100);
    }
    msleep(300);

    DBG_STATE("startup check");
    if (!ml_started || !shooting_screen())
    {
        dbg("startup: not on the shooting screen, film OS skipped");
        return;
    }
    int shelf = startup_picker == 2 || (startup_picker == 1 && !ROLL_IN_PROGRESS);
    if (boot_anim && startup_picker)
        open_ui(shelf ? FOS_OPEN_BOOT : FOS_OPEN_BOOT_LV);
    else if (shelf)
        open_ui(FOS_OPEN_SHELF);
}

/* Film ISO: Locked (FS_ISO_LOCK), as M-Film for Sony has it. A film has one speed, so while a roll is
 * in the camera the ISO goes back to the film's whenever it is turned, a second after, between
 * pictures and not on a half-press; Canon's Auto ISO too. Free leaves it to the hand, as before. */
static void iso_lock_step()
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    static int wait_until = 0, logged = 0;
    if (!iso_lock || !roll_loaded || ROLL_FINISHED || ui_running) return;
    const struct fos_film *f = &fos_films[COERCE(roll_film, 0, fos_nfilms - 1)];
    int want = iso_to_raw(f->iso), now = get_ms_clock();
    if (lens_info.raw_iso == want) { wait_until = now + 1000; return; }
    if (now - wait_until < 0 || film_movie_mode() || get_halfshutter_pressed() || !job_state_ready_to_take_pic()) return;
    if (logged++ < 20) dbg("iso lock: raw ISO %d, back to the film's %d (raw %d)", lens_info.raw_iso, f->iso, want);
    lens_set_rawiso(want);
    NotifyBox(2000, "ISO locked to the film: %d", f->box_iso);
    wait_until = now + 1000;
#endif
}

/* Canon's AF method (FlexiZone - Single, - Multi, Face+Tracking on the EOS M), as it stands and
 * whenever it changes, in the log. Magic Lantern follows it (lv_af_system, propvalues.c) and nothing
 * in it sets it; which number is which on a given camera is not written down anywhere. A Focus area
 * item in Settings would have to ask Canon for one of them, and must only ever ask for a number
 * this log has shown that camera to give. Only read here. */
static void af_method_log()
{
    static int was = -1000;
    int now = lv_af_system;
    if (now == was) return;
    was = now;
    dbg("af: Canon's AF method is %d", now);
}

/* Everything runs from one task that waits for ML to finish booting, so
 * nothing touches Canon's GUI state before it exists: start screen first,
 * then frame logging and the HUD. */

#if defined(CONFIG_R) && defined(MODULE)
/* ---------------------------------------------------------------- lens and meter probe (eosr.28)
 *
 * The film OS showed f/1.6 on the EOS R whatever the lens and the aperture (RF 16 f/2.8 and RF 50 f/1.8 both
 * logged f/1.6), and it has no meter reading (no AE_VALUE). Before decoding anything, what Canon sends: the
 * raw bytes of the exposure properties, as they change, next to what ML made of them. Only properties ML's
 * core already listens to on the R (lens.c), so nothing new is asked of Canon. The handlers copy, the main
 * loop logs (no card writes in Canon's property task). Off unless ML/DARKROOM/PROBE.TXT is on the card (eosr.30). */
#define PROBE_N 9
static const char *probe_name[PROBE_N] = { "APERTURE", "APERTURE_AUTO", "SHUTTER", "SHUTTER_AUTO", "ISO", "ISO_AUTO",
                                           "AE", "LENS", "LENS_DYN" };
static volatile uint8_t probe_buf[PROBE_N][32];
static volatile int probe_len[PROBE_N], probe_seq[PROBE_N];
static int probe_seen[PROBE_N], probe_lines = 0, probe_off = -1;
static uint8_t probe_last[PROBE_N][32];

static void probe_copy(int k, const void *buf, unsigned len)
{
    if (!buf) return;
    unsigned n = len < 32 ? len : 32;
    for (unsigned i = 0; i < n; i++) probe_buf[k][i] = ((const uint8_t *) buf)[i];
    probe_len[k] = (int) len;
    probe_seq[k]++;
}

PROP_HANDLER(PROP_APERTURE)          { probe_copy(0, buf, len); }
PROP_HANDLER(PROP_APERTURE_AUTO)     { probe_copy(1, buf, len); }
PROP_HANDLER(PROP_SHUTTER)           { probe_copy(2, buf, len); }
PROP_HANDLER(PROP_SHUTTER_AUTO)      { probe_copy(3, buf, len); }
PROP_HANDLER(PROP_ISO)               { probe_copy(4, buf, len); }
PROP_HANDLER(PROP_ISO_AUTO)          { probe_copy(5, buf, len); }
PROP_HANDLER(PROP_AE)                { probe_copy(6, buf, len); }
PROP_HANDLER(PROP_LENS)              { probe_copy(7, buf, len); }
PROP_HANDLER(PROP_LENS_DYNAMIC_DATA) { probe_copy(8, buf, len); }

/* from the main loop, every 100 ms: each property whose bytes changed, once (the lens's moving data at most
 * every 2 s), 600 lines a boot at most */
static void probe_step()
{
    if (probe_off < 0) probe_off = (int) FIO_GetFileSize_direct("ML/DARKROOM/PROBE.TXT") < 0;   /* opt-in since eosr.30 */
    if (probe_off || probe_lines >= 600) return;
    static int dyn_t = 0;
    int now = get_ms_clock();
    for (int k = 0; k < PROBE_N; k++)
    {
        if (probe_seq[k] == probe_seen[k]) continue;
        if (k == 8 && now - dyn_t < 2000) continue;
        probe_seen[k] = probe_seq[k];
        int len = probe_len[k], n = len < 32 ? len : 32, show = k >= 7 ? (n < 40 ? n : 40) : (n < 8 ? n : 8);
        uint8_t b[32];
        for (int i = 0; i < n; i++) b[i] = probe_buf[k][i];
        if (!memcmp(b, probe_last[k], n)) continue;
        memcpy(probe_last[k], b, n);
        if (k == 8) dyn_t = now;
        char hex[3 * 32 + 1];
        hex[0] = 0;
        for (int i = 0; i < show; i++) snprintf(hex + 3 * i, 4, "%02x ", b[i]);
        if (k >= 7) dbg("probe: %s len %d: %s", probe_name[k], len, hex);
        else dbg("probe: %s len %d: %s| ML ap %d (raw %d, %d..%d) tv raw %d iso raw %d, mode %d lv %d half %d",
                 probe_name[k], len, hex, lens_info.aperture, lens_info.raw_aperture, lens_info.raw_aperture_min,
                 lens_info.raw_aperture_max, lens_info.raw_shutter, lens_info.raw_iso, shooting_mode, lv, get_halfshutter_pressed());
        probe_lines++;
    }
}
#else
static void probe_step() {}
#endif

/* eosr.30: the HUD stayed away after the film OS was left with the shutter (frames 10-14 of roll 022 had no
 * meter reading). Why, in the log: each term of hud_visible, once 5 s into it and then every 30 s, 20 a boot */
static void hud_why_hidden()
{
    static int since = 0, last = 0, n = 0;
    int now = get_ms_clock();
    if (!roll_loaded || !lv || is_movie_mode() || hud_visible() || n >= 20) { since = 0; return; }
    if (!since) { since = now; last = now - 25000; return; }
    if (now - since < 5000 || now - last < 30000) return;
    last = now; n++;
    dbg("hud: hidden %d s: enabled %d roll %d lv %d idle %d movie %d ui %d gui %d menu %d expsim %d",
        (now - since) / 1000, hud_enabled, roll_loaded, lv, display_idle() != 0, is_movie_mode(), ui_running,
        CURRENT_GUI_MODE, gui_menu_shown(), lv_luma_is_accurate());
}

/* the screen the camera shows on (eosr.37): display off / on and the output (the R's rear screen or its EVF, by the
 * eye sensor) as they change, so a log tells what the screen did around anything else (eosr.36's double free came
 * as riz went from the rear screen to the EVF and back while developing). From the main loop, every 50 ms when it
 * gets the processor (the darkroom's task lets it in every 40 ms); the first 40 changes a boot, then every 50th. */
static const char *disp_name(int type)
{
#ifdef CONFIG_R
    return type < 0 ? "unknown" : (type & 0x10) ? "EVF" : (type & 1) ? "rear screen" : "other";
#else
    return "screen";
#endif
}

static void display_watch(void)
{
    static int was_on = -1, was_type = -2, logged = 0;
    int on = DISPLAY_IS_ON ? 1 : 0, type = 0;
#ifdef CONFIG_R
    type = DISP_VRAM_STRUCT_PTR ? (int) DV_DISP_TYPE : -1;     /* DispVram's display type: 0x1 panel, 0x10 EVF */
#endif
    if (on == was_on && type == was_type) return;
    int first = was_on < 0, now = get_ms_clock();
    if (!first) { disp_changes++; disp_last_ms = now; }
    if (first || logged < 40 || disp_changes % 50 == 0)
    {
        logged++;
        if (first || on != was_on)
            dbg("screen: display %s (%s, type %x)%s; change %d", on ? "on" : "off", disp_name(type), type,
                dev_busy ? " while developing" : "", disp_changes);
        if (!first && type != was_type)
            dbg("screen: output changed: %s -> %s (type %x -> %x)%s; change %d", disp_name(was_type), disp_name(type),
                was_type, type, dev_busy ? " while developing" : "", disp_changes);
    }
    was_on = on;
    was_type = type;
}

static void filmroll_task()
{
    while (!ml_started)
        msleep(100);
    dbg("main: started; memory free: malloc %d KB, AllocateMemory %d KB",
        GetFreeMemForMalloc() / 1024, GetFreeMemForAllocateMemory() / 1024);
    findfile_setup();

    load_fonts();
    fos_ui_lang();
    load_films();
    dbg("read: %s", card_buffer() ? "card buffer ready" : "no card buffer: the darkroom can't read the card");
    if (bounce) dbg("read: card buffer %d KB", bounce_size / 1024);
    screen_dim_recover();
    startup_task();
    film_capture_check();

    int last_alive = 0;
    TASK_LOOP
    {
        poll_frames();
        display_watch();
        screen_dim_check();
#ifdef CONFIG_R
        raw_check_step();
#endif

        /* the roll has just been finished: once the camera is quiet, ask
         * whether to develop it now or load a new one first */
        if (end_due && get_ms_clock() > end_due && ROLL_FINISHED)
        {
            if (!ui_running && shooting_screen() && !get_halfshutter_pressed() && job_state_ready_to_take_pic())
            {
                end_due = 0;
                dbg("roll %03d finished: asking", roll_number);
                open_ui(FOS_OPEN_END);
            }
        }
        else if (end_due && !ROLL_FINISHED) end_due = 0;
        if (k % 2 == 0)
        {
            hud_step();                     /* every 100 ms */
            flip_step(0);
            expsim_step();
            probe_step();
#ifdef FOS_LV_METER
            if (lv && roll_loaded && !ui_running) { int ok; lv_meter_ev8(&ok); }   /* the frame's reading, HUD or not */
#endif
            hud_why_hidden();
            flash_step();
            iso_lock_step();
            af_method_log();
        }
#if !FOS_LV_ONLY
        else if (plate_overdrawn())
            hud_step();                     /* Canon drew over the plate: at once */
#endif

        int now = get_ms_clock();
        if (now - last_alive > (dev_busy ? 5000 : 60000))   /* every 5 s while developing: a task starved shows (eosr.25) */
        {
            dbg("main: alive, roll %d loaded %d shot %d/%d file %d",
                roll_number, roll_loaded, frames_shot, roll_exposures, last_file_number);
            last_alive = now;
        }
        msleep(50);
    }
}

#ifndef MODULE
INIT_FUNC("filmroll", filmroll_init);
TASK_CREATE("film_main", filmroll_task, 0, 0x1e, 0x2000);
#else
#include "filmos_mod.h"
#endif
