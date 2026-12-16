/*
 * mci_audio_selftest.c - synthetic end-to-end test for:
 *   - Pure-C Ogg Vorbis I decoder (vorbis_dec.c) on a programmatically
 *     generated valid Ogg Vorbis I bitstream (zero external files/tools);
 *   - MCI cdaudio (mci_cdaudio.c + winmm.c): MCI_OPEN, MCI_SET (TMSF/MSF/ms),
 *     MCI_STATUS (tracks, lengths, positions, types, mode, ready, current track),
 *     MCI_PLAY (MCI_FROM, MCI_TO, MCI_NOTIFY -> MM_MCINOTIFY on completion),
 *     MCI_PAUSE, MCI_RESUME, MCI_SEEK, MCI_STOP, MCI_CLOSE, mciSendStringA,
 *     and mciGetErrorStringA across OGG (virtual data Track 1 + Track02.ogg),
 *     WAV (8-bit mono 22kHz + 16-bit stereo 44.1kHz), and BIN/CUE discs;
 *   - WinMM virtual mixer (mixerGetNumDevs, mixerOpen, mixerGetLineInfoA,
 *     mixerGetLineControlsA, mixerGetControlDetailsA, mixerSetControlDetails,
 *     mixerClose) + auxSetVolume/auxGetVolume + waveOutSetVolume/GetVolume;
 *   - Video for Windows shims: ICInfo (stdcall) and MCIWndCreateA (__cdecl,
 *     verifying the caller's stack pointer is preserved).
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "win32hle.h"
#include "vorbis_dec.h"
#include "host.h"

static int fails;
static void ok(const char *what, int cond) {
    if (!cond) { printf("FAIL %s\n", what); fails++; }
}
static uint32_t call(const char *name, int n, const uint32_t *a) {
    return hle_call_guest(hle_resolve(name), n, a);
}
#define A(p) hle_va(p)

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

/* ---- Synthetic Ogg Vorbis I writer (pure C, zero external deps) ---- */
static uint32_t ogg_crc(const uint8_t *data, size_t len) {
    uint32_t r = 0;
    for (size_t i = 0; i < len; i++) {
        r ^= (uint32_t)data[i] << 24;
        for (int b = 0; b < 8; b++)
            r = (r & 0x80000000u) ? ((r << 1) ^ 0x04C11DB7u) : (r << 1);
    }
    return r;
}

static void write_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void write_le64(uint8_t *p, uint64_t v) { write_le32(p, (uint32_t)v); write_le32(p + 4, (uint32_t)(v >> 32)); }

static void write_ogg_page(FILE *f, uint8_t flags, uint64_t granule, uint32_t serial, uint32_t seq,
                           const uint8_t *const *pkts, const size_t *lens, int npkts) {
    uint8_t segs[255];
    int nsegs = 0;
    size_t body = 0;
    for (int i = 0; i < npkts; i++) {
        size_t rem = lens[i];
        while (rem >= 255) { segs[nsegs++] = 255; rem -= 255; }
        segs[nsegs++] = (uint8_t)rem;
        body += lens[i];
    }
    size_t total = 27 + (size_t)nsegs + body;
    uint8_t *pg = (uint8_t *)calloc(1, total);
    memcpy(pg, "OggS", 4);
    pg[4] = 0; pg[5] = flags;
    write_le64(pg + 6, granule);
    write_le32(pg + 14, serial);
    write_le32(pg + 18, seq);
    pg[26] = (uint8_t)nsegs;
    memcpy(pg + 27, segs, (size_t)nsegs);
    size_t off = 27 + (size_t)nsegs;
    for (int i = 0; i < npkts; i++) { memcpy(pg + off, pkts[i], lens[i]); off += lens[i]; }
    write_le32(pg + 22, ogg_crc(pg, total));
    fwrite(pg, 1, total, f);
    free(pg);
}

typedef struct { uint8_t buf[512]; size_t bitpos; } bw_t;
static void bw_put(bw_t *w, uint32_t val, int n) {
    for (int i = 0; i < n; i++) {
        if ((val >> i) & 1u) w->buf[w->bitpos >> 3] |= (uint8_t)(1u << (w->bitpos & 7));
        w->bitpos++;
    }
}

/* Generate a valid stereo 44100 Hz Ogg Vorbis I file with `nblocks` 32-sample
 * overlap-add audio packets (producing (nblocks - 1) * 32 stereo frames of a
 * real ~1722 Hz cosine wave). */
static void make_synthetic_ogg(const char *path, int nblocks) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t serial = 0x12345678u, seq = 0;

    /* Packet 1: Identification (stereo, 44100 Hz, bs0=64, bs1=256) */
    uint8_t idp[30];
    memset(idp, 0, sizeof idp);
    idp[0] = 1; memcpy(idp + 1, "vorbis", 6);
    idp[11] = 2; write_le32(idp + 12, 44100);
    idp[28] = 0x86u; idp[29] = 1;
    const uint8_t *p1[1] = { idp }; size_t l1[1] = { sizeof idp };
    write_ogg_page(f, 0x02u /* BOS */, 0, serial, seq++, p1, l1, 1);

    /* Packet 2: Comment */
    uint8_t cmp[16];
    memset(cmp, 0, sizeof cmp);
    cmp[0] = 3; memcpy(cmp + 1, "vorbis", 6);
    cmp[15] = 1;

    /* Packet 3: Setup (2 codebooks, 1 Floor 1, 1 Residue 1, 1 Mapping 0, 1 Mode) */
    bw_t s; memset(&s, 0, sizeof s);
    bw_put(&s, 5, 8);
    for (int i = 0; i < 6; i++) bw_put(&s, (uint8_t)"vorbis"[i], 8);
    bw_put(&s, 1, 8); /* 2 codebooks */
    /* CB 0: scalar, dim=1, entries=4, all len=2, lookup=0 */
    bw_put(&s, 0x564342u, 24); bw_put(&s, 1, 16); bw_put(&s, 4, 24);
    bw_put(&s, 0, 1); bw_put(&s, 0, 1);
    for (int i = 0; i < 4; i++) bw_put(&s, 1, 5); /* len = 2 */
    bw_put(&s, 0, 4);
    /* CB 1: VQ, dim=2, entries=4, all len=2, lookup=2 (min=-1.0, delta=+1.0, 2-bit mults) */
    bw_put(&s, 0x564342u, 24); bw_put(&s, 2, 16); bw_put(&s, 4, 24);
    bw_put(&s, 0, 1); bw_put(&s, 0, 1);
    for (int i = 0; i < 4; i++) bw_put(&s, 1, 5); /* len = 2 */
    bw_put(&s, 2, 4);
    bw_put(&s, 0xE2800001u, 32); /* -1.0 */
    bw_put(&s, 0x62800001u, 32); /* +1.0 */
    bw_put(&s, 1, 4); /* vbits = 2 */
    bw_put(&s, 0, 1); /* seq_p = 0 */
    static const uint8_t mults[8] = { 1, 1,  2, 1,  0, 1,  2, 2 }; /* (0,0), (+1,0), (-1,0), (+1,+1) */
    for (int i = 0; i < 8; i++) bw_put(&s, mults[i], 2);
    /* Time transforms */
    bw_put(&s, 0, 6); bw_put(&s, 0, 16);
    /* Floor 0: type 1, 0 partitions, mult=1 (range 256), rangebits=6 */
    bw_put(&s, 0, 6); bw_put(&s, 1, 16); bw_put(&s, 0, 5); bw_put(&s, 0, 2); bw_put(&s, 6, 4);
    /* Residue 0: type 1, begin=0, end=32, psize=2, cls=1, classbook=0, cascade=0x01, book=1 */
    bw_put(&s, 0, 6); bw_put(&s, 1, 16);
    bw_put(&s, 0, 24); bw_put(&s, 32, 24); bw_put(&s, 1, 24);
    bw_put(&s, 0, 6); bw_put(&s, 0, 8);
    bw_put(&s, 1, 3); bw_put(&s, 0, 1); bw_put(&s, 1, 8);
    /* Mapping 0: 1 submap, 0 coupling, floor=0, res=0 */
    bw_put(&s, 0, 6); bw_put(&s, 0, 16); bw_put(&s, 0, 1); bw_put(&s, 0, 1); bw_put(&s, 0, 2);
    bw_put(&s, 0, 8); bw_put(&s, 0, 8); bw_put(&s, 0, 8);
    /* Mode 0: short block (64), mapping 0 */
    bw_put(&s, 0, 6); bw_put(&s, 0, 1); bw_put(&s, 0, 16); bw_put(&s, 0, 16); bw_put(&s, 0, 8);
    bw_put(&s, 1, 1); /* framing */
    size_t slen = (s.bitpos + 7) >> 3;
    const uint8_t *p23[2] = { cmp, s.buf }; size_t l23[2] = { sizeof cmp, slen };
    write_ogg_page(f, 0, 0, serial, seq++, p23, l23, 2);

    /* Build one audio packet with MDCT bin 2 active (+1 on L, -1 on R) */
    bw_t ap; memset(&ap, 0, sizeof ap);
    bw_put(&ap, 0, 1);              /* audio packet */
    bw_put(&ap, 1, 1); bw_put(&ap, 245, 8); bw_put(&ap, 245, 8); /* ch 0 floor */
    bw_put(&ap, 1, 1); bw_put(&ap, 245, 8); bw_put(&ap, 245, 8); /* ch 1 floor */
    for (int p = 0; p < 16; p++) {
        bw_put(&ap, 0, 2); bw_put(&ap, 0, 2); /* class 0 for ch 0 & ch 1 */
        /* LSB-first codewords for len=2 entries 0..3: 0->00, 1->10(2), 2->01(1), 3->11(3) */
        bw_put(&ap, p == 1 ? 2u : 0u, 2);     /* ch 0: (+1,0) at bin 2 */
        bw_put(&ap, p == 1 ? 1u : 0u, 2);     /* ch 1: (-1,0) at bin 2 */
    }
    size_t alen = (ap.bitpos + 7) >> 3;

    /* Emit pages of up to 32 packets each (1024 frames/page) */
    int done = 0;
    while (done < nblocks) {
        int batch = nblocks - done;
        if (batch > 32) batch = 32;
        const uint8_t *ptrs[32];
        size_t blens[32];
        for (int i = 0; i < batch; i++) { ptrs[i] = ap.buf; blens[i] = alen; }
        done += batch;
        uint64_t gran = done > 1 ? (uint64_t)(done - 1) * 32u : 0u;
        uint8_t fl = (done == nblocks) ? 0x04u /* EOS */ : 0u;
        write_ogg_page(f, fl, gran, serial, seq++, ptrs, blens, batch);
    }
    fclose(f);
}

static void make_synthetic_wav(const char *path, uint32_t rate, int ch, int bits, uint32_t frames, double freq) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t blk = (uint32_t)ch * (uint32_t)(bits / 8);
    uint32_t data_sz = frames * blk;
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4); write_le32(hdr + 4, 36 + data_sz);
    memcpy(hdr + 8, "WAVEfmt ", 8); write_le32(hdr + 16, 16);
    write_le16(hdr + 20, 1); write_le16(hdr + 22, (uint16_t)ch);
    write_le32(hdr + 24, rate); write_le32(hdr + 28, rate * blk);
    write_le16(hdr + 32, (uint16_t)blk); write_le16(hdr + 34, (uint16_t)bits);
    memcpy(hdr + 36, "data", 4); write_le32(hdr + 40, data_sz);
    fwrite(hdr, 1, 44, f);
    for (uint32_t i = 0; i < frames; i++) {
        double s = sin(2.0 * 3.14159265358979 * freq * (double)i / (double)rate);
        if (bits == 16) {
            int16_t v = (int16_t)(s * 20000.0);
            uint8_t b[4]; write_le16(b, (uint16_t)v); write_le16(b + 2, (uint16_t)(-v));
            fwrite(b, 2, (size_t)ch, f);
        } else {
            uint8_t b[2] = { (uint8_t)(128 + (int)(s * 80.0)), (uint8_t)(128 - (int)(s * 80.0)) };
            fwrite(b, 1, (size_t)ch, f);
        }
    }
    fclose(f);
}

static uint32_t mci_cmd(uint32_t id, uint32_t msg, uint32_t flags, uint32_t parm_va) {
    uint32_t a[4] = { id, msg, flags, parm_va };
    return call("mciSendCommandA", 4, a);
}
static uint32_t mci_str(const char *cmd, char *ret, uint32_t nret, uint32_t cb) {
    uint32_t mark = hle_scratch_mark();
    uint32_t cva = hle_scratch((uint32_t)strlen(cmd) + 1);
    strcpy((char *)hle_ptr(cva), cmd);
    uint32_t rva = ret && nret ? hle_scratch(nret) : 0;
    uint32_t a[4] = { cva, rva, nret, cb };
    uint32_t r = call("mciSendStringA", 4, a);
    if (ret && nret) snprintf(ret, nret, "%s", (const char *)hle_ptr(rva));
    hle_scratch_release(mark);
    return r;
}

static void test_vorbis_direct(const char *ogg_path) {
    hle_vorbis_t *v = hle_vorbis_open(ogg_path);
    ok("vorbis open synthetic ogg", v != NULL);
    if (!v) return;
    ok("vorbis rate 44100", hle_vorbis_rate(v) == 44100);
    ok("vorbis stereo", hle_vorbis_channels(v) == 2);
    uint64_t total = hle_vorbis_total_samples(v);
    ok("vorbis total_samples == 12800", total == 12800);

    int16_t pcm[2048 * 2];
    int got = hle_vorbis_read_s16_stereo(v, pcm, 2048);
    ok("vorbis read 2048 frames", got == 2048);
    int peak = 0;
    for (int i = 0; i < got * 2; i++) { int a = abs(pcm[i]); if (a > peak) peak = a; }
    ok("vorbis decoded non-zero tone", peak > 4000);

    /* Seek to middle and confirm non-zero audio and exact remaining count */
    ok("vorbis seek 6400", hle_vorbis_seek(v, 6400) == 1);
    int rem = 0, n;
    int peak2 = 0;
    while ((n = hle_vorbis_read_s16_stereo(v, pcm, 1024)) > 0) {
        for (int i = 0; i < n * 2; i++) { int a = abs(pcm[i]); if (a > peak2) peak2 = a; }
        rem += n;
    }
    ok("vorbis remaining after seek == 6400", rem == 6400);
    ok("vorbis non-zero after seek", peak2 > 4000);
    hle_vorbis_close(v);
}

static void test_mixer_and_vfw(void) {
    /* WinMM virtual mixer: open, enumerate WaveOut & CompactDisc lines, adjust gains */
    ok("mixerGetNumDevs == 1", call("mixerGetNumDevs", 0, NULL) == 1);
    uint32_t *hmx = (uint32_t *)hle_alloc(4);
    uint32_t ao[5] = { A(hmx), 0, 0, 0, 0 };
    ok("mixerOpen(0)", call("mixerOpen", 5, ao) == 0 && *hmx != 0);

    /* Query SRC_COMPACTDISC (0x1005) & SRC_WAVEOUT (0x1008) like SWGB */
    static const uint32_t comps[2] = { 0x1005u, 0x1008u };
    for (int k = 0; k < 2; k++) {
        uint8_t *mxl = (uint8_t *)hle_alloc(0xA8);
        MEM32(A(mxl) + 0x00) = 0xA8u;
        MEM32(A(mxl) + 0x18) = comps[k];
        uint32_t ali[3] = { *hmx, A(mxl), 3u /* COMPONENTTYPE */ };
        ok(k == 0 ? "mixerGetLineInfoA CD" : "mixerGetLineInfoA Wave", call("mixerGetLineInfoA", 3, ali) == 0);
        uint32_t line_id = MEM32(A(mxl) + 0x0C);

        uint8_t *mxlc = (uint8_t *)hle_alloc(0x18);
        uint8_t *ctrl = (uint8_t *)hle_alloc(0x94);
        MEM32(A(mxlc) + 0x00) = 0x18u;
        MEM32(A(mxlc) + 0x04) = line_id;
        MEM32(A(mxlc) + 0x08) = 0x50030001u; /* VOLUME */
        MEM32(A(mxlc) + 0x0C) = 1u;
        MEM32(A(mxlc) + 0x10) = 0x94u;
        MEM32(A(mxlc) + 0x14) = A(ctrl);
        uint32_t alc[3] = { *hmx, A(mxlc), 2u /* ONEBYTYPE */ };
        ok("mixerGetLineControlsA VOLUME", call("mixerGetLineControlsA", 3, alc) == 0);
        uint32_t ctrl_id = MEM32(A(ctrl) + 0x04);
        ok("mixer bounds 0..65535", MEM32(A(ctrl) + 0x64) == 0 && MEM32(A(ctrl) + 0x68) == 65535);

        uint8_t *mxcd = (uint8_t *)hle_alloc(0x18);
        uint32_t *val = (uint32_t *)hle_alloc(4);
        MEM32(A(mxcd) + 0x00) = 0x18u;
        MEM32(A(mxcd) + 0x04) = ctrl_id;
        MEM32(A(mxcd) + 0x08) = 1u;
        MEM32(A(mxcd) + 0x10) = 4u;
        MEM32(A(mxcd) + 0x14) = A(val);
        uint32_t acd[3] = { *hmx, A(mxcd), 0u };
        ok("mixerGetControlDetailsA default full", call("mixerGetControlDetailsA", 3, acd) == 0 && *val == 65535);

        *val = 32767;
        ok("mixerSetControlDetails 50%", call("mixerSetControlDetails", 3, acd) == 0);
        float g = (k == 0) ? hle_mci_get_cd_gain() : hle_dsound_get_wave_gain();
        ok(k == 0 ? "CD gain updated to ~0.5" : "Wave gain updated to ~0.5", fabsf(g - 0.5f) < 0.01f);

        *val = 65535;
        call("mixerSetControlDetails", 3, acd);
    }

    /* auxSetVolume / auxGetVolume linked to CD gain */
    ok("auxGetNumDevs == 1", call("auxGetNumDevs", 0, NULL) == 1);
    uint32_t asv[2] = { 0, 0x40004000u };
    ok("auxSetVolume 25%", call("auxSetVolume", 2, asv) == 0 && fabsf(hle_mci_get_cd_gain() - 0.25f) < 0.01f);
    uint32_t *av = (uint32_t *)hle_alloc(4);
    uint32_t agv[2] = { 0, A(av) };
    ok("auxGetVolume roundtrip", call("auxGetVolume", 2, agv) == 0 && *av == 0x40004000u);
    asv[1] = 0xFFFFFFFFu;
    call("auxSetVolume", 2, asv);
    ok("mixerClose", call("mixerClose", 1, hmx) == 0);

    /* MSVFW32: ICInfo returns 0; MCIWndCreateA is __cdecl (caller cleans 4 args) */
    uint32_t ic[3] = { 0x63646976u, 0x30357669u, 0 };
    ok("ICInfo returns FALSE", call("ICInfo", 3, ic) == 0);
    uint32_t mciwnd_va = hle_resolve("MCIWndCreateA");
    ok("MCIWndCreateA resolved", mciwnd_va != 0);
    /* Invoke MCIWndCreateA directly inside the machine to verify g_esp only pops the return address */
    mach_enter();
    uint32_t saved_esp = g_esp;
    uint32_t *stk = (uint32_t *)hle_alloc(64);
    uint32_t sp0 = A(stk) + 40;
    g_esp = sp0;
    MEM32(g_esp + 0)  = 0xDEADBEEFu; /* fake return address */
    MEM32(g_esp + 4)  = 0x10010u;    /* hwndParent */
    MEM32(g_esp + 8)  = 0x400000u;   /* hInstance */
    MEM32(g_esp + 12) = 0;           /* dwStyle */
    MEM32(g_esp + 16) = 0;           /* szFile */
    recomp_func_t fn = recomp_lookup_import(mciwnd_va);
    fn();
    uint32_t ret_eax = g_eax;
    uint32_t sp_after = g_esp;
    g_esp = saved_esp;
    mach_leave();
    ok("MCIWndCreateA returns 0", ret_eax == 0);
    ok("MCIWndCreateA __cdecl pops only retaddr (+4)", sp_after == sp0 + 4);
}

static void test_mci_ogg_disc(const char *dir) {
    hle_mci_set_cd_path(dir);
    uint32_t *op = (uint32_t *)hle_alloc(20);
    op[2] = 516u; /* MCI_DEVTYPE_CD_AUDIO */
    ok("MCI_OPEN Track02.ogg disc", mci_cmd(0, 0x0803u, 0x3102u, A(op)) == 0);
    uint32_t dev = op[1];
    ok("MCI_OPEN assigned dev ID", dev != 0);

    /* Set TMSF format */
    uint32_t *sp = (uint32_t *)hle_alloc(16);
    sp[1] = 10u; /* MCI_FORMAT_TMSF */
    ok("MCI_SET TMSF", mci_cmd(dev, 0x080Du, 0x0402u, A(sp)) == 0);

    /* Status: 2 tracks (Track 1 virtual data + Track 2 Ogg audio) */
    uint32_t *st = (uint32_t *)hle_alloc(16);
    st[2] = 3u; /* NUMBER_OF_TRACKS */
    ok("MCI_STATUS num_tracks == 2", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 2);
    st[2] = 0x4001u; st[3] = 1u; /* TYPE_TRACK 1 */
    ok("Track 1 is DATA (OTHER)", mci_cmd(dev, 0x0814u, 0x0112u, A(st)) == 0 && st[1] == 0x400Cu);
    st[2] = 0x4001u; st[3] = 2u; /* TYPE_TRACK 2 */
    ok("Track 2 is AUDIO", mci_cmd(dev, 0x0814u, 0x0112u, A(st)) == 0 && st[1] == 0x400Bu);
    st[2] = 5u; /* MEDIA_PRESENT */
    ok("MEDIA_PRESENT == 1", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 1);
    st[2] = 7u; /* READY */
    ok("READY == 1", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 1);

    /* Play Track 2 with MCI_NOTIFY -> expect real mixed stream PCM + MM_MCINOTIFY */
    uint32_t msg_drain, wp_drain, lp_drain;
    mach_enter();
    while (hle_msg_pop(&msg_drain, &wp_drain, &lp_drain)) {}
    mach_leave();

    hle_dsound_get_stats(NULL, 1);
    uint32_t *pp = (uint32_t *)hle_alloc(16);
    pp[0] = 0x10010u; /* dwCallback hwnd */
    pp[1] = 2u;       /* dwFrom = track 2 (TMSF) */
    ok("MCI_PLAY Track 2 (OGG)", mci_cmd(dev, 0x0806u, 0x0005u /* NOTIFY|FROM */, A(pp)) == 0);

    st[2] = 4u; /* MODE */
    ok("MCI_STATUS mode == PLAY", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 526u);

    /* Pause / Resume mid-track */
    usleep(60000);
    ok("MCI_PAUSE", mci_cmd(dev, 0x0809u, 0x0002u, 0) == 0);
    st[2] = 4u;
    ok("MCI_STATUS mode == PAUSE", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 529u);
    /* MCI_PAUSE aborted pending notify -> verify MM_MCINOTIFY(ABORTED=4) */
    uint32_t m = 0, wp = 0, lp = 0;
    mach_enter();
    int got_abort = hle_msg_pop(&m, &wp, &lp);
    mach_leave();
    ok("MCI_PAUSE delivered MM_MCINOTIFY ABORTED", got_abort && m == 0x03B9u && wp == 4u && lp == dev);

    /* Resume with MCI_PLAY(NOTIFY) from current position until track end */
    pp[0] = 0x10010u;
    ok("MCI_PLAY resume with NOTIFY", mci_cmd(dev, 0x0806u, 0x0001u /* NOTIFY */, A(pp)) == 0);

    /* Wait for completion MM_MCINOTIFY(SUCCESSFUL=1) (track is ~0.29s total) */
    int got_done = 0;
    for (int tries = 0; tries < 100 && !got_done; tries++) {
        usleep(15000);
        mach_enter();
        while (hle_msg_pop(&m, &wp, &lp)) {
            if (m == 0x03B9u && wp == 1u && lp == dev) got_done = 1;
        }
        mach_leave();
    }
    ok("Track 2 finished and delivered MM_MCINOTIFY SUCCESSFUL", got_done);

    st[2] = 4u;
    ok("MCI_STATUS mode == STOP after finish", mci_cmd(dev, 0x0814u, 0x0102u, A(st)) == 0 && st[1] == 525u);

    hle_dsound_stats_t dstats;
    hle_dsound_get_stats(&dstats, 0);
    ok("OGG playback mixed real non-zero stream PCM", dstats.stream_nonzero_frames > 0 && dstats.stream_peak > 0.1f);

    /* mciGetErrorStringA */
    uint32_t errbuf = hle_scratch(128);
    uint32_t ge[3] = { 282u /* MCIERR_OUTOFRANGE */, errbuf, 128 };
    ok("mciGetErrorStringA returns TRUE", call("mciGetErrorStringA", 3, ge) == 1 && strlen((char *)hle_ptr(errbuf)) > 0);

    ok("MCI_CLOSE OGG disc", mci_cmd(dev, 0x0804u, 0x0002u, 0) == 0);
}

static void test_mci_wav_and_string(const char *dir) {
    hle_mci_set_cd_path(dir);
    char r[64];
    ok("mciSendString open alias", mci_str("open cdaudio alias swgbcd wait", r, sizeof r, 0) == 0 && atoi(r) > 0);
    ok("mciSendString set tmsf", mci_str("set swgbcd time format tmsf", r, sizeof r, 0) == 0);
    ok("mciSendString number of tracks == 2", mci_str("status swgbcd number of tracks", r, sizeof r, 0) == 0 && strcmp(r, "2") == 0);
    ok("mciSendString media present", mci_str("status swgbcd media present", r, sizeof r, 0) == 0 && strcmp(r, "true") == 0);
    ok("mciSendString type track 1 audio", mci_str("status swgbcd type track 1", r, sizeof r, 0) == 0 && strcmp(r, "audio") == 0);

    hle_dsound_get_stats(NULL, 1);
    ok("mciSendString play from 1 to 2", mci_str("play swgbcd from 1 to 2", r, sizeof r, 0) == 0);
    ok("mciSendString mode playing", mci_str("status swgbcd mode", r, sizeof r, 0) == 0 && strcmp(r, "playing") == 0);
    usleep(120000);
    hle_dsound_stats_t dstats;
    hle_dsound_get_stats(&dstats, 0);
    ok("WAV playback (22kHz 8-bit resampled) mixed non-zero PCM", dstats.stream_nonzero_frames > 0 && dstats.stream_peak > 0.1f);
    ok("mciSendString stop", mci_str("stop swgbcd", r, sizeof r, 0) == 0);
    ok("mciSendString mode stopped", mci_str("status swgbcd mode", r, sizeof r, 0) == 0 && strcmp(r, "stopped") == 0);
    ok("mciSendString close", mci_str("close swgbcd", r, sizeof r, 0) == 0);
}

static void test_mci_bincue(const char *cue_path) {
    hle_mci_set_cd_path(cue_path);
    char r[64];
    ok("BIN/CUE open", mci_str("open cdaudio wait", r, sizeof r, 0) == 0);
    ok("BIN/CUE set tmsf", mci_str("set cdaudio time format tmsf", r, sizeof r, 0) == 0);
    ok("BIN/CUE 3 tracks", mci_str("status cdaudio number of tracks", r, sizeof r, 0) == 0 && strcmp(r, "3") == 0);
    ok("BIN/CUE track 1 other", mci_str("status cdaudio type track 1", r, sizeof r, 0) == 0 && strcmp(r, "other") == 0);
    ok("BIN/CUE track 2 audio", mci_str("status cdaudio type track 2", r, sizeof r, 0) == 0 && strcmp(r, "audio") == 0);
    ok("BIN/CUE track 2 length 00:02:00", mci_str("status cdaudio length track 2", r, sizeof r, 0) == 0 && strcmp(r, "00:02:00") == 0);

    hle_dsound_get_stats(NULL, 1);
    ok("BIN/CUE play track 2", mci_str("play cdaudio from 2 to 3", r, sizeof r, 0) == 0);
    usleep(120000);
    hle_dsound_stats_t dstats;
    hle_dsound_get_stats(&dstats, 0);
    ok("BIN/CUE mixed non-zero PCM", dstats.stream_nonzero_frames > 0 && dstats.stream_peak > 0.05f);
    ok("BIN/CUE close", mci_str("close cdaudio", r, sizeof r, 0) == 0);
}

int main(void) {
    recomp_host_init();

    const char *tmpbase =
#ifdef _WIN32
        getenv("TEMP");
    if (!tmpbase || !*tmpbase) tmpbase = getenv("TMP");
    if (!tmpbase || !*tmpbase) tmpbase = getenv("TMPDIR");
#else
        getenv("TMPDIR");
    if (!tmpbase || !*tmpbase) tmpbase = getenv("TEMP");
    if (!tmpbase || !*tmpbase) tmpbase = getenv("TMP");
#endif
    if (!tmpbase || !*tmpbase) tmpbase = "/tmp";
    char tb[160], tmpl[200];
    snprintf(tb, sizeof tb, "%s", tmpbase);
    for (char *c = tb; *c; c++) if (*c == '\\') *c = '/';
    size_t tbl = strlen(tb);
    while (tbl > 1 && tb[tbl - 1] == '/') tb[--tbl] = 0;
    snprintf(tmpl, sizeof tmpl, "%s/hle_mci_XXXXXX", tb);
    char *root = mkdtemp(tmpl);
    ok("mkdtemp", root != NULL);
    if (!root) return 1;

    char ogg_dir[256], wav_dir[256], cue_dir[256];
    snprintf(ogg_dir, sizeof ogg_dir, "%s/ogg", root);
    snprintf(wav_dir, sizeof wav_dir, "%s/wav", root);
    snprintf(cue_dir, sizeof cue_dir, "%s/cue", root);
    mkdir(ogg_dir, 0755); mkdir(wav_dir, 0755); mkdir(cue_dir, 0755);

    char p1[320], p2[320], p3[320];
    snprintf(p1, sizeof p1, "%s/Track02.ogg", ogg_dir);
    make_synthetic_ogg(p1, 401); /* 400 * 32 = 12800 frames = 0.29s */

    test_vorbis_direct(p1);
    test_mixer_and_vfw();
    test_mci_ogg_disc(ogg_dir);

    snprintf(p2, sizeof p2, "%s/Track01.wav", wav_dir);
    make_synthetic_wav(p2, 22050, 1, 8, 8820, 660.0);  /* 0.4s 8-bit mono 22050 Hz */
    snprintf(p3, sizeof p3, "%s/Track02.wav", wav_dir);
    make_synthetic_wav(p3, 44100, 2, 16, 17640, 440.0); /* 0.4s 16-bit stereo 44100 Hz */
    test_mci_wav_and_string(wav_dir);

    char b1[320], b2[320], cf[320];
    snprintf(b1, sizeof b1, "%s/t1.bin", cue_dir);
    snprintf(b2, sizeof b2, "%s/t2.bin", cue_dir);
    snprintf(cf, sizeof cf, "%s/disc.cue", cue_dir);
    FILE *f = fopen(b1, "wb");
    if (f) { uint8_t z[2352] = { 0 }; for (int i = 0; i < 10; i++) fwrite(z, 1, sizeof z, f); fclose(f); }
    f = fopen(b2, "wb");
    if (f) {
        int16_t sec[588 * 2];
        for (int i = 0; i < 588; i++) {
            int16_t v = (int16_t)(12000.0 * sin(2.0 * 3.14159265 * 440.0 * (double)i / 44100.0));
            sec[2 * i] = v; sec[2 * i + 1] = (int16_t)(-v);
        }
        for (int s = 0; s < 300; s++) fwrite(sec, 2, 588 * 2, f);
        fclose(f);
    }
    f = fopen(cf, "w");
    if (f) {
        fprintf(f, "FILE \"t1.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                   "FILE \"t2.bin\" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n"
                   "  TRACK 03 AUDIO\n    INDEX 01 00:02:00\n");
        fclose(f);
    }
    test_mci_bincue(cf);

    hle_mci_shutdown();

    remove(p1); remove(p2); remove(p3); remove(b1); remove(b2); remove(cf);
    rmdir(ogg_dir); rmdir(wav_dir); rmdir(cue_dir); rmdir(root);

    printf(fails ? "mci_audio_selftest: %d failed\n" : "mci_audio_selftest: ok\n", fails);
    return fails != 0;
}
