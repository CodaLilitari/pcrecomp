/*
 * dsound_selftest.c - DirectSound 3D's gains, through the shims as a guest
 * calls them:
 *
 *   - inverse distance past the minimum distance, held at the maximum,
 *     scaled by the listener's roll-off factor;
 *   - a sound on the listener's right is louder on the right (DirectSound is
 *     left-handed), and the listener's position counts in normal mode, not
 *     in head-relative mode; DS3DMODE_DISABLE plays the buffer as 2D;
 *   - SetPan does not move a 3D sound, and still pans a 2D one;
 *   - the listener survives the guest releasing it to zero;
 *   - a 3D interface keeps its buffer (and the buffer's slot) alive after the
 *     guest releases the buffer.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "win32hle.h"
#include "host.h"

static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL %s\n", what); fails++; } }
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
#define A(p) hle_va(p)

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

#define DSBCAPS_PRIMARYBUFFER 0x01u
#define DSBCAPS_CTRL3D        0x10u
#define IID_3DBUFFER   0x279AFA86u                       /* first words of the IIDs */
#define IID_3DLISTENER 0x279AFA84u

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static int near(float a, float b) { return fabsf(a - b) < 1e-3f; }

static uint32_t buffer(uint32_t ds, uint32_t flags) {
    uint16_t *wfx = (uint16_t *)hle_alloc(18);           /* WAVEFORMATEX: PCM, mono, 22050 Hz, 16 bits */
    memset(wfx, 0, 18);
    wfx[0] = 1, wfx[1] = 1, wfx[6] = 2, wfx[7] = 16;
    uint32_t rate = 22050, avg = 44100;
    memcpy(wfx + 2, &rate, 4), memcpy(wfx + 4, &avg, 4);
    uint32_t *desc = (uint32_t *)hle_alloc(20), *out = (uint32_t *)hle_alloc(4);
    desc[0] = 20, desc[1] = flags, desc[2] = flags & DSBCAPS_PRIMARYBUFFER ? 0 : 4096, desc[3] = 0;
    desc[4] = flags & DSBCAPS_PRIMARYBUFFER ? 0 : A(wfx);
    uint32_t a[4] = { ds, A(desc), A(out), 0 };
    ok("CreateSoundBuffer", call("IDirectSound::CreateSoundBuffer", 4, a) == 0 && *out);
    return *out;
}
static uint32_t query(uint32_t obj, uint32_t iid_d1) {
    uint32_t *iid = (uint32_t *)hle_alloc(16), *out = (uint32_t *)hle_alloc(4);
    memset(iid, 0, 16);
    iid[0] = iid_d1;
    uint32_t a[3] = { obj, A(iid), A(out) };
    ok("QueryInterface", call("IDirectSoundBuffer::QueryInterface", 3, a) == 0 && *out);
    return *out;
}
static void pos3d(const char *method, uint32_t obj, float x, float y, float z) {
    uint32_t a[5] = { obj, f2u(x), f2u(y), f2u(z), 0 };
    call(method, 5, a);
}
static void set1(const char *method, uint32_t obj, uint32_t v) { uint32_t a[3] = { obj, v, 0 }; call(method, 3, a); }
static uint32_t release(const char *method, uint32_t obj) { return call(method, 1, &obj); }
static void gains(uint32_t obj, float *l, float *r) { *l = *r = -1.0f; ok("gains", hle_dsound_buffer_gains(obj, l, r)); }

int main(void) {
    recomp_host_init();
    uint32_t *out = (uint32_t *)hle_alloc(4);
    uint32_t a0[3] = { 0, A(out), 0 };
    ok("DirectSoundCreate", call("DirectSoundCreate", 3, a0) == 0 && *out);
    uint32_t ds = *out;
    uint32_t prim = buffer(ds, DSBCAPS_PRIMARYBUFFER);
    uint32_t lis = query(prim, IID_3DLISTENER);
    uint32_t b = buffer(ds, DSBCAPS_CTRL3D), t = query(b, IID_3DBUFFER);
    float l, r;

    /* distance: the listener at the origin facing +z, minimum distance 1 */
    pos3d("IDirectSound3DBuffer::SetPosition", t, 0, 0, 1);
    gains(t, &l, &r);
    ok("at the minimum distance: full volume, centred", near(l, 1) && near(r, 1));
    pos3d("IDirectSound3DBuffer::SetPosition", t, 0, 0, 2);
    gains(t, &l, &r);
    ok("twice the minimum distance: half", near(l, 0.5f) && near(r, 0.5f));
    set1("IDirectSound3DBuffer::SetMaxDistance", t, f2u(10));
    pos3d("IDirectSound3DBuffer::SetPosition", t, 0, 0, 100);
    gains(t, &l, &r);
    ok("past the maximum distance: held there", near(l, 0.1f) && near(r, 0.1f));
    set1("IDirectSound3DListener::SetRolloffFactor", lis, f2u(0));
    gains(t, &l, &r);
    ok("roll-off 0: no attenuation", near(l, 1) && near(r, 1));
    set1("IDirectSound3DListener::SetRolloffFactor", lis, f2u(1));
    set1("IDirectSound3DBuffer::SetMaxDistance", t, f2u(1e9f));

    /* sides */
    pos3d("IDirectSound3DBuffer::SetPosition", t, 3, 0, 0);
    gains(t, &l, &r);
    ok("on the right: louder right", near(r, 1.0f / 3) && l < r * 0.5f);
    pos3d("IDirectSound3DBuffer::SetPosition", t, -3, 0, 0);
    gains(t, &l, &r);
    ok("on the left: louder left", near(l, 1.0f / 3) && r < l * 0.5f);
    uint32_t pan[2] = { b, 10000 };
    call("IDirectSoundBuffer::SetPan", 2, pan);
    float l2, r2;
    gains(t, &l2, &r2);
    ok("SetPan leaves a 3D sound where it is", near(l, l2) && near(r, r2));
    pan[1] = 0;
    call("IDirectSoundBuffer::SetPan", 2, pan);

    /* the listener's position: normal mode counts it, head-relative does not */
    pos3d("IDirectSound3DListener::SetPosition", lis, 5, 0, 0);
    pos3d("IDirectSound3DBuffer::SetPosition", t, 5, 0, 2);
    gains(t, &l, &r);
    ok("normal mode: relative to the listener", near(l, 0.5f) && near(r, 0.5f));
    set1("IDirectSound3DBuffer::SetMode", t, 1);
    gains(t, &l, &r);
    ok("head-relative: relative to the head", r < 0.5f && l < r);
    set1("IDirectSound3DBuffer::SetMode", t, 2);
    gains(t, &l, &r);
    ok("DS3DMODE_DISABLE: 2D", near(l, 1) && near(r, 1));
    set1("IDirectSound3DBuffer::SetMode", t, 0);
    pos3d("IDirectSound3DListener::SetPosition", lis, 0, 0, 0);

    /* a 2D buffer still pans */
    uint32_t flat = buffer(ds, 0);
    uint32_t pan2[2] = { flat, (uint32_t)-2000 };
    call("IDirectSoundBuffer::SetPan", 2, pan2);
    gains(flat, &l, &r);
    ok("SetPan pans a 2D buffer", near(l, 1) && near(r, 0.1f));

    /* the listener, released to zero (and once more), is still there */
    ok("listener Release to zero", release("IDirectSound3DListener::Release", lis) == 0);
    release("IDirectSound3DListener::Release", lis);
    ok("the same listener again", query(prim, IID_3DLISTENER) == lis);
    pos3d("IDirectSound3DListener::SetPosition", lis, 0, 0, 0);

    /* the buffer released while its 3D interface lives: it stays, with its slot */
    ok("buffer Release: the 3D interface holds it", release("IDirectSoundBuffer::Release", b) == 1);
    uint32_t c = buffer(ds, DSBCAPS_CTRL3D), tc = query(c, IID_3DBUFFER);
    pos3d("IDirectSound3DBuffer::SetPosition", tc, 0, 0, 1);
    pos3d("IDirectSound3DBuffer::SetPosition", t, 0, 0, 4);
    gains(t, &l, &r);
    ok("the 3D interface still moves its own buffer", near(l, 0.25f) && near(r, 0.25f));
    gains(tc, &l, &r);
    ok("...and not the next one", near(l, 1) && near(r, 1));
    ok("3D interface Release frees both", release("IDirectSound3DBuffer::Release", t) == 0);

    /* ---- 2D PCM playback, formats, volume, frequency, Lock/GetCurrentPosition, wave gain ---- */
    /* 16-bit stereo 22050 Hz looping buffer */
    {
        uint16_t *wfx = (uint16_t *)hle_alloc(18);
        wfx[0] = 1; wfx[1] = 2; wfx[6] = 4; wfx[7] = 16;
        uint32_t rate = 22050, avg = 22050 * 4;
        memcpy(wfx + 2, &rate, 4); memcpy(wfx + 4, &avg, 4);
        uint32_t *desc = (uint32_t *)hle_alloc(20), *bout = (uint32_t *)hle_alloc(4);
        desc[0] = 20; desc[1] = 0xE0u; desc[2] = 44100; desc[3] = 0; desc[4] = A(wfx);
        uint32_t ac[4] = { ds, A(desc), A(bout), 0 };
        ok("CreateSoundBuffer 16b stereo", call("IDirectSound::CreateSoundBuffer", 4, ac) == 0 && *bout);
        uint32_t sbuf = *bout;

        /* SetVolume dB attenuation (-600 hundredths of dB ~= 0.501) */
        uint32_t sv[2] = { sbuf, (uint32_t)-600 };
        call("IDirectSoundBuffer::SetVolume", 2, sv);
        gains(sbuf, &l, &r);
        ok("SetVolume -600 cB ~= 0.5", fabsf(l - 0.5012f) < 0.01f && near(l, r));
        sv[1] = 0;
        call("IDirectSoundBuffer::SetVolume", 2, sv);
        gains(sbuf, &l, &r);
        ok("SetVolume 0 restores unity", near(l, 1.0f) && near(r, 1.0f));

        /* SetFrequency + DSBFREQUENCY_ORIGINAL (0) restore */
        uint32_t *fq = (uint32_t *)hle_alloc(4);
        uint32_t sf[2] = { sbuf, 44100 };
        call("IDirectSoundBuffer::SetFrequency", 2, sf);
        uint32_t gf[2] = { sbuf, A(fq) };
        call("IDirectSoundBuffer::GetFrequency", 2, gf);
        ok("SetFrequency 44100", *fq == 44100);
        sf[1] = 0;
        call("IDirectSoundBuffer::SetFrequency", 2, sf);
        call("IDirectSoundBuffer::GetFrequency", 2, gf);
        ok("SetFrequency(0) restores original 22050", *fq == 22050);

        /* Lock(DSBLOCK_FROMWRITECURSOR) while stopped starts at offset 0 (matching GetCurrentPosition) */
        uint32_t *p1 = (uint32_t *)hle_alloc(4), *n1 = (uint32_t *)hle_alloc(4);
        uint32_t *p2 = (uint32_t *)hle_alloc(4), *n2 = (uint32_t *)hle_alloc(4);
        uint32_t lk[8] = { sbuf, 1234, 44100, A(p1), A(n1), A(p2), A(n2), 1u /* DSBLOCK_FROMWRITECURSOR */ };
        ok("Lock FROMWRITECURSOR stopped", call("IDirectSoundBuffer::Lock", 8, lk) == 0 && *n1 == 44100 && *n2 == 0);
        int16_t *pcm = (int16_t *)hle_ptr(*p1);
        for (uint32_t i = 0; i < 44100 / 4; i++) {
            int16_t v = (int16_t)(16000.0 * sin(2.0 * 3.14159265 * 440.0 * (double)i / 22050.0));
            pcm[2 * i] = v;
            pcm[2 * i + 1] = (int16_t)(-v);
        }
        uint32_t ul[5] = { sbuf, *p1, *n1, *p2, *n2 };
        ok("Unlock", call("IDirectSoundBuffer::Unlock", 5, ul) == 0);

        /* Play looping and verify cursor advances + mixer records real non-zero PCM energy */
        hle_dsound_get_stats(NULL, 1);
        hle_dsound_set_wave_gain(1.0f);
        uint32_t pl[4] = { sbuf, 0, 0, 1u /* DSBPLAY_LOOPING */ };
        ok("Play looping", call("IDirectSoundBuffer::Play", 4, pl) == 0);
        uint32_t *st = (uint32_t *)hle_alloc(4);
        uint32_t gs[2] = { sbuf, A(st) };
        call("IDirectSoundBuffer::GetStatus", 2, gs);
        ok("GetStatus playing|looping", *st == 5u);

        usleep(120000);
        uint32_t *pc = (uint32_t *)hle_alloc(4), *wc = (uint32_t *)hle_alloc(4);
        uint32_t gp[3] = { sbuf, A(pc), A(wc) };
        call("IDirectSoundBuffer::GetCurrentPosition", 3, gp);
        ok("looping play cursor advanced", *pc > 0);
        hle_dsound_stats_t dstats;
        hle_dsound_get_stats(&dstats, 0);
        ok("mixer mixed non-zero 16-bit PCM", dstats.buf_nonzero_frames > 0 && dstats.buf_peak > 0.2f);

        /* Wave bus gain = 0 mutes DirectSound buffers cleanly */
        hle_dsound_set_wave_gain(0.0f);
        usleep(60000);
        hle_dsound_get_stats(NULL, 1);
        usleep(80000);
        hle_dsound_get_stats(&dstats, 0);
        ok("wave_gain=0 mutes DirectSound buffers", dstats.buf_nonzero_frames == 0 && dstats.buf_peak == 0.0f);
        hle_dsound_set_wave_gain(1.0f);

        call("IDirectSoundBuffer::Stop", 1, &sbuf);
        call("IDirectSoundBuffer::GetStatus", 2, gs);
        ok("GetStatus stopped after Stop", *st == 0u);
        release("IDirectSoundBuffer::Release", sbuf);
    }

    /* 8-bit mono 11025 Hz one-shot buffer completes cleanly and resets playing flag */
    {
        uint16_t *wfx = (uint16_t *)hle_alloc(18);
        wfx[0] = 1; wfx[1] = 1; wfx[6] = 1; wfx[7] = 8;
        uint32_t rate = 11025, avg = 11025;
        memcpy(wfx + 2, &rate, 4); memcpy(wfx + 4, &avg, 4);
        uint32_t *desc = (uint32_t *)hle_alloc(20), *bout = (uint32_t *)hle_alloc(4);
        desc[0] = 20; desc[1] = 0xE0u; desc[2] = 600; desc[3] = 0; desc[4] = A(wfx); /* ~54 ms */
        uint32_t ac[4] = { ds, A(desc), A(bout), 0 };
        ok("CreateSoundBuffer 8b mono", call("IDirectSound::CreateSoundBuffer", 4, ac) == 0 && *bout);
        uint32_t b8 = *bout;

        uint32_t *p1 = (uint32_t *)hle_alloc(4), *n1 = (uint32_t *)hle_alloc(4);
        uint32_t *p2 = (uint32_t *)hle_alloc(4), *n2 = (uint32_t *)hle_alloc(4);
        uint32_t lk[8] = { b8, 0, 600, A(p1), A(n1), A(p2), A(n2), 2u /* ENTIREBUFFER */ };
        ok("Lock 8b", call("IDirectSoundBuffer::Lock", 8, lk) == 0 && *n1 == 600);
        uint8_t *pcm8 = (uint8_t *)hle_ptr(*p1);
        for (uint32_t i = 0; i < 600; i++)
            pcm8[i] = (uint8_t)(128 + (int)(80.0 * sin(2.0 * 3.14159265 * 880.0 * (double)i / 11025.0)));

        hle_dsound_get_stats(NULL, 1);
        uint32_t pl[4] = { b8, 0, 0, 0 }; /* one-shot */
        ok("Play 8b one-shot", call("IDirectSoundBuffer::Play", 4, pl) == 0);
        uint32_t *st = (uint32_t *)hle_alloc(4);
        uint32_t gs[2] = { b8, A(st) };
        for (int tries = 0; tries < 40; tries++) {
            usleep(15000);
            call("IDirectSoundBuffer::GetStatus", 2, gs);
            if (*st == 0) break;
        }
        ok("8b one-shot finished automatically", *st == 0u);
        hle_dsound_stats_t dstats;
        hle_dsound_get_stats(&dstats, 0);
        ok("mixer mixed non-zero 8-bit PCM", dstats.buf_nonzero_frames > 0 && dstats.buf_peak > 0.2f);
        release("IDirectSoundBuffer::Release", b8);
    }

    printf(fails ? "dsound_selftest: %d failed\n" : "dsound_selftest: ok\n", fails);
    return fails != 0;
}
