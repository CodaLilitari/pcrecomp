/*
 * ui_internal.h - Private interface shared only within win32hle UI modules
 * (gdidc.c, user32.c, ui_paint.c, comctl32_ps.c). Not part of win32hle.h.
 */
#ifndef WIN32HLE_UI_INTERNAL_H
#define WIN32HLE_UI_INTERNAL_H

#include <stdint.h>
#include <stddef.h>

/* Control kind constants matching user32.c */
enum {
    HLE_K_GUEST = 0, HLE_K_DEFAULT, HLE_K_DIALOG, HLE_K_BUTTON, HLE_K_STATIC,
    HLE_K_EDIT, HLE_K_LISTBOX, HLE_K_COMBOBOX, HLE_K_SCROLLBAR,
    HLE_K_TRACKBAR, HLE_K_PROGRESS, HLE_K_HOTKEY, HLE_K_LISTVIEW, HLE_K_UPDOWN
};

/* Snapshot of a window/control for ui_paint.c */
typedef struct {
    uint32_t hwnd, parent, owner, style, exstyle, id, font, menu, hinst, proc;
    int      kind;
    int      x, y, w, h;           /* relative to parent client (or screen for top-level) */
    int      ox, oy;               /* client origin in screen coords */
    int      z, seq, inval;
    int      state, check, pos, rmin, rmax, cursel, top, item_h, sel0, sel1;
    int      dropped, drop_h, nitems;
    uint32_t extra0, buddy;
    const char *text;
} hle_ui_win_info_t;

/* ---- gdidc.c internal helpers ---- */
int      hle_gdi_bitmap_info(uint32_t hbmp, uint8_t **px, int *w, int *h, int *pitch,
                             int *bpp, int *topdown, const uint32_t **ctab, int *is555);
void     hle_gdi_measure_text(uint32_t hfont, const char *s, int n, int *w, int *h);
void     hle_gdi_dc_set_colors(uint32_t hdc, uint32_t text_cr, uint32_t bk_cr, int bkmode, uint32_t font);

/* ---- user32.c internal helpers ---- */
uint32_t hle_ui_dc_for_hwnd(uint32_t hwnd, int window_dc);
int      hle_ui_enum_toplevel(uint32_t *out, int max_out);       /* bottom-to-top Z-order */
int      hle_ui_enum_children(uint32_t parent, uint32_t *out, int max_out); /* bottom-to-top Z-order */
int      hle_ui_get_win_info(uint32_t hwnd, hle_ui_win_info_t *out);
const char *hle_ui_get_item_text(uint32_t hwnd, int idx, uint32_t *data);
void     hle_ui_combo_select(uint32_t hwnd, int idx, int close_drop);
void     hle_ui_combo_close_all(uint32_t except_hwnd);
void     hle_ui_owner_draw_item(uint32_t hwnd, uint32_t type, int item, uint32_t state,
                                int sx, int sy, int cw, int ch, int l, int t, int r, int b);
int      hle_ui_is_popup_dialog(uint32_t hwnd);
uint32_t hle_ui_main_menu_hwnd(void);
void     hle_ui_screen_size(int *w, int *h);
int      hle_ui_menu_count(uint32_t hmenu);
int      hle_ui_menu_item(uint32_t hmenu, int pos, uint32_t *id, uint32_t *flags,
                          uint32_t *sub, char *text, size_t ntext);
void     hle_ui_pump_once(void);
int      hle_ui_has_pump_hook(void);
int      hle_ui_next_and_dispatch(void);

/* Dialog / PropertySheet helpers (user32.c -> comctl32_ps.c) */
uint32_t hle_ui_create_dialog_tmpl(uint32_t hinst, uint32_t tmpl, uint32_t parent,
                                   uint32_t proc, uint32_t param, int modal);
uint32_t hle_ui_run_modal(uint32_t h);
void     hle_ui_end_dialog(uint32_t h, uint32_t result);
void     hle_ui_set_window_pos_raw(uint32_t h, int x, int y, int w, int h_);
void     hle_ui_set_visible(uint32_t h, int show);
void     hle_ui_set_enabled(uint32_t h, int enable);
uint32_t hle_ui_send_notify(uint32_t hwnd, uint32_t from_hwnd, uint32_t from_id, uint32_t code);
uint32_t hle_ui_get_msgresult(uint32_t dlg);
void     hle_ui_set_msgresult(uint32_t dlg, uint32_t v);
uint32_t hle_ui_load_bitmap_res(uint32_t hinst, uint32_t id);
int      hle_ui_static_paint_dispatch(uint32_t hwnd);    /* 1 if subclass handled WM_PAINT, 0 if fell through to hle.Static */
int      hle_ui_in_paint_pass(void);                     /* ui_paint.c: 1 inside hle_ui_paint_flush() compositor pass */
int      hle_smack_active(void);                         /* smack.c: 1 while any Smacker movie handle is open */
extern int (*hle_ui_ps_ctrl_tab_hook)(uint32_t dlg, int prev); /* comctl32_ps.c: Ctrl+Tab page cycle */
void     hle_ui_set_focus_first_tab(uint32_t dlg);       /* user32.c: focus first visible enabled WS_TABSTOP child (or dlg) */

#endif /* WIN32HLE_UI_INTERNAL_H */
