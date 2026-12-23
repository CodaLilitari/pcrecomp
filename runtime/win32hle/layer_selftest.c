/*
 * layer_selftest.c - what a host needs for a pause menu of its own: a layer
 * over the window (hle_screen_layer) and all sound standing still
 * (hle_sound_hold). Under SDL's dummy drivers:
 *
 *   - the layer is drawn at a pump though the game has shown nothing, with
 *     the window's size and no picture;
 *   - it gets the events first, and what it does not take goes its usual way:
 *     a key held as it opened is not left down for the game;
 *   - taken away, it is neither asked nor drawn;
 *   - a held sound's play cursor stands, and goes on from there.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hle_sdl.h"
#include "win32hle.h"
#include "host.h"

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL %s\n", what); fails++; } }
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
#define A(p) hle_va(p)

static int g_events, g_draws, g_w, g_h, g_picture, g_take = 1;
static int on_event(const SDL_Event *e) {
    if (e->type != SDL_KEYDOWN && e->type != SDL_KEYUP) return 0;
    g_events++;
    return g_take && e->type == SDL_KEYDOWN;
}
static void on_draw(SDL_Renderer *r, SDL_Texture *picture, const SDL_Rect *at, int w, int h) {
    g_draws++, g_w = w, g_h = h, g_picture = picture || at;
    ok("the renderer is the window's", r != NULL);
}
static void key(uint32_t type, SDL_Scancode code, SDL_Keycode sym) {
    SDL_Event e;
    SDL_zero(e);
    e.type = type;
    hle_sdl_scancode(&e) = code, hle_sdl_keysym(&e) = sym;
    SDL_PushEvent(&e);
}
static void pump(void) { SDL_Delay(20); hle_screen_pump(); }

static uint32_t cursor(uint32_t b) {
    uint32_t *at = (uint32_t *)hle_alloc(4), a[3] = { b, A(at), 0 };
    call("IDirectSoundBuffer::GetCurrentPosition", 3, a);
    return *at;
}

int main(void) {
    static const hle_screen_layer_t layer = { on_event, on_draw, NULL };
    setenv("SDL_VIDEODRIVER", "dummy", 1), setenv("SDL_AUDIODRIVER", "dummy", 1);
    recomp_host_init();
    ok("the window opens", hle_screen_open("layer_selftest", 0, 0) == 0);

    key(SDL_KEYDOWN, SDL_SCANCODE_A, SDLK_a);
    pump();
    ok("without a layer the key is the game's", hle_input_vk('A') & 0x80);
    ok("no layer is open", !hle_screen_layer_open());

    hle_screen_layer(&layer);
    ok("a layer is open", hle_screen_layer_open());
    pump();
    ok("drawn though the game shows nothing", g_draws == 1 && g_w > 0 && g_h > 0 && !g_picture);
    key(SDL_KEYDOWN, SDL_SCANCODE_B, SDLK_b);
    key(SDL_KEYUP, SDL_SCANCODE_A, SDLK_a);
    pump();
    ok("it gets both keys", g_events == 2);
    ok("the one it took is not the game's", !(hle_input_vk('B') & 0x80));
    ok("the one let go is let go for the game too", !(hle_input_vk('A') & 0x80));

    hle_screen_layer(NULL);
    int draws = g_draws;
    key(SDL_KEYDOWN, SDL_SCANCODE_C, SDLK_c);
    pump();
    ok("gone: not asked and not drawn", g_events == 2 && g_draws == draws && (hle_input_vk('C') & 0x80));

    /* the number pad's keys have the arrows' scan codes */
    ok("scan codes", hle_screen_scan_code(SDL_SCANCODE_KP_4) == 0x4B && hle_screen_scan_code(SDL_SCANCODE_LEFT) == 0x4B
       && hle_screen_scan_code(SDL_SCANCODE_KP_MINUS) == 0x4A && !hle_screen_scan_code(SDL_SCANCODE_F13));

    /* a second of silence, looping */
    uint32_t *out = (uint32_t *)hle_alloc(4), create[3] = { 0, A(out), 0 };
    ok("DirectSoundCreate", call("DirectSoundCreate", 3, create) == 0);
    uint32_t *format = (uint32_t *)hle_alloc(20), *desc = (uint32_t *)hle_alloc(20);
    format[0] = 1 | 1 << 16, format[1] = 22050, format[2] = 44100, format[3] = 2 | 16 << 16, format[4] = 0;
    desc[0] = 20, desc[1] = 0, desc[2] = 44100, desc[3] = 0, desc[4] = A(format);
    uint32_t make[4] = { *out, A(desc), A(out), 0 };
    ok("CreateSoundBuffer", call("IDirectSound::CreateSoundBuffer", 4, make) == 0);
    uint32_t b = *out, play[4] = { b, 0, 0, 1 };
    call("IDirectSoundBuffer::Play", 4, play);
    SDL_Delay(150);
    ok("a sound plays", cursor(b) > 0);
    hle_sound_hold(1);
    SDL_Delay(120);                                      /* the mix that fades it out */
    uint32_t held = cursor(b);
    SDL_Delay(200);
    ok("held: it stands", cursor(b) == held);
    hle_sound_hold(0);
    SDL_Delay(100);
    uint32_t on = (cursor(b) + 44100 - held) % 44100;
    ok("let go: on from there", on > 0 && on < 44100 / 2);

    if (!fails) printf("layer_selftest: all checks passed\n");
    return fails != 0;
}
