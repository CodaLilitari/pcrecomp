/*
 * ui_paint.c - Opt-in Win95 dialog, control, ComboBox dropdown, and menu-bar
 * compositor for GDI-window win32hle hosts.
 *
 * Phase 2 Slice A stub (contract locked in win32hle.h).
 */
#include "win32hle.h"

static int g_ui_paint_on;
static int g_menu_bar_vis = -1;

void hle_ui_paint_enable(int on) { g_ui_paint_on = on != 0; }
int  hle_ui_paint_enabled(void)  { return g_ui_paint_on; }
void hle_ui_paint_invalidate(void) { }
void hle_ui_paint_flush(void)      { }
void hle_ui_paint_menu_bar_visible(int on) { g_menu_bar_vis = on; }
int  hle_ui_paint_menu_bar_height(void)    { (void)g_menu_bar_vis; return 0; }
int  hle_ui_paint_has_dialog(void)         { return 0; }
int  hle_ui_paint_handle_mouse(uint32_t msg, int sx, int sy) { (void)msg; (void)sx; (void)sy; return 0; }
int  hle_ui_paint_handle_key(int down, uint32_t vk)          { (void)down; (void)vk; return 0; }
int  hle_ui_paint_popup_menu(uint32_t hmenu, int sx, int sy, uint32_t flags, uint32_t owner_hwnd) {
    (void)hmenu; (void)sx; (void)sy; (void)flags; (void)owner_hwnd;
    return 0;
}
