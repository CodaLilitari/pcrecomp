/*
 * ui_paint.c - Opt-in Windows 95 dialog, control, ComboBox dropdown, and
 * menu-bar / popup-menu compositor for GDI-window win32hle hosts.
 *
 * Off by default (hle_ui_paint_enable(0)) so existing DirectDraw titles and
 * selftests remain completely unaffected.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include "win32hle.h"
#include "ui_internal.h"

/* Win32 style / message / menu constants */
#define WS_DISABLED      0x08000000u
#define WS_VISIBLE       0x10000000u
#define WS_CHILD         0x40000000u
#define WS_POPUP         0x80000000u
#define WS_CAPTION       0x00C00000u
#define WS_SYSMENU       0x00080000u
#define WS_BORDER        0x00800000u

#define WM_PAINT         0x000Fu
#define WM_CLOSE         0x0010u
#define WM_ERASEBKGND    0x0014u
#define WM_COMMAND       0x0111u
#define WM_SYSCOMMAND    0x0112u
#define WM_INITMENUPOPUP 0x0117u
#define WM_MOUSEMOVE     0x0200u
#define WM_LBUTTONDOWN   0x0201u
#define WM_LBUTTONUP     0x0202u
#define WM_RBUTTONDOWN   0x0204u

#define MF_GRAYED        0x0001u
#define MF_DISABLED      0x0002u
#define MF_CHECKED       0x0008u
#define MF_POPUP         0x0010u
#define MF_SEPARATOR     0x0800u
#define TPM_RETURNCMD    0x0100u

#define DT_LEFT          0x0000u
#define DT_CENTER        0x0001u
#define DT_RIGHT         0x0002u
#define DT_VCENTER       0x0004u
#define DT_WORDBREAK     0x0010u
#define DT_SINGLELINE    0x0020u
#define DT_NOCLIP        0x0100u
#define DT_NOPREFIX      0x0800u

#define VK_RETURN        0x0Du
#define VK_MENU          0x12u
#define VK_ESCAPE        0x1Bu
#define VK_LEFT          0x25u
#define VK_UP            0x26u
#define VK_RIGHT         0x27u
#define VK_DOWN          0x28u

/* Classic Windows 95 RGB palette (0x00RRGGBB) */
#define C_FACE           0xC0C0C0u
#define C_HI             0xFFFFFFu
#define C_LIGHT          0xDFDFDFu
#define C_SHADOW         0x808080u
#define C_DKSHADOW       0x404040u
#define C_BLACK          0x000000u
#define C_WHITE          0xFFFFFFu
#define C_NAVY           0x000080u
#define C_GRAYTXT        0x808080u
#define C_TRACK          0xE0E0E0u

#define MENUBAR_H        20
#define TITLEBAR_H       20
#define MENU_ITEM_H      20
#define MENU_SEP_H        8

static inline uint32_t rgb_to_cr(uint32_t rgb) {
    return ((rgb & 0xFFu) << 16) | (rgb & 0xFF00u) | ((rgb >> 16) & 0xFFu);
}

/* ---- compositor state ---- */
static int g_enabled;
static int g_dirty;
static int g_in_flush;
static int g_menu_bar_vis = -1;            /* -1 auto, 0 hidden, 1 forced */
static unsigned g_last_seq, g_last_behind;

/* Clean backdrop saved right before first modal/popup/menu overlay opens. */
static uint8_t *g_bd;
static int      g_bd_w, g_bd_h, g_bd_pitch, g_bd_bpp, g_bd_valid;
static int      g_overlay_active;

/* Dedicated presenter composite buffer: when menu_bar_shown() is active,
 * renders the 20px Win95 Menu Bar in rows 0..MENUBAR_H-1 above the full
 * unclipped client surface (rows MENUBAR_H..MENUBAR_H+ch-1), so the bar
 * never covers the top 20px of the game picture or HUD. */
static uint8_t *g_pres;
static int      g_pres_w, g_pres_h, g_pres_pitch, g_pres_bpp;
static unsigned g_pres_cseq, g_pres_bar_seq;
static int      g_pres_bar_was, g_pres_bar_dirty = 1;
static uint32_t g_pres_last_hmenu;

static inline void mark_bar_dirty(void) {
    g_pres_bar_dirty = 1;
    g_pres_bar_seq++;
}

/* Active ComboBox hover row */
static uint32_t g_combo_open_hwnd;
static int      g_combo_drop_l, g_combo_drop_t, g_combo_drop_r, g_combo_drop_b, g_combo_drop_ih;
static int      g_combo_hover = -1;

/* Active Menu Bar + Cascading Popup Menu state (up to 4 levels) */
#define MAX_MENU_DEPTH 4
typedef struct {
    uint32_t hmenu;
    int      x, y, w, h;
    int      hover;
    int      parent_bar_idx;               /* >=0 if opened from menu bar */
} open_menu_t;
static open_menu_t g_menus[MAX_MENU_DEPTH];
static int         g_nmenus;
static uint32_t    g_menu_owner;
static int         g_bar_hover = -1;
static int         g_popup_modal_active;
static int         g_popup_modal_done;
static int         g_popup_modal_cmd;

/* Current frame target during a flush pass */
static uint8_t *g_px;
static int      g_w, g_h, g_pitch, g_bpp;

/* ---- low-level surface drawing ---- */
static inline void px_set(int x, int y, uint32_t rgb) {
    if (!g_px || x < 0 || y < 0 || x >= g_w || y >= g_h) return;
    uint8_t *p = g_px + (ptrdiff_t)y * g_pitch + (size_t)x * (size_t)(g_bpp / 8);
    if (g_bpp == 32) *(uint32_t *)p = rgb;
    else if (g_bpp == 16) {
        uint32_t r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
        *(uint16_t *)p = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
}
static void px_fill(int l, int t, int r, int b, uint32_t rgb) {
    if (!g_px) return;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > g_w) r = g_w;
    if (b > g_h) b = g_h;
    for (int y = t; y < b; y++)
        for (int x = l; x < r; x++) px_set(x, y, rgb);
}
static void px_hline(int x0, int x1, int y, uint32_t rgb) { px_fill(x0, y, x1, y + 1, rgb); }
static void px_vline(int x, int y0, int y1, uint32_t rgb) { px_fill(x, y0, x + 1, y1, rgb); }
static void px_frame(int l, int t, int r, int b, uint32_t rgb) {
    px_hline(l, r, t, rgb); px_hline(l, r, b - 1, rgb);
    px_vline(l, t, b, rgb); px_vline(r - 1, t, b, rgb);
}
static void px_bevel_raised(int l, int t, int r, int b) {
    px_hline(l, r - 1, t, C_HI);         px_vline(l, t, b - 1, C_HI);
    px_hline(l, r, b - 1, C_DKSHADOW);   px_vline(r - 1, t, b, C_DKSHADOW);
    px_hline(l + 1, r - 2, t + 1, C_LIGHT); px_vline(l + 1, t + 1, b - 2, C_LIGHT);
    px_hline(l + 1, r - 1, b - 2, C_SHADOW); px_vline(r - 2, t + 1, b - 1, C_SHADOW);
}
static void px_bevel_sunken(int l, int t, int r, int b) {
    px_hline(l, r - 1, t, C_SHADOW);     px_vline(l, t, b - 1, C_SHADOW);
    px_hline(l, r, b - 1, C_HI);         px_vline(r - 1, t, b, C_HI);
    px_hline(l + 1, r - 2, t + 1, C_DKSHADOW); px_vline(l + 1, t + 1, b - 2, C_DKSHADOW);
    px_hline(l + 1, r - 1, b - 2, C_LIGHT);    px_vline(r - 2, t + 1, b - 1, C_LIGHT);
}
static void px_bevel_etched(int l, int t, int r, int b) {
    px_frame(l, t, r - 1, b - 1, C_SHADOW);
    px_hline(l + 1, r - 1, t + 1, C_HI);
    px_vline(l + 1, t + 1, b - 1, C_HI);
    px_hline(l, r, b - 1, C_HI);
    px_vline(r - 1, t, b, C_HI);
}
static void px_focus_dots(int l, int t, int r, int b) {
    for (int x = l; x < r; x += 2) { px_set(x, t, C_BLACK); px_set(x, b - 1, C_BLACK); }
    for (int y = t; y < b; y += 2) { px_set(l, y, C_BLACK); px_set(r - 1, y, C_BLACK); }
}
static void px_tri_down(int cx, int cy, uint32_t rgb) {
    for (int row = 0; row < 4; row++)
        px_hline(cx - (3 - row), cx + (3 - row) + 1, cy - 1 + row, rgb);
}
static void px_tri_up(int cx, int cy, uint32_t rgb) {
    for (int row = 0; row < 4; row++)
        px_hline(cx - row, cx + row + 1, cy - 2 + row, rgb);
}
static void px_tri_right(int cx, int cy, uint32_t rgb) {
    for (int col = 0; col < 4; col++)
        px_vline(cx - 1 + col, cy - (3 - col), cy + (3 - col) + 1, rgb);
}
static void px_tri_left(int cx, int cy, uint32_t rgb) {
    for (int col = 0; col < 4; col++)
        px_vline(cx + 1 - col, cy - (3 - col), cy + (3 - col) + 1, rgb);
}
static void px_text(int ox, int oy, int w, int h, const char *txt, uint32_t rgb, uint32_t font, uint32_t fmt) {
    if (!txt || !*txt || w <= 0 || h <= 0) return;
    if (g_px && g_px == g_pres) {
        uint32_t dc = hle_gdi_surface_dc(g_px, g_w, g_h, g_pitch, g_bpp);
        if (!dc) return;
        hle_gdi_dc_set_colors(dc, rgb_to_cr(rgb), rgb_to_cr(C_FACE), 1 /* TRANSPARENT */, font);
        int l = ox, t = oy, r = ox + w, b = oy + h;
        hle_gdi_draw_text_rect(dc, txt, -1, &l, &t, &r, &b, fmt);
        hle_gdi_release_dc(dc);
        return;
    }
    uint32_t dc = hle_gdi_window_dc_for(ox, oy, w, h);
    if (!dc) return;
    hle_gdi_dc_set_colors(dc, rgb_to_cr(rgb), rgb_to_cr(C_FACE), 1 /* TRANSPARENT */, font);
    int l = 0, t = 0, r = w, b = h;
    hle_gdi_draw_text_rect(dc, txt, -1, &l, &t, &r, &b, fmt);
    hle_gdi_window_dc_release(dc);
}
static void px_text_disabled(int ox, int oy, int w, int h, const char *txt, uint32_t font, uint32_t fmt) {
    px_text(ox + 1, oy + 1, w, h, txt, C_HI, font, fmt);
    px_text(ox, oy, w, h, txt, C_GRAYTXT, font, fmt);
}

/* ---- menu bar geometry helpers ---- */
static int menu_bar_shown(uint32_t *out_owner, uint32_t *out_hmenu) {
    if (!g_enabled || g_menu_bar_vis == 0 || hle_smack_active()) return 0;
    uint32_t owner = hle_ui_main_menu_hwnd();
    if (!owner) return 0;
    hle_ui_win_info_t wi;
    if (!hle_ui_get_win_info(owner, &wi) || !wi.menu || !(wi.style & WS_VISIBLE)) return 0;
    if (out_owner) *out_owner = owner;
    if (out_hmenu) *out_hmenu = wi.menu;
    return hle_ui_menu_count(wi.menu) > 0;
}
/* A window behind a modal dialog is disabled, and its menu bar with it. */
static int takes_input(uint32_t hwnd) {
    hle_ui_win_info_t wi;
    return hle_ui_get_win_info(hwnd, &wi) && !(wi.style & 0x08000000u /* WS_DISABLED */);
}
static char mnemonic_of(const char *s) {
    if (!s) return 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] == '&') {
            if (s[i + 1] == '&') { i++; continue; }
            if (s[i + 1]) return (char)toupper((unsigned char)s[i + 1]);
        }
    }
    return 0;
}
static int bar_item_rects(uint32_t hmenu, int *xs, int *ws, int max_n) {
    int n = hle_ui_menu_count(hmenu);
    if (n > max_n) n = max_n;
    int x = 4;
    for (int i = 0; i < n; i++) {
        char txt[64];
        hle_ui_menu_item(hmenu, i, NULL, NULL, NULL, txt, sizeof txt);
        char clean[64]; int k = 0;
        for (int j = 0; txt[j] && k < 63; j++) if (txt[j] != '&') clean[k++] = txt[j];
        clean[k] = 0;
        int tw = 0, th = 0;
        hle_gdi_measure_text(0, clean, k, &tw, &th);
        int iw = tw + 14;
        if (iw < 28) iw = 28;
        xs[i] = x; ws[i] = iw;
        x += iw;
    }
    return n;
}
static void popup_measure(uint32_t hmenu, int *ow, int *oh) {
    int n = hle_ui_menu_count(hmenu);
    int max_l = 60, max_r = 0, total_h = 6;
    for (int i = 0; i < n; i++) {
        uint32_t fl = 0; char txt[64];
        hle_ui_menu_item(hmenu, i, NULL, &fl, NULL, txt, sizeof txt);
        if (fl & MF_SEPARATOR) { total_h += MENU_SEP_H; continue; }
        total_h += MENU_ITEM_H;
        char *tab = strchr(txt, '\t');
        if (tab) *tab++ = 0;
        int lw = 0, rw = 0;
        hle_gdi_measure_text(0, txt, -1, &lw, NULL);
        if (lw > max_l) max_l = lw;
        if (tab && *tab) {
            hle_gdi_measure_text(0, tab, -1, &rw, NULL);
            if (rw > max_r) max_r = rw;
        }
    }
    *ow = 22 + max_l + (max_r ? 18 + max_r : 0) + 20;
    *oh = total_h < 20 ? 20 : total_h;
}
static void open_popup_level(int level, uint32_t hmenu, int x, int y, int parent_bar_idx) {
    if (level < 0 || level >= MAX_MENU_DEPTH || !hmenu) return;
    if (g_menu_owner)
        hle_send(g_menu_owner, WM_INITMENUPOPUP, hmenu, (uint32_t)(parent_bar_idx >= 0 ? parent_bar_idx : 0));
    int mw = 100, mh = 40, sw = 640, sh = 480;
    hle_ui_screen_size(&sw, &sh);
    popup_measure(hmenu, &mw, &mh);
    if (x + mw > sw) x = sw - mw - 2;
    if (y + mh > sh) y = sh - mh - 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    g_menus[level].hmenu = hmenu;
    g_menus[level].x = x; g_menus[level].y = y; g_menus[level].w = mw; g_menus[level].h = mh;
    g_menus[level].hover = -1;
    g_menus[level].parent_bar_idx = parent_bar_idx;
    g_nmenus = level + 1;
    g_dirty = 1;
    if (level == 0) mark_bar_dirty();
}
static void close_all_menus(void) {
    if (g_nmenus > 0) { g_nmenus = 0; g_dirty = 1; mark_bar_dirty(); }
    if (g_bar_hover != -1) { g_bar_hover = -1; mark_bar_dirty(); }
    if (g_popup_modal_active) g_popup_modal_done = 1;
}

/* ---- bitmap blit helper for SS_BITMAP ---- */
static void blit_gdi_bitmap(uint32_t hbmp, int dx, int dy, int dw, int dh) {
    uint8_t *spx = NULL; int sw = 0, sh = 0, spitch = 0, sbpp = 0, topdown = 1, is555 = 0;
    const uint32_t *ctab = NULL;
    if (!hle_gdi_bitmap_info(hbmp, &spx, &sw, &sh, &spitch, &sbpp, &topdown, &ctab, &is555)) return;
    (void)topdown;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    for (int j = 0; j < dh; j++) {
        int sj = j * sh / dh;
        const uint8_t *row = spx + (ptrdiff_t)sj * spitch;
        for (int i = 0; i < dw; i++) {
            int si = i * sw / dw;
            uint32_t rgb = 0;
            if (sbpp == 32) rgb = ((const uint32_t *)row)[si] & 0xFFFFFFu;
            else if (sbpp == 24) rgb = (uint32_t)row[si * 3] | ((uint32_t)row[si * 3 + 1] << 8) | ((uint32_t)row[si * 3 + 2] << 16);
            else if (sbpp == 16) {
                uint32_t v = ((const uint16_t *)row)[si];
                uint32_t r = is555 ? (v >> 10) & 31 : (v >> 11) & 31;
                uint32_t g = is555 ? ((v >> 5) & 31) << 1 : (v >> 5) & 63;
                uint32_t b = v & 31;
                rgb = ((r << 3) << 16) | ((g << 2) << 8) | (b << 3);
            } else if (sbpp == 8) {
                uint8_t idx = row[si];
                rgb = ctab ? (ctab[idx] & 0xFFFFFFu) : (uint32_t)idx * 0x010101u;
            } else if (sbpp == 4) {
                uint8_t b = row[si >> 1];
                uint8_t idx = (si & 1) ? (b & 0xF) : (b >> 4);
                rgb = ctab ? (ctab[idx] & 0xFFFFFFu) : (uint32_t)idx * 0x111111u;
            }
            px_set(dx + i, dy + j, rgb);
        }
    }
}

/* ---- control painting ---- */
static void paint_window_tree(uint32_t hwnd, int is_toplevel);

static void paint_button(const hle_ui_win_info_t *c, int focused, int disabled) {
    uint32_t bs = c->style & 0xFu;
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    if (bs == 0xBu) {                                    /* BS_OWNERDRAW */
        uint32_t st = (c->state ? 1u : 0u) | (focused ? 0x10u : 0u) | (disabled ? 4u : 0u);
        hle_ui_owner_draw_item(c->hwnd, 4 /* ODT_BUTTON */, 0, st, ox, oy, w, h, 0, 0, w, h);
        return;
    }
    if (bs == 7u) {                                      /* BS_GROUPBOX */
        int tw = 0, th = 13;
        if (c->text && *c->text) hle_gdi_measure_text(c->font, c->text, -1, &tw, &th);
        px_bevel_etched(ox, oy + th / 2, ox + w, oy + h);
        if (c->text && *c->text) {
            int gap_r = ox + 8 + tw + 4;
            if (gap_r > ox + w - 4) gap_r = ox + w - 4;
            px_fill(ox + 6, oy, gap_r, oy + th + 1, C_FACE);
            if (disabled) px_text_disabled(ox + 8, oy, w - 12, th + 2, c->text, c->font, DT_SINGLELINE);
            else px_text(ox + 8, oy, w - 12, th + 2, c->text, C_BLACK, c->font, DT_SINGLELINE);
        }
        return;
    }
    if (bs == 2u || bs == 3u || bs == 5u || bs == 6u) {  /* CHECKBOX / 3STATE */
        int right = (c->style & 0x20u) != 0;             /* BS_RIGHTBUTTON */
        int bx = right ? (ox + w - 14) : ox;
        int by = oy + (h - 13) / 2;
        px_bevel_sunken(bx, by, bx + 13, by + 13);
        px_fill(bx + 2, by + 2, bx + 11, by + 11, disabled || c->check == 2 ? C_FACE : C_WHITE);
        if (c->check) {
            uint32_t cc = disabled || c->check == 2 ? C_SHADOW : C_BLACK;
            /* crisp 7x7 checkmark */
            px_set(bx + 3, by + 6, cc); px_set(bx + 3, by + 7, cc);
            px_set(bx + 4, by + 7, cc); px_set(bx + 4, by + 8, cc);
            px_set(bx + 5, by + 8, cc); px_set(bx + 5, by + 9, cc);
            px_set(bx + 6, by + 7, cc); px_set(bx + 6, by + 8, cc);
            px_set(bx + 7, by + 6, cc); px_set(bx + 7, by + 7, cc);
            px_set(bx + 8, by + 5, cc); px_set(bx + 8, by + 6, cc);
            px_set(bx + 9, by + 4, cc); px_set(bx + 9, by + 5, cc);
        }
        int tx = right ? ox : (ox + 17), tw = w - 17;
        uint32_t fmt = DT_SINGLELINE | DT_VCENTER | (right ? DT_RIGHT : DT_LEFT);
        if (disabled) px_text_disabled(tx, oy, tw, h, c->text, c->font, fmt);
        else px_text(tx, oy, tw, h, c->text, C_BLACK, c->font, fmt);
        if (focused && tw > 4) px_focus_dots(tx - 1, oy + 1, tx + tw, oy + h - 1);
        return;
    }
    if (bs == 4u || bs == 9u) {                          /* RADIOBUTTON */
        int right = (c->style & 0x20u) != 0;             /* BS_RIGHTBUTTON */
        int cx = (right ? (ox + w - 8) : (ox + 6)), cy = oy + h / 2;
        for (int dy = -6; dy <= 6; dy++) {
            for (int dx = -6; dx <= 6; dx++) {
                int d2 = dx * dx + dy * dy;
                if (d2 <= 36 && d2 >= 24) px_set(cx + dx, cy + dy, (dx + dy < 0) ? C_SHADOW : C_HI);
                else if (d2 < 24 && d2 >= 16) px_set(cx + dx, cy + dy, (dx + dy < 0) ? C_DKSHADOW : C_LIGHT);
                else if (d2 < 16) px_set(cx + dx, cy + dy, disabled ? C_FACE : C_WHITE);
            }
        }
        if (c->check) {
            uint32_t dc = disabled ? C_SHADOW : C_BLACK;
            px_fill(cx - 1, cy - 2, cx + 2, cy + 3, dc);
            px_fill(cx - 2, cy - 1, cx + 3, cy + 2, dc);
        }
        int tx = right ? ox : (ox + 17), tw = w - 17;
        uint32_t fmt = DT_SINGLELINE | DT_VCENTER | (right ? DT_RIGHT : DT_LEFT);
        if (disabled) px_text_disabled(tx, oy, tw, h, c->text, c->font, fmt);
        else px_text(tx, oy, tw, h, c->text, C_BLACK, c->font, fmt);
        if (focused && tw > 4) px_focus_dots(tx - 1, oy + 1, tx + tw, oy + h - 1);
        return;
    }
    /* PUSHBUTTON / DEFPUSHBUTTON */
    int def = (bs == 1u);
    int il = ox, it = oy, ir = ox + w, ib = oy + h;
    if (def) { px_frame(il, it, ir, ib, C_BLACK); il++; it++; ir--; ib--; }
    px_fill(il, it, ir, ib, C_FACE);
    if (c->state) {
        px_frame(il, it, ir, ib, C_SHADOW);
    } else {
        px_bevel_raised(il, it, ir, ib);
    }
    int shift = c->state ? 1 : 0;
    if (disabled) px_text_disabled(ox + 3 + shift, oy + 2 + shift, w - 6, h - 4, c->text, c->font, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    else px_text(ox + 3 + shift, oy + 2 + shift, w - 6, h - 4, c->text, C_BLACK, c->font, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (focused && w > 10 && h > 10) px_focus_dots(ox + 4, oy + 4, ox + w - 4, oy + h - 4);
}

static void paint_static(const hle_ui_win_info_t *c, int disabled) {
    uint32_t ss = c->style & 0x1Fu;
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    if (ss == 0xDu) {                                    /* SS_OWNERDRAW */
        hle_ui_owner_draw_item(c->hwnd, 5 /* ODT_STATIC */, 0, 0, ox, oy, w, h, 0, 0, w, h);
        return;
    }
    /* Subclassed Static (e.g., Hellbender CQuickStatic): let custom OnPaint draw;
     * only fall through to default Static text/bitmap if it chains to hle.Static. */
    if (c->proc && c->proc != hle_resolve("hle.Static")) {
        if (hle_ui_static_paint_dispatch(c->hwnd)) return;
    }
    if (ss == 0xEu) {                                    /* SS_BITMAP */
        uint32_t hb = c->extra0;
        if (hb && hb < 0x10000u) hb = hle_ui_load_bitmap_res(c->hinst, hb);
        if (hb) blit_gdi_bitmap(hb, ox, oy, w, h);
        return;
    }
    if (ss == 4u) { px_fill(ox, oy, ox + w, oy + h, C_BLACK); return; }
    if (ss == 5u) { px_fill(ox, oy, ox + w, oy + h, C_SHADOW); return; }
    if (ss == 6u) { px_fill(ox, oy, ox + w, oy + h, C_WHITE); return; }
    if (ss == 7u) { px_frame(ox, oy, ox + w, oy + h, C_BLACK); return; }
    if (ss == 8u) { px_frame(ox, oy, ox + w, oy + h, C_SHADOW); return; }
    if (ss == 9u) { px_frame(ox, oy, ox + w, oy + h, C_WHITE); return; }
    if (ss == 0x10u) { px_hline(ox, ox + w, oy, C_SHADOW); px_hline(ox, ox + w, oy + 1, C_HI); return; }
    if (ss == 0x11u) { px_vline(ox, oy, oy + h, C_SHADOW); px_vline(ox + 1, oy, oy + h, C_HI); return; }
    if (ss == 0x12u) { px_bevel_etched(ox, oy, ox + w, oy + h); return; }
    if (c->style & WS_BORDER) px_frame(ox, oy, ox + w, oy + h, C_BLACK);
    if (!c->text || !*c->text) return;
    uint32_t fmt = (ss == 1u ? DT_CENTER : ss == 2u ? DT_RIGHT : DT_LEFT) |
                   ((ss == 0xBu || ss == 0xCu) ? DT_SINGLELINE : DT_WORDBREAK) |
                   ((c->style & 0x80u) ? DT_NOPREFIX : 0u);
    if (disabled) px_text_disabled(ox, oy, w, h, c->text, c->font, fmt);
    else px_text(ox, oy, w, h, c->text, C_BLACK, c->font, fmt);
}

static void paint_edit(const hle_ui_win_info_t *c, int focused, int disabled) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    int ro = (c->style & 0x800u) != 0;                   /* ES_READONLY */
    int ml = (c->style & 0x004u) != 0;                   /* ES_MULTILINE */
    int pw = (c->style & 0x020u) != 0;                   /* ES_PASSWORD */
    px_bevel_sunken(ox, oy, ox + w, oy + h);
    px_fill(ox + 2, oy + 2, ox + w - 2, oy + h - 2, (disabled || ro) ? C_FACE : C_WHITE);
    char disp[512];
    const char *src = c->text ? c->text : "";
    if (pw) {
        size_t n = strlen(src);
        if (n >= sizeof disp) n = sizeof disp - 1;
        memset(disp, '*', n); disp[n] = 0;
        src = disp;
    }
    uint32_t fmt = DT_NOPREFIX | (ml ? DT_WORDBREAK : (DT_SINGLELINE | DT_VCENTER));
    if (disabled) px_text_disabled(ox + 4, oy + 3, w - 8, h - 6, src, c->font, fmt);
    else px_text(ox + 4, oy + 3, w - 8, h - 6, src, C_BLACK, c->font, fmt);
    if (focused && !disabled && !ro && !ml) {
        int pos = c->sel0;
        int slen = (int)strlen(src);
        if (pos < 0) pos = 0;
        if (pos > slen) pos = slen;
        int cw = 0, ch = 13;
        if (pos > 0) hle_gdi_measure_text(c->font, src, pos, &cw, &ch);
        int cx = ox + 4 + cw;
        if (cx >= ox + 3 && cx < ox + w - 3)
            px_vline(cx, oy + 4, oy + h - 4, C_BLACK);
    }
}

static void paint_scrollbar_v(int l, int t, int r, int b, int top, int vis, int total) {
    int bh = r - l;
    if (b - t < bh * 2 + 4) bh = (b - t) / 2;
    px_fill(l, t, r, b, C_TRACK);
    /* up button */
    px_fill(l, t, r, t + bh, C_FACE); px_bevel_raised(l, t, r, t + bh);
    px_tri_up((l + r) / 2, t + bh / 2, C_BLACK);
    /* down button */
    px_fill(l, b - bh, r, b, C_FACE); px_bevel_raised(l, b - bh, r, b);
    px_tri_down((l + r) / 2, b - bh + bh / 2, C_BLACK);
    /* thumb */
    int track = (b - bh) - (t + bh);
    if (track > 6 && total > vis && vis > 0) {
        int th = track * vis / total;
        if (th < 10) th = 10;
        if (th > track) th = track;
        int max_top = total - vis;
        int ty = t + bh + (max_top > 0 ? (track - th) * top / max_top : 0);
        px_fill(l, ty, r, ty + th, C_FACE);
        px_bevel_raised(l, ty, r, ty + th);
    }
}

static void paint_listbox(const hle_ui_win_info_t *c, int focused, int disabled) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    int ih = c->item_h > 0 ? c->item_h : 14;
    px_bevel_sunken(ox, oy, ox + w, oy + h);
    px_fill(ox + 2, oy + 2, ox + w - 2, oy + h - 2, disabled ? C_FACE : C_WHITE);
    int vis = (h - 4) / ih;
    if (vis < 1) vis = 1;
    int has_sb = c->nitems > vis || (c->style & 0x00200000u /* WS_VSCROLL */);
    int lw = w - 4 - (has_sb ? 16 : 0);
    if (has_sb && w > 22) paint_scrollbar_v(ox + w - 18, oy + 2, ox + w - 2, oy + h - 2, c->top, vis, c->nitems);
    int od = (c->style & 0x30u) != 0;                    /* LBS_OWNERDRAWFIXED / VARIABLE */
    for (int r = 0; r < vis && c->top + r < c->nitems; r++) {
        int idx = c->top + r;
        int ry = oy + 2 + r * ih;
        if (od) {
            uint32_t st = (idx == c->cursel ? 1u : 0u) | (focused && idx == c->cursel ? 0x10u : 0u);
            hle_ui_owner_draw_item(c->hwnd, 2 /* ODT_LISTBOX */, idx, st, ox + 2, ry, lw, ih, 0, 0, lw, ih);
        } else {
            int sel = (idx == c->cursel);
            if (sel) px_fill(ox + 2, ry, ox + 2 + lw, ry + ih, C_NAVY);
            const char *txt = hle_ui_get_item_text(c->hwnd, idx, NULL);
            if (txt) px_text(ox + 5, ry, lw - 6, ih, txt, sel ? C_WHITE : (disabled ? C_GRAYTXT : C_BLACK), c->font, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
            if (sel && focused) px_focus_dots(ox + 2, ry, ox + 2 + lw, ry + ih);
        }
    }
}

static void paint_combobox(const hle_ui_win_info_t *c, int focused, int disabled) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    px_bevel_sunken(ox, oy, ox + w, oy + h);
    px_fill(ox + 2, oy + 2, ox + w - 2, oy + h - 2, disabled ? C_FACE : C_WHITE);
    /* Right 16px dropdown arrow button */
    int bl = ox + w - 18, bt = oy + 2, br = ox + w - 2, bb = oy + h - 2;
    if (bl > ox + 2) {
        px_fill(bl, bt, br, bb, C_FACE);
        if (c->dropped) px_frame(bl, bt, br, bb, C_SHADOW);
        else px_bevel_raised(bl, bt, br, bb);
        px_tri_down((bl + br) / 2, (bt + bb) / 2, disabled ? C_GRAYTXT : C_BLACK);
    }
    int fw = w - 22;
    if (fw <= 2) return;
    if (c->style & 0x30u) {                              /* CBS_OWNERDRAWFIXED / VARIABLE */
        uint32_t st = 0x1000u /* ODS_COMBOBOXEDIT */ | (focused ? 0x10u : 0u) | (disabled ? 4u : 0u);
        hle_ui_owner_draw_item(c->hwnd, 3 /* ODT_COMBOBOX */, c->cursel, st, ox, oy, w, h, 3, 3, w - 19, h - 3);
    } else {
        const char *txt = (c->cursel >= 0) ? hle_ui_get_item_text(c->hwnd, c->cursel, NULL) : c->text;
        int hi = focused && !c->dropped && !disabled;
        if (hi) px_fill(ox + 3, oy + 3, ox + 3 + fw, oy + h - 3, C_NAVY);
        if (txt && *txt)
            px_text(ox + 5, oy + 3, fw - 4, h - 6, txt, hi ? C_WHITE : (disabled ? C_GRAYTXT : C_BLACK), c->font, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        if (hi) px_focus_dots(ox + 3, oy + 3, ox + 3 + fw, oy + h - 3);
    }
}

static void paint_trackbar(const hle_ui_win_info_t *c, int focused) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    int vert = (c->style & 2u) != 0;                     /* TBS_VERT */
    int span = c->rmax > c->rmin ? c->rmax - c->rmin : 1;
    int pos = c->pos < c->rmin ? c->rmin : c->pos > c->rmax ? c->rmax : c->pos;
    if (!vert) {
        int cy = oy + h / 2;
        px_bevel_sunken(ox + 5, cy - 2, ox + w - 5, cy + 3);
        px_fill(ox + 7, cy, ox + w - 7, cy + 1, C_WHITE);
        /* ticks */
        for (int i = 0; i <= 4; i++) {
            int tx = ox + 8 + (w - 16) * i / 4;
            px_vline(tx, cy + 6, cy + 9, C_BLACK);
        }
        int tx = ox + 8 + (w - 16) * (pos - c->rmin) / span;
        int tl = tx - 5, tr = tx + 6, tt = cy - 9, tb = cy + 9;
        if (tt < oy + 1) tt = oy + 1;
        if (tb > oy + h - 1) tb = oy + h - 1;
        px_fill(tl, tt, tr, tb, C_FACE);
        px_bevel_raised(tl, tt, tr, tb);
    } else {
        int cx = ox + w / 2;
        px_bevel_sunken(cx - 2, oy + 5, cx + 3, oy + h - 5);
        int ty = oy + 8 + (h - 16) * (pos - c->rmin) / span;
        px_fill(cx - 8, ty - 5, cx + 8, ty + 6, C_FACE);
        px_bevel_raised(cx - 8, ty - 5, cx + 8, ty + 6);
    }
    if (focused) px_focus_dots(ox, oy, ox + w, oy + h);
}

static void paint_progress(const hle_ui_win_info_t *c) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    px_bevel_sunken(ox, oy, ox + w, oy + h);
    px_fill(ox + 2, oy + 2, ox + w - 2, oy + h - 2, C_FACE);
    int span = c->rmax > c->rmin ? c->rmax - c->rmin : 100;
    int pos = c->pos < c->rmin ? c->rmin : c->pos > c->rmax ? c->rmax : c->pos;
    int fw = (w - 6) * (pos - c->rmin) / span;
    for (int x = 0; x < fw; x += 10) {
        int bw = fw - x < 8 ? fw - x : 8;
        px_fill(ox + 3 + x, oy + 3, ox + 3 + x + bw, oy + h - 3, C_NAVY);
    }
}

static void paint_updown(const hle_ui_win_info_t *c) {
    int ox = c->ox, oy = c->oy, w = c->w, h = c->h;
    int horiz = (c->style & 0x40u) != 0;
    if (!horiz) {
        int mh = h / 2;
        px_fill(ox, oy, ox + w, oy + mh, C_FACE);
        if (c->state == 1) px_frame(ox, oy, ox + w, oy + mh, C_SHADOW);
        else px_bevel_raised(ox, oy, ox + w, oy + mh);
        px_tri_up(ox + w / 2, oy + mh / 2, C_BLACK);

        px_fill(ox, oy + mh, ox + w, oy + h, C_FACE);
        if (c->state == 2) px_frame(ox, oy + mh, ox + w, oy + h, C_SHADOW);
        else px_bevel_raised(ox, oy + mh, ox + w, oy + h);
        px_tri_down(ox + w / 2, oy + mh + (h - mh) / 2, C_BLACK);
    } else {
        int mw = w / 2;
        px_fill(ox, oy, ox + mw, oy + h, C_FACE);
        if (c->state == 2) px_frame(ox, oy, ox + mw, oy + h, C_SHADOW);
        else px_bevel_raised(ox, oy, ox + mw, oy + h);
        px_tri_left(ox + mw / 2, oy + h / 2, C_BLACK);

        px_fill(ox + mw, oy, ox + w, oy + h, C_FACE);
        if (c->state == 1) px_frame(ox + mw, oy, ox + w, oy + h, C_SHADOW);
        else px_bevel_raised(ox + mw, oy, ox + w, oy + h);
        px_tri_right(ox + mw + (w - mw) / 2, oy + h / 2, C_BLACK);
    }
}

static void paint_dialog_chrome_and_body(const hle_ui_win_info_t *d, int is_toplevel) {
    int ox = d->ox, oy = d->oy, w = d->w, h = d->h;
    int has_cap = is_toplevel && ((d->style & WS_CAPTION) == WS_CAPTION);
    int th = has_cap ? TITLEBAR_H : 0;
    if (is_toplevel) {
        int fl = ox - 3, ft = oy - th - 3, fr = ox + w + 3, fb = oy + h + 3;
        px_fill(fl, ft, fr, fb, C_FACE);
        px_bevel_raised(fl, ft, fr, fb);
        if (has_cap) {
            px_fill(ox, oy - th, ox + w, oy - 1, C_NAVY);
            int cap_w = (d->style & WS_SYSMENU) ? (w - 22) : (w - 6);
            px_text(ox + 4, oy - th + 1, cap_w, th - 2, d->text, C_WHITE, 0, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
            if (d->style & WS_SYSMENU) {
                int xl = ox + w - 18, xt = oy - th + 2, xr = ox + w - 2, xb = oy - 3;
                px_fill(xl, xt, xr, xb, C_FACE);
                px_bevel_raised(xl, xt, xr, xb);
                int cx = (xl + xr) / 2, cy = (xt + xb) / 2;
                for (int k = -3; k <= 3; k++) {
                    px_set(cx + k, cy + k, C_BLACK); px_set(cx + k + 1, cy + k, C_BLACK);
                    px_set(cx + k, cy - k, C_BLACK); px_set(cx + k + 1, cy - k, C_BLACK);
                }
            }
        }
    } else {
        /* Child dialog (e.g., PropertySheet page): flat face fill, no title bar! */
        px_fill(ox, oy, ox + w, oy + h, C_FACE);
    }
    /* Let dialog paint its own background artwork FIRST (e.g., Quick Config 265!). */
    uint32_t dc = hle_gdi_window_dc_for(ox, oy, w, h);
    if (dc) {
        hle_send(d->hwnd, WM_ERASEBKGND, dc, 0);
        hle_gdi_window_dc_release(dc);
    }
    hle_send(d->hwnd, WM_PAINT, 0, 0);
}

static void paint_window_tree(uint32_t hwnd, int is_toplevel) {
    hle_ui_win_info_t wi;
    if (!hle_ui_get_win_info(hwnd, &wi) || !(wi.style & WS_VISIBLE)) return;
    int focused = (hle_focus_window() == hwnd);
    int disabled = (wi.style & WS_DISABLED) != 0;

    switch (wi.kind) {
    case HLE_K_DIALOG:
        paint_dialog_chrome_and_body(&wi, is_toplevel);
        break;
    case HLE_K_BUTTON:
        paint_button(&wi, focused, disabled);
        return;
    case HLE_K_STATIC:
        paint_static(&wi, disabled);
        return;
    case HLE_K_EDIT:
        paint_edit(&wi, focused, disabled);
        return;
    case HLE_K_LISTBOX:
        paint_listbox(&wi, focused, disabled);
        return;
    case HLE_K_COMBOBOX:
        paint_combobox(&wi, focused, disabled);
        return;
    case HLE_K_TRACKBAR:
        paint_trackbar(&wi, focused);
        return;
    case HLE_K_PROGRESS:
        paint_progress(&wi);
        return;
    case HLE_K_UPDOWN:
        paint_updown(&wi);
        return;
    default:
        if (is_toplevel && hle_ui_is_popup_dialog(hwnd))
            paint_dialog_chrome_and_body(&wi, 1);
        else if (!is_toplevel)
            hle_send(hwnd, WM_PAINT, 0, 0);
        break;
    }

    uint32_t kids[256];
    int nk = hle_ui_enum_children(hwnd, kids, 256);
    for (int i = 0; i < nk; i++) paint_window_tree(kids[i], 0);
}

/* ---- ComboBox topmost dropdown overlay ---- */
static uint32_t find_dropped_combo(void) {
    uint32_t tops[64];
    int nt = hle_ui_enum_toplevel(tops, 64);
    for (int ti = nt - 1; ti >= 0; ti--) {
        uint32_t stack[256];
        int sp = 0;
        stack[sp++] = tops[ti];
        while (sp > 0) {
            uint32_t h = stack[--sp];
            hle_ui_win_info_t wi;
            if (!hle_ui_get_win_info(h, &wi) || !(wi.style & WS_VISIBLE)) continue;
            if (wi.kind == HLE_K_COMBOBOX && wi.dropped) return h;
            uint32_t kids[256];
            int nk = hle_ui_enum_children(h, kids, 256);
            for (int k = 0; k < nk && sp < 256; k++) stack[sp++] = kids[k];
        }
    }
    return 0;
}
static void paint_combo_dropdown(uint32_t hwnd) {
    hle_ui_win_info_t c;
    if (!hle_ui_get_win_info(hwnd, &c) || !c.dropped) { g_combo_open_hwnd = 0; return; }
    int ih = c.item_h > 0 ? c.item_h : 15;
    int rows = c.nitems > 0 ? c.nitems : 1;
    int max_h = c.drop_h > c.h + ih ? c.drop_h - c.h : 140;
    if (max_h > 200) max_h = 200;
    int lh = rows * ih + 4;
    if (lh > max_h) lh = max_h;
    int dl = c.ox, dr = c.ox + c.w;
    int dt = c.oy + c.h, db = dt + lh;
    if (db > g_h - 2 && c.oy - lh >= 2) { db = c.oy; dt = c.oy - lh; }
    g_combo_open_hwnd = hwnd;
    g_combo_drop_l = dl; g_combo_drop_t = dt; g_combo_drop_r = dr; g_combo_drop_b = db; g_combo_drop_ih = ih;

    px_fill(dl, dt, dr, db, C_WHITE);
    px_frame(dl, dt, dr, db, C_BLACK);
    int vis = (db - dt - 4) / ih;
    if (vis < 1) vis = 1;
    int od = (c.style & 0x30u) != 0;
    for (int r = 0; r < vis && r < c.nitems; r++) {
        int ry = dt + 2 + r * ih;
        int hi = (g_combo_hover == r) || (g_combo_hover < 0 && r == c.cursel);
        if (od) {
            hle_ui_owner_draw_item(c.hwnd, 3 /* ODT_COMBOBOX */, r, hi ? 1u : 0u,
                                   dl + 2, ry, dr - dl - 4, ih, 0, 0, dr - dl - 4, ih);
        } else {
            if (hi) px_fill(dl + 2, ry, dr - 2, ry + ih, C_NAVY);
            const char *txt = hle_ui_get_item_text(c.hwnd, r, NULL);
            if (txt) px_text(dl + 5, ry, dr - dl - 10, ih, txt, hi ? C_WHITE : C_BLACK, c.font, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
    }
}

/* ---- Menu Bar & Popup Menu painting ---- */
static void paint_menu_bar(void) {
    uint32_t owner = 0, hmenu = 0;
    if (!menu_bar_shown(&owner, &hmenu)) return;
    px_fill(0, 0, g_w, MENUBAR_H, C_FACE);
    px_hline(0, g_w, MENUBAR_H - 1, C_SHADOW);
    int xs[32], ws[32];
    int n = bar_item_rects(hmenu, xs, ws, 32);
    int active_bar = (g_nmenus > 0) ? g_menus[0].parent_bar_idx : -1;
    for (int i = 0; i < n; i++) {
        char txt[64]; uint32_t fl = 0;
        hle_ui_menu_item(hmenu, i, NULL, &fl, NULL, txt, sizeof txt);
        int sel = (i == active_bar) || (g_nmenus == 0 && i == g_bar_hover);
        if (sel) {
            px_fill(xs[i], 1, xs[i] + ws[i], MENUBAR_H - 2, C_NAVY);
            px_text(xs[i], 1, ws[i], MENUBAR_H - 3, txt, C_WHITE, 0, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            px_text(xs[i], 1, ws[i], MENUBAR_H - 3, txt, (fl & (MF_GRAYED | MF_DISABLED)) ? C_GRAYTXT : C_BLACK, 0, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
}
static void paint_popup_menus(void) {
    for (int lv = 0; lv < g_nmenus; lv++) {
        open_menu_t *m = &g_menus[lv];
        px_fill(m->x, m->y, m->x + m->w, m->y + m->h, C_FACE);
        px_bevel_raised(m->x, m->y, m->x + m->w, m->y + m->h);
        int n = hle_ui_menu_count(m->hmenu);
        int y = m->y + 3;
        for (int i = 0; i < n; i++) {
            uint32_t id = 0, fl = 0, sub = 0; char txt[64];
            hle_ui_menu_item(m->hmenu, i, &id, &fl, &sub, txt, sizeof txt);
            if (fl & MF_SEPARATOR) {
                px_hline(m->x + 4, m->x + m->w - 4, y + 3, C_SHADOW);
                px_hline(m->x + 4, m->x + m->w - 4, y + 4, C_HI);
                y += MENU_SEP_H;
                continue;
            }
            int dis = (fl & (MF_GRAYED | MF_DISABLED)) != 0;
            int hi = (i == m->hover) && !dis;
            if (hi) px_fill(m->x + 3, y, m->x + m->w - 3, y + MENU_ITEM_H, C_NAVY);
            uint32_t fg = hi ? C_WHITE : (dis ? C_GRAYTXT : C_BLACK);
            if (fl & MF_CHECKED) {
                int cx = m->x + 7, cy = y + 9;
                px_set(cx, cy, fg); px_set(cx + 1, cy + 1, fg); px_set(cx + 2, cy + 2, fg);
                px_set(cx + 3, cy + 1, fg); px_set(cx + 4, cy, fg); px_set(cx + 5, cy - 1, fg);
                px_set(cx + 6, cy - 2, fg);
            }
            char *tab = strchr(txt, '\t');
            if (tab) *tab++ = 0;
            if (dis && !hi) px_text_disabled(m->x + 20, y, m->w - 36, MENU_ITEM_H, txt, 0, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            else px_text(m->x + 20, y, m->w - 36, MENU_ITEM_H, txt, fg, 0, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            if (tab && *tab)
                px_text(m->x + 20, y, m->w - 38, MENU_ITEM_H, tab, fg, 0, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            if (sub)
                px_tri_right(m->x + m->w - 11, y + MENU_ITEM_H / 2, fg);
            y += MENU_ITEM_H;
        }
    }
}

/* ---- backdrop save/restore ---- */
static void backdrop_save(void) {
    size_t sz = (size_t)g_pitch * (size_t)g_h;
    if (!g_px || sz == 0) return;
    if (!g_bd || g_bd_w != g_w || g_bd_h != g_h || g_bd_pitch != g_pitch || g_bd_bpp != g_bpp) {
        free(g_bd);
        g_bd = (uint8_t *)malloc(sz);
        g_bd_w = g_w; g_bd_h = g_h; g_bd_pitch = g_pitch; g_bd_bpp = g_bpp;
    }
    if (g_bd) { memcpy(g_bd, g_px, sz); g_bd_valid = 1; }
    hle_gdi_behind(g_bd);
}
static void backdrop_restore(void) {
    if (!g_bd_valid || !g_bd || !g_px) return;
    if (g_bd_w != g_w || g_bd_h != g_h || g_bd_pitch != g_pitch || g_bd_bpp != g_bpp) return;
    memcpy(g_px, g_bd, (size_t)g_pitch * (size_t)g_h);
}

/* ---- public win32hle.h API ---- */
void hle_ui_paint_enable(int on) { g_enabled = on != 0; if (g_enabled) { g_dirty = 1; mark_bar_dirty(); } }
int  hle_ui_paint_enabled(void)  { return g_enabled; }
int  hle_ui_in_paint_pass(void)  { return g_in_flush; }
void hle_ui_paint_invalidate(void) { g_dirty = 1; mark_bar_dirty(); }
void hle_ui_paint_menu_bar_visible(int on) {
    if (g_menu_bar_vis != on) { g_menu_bar_vis = on; g_dirty = 1; mark_bar_dirty(); }
}
int  hle_ui_paint_menu_bar_height(void) { return menu_bar_shown(NULL, NULL) ? MENUBAR_H : 0; }
uint32_t hle_ui_paint_menu_owner(void) { return g_nmenus > 0 && !g_popup_modal_active ? g_menu_owner : 0u; }
int  hle_ui_paint_has_dialog(void) {
    uint32_t tops[64];
    int nt = hle_ui_enum_toplevel(tops, 64);
    for (int i = 0; i < nt; i++) if (hle_ui_is_popup_dialog(tops[i])) return 1;
    return g_nmenus > 0;
}

int hle_ui_present_frame(const uint8_t **px, int *w, int *h, int *pitch, int *bpp, unsigned *seq) {
    const uint8_t *cpx = NULL;
    int cw = 0, ch = 0, cpitch = 0, cbpp = 0;
    unsigned cseq = 0;
    if (!hle_gdi_window_frame(&cpx, &cw, &ch, &cpitch, &cbpp, &cseq) || !cpx) return 0;

    uint32_t owner = 0, hmenu = 0;
    int bar_on = menu_bar_shown(&owner, &hmenu);
    if (bar_on != g_pres_bar_was) {
        g_pres_bar_was = bar_on;
        mark_bar_dirty();
    }
    if (!bar_on) {
        *px = cpx; *w = cw; *h = ch; *pitch = cpitch; *bpp = cbpp;
        if (seq) *seq = cseq + g_pres_bar_seq;
        return 1;
    }
    if (hmenu != g_pres_last_hmenu) {
        g_pres_last_hmenu = hmenu;
        mark_bar_dirty();
    }

    int ph = ch + MENUBAR_H;
    int geom_changed = (!g_pres || g_pres_w != cw || g_pres_h != ph || g_pres_pitch != cpitch || g_pres_bpp != cbpp);
    if (geom_changed) {
        free(g_pres);
        g_pres = (uint8_t *)malloc((size_t)cpitch * (size_t)ph);
        if (!g_pres) {
            *px = cpx; *w = cw; *h = ch; *pitch = cpitch; *bpp = cbpp;
            if (seq) *seq = cseq + g_pres_bar_seq;
            return 1;
        }
        g_pres_w = cw; g_pres_h = ph; g_pres_pitch = cpitch; g_pres_bpp = cbpp;
        g_pres_bar_dirty = 1;
        g_pres_cseq = ~cseq;
    }
    if (g_pres_bar_dirty) {
        uint8_t *sp = g_px; int sw = g_w, sh = g_h, spt = g_pitch, sbp = g_bpp;
        g_px = g_pres; g_w = cw; g_h = MENUBAR_H; g_pitch = cpitch; g_bpp = cbpp;
        paint_menu_bar();
        g_px = sp; g_w = sw; g_h = sh; g_pitch = spt; g_bpp = sbp;
        g_pres_bar_dirty = 0;
    }
    if (cseq != g_pres_cseq || geom_changed) {
        memcpy(g_pres + (size_t)MENUBAR_H * (size_t)cpitch, cpx, (size_t)cpitch * (size_t)ch);
        g_pres_cseq = cseq;
    }
    *px = g_pres; *w = cw; *h = ph; *pitch = cpitch; *bpp = cbpp;
    if (seq) *seq = cseq + g_pres_bar_seq;
    return 1;
}

void hle_ui_paint_flush(void) {
    if (!g_enabled || g_in_flush) return;
    const uint8_t *cpx = NULL;
    unsigned seq = 0;
    if (!hle_gdi_window_frame(&cpx, &g_w, &g_h, &g_pitch, &g_bpp, &seq) || !cpx) return;
    g_px = (uint8_t *)cpx;

    uint32_t tops[64];
    int nt = hle_ui_enum_toplevel(tops, 64);
    uint32_t dlgs[64];
    int ndlgs = 0;
    for (int i = 0; i < nt; i++)
        if (hle_ui_is_popup_dialog(tops[i])) dlgs[ndlgs++] = tops[i];
    uint32_t combo = find_dropped_combo();
    int has_overlay = (ndlgs > 0 || g_nmenus > 0 || combo != 0);
    int bar_on = menu_bar_shown(NULL, NULL);
    int bar_toggled = (bar_on != g_pres_bar_was);

    /* A window beneath has drawn (into the backdrop): put the picture together again. */
    if (g_overlay_active && hle_gdi_behind_seq() != g_last_behind) g_dirty = 1;

    if (!g_dirty && (has_overlay == g_overlay_active) && !bar_toggled) return;

    g_in_flush = 1;
    g_dirty = 0;
    g_last_behind = hle_gdi_behind_seq();

    if (has_overlay) {
        if (!g_overlay_active || g_bd_w != g_w || g_bd_h != g_h || g_bd_pitch != g_pitch || g_bd_bpp != g_bpp) {
            backdrop_save();                             /* a new mode's picture too, no dialog in it yet */
            g_overlay_active = 1;
        } else {
            backdrop_restore();
            hle_gdi_behind(g_bd);                        /* a new surface of the same size forgot it */
        }
        for (int i = 0; i < ndlgs; i++) paint_window_tree(dlgs[i], 1);
        if (combo) paint_combo_dropdown(combo);
        else g_combo_open_hwnd = 0;
        if (g_nmenus > 0) paint_popup_menus();
        hle_gdi_window_touched();
    } else if (g_overlay_active) {
        backdrop_restore();
        g_overlay_active = 0;
        g_bd_valid = 0;
        hle_gdi_behind(NULL);
        g_combo_open_hwnd = 0;
        hle_gdi_window_touched();
    } else if (bar_toggled || (bar_on && g_pres_bar_dirty)) {
        hle_gdi_window_touched();
    }

    hle_gdi_window_frame(&cpx, &g_w, &g_h, &g_pitch, &g_bpp, &g_last_seq);
    g_in_flush = 0;
}

/* ---- interactive mouse & keyboard routing ---- */
static int popup_hit_item(const open_menu_t *m, int sx, int sy, int *out_iy) {
    if (sx < m->x + 2 || sx >= m->x + m->w - 2 || sy < m->y + 2 || sy >= m->y + m->h - 2) return -1;
    int n = hle_ui_menu_count(m->hmenu), y = m->y + 3;
    for (int i = 0; i < n; i++) {
        uint32_t fl = 0;
        hle_ui_menu_item(m->hmenu, i, NULL, &fl, NULL, NULL, 0);
        int ih = (fl & MF_SEPARATOR) ? MENU_SEP_H : MENU_ITEM_H;
        if (sy >= y && sy < y + ih) { if (out_iy) *out_iy = y; return (fl & MF_SEPARATOR) ? -1 : i; }
        y += ih;
    }
    return -1;
}
static void activate_menu_item(int lv, int idx) {
    uint32_t id = 0, fl = 0, sub = 0;
    if (!hle_ui_menu_item(g_menus[lv].hmenu, idx, &id, &fl, &sub, NULL, 0)) return;
    if (fl & (MF_GRAYED | MF_DISABLED | MF_SEPARATOR)) return;
    if (sub) {
        int iy = g_menus[lv].y + 3;
        for (int k = 0; k < idx; k++) {
            uint32_t f2 = 0; hle_ui_menu_item(g_menus[lv].hmenu, k, NULL, &f2, NULL, NULL, 0);
            iy += (f2 & MF_SEPARATOR) ? MENU_SEP_H : MENU_ITEM_H;
        }
        open_popup_level(lv + 1, sub, g_menus[lv].x + g_menus[lv].w - 3, iy - 2, -1);
        return;
    }
    uint32_t owner = g_menu_owner;
    int modal = g_popup_modal_active;
    g_nmenus = 0; g_bar_hover = -1; g_dirty = 1; mark_bar_dirty();
    if (modal) { g_popup_modal_cmd = (int)id; g_popup_modal_done = 1; }
    else if (owner && id) hle_post_message(owner, WM_COMMAND, id, 0);
}

int hle_ui_paint_handle_mouse(uint32_t msg, int sx, int sy) {
    if (!g_enabled) return 0;

    /* 1. Open popup menus / cascading submenus take highest priority */
    if (g_nmenus > 0) {
        /* Check top-most popup down to level 0 */
        for (int lv = g_nmenus - 1; lv >= 0; lv--) {
            int iy = 0;
            int idx = popup_hit_item(&g_menus[lv], sx, sy, &iy);
            if (sx >= g_menus[lv].x && sx < g_menus[lv].x + g_menus[lv].w &&
                sy >= g_menus[lv].y && sy < g_menus[lv].y + g_menus[lv].h) {
                if (msg == WM_MOUSEMOVE) {
                    if (g_menus[lv].hover != idx) {
                        g_menus[lv].hover = idx;
                        g_nmenus = lv + 1;
                        if (idx >= 0) {
                            uint32_t sub = 0, fl = 0;
                            hle_ui_menu_item(g_menus[lv].hmenu, idx, NULL, &fl, &sub, NULL, 0);
                            if (sub && !(fl & (MF_GRAYED | MF_DISABLED)))
                                open_popup_level(lv + 1, sub, g_menus[lv].x + g_menus[lv].w - 3, iy - 2, -1);
                        }
                        g_dirty = 1;
                    }
                    return 1;
                }
                if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
                    if (msg == WM_LBUTTONUP && idx >= 0) activate_menu_item(lv, idx);
                    return 1;
                }
                return 1;
            }
        }
        /* Hovering/clicking another top-level item on the menu bar (sy in [-MENUBAR_H, 0)) switches dropdown */
        uint32_t owner = 0, hmenu = 0;
        if (!g_popup_modal_active && sy >= -MENUBAR_H && sy < 0 && menu_bar_shown(&owner, &hmenu)) {
            int xs[32], ws[32], n = bar_item_rects(hmenu, xs, ws, 32);
            for (int i = 0; i < n; i++) {
                if (sx >= xs[i] && sx < xs[i] + ws[i]) {
                    if (msg == WM_LBUTTONDOWN && g_menus[0].parent_bar_idx == i) { close_all_menus(); return 1; }
                    if (g_menus[0].parent_bar_idx != i) {
                        uint32_t sub = 0; hle_ui_menu_item(hmenu, i, NULL, NULL, &sub, NULL, 0);
                        g_menu_owner = owner;
                        if (sub) open_popup_level(0, sub, xs[i], 0, i);
                    }
                    return 1;
                }
            }
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) { close_all_menus(); return 1; }
        return 1;
    }

    /* 2. Active ComboBox dropdown overlay */
    uint32_t combo = find_dropped_combo();
    if (combo) {
        /* Make sure drop geometry is up to date even before first paint */
        if (g_combo_open_hwnd != combo) {
            hle_ui_win_info_t c;
            if (hle_ui_get_win_info(combo, &c)) {
                int ih = c.item_h > 0 ? c.item_h : 15;
                int lh = (c.nitems > 0 ? c.nitems : 1) * ih + 4;
                int max_h = c.drop_h > c.h + ih ? c.drop_h - c.h : 140;
                if (lh > max_h) lh = max_h;
                g_combo_open_hwnd = combo;
                g_combo_drop_l = c.ox; g_combo_drop_t = c.oy + c.h;
                g_combo_drop_r = c.ox + c.w; g_combo_drop_b = c.oy + c.h + lh;
                g_combo_drop_ih = ih;
            }
        }
        if (sx >= g_combo_drop_l && sx < g_combo_drop_r && sy >= g_combo_drop_t && sy < g_combo_drop_b) {
            int row = (sy - g_combo_drop_t - 2) / (g_combo_drop_ih > 0 ? g_combo_drop_ih : 15);
            if (msg == WM_MOUSEMOVE) {
                if (g_combo_hover != row) { g_combo_hover = row; g_dirty = 1; }
                return 1;
            }
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
                if (msg == WM_LBUTTONDOWN) {
                    hle_ui_combo_select(combo, row, 1);
                    g_combo_hover = -1;
                    g_dirty = 1;
                }
                return 1;
            }
            return 1;
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) {
            /* Clicking outside dropdown closes it (and lets combo button click fall through only if inside combo box). */
            hle_ui_win_info_t c;
            int in_box = hle_ui_get_win_info(combo, &c) && sx >= c.ox && sx < c.ox + c.w && sy >= c.oy && sy < c.oy + c.h;
            hle_ui_combo_close_all(0);
            g_combo_hover = -1;
            g_dirty = 1;
            if (in_box) return 1;
        }
    }

    /* 3. Top Menu Bar click / hover (dedicated band above client y=0: sy in [-MENUBAR_H, 0)) */
    uint32_t owner = 0, hmenu = 0;
    if (sy >= -MENUBAR_H && sy < 0 && menu_bar_shown(&owner, &hmenu)) {
        int xs[32], ws[32], n = bar_item_rects(hmenu, xs, ws, 32);
        int hit = -1;
        if (takes_input(owner))
            for (int i = 0; i < n; i++) if (sx >= xs[i] && sx < xs[i] + ws[i]) { hit = i; break; }
        if (msg == WM_MOUSEMOVE) {
            if (g_bar_hover != hit) { g_bar_hover = hit; g_dirty = 1; mark_bar_dirty(); }
            return 1;
        }
        if (msg == WM_LBUTTONDOWN && hit >= 0) {
            uint32_t id = 0, fl = 0, sub = 0;
            hle_ui_menu_item(hmenu, hit, &id, &fl, &sub, NULL, 0);
            if (!(fl & (MF_GRAYED | MF_DISABLED))) {
                g_menu_owner = owner;
                if (sub) open_popup_level(0, sub, xs[hit], 0, hit);
                else if (id) hle_post_message(owner, WM_COMMAND, id, 0);
            }
            return 1;
        }
        return 1;
    } else if (g_bar_hover >= 0 && msg == WM_MOUSEMOVE) {
        g_bar_hover = -1; g_dirty = 1; mark_bar_dirty();
    }

    /* 4. Top-most dialog title bar [X] close button hit test */
    if (msg == WM_LBUTTONDOWN) {
        uint32_t tops[64];
        int nt = hle_ui_enum_toplevel(tops, 64);
        for (int i = nt - 1; i >= 0; i--) {
            if (!hle_ui_is_popup_dialog(tops[i])) continue;
            hle_ui_win_info_t d;
            if (!hle_ui_get_win_info(tops[i], &d)) continue;
            if ((d.style & WS_CAPTION) == WS_CAPTION && (d.style & WS_SYSMENU)) {
                int xl = d.ox + d.w - 18, xt = d.oy - TITLEBAR_H + 2, xr = d.ox + d.w - 2, xb = d.oy - 3;
                if (sx >= xl && sx < xr && sy >= xt && sy < xb) {
                    hle_post_message(d.hwnd, WM_SYSCOMMAND, 0xF060u /* SC_CLOSE */, 0);
                    return 1;
                }
            }
            /* Stop at topmost dialog covering this point */
            int th = ((d.style & WS_CAPTION) == WS_CAPTION) ? TITLEBAR_H : 0;
            if (sx >= d.ox - 3 && sx < d.ox + d.w + 3 && sy >= d.oy - th - 3 && sy < d.oy + d.h + 3) break;
        }
    }

    return 0;
}

int hle_ui_paint_handle_key(int down, uint32_t vk) {
    if (!g_enabled || !down) return 0;

    /* 1. Open popup menus handle Esc / Arrows / Enter / Mnemonics */
    if (g_nmenus > 0) {
        int lv = g_nmenus - 1;
        open_menu_t *m = &g_menus[lv];
        int n = hle_ui_menu_count(m->hmenu);
        if (vk == VK_ESCAPE) {
            if (lv > 0) { g_nmenus = lv; g_dirty = 1; }
            else close_all_menus();
            return 1;
        }
        if (vk == VK_DOWN || vk == VK_UP) {
            int dir = (vk == VK_DOWN) ? 1 : -1;
            int idx = m->hover;
            for (int tries = 0; tries < n; tries++) {
                idx = (idx + dir + n) % n;
                uint32_t fl = 0; hle_ui_menu_item(m->hmenu, idx, NULL, &fl, NULL, NULL, 0);
                if (!(fl & MF_SEPARATOR)) { m->hover = idx; g_dirty = 1; break; }
            }
            return 1;
        }
        if (vk == VK_RIGHT) {
            if (m->hover >= 0) {
                uint32_t sub = 0, fl = 0;
                hle_ui_menu_item(m->hmenu, m->hover, NULL, &fl, &sub, NULL, 0);
                if (sub && !(fl & (MF_GRAYED | MF_DISABLED))) { activate_menu_item(lv, m->hover); return 1; }
            }
            uint32_t owner = 0, hmenu = 0;
            if (!g_popup_modal_active && g_menus[0].parent_bar_idx >= 0 && menu_bar_shown(&owner, &hmenu)) {
                int xs[32], ws[32], bn = bar_item_rects(hmenu, xs, ws, 32);
                int ni = (g_menus[0].parent_bar_idx + 1) % bn;
                uint32_t sub = 0; hle_ui_menu_item(hmenu, ni, NULL, NULL, &sub, NULL, 0);
                if (sub) { open_popup_level(0, sub, xs[ni], 0, ni); g_menus[0].hover = 0; }
            }
            return 1;
        }
        if (vk == VK_LEFT) {
            if (lv > 0) { g_nmenus = lv; g_dirty = 1; return 1; }
            uint32_t owner = 0, hmenu = 0;
            if (!g_popup_modal_active && g_menus[0].parent_bar_idx >= 0 && menu_bar_shown(&owner, &hmenu)) {
                int xs[32], ws[32], bn = bar_item_rects(hmenu, xs, ws, 32);
                int ni = (g_menus[0].parent_bar_idx - 1 + bn) % bn;
                uint32_t sub = 0; hle_ui_menu_item(hmenu, ni, NULL, NULL, &sub, NULL, 0);
                if (sub) { open_popup_level(0, sub, xs[ni], 0, ni); g_menus[0].hover = 0; }
            }
            return 1;
        }
        if (vk == VK_RETURN && m->hover >= 0) { activate_menu_item(lv, m->hover); return 1; }
        if (vk >= 'A' && vk <= 'Z') {
            for (int i = 0; i < n; i++) {
                char txt[64];
                hle_ui_menu_item(m->hmenu, i, NULL, NULL, NULL, txt, sizeof txt);
                if (mnemonic_of(txt) == (char)vk) { activate_menu_item(lv, i); return 1; }
            }
        }
        return 1;
    }

    /* 2. Open ComboBox dropdown keyboard navigation */
    uint32_t combo = find_dropped_combo();
    if (combo) {
        hle_ui_win_info_t c;
        if (hle_ui_get_win_info(combo, &c)) {
            if (vk == VK_ESCAPE) { hle_ui_combo_close_all(0); g_combo_hover = -1; g_dirty = 1; return 1; }
            if (vk == VK_DOWN || vk == VK_UP) {
                int cur = g_combo_hover >= 0 ? g_combo_hover : c.cursel;
                cur += (vk == VK_DOWN) ? 1 : -1;
                if (cur < 0) cur = 0;
                if (cur >= c.nitems) cur = c.nitems - 1;
                g_combo_hover = cur; g_dirty = 1;
                return 1;
            }
            if (vk == VK_RETURN) {
                int sel = g_combo_hover >= 0 ? g_combo_hover : c.cursel;
                hle_ui_combo_select(combo, sel, 1);
                g_combo_hover = -1; g_dirty = 1;
                return 1;
            }
        }
    }

    /* 3. Alt + mnemonic activates Menu Bar item (e.g. Alt+G -> Game) */
    if ((hle_input_vk(VK_MENU) & 0x80) && vk >= 'A' && vk <= 'Z') {
        uint32_t owner = 0, hmenu = 0;
        if (menu_bar_shown(&owner, &hmenu) && takes_input(owner)) {
            int xs[32], ws[32], n = bar_item_rects(hmenu, xs, ws, 32);
            for (int i = 0; i < n; i++) {
                char txt[64]; uint32_t sub = 0, id = 0, fl = 0;
                hle_ui_menu_item(hmenu, i, &id, &fl, &sub, txt, sizeof txt);
                if (mnemonic_of(txt) == (char)vk && !(fl & (MF_GRAYED | MF_DISABLED))) {
                    g_menu_owner = owner;
                    if (sub) { open_popup_level(0, sub, xs[i], 0, i); g_menus[0].hover = 0; }
                    else if (id) hle_post_message(owner, WM_COMMAND, id, 0);
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Modal TrackPopupMenu runner */
int hle_ui_paint_popup_menu(uint32_t hmenu, int sx, int sy, uint32_t flags, uint32_t owner_hwnd) {
    if (!g_enabled || !hmenu || hle_ui_menu_count(hmenu) <= 0) return 0;
    g_menu_owner = owner_hwnd;
    g_popup_modal_active = 1;
    g_popup_modal_done = 0;
    g_popup_modal_cmd = 0;
    open_popup_level(0, hmenu, sx, sy, -1);
    hle_ui_paint_flush();

    int safety = 0;
    while (!g_popup_modal_done && g_nmenus > 0) {
        hle_ui_pump_once();
        int r = hle_ui_next_and_dispatch();
        if (r < 0) break;                                /* WM_QUIT */
        hle_ui_paint_flush();
        if (r == 0) {
            /* If running headless with no pump hook and queue is empty, avoid hanging. */
            if (!hle_ui_has_pump_hook() && ++safety > 50 && !g_popup_modal_done) break;
            hle_block_begin(); usleep(1000); hle_block_end();
        } else {
            safety = 0;
        }
    }
    int cmd = g_popup_modal_cmd;
    g_popup_modal_active = 0;
    g_popup_modal_done = 0;
    g_nmenus = 0;
    g_dirty = 1;
    hle_ui_paint_flush();

    if (cmd && !(flags & TPM_RETURNCMD) && owner_hwnd)
        hle_post_message(owner_hwnd, WM_COMMAND, (uint32_t)cmd, 0);
    return (flags & TPM_RETURNCMD) ? cmd : (cmd != 0 ? 1 : 0);
}
