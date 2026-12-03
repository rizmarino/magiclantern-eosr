/* menu_sidebar_r.c - "Sidebar" ML menu style for the EOS R (riz fork, v5.61, kanban t_38ba6126)
 *
 * NOT a separate object: #included by menu.c (it uses menu.c's static helpers). Only drawing changes: the menu
 * tree, entry names, keys and settings are the same as the Classic style (Prefs > Menu style switches between them).
 *
 * Layout (720x480 ML layer):
 *   - left: named tabs, one per line, the current tab filled with the accent colour;
 *   - right: header (TAB or TAB > SUBMENU, n/count), then the entries, two lines each (name, value under it),
 *     an on/off switch for ON/OFF entries and a ">" for entries with a submenu;
 *   - bottom, full width: help line, then the warning (or the second help line);
 *   - SET on a multiple-choice entry: a choice panel with radio marks on the right.
 * Colours: 16 palette slots (MUI_COLOR_FIRST.. in bmp.h) that only this style draws with; Prefs > Menu colours picks
 * one of the schemes below (Teal = the Quick tiles mock-up colours, riz's pick on t_f6c31c52; default Amber since v5.62,
 * his pick on the camera). Display > Color scheme does not apply to these slots (bmp.c r_build_lut, v5.62).
 * Falls back to the Classic drawing for customize mode, LV transparent mode, junkie mode and for entries that draw
 * their own full page (Debug > Show tasks, free memory map).
 * Crash guard: ML/SETTINGS/MENUUI.PND exists only while the first Sidebar frame of a power-on is drawn; if it is still
 * there at the next power-on, that frame never finished, so the menu goes back to Classic and says so.
 *
 * LLM-written (Claude, via Hermes) and far over upstream's ~15-line LLM_POLICY limit: fork only.
 */

static CONFIG_INT("menu.style", menu_style, 1);     /* 0 = Classic, 1 = Sidebar */
static CONFIG_INT("menu.colors", menu_colors, 1);   /* index into mui_schemes; v5.62: default Amber (riz's pick) */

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

#define MUI_SB_W        168     /* sidebar width */
#define MUI_LIST_X      (MUI_SB_W + 16)
#define MUI_LIST_R      704     /* right edge of the row text area */
#define MUI_HDR_H       38
#define MUI_ROW_H       54      /* name (28 px font) + value (23 px font) */
#define MUI_ROWS        7
#define MUI_FOOT_Y      422     /* full-width help area below this line */
#define MUI_SW_W        44      /* on/off switch */
#define MUI_SW_H        24

#define MUI_PND "ML/SETTINGS/MENUUI.PND"

static int mui_prev_colors = -1;
static int mui_boot_state = 0;      /* 0 = PND not checked yet, 1 = first frame running, 2 = done */
/* mui_last_frame (declared at the top of menu.c): 1 if the last menus_display() frame was drawn by this style */

static int mui_active(void)
{
    return menu_style == 1 && !customize_mode && !menu_lv_transparent_mode && !junkie_mode;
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

static void mui_switch(int x, int y, int on)
{
    int r = MUI_SW_H / 2;
    int track = on ? MUI_ACCENT : MUI_TRACK_OFF;
    bmp_fill(track, x + r, y, MUI_SW_W - 2 * r, MUI_SW_H);
    fill_circle(x + r, y + r, r - 1, track);
    fill_circle(x + MUI_SW_W - r, y + r, r - 1, track);
    fill_circle(on ? x + MUI_SW_W - r : x + r, y + r, r - 4, on ? MUI_ACC_TEXT : MUI_KNOB_OFF);
}

static void mui_chevron(int x, int y, int color)
{
    /* ">" 7 px wide, 14 px tall, 2 px thick */
    for (int t = 0; t < 2; t++)
    {
        draw_line(x + t, y, x + 7 + t, y + 7, color);
        draw_line(x + 7 + t, y + 7, x + t, y + 14, color);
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

static void mui_draw_tabs(struct menu * root, int in_submenu)
{
    bmp_fill(MUI_SIDE, 0, 0, MUI_SB_W, MUI_FOOT_Y);

    int n = 0, sel = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (IS_SUBMENU(m)) continue;
        if (!menu_has_visible_items(m) && !m->selected) continue;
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
        if (IS_SUBMENU(m)) continue;
        if (!menu_has_visible_items(m) && !m->selected) continue;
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

/* choice panel (edit mode on an entry with a short list of choices) */
static void mui_draw_choices(struct menu_entry * entry, int row_y)
{
    int lo = entry->min;
    int hi = entry->max;
    int sel = SELECTED_INDEX(entry) + lo;

    if (hi - lo > 9)    /* at most 10 choices on screen, as Classic's pickbox */
    {
        lo = MAX(lo, sel - (sel < hi ? 8 : 9));
        hi = MIN(hi, lo + 9);
    }

    int fnt_w = FONT(FONT_MED, MUI_TEXT, MUI_PANEL);
    int w = 220;
    for (int i = lo; i <= hi; i++)
        w = MAX(w, bmp_string_width(fnt_w, pickbox_string(entry, i)) + 64);
    w = MIN(w, 400);

    int oh = 34;
    int h = 34 + oh * (hi - lo + 1) + 6;
    int x = 712 - w;
    int y = COERCE(row_y, MUI_HDR_H, MUI_FOOT_Y - 4 - h);

    bmp_fill(MUI_PANEL, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x + 1, y + 1, w - 2, h - 2);

    char buf[MENU_MAX_NAME_LEN + 4];
    int fnt_t = FONT(FONT_MED, MUI_MUTED, MUI_PANEL);
    mui_clip(buf, sizeof(buf), fnt_t, entry->name, w - 32);
    mui_upper(buf);
    bmp_printf(fnt_t, x + 16, y + 6, "%s", buf);

    for (int i = lo; i <= hi; i++)
    {
        int oy = y + 34 + (i - lo) * oh;
        int bg = MUI_PANEL, fg = MUI_TEXT, ring = MUI_MUTED;
        if (i == sel)
        {
            bg = MUI_SEL; fg = MUI_SEL_TEXT; ring = MUI_SEL_VALUE;
            bmp_fill(bg, x + 2, oy, w - 4, oh);
        }
        int cx = x + 24, cy = oy + oh / 2;
        draw_circle(cx, cy, 8, ring);
        draw_circle(cx, cy, 7, ring);
        if (i == sel)
            fill_circle(cx, cy, 4, ring);

        int fnt = FONT(FONT_MED, fg, bg);
        mui_clip(buf, sizeof(buf), fnt, pickbox_string(entry, i), w - 64);
        bmp_printf(fnt, x + 44, oy + (oh - (int)font_med.height) / 2, "%s", buf);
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

/* one entry: name, value under it (or name centred if there's no value), switch / submenu mark on the right */
static void mui_draw_row(struct menu_entry * entry, struct menu_display_info * info, int y)
{
    int sel = entry->selected;
    int bad = info->warning_level == MENU_WARN_NOT_WORKING;
    int row_bg = sel ? MUI_SEL : MUI_BG;

    if (sel)
    {
        bmp_fill(MUI_SEL, MUI_SB_W + 6, y + 1, 708 - MUI_SB_W - 6, MUI_ROW_H - 2);
        mui_round(MUI_SB_W + 6, y + 1, 708 - MUI_SB_W - 6, MUI_ROW_H - 2, MUI_BG);
    }

    /* right side: submenu mark (its column is kept for every row, so the switches line up), on/off switch */
    int x_right = MUI_LIST_R - 22;
    int has_sub = entry->children || entry->icon_type == IT_SUBMENU;
    if (has_sub)
        mui_chevron(MUI_LIST_R - 12, y + (MUI_ROW_H - 14) / 2, sel ? MUI_SEL_MUTED : MUI_MUTED);

    int offish = mui_offish(entry);
    int is_switch = IS_BOOL(entry) && offish && entry->icon_type != IT_DICE && entry->icon_type != IT_ACTION;
    if (is_switch)
    {
        mui_switch(x_right - MUI_SW_W, y + (MUI_ROW_H - MUI_SW_H) / 2, info->enabled && !bad);
        x_right -= MUI_SW_W + 12;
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

    int editing = sel && edit_mode;
    int two_lines = val[0] || editing;
    int name_h = fontspec_font(FONT_MED_LARGE)->height;
    int y_name = two_lines ? y + 2 : y + (MUI_ROW_H - name_h) / 2;

    mui_clip(buf, sizeof(buf), fnt_n, info->name, maxw);
    bmp_printf(fnt_n, MUI_LIST_X, y_name, "%s", buf);

    if (!two_lines)
        return;

    int y_val = y + 2 + name_h;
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
}

/* draws the whole menu; 0 = not drawn (caller draws Classic) */
static int mui_display(struct menu * root, struct menu * submenu)
{
    mui_last_frame = 0;

    if (mui_boot_state == 0)
    {
        uint32_t sz;
        if (FIO_GetFileSize(MUI_PND, &sz) == 0)
        {
            /* the first Sidebar frame of the previous power-on never finished */
            FIO_RemoveFile(MUI_PND);
            menu_style = 0;
            mui_boot_state = 2;
            NotifyBox(6000, "Sidebar menu stopped last time.\nBack to Classic (Prefs > Menu style).");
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

    /* background */
    bmp_fill(MUI_BG, MUI_SB_W, 0, 720 - MUI_SB_W, MUI_FOOT_Y);
    bmp_fill(MUI_BG, 0, MUI_FOOT_Y, 720, 480 - MUI_FOOT_Y);
    draw_line(0, MUI_FOOT_Y, 719, MUI_FOOT_Y, MUI_LINE);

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
    if (count > MUI_ROWS)
    {
        char p[20];
        snprintf(p, sizeof(p), "%d/%d", pos, count);
        pos_w = bmp_string_width(fnt_h, p);
        bmp_printf(fnt_h, MUI_LIST_R - pos_w, 8, "%s", p);
    }
    mui_clip(buf, sizeof(buf), fnt_h, hdr, MUI_LIST_R - MUI_LIST_X - pos_w - 16);
    bmp_printf(fnt_h, MUI_LIST_X, 8, "%s", buf);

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

        mui_draw_row(entry, &info, y);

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
        bmp_fill(MUI_LINE, 714, top_y, 3, h);
        bmp_fill(MUI_MUTED, 714, ty, 3, th);
    }

    /* footer: help, then warning (or the second help line) */
    if (sel_entry)
    {
        if (help1[0])
            mui_footer_line(MUI_TEXT, MUI_FOOT_Y + 5, help1);

        if (warning[0])
        {
            int wc = warning_level == MENU_WARN_INFO ? MUI_ACCENT : MUI_WARN;
            mui_footer_line(wc, MUI_FOOT_Y + 5 + font_med.height + 2, warning);
        }
        else if (help2[0] && !audio_meters_are_drawn())
        {
            mui_footer_line(MUI_MUTED, MUI_FOOT_Y + 5 + font_med.height + 2, help2);
        }

        if (edit_mode && CAN_HAVE_PICKBOX(sel_entry))
            mui_draw_choices(sel_entry, sel_row_y);
    }

    if (mui_boot_state == 1)
    {
        FIO_RemoveFile(MUI_PND);
        mui_boot_state = 2;
    }
    mui_last_frame = 1;
    return 1;
}

static MENU_UPDATE_FUNC(mui_colors_update)
{
    if (menu_style != 1)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Sidebar menu style uses these colours.");
}

static struct menu_entry mui_prefs_menu[] = {
    {
        .name       = "Menu style",
        .priv       = &menu_style,
        .max        = 1,
        .choices    = CHOICES("Classic", "Sidebar"),
        .help       = "How the ML menu looks. Keys and settings are the same in both.",
        .help2      = "Classic: icon tabs on top, one line per setting.\n"
                      "Sidebar: named tabs on the left, each value under its name.",
    },
    {
        .name       = "Menu colours",
        .priv       = &menu_colors,
        .max        = MUI_NSCHEMES - 1,
        .choices    = CHOICES("Teal", "Amber", "Blue", "Night red", "High contrast"),
        .update     = mui_colors_update,
        .help       = "Colours of the Sidebar menu (Display > Color scheme leaves them as they are).",
        .help2      = "Teal: black with teal and a white highlight.\n"
                      "Amber: warm dark grey with amber.\n"
                      "Blue: cool dark grey with blue.\n"
                      "Night red: dim red only, keeps your eyes used to the dark.\n"
                      "High contrast: black, white and yellow, for bright sun.",
    },
};

static void mui_menu_init(void)
{
    menu_add("Prefs", mui_prefs_menu, COUNT(mui_prefs_menu));
}
