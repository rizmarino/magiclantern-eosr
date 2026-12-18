/* menu_sidebar_r.c - "Sidebar" and "Touch" ML menu styles for the EOS R (riz fork; Sidebar v5.61, kanban t_38ba6126;
 * Touch v5.113, kanban t_5ca034e0)
 *
 * NOT a separate object: #included by menu.c (it uses menu.c's static helpers). Only drawing changes: the menu
 * tree, entry names, keys and settings are the same as the Classic style (Prefs > Menu style switches between them).
 *
 * Sidebar layout (720x480 ML layer):
 *   - left: named tabs, one per line, the current tab filled with the accent colour;
 *   - right: header (TAB or TAB > SUBMENU, n/count), then the entries, two lines each (name, value under it),
 *     an on/off switch for ON/OFF entries and a ">" for entries with a submenu;
 *   - bottom, full width: help line, then the warning (or the second help line);
 *   - SET on a multiple-choice entry: a choice panel with radio marks on the right.
 * Touch layout (same parts, sized for a fingertip; 0.0925 mm per pixel on the 3.15" panel):
 *   - header bar: Close / Back / Done button (= MENU), title, n/count, INFO button;
 *   - 6 tabs of 61 px (5.6 mm) in the left column, the rest scroll; 5 rows of 73 px (6.8 mm);
 *   - 64x34 switches (tap area 86x73), a separate ">" strip for submenus, choice panel rows of 64 px,
 *     big - / + buttons while a number is edited in place.
 *   Taps (Prefs > Touch in menu): tab = go there, row = select + SET, switch = SET, ">" = submenu (PLAY),
 *   choice = pick it and close, outside the panel = close, drag = scroll (tabs, rows, choices).
 * While the ML menu is open (any style) touches never reach Canon (touch AF / touch shutter behind the menu); a
 * touch that started with the menu closed stays Canon's until the finger lifts, so Canon's own down/up pairs stay
 * whole. v5.114: touches that start while the menu closes or up to 1 s after it closed are kept from Canon too, and
 * do nothing (v5.113 froze after such a touch reached Canon 0.4 s after a Close tap). Debug > Touch log writes every touch event (raw words around the event's data) to ML/LOGS/TOUCH.TXT.
 * Touch position: x = s16 at rec+0x10, y = s16 at rec+0x12 with rec = *(event->obj + 4), from the decompiled
 * RealTouchPos filter (FUN_e03d0590) and gui_massive_event_loop case 0xA4 (ghidra/notes/touch); NOT camera-confirmed
 * (the Touch log shows the real layout).
 * Colours: 16 palette slots (MUI_COLOR_FIRST.. in bmp.h) that only these styles draw with; Prefs > Menu colours picks
 * one of the schemes below (Teal = the Quick tiles mock-up colours, riz's pick on t_f6c31c52; default Amber since v5.62,
 * his pick on the camera). Display > Color scheme does not apply to these slots (bmp.c r_build_lut, v5.62).
 * Falls back to the Classic drawing for customize mode, LV transparent mode, junkie mode and for entries that draw
 * their own full page (Debug > Show tasks, free memory map).
 * Crash guard: ML/SETTINGS/MENUUI.PND exists only while the first Sidebar/Touch frame of a power-on is drawn; if it is
 * still there at the next power-on, that frame never finished, so the menu goes back to Classic and says so.
 *
 * LLM-written (Claude, via Hermes) and far over upstream's ~15-line LLM_POLICY limit: fork only.
 */

static CONFIG_INT("menu.style", menu_style, 1);     /* 0 = Classic, 1 = Sidebar, 2 = Touch (v5.113) */
static CONFIG_INT("menu.colors", menu_colors, 1);   /* index into mui_schemes; v5.62: default Amber (riz's pick) */
static CONFIG_INT("menu.touch", menu_touch, 1);     /* v5.113: taps act in the Touch style */
static int mui_touch_log = 0;                       /* v5.113: Debug > Touch log (OFF at every power-on) */

/* palette slots (index = MUI_COLOR_FIRST + slot) */
#define MUI_BG          (MUI_COLOR_FIRST + 0)   /* list background */
#define MUI_SIDE        (MUI_COLOR_FIRST + 1)   /* sidebar background */
#define MUI_SEL         (MUI_COLOR_FIRST + 2)   /* selected row */
#define MUI_TEXT        (MUI_COLOR_FIRST + 3)
#define MUI_MUTED       (MUI_COLOR_FIRST + 4)   /* off values, unselected tabs, header */
#define MUI_ACCENT      (MUI_COLOR_FIRST + 5)   /* current tab, on values, switches */
#define MUI_SEL_TEXT    (MUI_COLOR_FIRST + 6)   /* name on the selected row */
#define MUI_SEL_VALUE   (MUI_COLOR_FIRST + 7)   /* on value on the selected row */
#define MUI_SEL_MUTED   (MUI_COLOR_FIRST + 8)   /* off value on the selected row */
#define MUI_ACC_TEXT    (MUI_COLOR_FIRST + 9)   /* text on an accent fill */
#define MUI_WARN        (MUI_COLOR_FIRST + 10)
#define MUI_TRACK_OFF   (MUI_COLOR_FIRST + 11)  /* switch track, off */
#define MUI_KNOB_OFF    (MUI_COLOR_FIRST + 12)  /* switch knob, off */
#define MUI_PANEL       (MUI_COLOR_FIRST + 13)  /* choice panel */
#define MUI_DIM         (MUI_COLOR_FIRST + 14)  /* entries that can't work now */
#define MUI_LINE        (MUI_COLOR_FIRST + 15)  /* separators, scroll track */

#define MUI_NSCHEMES 5
static const uint32_t mui_schemes[MUI_NSCHEMES][MUI_NCOLORS] = {
    /*  BG        SIDE      SEL       TEXT      MUTED     ACCENT    SEL_TEXT  SEL_VAL   SEL_MUT   ACC_TEXT  WARN      TRK_OFF   KNOB_OFF  PANEL     DIM       LINE */
    { 0x000000, 0x151718, 0xffffff, 0xf5f5f5, 0x8b9093, 0x40d6c8, 0x000000, 0x007a70, 0x555a5d, 0x002420, 0xffb02e, 0x3a3f42, 0xbdc2c5, 0x151718, 0x5f6467, 0x2c3133 }, /* Teal */
    { 0x121110, 0x1c1a18, 0x34302a, 0xf5f1ea, 0x9a938a, 0xf2a93b, 0xffffff, 0xf2a93b, 0xb0a89c, 0x1b1406, 0xff7a59, 0x4a453e, 0xbdb6ab, 0x24211e, 0x6a645c, 0x3a3630 }, /* Amber */
    { 0x0f1113, 0x1a1d21, 0x26354b, 0xf3f4f5, 0x8c939c, 0x5aa9ff, 0xffffff, 0xc9dcf3, 0xa8b0ba, 0x06121f, 0xffb547, 0x3a4048, 0x8a929c, 0x20252c, 0x5d646d, 0x2a2f36 }, /* Blue */
    { 0x000000, 0x140000, 0x4a0000, 0xff5a4a, 0x9a2a22, 0xff3020, 0xffb0a0, 0xff6a50, 0xc04030, 0x000000, 0xff8a00, 0x3a0a08, 0x9a2a22, 0x140000, 0x5a1a14, 0x2a0806 }, /* Night red */
    { 0x000000, 0x000000, 0xffffff, 0xffffff, 0xd0d0d0, 0xffff00, 0x000000, 0x000000, 0x404040, 0x000000, 0xff9900, 0x606060, 0xffffff, 0x000000, 0x909090, 0xffffff }, /* High contrast */
};

/* layout: Sidebar values, or Touch values when Menu style = Touch */
#define MUI_T           (menu_style == 2)
#define MUI_SB_W        (MUI_T ? 170 : 168) /* sidebar width */
#define MUI_LIST_X      (MUI_SB_W + 16)
#define MUI_LIST_R      (MUI_T ? 650 : 704) /* right edge of the row text area (Touch: of the switch) */
#define MUI_HDR_H       (MUI_T ? 58 : 38)
#define MUI_ROW_H       (MUI_T ? 73 : 54)   /* name (28 px font) + value (23 px font) */
#define MUI_ROWS        (MUI_T ? 5 : 7)
#define MUI_FOOT_Y      (MUI_T ? 424 : 422) /* full-width help area below this line */
#define MUI_SW_W        (MUI_T ? 64 : 44)   /* on/off switch */
#define MUI_SW_H        (MUI_T ? 34 : 24)
/* Touch only */
#define MUI_TAB_H       61                  /* tab height, 6 tabs shown */
#define MUI_SUB_X       662                 /* ">" strip: MUI_SUB_X .. 719 */
#define MUI_SW_HIT_X    576                 /* switch tap area: MUI_SW_HIT_X .. MUI_SUB_X */
#define MUI_BACK_X      6
#define MUI_BACK_W      146
#define MUI_INFO_X      614
#define MUI_INFO_W      98
#define MUI_BTN_Y       6
#define MUI_BTN_H       46
#define MUI_OPT_H       64                  /* choice panel row */
#define MUI_OPTS        5                   /* choice panel rows shown */

#define MUI_PND "ML/SETTINGS/MENUUI.PND"

static void mui_round(int x, int y, int w, int h, int around);

static int mui_prev_colors = -1;
static int mui_boot_state = 0;      /* 0 = PND not checked yet, 1 = first frame running, 2 = done */
/* mui_last_frame (declared at the top of menu.c): 1 if the last menus_display() frame was drawn by this style */

/* ---- tap targets of the last Touch frame (written by the menu task while drawing, read by the GUI task) ---- */
struct mui_rect { int x, y, w, h; };
struct mui_hitmap
{
    int valid;                      /* last frame drawn in the Touch style */
    int edit;                       /* edit_mode when drawn */
    int ntabs, tab_h;
    struct menu * tab_m[8];
    int tab_y[8];
    int nrows;
    struct menu_entry * row_e[5];
    int row_y[5];
    int row_flags[5];               /* 1 = switch, 2 = submenu strip */
    int panel;                      /* choice panel open */
    struct mui_rect pan;
    int nopt;
    int opt_v[MUI_OPTS];
    int opt_y[MUI_OPTS];
    int pm;                         /* - / + buttons shown */
    struct mui_rect minus, plus;
};
static struct mui_hitmap mui_hm, mui_hm_next;

enum { MH_NONE, MH_BACK, MH_INFO, MH_TAB, MH_ROW, MH_SWITCH, MH_SUB, MH_CHOICE, MH_PANEL, MH_OUTSIDE, MH_MINUS,
       MH_PLUS, MH_LIST };
struct mui_hit { int kind; int v; void * p; };

static int mui_active(void)
{
    return menu_style >= 1 && !customize_mode && !menu_lv_transparent_mode && !junkie_mode;
}

/* copy str into buf, clipped to maxw pixels (".." at the end if cut) */
static char * mui_clip(char * buf, int size, int fnt, const char * str, int maxw)
{
    snprintf(buf, size, "%s", str ? str : "");
    if (bmp_string_width(fnt, buf) <= maxw)
        return buf;
    int n = bmp_strlen_clipped(fnt, buf, maxw - bmp_string_width(fnt, ".."));
    n = COERCE(n, 0, size - 3);
    buf[n] = '.'; buf[n+1] = '.'; buf[n+2] = 0;
    return buf;
}

static void mui_upper(char * s)
{
    for ( ; *s; s++)
        if (*s >= 'a' && *s <= 'z') *s -= 'a' - 'A';
}

/* on/off switch; dim = the entry can't work right now (v5.114: an ON value still shows ON, in grey, instead of
 * looking OFF, so a tap visibly flips it even while e.g. Global Draw is off) */
static void mui_switch(int x, int y, int on, int dim)
{
    int r = MUI_SW_H / 2;
    int track = !on ? MUI_TRACK_OFF : dim ? MUI_DIM : MUI_ACCENT;
    bmp_fill(track, x + r, y, MUI_SW_W - 2 * r, MUI_SW_H);
    fill_circle(x + r, y + r, r - 1, track);
    fill_circle(x + MUI_SW_W - r, y + r, r - 1, track);
    fill_circle(on ? x + MUI_SW_W - r : x + r, y + r, r - 4, on && !dim ? MUI_ACC_TEXT : MUI_KNOB_OFF);
}

/* ">" (dir 1) or "<" (dir -1): half = half height = width, t = thickness */
static void mui_chev(int x, int y, int half, int t, int dir, int color)
{
    for (int i = 0; i < t; i++)
    {
        int xa = dir > 0 ? x + i : x + half + i;
        int xb = dir > 0 ? x + half + i : x + i;
        draw_line(xa, y, xb, y + half, color);
        draw_line(xb, y + half, xa, y + 2 * half, color);
    }
}

static void mui_chevron(int x, int y, int color)
{
    mui_chev(x, y, 7, 2, 1, color);     /* ">" 7 px wide, 14 px tall, 2 px thick */
}

/* small filled triangle, 11 px wide, 6 px tall, pointing up (dir -1) or down (dir 1) */
static void mui_tri(int x, int y, int dir, int color)
{
    for (int i = 0; i < 6; i++)
    {
        int half = dir > 0 ? 5 - i : i;
        bmp_fill(color, x + 5 - half, y + i, 2 * half + 1, 1);
    }
}

/* footer line, squeezed if a bit too long, clipped if much too long */
static void mui_footer_line(int color, int y, const char * msg)
{
    char buf[MENU_MAX_HELP_LEN + 4];
    int fnt = FONT(FONT_MED, color, MUI_BG);
    int maxw = 720 - 2 * 10;
    snprintf(buf, sizeof(buf), "%s", msg);
    if (bmp_string_width(fnt, buf) > maxw + 40)
        mui_clip(buf, sizeof(buf), fnt, msg, maxw);
    if (bmp_string_width(fnt, buf) > maxw)
        fnt |= FONT_ALIGN_JUSTIFIED | FONT_TEXT_WIDTH(maxw);
    bmp_printf(fnt, 10, y, "%s", buf);
}

/* menu_entry_process() without the drawing; probe = let the update function custom-draw (only to detect full-page
 * drawers: the whole screen is repainted afterwards) */
static int mui_entry_info(struct menu * menu, struct menu_entry * entry, struct menu_display_info * info, int probe, int y)
{
    entry_default_display_info(entry, info);
    info->x = probe ? MENU_OFFSET : 0;
    info->y = probe ? y : 0;
    info->x_val = probe ? MENU_OFFSET + 20 * ABS(menu->split_pos) : 0;
    info->can_custom_draw = probe && menu != my_menu && menu != mod_menu;

    if (entry->update)
    {
        char default_value[MENU_MAX_VALUE_LEN];
        if (editing_with_caret(entry))
            snprintf(default_value, MENU_MAX_VALUE_LEN, "%s", info->value);

        entry->update(entry, info);

        if (editing_with_caret(entry))
            snprintf(info->value, MENU_MAX_VALUE_LEN, "%s", default_value);
    }
    return info->custom_drawing;
}

/* the tabs the tab column lists (same filter as menu_move: no submenus, no empty menus) */
static int mui_tab_listed(struct menu * m)
{
    return !IS_SUBMENU(m) && (menu_has_visible_items(m) || m->selected);
}

static void mui_draw_tabs(struct menu * root, int in_submenu)
{
    bmp_fill(MUI_SIDE, 0, 0, MUI_SB_W, MUI_FOOT_Y);

    int n = 0, sel = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (m->selected) sel = n;
        n++;
    }
    if (!n) return;

    int th = MIN(42, (MUI_FOOT_Y - 8) / n);
    int first = 0, shown = n;
    if (th < 30)    /* too many tabs: show a window around the current one */
    {
        th = 30;
        shown = (MUI_FOOT_Y - 8) / th;
        first = COERCE(sel - shown / 2, 0, n - shown);
    }

    int y = 4 + ((MUI_FOOT_Y - 8) - shown * th) / 2;
    int i = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (i >= first && i < first + shown)
        {
            int bg = MUI_SIDE, fg = MUI_MUTED;
            if (m->selected)
            {
                bg = in_submenu ? MUI_SEL : MUI_ACCENT;
                fg = in_submenu ? MUI_SEL_TEXT : MUI_ACC_TEXT;
                bmp_fill(bg, 0, y, MUI_SB_W, th);
            }
            char buf[40];
            int fnt = FONT(FONT_MED, fg, bg);
            mui_clip(buf, sizeof(buf), fnt, m->name, MUI_SB_W - 28);
            bmp_printf(fnt, 18, y + (th - (int)font_med.height) / 2, "%s", buf);
            y += th;
        }
        i++;
    }
}

/* Touch: tab column below the header, 6 tabs of 61 px, a window around the current tab if there are more */
static void mui_draw_tabs_touch(struct menu * root, int in_submenu, struct mui_hitmap * hm)
{
    int top = MUI_HDR_H, bot = MUI_FOOT_Y, th = MUI_TAB_H;
    bmp_fill(MUI_SIDE, 0, top, MUI_SB_W, bot - top);
    hm->tab_h = th;

    int n = 0, sel = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (m->selected) sel = n;
        n++;
    }
    if (!n) return;

    int shown = MIN(n, (bot - top) / th);
    shown = MIN(shown, COUNT(hm->tab_m));
    int first = n > shown ? COERCE(sel - (shown - 1) / 2, 0, n - shown) : 0;
    int name_h = fontspec_font(FONT_MED_LARGE)->height;

    int i = 0, y = top;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (i >= first && i < first + shown)
        {
            int bg = MUI_SIDE, fg = MUI_MUTED;
            if (m->selected)
            {
                bg = in_submenu ? MUI_SEL : MUI_ACCENT;
                fg = in_submenu ? MUI_SEL_TEXT : MUI_ACC_TEXT;
                bmp_fill(bg, 0, y, MUI_SB_W, th);
            }
            else if (i < first + shown - 1)
            {
                draw_line(12, y + th - 1, MUI_SB_W - 12, y + th - 1, MUI_LINE);
            }
            char buf[40];
            int fnt = FONT(FONT_MED_LARGE, fg, bg);
            mui_clip(buf, sizeof(buf), fnt, m->name, MUI_SB_W - 44);
            bmp_printf(fnt, 16, y + (th - name_h) / 2, "%s", buf);

            hm->tab_m[hm->ntabs] = m;
            hm->tab_y[hm->ntabs] = y;
            hm->ntabs++;
            y += th;
        }
        i++;
    }

    /* more tabs above / below: drag the column */
    if (first > 0)
        mui_tri(MUI_SB_W - 20, top + 5, -1, first == sel ? MUI_ACC_TEXT : MUI_MUTED);
    if (first + shown < n)
        mui_tri(MUI_SB_W - 20, top + shown * th - 11, 1, first + shown - 1 == sel ? MUI_ACC_TEXT : MUI_MUTED);
}

/* Touch: header button with a "<" (back) or a centred label */
static void mui_button(int x, int y, int w, int h, const char * label, int back)
{
    bmp_fill(MUI_LINE, x, y, w, h);
    bmp_fill(MUI_SIDE, x + 2, y + 2, w - 4, h - 4);
    mui_round(x, y, w, h, MUI_BG);
    int fnt = FONT(FONT_MED_LARGE, MUI_TEXT, MUI_SIDE);
    int th = fontspec_font(FONT_MED_LARGE)->height;
    if (back)
    {
        mui_chev(x + 14, y + (h - 20) / 2, 10, 3, -1, MUI_TEXT);
        bmp_printf(fnt, x + 38, y + (h - th) / 2, "%s", label);
    }
    else
    {
        fnt = FONT(FONT_MED, MUI_TEXT, MUI_SIDE);
        bmp_printf(fnt, x + (w - bmp_string_width(fnt, label)) / 2, y + (h - (int)font_med.height) / 2, "%s", label);
    }
}

/* choice panel (edit mode on an entry with a short list of choices) */
static void mui_draw_choices(struct menu_entry * entry, int row_y, struct mui_hitmap * hm)
{
    int T = MUI_T;
    int lo = entry->min;
    int hi = entry->max;
    int sel = SELECTED_INDEX(entry) + lo;

    if (T)
    {
        if (hi - lo > MUI_OPTS - 1)     /* Touch: 5 choices, the current one in the middle when it can be */
        {
            lo = COERCE(sel - MUI_OPTS / 2, lo, hi - (MUI_OPTS - 1));
            hi = lo + MUI_OPTS - 1;
        }
    }
    else if (hi - lo > 9)    /* at most 10 choices on screen, as Classic's pickbox */
    {
        lo = MAX(lo, sel - (sel < hi ? 8 : 9));
        hi = MIN(hi, lo + 9);
    }

    int ofont = T ? FONT_MED_LARGE : FONT_MED;
    int ofh = fontspec_font(ofont)->height;
    int fnt_w = FONT(ofont, MUI_TEXT, MUI_PANEL);
    int w = T ? 300 : 220;
    for (int i = lo; i <= hi; i++)
        w = MAX(w, bmp_string_width(fnt_w, pickbox_string(entry, i)) + (T ? 80 : 64));
    w = MIN(w, T ? 470 : 400);

    int oh = T ? MUI_OPT_H : 34;
    int h = 34 + oh * (hi - lo + 1) + 6;
    int x = 712 - w;
    int y = COERCE(row_y, MUI_HDR_H, MUI_FOOT_Y - 4 - h);

    bmp_fill(MUI_PANEL, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x + 1, y + 1, w - 2, h - 2);

    char buf[MENU_MAX_NAME_LEN + 4];
    int fnt_t = FONT(FONT_MED, MUI_MUTED, MUI_PANEL);
    mui_clip(buf, sizeof(buf), fnt_t, entry->name, w - (T ? 72 : 32));
    if (!T) mui_upper(buf);
    bmp_printf(fnt_t, x + 16, y + 6, "%s", buf);

    if (T)
    {
        hm->panel = 1;
        hm->pan = (struct mui_rect) { x, y, w + 1, h + 1 };
        hm->nopt = 0;
        if (lo > entry->min) mui_tri(x + w - 46, y + 14, -1, MUI_MUTED);
        if (hi < entry->max) mui_tri(x + w - 26, y + 14, 1, MUI_MUTED);
    }

    for (int i = lo; i <= hi; i++)
    {
        int oy = y + 34 + (i - lo) * oh;
        int bg = MUI_PANEL, fg = MUI_TEXT, ring = MUI_MUTED;
        if (i == sel)
        {
            bg = MUI_SEL; fg = MUI_SEL_TEXT; ring = MUI_SEL_VALUE;
            bmp_fill(bg, x + 2, oy, w - 4, oh);
        }
        int r = T ? 11 : 8;
        int cx = x + (T ? 28 : 24), cy = oy + oh / 2;
        draw_circle(cx, cy, r, ring);
        draw_circle(cx, cy, r - 1, ring);
        if (i == sel)
            fill_circle(cx, cy, T ? 6 : 4, ring);

        int fnt = FONT(ofont, fg, bg);
        mui_clip(buf, sizeof(buf), fnt, pickbox_string(entry, i), w - (T ? 72 : 64));
        bmp_printf(fnt, x + (T ? 54 : 44), oy + (oh - ofh) / 2, "%s", buf);

        if (T && hm->nopt < MUI_OPTS)
        {
            hm->opt_v[hm->nopt] = i;
            hm->opt_y[hm->nopt] = oy;
            hm->nopt++;
        }
    }
}

/* an entry whose lowest value means "off" (no choice list, or the list starts with OFF / None) */
static int mui_offish(struct menu_entry * entry)
{
    if (!entry->choices) return 1;
    const char * c = entry->choices[0];
    return c && (streq(c, "OFF") || streq(c, "Off") || streq(c, "None"));
}

/* round the corners of a filled box (radius 3) by repainting them in the colour around it */
static void mui_round(int x, int y, int w, int h, int around)
{
    static const int8_t cut[3] = { 3, 1, 1 };   /* pixels to clear on rows 0..2 from each side */
    for (int i = 0; i < 3; i++)
    {
        bmp_fill(around, x, y + i, cut[i], 1);
        bmp_fill(around, x + w - cut[i], y + i, cut[i], 1);
        bmp_fill(around, x, y + h - 1 - i, cut[i], 1);
        bmp_fill(around, x + w - cut[i], y + h - 1 - i, cut[i], 1);
    }
}

/* Touch: - / + button while a number is edited in place */
static void mui_pm_button(int x, int y, int w, int h, int plus)
{
    bmp_fill(MUI_ACCENT, x, y, w, h);
    mui_round(x, y, w, h, MUI_SEL);
    int cx = x + w / 2, cy = y + h / 2;
    bmp_fill(MUI_ACC_TEXT, cx - 11, cy - 2, 22, 4);
    if (plus)
        bmp_fill(MUI_ACC_TEXT, cx - 2, cy - 11, 4, 22);
}

/* one entry: name, value under it (or name centred if there's no value), switch / submenu mark on the right;
 * returns 1 if it drew a switch, + 2 if it has a submenu */
static int mui_draw_row(struct menu_entry * entry, struct menu_display_info * info, int y, struct mui_hitmap * hm)
{
    int T = MUI_T;
    int sel = entry->selected;
    int bad = info->warning_level == MENU_WARN_NOT_WORKING;
    int row_bg = sel ? MUI_SEL : MUI_BG;
    int row_r = T ? 712 : 708;
    int flags = 0;

    if (sel)
    {
        bmp_fill(MUI_SEL, MUI_SB_W + 6, y + 1, row_r - MUI_SB_W - 6, MUI_ROW_H - 2);
        mui_round(MUI_SB_W + 6, y + 1, row_r - MUI_SB_W - 6, MUI_ROW_H - 2, MUI_BG);
    }
    else if (T)
    {
        draw_line(MUI_LIST_X, y + MUI_ROW_H - 1, row_r, y + MUI_ROW_H - 1, MUI_LINE);
    }

    /* right side: submenu mark (its column is kept for every row, so the switches line up), on/off switch */
    int x_right = T ? MUI_LIST_R : MUI_LIST_R - 22;
    int has_sub = entry->children || entry->icon_type == IT_SUBMENU;
    if (has_sub)
    {
        int c = sel ? MUI_SEL_MUTED : MUI_MUTED;
        if (T)
        {
            draw_line(MUI_SUB_X, y + 16, MUI_SUB_X, y + MUI_ROW_H - 17, sel ? MUI_SEL_MUTED : MUI_LINE);
            mui_chev(MUI_SUB_X + 22, y + (MUI_ROW_H - 20) / 2, 10, 3, 1, c);
        }
        else
        {
            mui_chevron(MUI_LIST_R - 12, y + (MUI_ROW_H - 14) / 2, c);
        }
        flags |= 2;
    }

    int offish = mui_offish(entry);
    int is_switch = IS_BOOL(entry) && offish && entry->icon_type != IT_DICE && entry->icon_type != IT_ACTION;
    if (is_switch)
    {
        mui_switch(x_right - MUI_SW_W, y + (MUI_ROW_H - MUI_SW_H) / 2, info->enabled, bad);
        x_right -= MUI_SW_W + 12;
        flags |= 1;
    }

    int editing = sel && edit_mode;
    if (T && editing && !CAN_HAVE_PICKBOX(entry))
    {
        /* Touch: number edited in place, - and + buttons */
        int bw = 62, bh = MUI_ROW_H - 20;
        hm->pm = 1;
        hm->minus = (struct mui_rect) { x_right - 2 * bw - 10, y + 10, bw, bh };
        hm->plus  = (struct mui_rect) { x_right - bw, y + 10, bw, bh };
        mui_pm_button(hm->minus.x, hm->minus.y, bw, bh, 0);
        mui_pm_button(hm->plus.x, hm->plus.y, bw, bh, 1);
        x_right -= 2 * bw + 22;
    }

    /* values in the accent colour, except "off" values (muted) */
    int name_fg = bad ? MUI_DIM : sel ? MUI_SEL_TEXT : MUI_TEXT;
    int val_fg  = bad ? MUI_DIM
                : (info->enabled || !offish) ? (sel ? MUI_SEL_VALUE : MUI_ACCENT)
                : (sel ? MUI_SEL_MUTED : MUI_MUTED);

    char buf[MENU_MAX_NAME_LEN + MENU_MAX_VALUE_LEN + 8];
    int fnt_n = FONT(FONT_MED_LARGE, name_fg, row_bg);
    int fnt_v = FONT(FONT_MED, val_fg, row_bg);
    int maxw = x_right - MUI_LIST_X;

    /* value line: value, then right-side info if any */
    char val[MENU_MAX_VALUE_LEN + MENU_MAX_RINFO_LEN + 4];
    snprintf(val, sizeof(val), "%s", info->value);
    if (info->rinfo[0])
        STR_APPEND(val, "%s%s", val[0] ? "  " : "", info->rinfo);

    int two_lines = val[0] || editing;
    int name_h = fontspec_font(FONT_MED_LARGE)->height;
    int y_name = two_lines ? y + (T ? 8 : 2) : y + (MUI_ROW_H - name_h) / 2;

    mui_clip(buf, sizeof(buf), fnt_n, info->name, maxw);
    bmp_printf(fnt_n, MUI_LIST_X, y_name, "%s", buf);

    if (!two_lines)
        return flags;

    int y_val = y_name + name_h;
    if (editing && !CAN_HAVE_PICKBOX(entry))
    {
        /* editing in place: value on an accent pill, caret underlined */
        int fnt_e = FONT(FONT_MED, MUI_ACC_TEXT, MUI_ACCENT);
        mui_clip(buf, sizeof(buf), fnt_e, val, maxw - 16);
        int vw = bmp_string_width(fnt_e, buf);
        int cw = fontspec_font(fnt_e)->width;
        int pad_left = 8;
        if (editing_with_caret(entry) && caret_position >= (int)strlen(buf))
            pad_left += cw * (caret_position - (int)strlen(buf) + 1);
        bmp_fill(MUI_ACCENT, MUI_LIST_X - 8, y_val - 1, MIN(vw + pad_left + 8, maxw + 8), font_med.height + 2);
        int xv = MUI_LIST_X - 8 + pad_left;
        bmp_printf(fnt_e, xv, y_val, "%s", buf);
        if (editing_with_caret(entry))
        {
            int len = strlen(buf);
            if (caret_position < len)
            {
                int w1 = bmp_string_width(fnt_e, buf + len - caret_position);
                int w2 = bmp_string_width(fnt_e, buf + len - caret_position - 1);
                bmp_fill(MUI_ACC_TEXT, xv + vw - w2, y_val + font_med.height - 3, w2 - w1, 2);
            }
            else
            {
                bmp_fill(MUI_ACC_TEXT, xv - cw * (caret_position - len + 1), y_val + font_med.height - 3, cw, 2);
            }
        }
    }
    else
    {
        mui_clip(buf, sizeof(buf), fnt_v, val, maxw);
        bmp_printf(fnt_v, MUI_LIST_X, y_val, "%s", buf);
    }
    return flags;
}

/* draws the whole menu; 0 = not drawn (caller draws Classic) */
static int mui_display(struct menu * root, struct menu * submenu)
{
    mui_last_frame = 0;
    /* mui_hm stays valid while this frame is drawn (taps meanwhile use the last one); menu.c clears it when Classic
     * draws instead */

    if (mui_boot_state == 0)
    {
        uint32_t sz;
        if (FIO_GetFileSize(MUI_PND, &sz) == 0)
        {
            /* the first Sidebar / Touch frame of the previous power-on never finished */
            FIO_RemoveFile(MUI_PND);
            menu_style = 0;
            mui_boot_state = 2;
            NotifyBox(6000, "The new menu stopped last time.\nBack to Classic (Prefs > Menu style).");
            return 0;
        }
        FILE * f = FIO_CreateFile(MUI_PND);
        if (f) { FIO_WriteFile(f, "ui", 2); FIO_CloseFile(f); }
        mui_boot_state = 1;
    }

    struct menu * menu = submenu ? submenu : get_selected_toplevel_menu();
    if (!menu)
        return 0;

    static struct menu_display_info info;
    struct menu_entry * selected = get_selected_menu_entry(menu);

    /* entries that draw a whole page of their own (task list, memory map): Classic draws those */
    if (selected && is_visible(selected) && selected->update)
    {
        if (mui_entry_info(menu, selected, &info, 1, 100) == CUSTOM_DRAW_THIS_MENU)
        {
            bmp_fill(COLOR_BLACK, 0, 40, 720, 400);
            return 0;
        }
    }

    int c = COERCE(menu_colors, 0, MUI_NSCHEMES - 1);
    if (c != mui_prev_colors)
    {
        bmp_set_menu_ui_colors(mui_schemes[c]);
        mui_prev_colors = c;
    }

    int T = MUI_T;
    struct mui_hitmap * hm = &mui_hm_next;
    memset(hm, 0, sizeof(*hm));
    hm->edit = edit_mode;

    /* background */
    if (T)
    {
        bmp_fill(MUI_BG, 0, 0, 720, MUI_HDR_H);
        draw_line(0, MUI_HDR_H - 1, 719, MUI_HDR_H - 1, MUI_LINE);
        bmp_fill(MUI_BG, MUI_SB_W, MUI_HDR_H, 720 - MUI_SB_W, MUI_FOOT_Y - MUI_HDR_H);
    }
    else
    {
        bmp_fill(MUI_BG, MUI_SB_W, 0, 720 - MUI_SB_W, MUI_FOOT_Y);
    }
    bmp_fill(MUI_BG, 0, MUI_FOOT_Y, 720, 480 - MUI_FOOT_Y);
    draw_line(0, MUI_FOOT_Y, 719, MUI_FOOT_Y, MUI_LINE);

    if (T)
        mui_draw_tabs_touch(root, submenu != 0, hm);
    else
        mui_draw_tabs(root, submenu != 0);

    /* header: TAB or TAB > SUBMENU */
    char hdr[80];
    struct menu * top = get_selected_toplevel_menu();
    if (submenu)
        snprintf(hdr, sizeof(hdr), "%s > %s", top ? top->name : "", submenu->name);
    else
        snprintf(hdr, sizeof(hdr), "%s", menu->name);
    mui_upper(hdr);

    int count = get_menu_visible_count(menu);
    int pos = get_menu_selected_pos(menu);
    char buf[90];
    int fnt_h = FONT(FONT_MED, MUI_MUTED, MUI_BG);
    int pos_w = 0;
    int hdr_y = T ? (MUI_HDR_H - (int)font_med.height) / 2 : 8;
    int hdr_r = T ? MUI_INFO_X - 14 : MUI_LIST_R;
    if (count > MUI_ROWS)
    {
        char p[20];
        snprintf(p, sizeof(p), "%d/%d", pos, count);
        pos_w = bmp_string_width(fnt_h, p);
        bmp_printf(fnt_h, hdr_r - pos_w, hdr_y, "%s", p);
    }
    mui_clip(buf, sizeof(buf), fnt_h, hdr, hdr_r - MUI_LIST_X - pos_w - 16);
    bmp_printf(fnt_h, MUI_LIST_X, hdr_y, "%s", buf);

    if (T)
    {
        /* Back button = MENU: closes the choice panel / submenu, or the ML menu at the top level */
        const char * back = edit_mode ? "Done" : submenu_level ? "Back" : "Close";
        mui_button(MUI_BACK_X, MUI_BTN_Y, MUI_BACK_W, MUI_BTN_H, back, 1);
        mui_button(MUI_INFO_X, MUI_BTN_Y, MUI_INFO_W, MUI_BTN_H, "INFO", 0);
    }

    /* scroll window (same field as Classic, so switching styles keeps the place) */
    int sp = menu->scroll_pos;
    sp = MAX(sp, pos - MUI_ROWS);
    sp = MIN(sp, pos - 1);
    if (count <= MUI_ROWS) sp = 0;
    sp = MAX(sp, 0);
    menu->scroll_pos = sp;

    /* footer data of the selected entry, kept while the static info buffers get reused */
    char help1[MENU_MAX_HELP_LEN] = "";
    char help2[MENU_MAX_HELP_LEN] = "";
    char warning[MENU_MAX_WARNING_LEN] = "";
    int warning_level = MENU_WARN_NONE;
    int sel_row_y = -1;
    struct menu_entry * sel_entry = 0;

    int y = MUI_HDR_H;
    int skipped = 0, drawn = 0;
    for (struct menu_entry * entry = menu->children; entry && drawn < MUI_ROWS; entry = entry->next)
    {
        if (!is_visible(entry)) continue;
        if (skipped < sp) { skipped++; continue; }

        int cd = mui_entry_info(menu, entry, &info, 0, y);
        if (cd == CUSTOM_DRAW_DO_NOT_DRAW)
            menu_redraw_cancel = 1;

        int flags = mui_draw_row(entry, &info, y, hm);
        if (T && hm->nrows < COUNT(hm->row_e))
        {
            hm->row_e[hm->nrows] = entry;
            hm->row_y[hm->nrows] = y;
            hm->row_flags[hm->nrows] = flags;
            hm->nrows++;
        }

        if (entry->selected)
        {
            sel_entry = entry;
            sel_row_y = y;
            char tmp[MENU_MAX_HELP_LEN];
            const char * h1 = entry->help ? menu_help_get_line(entry->help, SELECTED_INDEX(entry), tmp) : info.help;
            snprintf(help1, sizeof(help1), "%s", h1 ? h1 : "");
            if (info.help[0] && h1 != info.help)
                snprintf(help2, sizeof(help2), "%s", info.help);
            else if (entry->help2)
                snprintf(help2, sizeof(help2), "%s", menu_help_get_line(entry->help2, SELECTED_INDEX(entry), tmp));
            if (!help2[0] && NUM_CHOICES(entry) > 2 && NUM_CHOICES(entry) < 10)
            {
                /* default second line: the list of choices, as Classic */
                for (int i = entry->min; i <= entry->max; i++)
                {
                    if (bmp_string_width(FONT_MED, help2) > 700) break;
                    STR_APPEND(help2, "%s%s", pickbox_string(entry, i), i < entry->max ? " / " : ".");
                }
            }
            snprintf(warning, sizeof(warning), "%s", info.warning);
            warning_level = info.warning_level;
        }

        y += MUI_ROW_H;
        drawn++;
    }

    if (!drawn)
    {
        int fnt = FONT(FONT_MED_LARGE, MUI_MUTED, MUI_BG);
        bmp_printf(fnt, MUI_LIST_X, MUI_HDR_H + 10, "%s", "(empty)");
    }

    /* scroll bar */
    if (count > MUI_ROWS)
    {
        int top_y = MUI_HDR_H, h = MUI_ROWS * MUI_ROW_H;
        int th = MAX(h * MUI_ROWS / count, 16);
        int ty = top_y + (h - th) * sp / MAX(count - MUI_ROWS, 1);
        int sx = T ? 715 : 714;
        bmp_fill(MUI_LINE, sx, top_y, 3, h);
        bmp_fill(MUI_MUTED, sx, ty, 3, th);
    }

    /* footer: help, then warning (or the second help line) */
    if (sel_entry)
    {
        if (T && edit_mode)
        {
            /* Touch: say what the taps do while editing */
            snprintf(help1, sizeof(help1), "%s", CAN_HAVE_PICKBOX(sel_entry)
                ? "Tap a choice. Done or MENU closes the panel."
                : "Tap - or + to change it. Done or SET finishes.");
        }

        if (help1[0])
            mui_footer_line(MUI_TEXT, MUI_FOOT_Y + (T ? 3 : 5), help1);

        int y2 = MUI_FOOT_Y + (T ? 3 : 5) + font_med.height + 2;
        if (warning[0])
        {
            int wc = warning_level == MENU_WARN_INFO ? MUI_ACCENT : MUI_WARN;
            mui_footer_line(wc, y2, warning);
        }
        else if (help2[0] && !audio_meters_are_drawn())
        {
            mui_footer_line(MUI_MUTED, y2, help2);
        }

        if (edit_mode && CAN_HAVE_PICKBOX(sel_entry))
            mui_draw_choices(sel_entry, sel_row_y, hm);
    }

    if (mui_boot_state == 1)
    {
        FIO_RemoveFile(MUI_PND);
        mui_boot_state = 2;
    }
    hm->valid = T;
    mui_hm = *hm;
    mui_last_frame = 1;
    return 1;
}

/* ---------------------------------------------------------------- touch input (v5.113) */

static int mui_in(struct mui_rect r, int x, int y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* what is under (x, y) in the last Touch frame */
static struct mui_hit mui_hit_test(int x, int y)
{
    struct mui_hit hit = { MH_NONE, 0, 0 };
    struct mui_hitmap * h = &mui_hm;
    if (!h->valid)
        return hit;

    struct mui_rect back = { MUI_BACK_X, 0, MUI_BACK_W + 10, MUI_HDR_H };     /* a bit larger than drawn */
    struct mui_rect info = { MUI_INFO_X - 6, 0, 720 - MUI_INFO_X + 6, MUI_HDR_H };
    if (mui_in(back, x, y)) { hit.kind = MH_BACK; return hit; }
    if (mui_in(info, x, y)) { hit.kind = MH_INFO; return hit; }

    if (h->panel)
    {
        if (!mui_in(h->pan, x, y)) { hit.kind = MH_OUTSIDE; return hit; }
        hit.kind = MH_PANEL;
        for (int i = 0; i < h->nopt; i++)
        {
            if (y >= h->opt_y[i] && y < h->opt_y[i] + MUI_OPT_H)
            {
                hit.kind = MH_CHOICE;
                hit.v = h->opt_v[i];
                return hit;
            }
        }
        return hit;
    }

    if (h->pm)
    {
        /* - / + with 6 px of slack around them */
        struct mui_rect m = { h->minus.x - 6, h->minus.y - 6, h->minus.w + 8, h->minus.h + 12 };
        struct mui_rect p = { h->plus.x - 2, h->plus.y - 6, h->plus.w + 8, h->plus.h + 12 };
        if (mui_in(m, x, y)) { hit.kind = MH_MINUS; return hit; }
        if (mui_in(p, x, y)) { hit.kind = MH_PLUS; return hit; }
    }

    if (y < MUI_HDR_H || y >= MUI_FOOT_Y)
        return hit;

    if (x < MUI_SB_W)
    {
        for (int i = 0; i < h->ntabs; i++)
        {
            if (y >= h->tab_y[i] && y < h->tab_y[i] + h->tab_h)
            {
                hit.kind = MH_TAB;
                hit.p = h->tab_m[i];
                hit.v = i;
                return hit;
            }
        }
        return hit;
    }

    hit.kind = MH_LIST;
    for (int i = 0; i < h->nrows; i++)
    {
        if (y >= h->row_y[i] && y < h->row_y[i] + MUI_ROW_H)
        {
            hit.p = h->row_e[i];
            hit.v = i;
            if ((h->row_flags[i] & 2) && x >= MUI_SUB_X)
                hit.kind = MH_SUB;
            else if ((h->row_flags[i] & 1) && x >= MUI_SW_HIT_X && x < MUI_SUB_X)
                hit.kind = MH_SWITCH;
            else
                hit.kind = MH_ROW;
            return hit;
        }
    }
    return hit;
}

#define MUI_EV_TOUCH_DOWN   0xA4    /* GUICMD_SINGLETOUCH_TOUCH (R camera key logs + ROM) */
#define MUI_EV_TOUCH_UP     0xA5    /* GUICMD_SINGLETOUCH_RELEASE */
#define MUI_EV_TOUCH_MOVE   0xA6    /* repeats while the finger moves */
#define MUI_DRAG_PX         14      /* movement that turns a tap into a drag */
#define MUI_CLOSE_GRACE_MS  1000    /* v5.114: touches that start this soon after the ML menu closed stay ML's */

static struct
{
    int owner;                      /* 0 = no touch, 1 = ML (taken), 2 = Canon (passed), 3 = ML, menu just closed */
    int ok;                         /* this touch acts on the menu */
    int drag;
    int x0, y0, ly;
    struct mui_hit hit;
} mt;

/* v5.114: menu close tracking (menu.c menu_close() calls mui_menu_closing(1) first and mui_menu_closing(0) when done).
 * v5.113 camera (2026-12-18): a finger-down that reached Canon 0.4 s after a Close tap, while Canon's live view was
 * coming back, was followed by a freeze. Until MUI_CLOSE_GRACE_MS after the close finished, new touches are kept
 * from Canon and do nothing. */
static volatile int mui_closing;            /* menu_close() running */
static volatile int mui_close_t;            /* get_ms_clock() when the last close finished */
static volatile int mui_close_n;            /* closes so far (0 = none yet: no grace after power-on) */

static void mui_menu_closing(int start)
{
    if (start)
        mui_closing = 1;
    else
    {
        mui_close_t = get_ms_clock();
        mui_close_n++;
        mui_closing = 0;
    }
}

static int mui_close_grace(void)
{
    return mui_closing || (mui_close_n && get_ms_clock() - mui_close_t < MUI_CLOSE_GRACE_MS);
}

/* touch log ring (allocated when Debug > Touch log is first turned on) */
struct mui_tlog
{
    uint32_t t;
    int16_t param, x, y, gmode;
    uint8_t menu, take, act, style, evf, lv, xy_ok, disp;
    uint32_t obj, arg, rec;
    uint32_t wo[8];
    uint32_t wr[10];
};
#define MUI_TLOG_N  64
static struct mui_tlog * mui_tlog_buf;
static volatile uint32_t mui_tlog_n;            /* total logged; ring index = n % MUI_TLOG_N */
static uint32_t mui_tlog_flushed;

static void mui_key(int code)
{
    struct event e;
    memset(&e, 0, sizeof(e));
    e.param = code;
    handle_ml_menu_keys(&e);
}

#ifndef MUI_HOST
static int mui_ptr_ok(uint32_t p, uint32_t len)
{
    /* cached RAM or its uncached alias, word aligned */
    if (p & 3) return 0;
    if (p >= 0x1000 && p + len < 0x40000000) return 1;
    if (p >= 0x40001000 && p + len < 0x7F000000) return 1;
    return 0;
}

/* Canon's touch record: rec = *(obj + 4), x = s16 at rec+0x10, y = s16 at rec+0x12 (hypothesis, see the top) */
static int mui_touch_xy(struct event * ev, int * x, int * y)
{
    uint32_t obj = (uint32_t) ev->obj;
    if (!mui_ptr_ok(obj, 8)) return 0;
    uint32_t rec = *(volatile uint32_t *)(obj + 4);
    if (!mui_ptr_ok(rec, 0x20)) return 0;
    *x = *(volatile int16_t *)(rec + 0x10);
    *y = *(volatile int16_t *)(rec + 0x12);
    return *x >= 0 && *x < 720 && *y >= 0 && *y < 480;
}

static int mui_evf_active(void)
{
    return DISP_VRAM_STRUCT_PTR && R_DISP_IS_EVF();
}

static void mui_tlog_add(struct event * ev, int take, int act, int x, int y, int xy_ok)
{
    struct mui_tlog * b = mui_tlog_buf;
    if (!mui_touch_log || !b) return;
    uint32_t n = mui_tlog_n;
    struct mui_tlog * k = &b[n % MUI_TLOG_N];
    memset(k, 0, sizeof(*k));
    k->t = get_ms_clock();
    k->param = ev->param; k->x = x; k->y = y; k->xy_ok = xy_ok;
    k->gmode = CURRENT_GUI_MODE;
    k->menu = menu_shown ? 1 : 0; k->take = take; k->act = act; k->style = menu_style;
    k->evf = mui_evf_active(); k->lv = lv ? 1 : 0; k->disp = DISPLAY_IS_ON ? 1 : 0;
    k->obj = (uint32_t) ev->obj; k->arg = ev->arg;
    if (mui_ptr_ok(k->obj, 32))
    {
        for (int i = 0; i < 8; i++) k->wo[i] = ((volatile uint32_t *) k->obj)[i];
        k->rec = k->wo[1];
        if (mui_ptr_ok(k->rec, 40))
            for (int i = 0; i < 10; i++) k->wr[i] = ((volatile uint32_t *) k->rec)[i];
    }
    mui_tlog_n = n + 1;
}

/* writes what was logged since the last flush to ML/LOGS/TOUCH.TXT (from the touch_log task, not the GUI task) */
static void mui_tlog_flush(const char * head)
{
    uint32_t n = mui_tlog_n;
    int lost = 0;
    if (n - mui_tlog_flushed > MUI_TLOG_N) { lost = n - mui_tlog_flushed - MUI_TLOG_N; mui_tlog_flushed = n - MUI_TLOG_N; }
    if (n == mui_tlog_flushed && !head && !lost) return;

    const int cap = 16384;
    char * b = malloc(cap);
    if (!b) return;
    int len = 0;
    if (head)
        len += snprintf(b + len, cap - len, "%s", head);
    if (lost)
        len += snprintf(b + len, cap - len, "(%d events lost: ring full)\n", lost);
    for ( ; mui_tlog_flushed != n && len < cap - 400; mui_tlog_flushed++)
    {
        struct mui_tlog * k = &mui_tlog_buf[mui_tlog_flushed % MUI_TLOG_N];
        const char * ev = k->param == MUI_EV_TOUCH_DOWN ? "DOWN" : k->param == MUI_EV_TOUCH_UP ? "UP  " : "MOVE";
        len += snprintf(b + len, cap - len,
            "%d %s menu %d style %d take %d act %d evf %d lv %d disp %d gm %d xy %d %d ok %d obj %x arg %x\n"
            "  obj: %x %x %x %x %x %x %x %x\n"
            "  rec %x: %x %x %x %x %x %x %x %x %x %x\n",
            k->t, ev, k->menu, k->style, k->take, k->act, k->evf, k->lv, k->disp, k->gmode, k->x, k->y, k->xy_ok,
            k->obj, k->arg,
            k->wo[0], k->wo[1], k->wo[2], k->wo[3], k->wo[4], k->wo[5], k->wo[6], k->wo[7],
            k->rec, k->wr[0], k->wr[1], k->wr[2], k->wr[3], k->wr[4], k->wr[5], k->wr[6], k->wr[7], k->wr[8], k->wr[9]);
    }
    FILE * f = FIO_CreateFileOrAppend("ML/LOGS/TOUCH.TXT");
    if (f) { FIO_WriteFile(f, b, len); FIO_CloseFile(f); }
    free(b);
}

static volatile int mui_tlog_running;
static void mui_tlog_task(void * unused)
{
    char head[160];
    snprintf(head, sizeof(head), "=== Touch log on: %s, menu style %d, touch in menu %d, t %d ms\n",
             build_version, menu_style, menu_touch, get_ms_clock());
    mui_tlog_flush(head);
    int seen_n = mui_close_n, hb_until = 0;
    while (mui_touch_log)
    {
        msleep(300);
        char line[120];
        line[0] = 0;
        int now = get_ms_clock();
        if (mui_close_n != seen_n)
        {
            /* v5.114: mark each menu close, then 2 s of heartbeat lines (shows when the camera stopped) */
            seen_n = mui_close_n;
            hb_until = now + 2000;
            snprintf(line, sizeof(line), "=== menu closed at %d ms\n", mui_close_t);
        }
        else if (hb_until && now < hb_until)
            snprintf(line, sizeof(line), "%d hb menu %d gm %d lv %d disp %d\n", now, menu_shown ? 1 : 0,
                     CURRENT_GUI_MODE, lv ? 1 : 0, DISPLAY_IS_ON ? 1 : 0);
        mui_tlog_flush(line[0] ? line : 0);
    }
    mui_tlog_flush("=== Touch log off\n");
    mui_tlog_running = 0;
}

static void mui_touch_log_toggle(void * priv, int delta)
{
    mui_touch_log = !mui_touch_log;
    if (mui_touch_log && !mui_tlog_buf)
        mui_tlog_buf = malloc(MUI_TLOG_N * sizeof(struct mui_tlog));
    if (!mui_tlog_buf)
    {
        mui_touch_log = 0;
        NotifyBox(2000, "Touch log: no memory");
        return;
    }
    if (mui_touch_log && !mui_tlog_running)
    {
        mui_tlog_running = 1;
        mui_tlog_flushed = mui_tlog_n;
        task_create("touch_log", 0x1e, 0x1000, mui_tlog_task, 0);
    }
}
#endif /* MUI_HOST */

/* select entry e in menu (moves the selection as the arrow keys do); 1 = done */
static int mui_select_entry(struct menu * menu, struct menu_entry * e)
{
    if (!menu || !e) return 0;
    int n = get_menu_visible_count(menu);
    for (int i = 0; i <= n && get_selected_menu_entry(menu) != e; i++)
        menu_entry_move(menu, 1);
    return get_selected_menu_entry(menu) == e;
}

static void mui_goto_tab(struct menu * m)
{
    submenu_level = 0;
    edit_mode = 0;
    menu_help_active = 0;
    for (int i = 0; i < 40 && get_selected_toplevel_menu() != m; i++)
        menu_move(get_selected_toplevel_menu(), 1);
    menu_redraw_full();
}

/* list scroll by d rows (+1 = show later entries); the selection stays inside the window */
static void mui_scroll_list(struct menu * menu, int d)
{
    int count = get_menu_visible_count(menu);
    if (count <= MUI_ROWS) return;
    int sp = COERCE(menu->scroll_pos + d, 0, count - MUI_ROWS);
    if (sp == menu->scroll_pos) return;
    menu->scroll_pos = sp;
    int pos = get_menu_selected_pos(menu);
    for (int i = 0; i < count && pos <= sp; i++, pos++)
        menu_entry_move(menu, 1);
    for (int i = 0; i < count && pos > sp + MUI_ROWS; i++, pos--)
        menu_entry_move(menu, -1);
}

/* choice panel: set the value to v (wheel steps toward it), then close the panel */
static void mui_pick(int v)
{
    struct menu * menu = get_current_menu_or_submenu();
    struct menu_entry * e = get_selected_menu_entry(menu);
    if (!e || !edit_mode || !IS_ML_PTR(e->priv)) return;
    int n = e->max - e->min + 1;
    for (int i = 0; i < n && MENU_INT(e) != v; i++)
        menu_entry_select(menu, MENU_INT(e) < v ? 0 : 1);     /* 0 = increment, 1 = decrement */
    mui_key(BGMT_PRESS_SET);                                    /* closes the panel */
}

/* a tap (finger down and up on the same target, no drag) */
static void mui_touch_act(struct mui_hit hit)
{
    if (menu_help_active)
    {
        mui_key(BGMT_PRESS_SET);    /* help page: any tap closes it */
        return;
    }

    struct menu * menu = get_current_menu_or_submenu();
    switch (hit.kind)
    {
        case MH_BACK:   mui_key(BGMT_MENU); break;
        case MH_INFO:   mui_key(BGMT_INFO); break;
        case MH_TAB:    mui_goto_tab(hit.p); break;
        case MH_ROW:
        case MH_SWITCH:
        case MH_SUB:
            if (edit_mode)
            {
                mui_key(BGMT_PRESS_SET);    /* editing: a tap on the list finishes */
                break;
            }
            if (!mui_select_entry(menu, hit.p))
                break;
            mui_key(hit.kind == MH_SUB ? BGMT_PLAY : BGMT_PRESS_SET);
            break;
        case MH_CHOICE: mui_pick(hit.v); break;
        case MH_OUTSIDE: mui_key(BGMT_PRESS_SET); break;
        case MH_MINUS:  mui_key(BGMT_WHEEL_UP); break;      /* edit mode: WHEEL_UP decrements */
        case MH_PLUS:   mui_key(BGMT_WHEEL_DOWN); break;
        default: break;
    }
}

/* drag: one step per tab / row / choice height the finger moved */
static void mui_touch_drag(int y)
{
    int kind = mt.hit.kind;
    int panel = kind == MH_CHOICE || kind == MH_PANEL;
    int step = kind == MH_TAB ? MUI_TAB_H : panel ? MUI_OPT_H : MUI_ROW_H;
    int d = 0;
    while (y - mt.ly >= step) { d--; mt.ly += step; }   /* finger down: earlier items */
    while (mt.ly - y >= step) { d++; mt.ly -= step; }   /* finger up: later items */
    if (!d) return;

    struct menu * menu = get_current_menu_or_submenu();
    if (kind == MH_TAB)
    {
        submenu_level = 0;
        edit_mode = 0;
        for (int i = 0; i < ABS(d); i++)
            menu_move(get_selected_toplevel_menu(), d);
        menu_redraw_full();
    }
    else if (panel && edit_mode)
    {
        for (int i = 0; i < ABS(d); i++)
            menu_entry_select(menu, d > 0 ? 0 : 1);
        menu_redraw();
    }
    else if ((kind == MH_ROW || kind == MH_SWITCH || kind == MH_SUB || kind == MH_LIST) && !edit_mode)
    {
        mui_scroll_list(menu, d);
        menu_redraw();
    }
}

/* every touch event comes here first (top of handle_ml_menu_keys); -1 = not a touch event, 0 = taken, 1 = to Canon */
static int mui_touch_event(struct event * ev)
{
    int p = ev->param;
    if (p != MUI_EV_TOUCH_DOWN && p != MUI_EV_TOUCH_UP && p != MUI_EV_TOUCH_MOVE)
        return -1;

    /* a touch belongs to whoever had it when the finger went down (keeps Canon's own down/up pairs whole);
     * one that starts while the menu is closing or just closed is ML's too, but does nothing (owner 3) */
    if (p == MUI_EV_TOUCH_DOWN || mt.owner == 0)
        mt.owner = menu_shown && !mui_closing ? 1 : mui_close_grace() ? 3 : 2;
    int take = mt.owner == 1 || mt.owner == 3;

    int x = -1, y = -1;
    int can_act = mt.owner == 1 && menu_shown && MUI_T && menu_touch && mui_hm.valid && DISPLAY_IS_ON &&
                  !mui_evf_active();
    int xy_ok = (can_act || mui_touch_log) ? mui_touch_xy(ev, &x, &y) : 0;   /* Canon's record is read only when needed */
    int act = 0;

    if (take)
    {
        if (p == MUI_EV_TOUCH_DOWN)
        {
            mt.ok = can_act && xy_ok;
            mt.drag = 0;
            mt.x0 = x; mt.y0 = y; mt.ly = y;
            mt.hit = mt.ok ? mui_hit_test(x, y) : (struct mui_hit) { MH_NONE, 0, 0 };
            act = mt.hit.kind;
        }
        else if (p == MUI_EV_TOUCH_MOVE)
        {
            if (mt.ok && xy_ok)
            {
                if (!mt.drag && (ABS(x - mt.x0) > MUI_DRAG_PX || ABS(y - mt.y0) > MUI_DRAG_PX))
                {
                    mt.drag = 1;
                    mt.ly = mt.y0;
                }
                if (mt.drag)
                {
                    mui_touch_drag(y);
                    act = 100 + mt.hit.kind;
                }
            }
        }
        else
        {
            if (mt.ok && !mt.drag)
            {
                /* a tap counts if the finger lifts on the same target (or the up event has no position) */
                struct mui_hit up = xy_ok ? mui_hit_test(x, y) : mt.hit;
                if (up.kind == mt.hit.kind && up.p == mt.hit.p && up.v == mt.hit.v)
                {
                    act = 200 + mt.hit.kind;
                    mui_touch_act(mt.hit);
                }
            }
            mt.ok = 0;
        }
    }

    mui_tlog_add(ev, mt.owner == 3 ? 2 : take, act, x, y, xy_ok);    /* log: take 2 = kept after a close */

    if (p == MUI_EV_TOUCH_UP)
        mt.owner = 0;
    return take ? 0 : 1;
}

static MENU_UPDATE_FUNC(mui_colors_update)
{
    if (menu_style == 0)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Sidebar and Touch menu styles use these colours.");
}

static MENU_UPDATE_FUNC(mui_touch_update)
{
    if (menu_style != 2)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Touch menu style reacts to taps.");
}

static struct menu_entry mui_prefs_menu[] = {
    {
        .name       = "Menu style",
        .priv       = &menu_style,
        .max        = 2,
        .choices    = CHOICES("Classic", "Sidebar", "Touch"),
        .help       = "How the ML menu looks. Keys and settings are the same in all.",
        .help2      = "Classic: icon tabs on top, one line per setting.\n"
                      "Sidebar: named tabs on the left, each value under its name.\n"
                      "Touch: big rows, tabs and buttons for the touch screen.",
    },
    {
        .name       = "Menu colours",
        .priv       = &menu_colors,
        .max        = MUI_NSCHEMES - 1,
        .choices    = CHOICES("Teal", "Amber", "Blue", "Night red", "High contrast"),
        .update     = mui_colors_update,
        .help       = "Sidebar / Touch menu colours. Display > Color scheme skips them.",
        .help2      = "Teal: black with teal and a white highlight.\n"
                      "Amber: warm dark grey with amber.\n"
                      "Blue: cool dark grey with blue.\n"
                      "Night red: dim red only, keeps your eyes used to the dark.\n"
                      "High contrast: black, white and yellow, for bright sun.",
    },
    {
        .name       = "Touch in menu",
        .priv       = &menu_touch,
        .max        = 1,
        .update     = mui_touch_update,
        .help       = "Touch style: tap a tab, row, switch or >. Drag to scroll.",
        .help2      = "Touches stay in ML while the menu is open. EVF: taps ignored.",
    },
};

#ifndef MUI_HOST
static struct menu_entry mui_debug_menu[] = {
    {
        .name       = "Touch log",
        .priv       = &mui_touch_log,
        .max        = 1,
        .select     = mui_touch_log_toggle,
        .help       = "Logs every touch event to ML/LOGS/TOUCH.TXT (test tool).",
        .help2      = "OFF at every power-on. Turn it off before you pull the card.",
    },
};
#endif

static void mui_menu_init(void)
{
    menu_add("Prefs", mui_prefs_menu, COUNT(mui_prefs_menu));
#ifndef MUI_HOST
    menu_add("Debug", mui_debug_menu, COUNT(mui_debug_menu));
#endif
}
