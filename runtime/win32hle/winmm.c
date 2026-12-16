/*
 * winmm.c - win32hle WINMM: multimedia timers, joystick, waveOut audio,
 * virtual audio mixer (connected to DirectSound Wave & MCI CD-Audio buses),
 * aux CD volume, Video for Windows stubs, mmio RIFF reader, and MCI CD-Audio.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"

#define MMSYSERR_NOERROR      0u
#define MMSYSERR_ERROR        1u
#define MMSYSERR_BADDEVICEID  2u
#define MMSYSERR_INVALHANDLE  5u
#define MMSYSERR_INVALFLAG    10u
#define MMSYSERR_INVALPARAM   11u
#define MIXERR_INVALLINE      1024u
#define MIXERR_INVALCONTROL   1025u
#define JOYERR_UNPLUGGED      167u
#define WHDR_DONE             0x00000001u
#define WHDR_INQUEUE          0x00000010u

/* --- multimedia timer --- */
static void m_timeGetTime(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    RET((uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u), 0);
}
static void m_timeBeginPeriod(void) { RET(MMSYSERR_NOERROR, 1); }
static void m_timeGetDevCaps(void) {           /* (&TIMECAPS, size) */
    if (A32(0) && A32(1) >= 8) MEM32(A32(0)) = 1, MEM32(A32(0) + 4) = 1000000;
    RET(MMSYSERR_NOERROR, 2);
}

/* --- multimedia timers ---
 * Each timer is a host thread that calls the guest's callback through
 * hle_call_guest, so the callback runs once it gets the machine, as on
 * Windows it runs on winmm's thread. timeKillEvent returns only once a
 * callback already under way has finished (giving the machine up while it
 * waits): a game frees what its callback uses right after the kill
 * (Tiberian Sun's movie audio, its bring-up log 8). */
#define MAX_MMTIMERS 32
static struct { volatile int used, killed, inflight; uint32_t id, delay, proc, user, flags; pthread_t thread; } g_mmt[MAX_MMTIMERS];
static uint32_t g_mmt_next = 1;
volatile unsigned hle_mmt_fired, hle_mmt_started;      /* a host's diagnostics */
static void *mmtimer(void *arg) {
    __sync_fetch_and_add(&hle_mmt_started, 1);
    int i = (int)(intptr_t)arg;
    uint32_t due = hle_ticks_ms() + g_mmt[i].delay;
    for (;;) {
        int32_t wait = (int32_t)(due - hle_ticks_ms());
        if (wait > 0) usleep((useconds_t)wait * 1000u);
        if (g_mmt[i].killed) break;
        __sync_fetch_and_add(&g_mmt[i].inflight, 1);
        if (!g_mmt[i].killed) {
            if (g_mmt[i].flags & 0x30u) {                /* TIME_CALLBACK_EVENT_SET / _PULSE: proc is an event */
                uint32_t h = g_mmt[i].proc;
                mach_enter();
                hle_set_event(h);
                mach_leave();
            } else {
                uint32_t a[5] = { g_mmt[i].id, 0, g_mmt[i].user, 0, 0 };
                hle_call_guest(g_mmt[i].proc, 5, a);
                __sync_fetch_and_add(&hle_mmt_fired, 1);
            }
        }
        __sync_fetch_and_sub(&g_mmt[i].inflight, 1);
        if (!(g_mmt[i].flags & 1u)) break;               /* TIME_ONESHOT */
        due += g_mmt[i].delay ? g_mmt[i].delay : 1;
        if ((int32_t)(hle_ticks_ms() - due) > 1000) due = hle_ticks_ms();   /* fell far behind: no catch-up storm */
    }
    g_mmt[i].used = 0;
    return NULL;
}
static void m_timeSetEvent(void) {             /* (delay, resolution, proc, user, flags) */
    for (int i = 0; i < MAX_MMTIMERS; i++)
        if (!g_mmt[i].used) {
            g_mmt[i].used = 1, g_mmt[i].killed = 0, g_mmt[i].inflight = 0;
            g_mmt[i].id = g_mmt_next++, g_mmt[i].delay = A32(0), g_mmt[i].proc = A32(2), g_mmt[i].user = A32(3), g_mmt[i].flags = A32(4);
            if (pthread_create(&g_mmt[i].thread, NULL, mmtimer, (void *)(intptr_t)i) != 0) { g_mmt[i].used = 0; RET(0, 5); }
            pthread_detach(g_mmt[i].thread);
            RET(g_mmt[i].id, 5);
        }
    RET(0, 5);
}
static void m_timeKillEvent(void) {
    for (int i = 0; i < MAX_MMTIMERS; i++)
        if (g_mmt[i].used && g_mmt[i].id == A32(0) && !g_mmt[i].killed) {
            g_mmt[i].killed = 1;
            if (!pthread_equal(g_mmt[i].thread, pthread_self()))
                while (g_mmt[i].inflight) { hle_block_begin(); usleep(200); hle_block_end(); }
            RET(MMSYSERR_NOERROR, 1);
        }
    RET(97u /* MMSYSERR_INVALPARAM */, 1);
}
static void m_timeEndPeriod(void)   { RET(MMSYSERR_NOERROR, 1); }

/* --- joystick: none present, so the game takes its keyboard/mouse path --- */
static void m_joyGetNumDevs(void)   { RET(0, 0); }
static void m_joyGetDevCapsA(void)  { RET(JOYERR_UNPLUGGED, 3); }
static void m_joyGetPos(void)       { RET(JOYERR_UNPLUGGED, 2); }
static void m_joyGetPosEx(void)     { RET(JOYERR_UNPLUGGED, 2); }

/* --- waveOut: a silent device that retires every buffer at once ---
 * waveOutOpen succeeds with a fake handle; waveOutWrite marks the WAVEHDR done
 * and not-in-queue, so a mixer that waits for buffers to drain keeps going. */
static void m_waveOutOpen(void) {              /* (&hwo, devID, &fmt, cb, inst, flags) */
    uint32_t ph = A32(0);
    if (ph) MEM32(ph) = 0x5A5E0001u;           /* a nonzero HWAVEOUT */
    RET(MMSYSERR_NOERROR, 6);
}
static void m_waveOutWrite(void) {             /* (hwo, lpWaveHdr, cbwh) */
    uint32_t wh = A32(1);
    if (wh) { MEM32(wh + 16) = (MEM32(wh + 16) | WHDR_DONE) & ~WHDR_INQUEUE; }
    RET(MMSYSERR_NOERROR, 3);
}
static void m_waveOutPrepareHeader(void)   { uint32_t wh=A32(1); if(wh) MEM32(wh+16)|=0x00000002u/*WHDR_PREPARED*/; RET(MMSYSERR_NOERROR, 3); }
static void m_waveOutUnprepareHeader(void) { uint32_t wh=A32(1); if(wh) MEM32(wh+16)&=~0x00000002u; RET(MMSYSERR_NOERROR, 3); }
static void m_waveOutReset(void)       { RET(MMSYSERR_NOERROR, 1); }
static void m_waveOutClose(void)       { RET(MMSYSERR_NOERROR, 1); }
static void m_waveOutGetNumDevs(void)  { RET(1, 0); }          /* one (silent) device */
static void m_waveOutGetDevCapsA(void) { RET(MMSYSERR_NOERROR, 3); }

/* --- virtual audio mixer + waveOut / aux volume controls ---
 * Exposes one mixer device (id 0) with a speakers destination and three
 * sources: WaveOut (SFX, drives hle_dsound_set_wave_gain), CompactDisc
 * (CD music, drives hle_mci_set_cd_gain), and Synthesizer (MIDI).
 * Linear [0..65535] -> [0.0..1.0] gain scaling matches WinMM hardware mixers
 * and games that map a -10000..0 volume slider linearly onto 0..65535. */
#define MIXERLINE_COMPONENTTYPE_DST_SPEAKERS    0x00000004u
#define MIXERLINE_COMPONENTTYPE_SRC_SYNTHESIZER 0x00001004u
#define MIXERLINE_COMPONENTTYPE_SRC_COMPACTDISC 0x00001005u
#define MIXERLINE_COMPONENTTYPE_SRC_WAVEOUT     0x00001008u
#define MIXERCONTROL_CONTROLTYPE_VOLUME         0x50030001u
#define MIXER_HANDLE_BASE                       0x4D580001u
#define MAX_MIXER_HANDLES                       32

enum { MX_LINE_MASTER = 0, MX_LINE_WAVE = 1, MX_LINE_CD = 2, MX_LINE_MIDI = 3, MX_LINE_COUNT = 4 };
static const struct {
    uint32_t line_id, dest, src, comp, target_type, ctrl_id;
    const char *short_name, *name, *ctrl_short, *ctrl_name;
} g_mx_lines[MX_LINE_COUNT] = {
    { 0xFFFF0000u, 0, 0, MIXERLINE_COMPONENTTYPE_DST_SPEAKERS,    0, 1, "Speakers", "Speakers",    "Volume", "Master Volume" },
    { 0x00000000u, 0, 0, MIXERLINE_COMPONENTTYPE_SRC_WAVEOUT,     1, 2, "Wave",     "Wave",        "Volume", "Wave Volume" },
    { 0x00010000u, 0, 1, MIXERLINE_COMPONENTTYPE_SRC_COMPACTDISC, 5, 3, "CD Audio", "CD Audio",    "Volume", "CD Audio Volume" },
    { 0x00020000u, 0, 2, MIXERLINE_COMPONENTTYPE_SRC_SYNTHESIZER, 3, 4, "MIDI",     "Synthesizer", "Volume", "MIDI Volume" },
};
static pthread_mutex_t g_mx_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_mx_vol_l[MX_LINE_COUNT] = { 65535, 65535, 65535, 65535 };
static uint16_t g_mx_vol_r[MX_LINE_COUNT] = { 65535, 65535, 65535, 65535 };
static uint8_t  g_mx_open[MAX_MIXER_HANDLES];
static int      g_mx_trace = -1;

static int mx_trace(void) {
    if (g_mx_trace < 0) {
        const char *a = getenv("HLE_AUDIOTRACE"), *m = getenv("HLE_MCITRACE");
        g_mx_trace = ((a && *a && strcmp(a, "0") != 0) || (m && *m && strcmp(m, "0") != 0)) ? 1 : 0;
    }
    return g_mx_trace;
}

static void mx_apply_line_locked(int idx) {
    float avg = ((float)g_mx_vol_l[idx] + (float)g_mx_vol_r[idx]) * (0.5f / 65535.0f);
    if (mx_trace())
        fprintf(stderr, "[winmm] mixer %s volume -> L=%u R=%u (gain=%.3f)\n",
                g_mx_lines[idx].short_name, g_mx_vol_l[idx], g_mx_vol_r[idx], avg);
    if (idx == MX_LINE_MASTER) hle_dsound_set_master(avg);
    else if (idx == MX_LINE_WAVE) hle_dsound_set_wave_gain(avg);
    else if (idx == MX_LINE_CD) hle_mci_set_cd_gain(avg);
}

static int mx_valid_obj_locked(uint32_t hmxobj, uint32_t flags) {
    uint32_t objf = flags & 0xF0000000u;
    if (objf == 0x80000000u /* MIXER_OBJECTF_HMIXER */ ||
        (hmxobj >= MIXER_HANDLE_BASE && hmxobj < MIXER_HANDLE_BASE + MAX_MIXER_HANDLES)) {
        if (hmxobj < MIXER_HANDLE_BASE || hmxobj >= MIXER_HANDLE_BASE + MAX_MIXER_HANDLES) return 0;
        return g_mx_open[hmxobj - MIXER_HANDLE_BASE] != 0;
    }
    /* Device index 0 (or HWAVEOUT handle) refers to our single virtual mixer */
    return hmxobj == 0 || hmxobj == 0x5A5E0001u;
}

static void write_cstr(uint32_t dst, const char *src, size_t maxn) {
    if (!dst || !maxn) return;
    char *p = (char *)hle_ptr(dst);
    snprintf(p, maxn, "%s", src ? src : "");
}

static void m_waveOutSetVolume(void) {                   /* (hwo, dwVolume: low16=L, high16=R) */
    uint32_t v = A32(1);
    pthread_mutex_lock(&g_mx_lock);
    g_mx_vol_l[MX_LINE_WAVE] = (uint16_t)(v & 0xFFFFu);
    g_mx_vol_r[MX_LINE_WAVE] = (uint16_t)((v >> 16) & 0xFFFFu);
    mx_apply_line_locked(MX_LINE_WAVE);
    pthread_mutex_unlock(&g_mx_lock);
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetVolume(void) {
    if (A32(1)) {
        pthread_mutex_lock(&g_mx_lock);
        uint32_t v = (uint32_t)g_mx_vol_l[MX_LINE_WAVE] | ((uint32_t)g_mx_vol_r[MX_LINE_WAVE] << 16);
        pthread_mutex_unlock(&g_mx_lock);
        MEM32(A32(1)) = v;
    }
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetID(void)      { if (A32(1)) MEM32(A32(1)) = 0; RET(MMSYSERR_NOERROR, 2); }

static void m_auxGetNumDevs(void)     { RET(1, 0); }
static void m_auxGetDevCapsA(void) {                     /* (devId, LPAUXCAPSA, cb) */
    uint32_t id = A32(0), dst = A32(1), cb = A32(2);
    if (id != 0) RET(MMSYSERR_BADDEVICEID, 3);
    if (!dst || cb < 48) RET(MMSYSERR_INVALPARAM, 3);
    memset(hle_ptr(dst), 0, cb);
    MEM16(dst + 0) = 1, MEM16(dst + 2) = 1;
    MEM32(dst + 4) = 0x00010000u;
    write_cstr(dst + 8, "HLE CD Audio", 32);
    MEM16(dst + 40) = 1u;                                /* AUXCAPS_CDAUDIO */
    MEM32(dst + 44) = 1u | 2u;                           /* AUXCAPS_VOLUME | AUXCAPS_LRVOLUME */
    RET(MMSYSERR_NOERROR, 3);
}
static void m_auxGetVolume(void) {                       /* (devId, &vol) */
    if (A32(0) != 0) RET(MMSYSERR_BADDEVICEID, 2);
    if (A32(1)) {
        pthread_mutex_lock(&g_mx_lock);
        uint32_t v = (uint32_t)g_mx_vol_l[MX_LINE_CD] | ((uint32_t)g_mx_vol_r[MX_LINE_CD] << 16);
        pthread_mutex_unlock(&g_mx_lock);
        MEM32(A32(1)) = v;
    }
    RET(MMSYSERR_NOERROR, 2);
}
static void m_auxSetVolume(void) {                       /* (devId, vol) */
    if (A32(0) != 0) RET(MMSYSERR_BADDEVICEID, 2);
    uint32_t v = A32(1);
    pthread_mutex_lock(&g_mx_lock);
    g_mx_vol_l[MX_LINE_CD] = (uint16_t)(v & 0xFFFFu);
    g_mx_vol_r[MX_LINE_CD] = (uint16_t)((v >> 16) & 0xFFFFu);
    mx_apply_line_locked(MX_LINE_CD);
    pthread_mutex_unlock(&g_mx_lock);
    RET(MMSYSERR_NOERROR, 2);
}

static void m_mixerGetNumDevs(void) { RET(1, 0); }
static void m_mixerGetDevCapsA(void) {                   /* (uMxId, pmxcaps, cbmxcaps) */
    uint32_t id = A32(0), dst = A32(1), cb = A32(2);
    if (id != 0 && (id < MIXER_HANDLE_BASE || id >= MIXER_HANDLE_BASE + MAX_MIXER_HANDLES))
        RET(MMSYSERR_BADDEVICEID, 3);
    if (!dst || cb < 48) RET(MMSYSERR_INVALPARAM, 3);
    memset(hle_ptr(dst), 0, cb);
    MEM16(dst + 0) = 1, MEM16(dst + 2) = 1;
    MEM32(dst + 4) = 0x00010000u;
    write_cstr(dst + 8, "HLE Audio Mixer", 32);
    MEM32(dst + 40) = 0;                                 /* fdwSupport */
    MEM32(dst + 44) = 1;                                 /* cDestinations */
    RET(MMSYSERR_NOERROR, 3);
}
static void m_mixerOpen(void) {                          /* (&hmx, uMxId, cb, inst, fdwOpen) */
    uint32_t ph = A32(0), id = A32(1), flags = A32(4);
    uint32_t objf = flags & 0xF0000000u;
    if (objf == 0 && id != 0) { if (ph) MEM32(ph) = 0; RET(MMSYSERR_BADDEVICEID, 5); }
    pthread_mutex_lock(&g_mx_lock);
    int slot = -1;
    for (int i = 0; i < MAX_MIXER_HANDLES; i++) if (!g_mx_open[i]) { slot = i; g_mx_open[i] = 1; break; }
    pthread_mutex_unlock(&g_mx_lock);
    if (slot < 0) { if (ph) MEM32(ph) = 0; RET(MMSYSERR_ERROR, 5); }
    if (ph) MEM32(ph) = MIXER_HANDLE_BASE + (uint32_t)slot;
    RET(MMSYSERR_NOERROR, 5);
}
static void m_mixerClose(void) {                         /* (hmx) */
    uint32_t h = A32(0);
    if (h < MIXER_HANDLE_BASE || h >= MIXER_HANDLE_BASE + MAX_MIXER_HANDLES) RET(MMSYSERR_INVALHANDLE, 1);
    pthread_mutex_lock(&g_mx_lock);
    int was = g_mx_open[h - MIXER_HANDLE_BASE];
    g_mx_open[h - MIXER_HANDLE_BASE] = 0;
    pthread_mutex_unlock(&g_mx_lock);
    RET(was ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE, 1);
}
static void m_mixerGetID(void) {                         /* (hmxobj, &uMxId, fdwId) */
    pthread_mutex_lock(&g_mx_lock);
    int ok = mx_valid_obj_locked(A32(0), A32(2));
    pthread_mutex_unlock(&g_mx_lock);
    if (!ok) RET(MMSYSERR_INVALHANDLE, 3);
    if (A32(1)) MEM32(A32(1)) = 0;
    RET(MMSYSERR_NOERROR, 3);
}
static void m_mixerGetLineInfoA(void) {                  /* (hmxobj, pmxl, fdwInfo) */
    uint32_t h = A32(0), p = A32(1), flags = A32(2);
    pthread_mutex_lock(&g_mx_lock);
    int ok = mx_valid_obj_locked(h, flags);
    pthread_mutex_unlock(&g_mx_lock);
    if (!ok) RET(MMSYSERR_INVALHANDLE, 3);
    if (!p || MEM32(p) < 0xA8u) RET(MMSYSERR_INVALPARAM, 3);
    int idx = -1;
    uint32_t q = flags & 0x0Fu;
    if (q == 0u /* DESTINATION */) {
        if (MEM32(p + 4) == 0) idx = MX_LINE_MASTER;
    } else if (q == 1u /* SOURCE */) {
        uint32_t dst = MEM32(p + 4), src = MEM32(p + 8);
        for (int i = 1; i < MX_LINE_COUNT; i++)
            if (g_mx_lines[i].dest == dst && g_mx_lines[i].src == src) { idx = i; break; }
    } else if (q == 2u /* LINEID */) {
        uint32_t lid = MEM32(p + 12);
        for (int i = 0; i < MX_LINE_COUNT; i++)
            if (g_mx_lines[i].line_id == lid) { idx = i; break; }
    } else if (q == 3u /* COMPONENTTYPE */) {
        uint32_t comp = MEM32(p + 24);
        for (int i = 0; i < MX_LINE_COUNT; i++)
            if (g_mx_lines[i].comp == comp) { idx = i; break; }
    } else if (q == 4u /* TARGETTYPE */) {
        uint32_t tt = MEM32(p + 0x78);
        for (int i = 0; i < MX_LINE_COUNT; i++)
            if (g_mx_lines[i].target_type == tt) { idx = i; break; }
    } else {
        RET(MMSYSERR_INVALFLAG, 3);
    }
    if (idx < 0) RET(MIXERR_INVALLINE, 3);
    uint32_t cb = MEM32(p);
    memset(hle_ptr(p), 0, 0xA8u);
    MEM32(p + 0x00) = cb;
    MEM32(p + 0x04) = g_mx_lines[idx].dest;
    MEM32(p + 0x08) = g_mx_lines[idx].src;
    MEM32(p + 0x0C) = g_mx_lines[idx].line_id;
    MEM32(p + 0x10) = 0x00000001u | (idx > 0 ? 0x80000000u : 0u);  /* ACTIVE [| SOURCE] */
    MEM32(p + 0x18) = g_mx_lines[idx].comp;
    MEM32(p + 0x1C) = 2;                                 /* cChannels */
    MEM32(p + 0x20) = idx == 0 ? (uint32_t)(MX_LINE_COUNT - 1) : 0u; /* cConnections */
    MEM32(p + 0x24) = 1;                                 /* cControls */
    write_cstr(p + 0x28, g_mx_lines[idx].short_name, 16);
    write_cstr(p + 0x38, g_mx_lines[idx].name, 64);
    MEM32(p + 0x78) = g_mx_lines[idx].target_type;
    MEM32(p + 0x7C) = 0;
    MEM16(p + 0x80) = 1, MEM16(p + 0x82) = 1;
    MEM32(p + 0x84) = 0x00010000u;
    write_cstr(p + 0x88, "HLE Audio Mixer", 32);
    RET(MMSYSERR_NOERROR, 3);
}
static void m_mixerGetLineControlsA(void) {              /* (hmxobj, pmxlc, fdwControls) */
    uint32_t h = A32(0), p = A32(1), flags = A32(2);
    pthread_mutex_lock(&g_mx_lock);
    int ok = mx_valid_obj_locked(h, flags);
    pthread_mutex_unlock(&g_mx_lock);
    if (!ok) RET(MMSYSERR_INVALHANDLE, 3);
    if (!p || MEM32(p) < 0x18u) RET(MMSYSERR_INVALPARAM, 3);
    uint32_t lid = MEM32(p + 0x04), id_or_type = MEM32(p + 0x08);
    uint32_t cnt = MEM32(p + 0x0C), cbctrl = MEM32(p + 0x10), arr = MEM32(p + 0x14);
    if (!arr || cnt < 1 || cbctrl < 0x94u) RET(MMSYSERR_INVALPARAM, 3);
    int idx = -1;
    uint32_t q = flags & 0x0Fu;
    if (q == 0u /* ALL */) {
        for (int i = 0; i < MX_LINE_COUNT; i++) if (g_mx_lines[i].line_id == lid) { idx = i; break; }
    } else if (q == 1u /* ONEBYID */) {
        for (int i = 0; i < MX_LINE_COUNT; i++) if (g_mx_lines[i].ctrl_id == id_or_type) { idx = i; break; }
    } else if (q == 2u /* ONEBYTYPE */) {
        if (id_or_type != MIXERCONTROL_CONTROLTYPE_VOLUME) RET(MIXERR_INVALCONTROL, 3);
        for (int i = 0; i < MX_LINE_COUNT; i++) if (g_mx_lines[i].line_id == lid) { idx = i; break; }
    } else {
        RET(MMSYSERR_INVALFLAG, 3);
    }
    if (idx < 0) RET(MIXERR_INVALLINE, 3);
    MEM32(p + 0x04) = g_mx_lines[idx].line_id;
    MEM32(p + 0x0C) = 1;
    memset(hle_ptr(arr), 0, 0x94u);
    MEM32(arr + 0x00) = 0x94u;                           /* cbStruct */
    MEM32(arr + 0x04) = g_mx_lines[idx].ctrl_id;         /* dwControlID */
    MEM32(arr + 0x08) = MIXERCONTROL_CONTROLTYPE_VOLUME; /* dwControlType */
    MEM32(arr + 0x0C) = 0;                               /* fdwControl */
    MEM32(arr + 0x10) = 0;                               /* cMultipleItems */
    write_cstr(arr + 0x14, g_mx_lines[idx].ctrl_short, 16);
    write_cstr(arr + 0x24, g_mx_lines[idx].ctrl_name, 64);
    MEM32(arr + 0x64) = 0u;                              /* Bounds.dwMinimum */
    MEM32(arr + 0x68) = 65535u;                          /* Bounds.dwMaximum */
    MEM32(arr + 0x7C) = 0u;                              /* Metrics.cSteps */
    RET(MMSYSERR_NOERROR, 3);
}
static int mx_line_for_ctrl(uint32_t ctrl_id) {
    for (int i = 0; i < MX_LINE_COUNT; i++)
        if (g_mx_lines[i].ctrl_id == ctrl_id) return i;
    return -1;
}
static void m_mixerGetControlDetailsA(void) {            /* (hmxobj, pmxcd, fdwDetails) */
    uint32_t h = A32(0), p = A32(1), flags = A32(2);
    pthread_mutex_lock(&g_mx_lock);
    int ok = mx_valid_obj_locked(h, flags);
    if (!ok) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALHANDLE, 3); }
    if (!p || MEM32(p) < 0x18u) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALPARAM, 3); }
    int idx = mx_line_for_ctrl(MEM32(p + 0x04));
    uint32_t ch = MEM32(p + 0x08), cb = MEM32(p + 0x10), pa = MEM32(p + 0x14);
    if (idx < 0) { pthread_mutex_unlock(&g_mx_lock); RET(MIXERR_INVALCONTROL, 3); }
    if (!pa || cb < 4 || ch == 0) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALPARAM, 3); }
    if (ch == 1) {
        MEM32(pa) = ((uint32_t)g_mx_vol_l[idx] + (uint32_t)g_mx_vol_r[idx]) / 2u;
    } else {
        MEM32(pa) = g_mx_vol_l[idx];
        MEM32(pa + cb) = g_mx_vol_r[idx];
    }
    pthread_mutex_unlock(&g_mx_lock);
    RET(MMSYSERR_NOERROR, 3);
}
static void m_mixerSetControlDetails(void) {             /* (hmxobj, pmxcd, fdwDetails) */
    uint32_t h = A32(0), p = A32(1), flags = A32(2);
    pthread_mutex_lock(&g_mx_lock);
    int ok = mx_valid_obj_locked(h, flags);
    if (!ok) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALHANDLE, 3); }
    if (!p || MEM32(p) < 0x18u) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALPARAM, 3); }
    int idx = mx_line_for_ctrl(MEM32(p + 0x04));
    uint32_t ch = MEM32(p + 0x08), cb = MEM32(p + 0x10), pa = MEM32(p + 0x14);
    if (idx < 0) { pthread_mutex_unlock(&g_mx_lock); RET(MIXERR_INVALCONTROL, 3); }
    if (!pa || cb < 4 || ch == 0) { pthread_mutex_unlock(&g_mx_lock); RET(MMSYSERR_INVALPARAM, 3); }
    uint32_t vl = MEM32(pa);
    uint32_t vr = ch >= 2 ? MEM32(pa + cb) : vl;
    if (vl > 65535u) vl = 65535u;
    if (vr > 65535u) vr = 65535u;
    g_mx_vol_l[idx] = (uint16_t)vl;
    g_mx_vol_r[idx] = (uint16_t)vr;
    mx_apply_line_locked(idx);
    pthread_mutex_unlock(&g_mx_lock);
    RET(MMSYSERR_NOERROR, 3);
}

/* --- no recording device --- */
static void m_none0(void)       { RET(0, 0); }                        /* waveInGetNumDevs */
static void m_waveInOpen(void)  { if (A32(0)) MEM32(A32(0)) = 0; RET(MMSYSERR_BADDEVICEID, 6); }
static void m_badhandle1(void)  { RET(MMSYSERR_INVALHANDLE, 1); }     /* (h) */
static void m_badhandle3(void)  { RET(MMSYSERR_INVALHANDLE, 3); }     /* (h, struct, size or flags) */

/* --- Video for Windows (MSVFW32): no codecs / skip AVI playback cleanly --- */
static void m_ICInfo(void) { RET(0, 3); }              /* (type, handler, &ICINFO): FALSE, no such codec */
/* MCIWndCreateA(hwndParent, hInstance, dwStyle, szFile) is __cdecl (WINAPIV):
 * caller cleans the 4 stack arguments, so pop only the return address. */
static void m_MCIWndCreateA(void) { RET(0, 0); }

/* --- MCI (CD audio commands & command strings, implemented in mci_cdaudio.c) --- */
static void m_mciSendCommandA(void)    { RET(hle_mci_send_command(A32(0), A32(1), A32(2), A32(3)), 4); }
static void m_mciSendStringA(void)     { RET(hle_mci_send_string(ASTR(0), ASTR(1), A32(2), A32(3)), 4); }
static void m_mciGetErrorStringA(void) { RET(hle_mci_get_error_string(A32(0), ASTR(1), A32(2)), 3); }

/* --- mmio: RIFF files (WAVs) for reading ---
 * A file is read whole into memory at mmioOpenA, or a caller's buffer is
 * used as it stands (FOURCC_MEM). The direct-buffer calls (mmioGetInfo,
 * mmioAdvance, mmioSetInfo) then hand out that one buffer, which is the
 * whole file, so an advance never has to refill it. Writing is not done:
 * opening for write fails, as with a read-only disk. */
#define MMIOERR_CANNOTOPEN    257u
#define MMIOERR_CHUNKNOTFOUND 265u
#define FOURCC_MEM  0x204D454Du
#define FOURCC_RIFF 0x46464952u
#define FOURCC_LIST 0x5453494Cu
typedef struct { uint8_t *data; uint32_t len, pos; int owns; } hmmio;
static hmmio *MMIO(uint32_t h) { return (hmmio *)hle_handle_obj(h, HLE_H_MMIO); }
static void mmio_info(const hmmio *m, uint32_t info, uint32_t h) {   /* MMIOINFO over the whole file */
    MEM32(info + 20) = m->len, MEM32(info + 24) = hle_va(m->data);
    MEM32(info + 28) = hle_va(m->data) + m->pos, MEM32(info + 32) = hle_va(m->data) + m->len;
    MEM32(info + 36) = MEM32(info + 32), MEM32(info + 40) = 0, MEM32(info + 44) = m->len, MEM32(info + 68) = h;
}
static void m_mmioOpenA(void) {                          /* (name, MMIOINFO*, flags) */
    const char *name = ASTR(0);
    uint32_t info = A32(1), flags = A32(2);
    hmmio *m = (hmmio *)calloc(1, sizeof *m);
    if (info && MEM32(info + 4) == FOURCC_MEM && MEM32(info + 24)) {
        m->data = (uint8_t *)hle_ptr(MEM32(info + 24)), m->len = MEM32(info + 20);
    } else {
        char host[1024];
        FILE *f = !(flags & 0x1003u) && name && hle_host_path(name, host, sizeof host) ? fopen(host, "rb") : NULL;   /* not WRITE, READWRITE, CREATE */
        long n = -1;
        if (f && fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0) rewind(f);
        m->data = f && n >= 0 ? (uint8_t *)hle_alloc((uint32_t)n + 1) : NULL, m->len = (uint32_t)n, m->owns = 1;
        if (!m->data || fread(m->data, 1, (size_t)n, f) != (size_t)n) {
            if (f) fclose(f);
            hle_free(m->data), free(m);
            if (info) MEM32(info + 12) = MMIOERR_CANNOTOPEN;
            RET(0, 3);
        }
        fclose(f);
    }
    uint32_t h = hle_handle_alloc(HLE_H_MMIO, m);
    if (info) MEM32(info + 12) = 0;
    RET(h, 3);
}
static void m_mmioClose(void) {
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 2);
    if (m->owns) hle_free(m->data);
    free(m);
    hle_handle_close(A32(0));
    RET(0, 2);
}
static void m_mmioRead(void) {                           /* (h, buf, n) */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(0xFFFFFFFFu, 3);
    uint32_t n = A32(2) < m->len - m->pos ? A32(2) : m->len - m->pos;
    memcpy(APTR(1), m->data + m->pos, n);
    m->pos += n;
    RET(n, 3);
}
static void m_mmioWrite(void) { RET(0xFFFFFFFFu, 3); }
static void m_mmioSeek(void) {                           /* (h, offset, origin) */
    hmmio *m = MMIO(A32(0));
    int64_t to = (int32_t)A32(1) + (int64_t)(A32(2) == 1 ? m ? m->pos : 0 : A32(2) == 2 ? m ? m->len : 0 : 0);
    if (!m || to < 0 || to > m->len) RET(0xFFFFFFFFu, 3);
    m->pos = (uint32_t)to;
    RET(m->pos, 3);
}
static void m_mmioDescend(void) {                        /* (h, MMCKINFO*, parent, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t ck = A32(1), parent = A32(2), flags = A32(3);
    uint32_t end = parent ? MEM32(parent + 12) + MEM32(parent + 4) : m ? m->len : 0;
    if (!m) RET(MMSYSERR_ERROR, 4);
    if (end > m->len) end = m->len;
    for (;;) {
        if (m->pos + 8 > end) RET(MMIOERR_CHUNKNOTFOUND, 4);
        uint32_t id, size, type = 0;
        memcpy(&id, m->data + m->pos, 4), memcpy(&size, m->data + m->pos + 4, 4);
        uint32_t data = m->pos + 8;
        int list = id == FOURCC_RIFF || id == FOURCC_LIST;
        if (list && data + 4 <= end) memcpy(&type, m->data + data, 4);
        int found = flags & 0x10 ? id == MEM32(ck)                                     /* FINDCHUNK */
                  : flags & 0x20 ? id == FOURCC_RIFF && type == MEM32(ck + 8)          /* FINDRIFF */
                  : flags & 0x40 ? id == FOURCC_LIST && type == MEM32(ck + 8) : 1;     /* FINDLIST */
        if (found) {
            MEM32(ck) = id, MEM32(ck + 4) = size, MEM32(ck + 8) = type, MEM32(ck + 12) = data, MEM32(ck + 16) = 0;
            m->pos = data + (list ? 4 : 0);
            RET(0, 4);
        }
        m->pos = data + size + (size & 1);
    }
}
static void m_mmioAscend(void) {                         /* (h, MMCKINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t ck = A32(1), to = MEM32(ck + 12) + MEM32(ck + 4);
    if (!m) RET(MMSYSERR_ERROR, 3);
    to += to & 1;
    m->pos = to < m->len ? to : m->len;
    RET(0, 3);
}
static void m_mmioGetInfo(void) {                        /* (h, MMIOINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 3);
    memset(APTR(1), 0, 72);
    mmio_info(m, A32(1), A32(0));
    RET(0, 3);
}
static void m_mmioSetInfo(void) {                        /* (h, MMIOINFO*, flags): where pchNext got to */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 3);
    uint32_t next = MEM32(A32(1) + 28) - hle_va(m->data);
    m->pos = next < m->len ? next : m->len;
    RET(0, 3);
}
static void m_mmioAdvance(void) {                        /* (h, MMIOINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 3);
    if (A32(1)) { uint32_t next = MEM32(A32(1) + 28) - hle_va(m->data); m->pos = next < m->len ? next : m->len; mmio_info(m, A32(1), A32(0)); }
    RET(0, 3);
}
static void m_mmioSetBuffer(void) { RET(0, 4); }        /* the buffer is the whole file already */

/* mmioStringToFOURCCA(str, flags): the first four characters, padded with
 * spaces; MMIO_TOUPPER (0x10) upper-cases them. */
static void m_mmioStringToFOURCCA(void) {
    const char *s = ASTR(0);
    uint32_t fcc = 0;
    for (int i = 0, end = 0; i < 4; i++) {
        char c = !end && s && s[i] ? s[i] : (end = 1, ' ');
        if ((A32(1) & 0x10) && c >= 'a' && c <= 'z') c = (char)(c - 32);
        fcc |= (uint32_t)(uint8_t)c << (8 * i);
    }
    RET(fcc, 2);
}

const win32hle_shim win32hle_winmm[] = {
    { "mmioStringToFOURCCA",    m_mmioStringToFOURCCA },
    { "mmioOpenA", m_mmioOpenA }, { "mmioClose", m_mmioClose }, { "mmioRead", m_mmioRead }, { "mmioWrite", m_mmioWrite },
    { "mmioSeek", m_mmioSeek }, { "mmioDescend", m_mmioDescend }, { "mmioAscend", m_mmioAscend },
    { "mmioGetInfo", m_mmioGetInfo }, { "mmioSetInfo", m_mmioSetInfo }, { "mmioAdvance", m_mmioAdvance },
    { "mmioSetBuffer", m_mmioSetBuffer },
    { "timeGetTime",            m_timeGetTime },
    { "timeBeginPeriod",        m_timeBeginPeriod },
    { "timeEndPeriod",          m_timeEndPeriod },
    { "timeGetDevCaps",         m_timeGetDevCaps },
    { "timeSetEvent",           m_timeSetEvent },
    { "timeKillEvent",          m_timeKillEvent },
    { "joyGetNumDevs",          m_joyGetNumDevs },
    { "joyGetDevCapsA",         m_joyGetDevCapsA },
    { "joyGetPos",              m_joyGetPos },
    { "joyGetPosEx",            m_joyGetPosEx },
    { "waveOutOpen",            m_waveOutOpen },
    { "waveOutWrite",           m_waveOutWrite },
    { "waveOutPrepareHeader",   m_waveOutPrepareHeader },
    { "waveOutUnprepareHeader", m_waveOutUnprepareHeader },
    { "waveOutReset",           m_waveOutReset },
    { "waveOutClose",           m_waveOutClose },
    { "waveOutGetNumDevs",      m_waveOutGetNumDevs },
    { "waveOutGetDevCapsA",     m_waveOutGetDevCapsA },
    { "waveOutSetVolume",       m_waveOutSetVolume },
    { "waveOutGetVolume",       m_waveOutGetVolume },
    { "waveOutGetID",           m_waveOutGetID },
    { "auxGetNumDevs",          m_auxGetNumDevs },
    { "auxGetDevCapsA",         m_auxGetDevCapsA },
    { "auxGetVolume",           m_auxGetVolume },
    { "auxSetVolume",           m_auxSetVolume },
    { "mixerGetNumDevs",        m_mixerGetNumDevs },
    { "mixerGetDevCapsA",       m_mixerGetDevCapsA },
    { "mixerOpen",              m_mixerOpen },
    { "mixerClose",             m_mixerClose },
    { "mixerGetID",             m_mixerGetID },
    { "mixerGetLineInfoA",      m_mixerGetLineInfoA },
    { "mixerGetLineControlsA",  m_mixerGetLineControlsA },
    { "mixerGetControlDetailsA", m_mixerGetControlDetailsA },
    { "mixerSetControlDetails", m_mixerSetControlDetails },
    { "waveInGetNumDevs",       m_none0 },
    { "waveInOpen",             m_waveInOpen },
    { "waveInClose",            m_badhandle1 },
    { "waveInReset",            m_badhandle1 },
    { "waveInStart",            m_badhandle1 },
    { "waveInStop",             m_badhandle1 },
    { "waveInPrepareHeader",    m_badhandle3 },
    { "waveInUnprepareHeader",  m_badhandle3 },
    { "waveInAddBuffer",        m_badhandle3 },
    { "waveInGetPosition",      m_badhandle3 },
    { "ICInfo",                 m_ICInfo },
    { "MCIWndCreateA",          m_MCIWndCreateA },
    { "mciSendCommandA",        m_mciSendCommandA },
    { "mciSendStringA",         m_mciSendStringA },
    { "mciGetErrorStringA",     m_mciGetErrorStringA },
    { 0, 0 }
};
