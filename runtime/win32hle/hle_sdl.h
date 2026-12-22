/*
 * hle_sdl.h - SDL2 or, built with HLE_SDL3, SDL3.
 *
 * win32hle's window, input, sound and text are written once, in SDL2's names.
 * On SDL3, its own header of old names covers what was only renamed; the
 * calls whose arguments or answers changed are here, answering as SDL2's do
 * (0 for success, whole pixels). What no wrapper can hide has a name of its
 * own for both (hle_sdl_*). hle_ttf.h is the same for SDL_ttf.
 */
#ifndef WIN32HLE_HLE_SDL_H
#define WIN32HLE_HLE_SDL_H

/* What a window event says (hle_sdl_window_event): SDL2 has one event with a
 * field, SDL3 an event for each. */
enum { HLE_WIN_SIZE = 1, HLE_WIN_MOVED = 2, HLE_WIN_EXPOSED = 4, HLE_WIN_OTHER = 8 };

#ifndef HLE_SDL3
/* ---------------------------------------------------------------- SDL2 ---- */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>

#define hle_sdl_scancode(e) ((e)->key.keysym.scancode)
#define hle_sdl_keysym(e)   ((e)->key.keysym.sym)
#define hle_sdl_keymod(e)   ((e)->key.keysym.mod)
#define hle_sdl_wheel(e)    ((e)->wheel.y)                /* notches, away from the user up */
#define hle_sdl_pixel_bytes(s) ((s)->format->BytesPerPixel)

static inline int hle_sdl_window_event(const SDL_Event *e) {
    if (e->type != SDL_WINDOWEVENT) return 0;
    switch (e->window.event) {
    case SDL_WINDOWEVENT_SIZE_CHANGED: return HLE_WIN_SIZE;
    case SDL_WINDOWEVENT_MOVED: return HLE_WIN_MOVED;
    case SDL_WINDOWEVENT_EXPOSED: return HLE_WIN_EXPOSED;
    default: return HLE_WIN_OTHER;
    }
}
static inline void hle_sdl_relative_mouse(SDL_Window *w, int on) {
    (void)w;
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
}
static inline const char *hle_sdl_renderer_name(SDL_Renderer *r) {
    static SDL_RendererInfo ri;
    return SDL_GetRendererInfo(r, &ri) == 0 ? ri.name : "?";
}

#else
/* ---------------------------------------------------------------- SDL3 ---- */
#define SDL_ENABLE_OLD_NAMES
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#define hle_sdl_scancode(e) ((e)->key.scancode)
#define hle_sdl_keysym(e)   ((e)->key.key)
#define hle_sdl_keymod(e)   ((e)->key.mod)
#if SDL_VERSION_ATLEAST(3, 2, 12)
#define hle_sdl_wheel(e)    ((e)->wheel.integer_y)        /* whole notches: a smooth wheel's parts added up */
#else
#define hle_sdl_wheel(e)    ((int)(e)->wheel.y)
#endif
#define hle_sdl_pixel_bytes(s) SDL_BYTESPERPIXEL((s)->format)

static inline int hle_sdl_window_event(const SDL_Event *e) {
    if (e->type < SDL_EVENT_WINDOW_FIRST || e->type > SDL_EVENT_WINDOW_LAST) return 0;
    switch (e->type) {
    case SDL_EVENT_WINDOW_RESIZED: case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: return HLE_WIN_SIZE;
    case SDL_EVENT_WINDOW_MOVED: return HLE_WIN_MOVED;
    case SDL_EVENT_WINDOW_EXPOSED: return HLE_WIN_EXPOSED;
    default: return HLE_WIN_OTHER;
    }
}
static inline void hle_sdl_relative_mouse(SDL_Window *w, int on) { SDL_SetWindowRelativeMouseMode(w, on != 0); }
static inline const char *hle_sdl_renderer_name(SDL_Renderer *r) {
    const char *n = SDL_GetRendererName(r);
    return n ? n : "?";
}

/* --- starting it: 0 for success, as SDL2 says it --- */
static inline int hle_sdl2_Init(SDL_InitFlags f) { return SDL_Init(f) ? 0 : -1; }
static inline int hle_sdl2_InitSubSystem(SDL_InitFlags f) { return SDL_InitSubSystem(f) ? 0 : -1; }
#define SDL_Init          hle_sdl2_Init
#define SDL_InitSubSystem hle_sdl2_InitSubSystem

/* --- the window --- */
#undef  SDL_WINDOW_FULLSCREEN_DESKTOP
#define SDL_WINDOW_FULLSCREEN_DESKTOP SDL_WINDOW_FULLSCREEN   /* SDL3's full screen is the desktop's mode unless told */
#undef  SDL_WINDOW_SHOWN
#define SDL_WINDOW_SHOWN 0                                    /* they all are */
static inline SDL_Window *hle_sdl2_CreateWindow(const char *title, int x, int y, int w, int h, SDL_WindowFlags flags) {
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, x);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, y);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
    SDL_Window *win = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    return win;
}
static inline void hle_sdl2_SetWindowFullscreen(SDL_Window *w, SDL_WindowFlags flags) { SDL_SetWindowFullscreen(w, flags != 0); }
#define SDL_CreateWindow        hle_sdl2_CreateWindow
#define SDL_SetWindowFullscreen hle_sdl2_SetWindowFullscreen
#define SDL_GL_GetDrawableSize     SDL_GetWindowSizeInPixels
#define SDL_Vulkan_GetDrawableSize SDL_GetWindowSizeInPixels

/* A display's mode, with its refresh rate whole; 0 is the first display. */
static inline int hle_sdl2_mode(const SDL_DisplayMode *m, SDL_DisplayMode *out) {
    if (!m) return -1;
    *out = *m;
    out->refresh_rate = (float)(int)(m->refresh_rate + 0.5f);
    return 0;
}
static inline int hle_sdl2_GetCurrentDisplayMode(SDL_DisplayID d, SDL_DisplayMode *out) {
    return hle_sdl2_mode(SDL_GetCurrentDisplayMode(d ? d : SDL_GetPrimaryDisplay()), out);
}
static inline int hle_sdl2_GetDesktopDisplayMode(SDL_DisplayID d, SDL_DisplayMode *out) {
    return hle_sdl2_mode(SDL_GetDesktopDisplayMode(d ? d : SDL_GetPrimaryDisplay()), out);
}
#undef  SDL_GetWindowDisplayIndex
#define SDL_GetWindowDisplayIndex(w) ((int)SDL_GetDisplayForWindow(w))
#define SDL_GetCurrentDisplayMode    hle_sdl2_GetCurrentDisplayMode
#define SDL_GetDesktopDisplayMode    hle_sdl2_GetDesktopDisplayMode

/* --- drawing: whole pixels in, SDL3's floats out --- */
#define SDL_RENDERER_SOFTWARE     1u
#define SDL_RENDERER_ACCELERATED  2u
#define SDL_RENDERER_PRESENTVSYNC 4u
static inline SDL_Renderer *hle_sdl2_CreateRenderer(SDL_Window *w, int index, unsigned flags) {
    (void)index;
    SDL_Renderer *r = SDL_CreateRenderer(w, flags & SDL_RENDERER_SOFTWARE ? SDL_SOFTWARE_RENDERER : NULL);
    if (r && flags & SDL_RENDERER_PRESENTVSYNC) SDL_SetRenderVSync(r, 1);
    return r;
}
static inline const SDL_FRect *hle_sdl2_frect(const SDL_Rect *r, SDL_FRect *f) {
    if (!r) return NULL;
    SDL_RectToFRect(r, f);
    return f;
}
static inline int hle_sdl2_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *from, const SDL_Rect *to) {
    SDL_FRect a, b;
    return SDL_RenderTexture(r, t, hle_sdl2_frect(from, &a), hle_sdl2_frect(to, &b)) ? 0 : -1;
}
static inline int hle_sdl2_RenderFillRect(SDL_Renderer *r, const SDL_Rect *at) {
    SDL_FRect a;
    return SDL_RenderFillRect(r, hle_sdl2_frect(at, &a)) ? 0 : -1;
}
static inline int hle_sdl2_RenderDrawRect(SDL_Renderer *r, const SDL_Rect *at) {
    SDL_FRect a;
    return SDL_RenderRect(r, hle_sdl2_frect(at, &a)) ? 0 : -1;
}
#define SDL_CreateRenderer        hle_sdl2_CreateRenderer
#undef  SDL_RenderCopy
#define SDL_RenderCopy            hle_sdl2_RenderCopy
#define SDL_RenderFillRect        hle_sdl2_RenderFillRect
#undef  SDL_RenderDrawRect
#define SDL_RenderDrawRect        hle_sdl2_RenderDrawRect
#undef  SDL_GetRendererOutputSize
#define SDL_GetRendererOutputSize SDL_GetRenderOutputSize     /* the window's, whatever the target */
#define SDL_HINT_RENDER_SCALE_QUALITY "SDL_RENDER_SCALE_QUALITY"   /* gone: each texture says how it scales */

/* --- surfaces --- */
#define SDL_CreateRGBSurfaceWithFormatFrom(px, w, h, depth, pitch, fmt) \
    ((void)(depth), SDL_CreateSurfaceFrom((w), (h), (fmt), (px), (pitch)))
#undef  SDL_BlitScaled
#define SDL_BlitScaled(s, sr, d, dr) SDL_BlitSurfaceScaled((s), (sr), (d), (dr), SDL_SCALEMODE_NEAREST)

/* --- the mouse --- */
#define SDL_DISABLE 0
#define SDL_ENABLE  1
static inline void hle_sdl2_ShowCursor(int on) { if (on) SDL_ShowCursor(); else SDL_HideCursor(); }
static inline Uint32 hle_sdl2_GetMouseState(int *x, int *y) {
    float fx = 0, fy = 0;
    Uint32 b = SDL_GetMouseState(&fx, &fy);
    if (x) *x = (int)fx;
    if (y) *y = (int)fy;
    return b;
}
#define SDL_ShowCursor    hle_sdl2_ShowCursor
#define SDL_GetMouseState hle_sdl2_GetMouseState
#define SDL_WarpMouseInWindow(w, x, y) SDL_WarpMouseInWindow((w), (float)(x), (float)(y))

#define SDL_setenv SDL_setenv_unsafe
#endif /* HLE_SDL3 */
/* The enhanced picture on the graphics card (d3d_sdlgpu.c, screen.c): SDL 3.4
 * is the first with a renderer on a given device, and textures they share. */
#define HLE_SDL_GPU SDL_VERSION_ATLEAST(3, 4, 0)

#endif
