/*
 * smack.c - Clean-room pure-C Smacker (SMK2 / SMK4) video + audio decoder and
 * SMACKW32.DLL 13-ordinal __cdecl shim layer for win32hle.
 *
 * All 13 SMACKW32.DLL (1995/1996) exports imported by HELLBEND.EXE are
 * undecorated __cdecl (caller cleans stack), so every shim returns with
 * RET(val, 0).
 *
 * Zero external dependencies: decodes 104-byte SMK2/SMK4 header, FrameSizes,
 * FrameTypes, 4 big 16-bit Huffman trees (MMap, MClr, Full, Type) with 3-entry
 * MRU escape caches, delta/RLE 6-bit VGA palette chunks, 4x4 video blocks
 * (MONO, FULL, VOID, SOLID; plus SMK4 2x1/2x2 modes), and Tracks 0..6 audio
 * (Smacker Huffman DPCM 8/16-bit mono/stereo and raw PCM) into
 * hle_audio_stream_*.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "win32hle.h"

/* ---- Guest-visible struct layouts (verified against HELLBEND.EXE) ---- */

#define SMACK_MAGIC    0x534D4B32u
#define SMACKBUF_MAGIC 0x534D4B42u

#define SMACKTRACK1     0x00002000u
#define SMACKTRACKS     0x000FE000u
#define SMACKFILEHANDLE 0x01000000u

#define SMK_AUD_BINKAUD 0x04000000u
#define SMK_AUD_USEDCT  0x08000000u
#define SMK_AUD_STEREO  0x10000000u
#define SMK_AUD_16BITS  0x20000000u
#define SMK_AUD_PRESENT 0x40000000u
#define SMK_AUD_PACKED  0x80000000u

typedef struct {
    uint32_t Version;              /* +0x000 */
    uint32_t Width;                /* +0x004 */
    uint32_t Height;               /* +0x008 */
    uint32_t Frames;               /* +0x00C */
    uint32_t MSPerFrame;           /* +0x010 */
    uint32_t SmackerType;          /* +0x014 */
    uint32_t LargestInTrack[7];    /* +0x018..+0x033 */
    uint32_t tablesize;            /* +0x034 */
    uint32_t codesize;             /* +0x038 */
    uint32_t absize;               /* +0x03C */
    uint32_t detailsize;           /* +0x040 */
    uint32_t typesize;             /* +0x044 */
    uint32_t TrackType[7];         /* +0x048..+0x063 */
    uint32_t Extra;                /* +0x064 */
    uint32_t NewPalette;           /* +0x068 */
    uint8_t  Palette[768];         /* +0x06C..+0x36B: 6-bit VGA RGB (0..63)! */
    uint32_t PalType;              /* +0x36C */
    uint32_t FrameNum;             /* +0x370: 0-based */
    uint32_t FrameSize;            /* +0x374 */
    uint32_t SndSize;              /* +0x378 */
    uint32_t LastRectx;            /* +0x37C */
    uint32_t LastRecty;            /* +0x380 */
    uint32_t LastRectw;            /* +0x384 */
    uint32_t LastRecth;            /* +0x388 */
    uint32_t OpenFlags;            /* +0x38C */
    uint32_t LeftOfs;              /* +0x390 */
    uint32_t TopOfs;               /* +0x394 */
    uint32_t LargestFrameSize;     /* +0x398 */
    uint32_t Highest1SecRate;      /* +0x39C */
    uint32_t Highest1SecFrame;     /* +0x3A0 */
    uint32_t ReadError;            /* +0x3A4 */
    uint32_t addr32;               /* +0x3A8 */
    /* Host slot identifier (32-bit/64-bit safe, no host pointers in guest RAM) */
    uint32_t magic;                /* +0x3AC */
    uint32_t slot;                 /* +0x3B0 */
} smk_guest_t;

typedef struct {
    uint32_t Reversed;             /* +0x000 (byte at +0x00: 0=top-down, 1=bottom-up) */
    uint32_t SurfaceType;          /* +0x004 */
    uint32_t BlitType;             /* +0x008 */
    uint32_t FullBlitType;         /* +0x00C */
    uint32_t Width;                /* +0x010 */
    uint32_t Height;               /* +0x014 */
    uint32_t Zoomed;               /* +0x018 */
    uint32_t ZWidth;               /* +0x01C */
    uint32_t ZHeight;              /* +0x020 */
    uint32_t DispColors;           /* +0x024 */
    uint32_t PalColorsInUse;       /* +0x028 */
    uint32_t MaxPalColors;         /* +0x02C */
    uint32_t StartPalColor;        /* +0x030 */
    uint32_t EndPalColor;          /* +0x034 */
    uint8_t  Palette[1024];        /* +0x038..+0x437: RGBQUAD[256] (B, G, R, 0) */
    uint32_t PalType;              /* +0x438 */
    uint32_t Buffer;               /* +0x43C: guest VA of W*H 8-bit pixels */
    uint32_t BufferPitch;          /* +0x440 */
    uint32_t hwnd;                 /* +0x444 */
    uint32_t magic;                /* +0x448 */
} smkbuf_guest_t;

_Static_assert(offsetof(smk_guest_t, Width) == 0x004, "Smack.Width offset");
_Static_assert(offsetof(smk_guest_t, Height) == 0x008, "Smack.Height offset");
_Static_assert(offsetof(smk_guest_t, Frames) == 0x00C, "Smack.Frames offset");
_Static_assert(offsetof(smk_guest_t, MSPerFrame) == 0x010, "Smack.MSPerFrame offset");
_Static_assert(offsetof(smk_guest_t, NewPalette) == 0x068, "Smack.NewPalette offset");
_Static_assert(offsetof(smk_guest_t, Palette) == 0x06C, "Smack.Palette offset");
_Static_assert(offsetof(smk_guest_t, FrameNum) == 0x370, "Smack.FrameNum offset");

_Static_assert(offsetof(smkbuf_guest_t, Reversed) == 0x000, "SmackBuf.Reversed offset");
_Static_assert(offsetof(smkbuf_guest_t, Width) == 0x010, "SmackBuf.Width offset");
_Static_assert(offsetof(smkbuf_guest_t, Height) == 0x014, "SmackBuf.Height offset");
_Static_assert(offsetof(smkbuf_guest_t, PalColorsInUse) == 0x028, "SmackBuf.PalColorsInUse offset");
_Static_assert(offsetof(smkbuf_guest_t, MaxPalColors) == 0x02C, "SmackBuf.MaxPalColors offset");
_Static_assert(offsetof(smkbuf_guest_t, Palette) == 0x038, "SmackBuf.Palette offset");
_Static_assert(offsetof(smkbuf_guest_t, PalType) == 0x438, "SmackBuf.PalType offset");
_Static_assert(offsetof(smkbuf_guest_t, Buffer) == 0x43C, "SmackBuf.Buffer offset");

/* ---- Little-endian read helpers ---- */

static inline uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline int32_t rd_i32(const uint8_t *p) { return (int32_t)rd_u32(p); }

/* ---- LSB-first bitstream reader ---- */

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    uint32_t bits;
    int cnt;
    int eof;
} smk_br_t;

static inline void br_init(smk_br_t *br, const uint8_t *buf, size_t len) {
    br->buf = buf;
    br->len = len;
    br->pos = 0;
    br->bits = 0;
    br->cnt = 0;
    br->eof = 0;
}

static inline void br_fill(smk_br_t *br) {
    while (br->cnt <= 24) {
        if (br->pos < br->len) {
            br->bits |= (uint32_t)br->buf[br->pos++] << br->cnt;
            br->cnt += 8;
        } else {
            break;
        }
    }
}

static inline uint32_t br_bit(smk_br_t *br) {
    if (br->cnt == 0) {
        if (br->pos < br->len) {
            br->bits = br->buf[br->pos++];
            br->cnt = 8;
        } else {
            br->eof = 1;
            return 0;
        }
    }
    uint32_t v = br->bits & 1u;
    br->bits >>= 1;
    br->cnt--;
    return v;
}

static inline uint32_t br_bits(smk_br_t *br, int n) {
    if (n <= 0) return 0;
    if (br->cnt < n) br_fill(br);
    if (br->cnt < n) {
        br->eof = 1;
        uint32_t v = br->bits;
        br->bits = 0;
        br->cnt = 0;
        return v;
    }
    uint32_t v = br->bits & ((1u << n) - 1u);
    br->bits >>= n;
    br->cnt -= n;
    return v;
}

/* ---- 8-bit Huffman tree (for big-tree headers and audio chunks) ---- */

#define HUFF8_MAX_NODES 1024

typedef struct {
    int16_t left[HUFF8_MAX_NODES];   /* < 0: leaf (value = val[node]) */
    int16_t right[HUFF8_MAX_NODES];
    uint8_t val[HUFF8_MAX_NODES];
    int count;
    int valid;
} huff8_t;

static int huff8_parse_node(huff8_t *t, smk_br_t *br, int depth) {
    if (br->eof || t->count >= HUFF8_MAX_NODES || depth > 64) return -1;
    int idx = t->count++;
    if (br_bit(br)) {
        int l = huff8_parse_node(t, br, depth + 1);
        if (l < 0) return -1;
        int r = huff8_parse_node(t, br, depth + 1);
        if (r < 0) return -1;
        t->left[idx] = (int16_t)l;
        t->right[idx] = (int16_t)r;
    } else {
        t->left[idx] = -1;
        t->right[idx] = -1;
        t->val[idx] = (uint8_t)br_bits(br, 8);
    }
    return idx;
}

static int huff8_build(huff8_t *t, smk_br_t *br) {
    t->count = 0;
    t->valid = 0;
    if (!br_bit(br)) {
        /* Empty tree: single leaf returning 0 */
        t->count = 1;
        t->left[0] = -1;
        t->right[0] = -1;
        t->val[0] = 0;
        t->valid = 1;
        return 1;
    }
    if (huff8_parse_node(t, br, 0) < 0) return 0;
    (void)br_bit(br); /* trailing end-of-tree bit (0) */
    t->valid = 1;
    return 1;
}

static inline uint8_t huff8_decode(const huff8_t *t, smk_br_t *br) {
    int idx = 0;
    while (t->left[idx] >= 0) {
        idx = br_bit(br) ? t->right[idx] : t->left[idx];
    }
    return t->val[idx];
}

/* ---- 16-bit Big Huffman tree with 3-entry MRU escape cache ---- */

typedef struct {
    int32_t left;     /* < 0: leaf node */
    int32_t right;
    uint16_t val;
    uint16_t pad;
} big_node_t;

typedef struct {
    big_node_t *nodes;
    int count;
    int cap;
    int32_t rec[3];   /* node indices of the 3 dynamic MRU escape leaves */
    uint16_t last[3];
} big_tree_t;

static void big_tree_free(big_tree_t *t) {
    free(t->nodes);
    memset(t, 0, sizeof *t);
    t->rec[0] = t->rec[1] = t->rec[2] = -1;
}

static int big_tree_reserve(big_tree_t *t, int need) {
    if (need <= t->cap) return 1;
    int ncap = t->cap ? t->cap * 2 : 1024;
    while (ncap < need) {
        if (ncap > (1 << 22)) return 0;
        ncap *= 2;
    }
    big_node_t *p = (big_node_t *)realloc(t->nodes, (size_t)ncap * sizeof *p);
    if (!p) return 0;
    t->nodes = p;
    t->cap = ncap;
    return 1;
}

typedef struct {
    big_tree_t *t;
    smk_br_t *br;
    const huff8_t *lo;
    const huff8_t *hi;
    uint16_t esc[3];
    int err;
} big_build_ctx_t;

static int32_t big_tree_parse_node(big_build_ctx_t *ctx, int depth) {
    if (ctx->err || ctx->br->eof || depth > 256) { ctx->err = 1; return -1; }
    if (!big_tree_reserve(ctx->t, ctx->t->count + 1)) { ctx->err = 1; return -1; }
    int32_t idx = ctx->t->count++;
    if (br_bit(ctx->br)) {
        int32_t l = big_tree_parse_node(ctx, depth + 1);
        if (l < 0) return -1;
        int32_t r = big_tree_parse_node(ctx, depth + 1);
        if (r < 0) return -1;
        ctx->t->nodes[idx].left = l;
        ctx->t->nodes[idx].right = r;
        ctx->t->nodes[idx].val = 0;
    } else {
        uint8_t lo = huff8_decode(ctx->lo, ctx->br);
        uint8_t hi = huff8_decode(ctx->hi, ctx->br);
        uint16_t v = (uint16_t)((uint16_t)lo | ((uint16_t)hi << 8));
        ctx->t->nodes[idx].left = -1;
        ctx->t->nodes[idx].right = -1;
        ctx->t->nodes[idx].val = v;
        if (v == ctx->esc[0]) {
            ctx->t->rec[0] = idx;
            ctx->t->nodes[idx].val = 0;
        } else if (v == ctx->esc[1]) {
            ctx->t->rec[1] = idx;
            ctx->t->nodes[idx].val = 0;
        } else if (v == ctx->esc[2]) {
            ctx->t->rec[2] = idx;
            ctx->t->nodes[idx].val = 0;
        }
    }
    return idx;
}

static int big_tree_build(big_tree_t *t, smk_br_t *br, uint32_t size_hint) {
    memset(t, 0, sizeof *t);
    t->rec[0] = t->rec[1] = t->rec[2] = -1;
    if (!br_bit(br)) {
        /* Empty tree */
        if (!big_tree_reserve(t, 1)) return 0;
        t->count = 1;
        t->nodes[0].left = -1;
        t->nodes[0].right = -1;
        t->nodes[0].val = 0;
        return 1;
    }
    huff8_t lo, hi;
    if (!huff8_build(&lo, br)) return 0;
    if (!huff8_build(&hi, br)) return 0;
    uint16_t esc[3];
    esc[0] = (uint16_t)br_bits(br, 16);
    esc[1] = (uint16_t)br_bits(br, 16);
    esc[2] = (uint16_t)br_bits(br, 16);
    if (size_hint > 0 && size_hint < (1u << 22)) {
        int pre = (int)(size_hint / 4u) + 256;
        (void)big_tree_reserve(t, pre);
    }
    big_build_ctx_t ctx = { t, br, &lo, &hi, { esc[0], esc[1], esc[2] }, 0 };
    if (big_tree_parse_node(&ctx, 0) < 0 || ctx.err) {
        big_tree_free(t);
        return 0;
    }
    (void)br_bit(br); /* trailing end-of-tree bit (0) */
    return 1;
}

static void big_tree_reset(big_tree_t *t) {
    t->last[0] = t->last[1] = t->last[2] = 0;
    if (!t->nodes) return;
    for (int k = 0; k < 3; k++) {
        if (t->rec[k] >= 0 && t->rec[k] < t->count)
            t->nodes[t->rec[k]].val = 0;
    }
}

static inline uint16_t big_tree_decode(big_tree_t *t, smk_br_t *br) {
    if (!t->nodes || t->count <= 0) return 0;
    int32_t idx = 0;
    const big_node_t *nodes = t->nodes;
    while (nodes[idx].left >= 0) {
        idx = br_bit(br) ? nodes[idx].right : nodes[idx].left;
    }
    uint16_t v = nodes[idx].val;
    if (v != t->last[0]) {
        t->last[2] = t->last[1];
        t->last[1] = t->last[0];
        t->last[0] = v;
        if (t->rec[0] >= 0) t->nodes[t->rec[0]].val = t->last[0];
        if (t->rec[1] >= 0) t->nodes[t->rec[1]].val = t->last[1];
        if (t->rec[2] >= 0) t->nodes[t->rec[2]].val = t->last[2];
    }
    return v;
}

/* ---- Smacker block run-length table ---- */

static const uint16_t smk_sizetab[64] = {
       1,    2,    3,    4,    5,    6,    7,    8,
       9,   10,   11,   12,   13,   14,   15,   16,
      17,   18,   19,   20,   21,   22,   23,   24,
      25,   26,   27,   28,   29,   30,   31,   32,
      33,   34,   35,   36,   37,   38,   39,   40,
      41,   42,   43,   44,   45,   46,   47,   48,
      49,   50,   51,   52,   53,   54,   55,   56,
      57,   58,   59,  128,  256,  512, 1024, 2048
};

/* ---- Host decoder instance table ---- */

#define MAX_SMK 16

typedef struct {
    int used;
    int is_smk4;
    int fd;
    int own_fd;
    int64_t base_off;
    uint32_t width, height;
    uint32_t frames;            /* header Frames */
    uint32_t stored_frames;     /* Frames + (Flags & 1) */
    uint32_t flags;             /* header Flags */
    uint32_t open_flags;        /* SmackOpen flags */
    uint64_t ns_per_frame;
    uint32_t audio_rate[7];
    uint32_t audio_size[7];
    int astream[7];             /* hle_audio_stream_* ids, or -1 */
    uint32_t *frame_sizes;
    uint8_t  *frame_types;
    int64_t  *frame_offsets;
    big_tree_t mmap_tree;
    big_tree_t mclr_tree;
    big_tree_t full_tree;
    big_tree_t type_tree;
    uint8_t  *fb;               /* internal width * height 8-bit frame buffer */
    uint8_t  *chunk_buf;
    size_t    chunk_cap;
    int16_t  *pcm_buf;
    size_t    pcm_cap;          /* capacity in int16_t elements */
    uint8_t   pal6[768];        /* current 6-bit VGA palette */
    int       pal_decoded_frame;
    size_t    pal_chunk_len;
    /* SmackToBuffer target */
    uint32_t  to_left, to_top, to_pitch, to_height, to_buf_va, to_flags;
    /* Timing */
    int       started;
    uint64_t  start_ns;
    uint64_t  loop_base_frames;
    /* Pointer back to guest struct VA */
    uint32_t  guest_va;
} smk_state_t;

static smk_state_t g_smk[MAX_SMK];

static smk_state_t *smk_from_guest(uint32_t va, smk_guest_t **gout) {
    if (!va) return NULL;
    smk_guest_t *g = (smk_guest_t *)hle_ptr(va);
    if (!g || g->magic != SMACK_MAGIC || g->slot >= MAX_SMK) return NULL;
    smk_state_t *s = &g_smk[g->slot];
    if (!s->used || s->guest_va != va) return NULL;
    if (gout) *gout = g;
    return s;
}

static int read_exact_at(int fd, int64_t off, void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, (off_t)(off + (int64_t)got));
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

static uint8_t *ensure_chunk(smk_state_t *s, size_t sz) {
    if (sz == 0) return s->chunk_buf;
    if (sz > s->chunk_cap) {
        size_t ncap = sz < 65536u ? 65536u : sz;
        uint8_t *p = (uint8_t *)realloc(s->chunk_buf, ncap);
        if (!p) return NULL;
        s->chunk_buf = p;
        s->chunk_cap = ncap;
    }
    return s->chunk_buf;
}

static int16_t *ensure_pcm(smk_state_t *s, size_t samples) {
    if (samples == 0) return s->pcm_buf;
    if (samples > s->pcm_cap) {
        size_t ncap = samples < 16384u ? 16384u : samples;
        int16_t *p = (int16_t *)realloc(s->pcm_buf, ncap * sizeof(int16_t));
        if (!p) return NULL;
        s->pcm_buf = p;
        s->pcm_cap = ncap;
    }
    return s->pcm_buf;
}

/* ---- Palette chunk decoder (stores 6-bit VGA 0..63 into s->pal6 & g->Palette) ---- */

static size_t decode_palette_chunk(smk_state_t *s, smk_guest_t *g, const uint8_t *data, size_t avail) {
    if (avail < 1) return 0;
    size_t plen = (size_t)data[0] * 4u;
    if (plen == 0) return 0;
    if (plen > avail) plen = avail;
    uint8_t old_pal[768];
    memcpy(old_pal, s->pal6, 768);
    uint8_t *dst = s->pal6;
    const uint8_t *p = data + 1;
    const uint8_t *end = data + plen;
    int idx = 0;
    while (idx < 256 && p < end) {
        uint8_t b = *p++;
        if (b & 0x80u) {
            int n = (int)(b & 0x7Fu) + 1;
            if (idx + n > 256) n = 256 - idx;
            memcpy(dst + idx * 3, old_pal + idx * 3, (size_t)n * 3u);
            idx += n;
        } else if (b & 0x40u) {
            if (p >= end) break;
            int n = (int)(b & 0x3Fu) + 1;
            int src = *p++;
            for (int k = 0; k < n && idx < 256; k++, idx++) {
                int si = (src + k) & 255;
                dst[idx * 3 + 0] = old_pal[si * 3 + 0];
                dst[idx * 3 + 1] = old_pal[si * 3 + 1];
                dst[idx * 3 + 2] = old_pal[si * 3 + 2];
            }
        } else {
            if (p + 2 > end) break;
            dst[idx * 3 + 0] = b & 0x3Fu;
            dst[idx * 3 + 1] = (*p++) & 0x3Fu;
            dst[idx * 3 + 2] = (*p++) & 0x3Fu;
            idx++;
        }
    }
    if (g) {
        memcpy(g->Palette, s->pal6, 768);
        g->NewPalette = 1;
    }
    return plen;
}

static void preload_frame_palette(smk_state_t *s, smk_guest_t *g, uint32_t fidx) {
    if (fidx >= s->stored_frames) {
        if (g) g->NewPalette = 0;
        s->pal_decoded_frame = (int)fidx;
        s->pal_chunk_len = 0;
        return;
    }
    uint8_t ftype = s->frame_types[fidx];
    if (!(ftype & 1u)) {
        if (g) g->NewPalette = 0;
        s->pal_decoded_frame = (int)fidx;
        s->pal_chunk_len = 0;
        return;
    }
    uint32_t fsz = s->frame_sizes[fidx] & ~3u;
    if (fsz < 1) {
        if (g) g->NewPalette = 0;
        s->pal_decoded_frame = (int)fidx;
        s->pal_chunk_len = 0;
        return;
    }
    uint8_t hdr_byte = 0;
    if (!read_exact_at(s->fd, s->frame_offsets[fidx], &hdr_byte, 1)) {
        if (g) g->NewPalette = 0;
        return;
    }
    size_t plen = (size_t)hdr_byte * 4u;
    if (plen > fsz) plen = fsz;
    uint8_t pbuf[1024];
    if (plen > sizeof pbuf) plen = sizeof pbuf;
    if (plen > 0 && read_exact_at(s->fd, s->frame_offsets[fidx], pbuf, plen)) {
        s->pal_chunk_len = decode_palette_chunk(s, g, pbuf, plen);
    } else {
        if (g) g->NewPalette = 0;
        s->pal_chunk_len = 0;
    }
    s->pal_decoded_frame = (int)fidx;
}

/* ---- Audio chunk decoder (Smacker Huffman DPCM + uncompressed PCM) ---- */

static void push_track_pcm(smk_state_t *s, int track, int rate, int ch, const int16_t *pcm, int frames) {
    if (frames <= 0 || rate <= 0) return;
    if (s->astream[track] >= 0) {
        hle_audio_stream_push(s->astream[track], pcm, frames);
    } else if (hle_audio_stream_tap) {
        hle_audio_stream_tap(-1, rate, ch, pcm, frames);
    }
}

static void decode_audio_chunk(smk_state_t *s, int track, const uint8_t *data, size_t chunk_sz) {
    uint32_t ar = s->audio_rate[track];
    int rate = (int)(ar & 0x00FFFFFFu);
    if (!(ar & SMK_AUD_PRESENT) || rate <= 0 || chunk_sz <= 4) return;
    if (ar & (SMK_AUD_BINKAUD | SMK_AUD_USEDCT)) return; /* unsupported Bink-in-SMK4 audio */

    int hdr_stereo = (ar & SMK_AUD_STEREO) != 0;
    int hdr_16bit  = (ar & SMK_AUD_16BITS) != 0;
    int is_packed  = (ar & SMK_AUD_PACKED) != 0;

    /* Lazily open audio stream if not opened yet and track enabled by open_flags */
    int want_track = ((s->open_flags & (SMACKTRACK1 << track)) != 0);
    if (!want_track) return;
    if (s->astream[track] < 0) {
        s->astream[track] = hle_audio_stream_open(rate, hdr_stereo ? 2 : 1);
    }

    if (!is_packed) {
        /* Raw uncompressed PCM follows the 4-byte chunk_size */
        const uint8_t *raw = data + 4;
        size_t raw_bytes = chunk_sz - 4;
        int ch = hdr_stereo ? 2 : 1;
        size_t bytes_per_frame = (size_t)ch * (hdr_16bit ? 2u : 1u);
        size_t nframes = raw_bytes / bytes_per_frame;
        if (nframes == 0) return;
        int16_t *pcm = ensure_pcm(s, nframes * (size_t)ch);
        if (!pcm) return;
        if (hdr_16bit) {
            for (size_t i = 0; i < nframes * (size_t)ch; i++) {
                pcm[i] = (int16_t)((uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8));
            }
        } else {
            for (size_t i = 0; i < nframes * (size_t)ch; i++) {
                pcm[i] = (int16_t)(((int)raw[i] - 128) << 8);
            }
        }
        push_track_pcm(s, track, rate, ch, pcm, (int)nframes);
        return;
    }

    /* Compressed Smacker Huffman DPCM */
    if (chunk_sz <= 8) return;
    uint32_t unpacked_bytes = rd_u32(data + 4);
    if (unpacked_bytes == 0 || unpacked_bytes > (16u << 20)) return;

    smk_br_t br;
    br_init(&br, data + 8, chunk_sz - 8);
    if (!br_bit(&br)) return; /* data_present == 0 */
    int stereo = (int)br_bit(&br);
    int bits16 = (int)br_bit(&br);
    int ch = stereo ? 2 : 1;
    int ntrees = ch * (bits16 ? 2 : 1);

    huff8_t trees[4];
    for (int i = 0; i < ntrees; i++) {
        if (!huff8_build(&trees[i], &br)) return;
    }

    size_t bytes_per_frame = (size_t)ch * (bits16 ? 2u : 1u);
    size_t nframes = unpacked_bytes / bytes_per_frame;
    if (nframes == 0) return;
    int16_t *pcm = ensure_pcm(s, nframes * (size_t)ch);
    if (!pcm) return;

    int32_t pred[2] = { 0, 0 };
    if (bits16) {
        /* Initial 16-bit predictors: Right first (if stereo), then Left; high byte then low byte */
        for (int c = stereo; c >= 0; c--) {
            uint32_t hi = br_bits(&br, 8);
            uint32_t lo = br_bits(&br, 8);
            pred[c] = (int16_t)((hi << 8) | lo);
        }
        pcm[0] = (int16_t)pred[0];
        if (stereo) pcm[1] = (int16_t)pred[1];
        for (size_t f = 1; f < nframes; f++) {
            for (int c = 0; c < ch; c++) {
                uint8_t lo = huff8_decode(&trees[c * 2 + 0], &br);
                uint8_t hi = huff8_decode(&trees[c * 2 + 1], &br);
                int16_t delta = (int16_t)((uint16_t)lo | ((uint16_t)hi << 8));
                pred[c] = (int16_t)((uint16_t)pred[c] + (uint16_t)delta);
                pcm[f * (size_t)ch + (size_t)c] = (int16_t)pred[c];
            }
        }
    } else {
        /* Initial 8-bit unsigned predictors: Right first (if stereo), then Left */
        for (int c = stereo; c >= 0; c--) {
            pred[c] = (int32_t)(br_bits(&br, 8) & 0xFFu);
        }
        pcm[0] = (int16_t)((pred[0] - 128) << 8);
        if (stereo) pcm[1] = (int16_t)((pred[1] - 128) << 8);
        for (size_t f = 1; f < nframes; f++) {
            for (int c = 0; c < ch; c++) {
                uint8_t delta = huff8_decode(&trees[c], &br);
                pred[c] = (pred[c] + (int32_t)delta) & 0xFF;
                pcm[f * (size_t)ch + (size_t)c] = (int16_t)((pred[c] - 128) << 8);
            }
        }
    }
    push_track_pcm(s, track, rate, ch, pcm, (int)nframes);
}

/* ---- Video chunk decoder (4x4 blocks: MONO, FULL, VOID, SOLID) ---- */

static void decode_video_chunk(smk_state_t *s, const uint8_t *data, size_t len) {
    if (!data || len == 0 || !s->fb) return;

    int y_double = (s->flags & 4u) != 0;
    int y_inter  = (s->flags & 2u) != 0;
    int y_step   = (y_double || y_inter) ? 2 : 1;
    uint32_t w   = s->width;
    uint32_t h   = s->height;
    uint32_t bw  = w / 4u;
    uint32_t bh  = (h / (uint32_t)y_step) / 4u;
    if (bw == 0 || bh == 0) return;
    uint32_t total = bw * bh;
    size_t row_stride = (size_t)w * (size_t)y_step;

    big_tree_reset(&s->mmap_tree);
    big_tree_reset(&s->mclr_tree);
    big_tree_reset(&s->full_tree);
    big_tree_reset(&s->type_tree);

    smk_br_t br;
    br_init(&br, data, len);

    uint32_t blk = 0;
    while (blk < total && !br.eof) {
        uint16_t tc = big_tree_decode(&s->type_tree, &br);
        int btype = tc & 3;
        int run = smk_sizetab[(tc >> 2) & 0x3F];
        uint8_t bdata = (uint8_t)(tc >> 8);

        switch (btype) {
        case 0: /* SMK_BLK_MONO: 2-color 4x4 bitmask */
            for (int r = 0; r < run && blk < total; r++, blk++) {
                uint16_t clr = big_tree_decode(&s->mclr_tree, &br);
                uint16_t map = big_tree_decode(&s->mmap_tree, &br);
                uint8_t lo = (uint8_t)(clr & 0xFFu);
                uint8_t hi = (uint8_t)(clr >> 8);
                uint32_t bx = (blk % bw) * 4u;
                uint32_t by = (blk / bw) * 4u * (uint32_t)y_step;
                uint8_t *dst = s->fb + (size_t)by * w + bx;
                for (int row = 0; row < 4; row++) {
                    dst[0] = (map & 1u) ? hi : lo;
                    dst[1] = (map & 2u) ? hi : lo;
                    dst[2] = (map & 4u) ? hi : lo;
                    dst[3] = (map & 8u) ? hi : lo;
                    if (y_double && by + (uint32_t)row * 2u + 1u < h) {
                        memcpy(dst + w, dst, 4);
                    }
                    map >>= 4;
                    dst += row_stride;
                }
            }
            break;

        case 1: { /* SMK_BLK_FULL: 16 raw pixels (SMK2) or 2x1 / 2x2 (SMK4) */
            int mode = 0;
            if (s->is_smk4) {
                if (br_bit(&br)) mode = 2;      /* 2x1 horizontally doubled */
                else if (br_bit(&br)) mode = 1; /* 2x2 quad pixels */
            }
            for (int r = 0; r < run && blk < total; r++, blk++) {
                uint32_t bx = (blk % bw) * 4u;
                uint32_t by = (blk / bw) * 4u * (uint32_t)y_step;
                uint8_t *dst = s->fb + (size_t)by * w + bx;
                if (mode == 0) {
                    /* SMK2 standard 4x4: per row, first Full code is RIGHT pair [2,3], second is LEFT pair [0,1] */
                    for (int row = 0; row < 4; row++) {
                        uint16_t hi = big_tree_decode(&s->full_tree, &br);
                        uint16_t lo = big_tree_decode(&s->full_tree, &br);
                        dst[0] = (uint8_t)(lo & 0xFFu);
                        dst[1] = (uint8_t)(lo >> 8);
                        dst[2] = (uint8_t)(hi & 0xFFu);
                        dst[3] = (uint8_t)(hi >> 8);
                        if (y_double && by + (uint32_t)row * 2u + 1u < h) {
                            memcpy(dst + w, dst, 4);
                        }
                        dst += row_stride;
                    }
                } else if (mode == 1) {
                    /* SMK4 2x2 quad pixels */
                    for (int row = 0; row < 2; row++) {
                        uint16_t pix = big_tree_decode(&s->full_tree, &br);
                        uint8_t c0 = (uint8_t)(pix & 0xFFu);
                        uint8_t c1 = (uint8_t)(pix >> 8);
                        dst[0] = dst[1] = c0;
                        dst[2] = dst[3] = c1;
                        memcpy(dst + row_stride, dst, 4);
                        if (y_double) {
                            memcpy(dst + w, dst, 4);
                            memcpy(dst + row_stride + w, dst, 4);
                        }
                        dst += row_stride * 2u;
                    }
                } else {
                    /* SMK4 2x1 horizontally doubled */
                    for (int row = 0; row < 4; row++) {
                        uint16_t pix = big_tree_decode(&s->full_tree, &br);
                        uint8_t c0 = (uint8_t)(pix & 0xFFu);
                        uint8_t c1 = (uint8_t)(pix >> 8);
                        dst[0] = dst[1] = c0;
                        dst[2] = dst[3] = c1;
                        if (y_double && by + (uint32_t)row * 2u + 1u < h) {
                            memcpy(dst + w, dst, 4);
                        }
                        dst += row_stride;
                    }
                }
            }
            break;
        }

        case 2: /* SMK_BLK_VOID / SKIP: keep previous frame's blocks */
            blk += (uint32_t)run;
            if (blk > total) blk = total;
            break;

        case 3: /* SMK_BLK_SOLID: fill 4x4 block(s) with bdata */
            for (int r = 0; r < run && blk < total; r++, blk++) {
                uint32_t bx = (blk % bw) * 4u;
                uint32_t by = (blk / bw) * 4u * (uint32_t)y_step;
                uint8_t *dst = s->fb + (size_t)by * w + bx;
                for (int row = 0; row < 4; row++) {
                    dst[0] = dst[1] = dst[2] = dst[3] = bdata;
                    if (y_double && by + (uint32_t)row * 2u + 1u < h) {
                        memcpy(dst + w, dst, 4);
                    }
                    dst += row_stride;
                }
            }
            break;
        }
    }
}

static void copy_fb_to_target(smk_state_t *s) {
    if (!s->to_buf_va || !s->fb || !s->to_pitch || !s->to_height) return;
    uint8_t *dst_base = (uint8_t *)hle_ptr(s->to_buf_va);
    if (!dst_base) return;
    int rev = (s->to_flags & 1u) != 0;
    uint32_t copy_w = s->width;
    if (s->to_left >= s->to_pitch) return;
    if (s->to_left + copy_w > s->to_pitch) copy_w = s->to_pitch - s->to_left;
    for (uint32_t y = 0; y < s->height; y++) {
        uint32_t dy = s->to_top + y;
        if (dy >= s->to_height) break;
        uint32_t out_row = rev ? (s->to_height - 1u - dy) : dy;
        memcpy(dst_base + (size_t)out_row * s->to_pitch + s->to_left,
               s->fb + (size_t)y * s->width, copy_w);
    }
}

static void close_smk_state(smk_state_t *s, smk_guest_t *g) {
    for (int t = 0; t < 7; t++) {
        if (s->astream[t] >= 0) {
            hle_audio_stream_close(s->astream[t]);
            s->astream[t] = -1;
        }
    }
    big_tree_free(&s->mmap_tree);
    big_tree_free(&s->mclr_tree);
    big_tree_free(&s->full_tree);
    big_tree_free(&s->type_tree);
    free(s->frame_sizes);
    free(s->frame_types);
    free(s->frame_offsets);
    free(s->fb);
    free(s->chunk_buf);
    free(s->pcm_buf);
    if (s->fd >= 0 && s->own_fd) close(s->fd);
    memset(s, 0, sizeof *s);
    s->fd = -1;
    for (int t = 0; t < 7; t++) s->astream[t] = -1;
    if (g) {
        g->magic = 0;
        hle_free(g);
    }
}

/* ---- 13 __cdecl SMACKW32.DLL Shims (EVERY shim ends with RET(val, 0)!) ---- */

/* #22: Smack *SmackOpen(const char *name, u32 flags, u32 extrabufs) */
static void smk_Open(void) {
    uint32_t name_arg = A32(0);
    uint32_t flags    = A32(1);
    (void)A32(2); /* extrabufs */

    int slot = -1;
    for (int i = 0; i < MAX_SMK; i++) {
        if (!g_smk[i].used) { slot = i; break; }
    }
    if (slot < 0) RET(0, 0);

    int fd = -1, own_fd = 0;
    int64_t base_off = 0;
    if (flags & SMACKFILEHANDLE) {
        fd = hle_file_fd(name_arg);
        if (fd >= 0) base_off = (int64_t)lseek(fd, 0, SEEK_CUR);
    } else {
        const char *gname = (const char *)hle_ptr(name_arg);
        if (!gname || !gname[0]) RET(0, 0);
        char path[1024];
        if (hle_host_path(gname, path, sizeof path)) {
            fd = open(path, O_RDONLY | O_CLOEXEC);
        } else {
            fd = open(gname, O_RDONLY | O_CLOEXEC);
        }
        own_fd = 1;
    }
    if (fd < 0) RET(0, 0);

    uint8_t hdr[104];
    if (!read_exact_at(fd, base_off, hdr, sizeof hdr)) {
        if (own_fd) close(fd);
        RET(0, 0);
    }
    int is_smk4 = 0;
    if (memcmp(hdr, "SMK2", 4) == 0) is_smk4 = 0;
    else if (memcmp(hdr, "SMK4", 4) == 0) is_smk4 = 1;
    else {
        if (own_fd) close(fd);
        RET(0, 0);
    }

    uint32_t width  = rd_u32(hdr + 4);
    uint32_t height = rd_u32(hdr + 8);
    uint32_t frames = rd_u32(hdr + 12);
    int32_t  frate  = rd_i32(hdr + 16);
    uint32_t hflags = rd_u32(hdr + 20);
    uint32_t trees_sz = rd_u32(hdr + 52);
    uint32_t mmap_sz  = rd_u32(hdr + 56);
    uint32_t mclr_sz  = rd_u32(hdr + 60);
    uint32_t full_sz  = rd_u32(hdr + 64);
    uint32_t type_sz  = rd_u32(hdr + 68);

    if (width == 0 || height == 0 || width > 4096 || height > 4096 ||
        frames == 0 || frames > 1000000u || trees_sz > (32u << 20)) {
        if (own_fd) close(fd);
        RET(0, 0);
    }

    uint32_t stored = frames + (hflags & 1u);
    smk_state_t *s = &g_smk[slot];
    memset(s, 0, sizeof *s);
    for (int t = 0; t < 7; t++) s->astream[t] = -1;
    s->used = 1;
    s->is_smk4 = is_smk4;
    s->fd = fd;
    s->own_fd = own_fd;
    s->base_off = base_off;
    s->width = width;
    s->height = height;
    s->frames = frames;
    s->stored_frames = stored;
    s->flags = hflags;
    s->open_flags = flags;
    s->pal_decoded_frame = -1;

    uint32_t ms_per_frame;
    if (frate > 0) {
        ms_per_frame = (uint32_t)frate;
        s->ns_per_frame = (uint64_t)(uint32_t)frate * 1000000ull;
    } else if (frate < 0) {
        uint64_t neg = (uint64_t)(-(int64_t)frate); /* 1/100 ms units (10 us) */
        s->ns_per_frame = neg * 10000ull;
        ms_per_frame = (uint32_t)((neg + 50ull) / 100ull);
        if (ms_per_frame == 0) ms_per_frame = 1;
    } else {
        ms_per_frame = 100;
        s->ns_per_frame = 100000000ull;
    }

    for (int t = 0; t < 7; t++) {
        s->audio_size[t] = rd_u32(hdr + 24 + t * 4);
        s->audio_rate[t] = rd_u32(hdr + 72 + t * 4);
    }

    s->frame_sizes   = (uint32_t *)malloc((size_t)stored * sizeof(uint32_t));
    s->frame_types   = (uint8_t  *)malloc((size_t)stored);
    s->frame_offsets = (int64_t  *)malloc((size_t)stored * sizeof(int64_t));
    s->fb            = (uint8_t  *)calloc((size_t)width * height, 1);
    uint8_t *tbuf    = trees_sz ? (uint8_t *)malloc(trees_sz) : NULL;

    int64_t off = base_off + 104;
    int ok = (s->frame_sizes && s->frame_types && s->frame_offsets && s->fb && (trees_sz == 0 || tbuf));
    if (ok) ok = read_exact_at(fd, off, s->frame_sizes, (size_t)stored * 4u);
    off += (int64_t)stored * 4;
    if (ok) ok = read_exact_at(fd, off, s->frame_types, (size_t)stored);
    off += (int64_t)stored;
    if (ok && trees_sz) ok = read_exact_at(fd, off, tbuf, trees_sz);
    off += (int64_t)trees_sz;

    uint32_t largest_frame = 0;
    if (ok) {
        int64_t cur = off;
        for (uint32_t i = 0; i < stored; i++) {
            uint32_t sz = s->frame_sizes[i] & ~3u;
            s->frame_offsets[i] = cur;
            cur += (int64_t)sz;
            if (sz > largest_frame) largest_frame = sz;
        }
        smk_br_t br;
        br_init(&br, tbuf ? tbuf : (const uint8_t *)"", trees_sz);
        ok = big_tree_build(&s->mmap_tree, &br, mmap_sz)
          && big_tree_build(&s->mclr_tree, &br, mclr_sz)
          && big_tree_build(&s->full_tree, &br, full_sz)
          && big_tree_build(&s->type_tree, &br, type_sz);
    }
    free(tbuf);

    smk_guest_t *g = ok ? (smk_guest_t *)hle_alloc(sizeof *g) : NULL;
    if (!ok || !g) {
        close_smk_state(s, g);
        RET(0, 0);
    }

    g->Version          = rd_u32(hdr + 0);
    g->Width            = width;
    g->Height           = height;
    g->Frames           = frames;
    g->MSPerFrame       = ms_per_frame;
    g->SmackerType      = hflags;
    for (int t = 0; t < 7; t++) {
        g->LargestInTrack[t] = s->audio_size[t];
        g->TrackType[t]      = s->audio_rate[t];
    }
    g->tablesize        = trees_sz;
    g->codesize         = mmap_sz;
    g->absize           = mclr_sz;
    g->detailsize       = full_sz;
    g->typesize         = type_sz;
    g->Extra            = rd_u32(hdr + 100);
    g->FrameNum         = 0;
    g->FrameSize        = s->frame_sizes[0] & ~3u;
    g->LastRectw        = width;
    g->LastRecth        = height;
    g->OpenFlags        = flags;
    g->LargestFrameSize = largest_frame;
    g->magic            = SMACK_MAGIC;
    g->slot             = (uint32_t)slot;
    s->guest_va         = hle_va(g);

    /* Open audio streams upfront for requested tracks that exist in the file */
    for (int t = 0; t < 7; t++) {
        uint32_t ar = s->audio_rate[t];
        if ((flags & (SMACKTRACK1 << t)) && (ar & SMK_AUD_PRESENT) && !(ar & (SMK_AUD_BINKAUD | SMK_AUD_USEDCT))) {
            int rate = (int)(ar & 0x00FFFFFFu);
            int ch   = (ar & SMK_AUD_STEREO) ? 2 : 1;
            if (rate > 0) s->astream[t] = hle_audio_stream_open(rate, ch);
        }
    }

    /* Preload frame 0 palette so g->NewPalette and g->Palette are valid before first SmackDoFrame */
    preload_frame_palette(s, g, 0);

    RET(s->guest_va, 0);
}

/* #14: void SmackClose(Smack *smk) */
static void smk_Close(void) {
    smk_guest_t *g = NULL;
    smk_state_t *s = smk_from_guest(A32(0), &g);
    if (s) close_smk_state(s, g);
    RET(0, 0);
}

/* #28: void SmackToBuffer(Smack *smk, u32 left, u32 top, u32 pitch, u32 destheight, void *buf, u32 flags) */
static void smk_ToBuffer(void) {
    smk_guest_t *g = NULL;
    smk_state_t *s = smk_from_guest(A32(0), &g);
    if (s) {
        s->to_left   = A32(1);
        s->to_top    = A32(2);
        s->to_pitch  = A32(3);
        s->to_height = A32(4);
        s->to_buf_va = A32(5);
        s->to_flags  = A32(6);
        g->LeftOfs   = s->to_left;
        g->TopOfs    = s->to_top;
    }
    RET(0, 0);
}

/* #17: u32 SmackDoFrame(Smack *smk) */
static void smk_DoFrame(void) {
    smk_guest_t *g = NULL;
    smk_state_t *s = smk_from_guest(A32(0), &g);
    if (!s) RET(1, 0);

    if (!s->started) {
        s->started = 1;
        s->start_ns = hle_mono_ns();
        s->loop_base_frames = 0;
    }

    uint32_t fidx = g->FrameNum;
    if (fidx >= s->stored_frames) RET(0, 0);

    uint32_t fsz = s->frame_sizes[fidx] & ~3u;
    uint8_t  ftype = s->frame_types[fidx];
    g->FrameSize = fsz;

    uint8_t *buf = ensure_chunk(s, fsz);
    if (fsz > 0 && (!buf || !read_exact_at(s->fd, s->frame_offsets[fidx], buf, fsz))) {
        g->ReadError = 1;
        RET(1, 0);
    }

    size_t pos = 0;
    /* 1. Palette chunk (may already have been preloaded by SmackOpen / SmackNextFrame) */
    if (ftype & 1u) {
        if (s->pal_decoded_frame == (int)fidx) {
            size_t plen = (pos < fsz) ? (size_t)buf[pos] * 4u : 0;
            if (plen > fsz - pos) plen = fsz - pos;
            pos += plen;
        } else {
            pos += decode_palette_chunk(s, g, buf + pos, fsz - pos);
            s->pal_decoded_frame = (int)fidx;
        }
    } else if (s->pal_decoded_frame != (int)fidx) {
        g->NewPalette = 0;
        s->pal_decoded_frame = (int)fidx;
    }

    /* 2. Audio chunks (tracks 0..6) */
    for (int t = 0; t < 7; t++) {
        if (ftype & (2u << t)) {
            if (pos + 4u > fsz) break;
            uint32_t asz = rd_u32(buf + pos);
            if (asz < 4u || pos + asz > fsz) {
                pos = fsz;
                break;
            }
            decode_audio_chunk(s, t, buf + pos, asz);
            pos += asz;
        }
    }

    /* 3. Video chunk */
    if (pos < fsz) {
        decode_video_chunk(s, buf + pos, fsz - pos);
    }

    /* 4. Copy decoded 8-bit frame into guest SmackToBuffer target */
    copy_fb_to_target(s);

    RET(0, 0);
}

/* #21: void SmackNextFrame(Smack *smk) */
static void smk_NextFrame(void) {
    smk_guest_t *g = NULL;
    smk_state_t *s = smk_from_guest(A32(0), &g);
    if (!s) RET(0, 0);

    if (g->FrameNum + 1u < s->frames) {
        g->FrameNum++;
    } else if ((s->flags & 1u) && s->frames > 1u) {
        /* Ring frame loops back to frame 1 */
        g->FrameNum = 1;
        s->loop_base_frames += s->frames;
    } else {
        g->FrameNum = 0;
        s->loop_base_frames += s->frames;
    }
    preload_frame_palette(s, g, g->FrameNum);
    RET(0, 0);
}

/* #32: u32 SmackWait(Smack *smk) - returns 1 while waiting, 0 when frame is due */
static void smk_Wait(void) {
    smk_guest_t *g = NULL;
    smk_state_t *s = smk_from_guest(A32(0), &g);
    if (!s || !s->started) RET(0, 0);

    uint64_t total_frame = s->loop_base_frames + (uint64_t)g->FrameNum;
    uint64_t due_ns = total_frame * s->ns_per_frame;
    uint64_t elapsed_ns = hle_mono_ns() - s->start_ns;
    if (elapsed_ns < due_ns) {
        hle_screen_pump();
        uint64_t rem_us = (due_ns - elapsed_ns) / 1000ull;
        useconds_t slp = rem_us > 2000ull ? 2000u : (useconds_t)(rem_us ? rem_us : 1u);
        hle_block_begin();
        usleep(slp);
        hle_block_end();
        if (hle_mono_ns() - s->start_ns < due_ns) RET(1, 0);
    }
    RET(0, 0);
}

/* #8: SmackBuf *SmackBufferOpen(HWND hwnd, u32 blitType, u32 w, u32 h, u32 zoomW, u32 zoomH) */
static void smk_BufferOpen(void) {
    uint32_t hwnd     = A32(0);
    uint32_t blitType = A32(1);
    uint32_t w        = A32(2);
    uint32_t h        = A32(3);
    uint32_t zoomW    = A32(4);
    uint32_t zoomH    = A32(5);

    if (w == 0 || h == 0 || w > 4096 || h > 4096) RET(0, 0);

    smkbuf_guest_t *b = (smkbuf_guest_t *)hle_alloc(sizeof *b);
    if (!b) RET(0, 0);
    uint8_t *px = (uint8_t *)hle_alloc(w * h);
    if (!px) { hle_free(b); RET(0, 0); }

    b->Reversed       = 0; /* top-down */
    b->SurfaceType    = 0;
    b->BlitType       = blitType;
    b->FullBlitType   = blitType;
    b->Width          = w;
    b->Height         = h;
    b->ZWidth         = zoomW ? zoomW : w;
    b->ZHeight        = zoomH ? zoomH : h;
    b->Zoomed         = (b->ZWidth != w || b->ZHeight != h) ? 1u : 0u;
    b->DispColors     = 256;
    b->PalColorsInUse = 256;
    b->MaxPalColors   = 256;
    b->StartPalColor  = 0;
    b->EndPalColor    = 256;
    b->PalType        = 0;
    b->Buffer         = hle_va(px);
    b->BufferPitch    = w;
    b->hwnd           = hwnd;
    b->magic          = SMACKBUF_MAGIC;

    RET(hle_va(b), 0);
}

/* #3: void SmackBufferClose(SmackBuf *buf) */
static void smk_BufferClose(void) {
    uint32_t va = A32(0);
    if (va) {
        smkbuf_guest_t *b = (smkbuf_guest_t *)hle_ptr(va);
        if (b && b->magic == SMACKBUF_MAGIC) {
            if (b->Buffer) hle_free(hle_ptr(b->Buffer));
            b->magic = 0;
            hle_free(b);
        }
    }
    RET(0, 0);
}

/* #7: void SmackBufferNewPalette(SmackBuf *buf, const void *pal, u32 paltype) */
static void smk_BufferNewPalette(void) {
    uint32_t bva     = A32(0);
    uint32_t pva     = A32(1);
    uint32_t paltype = A32(2);
    if (!bva || !pva) RET(0, 0);
    smkbuf_guest_t *b = (smkbuf_guest_t *)hle_ptr(bva);
    const uint8_t *src = (const uint8_t *)hle_ptr(pva);
    if (!b || !src) RET(0, 0);

    uint8_t *dst = b->Palette; /* RGBQUAD[256]: { B, G, R, 0 } */
    int is_8bit = (paltype & 2u) != 0;
    int is_quad = (paltype & 1u) != 0;
    for (int i = 0; i < 256; i++) {
        uint8_t r, g, bl;
        if (is_quad) {
            /* 4-byte RGBQUAD (B, G, R, 0) */
            bl = src[i * 4 + 0];
            g  = src[i * 4 + 1];
            r  = src[i * 4 + 2];
            if (!is_8bit) {
                r  = (uint8_t)(((r  & 63u) << 2) | ((r  & 63u) >> 4));
                g  = (uint8_t)(((g  & 63u) << 2) | ((g  & 63u) >> 4));
                bl = (uint8_t)(((bl & 63u) << 2) | ((bl & 63u) >> 4));
            }
        } else if (is_8bit) {
            /* 3-byte 8-bit RGB */
            r  = src[i * 3 + 0];
            g  = src[i * 3 + 1];
            bl = src[i * 3 + 2];
        } else {
            /* Standard Smacker 3-byte 6-bit VGA RGB (0..63) */
            uint8_t r6 = src[i * 3 + 0] & 63u;
            uint8_t g6 = src[i * 3 + 1] & 63u;
            uint8_t b6 = src[i * 3 + 2] & 63u;
            r  = (uint8_t)((r6 << 2) | (r6 >> 4));
            g  = (uint8_t)((g6 << 2) | (g6 >> 4));
            bl = (uint8_t)((b6 << 2) | (b6 >> 4));
        }
        dst[i * 4 + 0] = bl;
        dst[i * 4 + 1] = g;
        dst[i * 4 + 2] = r;
        dst[i * 4 + 3] = 0;
    }
    RET(0, 0);
}

/* #9: u32 SmackBufferFocused(SmackBuf *buf) */
static void smk_BufferFocused(void) { RET(A32(0) ? 1u : 0u, 0); }

/* #10: u32 SmackBufferSetPalette(SmackBuf *buf) */
static void smk_BufferSetPalette(void) { RET(A32(0) ? 256u : 0u, 0); }

/* #15: void SmackColorRemap(Smack *smk, const void *remappal, u32 numcolors, u32 paltype) */
static void smk_ColorRemap(void) { RET(0, 0); }

/* #1: void SmackBufferBlit(SmackBuf *buf, HDC dc, u32 hwndx, u32 hwndy, u32 subx, u32 suby, u32 subw, u32 subh) */
static void smk_BufferBlit(void) {
    uint32_t bva   = A32(0);
    /* uint32_t dc = A32(1); */
    int hwndx      = (int)A32(2);
    int hwndy      = (int)A32(3);
    uint32_t subx  = A32(4);
    uint32_t suby  = A32(5);
    uint32_t subw  = A32(6);
    uint32_t subh  = A32(7);

    if (!bva) RET(0, 0);
    smkbuf_guest_t *b = (smkbuf_guest_t *)hle_ptr(bva);
    if (!b || !b->Buffer || b->Width == 0 || b->Height == 0) RET(0, 0);

    const uint8_t *wpx = NULL;
    int sw = 0, sh = 0, wpitch = 0, wbpp = 0;
    if (!hle_gdi_window_frame(&wpx, &sw, &sh, &wpitch, &wbpp, NULL) || !wpx || sw <= 0 || sh <= 0)
        RET(0, 0);

    if (subw == 0) subw = b->Width;
    if (subh == 0) subh = b->Height;
    if (subx >= b->Width || suby >= b->Height) RET(0, 0);
    if (subx + subw > b->Width) subw = b->Width - subx;
    if (suby + subh > b->Height) subh = b->Height - suby;

    int zw = (b->ZWidth  > 0) ? (int)b->ZWidth  : sw;
    int zh = (b->ZHeight > 0) ? (int)b->ZHeight : sh;
    int dst_w = (int)((uint64_t)subw * (uint64_t)zw / b->Width);
    int dst_h = (int)((uint64_t)subh * (uint64_t)zh / b->Height);
    if (dst_w <= 0) dst_w = (int)subw;
    if (dst_h <= 0) dst_h = (int)subh;
    int dst_x = hwndx + (int)((uint64_t)subx * (uint64_t)zw / b->Width);
    int dst_y = hwndy + (int)((uint64_t)suby * (uint64_t)zh / b->Height);

    /* Build fast 32-bit XRGB lookup table from SmackBuf->Palette (RGBQUAD) */
    uint32_t pal32[256];
    const uint8_t *pq = b->Palette;
    for (int i = 0; i < 256; i++) {
        pal32[i] = 0xFF000000u
                 | ((uint32_t)pq[i * 4 + 2] << 16)
                 | ((uint32_t)pq[i * 4 + 1] << 8)
                 |  (uint32_t)pq[i * 4 + 0];
    }

    const uint8_t *src_base = (const uint8_t *)hle_ptr(b->Buffer);
    uint8_t *dst_base = (uint8_t *)(uintptr_t)wpx;
    int rev = (b->Reversed & 1u) != 0;

    for (int dy = 0; dy < dst_h; dy++) {
        int ty = dst_y + dy;
        if (ty < 0 || ty >= sh) continue;
        uint32_t sy = suby + (uint32_t)((uint64_t)dy * subh / (uint64_t)dst_h);
        if (sy >= b->Height) sy = b->Height - 1u;
        uint32_t srow = rev ? (b->Height - 1u - sy) : sy;
        const uint8_t *sline = src_base + (size_t)srow * b->Width;
        uint8_t *dline = dst_base + (size_t)ty * (size_t)wpitch;

        if (wbpp == 32) {
            uint32_t *d32 = (uint32_t *)dline;
            for (int dx = 0; dx < dst_w; dx++) {
                int tx = dst_x + dx;
                if (tx < 0 || tx >= sw) continue;
                uint32_t sx = subx + (uint32_t)((uint64_t)dx * subw / (uint64_t)dst_w);
                if (sx >= b->Width) sx = b->Width - 1u;
                d32[tx] = pal32[sline[sx]];
            }
        } else if (wbpp == 16) {
            uint16_t *d16 = (uint16_t *)dline;
            for (int dx = 0; dx < dst_w; dx++) {
                int tx = dst_x + dx;
                if (tx < 0 || tx >= sw) continue;
                uint32_t sx = subx + (uint32_t)((uint64_t)dx * subw / (uint64_t)dst_w);
                if (sx >= b->Width) sx = b->Width - 1u;
                uint32_t c = pal32[sline[sx]];
                d16[tx] = (uint16_t)((((c >> 16) & 0xF8u) << 8)
                                   | (((c >> 8)  & 0xFCu) << 3)
                                   |  ((c & 0xF8u) >> 3));
            }
        }
    }
    hle_gdi_window_touched();
    RET(0, 0);
}

const win32hle_shim win32hle_smack[] = {
    /* 13 ordinals imported by HELLBEND.EXE (pe_loader binds "smackw32.dll#<ord>") */
    { "smackw32.dll#1",         smk_BufferBlit },        /* _SmackBufferBlit */
    { "smackw32.dll#3",         smk_BufferClose },       /* _SmackBufferClose */
    { "smackw32.dll#7",         smk_BufferNewPalette },  /* _SmackBufferNewPalette */
    { "smackw32.dll#8",         smk_BufferOpen },        /* _SmackBufferOpen */
    { "smackw32.dll#9",         smk_BufferFocused },     /* _SmackBufferFocused */
    { "smackw32.dll#10",        smk_BufferSetPalette },  /* _SmackBufferSetPalette */
    { "smackw32.dll#14",        smk_Close },             /* _SmackClose */
    { "smackw32.dll#15",        smk_ColorRemap },        /* _SmackColorRemap */
    { "smackw32.dll#17",        smk_DoFrame },           /* _SmackDoFrame */
    { "smackw32.dll#21",        smk_NextFrame },         /* _SmackNextFrame */
    { "smackw32.dll#22",        smk_Open },              /* _SmackOpen */
    { "smackw32.dll#28",        smk_ToBuffer },          /* _SmackToBuffer */
    { "smackw32.dll#32",        smk_Wait },              /* _SmackWait */
    /* Undecorated symbol names for GetProcAddress / name-based imports */
    { "SmackBufferBlit",        smk_BufferBlit },
    { "SmackBufferClose",       smk_BufferClose },
    { "SmackBufferNewPalette",  smk_BufferNewPalette },
    { "SmackBufferOpen",        smk_BufferOpen },
    { "SmackBufferFocused",     smk_BufferFocused },
    { "SmackBufferSetPalette",  smk_BufferSetPalette },
    { "SmackClose",             smk_Close },
    { "SmackColorRemap",        smk_ColorRemap },
    { "SmackDoFrame",           smk_DoFrame },
    { "SmackNextFrame",         smk_NextFrame },
    { "SmackOpen",              smk_Open },
    { "SmackToBuffer",          smk_ToBuffer },
    { "SmackWait",              smk_Wait },
    { 0, 0 }
};

void hle_smack_register(void) {
    static int done;
    if (done) return;
    done = 1;
    win32hle_register(win32hle_smack);
}

int hle_smack_active(void) {
    for (int i = 0; i < MAX_SMK; i++) if (g_smk[i].used) return 1;
    return 0;
}
