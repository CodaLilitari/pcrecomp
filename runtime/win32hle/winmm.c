/*
 * winmm.c - win32hle WINMM: multimedia timers, joystick, waveOut audio, MCI;
 * no mixer and no recording device.
 * On libc for timing; waveOut plays through dsound.c's host streams, each
 * buffer given back as it has been played (by the clock with no audio at
 * all, so a game's mixer thread keeps its pace without a sound card).
 * Hosts can provide a joystick and CD audio from a BIN/CUE image.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "win32hle.h"
#include "../cdda/cdda.h"

#define MMSYSERR_NOERROR  0u
#define MMSYSERR_ERROR    1u
#define JOYERR_UNPLUGGED  167u
#define WHDR_DONE         0x00000001u
#define WHDR_INQUEUE      0x00000010u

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

/* --- joystick: host-registerable provider (SDL GameController / fake-pad) --- */
static int (*g_joy_present)(int id);
static int (*g_joy_poll)(int id, hle_joy_state_t *out);

void hle_joy_set_provider(int (*present)(int id), int (*poll)(int id, hle_joy_state_t *out)) {
    g_joy_present = present;
    g_joy_poll    = poll;
}

static void m_joyGetNumDevs(void) {
    if (!g_joy_present) RET(0, 0);
    uint32_t n = 0;
    for (int i = 0; i < 16; i++) {
        if (g_joy_present(i)) n++;
    }
    RET(n, 0);
}

static void m_joyGetDevCapsA(void) {             /* (id, &JOYCAPSA, size) */
    uint32_t id = A32(0), dst_va = A32(1), sz = A32(2);
    if (!g_joy_present || id >= 16u || !g_joy_present((int)id)) RET(JOYERR_UNPLUGGED, 3);
    if (!dst_va || sz == 0) RET(11u /* MMSYSERR_INVALPARAM */, 3);
    uint8_t c[404];
    memset(c, 0, sizeof c);
    /* WORD wMid, wPid */
    c[0] = 1; c[2] = 1;
    /* CHAR szPname[32] at +0x04 */
    strcpy((char *)(c + 4), "SDL GameController");
    /* UINT wXmin(+0x24)..wZmax(+0x38), wNumButtons(+0x3C), wPeriodMin(+0x40), wPeriodMax(+0x44) */
    uint32_t v;
    v = 0u;     memcpy(c + 0x24, &v, 4); /* wXmin */
    v = 65535u; memcpy(c + 0x28, &v, 4); /* wXmax */
    v = 0u;     memcpy(c + 0x2C, &v, 4); /* wYmin */
    v = 65535u; memcpy(c + 0x30, &v, 4); /* wYmax */
    v = 0u;     memcpy(c + 0x34, &v, 4); /* wZmin */
    v = 65535u; memcpy(c + 0x38, &v, 4); /* wZmax */
    v = 4u;     memcpy(c + 0x3C, &v, 4); /* wNumButtons */
    v = 10u;    memcpy(c + 0x40, &v, 4); /* wPeriodMin */
    v = 1000u;  memcpy(c + 0x44, &v, 4); /* wPeriodMax */
    /* wRmin..wVmax (+0x48..+0x5C) left 0 so games only query axes we advertise */
    v = 1u;     memcpy(c + 0x60, &v, 4); /* wCaps: JOYCAPS_HASZ */
    v = 3u;     memcpy(c + 0x64, &v, 4); /* wMaxAxes */
    v = 3u;     memcpy(c + 0x68, &v, 4); /* wNumAxes */
    v = 4u;     memcpy(c + 0x6C, &v, 4); /* wMaxButtons */
    memcpy(APTR(1), c, sz < sizeof c ? sz : sizeof c);
    RET(MMSYSERR_NOERROR, 3);
}

static void m_joyGetPos(void) {                  /* (id, &JOYINFO) */
    uint32_t id = A32(0), dst_va = A32(1);
    if (!g_joy_present || !g_joy_poll || id >= 16u || !g_joy_present((int)id)) RET(JOYERR_UNPLUGGED, 2);
    if (!dst_va) RET(11u /* MMSYSERR_INVALPARAM */, 2);
    hle_joy_state_t st = { 32768u, 32768u, 32768u, 32768u, 32768u, 32768u, 0u, 65535u };
    if (!g_joy_poll((int)id, &st)) RET(JOYERR_UNPLUGGED, 2);
    MEM32(dst_va + 0x00) = st.x;
    MEM32(dst_va + 0x04) = st.y;
    MEM32(dst_va + 0x08) = st.z;
    MEM32(dst_va + 0x0C) = st.buttons;
    RET(MMSYSERR_NOERROR, 2);
}

static void m_joyGetPosEx(void) {                /* (id, &JOYINFOEX) */
    uint32_t id = A32(0), dst_va = A32(1);
    if (!g_joy_present || !g_joy_poll || id >= 16u || !g_joy_present((int)id)) RET(JOYERR_UNPLUGGED, 2);
    if (!dst_va || MEM32(dst_va) < 52u) RET(11u /* MMSYSERR_INVALPARAM */, 2);
    hle_joy_state_t st = { 32768u, 32768u, 32768u, 32768u, 32768u, 32768u, 0u, 65535u };
    if (!g_joy_poll((int)id, &st)) RET(JOYERR_UNPLUGGED, 2);
    uint32_t bcnt = 0, bm = st.buttons;
    while (bm) { bcnt += bm & 1u; bm >>= 1; }
    MEM32(dst_va + 0x08) = st.x;
    MEM32(dst_va + 0x0C) = st.y;
    MEM32(dst_va + 0x10) = st.z;
    MEM32(dst_va + 0x14) = st.r;
    MEM32(dst_va + 0x18) = st.u;
    MEM32(dst_va + 0x1C) = st.v;
    MEM32(dst_va + 0x20) = st.buttons;
    MEM32(dst_va + 0x24) = bcnt;
    MEM32(dst_va + 0x28) = st.pov;
    MEM32(dst_va + 0x2C) = 0u;
    MEM32(dst_va + 0x30) = 0u;
    RET(MMSYSERR_NOERROR, 2);
}

/* --- waveOut: the wave device, on dsound.c's host streams ---
 * A game that mixes its own sound streams it here: waveOutOpen takes its
 * format, waveOutWrite a buffer of it at a time, and each buffer's header is
 * given back (WHDR_DONE, and the WOM_DONE the open asked for: a function, a
 * window's message or an event) once the device has played it. So the
 * game's mixer is paced by the sound as it plays, as by a sound card: the
 * buffers go to a host stream (hle_audio_stream_*: mixed with DirectSound's
 * buffers, at the master level), and a thread per device retires each
 * header when the stream has played past its end. With no audio at all the
 * headers are retired by the clock, at the format's rate. */
#define MAX_WAVEOUT   4
#define MAX_WAVEHDR   64
#define HWAVEOUT_BASE 0x5A5E0001u
#define MMSYSERR_BADDEVICEID  2u
#define MMSYSERR_ALLOCATED    4u
#define MMSYSERR_INVALHANDLE  5u
#define MMSYSERR_INVALPARAM   11u
#define WAVERR_BADFORMAT      32u
#define WAVERR_STILLPLAYING   33u
#define WAVERR_UNPREPARED     34u
#define WHDR_PREPARED         0x00000002u
#define WOM_OPEN  0x3BBu
#define WOM_CLOSE 0x3BCu
#define WOM_DONE  0x3BDu
typedef struct {
    volatile int used, closing;
    int stream;                                      /* dsound.c's, or -1: the clock */
    uint32_t rate, channels, bits, block;            /* the format; block: a frame's bytes */
    uint32_t cb, inst, cbtype;                       /* dwCallback, dwInstance and the CALLBACK_ kind */
    uint32_t hdr[MAX_WAVEHDR], frames[MAX_WAVEHDR];  /* the WAVEHDRs not yet played, oldest first */
    int n;
    uint64_t pending, played;                        /* frames in those headers; frames given back so far */
    double clock_frames;                             /* with no stream: what would still be playing, */
    uint32_t clock_at;                               /* and as of when */
    uint32_t volume;                                 /* waveOutSetVolume's: left low, right high */
    pthread_t thread;
} wout_t;
static wout_t g_wout[MAX_WAVEOUT];
static uint32_t g_wave_volume = 0xFFFFFFFFu;         /* the device's, for a handle not open */

static wout_t *WOUT(uint32_t h) {
    uint32_t i = h - HWAVEOUT_BASE;
    return i < MAX_WAVEOUT && g_wout[i].used ? &g_wout[i] : NULL;
}
static uint32_t wout_handle(const wout_t *w) { return HWAVEOUT_BASE + (uint32_t)(w - g_wout); }
static void wout_gain(wout_t *w) {
    if (w->stream >= 0) hle_audio_stream_gain(w->stream, (float)((w->volume & 0xFFFFu) + (w->volume >> 16)) / 131070.0f);
}
/* Frames written and not yet played. */
static uint64_t wout_queued(wout_t *w) {
    if (w->stream >= 0) return (uint64_t)hle_audio_stream_queued(w->stream);
    uint32_t now = hle_ticks_ms();
    w->clock_frames -= (double)(now - w->clock_at) * w->rate / 1000.0;
    if (w->clock_frames < 0) w->clock_frames = 0;
    w->clock_at = now;
    return (uint64_t)w->clock_frames;
}
static void wout_notify(wout_t *w, uint32_t msg, uint32_t hdr) {
    switch (w->cbtype) {
    case 0x00030000u: {                              /* CALLBACK_FUNCTION: (hwo, msg, instance, header, 0) */
        uint32_t a[5] = { wout_handle(w), msg, w->inst, hdr, 0 };
        hle_call_guest(w->cb, 5, a);
        break;
    }
    case 0x00010000u: hle_post_message(w->cb, msg, wout_handle(w), hdr); break;   /* CALLBACK_WINDOW: MM_WOM_* */
    case 0x00050000u: hle_set_event(w->cb); break;                                 /* CALLBACK_EVENT */
    }
}
/* Give back the headers the device has played through, or all of them (a
 * reset). The caller has the machine. */
static void wout_retire(wout_t *w, int all) {
    uint64_t q = all ? 0 : wout_queued(w);
    while (w->n && (all || q + w->frames[0] <= w->pending)) {
        uint32_t hdr = w->hdr[0];
        w->pending -= w->frames[0], w->played += w->frames[0];
        w->n--;
        memmove(w->hdr, w->hdr + 1, (size_t)w->n * sizeof w->hdr[0]);
        memmove(w->frames, w->frames + 1, (size_t)w->n * sizeof w->frames[0]);
        MEM32(hdr + 16) = (MEM32(hdr + 16) | WHDR_DONE) & ~WHDR_INQUEUE;
        wout_notify(w, WOM_DONE, hdr);               /* may write the next buffer */
    }
}
static void *wout_pump(void *arg) {
    wout_t *w = (wout_t *)arg;
    while (!w->closing) {
        usleep(4000);
        mach_enter();
        if (!w->closing) wout_retire(w, 0);
        mach_leave();
    }
    return NULL;
}
static void m_waveOutOpen(void) {              /* (&hwo, devID, &WAVEFORMATEX, callback, instance, flags) */
    uint32_t ph = A32(0), f = A32(2), cb = A32(3), inst = A32(4), fl = A32(5);
    if (!f) RET(MMSYSERR_INVALPARAM, 6);
    uint32_t tag = MEM16(f), ch = MEM16(f + 2), rate = MEM32(f + 4), bits = MEM16(f + 14);
    if (tag != 1 || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || !rate) RET(WAVERR_BADFORMAT, 6);   /* PCM only */
    if (fl & 1u) RET(MMSYSERR_NOERROR, 6);     /* WAVE_FORMAT_QUERY: it could be opened */
    for (int i = 0; i < MAX_WAVEOUT; i++) {
        wout_t *w = &g_wout[i];
        if (w->used) continue;
        memset(w, 0, sizeof *w);
        w->rate = rate, w->channels = ch, w->bits = bits, w->block = ch * bits / 8;
        w->cb = cb, w->inst = inst, w->cbtype = fl & 0x00070000u;
        w->volume = g_wave_volume, w->clock_at = hle_ticks_ms();
        w->stream = hle_audio_stream_open((int)rate, (int)ch);
        wout_gain(w);
        w->used = 1;
        if (pthread_create(&w->thread, NULL, wout_pump, w) != 0) {
            if (w->stream >= 0) hle_audio_stream_close(w->stream);
            w->used = 0;
            RET(MMSYSERR_ERROR, 6);
        }
        if (ph) MEM32(ph) = wout_handle(w);
        wout_notify(w, WOM_OPEN, 0);
        RET(MMSYSERR_NOERROR, 6);
    }
    RET(MMSYSERR_ALLOCATED, 6);
}
static void m_waveOutWrite(void) {             /* (hwo, &WAVEHDR, size) */
    wout_t *w = WOUT(A32(0));
    uint32_t wh = A32(1);
    if (!w) RET(MMSYSERR_INVALHANDLE, 3);
    if (!wh) RET(MMSYSERR_INVALPARAM, 3);
    if (!(MEM32(wh + 16) & WHDR_PREPARED)) RET(WAVERR_UNPREPARED, 3);
    uint32_t data = MEM32(wh), frames = data ? MEM32(wh + 4) / w->block : 0;
    if (w->n == MAX_WAVEHDR) wout_retire(w, 1);          /* more than a device queues: the ones before are done */
    MEM32(wh + 16) = (MEM32(wh + 16) | WHDR_INQUEUE) & ~WHDR_DONE;
    for (uint32_t at = 0; w->stream >= 0 && at < frames; ) {
        int16_t pcm[2 * 1024];
        uint32_t n = frames - at < 1024 ? frames - at : 1024;
        for (uint32_t k = 0; k < n * w->channels; k++)
            pcm[k] = w->bits == 16 ? (int16_t)MEM16(data + 2 * (at * w->channels + k))
                                   : (int16_t)(((int)MEM8(data + at * w->channels + k) - 128) << 8);
        hle_audio_stream_push(w->stream, pcm, (int)n);
        at += n;
    }
    if (w->stream < 0) (void)wout_queued(w), w->clock_frames += frames;
    w->hdr[w->n] = wh, w->frames[w->n] = frames, w->n++, w->pending += frames;
    RET(MMSYSERR_NOERROR, 3);
}
static void m_waveOutPrepareHeader(void)   { uint32_t wh = A32(1); if (wh) MEM32(wh + 16) |= WHDR_PREPARED; RET(MMSYSERR_NOERROR, 3); }
static void m_waveOutUnprepareHeader(void) {
    uint32_t wh = A32(1);
    if (wh && (MEM32(wh + 16) & WHDR_INQUEUE)) RET(WAVERR_STILLPLAYING, 3);
    if (wh) MEM32(wh + 16) &= ~WHDR_PREPARED;
    RET(MMSYSERR_NOERROR, 3);
}
/* waveOutReset: what is playing stops, and every header comes back at once. */
static void m_waveOutReset(void) {
    wout_t *w = WOUT(A32(0));
    if (!w) RET(MMSYSERR_INVALHANDLE, 1);
    if (w->stream >= 0) {                                /* a stream is emptied by opening it again */
        hle_audio_stream_close(w->stream);
        w->stream = hle_audio_stream_open((int)w->rate, (int)w->channels);
        wout_gain(w);
    }
    w->clock_frames = 0;
    wout_retire(w, 1);
    RET(MMSYSERR_NOERROR, 1);
}
static void m_waveOutClose(void) {
    wout_t *w = WOUT(A32(0));
    if (!w) RET(MMSYSERR_INVALHANDLE, 1);
    if (w->n) RET(WAVERR_STILLPLAYING, 1);               /* as Windows: waveOutReset first */
    w->closing = 1;
    hle_block_begin();                                   /* its thread may be waiting for the machine */
    pthread_join(w->thread, NULL);
    hle_block_end();
    if (w->stream >= 0) hle_audio_stream_close(w->stream);
    wout_notify(w, WOM_CLOSE, 0);
    w->used = 0;
    RET(MMSYSERR_NOERROR, 1);
}
/* waveOutGetPosition(hwo, &MMTIME, size): how much has been played, in the
 * unit asked for (TIME_MS 1, TIME_SAMPLES 2, TIME_BYTES 4; else bytes). */
static void m_waveOutGetPosition(void) {
    wout_t *w = WOUT(A32(0));
    uint32_t mt = A32(1);
    if (!w) RET(MMSYSERR_INVALHANDLE, 3);
    if (!mt || A32(2) < 8) RET(MMSYSERR_INVALPARAM, 3);
    uint64_t q = wout_queued(w), at = w->played + (w->pending > q ? w->pending - q : 0);
    switch (MEM32(mt)) {
    case 1: MEM32(mt + 4) = (uint32_t)(at * 1000u / w->rate); break;
    case 2: MEM32(mt + 4) = (uint32_t)at; break;
    default: MEM32(mt) = 4, MEM32(mt + 4) = (uint32_t)(at * w->block); break;
    }
    RET(MMSYSERR_NOERROR, 3);
}
static void m_waveOutGetNumDevs(void)  { RET(1, 0); }
/* waveOutGetDevCapsA(id, &WAVEOUTCAPSA, size): the one device, or the wave
 * mapper: every PCM format, stereo, a volume for each side. */
static void m_waveOutGetDevCapsA(void) {
    uint32_t id = A32(0), size = A32(2);
    uint8_t caps[52];
    if (id != 0 && id != 0xFFFFFFFFu && !WOUT(id)) RET(MMSYSERR_BADDEVICEID, 3);
    if (!A32(1)) RET(MMSYSERR_INVALPARAM, 3);
    memset(caps, 0, sizeof caps);
    caps[0] = 1;                                         /* wMid: MM_MICROSOFT */
    caps[5] = 4;                                         /* vDriverVersion 4.0 */
    strcpy((char *)caps + 8, "win32hle wave out");       /* szPname[32] */
    caps[40] = 0xFF, caps[41] = 0x0F;                    /* dwFormats: 11, 22 and 44 kHz, 8 and 16 bit, mono and stereo */
    caps[44] = 2;                                        /* wChannels */
    caps[48] = 0x0C;                                     /* dwSupport: WAVECAPS_VOLUME | WAVECAPS_LRVOLUME */
    memcpy(APTR(1), caps, size < sizeof caps ? size : sizeof caps);
    RET(MMSYSERR_NOERROR, 3);
}

/* The volume: a device's own while it is open (the stream's gain, the two
 * sides' mean), else the next one's. The id behind a handle: the one device. */
static void m_waveOutSetVolume(void) {
    wout_t *w = WOUT(A32(0));
    if (w) w->volume = A32(1), wout_gain(w); else g_wave_volume = A32(1);
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetVolume(void) {
    wout_t *w = WOUT(A32(0));
    if (A32(1)) MEM32(A32(1)) = w ? w->volume : g_wave_volume;
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetID(void)      { if (A32(1)) MEM32(A32(1)) = 0; RET(MMSYSERR_NOERROR, 2); }

/* --- no mixer, no recording device ---
 * What Windows answers on a PC without either: no devices, an open of device
 * 0 refused as a bad id, and anything given a handle told it is not one. A
 * program that sets its card's levels through the mixer, or enumerates
 * inputs for a record page, carries on without them. */
static void m_none0(void)       { RET(0, 0); }                        /* mixerGetNumDevs, waveInGetNumDevs */
static void m_mixerOpen(void)   { if (A32(0)) MEM32(A32(0)) = 0; RET(MMSYSERR_BADDEVICEID, 5); }
static void m_waveInOpen(void)  { if (A32(0)) MEM32(A32(0)) = 0; RET(MMSYSERR_BADDEVICEID, 6); }
static void m_badhandle1(void)  { RET(MMSYSERR_INVALHANDLE, 1); }     /* (h) */
static void m_badhandle3(void)  { RET(MMSYSERR_INVALHANDLE, 3); }     /* (h, struct, size or flags) */

/* --- MCI CDDA audio (runtime/cdda BIN/CUE -> hle_audio_stream_*) --- */
#define MCI_CD_DEV_ID               0x4344u
#define MCI_ALL_DEVICE_ID_32        0xFFFFFFFFu
#define MCI_ALL_DEVICE_ID_16        0x0000FFFFu

#define MCI_OPEN                    0x0803u
#define MCI_CLOSE                   0x0804u
#define MCI_PLAY                    0x0806u
#define MCI_SEEK                    0x0807u
#define MCI_STOP                    0x0808u
#define MCI_PAUSE                   0x0809u
#define MCI_SET                     0x080Du
#define MCI_STATUS                  0x0814u
#define MCI_RESUME                  0x0855u

#define MCI_NOTIFY                  0x00000001u
#define MCI_WAIT                    0x00000002u
#define MCI_FROM                    0x00000004u
#define MCI_TO                      0x00000008u
#define MCI_TRACK                   0x00000010u
#define MCI_OPEN_SHAREABLE          0x00000100u
#define MCI_OPEN_TYPE_ID            0x00001000u
#define MCI_OPEN_TYPE               0x00002000u
#define MCI_STATUS_ITEM             0x00000100u
#define MCI_STATUS_START            0x00000200u
#define MCI_SET_TIME_FORMAT         0x00000400u

#define MCI_DEVTYPE_CD_AUDIO        516u

#define MCI_FORMAT_MILLISECONDS     0u
#define MCI_FORMAT_MSF              2u
#define MCI_FORMAT_TMSF             10u

#define MCI_STATUS_LENGTH           1u
#define MCI_STATUS_POSITION         2u
#define MCI_STATUS_NUMBER_OF_TRACKS 3u
#define MCI_STATUS_MODE             4u
#define MCI_STATUS_MEDIA_PRESENT    5u
#define MCI_STATUS_TIME_FORMAT      6u
#define MCI_STATUS_READY            7u
#define MCI_STATUS_CURRENT_TRACK    8u
#define MCI_CDA_STATUS_TYPE_TRACK   0x4001u

#define MCI_MODE_STOP               525u
#define MCI_MODE_PLAY               526u
#define MCI_MODE_PAUSE              529u
#define MCI_CDA_TRACK_AUDIO         0x400Bu
#define MCI_CDA_TRACK_OTHER         0x400Cu

#define MCIERR_INVALID_DEVICE_ID    257u
#define MCIERR_UNSUPPORTED_FUNCTION 274u
#define MCIERR_OUTOFRANGE           282u
#define MCIERR_HARDWARE             262u                 /* MCIERR_BASE + 6 */

#define MM_MCINOTIFY                0x03B9u
#define MCI_NOTIFY_SUCCESSFUL       1u
#define MCI_NOTIFY_SUPERSEDED       2u
#define MCI_NOTIFY_ABORTED          4u

#define MCI_TMSF_TRACK(x)           ((x) & 0xFFu)
#define MCI_TMSF_MINUTE(x)          (((x) >> 8) & 0xFFu)
#define MCI_TMSF_SECOND(x)          (((x) >> 16) & 0xFFu)
#define MCI_TMSF_FRAME(x)           (((x) >> 24) & 0xFFu)
#define MCI_MAKE_TMSF(t, m, s, f)   (((uint32_t)(t) & 0xFFu) | (((uint32_t)(m) & 0xFFu) << 8) \
                                   | (((uint32_t)(s) & 0xFFu) << 16) | (((uint32_t)(f) & 0xFFu) << 24))
#define MCI_MSF_MINUTE(x)           ((x) & 0xFFu)
#define MCI_MSF_SECOND(x)           (((x) >> 8) & 0xFFu)
#define MCI_MSF_FRAME(x)            (((x) >> 16) & 0xFFu)
#define MCI_MAKE_MSF(m, s, f)       (((uint32_t)(m) & 0xFFu) | (((uint32_t)(s) & 0xFFu) << 8) \
                                   | (((uint32_t)(f) & 0xFFu) << 16))

#define CDDA_RATE                   44100
#define CDDA_CHUNK_FRAMES           1024
#define CDDA_TARGET_QUEUE           8192

static pthread_mutex_t g_cdda_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_cdda_loaded;
static int             g_mci_open;
static int             g_mci_paused;
static int             g_cdda_stream = -1;
static float           g_cdda_gain = 1.0f;
static uint32_t        g_mci_fmt = MCI_FORMAT_MSF;
static uint32_t        g_mci_notify;
static uint32_t        g_cdda_clock_ms;
static volatile int    g_cdda_thread_run;
static int             g_cdda_thread_up;
static pthread_t       g_cdda_thread;

static void cdda_close_stream_locked(void) {
    if (g_cdda_stream >= 0) {
        hle_audio_stream_close(g_cdda_stream);
        g_cdda_stream = -1;
    }
}

static void cdda_ensure_stream_locked(void) {
    if (g_cdda_stream < 0) {
        g_cdda_stream = hle_audio_stream_open(CDDA_RATE, 2);
        hle_audio_stream_gain(g_cdda_stream, g_cdda_gain);
    }
}
void hle_cdda_gain(float gain) {
    pthread_mutex_lock(&g_cdda_mu);
    g_cdda_gain = gain;
    hle_audio_stream_gain(g_cdda_stream, gain);
    pthread_mutex_unlock(&g_cdda_mu);
}

static void *cdda_pump_thread(void *arg) {
    (void)arg;
    while (g_cdda_thread_run) {
        usleep(12000);
        if (!g_cdda_thread_run) break;
        hle_cdda_tick();
    }
    return NULL;
}

static void cdda_start_thread(void) {
    if (g_cdda_thread_up) return;
    g_cdda_thread_run = 1;
    if (pthread_create(&g_cdda_thread, NULL, cdda_pump_thread, NULL) == 0) {
        g_cdda_thread_up = 1;
    } else {
        g_cdda_thread_run = 0;
    }
}

static void cdda_stop_thread(void) {
    if (!g_cdda_thread_up) return;
    g_cdda_thread_run = 0;
    hle_block_begin();
    pthread_join(g_cdda_thread, NULL);
    hle_block_end();
    g_cdda_thread_up = 0;
}

static void cdda_post_notify(uint32_t hwnd, uint32_t flag) {
    if (!hwnd) return;
    mach_enter();
    hle_post_message(hwnd, MM_MCINOTIFY, flag, MCI_CD_DEV_ID);
    mach_leave();
}

int hle_cdda_open(const char *cue_path) {
    if (!cue_path || !cue_path[0]) return 0;
    cdda_stop_thread();
    pthread_mutex_lock(&g_cdda_mu);
    cdda_close_stream_locked();
    g_mci_open = 0;
    g_mci_paused = 0;
    g_mci_fmt = MCI_FORMAT_MSF;
    g_mci_notify = 0;
    g_cdda_loaded = cdda_open(cue_path) ? 1 : 0;
    int ok = g_cdda_loaded;
    pthread_mutex_unlock(&g_cdda_mu);
    return ok;
}

int hle_cdda_find(const char *dir) {
    if (!dir || !dir[0]) return 0;
    cdda_stop_thread();
    pthread_mutex_lock(&g_cdda_mu);
    cdda_close_stream_locked();
    g_mci_open = 0;
    g_mci_paused = 0;
    g_mci_fmt = MCI_FORMAT_MSF;
    g_mci_notify = 0;
    g_cdda_loaded = cdda_find(dir) ? 1 : 0;
    int ok = g_cdda_loaded;
    pthread_mutex_unlock(&g_cdda_mu);
    return ok;
}

void hle_cdda_close(void) {
    cdda_stop_thread();
    pthread_mutex_lock(&g_cdda_mu);
    cdda_stop();
    cdda_stop();
    cdda_close_stream_locked();
    g_cdda_loaded = 0;
    g_mci_open = 0;
    g_mci_paused = 0;
    g_mci_notify = 0;
    pthread_mutex_unlock(&g_cdda_mu);
}

void hle_cdda_tick(void) {
    uint32_t done_hwnd = 0;

    pthread_mutex_lock(&g_cdda_mu);
    if (g_cdda_loaded && g_mci_open && cdda_playing()) {
        int was = 1;
        if (g_cdda_stream >= 0) {
            int q = hle_audio_stream_queued(g_cdda_stream);
            while (cdda_playing() && q < CDDA_TARGET_QUEUE) {
                int16_t pcm[CDDA_CHUNK_FRAMES * 2];
                memset(pcm, 0, sizeof pcm);
                cdda_mix(pcm, CDDA_CHUNK_FRAMES, CDDA_RATE);
                hle_audio_stream_push(g_cdda_stream, pcm, CDDA_CHUNK_FRAMES);
                q += CDDA_CHUNK_FRAMES;
            }
        } else {
            /* No host audio stream: pace against monotonic clock so position & notify advance */
            uint32_t now = hle_ticks_ms();
            uint32_t dt = now - g_cdda_clock_ms;
            if (dt > 500u) dt = 500u;
            g_cdda_clock_ms = now;
            int need = (int)((uint64_t)dt * CDDA_RATE / 1000u);
            if (need < CDDA_CHUNK_FRAMES && hle_audio_stream_tap) need = CDDA_CHUNK_FRAMES;
            while (cdda_playing() && need > 0) {
                int n = need > CDDA_CHUNK_FRAMES ? CDDA_CHUNK_FRAMES : need;
                int16_t pcm[CDDA_CHUNK_FRAMES * 2];
                memset(pcm, 0, (size_t)n * 4u);
                cdda_mix(pcm, n, CDDA_RATE);
                if (hle_audio_stream_tap) hle_audio_stream_tap(-1, CDDA_RATE, 2, pcm, n);
                need -= n;
            }
        }
        if (was && !cdda_playing()) {
            done_hwnd = g_mci_notify;
            g_mci_notify = 0;
            g_mci_paused = 0;
        }
    }
    pthread_mutex_unlock(&g_cdda_mu);

    if (done_hwnd) cdda_post_notify(done_hwnd, MCI_NOTIFY_SUCCESSFUL);
}

static uint32_t mci_to_lba(uint32_t v) {
    switch (g_mci_fmt) {
    case MCI_FORMAT_TMSF: {
        int t = (int)MCI_TMSF_TRACK(v);
        int n = cdda_tracks();
        if (t < 1) t = 1;
        if (t > n) return cdda_track_start(n + 1);
        return cdda_track_start(t)
             + (MCI_TMSF_MINUTE(v) * 60u + MCI_TMSF_SECOND(v)) * 75u
             + MCI_TMSF_FRAME(v);
    }
    case MCI_FORMAT_MSF: {
        uint32_t f = (MCI_MSF_MINUTE(v) * 60u + MCI_MSF_SECOND(v)) * 75u + MCI_MSF_FRAME(v);
        return f > 150u ? f - 150u : 0u;
    }
    default: /* MCI_FORMAT_MILLISECONDS */
        return (uint32_t)((uint64_t)v * 75u / 1000u);
    }
}

static uint32_t mci_len_of(uint32_t sectors) {
    if (g_mci_fmt == MCI_FORMAT_MILLISECONDS) return (uint32_t)((uint64_t)sectors * 1000u / 75u);
    return MCI_MAKE_MSF(sectors / 4500u, (sectors / 75u) % 60u, sectors % 75u);
}

static uint32_t mci_pos_of(uint32_t lba) {
    if (g_mci_fmt == MCI_FORMAT_TMSF) {
        int t = cdda_track_of(lba);
        uint32_t start = cdda_track_start(t);
        uint32_t r = lba >= start ? lba - start : 0u;
        return MCI_MAKE_TMSF((uint32_t)t, r / 4500u, (r / 75u) % 60u, r % 75u);
    }
    if (g_mci_fmt == MCI_FORMAT_MSF) {
        uint32_t s = lba + 150u;
        return MCI_MAKE_MSF(s / 4500u, (s / 75u) % 60u, s % 75u);
    }
    return (uint32_t)((uint64_t)lba * 1000u / 75u);
}

static uint32_t mci_do_status_locked(uint32_t flags, uint32_t parm_va) {
    if (!parm_va) return MCIERR_UNSUPPORTED_FUNCTION;
    int n = cdda_tracks();
    uint32_t end = cdda_track_start(n + 1);
    uint32_t item = MEM32(parm_va + 0x08);
    uint32_t trk  = MEM32(parm_va + 0x0C);
    uint32_t ret  = 0;

    switch (item) {
    case MCI_STATUS_NUMBER_OF_TRACKS:
        ret = (uint32_t)n;
        break;
    case MCI_STATUS_MODE:
        ret = cdda_playing() ? MCI_MODE_PLAY : (g_mci_paused ? MCI_MODE_PAUSE : MCI_MODE_STOP);
        break;
    case MCI_STATUS_MEDIA_PRESENT:
    case MCI_STATUS_READY:
        ret = 1u;
        break;
    case MCI_STATUS_TIME_FORMAT:
        ret = g_mci_fmt;
        break;
    case MCI_STATUS_CURRENT_TRACK:
        ret = (uint32_t)cdda_track_of(cdda_pos());
        break;
    case MCI_STATUS_LENGTH:
        if (flags & MCI_TRACK) {
            if (trk < 1u || (int)trk > n) return MCIERR_OUTOFRANGE;
            ret = mci_len_of(cdda_track_start((int)trk + 1) - cdda_track_start((int)trk));
        } else {
            ret = mci_len_of(end);
        }
        break;
    case MCI_STATUS_POSITION:
        if (flags & MCI_TRACK) {
            if (trk < 1u || (int)trk > n) return MCIERR_OUTOFRANGE;
            ret = mci_pos_of(cdda_track_start((int)trk));
        } else if (flags & MCI_STATUS_START) {
            ret = mci_pos_of(cdda_track_start(1));
        } else {
            ret = mci_pos_of(cdda_pos());
        }
        break;
    case MCI_CDA_STATUS_TYPE_TRACK:
        if (trk < 1u || (int)trk > n) return MCIERR_OUTOFRANGE;
        ret = cdda_track_audio((int)trk) ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
        break;
    default:
        return MCIERR_UNSUPPORTED_FUNCTION;
    }
    MEM32(parm_va + 0x04) = ret;
    return 0u;
}

static void m_mciSendStringA(void) {             /* (cmd, ret, nret, cb) */
    RET(MMSYSERR_ERROR, 4);
}

static void m_mciSendCommandA(void) {            /* (device, message, flags, params) */
    uint32_t dev   = A32(0);
    uint32_t msg   = A32(1);
    uint32_t flags = A32(2);
    uint32_t parm  = A32(3);

    if (msg == MCI_OPEN) {
        if (!g_cdda_loaded) RET(MCIERR_HARDWARE, 4);
        if (!parm) RET(MCIERR_UNSUPPORTED_FUNCTION, 4);
        uint32_t devtype = MEM32(parm + 0x08);
        int is_cd = 0;
        if (flags & MCI_OPEN_TYPE) {
            if (flags & MCI_OPEN_TYPE_ID) {
                is_cd = ((devtype & 0xFFFFu) == MCI_DEVTYPE_CD_AUDIO);
            } else if (devtype) {
                const char *s = (const char *)hle_ptr(devtype);
                is_cd = (s && strcasecmp(s, "cdaudio") == 0);
            }
        }
        if (!is_cd) RET(MCIERR_UNSUPPORTED_FUNCTION, 4);

        pthread_mutex_lock(&g_cdda_mu);
        g_mci_open = 1;
        g_mci_paused = 0;
        g_mci_fmt = MCI_FORMAT_MSF;
        g_mci_notify = 0;
        g_cdda_clock_ms = hle_ticks_ms();
        cdda_ensure_stream_locked();
        pthread_mutex_unlock(&g_cdda_mu);
        cdda_start_thread();

        MEM32(parm + 0x04) = MCI_CD_DEV_ID;
        if (flags & MCI_NOTIFY) {
            uint32_t cb = MEM32(parm + 0x00);
            if (cb) hle_post_message(cb, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, MCI_CD_DEV_ID);
        }
        RET(0u, 4);
    }

    if (!g_cdda_loaded || !g_mci_open) RET(MCIERR_INVALID_DEVICE_ID, 4);
    if (dev != MCI_CD_DEV_ID && dev != MCI_ALL_DEVICE_ID_32 && dev != MCI_ALL_DEVICE_ID_16)
        RET(MCIERR_INVALID_DEVICE_ID, 4);

    uint32_t err = 0;
    uint32_t post_hwnd = 0, post_flag = 0;
    int defer_notify = 0;
    int do_close = 0;

    pthread_mutex_lock(&g_cdda_mu);
    switch (msg) {
    case MCI_CLOSE:
        cdda_stop();
        cdda_stop();
        cdda_close_stream_locked();
        post_hwnd = g_mci_notify;
        post_flag = MCI_NOTIFY_ABORTED;
        g_mci_notify = 0;
        g_mci_paused = 0;
        g_mci_open = 0;
        do_close = 1;
        break;
    case MCI_SET:
        if ((flags & MCI_SET_TIME_FORMAT) && parm) {
            uint32_t tf = MEM32(parm + 0x04);
            if (tf == MCI_FORMAT_TMSF || tf == MCI_FORMAT_MSF || tf == MCI_FORMAT_MILLISECONDS)
                g_mci_fmt = tf;
            else
                err = MCIERR_UNSUPPORTED_FUNCTION;
        }
        break;
    case MCI_STATUS:
        err = mci_do_status_locked(flags, parm);
        break;
    case MCI_PLAY: {
        uint32_t from = ((flags & MCI_FROM) && parm) ? mci_to_lba(MEM32(parm + 0x04)) : cdda_pos();
        uint32_t to   = ((flags & MCI_TO)   && parm) ? mci_to_lba(MEM32(parm + 0x08)) : cdda_track_start(cdda_tracks() + 1);
        if (to <= from) {
            err = MCIERR_OUTOFRANGE;
            break;
        }
        post_hwnd = g_mci_notify;
        post_flag = MCI_NOTIFY_SUPERSEDED;
        g_mci_notify = ((flags & MCI_NOTIFY) && parm) ? MEM32(parm + 0x00) : 0u;
        defer_notify = 1;
        cdda_close_stream_locked();
        cdda_ensure_stream_locked();
        g_cdda_clock_ms = hle_ticks_ms();
        g_mci_paused = 0;
        cdda_play(from, to - from);
        break;
    }
    case MCI_STOP:
        cdda_stop();
        cdda_stop();
        cdda_close_stream_locked();
        post_hwnd = g_mci_notify;
        post_flag = MCI_NOTIFY_ABORTED;
        g_mci_notify = 0;
        g_mci_paused = 0;
        break;
    case MCI_PAUSE:
        if (cdda_playing()) {
            cdda_stop();
            cdda_close_stream_locked();
            g_mci_paused = 1;
        }
        break;
    case MCI_RESUME:
        if (g_mci_paused) {
            cdda_ensure_stream_locked();
            g_cdda_clock_ms = hle_ticks_ms();
            cdda_resume();
            g_mci_paused = 0;
        }
        break;
    case MCI_SEEK:
        if (parm) {
            uint32_t to = (flags & MCI_TO) ? mci_to_lba(MEM32(parm + 0x04)) : cdda_track_start(1);
            cdda_stop(); cdda_stop();
            cdda_play(to, 0);
            g_mci_paused = 0;
        }
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&g_cdda_mu);

    if (do_close) cdda_stop_thread();
    if (post_hwnd) hle_post_message(post_hwnd, MM_MCINOTIFY, post_flag, MCI_CD_DEV_ID);
    if (!err && !defer_notify && (flags & MCI_NOTIFY) && parm) {
        uint32_t cb = MEM32(parm + 0x00);
        if (cb) hle_post_message(cb, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, MCI_CD_DEV_ID);
    }
    RET(err, 4);
}

static void m_mciGetErrorStringA(void) {         /* (err, buf, len) */
    uint32_t err = A32(0), buf_va = A32(1), len = A32(2);
    if (!buf_va || len == 0) RET(0, 3);
    const char *msg = NULL;
    switch (err) {
    case 0u:                         msg = "No error"; break;
    case MCIERR_INVALID_DEVICE_ID:   msg = "Invalid MCI device ID"; break;
    case MCIERR_UNSUPPORTED_FUNCTION:msg = "Unsupported MCI function"; break;
    case MCIERR_OUTOFRANGE:          msg = "MCI parameter out of range"; break;
    case MCIERR_HARDWARE:            msg = "No CD audio media"; break;
    default:                         RET(0, 3);
    }
    snprintf((char *)hle_ptr(buf_va), len, "%s", msg);
    RET(1, 3);
}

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
    { "waveOutGetPosition",     m_waveOutGetPosition },
    { "mixerGetNumDevs",        m_none0 },
    { "mixerOpen",              m_mixerOpen },
    { "mixerClose",             m_badhandle1 },
    { "mixerGetLineInfoA",      m_badhandle3 },
    { "mixerGetLineControlsA",  m_badhandle3 },
    { "mixerGetControlDetailsA", m_badhandle3 },
    { "mixerSetControlDetails", m_badhandle3 },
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
    { "mciSendStringA",         m_mciSendStringA },
    { "mciSendCommandA",        m_mciSendCommandA },
    { "mciGetErrorStringA",     m_mciGetErrorStringA },
    { 0, 0 }
};
