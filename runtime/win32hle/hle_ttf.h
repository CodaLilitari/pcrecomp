/*
 * hle_ttf.h - SDL2_ttf or, built with HLE_SDL3, SDL3_ttf (as hle_sdl.h for
 * SDL itself): SDL2_ttf's names and answers on both.
 */
#ifndef WIN32HLE_HLE_TTF_H
#define WIN32HLE_HLE_TTF_H
#include "hle_sdl.h"

#ifndef HLE_SDL3
#include <SDL2/SDL_ttf.h>

#else
#include <SDL3_ttf/SDL_ttf.h>

#define TTF_GetError         SDL_GetError
#define TTF_FontHeight       TTF_GetFontHeight
#define TTF_FontAscent       TTF_GetFontAscent
#define TTF_FontDescent      TTF_GetFontDescent
#define TTF_FontFaceFamilyName TTF_GetFontFamilyName
#define TTF_OpenFont(path, size)            TTF_OpenFont((path), (float)(size))
#define TTF_OpenFontRW(io, closeit, size)   TTF_OpenFontIO((io), (closeit) != 0, (float)(size))
#define TTF_SetFontKerning(f, on)           TTF_SetFontKerning((f), (on) != 0)

static inline int hle_ttf2_Init(void) { return TTF_Init() ? 0 : -1; }
static inline int hle_ttf2_GlyphMetrics(TTF_Font *f, Uint32 ch, int *x0, int *x1, int *y0, int *y1, int *adv) {
    return TTF_GetGlyphMetrics(f, ch, x0, x1, y0, y1, adv) ? 0 : -1;
}
/* SDL2_ttf's plain Text calls take Latin-1, SDL3_ttf's all take UTF-8. */
static inline const char *hle_ttf2_utf8(const char *latin1, char *out, size_t n) {
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)latin1; *p && k + 3 < n; p++) {
        if (*p < 0x80) out[k++] = (char)*p;
        else out[k++] = (char)(0xC0 | *p >> 6), out[k++] = (char)(0x80 | (*p & 0x3F));
    }
    out[k] = 0;
    return out;
}
static inline int hle_ttf2_SizeText(TTF_Font *f, const char *latin1, int *w, int *h) {
    char u[4096];
    return TTF_GetStringSize(f, hle_ttf2_utf8(latin1, u, sizeof u), 0, w, h) ? 0 : -1;
}
static inline int hle_ttf2_SizeUTF8(TTF_Font *f, const char *s, int *w, int *h) { return TTF_GetStringSize(f, s, 0, w, h) ? 0 : -1; }
static inline SDL_Surface *hle_ttf2_RenderText_Solid(TTF_Font *f, const char *latin1, SDL_Color c) {
    char u[4096];
    return TTF_RenderText_Solid(f, hle_ttf2_utf8(latin1, u, sizeof u), 0, c);
}
static inline SDL_Surface *hle_ttf2_RenderText_Blended(TTF_Font *f, const char *latin1, SDL_Color c) {
    char u[4096];
    return TTF_RenderText_Blended(f, hle_ttf2_utf8(latin1, u, sizeof u), 0, c);
}
static inline SDL_Surface *hle_ttf2_RenderUTF8_Blended(TTF_Font *f, const char *s, SDL_Color c) { return TTF_RenderText_Blended(f, s, 0, c); }
#define TTF_Init                hle_ttf2_Init
#define TTF_GlyphMetrics        hle_ttf2_GlyphMetrics
#define TTF_SizeText            hle_ttf2_SizeText
#define TTF_SizeUTF8            hle_ttf2_SizeUTF8
#define TTF_RenderText_Solid    hle_ttf2_RenderText_Solid
#define TTF_RenderText_Blended  hle_ttf2_RenderText_Blended
#define TTF_RenderUTF8_Blended  hle_ttf2_RenderUTF8_Blended
#endif /* HLE_SDL3 */
#endif
