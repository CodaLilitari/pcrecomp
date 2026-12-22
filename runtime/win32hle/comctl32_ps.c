/*
 * comctl32_ps.c - COMCTL32 modal/modeless tabbed PropertySheet implementation:
 * CreatePropertySheetPageA, DestroyPropertySheetPage, PropertySheetA.
 *
 * Supports PROPSHEETPAGEA (40B+) and PROPSHEETHEADERA (40B+), tab strip
 * painting & clicking, PSN_KILLACTIVE/PSN_SETACTIVE/PSN_APPLY/PSN_RESET
 * WM_NOTIFY lifecycle, and PSM_* messages (SETCURSEL, CHANGED, UNCHANGED,
 * APPLY, PRESSBUTTON, GETCURRENTPAGEHWND).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "ui_internal.h"

#define PSP_DLGINDIRECT  0x0001u
#define PSP_USETITLE     0x0008u
#define PSP_USECALLBACK  0x0080u

#define PSPCB_RELEASE    1u
#define PSPCB_CREATE     2u

#define PSH_PROPSHEETPAGE 0x0008u
#define PSH_NOAPPLYNOW    0x0080u
#define PSH_USECALLBACK   0x0100u
#define PSH_MODELESS      0x0400u

#define PSN_SETACTIVE    ((uint32_t)-200)
#define PSN_KILLACTIVE   ((uint32_t)-201)
#define PSN_APPLY        ((uint32_t)-202)
#define PSN_RESET        ((uint32_t)-203)
#define PSN_WIZFINISH    ((uint32_t)-208)

#define PSM_SETCURSEL          0x0465u
#define PSM_CHANGED            0x0468u
#define PSM_CANCELTOCLOSE      0x046Bu
#define PSM_UNCHANGED          0x046Du
#define PSM_APPLY              0x046Eu
#define PSM_PRESSBUTTON        0x0471u
#define PSM_GETCURRENTPAGEHWND 0x0476u

#define WM_DESTROY       0x0002u
#define WM_PAINT         0x000Fu
#define WM_CLOSE         0x0010u
#define WM_COMMAND       0x0111u
#define WM_LBUTTONDOWN   0x0201u

#define WS_CHILD         0x40000000u
#define WS_VISIBLE       0x10000000u
#define WS_DISABLED      0x08000000u
#define WS_TABSTOP       0x00010000u
#define WS_POPUP         0x80000000u
#define WS_CAPTION       0x00C00000u
#define WS_SYSMENU       0x00080000u
#define DS_MODALFRAME    0x00000080u

#define IDOK             1u
#define IDCANCEL         2u
#define ID_APPLY_NOW     0x3021u

#define DLG_BX 6
#define DLG_BY 13

/* ---- HPROPSHEETPAGE table ---- */
#define MAX_PSP 64
#define PSP_BASE 0x50530000u                                 /* 'PS' */
typedef struct {
    int      used, cb_released;
    uint32_t psp_va;                                         /* guest-heap copy of PROPSHEETPAGEA */
    uint32_t dwFlags, hInstance, pszTemplate, pszTitle, pfnDlgProc, lParam, pfnCallback;
    char     title[128];
} psp_t;
static psp_t g_psp[MAX_PSP];

static psp_t *PSP(uint32_t h) {
    uint32_t i = h - PSP_BASE;
    return h >= PSP_BASE && i < MAX_PSP && g_psp[i].used ? &g_psp[i] : NULL;
}

static uint32_t tmpl_for_page(const psp_t *p) {
    if (!p) return 0;
    if (p->dwFlags & PSP_DLGINDIRECT) return p->pszTemplate;
    uint32_t r = hle_find_resource(p->hInstance, p->pszTemplate, 5 /* RT_DIALOG */);
    if (!r && p->hInstance) r = hle_find_resource(0, p->pszTemplate, 5);
    return r ? hle_resource_data(p->hInstance, r, NULL) : 0;
}

/* Read dialog template pixel size and default caption string. */
static void tmpl_metrics(uint32_t tmpl, int *ow, int *oh, char *title, size_t ntitle) {
    *ow = 320; *oh = 220;
    if (title && ntitle) title[0] = 0;
    if (!tmpl) return;
    int ex = MEM16(tmpl) == 1 && MEM16(tmpl + 2) == 0xFFFFu;
    int dcx = (int16_t)MEM16(tmpl + (ex ? 22 : 14));
    int dcy = (int16_t)MEM16(tmpl + (ex ? 24 : 16));
    uint32_t p = tmpl + (ex ? 26u : 18u);
    if (dcx > 0) *ow = dcx * DLG_BX / 4;
    if (dcy > 0) *oh = dcy * DLG_BY / 8;
    /* skip menu, class, read title */
    for (int f = 0; f < 3; f++) {
        uint16_t c = MEM16(p);
        if (c == 0xFFFFu) { p += 4; continue; }
        size_t k = 0;
        for (; (c = MEM16(p)); p += 2)
            if (f == 2 && title && k + 1 < ntitle) title[k++] = (char)(c < 128 ? c : '?');
        if (f == 2 && title && ntitle) title[k] = 0;
        p += 2;
    }
}

static uint32_t store_psp(uint32_t lppsp) {
    if (!lppsp) return 0;
    uint32_t sz = MEM32(lppsp);
    if (sz < 40) sz = 40;
    for (int i = 0; i < MAX_PSP; i++) {
        if (g_psp[i].used) continue;
        psp_t *p = &g_psp[i];
        memset(p, 0, sizeof *p);
        p->used = 1;
        void *copy = hle_alloc(sz);
        if (copy) { memcpy(copy, hle_ptr(lppsp), sz); p->psp_va = hle_va(copy); }
        p->dwFlags     = MEM32(lppsp + 4);
        p->hInstance   = MEM32(lppsp + 8);
        p->pszTemplate = MEM32(lppsp + 12);
        p->pszTitle    = MEM32(lppsp + 20);
        p->pfnDlgProc  = MEM32(lppsp + 24);
        p->lParam      = MEM32(lppsp + 28);
        p->pfnCallback = (sz >= 36) ? MEM32(lppsp + 32) : 0; /* PROPSHEETPAGEA.pfnCallback at +0x20 */
        if ((p->dwFlags & PSP_USETITLE) && p->pszTitle) {
            if (p->pszTitle < 0x10000u)
                hle_load_string(p->hInstance, p->pszTitle, p->title, sizeof p->title);
            else
                snprintf(p->title, sizeof p->title, "%s", (const char *)hle_ptr(p->pszTitle));
        }
        if (!p->title[0]) {
            int tw, th;
            tmpl_metrics(tmpl_for_page(p), &tw, &th, p->title, sizeof p->title);
        }
        if (!p->title[0]) snprintf(p->title, sizeof p->title, "Page %d", i + 1);
        return PSP_BASE + (uint32_t)i;
    }
    return 0;
}

static void release_psp(psp_t *p) {
    if (!p || !p->used) return;
    if (!p->cb_released && (p->dwFlags & PSP_USECALLBACK) && p->pfnCallback && p->psp_va) {
        p->cb_released = 1;
        hle_call_guest(p->pfnCallback, 3, (uint32_t[]){ 0u, PSPCB_RELEASE, p->psp_va });
    }
    if (p->psp_va) { hle_free(hle_ptr(p->psp_va)); p->psp_va = 0; }
    p->used = 0;
}

static void ps_CreatePropertySheetPageA(void) { RET(store_psp(A32(0)), 1); }
static void ps_DestroyPropertySheetPage(void) {
    release_psp(PSP(A32(0)));
    RET(1, 1);
}

/* ---- Active PropertySheet instance state ---- */
#define MAX_SHEETS 8
#define MAX_SHEET_PAGES 16
#define TAB_H 24
typedef struct {
    int      used;
    uint32_t hwnd;
    uint32_t btn_ok, btn_cancel, btn_apply;
    int      npages, cur;
    int      page_x, page_y, page_w, page_h;
    int      tab_x[MAX_SHEET_PAGES], tab_w[MAX_SHEET_PAGES];
    uint32_t hpsp[MAX_SHEET_PAGES];
    int      owns_hpsp[MAX_SHEET_PAGES];
    uint32_t page_hwnd[MAX_SHEET_PAGES];
    int      applied, ended;                                 /* ended: OK, Cancel or Finish closed it */
} sheet_t;
static sheet_t g_sheets[MAX_SHEETS];

static sheet_t *sheet_of(uint32_t hwnd) {
    for (int i = 0; i < MAX_SHEETS; i++)
        if (g_sheets[i].used && g_sheets[i].hwnd == hwnd) return &g_sheets[i];
    return NULL;
}

static void sheet_layout_tabs(sheet_t *s) {
    int x = 8;
    for (int i = 0; i < s->npages; i++) {
        psp_t *p = PSP(s->hpsp[i]);
        int tw = 48, th = 13;
        if (p) hle_gdi_measure_text(0, p->title, -1, &tw, &th);
        s->tab_x[i] = x;
        s->tab_w[i] = tw + 18;
        if (s->tab_w[i] < 54) s->tab_w[i] = 54;
        x += s->tab_w[i] + 2;
    }
}

static uint32_t sheet_ensure_page(sheet_t *s, int idx) {
    if (idx < 0 || idx >= s->npages) return 0;
    if (s->page_hwnd[idx] && hle_is_window(s->page_hwnd[idx])) return s->page_hwnd[idx];
    psp_t *p = PSP(s->hpsp[idx]);
    if (!p) return 0;
    /* Win32 / MFC CPropertyPage::PropPageCallback: PSPCB_CREATE installs WH_CBT
     * (AfxHookWindowCreate) and may update pResource/pfnDlgProc inside p->psp_va. */
    if ((p->dwFlags & PSP_USECALLBACK) && p->pfnCallback && p->psp_va) {
        if (!hle_call_guest(p->pfnCallback, 3, (uint32_t[]){ 0u, PSPCB_CREATE, p->psp_va }))
            return 0;
        p->dwFlags     = MEM32(p->psp_va + 4);
        p->hInstance   = MEM32(p->psp_va + 8);
        p->pszTemplate = MEM32(p->psp_va + 12);
        p->pfnDlgProc  = MEM32(p->psp_va + 24);
    }
    uint32_t tmpl = tmpl_for_page(p);
    if (!tmpl) return 0;
    uint32_t ph = hle_ui_create_dialog_tmpl(p->hInstance, tmpl, s->hwnd, p->pfnDlgProc, p->psp_va, 0);
    if (ph) {
        /* PropertySheet pages are child dialogs positioned inside the tab frame;
         * clear WS_DISABLED (e.g. Hellbender dialog 20102 template has WS_DISABLED). */
        hle_ui_set_enabled(ph, 1);
        hle_ui_set_window_pos_raw(ph, s->page_x, s->page_y, s->page_w, s->page_h);
        s->page_hwnd[idx] = ph;
    }
    return ph;
}

/* Ask a page (PSN_*). Its answer is what its window procedure returns: for a
 * plain dialog DWL_MSGRESULT, for one MFC subclassed MFC's own. */
static uint32_t ask_page(sheet_t *s, uint32_t page, uint32_t code) {
    hle_ui_set_msgresult(page, 0);
    return hle_ui_send_notify(page, s->hwnd, 0, code);
}

/* A modeless sheet's maker, MFC's modal one among them, waits until
 * PSM_GETCURRENTPAGEHWND answers 0, and then destroys it. */
static void sheet_end(sheet_t *s, uint32_t result) {
    s->ended = 1;
    hle_ui_end_dialog(s->hwnd, result);
}

static int sheet_select_page(sheet_t *s, int idx) {
    if (idx < 0 || idx >= s->npages) return 0;
    if (s->cur >= 0 && s->cur < s->npages && s->cur != idx && s->page_hwnd[s->cur]) {
        uint32_t old = s->page_hwnd[s->cur];
        if (ask_page(s, old, PSN_KILLACTIVE)) return 0;  /* page refused deactivation */
        hle_ui_set_visible(old, 0);
    }
    uint32_t nh = sheet_ensure_page(s, idx);
    s->cur = idx;
    if (nh) {
        hle_ui_set_visible(nh, 1);
        ask_page(s, nh, PSN_SETACTIVE);
        uint32_t foc = hle_focus_window();
        int on_new = 0;
        for (uint32_t fh = foc; fh; fh = hle_window_parent(fh))
            if (fh == nh) { on_new = 1; break; }
        if (!on_new) hle_ui_set_focus_first_tab(nh);
    }
    hle_ui_paint_invalidate();
    return 1;
}

static int sheet_cycle_page(sheet_t *s, int prev) {
    if (!s || s->npages <= 1) return 0;
    int next = (s->cur + (prev ? -1 : 1) + s->npages) % s->npages;
    sheet_select_page(s, next);
    return 1;
}

static int ps_ctrl_tab(uint32_t dlg, int prev) {
    for (uint32_t h = dlg; h; h = hle_window_parent(h)) {
        sheet_t *s = sheet_of(h);
        if (s) return sheet_cycle_page(s, prev);
    }
    return 0;
}

static int sheet_apply_all(sheet_t *s) {
    if (s->cur >= 0 && s->cur < s->npages && s->page_hwnd[s->cur]) {
        if (ask_page(s, s->page_hwnd[s->cur], PSN_KILLACTIVE)) return 0;
    }
    for (int i = 0; i < s->npages; i++) {
        uint32_t ph = s->page_hwnd[i];
        if (!ph || !hle_is_window(ph)) continue;
        if (ask_page(s, ph, PSN_APPLY)) return 0;        /* PSNRET_INVALID */
    }
    s->applied = 1;
    if (s->btn_apply) hle_ui_set_enabled(s->btn_apply, 0);
    return 1;
}

/* Finish, a wizard's OK. A program may press it on a plain sheet too:
 * Hellbender's Settings reads its pages itself on OK, then presses this. */
static void sheet_finish(sheet_t *s) {
    uint32_t page = s->cur >= 0 && s->cur < s->npages ? s->page_hwnd[s->cur] : 0u;
    if (page && ask_page(s, page, PSN_WIZFINISH)) return;    /* the page keeps it open */
    sheet_end(s, 1);
}

static void sheet_reset_all(sheet_t *s) {
    for (int i = 0; i < s->npages; i++)
        if (s->page_hwnd[i] && hle_is_window(s->page_hwnd[i]))
            hle_ui_send_notify(s->page_hwnd[i], s->hwnd, 0, PSN_RESET);
}

/* Paint Win95 tab strip and sunken page frame using standard GDI calls on sheet DC. */
static void sheet_paint_tabs(sheet_t *s) {
    hle_ui_win_info_t wi;
    if (!hle_ui_get_win_info(s->hwnd, &wi)) return;
    int ox = wi.ox, oy = wi.oy, w = wi.w, h = wi.h;
    uint32_t dc = hle_gdi_window_dc_for(ox, oy, w, h);
    if (!dc) return;

    int fl = 6, ft = 6 + TAB_H, fr = w - 6, fb = s->page_y + s->page_h + 6;
    uint32_t fn_fill = hle_resolve("FillRect"), fn_solid = hle_resolve("CreateSolidBrush"), fn_del = hle_resolve("DeleteObject");
    uint32_t b_hi   = hle_call_guest(fn_solid, 1, (uint32_t[]){ 0xFFFFFFu });
    uint32_t b_face = hle_call_guest(fn_solid, 1, (uint32_t[]){ 0xC0C0C0u });
    uint32_t b_sh   = hle_call_guest(fn_solid, 1, (uint32_t[]){ 0x808080u });
    uint32_t b_dk   = hle_call_guest(fn_solid, 1, (uint32_t[]){ 0x404040u });

    uint32_t mark = hle_scratch_mark();
    uint32_t rc = hle_scratch(16);
    #define FRECT(l_,t_,r_,b_,br_) do { \
        MEM32(rc)=(uint32_t)(l_); MEM32(rc+4)=(uint32_t)(t_); MEM32(rc+8)=(uint32_t)(r_); MEM32(rc+12)=(uint32_t)(b_); \
        hle_call_guest(fn_fill, 3, (uint32_t[]){ dc, rc, (br_) }); \
    } while (0)

    /* Tab page container border (Win95 raised 3D panel) */
    FRECT(fl, ft, fr, ft + 1, b_hi);
    FRECT(fl, ft, fl + 1, fb, b_hi);
    FRECT(fl, fb - 1, fr, fb, b_dk);
    FRECT(fr - 1, ft, fr, fb, b_dk);
    FRECT(fl + 1, fb - 2, fr - 1, fb - 1, b_sh);
    FRECT(fr - 2, ft + 1, fr - 1, fb - 1, b_sh);

    /* Tabs */
    for (int i = 0; i < s->npages; i++) {
        int active = (i == s->cur);
        int tl = s->tab_x[i] - (active ? 2 : 0);
        int tr = s->tab_x[i] + s->tab_w[i] + (active ? 2 : 0);
        int tt = active ? 4 : 7;
        int tb = ft + (active ? 1 : 0);
        FRECT(tl, tt, tr, tb, b_face);
        FRECT(tl, tt, tr - 1, tt + 1, b_hi);
        FRECT(tl, tt, tl + 1, tb, b_hi);
        FRECT(tr - 1, tt + 1, tr, tb, b_dk);
        FRECT(tr - 2, tt + 1, tr - 1, tb, b_sh);
        psp_t *p = PSP(s->hpsp[i]);
        if (p) {
            hle_gdi_dc_set_colors(dc, 0x000000u, 0xC0C0C0u, 1, 0);
            int l = tl + 2, t = tt + 2, r = tr - 2, b = tb - 1;
            hle_gdi_draw_text_rect(dc, p->title, -1, &l, &t, &r, &b, 0x0025u /* CENTER|VCENTER|SINGLELINE */);
        }
    }
    #undef FRECT

    hle_scratch_release(mark);
    hle_call_guest(fn_del, 1, &b_hi); hle_call_guest(fn_del, 1, &b_face);
    hle_call_guest(fn_del, 1, &b_sh); hle_call_guest(fn_del, 1, &b_dk);
    hle_gdi_window_dc_release(dc);
}

static void sheet_wndproc(void) {
    uint32_t h = A32(0), m = A32(1), w = A32(2), l = A32(3);
    sheet_t *s = sheet_of(h);
    if (!s) RET(0, 4);
    switch (m) {
    case WM_PAINT:
        /* Only write directly to the window surface inside ui_paint's compositor pass
         * (after backdrop_save()), or when ui_paint is disabled; never pollute g_bd! */
        if (!hle_ui_paint_enabled() || hle_ui_in_paint_pass())
            sheet_paint_tabs(s);
        else
            hle_ui_paint_invalidate();
        RET(0, 4);
    case WM_LBUTTONDOWN: {
        int cx = (int16_t)(l & 0xFFFF), cy = (int16_t)(l >> 16);
        if (cy >= 4 && cy <= 6 + TAB_H) {
            for (int i = 0; i < s->npages; i++) {
                if (cx >= s->tab_x[i] && cx < s->tab_x[i] + s->tab_w[i]) {
                    sheet_select_page(s, i);
                    RET(0, 4);
                }
            }
        }
        RET(0, 4);
    }
    case 0x0100u /* WM_KEYDOWN */:
        if ((hle_input_vk(0x11u /* VK_CONTROL */) & 0x80u) &&
            (w == 0x09u /* VK_TAB */ || w == 0x21u /* VK_PRIOR */ || w == 0x22u /* VK_NEXT */)) {
            int prev = (w == 0x21u) || (w == 0x09u && (hle_input_vk(0x10u /* VK_SHIFT */) & 0x80u) != 0);
            sheet_cycle_page(s, prev);
            RET(0, 4);
        }
        RET(0, 4);
    case 0x0475u /* PSM_ISDIALOGMESSAGE */: {
        uint32_t fn = hle_resolve("IsDialogMessageA");
        uint32_t r = (fn && l) ? hle_call_guest(fn, 2, (uint32_t[]){ h, l }) : 0u;
        hle_ui_set_msgresult(h, r);
        RET(r, 4);
    }
    case WM_COMMAND: {
        uint32_t id = w & 0xFFFFu;
        if (id == IDOK) {
            if (sheet_apply_all(s)) sheet_end(s, 1);
            RET(1, 4);
        }
        if (id == IDCANCEL) {
            sheet_reset_all(s);
            sheet_end(s, 0);
            RET(1, 4);
        }
        if (id == ID_APPLY_NOW) {
            sheet_apply_all(s);
            RET(1, 4);
        }
        RET(0, 4);
    }
    case WM_CLOSE:
        sheet_reset_all(s);
        sheet_end(s, 0);
        RET(0, 4);
    case WM_DESTROY:
        for (int i = 0; i < s->npages; i++) {
            if (s->owns_hpsp[i]) {
                release_psp(PSP(s->hpsp[i]));
                s->owns_hpsp[i] = 0;
            } else {
                /* Even for HPROPSHEETPAGE handles passed in, Win32 PropertySheet
                 * destroys each page handle and fires PSPCB_RELEASE on exit. */
                release_psp(PSP(s->hpsp[i]));
            }
        }
        s->used = 0;
        RET(0, 4);
    case PSM_CANCELTOCLOSE:
        if (s->btn_cancel) hle_ui_set_enabled(s->btn_cancel, 0);
        hle_ui_set_msgresult(h, 0);
        RET(1, 4);
    case PSM_SETCURSEL: {
        int idx = (int)w;
        if (l) {
            for (int i = 0; i < s->npages; i++) if (s->hpsp[i] == l) { idx = i; break; }
        }
        hle_ui_set_msgresult(h, (uint32_t)sheet_select_page(s, idx));
        RET(1, 4);
    }
    case PSM_CHANGED:
        if (s->btn_apply) hle_ui_set_enabled(s->btn_apply, 1);
        hle_ui_set_msgresult(h, 0);
        RET(1, 4);
    case PSM_UNCHANGED:
        if (s->btn_apply) hle_ui_set_enabled(s->btn_apply, 0);
        hle_ui_set_msgresult(h, 0);
        RET(1, 4);
    case PSM_APPLY:
        hle_ui_set_msgresult(h, (uint32_t)sheet_apply_all(s));
        RET(1, 4);
    case PSM_GETCURRENTPAGEHWND:
        hle_ui_set_msgresult(h, !s->ended && s->cur >= 0 && s->cur < s->npages ? s->page_hwnd[s->cur] : 0u);
        RET(1, 4);
    case PSM_PRESSBUTTON: {
        /* PSBTN_FINISH=2, PSBTN_OK=3, PSBTN_APPLYNOW=4, PSBTN_CANCEL=5 */
        uint32_t cmd = w == 3 ? IDOK : w == 4 ? ID_APPLY_NOW : w == 5 ? IDCANCEL : 0;
        if (cmd) hle_send(h, WM_COMMAND, cmd, 0);
        else if (w == 2) sheet_finish(s);
        hle_ui_set_msgresult(h, 1);
        RET(1, 4);
    }
    default:
        RET(0, 4);
    }
}

static uint32_t sheet_proc_va(void) {
    static uint32_t va;
    if (!va) {
        static const win32hle_shim t[] = { { "hle.PropSheetProc", sheet_wndproc }, { 0, 0 } };
        win32hle_register(t);
        va = hle_resolve("hle.PropSheetProc");
    }
    return va;
}

static void ps_PropertySheetA(void) {                    /* (lppsh) */
    uint32_t lppsh = A32(0);
    if (!lppsh) RET(0xFFFFFFFFu, 1);
    uint32_t flags   = MEM32(lppsh + 4);
    uint32_t owner   = MEM32(lppsh + 8);
    uint32_t hinst   = MEM32(lppsh + 12);
    uint32_t cap_va  = MEM32(lppsh + 20);
    int      npages  = (int)MEM32(lppsh + 24);
    int      start   = (int)MEM32(lppsh + 28);
    uint32_t ppsp_va = MEM32(lppsh + 32);
    if (npages <= 0 || !ppsp_va) RET(0, 1);
    if (npages > MAX_SHEET_PAGES) npages = MAX_SHEET_PAGES;
    if (start < 0 || start >= npages) start = 0;

    sheet_t *s = NULL;
    for (int i = 0; i < MAX_SHEETS; i++) if (!g_sheets[i].used) { s = &g_sheets[i]; break; }
    if (!s) RET(0xFFFFFFFFu, 1);
    memset(s, 0, sizeof *s);
    s->used = 1; s->npages = npages; s->cur = -1;

    int max_pw = 240, max_ph = 160;
    for (int i = 0; i < npages; i++) {
        if (flags & PSH_PROPSHEETPAGE) {
            uint32_t elem_sz = MEM32(ppsp_va);
            if (elem_sz < 40) elem_sz = 40;
            s->hpsp[i] = store_psp(ppsp_va + (uint32_t)i * elem_sz);
            s->owns_hpsp[i] = 1;
        } else {
            s->hpsp[i] = MEM32(ppsp_va + (uint32_t)i * 4u);
            s->owns_hpsp[i] = 0;
        }
        psp_t *p = PSP(s->hpsp[i]);
        int pw = 240, ph = 160;
        if (p) tmpl_metrics(tmpl_for_page(p), &pw, &ph, NULL, 0);
        if (pw > max_pw) max_pw = pw;
        if (ph > max_ph) max_ph = ph;
    }

    char caption[128] = "Properties";
    if (cap_va) {
        if (cap_va < 0x10000u) hle_load_string(hinst, cap_va, caption, sizeof caption);
        else snprintf(caption, sizeof caption, "%s", (const char *)hle_ptr(cap_va));
    }

    s->page_x = 10; s->page_y = 6 + TAB_H + 4;
    s->page_w = max_pw; s->page_h = max_ph;
    int sw_px = max_pw + 20;
    int sh_px = s->page_y + max_ph + 42;
    int scr_w = 640, scr_h = 480;
    hle_ui_screen_size(&scr_w, &scr_h);
    int sx = (scr_w - sw_px) / 2, sy = (scr_h - sh_px) / 2;
    int min_y = 24;
    if (sx < 4) sx = 4;
    if (sy < min_y) sy = min_y;

    /* Create dialog host window using standard CreateWindowExA ("#32770"). */
    uint32_t mark = hle_scratch_mark();
    uint32_t cls_va = hle_scratch_copy("#32770", 7);
    uint32_t tit_va = hle_scratch_copy(caption, (uint32_t)strlen(caption) + 1);
    uint32_t fn_cw  = hle_resolve("CreateWindowExA");
    uint32_t fn_swl = hle_resolve("SetWindowLongA");
    uint32_t dlg_style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | WS_VISIBLE;
    uint32_t hwnd = hle_call_guest(fn_cw, 12, (uint32_t[]){
        0, cls_va, tit_va, dlg_style, (uint32_t)sx, (uint32_t)sy, (uint32_t)sw_px, (uint32_t)sh_px,
        owner, 0, hinst, 0 });
    if (!hwnd) {
        hle_scratch_release(mark);
        s->used = 0;
        RET(0xFFFFFFFFu, 1);
    }
    s->hwnd = hwnd;
    hle_ui_ps_ctrl_tab_hook = ps_ctrl_tab;
    hle_call_guest(fn_swl, 3, (uint32_t[]){ hwnd, 4u /* DWL_DLGPROC */, sheet_proc_va() });
    sheet_layout_tabs(s);

    /* Bottom OK / Cancel / Apply buttons */
    uint32_t btn_cls = hle_scratch_copy("Button", 7);
    int by = sh_px - 30, bw = 72, bh = 22;
    int has_apply = !(flags & PSH_NOAPPLYNOW);
    int rx = sw_px - 8;
    if (has_apply) {
        rx -= bw;
        s->btn_apply = hle_call_guest(fn_cw, 12, (uint32_t[]){
            0, btn_cls, hle_scratch_copy("&Apply", 7), WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_DISABLED,
            (uint32_t)rx, (uint32_t)by, (uint32_t)bw, (uint32_t)bh, hwnd, ID_APPLY_NOW, hinst, 0 });
        rx -= 6;
    }
    rx -= bw;
    s->btn_cancel = hle_call_guest(fn_cw, 12, (uint32_t[]){
        0, btn_cls, hle_scratch_copy("Cancel", 7), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        (uint32_t)rx, (uint32_t)by, (uint32_t)bw, (uint32_t)bh, hwnd, IDCANCEL, hinst, 0 });
    rx -= (bw + 6);
    s->btn_ok = hle_call_guest(fn_cw, 12, (uint32_t[]){
        0, btn_cls, hle_scratch_copy("OK", 3), WS_CHILD | WS_VISIBLE | WS_TABSTOP | 1u /* BS_DEFPUSHBUTTON */,
        (uint32_t)rx, (uint32_t)by, (uint32_t)bw, (uint32_t)bh, hwnd, IDOK, hinst, 0 });
    hle_scratch_release(mark);

    sheet_select_page(s, start);
    if ((flags & PSH_USECALLBACK) && MEM32(lppsh) >= 40) {
        uint32_t cb = MEM32(lppsh + 36);
        if (cb) hle_call_guest(cb, 3, (uint32_t[]){ hwnd, 1u /* PSCB_INITIALIZED */, 0 });
    }
    if (flags & PSH_MODELESS) RET(hwnd, 1);

    uint32_t res = hle_ui_run_modal(hwnd);
    int applied = s->applied;
    for (int i = 0; i < s->npages; i++) {
        release_psp(PSP(s->hpsp[i]));
        s->owns_hpsp[i] = 0;
    }
    s->used = 0;
    if (hle_ui_paint_enabled()) { hle_ui_paint_invalidate(); hle_ui_paint_flush(); }
    RET(res ? res : (applied ? 1u : 0u), 1);
}

const win32hle_shim win32hle_comctl32_ps[] = {
    { "CreatePropertySheetPageA", ps_CreatePropertySheetPageA },
    { "DestroyPropertySheetPage", ps_DestroyPropertySheetPage },
    { "PropertySheetA",           ps_PropertySheetA },
    { 0, 0 }
};

void hle_comctl32_ps_register(void) {
    static int done;
    if (done) return;
    done = 1;
    hle_ui_ps_ctrl_tab_hook = ps_ctrl_tab;
    win32hle_register(win32hle_comctl32_ps);
}
