/*
 * smack_selftest.c - self-contained unit test for smack.c (SMK2 decoder +
 * all 13 __cdecl SMACKW32.DLL ordinal & named shims).
 *
 * Synthesizes a 3-frame 8x8 SMK2 movie in memory (written to a temp file and
 * removed on exit) exercising:
 *   - 104-byte header, FrameSizes, FrameTypes, 4 big 16-bit Huffman trees
 *     with 3-entry MRU escape caches;
 *   - 6-bit VGA palette (skip 0x80, copy-from-old 0x40, raw 6-bit RGB) stored
 *     at Smack+0x6C and expanded via (v<<2)|(v>>4) into SmackBuf+0x38 RGBQUAD;
 *   - All 4 block types: SOLID, MONO, FULL (including SMK2 right-then-left
 *     word order + MRU escape cache hit), and VOID (inter-frame skip);
 *   - Track 0 compressed 8-bit mono Smacker Huffman DPCM AND Track 1 raw
 *     16-bit stereo PCM routed through hle_audio_stream_tap;
 *   - Exact HELLBEND.EXE guest struct offsets, __cdecl stack balance,
 *     SmackBufferBlit scaling onto hle_gdi_window_surface, and SmackWait/
 *     SmackNextFrame timing & frame progression.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "win32hle.h"
#include "host.h"

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

static int fails;
static void ok(const char *what, int cond) {
    if (!cond) { printf("FAIL %s\n", what); fails++; }
}

/* Call a __cdecl shim and verify g_esp returns to caller-clean position (+4 for ret only). */
static uint32_t call_cdecl(const char *name, int n, const uint32_t *a) {
    uint32_t va = hle_resolve(name);
    if (!va) { printf("FAIL missing shim %s\n", name); fails++; return 0; }
    mach_enter();
    recomp_func_t fn = recomp_lookup_import(va);
    uint32_t esp_before = g_esp;
    for (int i = n - 1; i >= 0; i--) PUSH32(g_esp, a[i]);
    uint32_t esp_args = g_esp;
    PUSH32(g_esp, RECOMP_RETADDR);
    fn();
    uint32_t ret = g_eax;
    /* __cdecl pops only retaddr (4 bytes), leaving the n arguments for the caller! */
    if (g_esp != esp_args) {
        printf("FAIL __cdecl stack mismatch on %s: got 0x%X expected 0x%X\n", name, g_esp, esp_args);
        fails++;
    }
    g_esp = esp_before;
    mach_leave();
    return ret;
}

/* ---- Minimal LSB-first bitwriter for synthetic SMK2 stream ---- */

typedef struct {
    uint8_t data[4096];
    size_t len;
    uint32_t acc;
    int bits;
} bw_t;

static void bw_init(bw_t *b) { memset(b, 0, sizeof *b); }
static void bw_put(bw_t *b, uint32_t val, int n) {
    for (int i = 0; i < n; i++) {
        b->acc |= ((val >> i) & 1u) << b->bits;
        b->bits++;
        if (b->bits == 8) {
            if (b->len < sizeof b->data) b->data[b->len++] = (uint8_t)b->acc;
            b->acc = 0;
            b->bits = 0;
        }
    }
}
static void bw_flush(bw_t *b) {
    if (b->bits > 0) {
        if (b->len < sizeof b->data) b->data[b->len++] = (uint8_t)b->acc;
        b->acc = 0;
        b->bits = 0;
    }
}

/* Emit a balanced 8-bit Huffman tree over 2^k leaves (up to 256 leaves; code i = bits of i LSB-first). */
static void bw_huff8_rec(bw_t *b, const uint8_t *syms, int n) {
    if (n == 1) {
        bw_put(b, 0, 1);
        bw_put(b, syms[0], 8);
        return;
    }
    int half = n / 2;
    bw_put(b, 1, 1);
    bw_huff8_rec(b, syms, half);
    bw_huff8_rec(b, syms + half, n - half);
}

static void bw_huff8_tree(bw_t *b, const uint8_t *syms, int n) {
    bw_put(b, 1, 1); /* tree present */
    bw_huff8_rec(b, syms, n);
    bw_put(b, 0, 1); /* trailing end bit */
}

/* Emit a big 16-bit tree with a fixed-length code for n=2^k symbols (code i is bit-reversed path?
 * In our recursive split, left = bit 0, right = bit 1; for n=2: syms[0]=bit 0, syms[1]=bit 1;
 * for n=4: syms[0]=00, syms[1]=10, syms[2]=01, syms[3]=11 (first bit selects left/right half!).
 * Helper below encodes the exact path bits for index idx in a tree of size n. */
static void bw_put_tree_code(bw_t *b, int idx, int n) {
    int lo = 0, len = n;
    while (len > 1) {
        int half = len / 2;
        if (idx < lo + half) {
            bw_put(b, 0, 1);
            len = half;
        } else {
            bw_put(b, 1, 1);
            lo += half;
            len -= half;
        }
    }
}

/* Emit a 256-leaf complete 8-bit tree where leaf[v] = v (so any byte v is coded as 8 bits, MSB-first path). */
static void bw_huff8_full256_rec(bw_t *b, int lo, int len) {
    if (len == 1) {
        bw_put(b, 0, 1);
        bw_put(b, (uint32_t)lo, 8);
        return;
    }
    bw_put(b, 1, 1);
    bw_huff8_full256_rec(b, lo, len / 2);
    bw_huff8_full256_rec(b, lo + len / 2, len / 2);
}
static void bw_huff8_full256(bw_t *b) {
    bw_put(b, 1, 1);
    bw_huff8_full256_rec(b, 0, 256);
    bw_put(b, 0, 1);
}
static void bw_put_full256(bw_t *b, uint8_t v) { bw_put_tree_code(b, v, 256); }

static void bw_big_rec(bw_t *b, const uint16_t *syms, int n) {
    if (n == 1) {
        bw_put(b, 0, 1);
        bw_put_full256(b, (uint8_t)(syms[0] & 0xFFu));
        bw_put_full256(b, (uint8_t)(syms[0] >> 8));
        return;
    }
    int half = n / 2;
    bw_put(b, 1, 1);
    bw_big_rec(b, syms, half);
    bw_big_rec(b, syms + half, n - half);
}

static void bw_big_tree(bw_t *b, const uint16_t *syms, int n, uint16_t e0, uint16_t e1, uint16_t e2) {
    bw_put(b, 1, 1); /* present */
    bw_huff8_full256(b); /* lo byte tree */
    bw_huff8_full256(b); /* hi byte tree */
    bw_put(b, e0, 16);
    bw_put(b, e1, 16);
    bw_put(b, e2, 16);
    bw_big_rec(b, syms, n);
    bw_put(b, 0, 1); /* trailing end bit */
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Audio tap capture */
static int16_t g_dpcm_out[64];
static int g_dpcm_n, g_dpcm_rate, g_dpcm_ch;
static int16_t g_raw_out[64];
static int g_raw_n, g_raw_rate, g_raw_ch;
static int g_win_touches;

static void tap_cb(int id, int rate, int channels, const int16_t *pcm, int frames) {
    (void)id;
    if (rate == 11025 && channels == 1) {
        g_dpcm_rate = rate; g_dpcm_ch = channels;
        for (int i = 0; i < frames && g_dpcm_n < 64; i++) g_dpcm_out[g_dpcm_n++] = pcm[i];
    } else if (rate == 22050 && channels == 2) {
        g_raw_rate = rate; g_raw_ch = channels;
        for (int i = 0; i < frames * 2 && g_raw_n < 64; i++) g_raw_out[g_raw_n++] = pcm[i];
    }
}
static void win_hook(void) { g_win_touches++; }

static uint32_t g_win_fb[16 * 16];

static int write_synthetic_smk(const char *path) {
    /* 4 big trees */
    static const uint16_t mmap_syms[2] = { 0x5A5Au, 0xAAAAu };
    static const uint16_t mclr_syms[2] = { 0x0302u, 0x0401u }; /* lo=2, hi=3 */
    /* Full tree has 4 leaves: [0]=0x0605 (px 5,6), [1]=0x0807 (px 7,8), [2]=0xFF00 (esc0!), [3]=0xFF01 (esc1!) */
    static const uint16_t full_syms[4] = { 0x0605u, 0x0807u, 0xFF00u, 0xFF01u };
    /* Type tree has 8 leaves:
     *   [0] SOLID(run=1, color=1): (1<<8) | (0<<2) | 3 = 0x0103
     *   [1] MONO(run=1):           (0<<8) | (0<<2) | 0 = 0x0000
     *   [2] FULL(run=1):           (0<<8) | (0<<2) | 1 = 0x0001
     *   [3] VOID(run=1):           (0<<8) | (0<<2) | 2 = 0x0002
     *   [4] VOID(run=3):           (0<<8) | (2<<2) | 2 = 0x000A
     *   [5] SOLID(run=1, color=4): (4<<8) | (0<<2) | 3 = 0x0403
     *   [6] VOID(run=4):           (0<<8) | (3<<2) | 2 = 0x000E
     *   [7] SOLID(run=1, color=5): (5<<8) | (0<<2) | 3 = 0x0503 */
    static const uint16_t type_syms[8] = {
        0x0103u, 0x0000u, 0x0001u, 0x0002u, 0x000Au, 0x0403u, 0x000Eu, 0x0503u
    };

    bw_t trees;
    bw_init(&trees);
    bw_big_tree(&trees, mmap_syms, 2, 0xEEEEu, 0xEEEFu, 0xEEF0u);
    bw_big_tree(&trees, mclr_syms, 2, 0xEEEEu, 0xEEEFu, 0xEEF0u);
    bw_big_tree(&trees, full_syms, 4, 0xFF00u, 0xFF01u, 0xFF02u);
    bw_big_tree(&trees, type_syms, 8, 0xEEEEu, 0xEEEFu, 0xEEF0u);
    bw_flush(&trees);

    /* ---- Frame 0: Palette + Track 0 (DPCM) + Track 1 (raw 16-bit stereo) + Video ---- */
    /* Palette chunk: 28 bytes (7 * 4):
     *   byte 0 = 7 (28 bytes total)
     *   byte 1 = 0x80 (skip 1 -> idx 0 stays 0,0,0)
     *   entries 1..8 (8 * 3 = 24 bytes):
     *     1=(63,0,0), 2=(0,63,0), 3=(0,0,63), 4=(32,32,32),
     *     5=(10,20,30), 6=(40,50,60), 7=(63,63,0), 8=(0,63,63)
     *   pad 2 bytes -> total 1 + 1 + 24 + 2 = 28 bytes */
    uint8_t pal0[28];
    memset(pal0, 0, sizeof pal0);
    pal0[0] = 7;
    pal0[1] = 0x80;
    const uint8_t rgb0[8][3] = {
        {63,  0,  0}, { 0, 63,  0}, { 0,  0, 63}, {32, 32, 32},
        {10, 20, 30}, {40, 50, 60}, {63, 63,  0}, { 0, 63, 63}
    };
    memcpy(pal0 + 2, rgb0, sizeof rgb0);

    /* Track 0 audio: 8-bit mono DPCM, 6 samples:
     *   initial = 128, deltas = [+10, +10, -5, +10, -5]
     *   -> unsigned: [128, 138, 148, 143, 153, 148]
     *   -> signed 16-bit: [0, 2560, 5120, 3840, 6400, 5120] */
    bw_t aud0_bits;
    bw_init(&aud0_bits);
    bw_put(&aud0_bits, 1, 1); /* present */
    bw_put(&aud0_bits, 0, 1); /* mono */
    bw_put(&aud0_bits, 0, 1); /* 8-bit */
    const uint8_t adeltas[2] = { 10u, (uint8_t)(256 - 5) };
    bw_huff8_tree(&aud0_bits, adeltas, 2);
    bw_put(&aud0_bits, 128, 8); /* initial predictor */
    bw_put(&aud0_bits, 0, 1);   /* +10 -> 138 */
    bw_put(&aud0_bits, 0, 1);   /* +10 -> 148 */
    bw_put(&aud0_bits, 1, 1);   /* -5  -> 143 */
    bw_put(&aud0_bits, 0, 1);   /* +10 -> 153 */
    bw_put(&aud0_bits, 1, 1);   /* -5  -> 148 */
    bw_flush(&aud0_bits);
    uint32_t aud0_sz = (uint32_t)(8 + aud0_bits.len);
    uint8_t aud0[128];
    wr_u32(aud0, aud0_sz);
    wr_u32(aud0 + 4, 6); /* unpacked_bytes */
    memcpy(aud0 + 8, aud0_bits.data, aud0_bits.len);

    /* Track 1 audio: raw 16-bit stereo PCM, 2 stereo frames = 8 bytes */
    uint8_t aud1[12];
    wr_u32(aud1, 12); /* chunk_size = 4 + 8 */
    const int16_t raw_s[4] = { 1000, -1000, 2500, -2500 };
    memcpy(aud1 + 4, raw_s, sizeof raw_s);

    /* Frame 0 video: 4 blocks (2x2 of 4x4):
     *   blk 0 (top-left):     SOLID(color=1) -> type[0]
     *   blk 1 (top-right):    MONO(mclr[0]=0x0302, mmap[0]=0x5A5A) -> type[1]
     *   blk 2 (bottom-left):  FULL -> type[2]:
     *     row 0: hi=full[1](0x0807 -> cols 2,3 = 7,8), lo=full[0](0x0605 -> cols 0,1 = 5,6)
     *            MRU is now last[0]=0x0605, last[1]=0x0807!
     *     row 1: hi=full[3](esc1 -> 0x0807! MRU becomes [0x0807, 0x0605]),
     *            lo=full[3](esc1 -> 0x0605! MRU becomes [0x0605, 0x0807])
     *     row 2: hi=full[2](esc0 -> 0x0605 -> cols 2,3 = 5,6), lo=full[1](0x0807 -> cols 0,1 = 7,8)
     *     row 3: hi=full[0](0x0605 -> cols 2,3 = 5,6), lo=full[1](0x0807 -> cols 0,1 = 7,8)
     *   blk 3 (bottom-right): SOLID(color=1) -> type[0] */
    bw_t vid0;
    bw_init(&vid0);
    bw_put_tree_code(&vid0, 0, 8); /* blk 0: SOLID(1) */
    bw_put_tree_code(&vid0, 1, 8); /* blk 1: MONO */
    bw_put_tree_code(&vid0, 0, 2); /* mclr[0] = 0x0302 */
    bw_put_tree_code(&vid0, 0, 2); /* mmap[0] = 0x5A5A */
    bw_put_tree_code(&vid0, 2, 8); /* blk 2: FULL */
    /* row 0 */
    bw_put_tree_code(&vid0, 1, 4); /* hi = 0x0807 */
    bw_put_tree_code(&vid0, 0, 4); /* lo = 0x0605 */
    /* row 1 (via esc1 MRU cache!) */
    bw_put_tree_code(&vid0, 3, 4); /* hi = esc1 = 0x0807 */
    bw_put_tree_code(&vid0, 3, 4); /* lo = esc1 = 0x0605 */
    /* row 2 (via esc0 MRU cache!) */
    bw_put_tree_code(&vid0, 2, 4); /* hi = esc0 = 0x0605 */
    bw_put_tree_code(&vid0, 1, 4); /* lo = 0x0807 */
    /* row 3 */
    bw_put_tree_code(&vid0, 0, 4); /* hi = 0x0605 */
    bw_put_tree_code(&vid0, 1, 4); /* lo = 0x0807 */
    bw_put_tree_code(&vid0, 0, 8); /* blk 3: SOLID(1) */
    bw_flush(&vid0);

    uint8_t f0[512];
    size_t f0_len = 0;
    memcpy(f0 + f0_len, pal0, sizeof pal0); f0_len += sizeof pal0;
    memcpy(f0 + f0_len, aud0, aud0_sz);     f0_len += aud0_sz;
    memcpy(f0 + f0_len, aud1, sizeof aud1); f0_len += sizeof aud1;
    memcpy(f0 + f0_len, vid0.data, vid0.len); f0_len += vid0.len;
    while (f0_len & 3u) f0[f0_len++] = 0;

    /* ---- Frame 1: No palette, no audio; VOID(run=3) on blk 0..2, SOLID(color=4) on blk 3 ---- */
    bw_t vid1;
    bw_init(&vid1);
    bw_put_tree_code(&vid1, 4, 8); /* VOID(run=3) */
    bw_put_tree_code(&vid1, 5, 8); /* SOLID(color=4) */
    bw_flush(&vid1);
    uint8_t f1[32];
    size_t f1_len = vid1.len;
    memcpy(f1, vid1.data, f1_len);
    while (f1_len & 3u) f1[f1_len++] = 0;

    /* ---- Frame 2: Delta palette (copy old entry 3 -> entry 1 via 0x40!) + VOID(4) ---- */
    uint8_t pal2[8];
    memset(pal2, 0, sizeof pal2);
    pal2[0] = 2;    /* 8 bytes total */
    pal2[1] = 0x80; /* skip entry 0 */
    pal2[2] = 0x40; /* copy 1 entry from old_pal... */
    pal2[3] = 3;    /* ...starting at index 3 (0,0,63) into entry 1! */
    pal2[4] = 0xFF; /* skip remaining */
    bw_t vid2;
    bw_init(&vid2);
    bw_put_tree_code(&vid2, 6, 8); /* VOID(run=4) */
    bw_flush(&vid2);
    uint8_t f2[64];
    size_t f2_len = 0;
    memcpy(f2 + f2_len, pal2, sizeof pal2); f2_len += sizeof pal2;
    memcpy(f2 + f2_len, vid2.data, vid2.len); f2_len += vid2.len;
    while (f2_len & 3u) f2[f2_len++] = 0;

    /* ---- Assemble 104-byte header + tables + trees + frames ---- */
    uint8_t hdr[104];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "SMK2", 4);
    wr_u32(hdr + 4, 8);       /* Width */
    wr_u32(hdr + 8, 8);       /* Height */
    wr_u32(hdr + 12, 3);      /* Frames */
    wr_u32(hdr + 16, 40);     /* FrameRate = +40 ms/frame */
    wr_u32(hdr + 20, 0);      /* Flags */
    wr_u32(hdr + 24, 64);     /* AudioSize[0] */
    wr_u32(hdr + 28, 64);     /* AudioSize[1] */
    wr_u32(hdr + 52, (uint32_t)trees.len); /* TreesSize */
    wr_u32(hdr + 56, 256);
    wr_u32(hdr + 60, 256);
    wr_u32(hdr + 64, 256);
    wr_u32(hdr + 68, 256);
    wr_u32(hdr + 72, 0xC0000000u | 11025u); /* Track 0: packed 8-bit mono 11025 Hz */
    wr_u32(hdr + 76, 0x70000000u | 22050u); /* Track 1: raw 16-bit stereo 22050 Hz */

    uint32_t fsizes[3] = { (uint32_t)f0_len | 1u, (uint32_t)f1_len, (uint32_t)f2_len };
    uint8_t  ftypes[3] = { 0x01u | 0x02u | 0x04u, 0x00u, 0x01u };

    FILE *fp = fopen(path, "wb");
    if (!fp) return 0;
    int w_ok = fwrite(hdr, 1, sizeof hdr, fp) == sizeof hdr
            && fwrite(fsizes, 4, 3, fp) == 3
            && fwrite(ftypes, 1, 3, fp) == 3
            && fwrite(trees.data, 1, trees.len, fp) == trees.len
            && fwrite(f0, 1, f0_len, fp) == f0_len
            && fwrite(f1, 1, f1_len, fp) == f1_len
            && fwrite(f2, 1, f2_len, fp) == f2_len;
    fclose(fp);
    return w_ok;
}

int main(void) {
    recomp_host_init();
    hle_smack_register();
    hle_dsound_set_master(0.0f);
    hle_audio_stream_tap = tap_cb;
    hle_gdi_window_hook = win_hook;
    hle_gdi_window_surface((uint8_t *)g_win_fb, 16, 16, 16 * 4, 32);

    /* Verify all 13 ordinals + undecorated names are registered */
    static const char *syms[] = {
        "smackw32.dll#1", "smackw32.dll#3", "smackw32.dll#7", "smackw32.dll#8",
        "smackw32.dll#9", "smackw32.dll#10", "smackw32.dll#14", "smackw32.dll#15",
        "smackw32.dll#17", "smackw32.dll#21", "smackw32.dll#22", "smackw32.dll#28",
        "smackw32.dll#32",
        "SmackBufferBlit", "SmackBufferClose", "SmackBufferNewPalette", "SmackBufferOpen",
        "SmackBufferFocused", "SmackBufferSetPalette", "SmackClose", "SmackColorRemap",
        "SmackDoFrame", "SmackNextFrame", "SmackOpen", "SmackToBuffer", "SmackWait"
    };
    int all_reg = 1;
    for (size_t i = 0; i < sizeof syms / sizeof syms[0]; i++) {
        if (!hle_resolve(syms[i])) all_reg = 0;
    }
    ok("all 13 ordinals + 13 names registered", all_reg);

    char path[128];
    snprintf(path, sizeof path, "/tmp/smack_selftest_%d.smk", (int)getpid());
    ok("synthetic SMK2 written", write_synthetic_smk(path));

    uint32_t name_va = hle_guest_strdup(path);
    uint32_t bad_va = hle_guest_strdup("/tmp/does_not_exist_smk_99999.smk");
    ok("SmackOpen missing returns NULL", call_cdecl("smackw32.dll#22", 3, (uint32_t[]){ bad_va, 0xFE000u, 0xFFFFFFFFu }) == 0);

    uint32_t smk_va = call_cdecl("smackw32.dll#22", 3, (uint32_t[]){ name_va, 0xFE000u, 0xFFFFFFFFu });
    ok("SmackOpen succeeds", smk_va != 0);
    if (!smk_va) { unlink(path); return 1; }

    uint8_t *smk = (uint8_t *)hle_ptr(smk_va);
    ok("Smack struct Width/Height/Frames/MSPerFrame",
       *(uint32_t *)(smk + 0x04) == 8u &&
       *(uint32_t *)(smk + 0x08) == 8u &&
       *(uint32_t *)(smk + 0x0C) == 3u &&
       *(uint32_t *)(smk + 0x10) == 40u);
    ok("Smack FrameNum==0 and preloaded NewPalette==1",
       *(uint32_t *)(smk + 0x370) == 0u && *(uint32_t *)(smk + 0x68) == 1u);
    /* Verify 6-bit VGA values at +0x6C (NOT shifted to 8-bit!) */
    const uint8_t *pal6 = smk + 0x6C;
    ok("Smack Palette is 6-bit VGA (0..63)",
       pal6[0] == 0 && pal6[1] == 0 && pal6[2] == 0 &&
       pal6[3] == 63 && pal6[4] == 0 && pal6[5] == 0 &&
       pal6[6] == 0 && pal6[7] == 63 && pal6[8] == 0 &&
       pal6[12] == 32 && pal6[13] == 32 && pal6[14] == 32);

    uint32_t buf_va = call_cdecl("smackw32.dll#8", 6, (uint32_t[]){ 0, 0, 8, 8, 16, 16 });
    ok("SmackBufferOpen succeeds", buf_va != 0);
    uint8_t *buf = (uint8_t *)hle_ptr(buf_va);
    ok("SmackBuf offsets & fields",
       buf[0] == 0 &&
       *(uint32_t *)(buf + 0x10) == 8u &&
       *(uint32_t *)(buf + 0x14) == 8u &&
       *(uint32_t *)(buf + 0x28) == 256u &&
       *(uint32_t *)(buf + 0x2C) == 256u &&
       *(uint32_t *)(buf + 0x438) == 0u &&
       *(uint32_t *)(buf + 0x43C) != 0u);
    ok("SmackBufferFocused==1", call_cdecl("smackw32.dll#9", 1, (uint32_t[]){ buf_va }) == 1u);
    ok("SmackBufferSetPalette==256", call_cdecl("smackw32.dll#10", 1, (uint32_t[]){ buf_va }) == 256u);

    /* Apply palette and bind buffer */
    call_cdecl("smackw32.dll#7", 3, (uint32_t[]){ buf_va, smk_va + 0x6C, 0 });
    const uint8_t *bq = buf + 0x38; /* RGBQUAD[256] */
    ok("SmackBufferNewPalette RGBQUAD (v<<2)|(v>>4)",
       bq[1*4 + 2] == 255 && bq[1*4 + 1] == 0 && bq[1*4 + 0] == 0 &&
       bq[2*4 + 2] == 0   && bq[2*4 + 1] == 255 && bq[2*4 + 0] == 0 &&
       bq[3*4 + 2] == 0   && bq[3*4 + 1] == 0 && bq[3*4 + 0] == 255 &&
       bq[4*4 + 2] == 130 && bq[4*4 + 1] == 130 && bq[4*4 + 0] == 130);

    uint32_t px_va = *(uint32_t *)(buf + 0x43C);
    call_cdecl("smackw32.dll#28", 7, (uint32_t[]){ smk_va, 0, 0, 8, 8, px_va, 0 });

    /* Frame 0: SmackWait==0 before first frame, decode frame 0 */
    ok("SmackWait frame 0 == 0", call_cdecl("smackw32.dll#32", 1, (uint32_t[]){ smk_va }) == 0u);
    ok("SmackDoFrame 0 == 0", call_cdecl("smackw32.dll#17", 1, (uint32_t[]){ smk_va }) == 0u);

    const uint8_t *px = (const uint8_t *)hle_ptr(px_va);
    /* Check blk 0 (0..3, 0..3): SOLID(1) */
    int blk0_ok = 1;
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) if (px[y * 8 + x] != 1) blk0_ok = 0;
    ok("Frame 0 blk 0 SOLID", blk0_ok);

    /* Check blk 1 (4..7, 0..3): MONO(c0=2, c1=3, mask=0x5A5A) */
    int blk1_ok = 1;
    uint16_t mask = 0x5A5Au;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            uint8_t exp = (mask & 1u) ? 3u : 2u;
            if (px[y * 8 + (4 + x)] != exp) blk1_ok = 0;
            mask >>= 1;
        }
    }
    ok("Frame 0 blk 1 MONO", blk1_ok);

    /* Check blk 2 (0..3, 4..7): FULL + MRU escape cache */
    const uint8_t exp_full[4][4] = {
        { 5, 6, 7, 8 }, /* row 0 */
        { 5, 6, 7, 8 }, /* row 1 (via esc1!) */
        { 7, 8, 5, 6 }, /* row 2 (hi via esc0!) */
        { 7, 8, 5, 6 }  /* row 3 */
    };
    int blk2_ok = 1;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            if (px[(4 + y) * 8 + x] != exp_full[y][x]) blk2_ok = 0;
    ok("Frame 0 blk 2 FULL + MRU cache", blk2_ok);

    /* Blit 8x8 -> 16x16 window surface */
    call_cdecl("smackw32.dll#1", 8, (uint32_t[]){ buf_va, 0, 0, 0, 0, 0, 8, 8 });
    ok("SmackBufferBlit touched window", g_win_touches >= 1);
    ok("SmackBufferBlit scaled red top-left",
       (g_win_fb[0] & 0xFFFFFFu) == 0xFF0000u && (g_win_fb[7 * 16 + 7] & 0xFFFFFFu) == 0xFF0000u);
    ok("SmackBufferBlit scaled MONO pixel",
       (g_win_fb[0 * 16 + 8] & 0xFFFFFFu) == 0x00FF00u && (g_win_fb[0 * 16 + 10] & 0xFFFFFFu) == 0x0000FFu);

    /* Check decoded Track 0 (Huffman DPCM 8-bit mono) and Track 1 (raw 16-bit stereo) */
    const int16_t exp_dpcm[6] = { 0, 2560, 5120, 3840, 6400, 5120 };
    ok("Track 0 DPCM audio count & exact samples",
       g_dpcm_rate == 11025 && g_dpcm_ch == 1 && g_dpcm_n == 6 &&
       memcmp(g_dpcm_out, exp_dpcm, sizeof exp_dpcm) == 0);
    const int16_t exp_raw[4] = { 1000, -1000, 2500, -2500 };
    ok("Track 1 raw 16-bit stereo PCM exact samples",
       g_raw_rate == 22050 && g_raw_ch == 2 && g_raw_n == 4 &&
       memcmp(g_raw_out, exp_raw, sizeof exp_raw) == 0);

    /* Advance to Frame 1: check FrameNum==1, NewPalette==0, SmackWait paces ~40ms */
    call_cdecl("smackw32.dll#21", 1, (uint32_t[]){ smk_va });
    ok("Frame 1: FrameNum==1, NewPalette==0",
       *(uint32_t *)(smk + 0x370) == 1u && *(uint32_t *)(smk + 0x68) == 0u);
    uint32_t t0 = hle_ticks_ms();
    int waited = 0;
    while (call_cdecl("smackw32.dll#32", 1, (uint32_t[]){ smk_va }) != 0u) {
        waited++;
        if (hle_ticks_ms() - t0 > 1000u) break;
    }
    uint32_t dt = hle_ticks_ms() - t0;
    ok("SmackWait paced frame 1 (~40ms)", waited >= 1 && dt >= 30u && dt < 500u);

    /* Decode Frame 1: VOID preserves blk 0..2, SOLID(4) updates blk 3 */
    ok("SmackDoFrame 1 == 0", call_cdecl("smackw32.dll#17", 1, (uint32_t[]){ smk_va }) == 0u);
    ok("Frame 1 VOID preserved blk 0 & blk 2", px[0] == 1 && px[4 * 8 + 0] == 5 && px[6 * 8 + 0] == 7);
    ok("Frame 1 SOLID updated blk 3 to index 4", px[4 * 8 + 4] == 4 && px[7 * 8 + 7] == 4);

    /* Advance to Frame 2: check delta palette copy-from-old (0x40) + end detection */
    call_cdecl("smackw32.dll#21", 1, (uint32_t[]){ smk_va });
    ok("Frame 2: FrameNum==2, (Frames-FrameNum)==1, NewPalette==1",
       *(uint32_t *)(smk + 0x370) == 2u &&
       (*(uint32_t *)(smk + 0x0C) - *(uint32_t *)(smk + 0x370)) == 1u &&
       *(uint32_t *)(smk + 0x68) == 1u);
    /* Entry 1 was copied from old entry 3 (0, 0, 63) */
    ok("Frame 2 delta palette 0x40 copy",
       pal6[3] == 0 && pal6[4] == 0 && pal6[5] == 63);
    call_cdecl("smackw32.dll#15", 4, (uint32_t[]){ smk_va, buf_va + 0x38, 256, 0 }); /* SmackColorRemap */
    ok("SmackDoFrame 2 == 0", call_cdecl("smackw32.dll#17", 1, (uint32_t[]){ smk_va }) == 0u);

    /* Clean close */
    call_cdecl("smackw32.dll#3", 1, (uint32_t[]){ buf_va });
    call_cdecl("smackw32.dll#14", 1, (uint32_t[]){ smk_va });
    hle_free(hle_ptr(name_va));
    hle_free(hle_ptr(bad_va));
    unlink(path);

    printf(fails ? "smack_selftest: %d FAILED\n" : "smack_selftest: ok\n", fails);
    return fails != 0;
}
