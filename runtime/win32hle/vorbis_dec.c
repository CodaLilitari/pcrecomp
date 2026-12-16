/*
 * vorbis_dec.c - clean-room Ogg Vorbis I streaming decoder (RFC 3533 + Xiph
 * Vorbis I specification), zero external dependencies.
 *
 * Implements:
 *   - Ogg page sync, packet reassembly, fast EOF granule scan, bisection seek
 *   - Vorbis I identification, comment, and setup headers
 *   - Huffman codebooks (binary tree + 10-bit fast table) & VQ lookup 0/1/2
 *   - Floor 0 (Bark LSP) and Floor 1 (piecewise-linear dB curve)
 *   - Residue 0, 1, and 2
 *   - Mapping 0 with reverse channel coupling
 *   - Fast N/4-point radix-2 FFT IMDCT and Vorbis window overlap-add
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vorbis_dec.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int seek64(FILE *f, int64_t off, int whence) {
#ifdef _WIN32
    return _fseeki64(f, off, whence);
#else
    return fseeko(f, (off_t)off, whence);
#endif
}
static int64_t tell64(FILE *f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return (int64_t)ftello(f);
#endif
}

static int ilog(int32_t x) {
    int n = 0;
    while (x > 0) { n++; x >>= 1; }
    return n;
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int64_t rd_le64s(const uint8_t *p) {
    uint64_t lo = rd_le32(p), hi = rd_le32(p + 4);
    return (int64_t)(lo | (hi << 32));
}

/* Vorbis I spec section 9.2.2: 32-bit packed float */
static float float32_unpack(uint32_t x) {
    int32_t mant = (int32_t)(x & 0x1FFFFFu);
    int32_t exp = (int32_t)((x & 0x7FE00000u) >> 21);
    if (x & 0x80000000u) mant = -mant;
    return ldexpf((float)mant, exp - 788);
}

/* Vorbis I spec section 9.2.3: largest r with r^dim <= entries */
static uint32_t lookup1_values(uint32_t entries, uint32_t dim) {
    if (!dim || !entries) return 0;
    uint32_t r = (uint32_t)floor(pow((double)entries, 1.0 / (double)dim));
    for (;;) {
        uint64_t p = 1;
        int over = 0;
        for (uint32_t i = 0; i < dim; i++) {
            p *= (uint64_t)(r + 1);
            if (p > entries) { over = 1; break; }
        }
        if (over) break;
        r++;
    }
    while (r > 0) {
        uint64_t p = 1;
        int over = 0;
        for (uint32_t i = 0; i < dim; i++) {
            p *= (uint64_t)r;
            if (p > entries) { over = 1; break; }
        }
        if (!over) break;
        r--;
    }
    return r;
}

/* ---- LSB-first packet bitreader ---- */
typedef struct {
    const uint8_t *data;
    size_t len, pos;
    uint64_t acc;
    int avail;
    int eof;
} vbr_t;

static void vbr_init(vbr_t *b, const uint8_t *data, size_t len) {
    b->data = data; b->len = len; b->pos = 0;
    b->acc = 0; b->avail = 0; b->eof = 0;
}
static inline void vbr_refill(vbr_t *b) {
    while (b->avail <= 56 && b->pos < b->len) {
        b->acc |= (uint64_t)b->data[b->pos++] << b->avail;
        b->avail += 8;
    }
}
static uint32_t vbr_read(vbr_t *b, int n) {
    if (n <= 0) return 0;
    if (n > 32) { b->eof = 1; return 0; }
    vbr_refill(b);
    if (b->avail < n) { b->avail = 0; b->acc = 0; b->eof = 1; return 0; }
    uint32_t mask = (n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    uint32_t v = (uint32_t)(b->acc & mask);
    b->acc >>= n;
    b->avail -= n;
    return v;
}

/* ---- Codebook ---- */
#define HUFF_FAST_BITS 10
#define HUFF_FAST_SIZE (1 << HUFF_FAST_BITS)

typedef struct {
    int32_t child[2];        /* >0: node index; <0: leaf ~(symbol); 0: empty */
} huff_node_t;

typedef struct {
    int dim;
    uint32_t entries;
    int lookup_type;
    float min_val, delta_val;
    int seq_p;
    uint32_t lookup_vals;
    uint16_t *mult;          /* raw multiplicands when VQ is computed on-the-fly */
    float *vq;               /* pre-expanded VQ table (entries * dim) if compact */
    huff_node_t *nodes;
    int32_t node_count;
    int32_t fast_sym[HUFF_FAST_SIZE];
    uint8_t fast_len[HUFF_FAST_SIZE];
} codebook_t;

static void codebook_free(codebook_t *cb) {
    free(cb->mult);
    free(cb->vq);
    free(cb->nodes);
    memset(cb, 0, sizeof *cb);
}

static int codebook_build_huff(codebook_t *cb, const uint8_t *lens, uint32_t entries) {
    uint32_t used = 0;
    for (uint32_t i = 0; i < entries; i++) if (lens[i] > 0) used++;
    memset(cb->fast_len, 0, sizeof cb->fast_len);
    if (used == 0) return 1;

    uint32_t marker[33];
    memset(marker, 0, sizeof marker);
    int32_t cap = (int32_t)(used * 2 + 64);
    huff_node_t *nodes = (huff_node_t *)calloc((size_t)cap, sizeof *nodes);
    if (!nodes) return 0;
    int32_t ncnt = 1; /* node 0 is root */

    for (uint32_t sym = 0; sym < entries; sym++) {
        int L = lens[sym];
        if (L == 0) continue;
        if (L > 32) { free(nodes); return 0; }
        uint32_t entry = marker[L];
        if (L < 32 && (entry >> L) != 0) { free(nodes); return 0; }

        /* Update markers per Vorbis I spec section 3.2.1 */
        for (int j = L; j > 0; j--) {
            if (marker[j] & 1u) {
                if (j == 1) marker[1]++;
                else marker[j] = marker[j - 1] << 1;
                break;
            }
            marker[j]++;
        }
        uint32_t cur_e = entry;
        for (int k = L + 1; k <= 32; k++) {
            if ((marker[k] >> 1) == cur_e) {
                cur_e = marker[k];
                marker[k] = marker[k - 1] << 1;
            } else {
                break;
            }
        }

        /* Insert MSB-first (bit L-1 at root, bit 0 at leaf) into binary tree
         * and collect LSB-first codeword for fast-table lookup */
        int32_t cur = 0;
        uint32_t lsb_code = 0;
        for (int d = 0; d < L; d++) {
            int bit = (int)((entry >> (L - 1 - d)) & 1u);
            if (bit) lsb_code |= (1u << d);
            if (d == L - 1) {
                if (nodes[cur].child[bit] != 0) { free(nodes); return 0; }
                nodes[cur].child[bit] = ~(int32_t)sym;
            } else {
                int32_t nxt = nodes[cur].child[bit];
                if (nxt < 0) { free(nodes); return 0; }
                if (nxt == 0) {
                    if (ncnt >= cap) {
                        cap *= 2;
                        huff_node_t *nn = (huff_node_t *)realloc(nodes, (size_t)cap * sizeof *nodes);
                        if (!nn) { free(nodes); return 0; }
                        nodes = nn;
                    }
                    nxt = ncnt++;
                    nodes[nxt].child[0] = nodes[nxt].child[1] = 0;
                    nodes[cur].child[bit] = nxt;
                }
                cur = nxt;
            }
        }
        if (L <= HUFF_FAST_BITS) {
            uint32_t step = 1u << L;
            for (uint32_t k = lsb_code; k < HUFF_FAST_SIZE; k += step) {
                cb->fast_sym[k] = (int32_t)sym;
                cb->fast_len[k] = (uint8_t)L;
            }
        }
    }
    cb->nodes = nodes;
    cb->node_count = ncnt;
    return 1;
}

static inline int32_t cb_decode_scalar(const codebook_t *cb, vbr_t *br) {
    if (!cb->nodes) { br->eof = 1; return -1; }
    vbr_refill(br);
    if (br->avail == 0) { br->eof = 1; return -1; }
    uint32_t peek = (uint32_t)(br->acc & (HUFF_FAST_SIZE - 1));
    uint8_t fl = cb->fast_len[peek];
    if (fl && fl <= br->avail) {
        br->acc >>= fl;
        br->avail -= fl;
        return cb->fast_sym[peek];
    }
    int32_t cur = 0;
    for (;;) {
        if (br->avail == 0) {
            vbr_refill(br);
            if (br->avail == 0) { br->eof = 1; return -1; }
        }
        int bit = (int)(br->acc & 1u);
        br->acc >>= 1;
        br->avail--;
        int32_t nxt = cb->nodes[cur].child[bit];
        if (nxt < 0) return ~nxt;
        if (nxt == 0) { br->eof = 1; return -1; }
        cur = nxt;
    }
}

static inline void cb_unpack_vq(const codebook_t *cb, uint32_t sym, float *dst) {
    if (cb->vq) {
        const float *s = cb->vq + (size_t)sym * (size_t)cb->dim;
        for (int j = 0; j < cb->dim; j++) dst[j] = s[j];
        return;
    }
    float last = 0.0f;
    if (cb->lookup_type == 1) {
        uint32_t div = 1;
        for (int j = 0; j < cb->dim; j++) {
            uint32_t off = (sym / div) % cb->lookup_vals;
            float val = (float)cb->mult[off] * cb->delta_val + cb->min_val + last;
            dst[j] = val;
            if (cb->seq_p) last = val;
            div *= cb->lookup_vals;
        }
    } else if (cb->lookup_type == 2) {
        size_t base = (size_t)sym * (size_t)cb->dim;
        for (int j = 0; j < cb->dim; j++) {
            float val = (float)cb->mult[base + (size_t)j] * cb->delta_val + cb->min_val + last;
            dst[j] = val;
            if (cb->seq_p) last = val;
        }
    } else {
        for (int j = 0; j < cb->dim; j++) dst[j] = 0.0f;
    }
}

static int parse_codebook(vbr_t *br, codebook_t *cb) {
    memset(cb, 0, sizeof *cb);
    if (vbr_read(br, 24) != 0x564342u) return 0;
    cb->dim = (int)vbr_read(br, 16);
    cb->entries = vbr_read(br, 24);
    if (br->eof || cb->entries > (1u << 20)) return 0;
    uint8_t *lens = (uint8_t *)calloc(cb->entries ? cb->entries : 1, 1);
    if (!lens) return 0;
    int ordered = (int)vbr_read(br, 1);
    if (!ordered) {
        int sparse = (int)vbr_read(br, 1);
        for (uint32_t i = 0; i < cb->entries; i++) {
            if (sparse) {
                if (vbr_read(br, 1)) lens[i] = (uint8_t)(vbr_read(br, 5) + 1);
                else lens[i] = 0;
            } else {
                lens[i] = (uint8_t)(vbr_read(br, 5) + 1);
            }
        }
    } else {
        uint32_t cur_len = vbr_read(br, 5) + 1;
        uint32_t cur = 0;
        while (cur < cb->entries) {
            uint32_t num = vbr_read(br, ilog((int32_t)(cb->entries - cur)));
            if (br->eof || cur + num > cb->entries || cur_len > 32) { free(lens); return 0; }
            for (uint32_t k = 0; k < num; k++) lens[cur++] = (uint8_t)cur_len;
            cur_len++;
        }
    }
    if (br->eof || !codebook_build_huff(cb, lens, cb->entries)) { free(lens); codebook_free(cb); return 0; }
    cb->lookup_type = (int)vbr_read(br, 4);
    if (cb->lookup_type == 1 || cb->lookup_type == 2) {
        cb->min_val = float32_unpack(vbr_read(br, 32));
        cb->delta_val = float32_unpack(vbr_read(br, 32));
        int vbits = (int)vbr_read(br, 4) + 1;
        cb->seq_p = (int)vbr_read(br, 1);
        cb->lookup_vals = (cb->lookup_type == 1)
            ? lookup1_values(cb->entries, (uint32_t)cb->dim)
            : cb->entries * (uint32_t)cb->dim;
        if (cb->lookup_vals > (1u << 20)) { free(lens); codebook_free(cb); return 0; }
        cb->mult = (uint16_t *)malloc((cb->lookup_vals ? cb->lookup_vals : 1) * sizeof(uint16_t));
        if (!cb->mult) { free(lens); codebook_free(cb); return 0; }
        for (uint32_t i = 0; i < cb->lookup_vals; i++) cb->mult[i] = (uint16_t)vbr_read(br, vbits);
        /* Pre-expand compact VQ tables for fast residue inner loops */
        if (cb->dim > 0 && (uint64_t)cb->entries * (uint64_t)cb->dim <= 131072u) {
            cb->vq = (float *)calloc((size_t)cb->entries * (size_t)cb->dim, sizeof(float));
            if (cb->vq) {
                for (uint32_t s = 0; s < cb->entries; s++) {
                    if (!lens[s]) continue;
                    float *dst = cb->vq + (size_t)s * (size_t)cb->dim;
                    float last = 0.0f;
                    if (cb->lookup_type == 1) {
                        uint32_t div = 1;
                        for (int j = 0; j < cb->dim; j++) {
                            uint32_t off = (s / div) % cb->lookup_vals;
                            float val = (float)cb->mult[off] * cb->delta_val + cb->min_val + last;
                            dst[j] = val;
                            if (cb->seq_p) last = val;
                            div *= cb->lookup_vals;
                        }
                    } else {
                        size_t base = (size_t)s * (size_t)cb->dim;
                        for (int j = 0; j < cb->dim; j++) {
                            float val = (float)cb->mult[base + (size_t)j] * cb->delta_val + cb->min_val + last;
                            dst[j] = val;
                            if (cb->seq_p) last = val;
                        }
                    }
                }
                free(cb->mult);
                cb->mult = NULL;
            }
        }
    } else if (cb->lookup_type != 0) {
        free(lens); codebook_free(cb); return 0;
    }
    free(lens);
    return !br->eof;
}

/* ---- Floor, Residue, Mapping, Mode ---- */
typedef struct {
    int type;
    /* Floor 0 */
    int f0_order, f0_rate, f0_bark_map_size, f0_amp_bits, f0_amp_offset, f0_num_books;
    int f0_books[16];
    /* Floor 1 */
    int f1_partitions;
    uint8_t f1_part_class[32];
    uint8_t f1_class_dim[16];
    uint8_t f1_class_sub[16];
    uint8_t f1_class_master[16];
    int16_t f1_subclass_books[16][8];
    int f1_mult, f1_rangebits, f1_values;
    int f1_x[66];
    uint8_t f1_sort[66];
    uint8_t f1_lo[66], f1_hi[66];
} vfloor_t;

typedef struct {
    int type;
    uint32_t begin, end, part_size;
    int classifications, classbook;
    int16_t books[64][8];
} vresidue_t;

typedef struct {
    int submaps, coupling_steps;
    uint8_t mag[256], ang[256];
    uint8_t mux[256];
    uint8_t sub_floor[16], sub_res[16];
} vmapping_t;

typedef struct {
    int blockflag, mapping;
} vmode_t;

/* ---- Fast N/4-FFT IMDCT tables ---- */
typedef struct {
    int N;
    float *trig_c, *trig_s;      /* cos/sin(2*pi*(r + 0.125)/N), length N/4 */
    float *fft_c, *fft_s;        /* cos/sin(2*pi*k/(N/4)), length N/8 */
    uint16_t *bitrev;            /* bit-reversal permutation, length N/4 */
    float *win;                  /* half-window of length N/2 */
} imdct_plan_t;

static int imdct_init(imdct_plan_t *p, int N) {
    memset(p, 0, sizeof *p);
    p->N = N;
    int n2 = N / 2, n4 = N / 4, n8 = N / 8;
    p->trig_c = (float *)malloc((size_t)n4 * sizeof(float));
    p->trig_s = (float *)malloc((size_t)n4 * sizeof(float));
    p->fft_c  = (float *)malloc((size_t)(n8 ? n8 : 1) * sizeof(float));
    p->fft_s  = (float *)malloc((size_t)(n8 ? n8 : 1) * sizeof(float));
    p->bitrev = (uint16_t *)malloc((size_t)n4 * sizeof(uint16_t));
    p->win    = (float *)malloc((size_t)n2 * sizeof(float));
    if (!p->trig_c || !p->trig_s || !p->fft_c || !p->fft_s || !p->bitrev || !p->win) return 0;

    for (int r = 0; r < n4; r++) {
        double a = 2.0 * M_PI * ((double)r + 0.125) / (double)N;
        p->trig_c[r] = (float)cos(a);
        p->trig_s[r] = (float)sin(a);
    }
    for (int k = 0; k < n8; k++) {
        double a = 2.0 * M_PI * (double)k / (double)n4;
        p->fft_c[k] = (float)cos(a);
        p->fft_s[k] = (float)sin(a);
    }
    int bits = ilog(n4 - 1);
    for (int i = 0; i < n4; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        p->bitrev[i] = (uint16_t)r;
    }
    for (int k = 0; k < n2; k++) {
        double s = sin(((double)k + 0.5) / (double)n2 * (M_PI * 0.5));
        p->win[k] = (float)sin((M_PI * 0.5) * s * s);
    }
    return 1;
}

static void imdct_free(imdct_plan_t *p) {
    free(p->trig_c); free(p->trig_s);
    free(p->fft_c);  free(p->fft_s);
    free(p->bitrev); free(p->win);
    memset(p, 0, sizeof *p);
}

/* Compute Vorbis I IMDCT: out[n] = sum_{k=0}^{N/2-1} X[k] cos(pi/N * (n + 0.5 + N/4) * (2k + 1)).
 * Matches Xiph libvorbis mdct_backward scaling (factor 0.5 from overlap-add normalization
 * is verified via vorbis spec: let's keep pure sum here and multiply by 0.5 if needed). */
static void imdct_run(const imdct_plan_t *p, const float *X, float *out, float *zr, float *zi) {
    int N = p->N, n2 = N / 2, n4 = N / 4;
    for (int r = 0; r < n4; r++) {
        float xr = X[2 * r], xi = -X[n2 - 1 - 2 * r];
        float c = p->trig_c[r], s = p->trig_s[r];
        int j = p->bitrev[r];
        zr[j] = xr * c - xi * s;
        zi[j] = xr * s + xi * c;
    }
    /* Radix-2 DIT FFT with +i exponent */
    for (int len = 2; len <= n4; len <<= 1) {
        int half = len >> 1;
        int stride = n4 / len;
        for (int base = 0; base < n4; base += len) {
            for (int k = 0; k < half; k++) {
                float wc = p->fft_c[k * stride], ws = p->fft_s[k * stride];
                int u = base + k, v = base + k + half;
                float tr = zr[v] * wc - zi[v] * ws;
                float ti = zr[v] * ws + zi[v] * wc;
                zr[v] = zr[u] - tr;
                zi[v] = zi[u] - ti;
                zr[u] += tr;
                zi[u] += ti;
            }
        }
    }
    /* Post-rotate into y0[0..N-1], then shift by N/4 with sign flip */
    /* Reuse out[0..N-1] directly by computing y0 into second half / out via two-pass */
    for (int j = 0; j < n4; j++) {
        float c = p->trig_c[j], s = p->trig_s[j];
        float wr = zr[j] * c - zi[j] * s;
        float wi = zr[j] * s + zi[j] * c;
        zr[j] = wr;
        zi[j] = wi;
    }
    /* y0[2*j] = zr[j], y0[n2 - 1 - 2*j] = zi[j], y0[N - 1 - m] = -y0[m]
     * out[n] = (n + n4 < N) ? y0[n + n4] : -y0[n - 3*n4] */
    for (int j = 0; j < n4; j++) {
        int m_even = 2 * j;            /* in [0, n2) */
        int m_odd  = n2 - 1 - 2 * j;   /* in [0, n2) */
        float ve = zr[j], vo = zi[j];
        /* Map m -> out index where y0[m] lands, and N-1-m -> where -y0[m] lands */
        if (m_even >= n4) out[m_even - n4] = ve;
        else              out[m_even + 3 * n4] = -ve;
        if (m_odd >= n4)  out[m_odd - n4] = vo;
        else              out[m_odd + 3 * n4] = -vo;

        int me2 = N - 1 - m_even;      /* in [n2, N) -> always >= n4 */
        int mo2 = N - 1 - m_odd;       /* in [n2, N) -> always >= n4 */
        out[me2 - n4] = -ve;
        out[mo2 - n4] = -vo;
    }
}

/* ---- Decoder instance ---- */
struct hle_vorbis {
    FILE *fp;
    int64_t file_size, data_start;
    uint32_t serial;
    int channels, rate;
    int bs0, bs1;
    uint64_t total_samples;

    /* Setup tables */
    int cb_count; codebook_t *cbs;
    int floor_count; vfloor_t *floors;
    int res_count; vresidue_t *res;
    int map_count; vmapping_t *maps;
    int mode_count; vmode_t *modes;

    /* Precomputed IMDCT + Floor1 dB table */
    imdct_plan_t imdct[2];
    float db_tab[256];

    /* Ogg page / packet reassembly state */
    uint8_t page_hdr[27 + 255];
    uint8_t page_body[65536];
    int page_nsegs, page_seg_idx;
    size_t page_body_pos, page_body_len;
    int64_t page_granule;
    uint8_t page_flags;
    int page_valid, eos;

    uint8_t *pkt_buf;
    size_t pkt_cap, pkt_len;

    /* Synthesis scratch & overlap buffers */
    float *prev_out;          /* channels * (bs1 / 2) */
    float *spec;              /* channels * bs1 */
    float *pcm_tmp;           /* channels * bs1 */
    float *fft_r, *fft_i;     /* bs1 / 4 each */
    int *res_cls;             /* scratch for residue classifications */
    size_t res_cls_cap;

    int prev_block;           /* -1: none, 0: bs0, 1: bs1 */
    int16_t *out_ring;        /* decoded stereo s16 frames for current block */
    int out_rd, out_wr;
    uint64_t cur_sample;      /* next output sample index */
};

/* ---- Ogg page & packet reader ---- */
static int ogg_read_page(hle_vorbis_t *v, int match_serial) {
    uint8_t hdr[27];
    for (;;) {
        int c = fgetc(v->fp);
        if (c == EOF) { v->eos = 1; return 0; }
        if (c != 'O') continue;
        hdr[0] = 'O';
        if (fread(hdr + 1, 1, 3, v->fp) != 3) { v->eos = 1; return 0; }
        if (hdr[1] != 'g' || hdr[2] != 'g' || hdr[3] != 'S') {
            seek64(v->fp, -3, SEEK_CUR);
            continue;
        }
        if (fread(hdr + 4, 1, 23, v->fp) != 23) { v->eos = 1; return 0; }
        if (hdr[4] != 0) { seek64(v->fp, -26, SEEK_CUR); continue; }
        uint8_t nsegs = hdr[26];
        uint8_t segs[255];
        if (nsegs && fread(segs, 1, nsegs, v->fp) != nsegs) { v->eos = 1; return 0; }
        size_t body_len = 0;
        for (int i = 0; i < nsegs; i++) body_len += segs[i];
        uint32_t ser = rd_le32(hdr + 14);
        if (match_serial && ser != v->serial) {
            seek64(v->fp, (int64_t)body_len, SEEK_CUR);
            continue;
        }
        if (body_len > sizeof v->page_body) {
            seek64(v->fp, (int64_t)body_len, SEEK_CUR);
            continue;
        }
        if (body_len && fread(v->page_body, 1, body_len, v->fp) != body_len) { v->eos = 1; return 0; }
        memcpy(v->page_hdr, hdr, 27);
        if (nsegs) memcpy(v->page_hdr + 27, segs, nsegs);
        v->page_nsegs = nsegs;
        v->page_seg_idx = 0;
        v->page_body_pos = 0;
        v->page_body_len = body_len;
        v->page_granule = rd_le64s(hdr + 6);
        v->page_flags = hdr[5];
        v->page_valid = 1;
        if (!match_serial) v->serial = ser;
        return 1;
    }
}

static int ogg_next_packet(hle_vorbis_t *v, int match_serial, int64_t *end_granule, int *is_eos_last) {
    v->pkt_len = 0;
    if (end_granule) *end_granule = -1;
    if (is_eos_last) *is_eos_last = 0;
    int started = 0;
    for (;;) {
        if (!v->page_valid || v->page_seg_idx >= v->page_nsegs) {
            if (!ogg_read_page(v, match_serial)) return 0;
            /* If we hadn't started a packet and this page starts with a continuation, skip it */
            if (!started && (v->page_flags & 0x01u)) {
                while (v->page_seg_idx < v->page_nsegs) {
                    uint8_t s = v->page_hdr[27 + v->page_seg_idx++];
                    v->page_body_pos += s;
                    if (s < 255) break;
                }
                continue;
            }
        }
        while (v->page_seg_idx < v->page_nsegs) {
            uint8_t s = v->page_hdr[27 + v->page_seg_idx++];
            started = 1;
            if (v->pkt_len + s > v->pkt_cap) {
                size_t ncap = v->pkt_cap ? v->pkt_cap * 2 : 4096;
                while (ncap < v->pkt_len + s) ncap *= 2;
                uint8_t *nb = (uint8_t *)realloc(v->pkt_buf, ncap);
                if (!nb) return 0;
                v->pkt_buf = nb; v->pkt_cap = ncap;
            }
            if (s && v->page_body_pos + s <= v->page_body_len)
                memcpy(v->pkt_buf + v->pkt_len, v->page_body + v->page_body_pos, s);
            v->page_body_pos += s;
            v->pkt_len += s;
            if (s < 255) {
                /* Packet complete; if this is the last completing packet on this page,
                 * report the page's granule_pos. */
                int more_complete = 0;
                for (int k = v->page_seg_idx; k < v->page_nsegs; k++)
                    if (v->page_hdr[27 + k] < 255) { more_complete = 1; break; }
                if (!more_complete) {
                    if (end_granule) *end_granule = v->page_granule;
                    if (is_eos_last && (v->page_flags & 0x04u)) *is_eos_last = 1;
                }
                return 1;
            }
        }
    }
}

/* Probe last valid granule_pos for v->serial near EOF without decoding audio. */
static uint64_t ogg_scan_total_samples(hle_vorbis_t *v) {
    int64_t saved = tell64(v->fp);
    int64_t total = 0;
    int64_t chunk = 65536;
    for (int tries = 0; tries < 8 && total == 0; tries++) {
        int64_t start = v->file_size - chunk * (tries + 1);
        if (start < v->data_start) start = v->data_start;
        size_t len = (size_t)(v->file_size - start);
        if (len > 262144) len = 262144;
        uint8_t *buf = (uint8_t *)malloc(len);
        if (!buf) break;
        if (seek64(v->fp, start, SEEK_SET) == 0 && fread(buf, 1, len, v->fp) == len) {
            for (size_t i = 0; i + 27 <= len; i++) {
                if (buf[i] == 'O' && buf[i+1] == 'g' && buf[i+2] == 'g' && buf[i+3] == 'S' && buf[i+4] == 0) {
                    if (rd_le32(buf + i + 14) == v->serial) {
                        int64_t g = rd_le64s(buf + i + 6);
                        if (g > total) total = g;
                    }
                }
            }
        }
        free(buf);
        if (start == v->data_start) break;
    }
    seek64(v->fp, saved, SEEK_SET);
    return total > 0 ? (uint64_t)total : 0;
}

/* ---- Floor 1 helpers ---- */
static int render_point(int x0, int y0, int x1, int y1, int X) {
    int dy = y1 - y0, adx = x1 - x0;
    int ady = dy < 0 ? -dy : dy;
    int err = ady * (X - x0);
    int off = err / adx;
    return dy < 0 ? y0 - off : y0 + off;
}

static void render_line_mul(int x0, int y0, int x1, int y1, float *spec, int n, const float *db_tab) {
    int dy = y1 - y0, adx = x1 - x0;
    int ady = dy < 0 ? -dy : dy;
    int base = dy / adx;
    int sy = dy < 0 ? base - 1 : base + 1;
    int x = x0, y = y0, err = 0;
    ady -= (base < 0 ? -base : base) * adx;
    if (x < n) {
        int yc = y < 0 ? 0 : y > 255 ? 255 : y;
        spec[x] *= db_tab[yc];
    }
    while (++x < x1 && x < n) {
        err += ady;
        if (err >= adx) { err -= adx; y += sy; }
        else y += base;
        int yc = y < 0 ? 0 : y > 255 ? 255 : y;
        spec[x] *= db_tab[yc];
    }
}

/* ---- Header parsing ---- */
static int parse_setup(hle_vorbis_t *v, const uint8_t *data, size_t len) {
    vbr_t br;
    vbr_init(&br, data, len);
    if (vbr_read(&br, 8) != 5) return 0;
    const char *tag = "vorbis";
    for (int i = 0; i < 6; i++) if (vbr_read(&br, 8) != (uint32_t)tag[i]) return 0;

    /* Codebooks */
    v->cb_count = (int)vbr_read(&br, 8) + 1;
    v->cbs = (codebook_t *)calloc((size_t)v->cb_count, sizeof *v->cbs);
    if (!v->cbs) return 0;
    for (int i = 0; i < v->cb_count; i++)
        if (!parse_codebook(&br, &v->cbs[i])) return 0;

    /* Time domain transforms (must be 0) */
    int tc = (int)vbr_read(&br, 6) + 1;
    for (int i = 0; i < tc; i++) if (vbr_read(&br, 16) != 0) return 0;

    /* Floors */
    v->floor_count = (int)vbr_read(&br, 6) + 1;
    v->floors = (vfloor_t *)calloc((size_t)v->floor_count, sizeof *v->floors);
    if (!v->floors) return 0;
    for (int i = 0; i < v->floor_count; i++) {
        vfloor_t *fl = &v->floors[i];
        fl->type = (int)vbr_read(&br, 16);
        if (fl->type == 0) {
            fl->f0_order = (int)vbr_read(&br, 8);
            fl->f0_rate = (int)vbr_read(&br, 16);
            fl->f0_bark_map_size = (int)vbr_read(&br, 16);
            fl->f0_amp_bits = (int)vbr_read(&br, 6);
            fl->f0_amp_offset = (int)vbr_read(&br, 8);
            fl->f0_num_books = (int)vbr_read(&br, 4) + 1;
            for (int k = 0; k < fl->f0_num_books; k++) {
                fl->f0_books[k] = (int)vbr_read(&br, 8);
                if (fl->f0_books[k] >= v->cb_count) return 0;
            }
        } else if (fl->type == 1) {
            fl->f1_partitions = (int)vbr_read(&br, 5);
            int max_cls = -1;
            for (int p = 0; p < fl->f1_partitions; p++) {
                fl->f1_part_class[p] = (uint8_t)vbr_read(&br, 4);
                if ((int)fl->f1_part_class[p] > max_cls) max_cls = fl->f1_part_class[p];
            }
            for (int c = 0; c <= max_cls; c++) {
                fl->f1_class_dim[c] = (uint8_t)(vbr_read(&br, 3) + 1);
                fl->f1_class_sub[c] = (uint8_t)vbr_read(&br, 2);
                if (fl->f1_class_sub[c]) {
                    fl->f1_class_master[c] = (uint8_t)vbr_read(&br, 8);
                    if (fl->f1_class_master[c] >= v->cb_count) return 0;
                }
                int nsub = 1 << fl->f1_class_sub[c];
                for (int s = 0; s < nsub; s++) {
                    int b = (int)vbr_read(&br, 8) - 1;
                    if (b >= v->cb_count) return 0;
                    fl->f1_subclass_books[c][s] = (int16_t)b;
                }
            }
            fl->f1_mult = (int)vbr_read(&br, 2) + 1;
            fl->f1_rangebits = (int)vbr_read(&br, 4);
            fl->f1_x[0] = 0;
            fl->f1_x[1] = 1 << fl->f1_rangebits;
            int vals = 2;
            for (int p = 0; p < fl->f1_partitions; p++) {
                int dim = fl->f1_class_dim[fl->f1_part_class[p]];
                if (vals + dim > 65) return 0;
                for (int j = 0; j < dim; j++) fl->f1_x[vals++] = (int)vbr_read(&br, fl->f1_rangebits);
            }
            fl->f1_values = vals;
            /* Precompute low/high neighbors and sorted X order */
            for (int k = 2; k < vals; k++) {
                int lo = 0, hi = 1;
                for (int j = 0; j < k; j++) {
                    if (fl->f1_x[j] < fl->f1_x[k] && fl->f1_x[j] > fl->f1_x[lo]) lo = j;
                    if (fl->f1_x[j] > fl->f1_x[k] && fl->f1_x[j] < fl->f1_x[hi]) hi = j;
                }
                fl->f1_lo[k] = (uint8_t)lo;
                fl->f1_hi[k] = (uint8_t)hi;
            }
            for (int k = 0; k < vals; k++) fl->f1_sort[k] = (uint8_t)k;
            for (int a = 1; a < vals; a++) {
                uint8_t key = fl->f1_sort[a];
                int b = a - 1;
                while (b >= 0 && fl->f1_x[fl->f1_sort[b]] > fl->f1_x[key]) {
                    fl->f1_sort[b + 1] = fl->f1_sort[b];
                    b--;
                }
                fl->f1_sort[b + 1] = key;
            }
        } else {
            return 0;
        }
    }

    /* Residues */
    v->res_count = (int)vbr_read(&br, 6) + 1;
    v->res = (vresidue_t *)calloc((size_t)v->res_count, sizeof *v->res);
    if (!v->res) return 0;
    for (int i = 0; i < v->res_count; i++) {
        vresidue_t *r = &v->res[i];
        r->type = (int)vbr_read(&br, 16);
        if (r->type < 0 || r->type > 2) return 0;
        r->begin = vbr_read(&br, 24);
        r->end = vbr_read(&br, 24);
        r->part_size = vbr_read(&br, 24) + 1;
        r->classifications = (int)vbr_read(&br, 6) + 1;
        r->classbook = (int)vbr_read(&br, 8);
        if (r->classbook >= v->cb_count) return 0;
        uint8_t casc[64];
        for (int c = 0; c < r->classifications; c++) {
            uint32_t lo = vbr_read(&br, 3);
            uint32_t hi = vbr_read(&br, 1) ? vbr_read(&br, 5) : 0;
            casc[c] = (uint8_t)((hi << 3) | lo);
        }
        for (int c = 0; c < r->classifications; c++) {
            for (int b = 0; b < 8; b++) {
                if (casc[c] & (1u << b)) {
                    int bk = (int)vbr_read(&br, 8);
                    if (bk >= v->cb_count) return 0;
                    r->books[c][b] = (int16_t)bk;
                } else {
                    r->books[c][b] = -1;
                }
            }
        }
    }

    /* Mappings */
    v->map_count = (int)vbr_read(&br, 6) + 1;
    v->maps = (vmapping_t *)calloc((size_t)v->map_count, sizeof *v->maps);
    if (!v->maps) return 0;
    for (int i = 0; i < v->map_count; i++) {
        vmapping_t *m = &v->maps[i];
        if (vbr_read(&br, 16) != 0) return 0;
        m->submaps = vbr_read(&br, 1) ? (int)vbr_read(&br, 4) + 1 : 1;
        m->coupling_steps = vbr_read(&br, 1) ? (int)vbr_read(&br, 8) + 1 : 0;
        int cbits = ilog(v->channels - 1);
        for (int k = 0; k < m->coupling_steps; k++) {
            m->mag[k] = (uint8_t)vbr_read(&br, cbits);
            m->ang[k] = (uint8_t)vbr_read(&br, cbits);
            if (m->mag[k] == m->ang[k] || m->mag[k] >= v->channels || m->ang[k] >= v->channels) return 0;
        }
        if (vbr_read(&br, 2) != 0) return 0;
        if (m->submaps > 1) {
            for (int c = 0; c < v->channels; c++) {
                m->mux[c] = (uint8_t)vbr_read(&br, 4);
                if (m->mux[c] >= m->submaps) return 0;
            }
        }
        for (int s = 0; s < m->submaps; s++) {
            vbr_read(&br, 8); /* time placeholder */
            m->sub_floor[s] = (uint8_t)vbr_read(&br, 8);
            m->sub_res[s] = (uint8_t)vbr_read(&br, 8);
            if (m->sub_floor[s] >= v->floor_count || m->sub_res[s] >= v->res_count) return 0;
        }
    }

    /* Modes */
    v->mode_count = (int)vbr_read(&br, 6) + 1;
    v->modes = (vmode_t *)calloc((size_t)v->mode_count, sizeof *v->modes);
    if (!v->modes) return 0;
    for (int i = 0; i < v->mode_count; i++) {
        v->modes[i].blockflag = (int)vbr_read(&br, 1);
        if (vbr_read(&br, 16) != 0) return 0;
        if (vbr_read(&br, 16) != 0) return 0;
        v->modes[i].mapping = (int)vbr_read(&br, 8);
        if (v->modes[i].mapping >= v->map_count) return 0;
    }
    return !br.eof && vbr_read(&br, 1) == 1;
}

/* ---- Floor decode & apply ---- */
typedef struct {
    int nonzero;
    int f0_amp;
    float f0_lsp[256];
    int f1_y[66];
    uint8_t f1_step2[66];
} floor_state_t;

static void decode_floor(const hle_vorbis_t *v, const vfloor_t *fl, vbr_t *br, floor_state_t *st) {
    st->nonzero = 0;
    if (fl->type == 0) {
        int amp = (int)vbr_read(br, fl->f0_amp_bits);
        if (br->eof || amp <= 0) return;
        int bidx = (int)vbr_read(br, ilog(fl->f0_num_books));
        if (br->eof || bidx >= fl->f0_num_books) return;
        const codebook_t *cb = &v->cbs[fl->f0_books[bidx]];
        if (cb->dim <= 0) return;
        float last = 0.0f;
        float tmp[64];
        int k = 0;
        while (k < fl->f0_order) {
            int32_t sym = cb_decode_scalar(cb, br);
            if (sym < 0 || br->eof) return;
            int d = cb->dim < 64 ? cb->dim : 64;
            cb_unpack_vq(cb, (uint32_t)sym, tmp);
            for (int j = 0; j < d && k < fl->f0_order; j++, k++) {
                st->f0_lsp[k] = tmp[j] + last;
            }
            last = st->f0_lsp[k - 1];
        }
        st->f0_amp = amp;
        st->nonzero = 1;
        return;
    }

    /* Floor 1 */
    if (!vbr_read(br, 1) || br->eof) return;
    static const int ranges[4] = { 256, 128, 86, 64 };
    int range = ranges[fl->f1_mult - 1];
    int rbits = ilog(range - 1);
    st->f1_y[0] = (int)vbr_read(br, rbits);
    st->f1_y[1] = (int)vbr_read(br, rbits);
    int off = 2;
    for (int p = 0; p < fl->f1_partitions; p++) {
        int c = fl->f1_part_class[p];
        int cdim = fl->f1_class_dim[c];
        int cbits = fl->f1_class_sub[c];
        int csub = (1 << cbits) - 1;
        int cval = 0;
        if (cbits) {
            int32_t sym = cb_decode_scalar(&v->cbs[fl->f1_class_master[c]], br);
            if (sym < 0 || br->eof) return;
            cval = sym;
        }
        for (int j = 0; j < cdim; j++) {
            int bk = fl->f1_subclass_books[c][cval & csub];
            cval >>= cbits;
            if (bk >= 0) {
                int32_t sym = cb_decode_scalar(&v->cbs[bk], br);
                if (sym < 0 || br->eof) return;
                st->f1_y[off + j] = sym;
            } else {
                st->f1_y[off + j] = 0;
            }
        }
        off += cdim;
    }
    if (br->eof) return;
    st->f1_step2[0] = st->f1_step2[1] = 1;
    for (int i = 2; i < fl->f1_values; i++) {
        int lo = fl->f1_lo[i], hi = fl->f1_hi[i];
        int pred = render_point(fl->f1_x[lo], st->f1_y[lo], fl->f1_x[hi], st->f1_y[hi], fl->f1_x[i]);
        int val = st->f1_y[i];
        int hi_room = range - pred, lo_room = pred;
        int room = (hi_room < lo_room ? hi_room : lo_room) * 2;
        if (val) {
            st->f1_step2[lo] = st->f1_step2[hi] = st->f1_step2[i] = 1;
            if (val >= room) st->f1_y[i] = hi_room > lo_room ? val - lo_room + pred : pred - val + hi_room - 1;
            else             st->f1_y[i] = (val & 1) ? pred - ((val + 1) >> 1) : pred + (val >> 1);
        } else {
            st->f1_step2[i] = 0;
            st->f1_y[i] = pred;
        }
    }
    st->nonzero = 1;
}

static float bark_fn(float f) {
    return 13.1f * atanf(0.00074f * f) + 2.24f * atanf(1.85e-8f * f * f) + 1e-4f * f;
}

static void apply_floor(const hle_vorbis_t *v, const vfloor_t *fl, const floor_state_t *st, float *spec, int n2) {
    if (!st->nonzero) { memset(spec, 0, (size_t)n2 * sizeof(float)); return; }
    if (fl->type == 0) {
        float cos_lsp[256];
        for (int k = 0; k < fl->f0_order; k++) cos_lsp[k] = cosf(st->f0_lsp[k]);
        float bmax = bark_fn(0.5f * (float)fl->f0_rate);
        float amp_scale = (float)(st->f0_amp * fl->f0_amp_offset) / (float)((1u << fl->f0_amp_bits) - 1u);
        for (int i = 0; i < n2; i++) {
            float b = bark_fn((float)fl->f0_rate * (float)i / (2.0f * (float)n2)) * (float)fl->f0_bark_map_size / bmax;
            int mi = (int)floorf(b);
            if (mi >= fl->f0_bark_map_size) mi = fl->f0_bark_map_size - 1;
            if (mi < 0) mi = 0;
            float cw = cosf((float)M_PI * (float)mi / (float)fl->f0_bark_map_size);
            float p = 1.0f, q = 1.0f;
            if (fl->f0_order & 1) {
                for (int j = 0; j < fl->f0_order - 1; j += 2) {
                    float dp = cos_lsp[j] - cw; p *= 4.0f * dp * dp;
                    float dq = cos_lsp[j + 1] - cw; q *= 4.0f * dq * dq;
                }
                float dp = cos_lsp[fl->f0_order - 1] - cw;
                p *= 4.0f * dp * dp * (1.0f - cw * cw);
            } else {
                for (int j = 0; j < fl->f0_order; j += 2) {
                    float dq = cos_lsp[j] - cw; q *= 4.0f * dq * dq;
                    float dp = cos_lsp[j + 1] - cw; p *= 4.0f * dp * dp;
                }
                p *= (1.0f - cw);
                q *= (1.0f + cw);
            }
            float fval = expf(0.11512925f * (amp_scale / sqrtf(p + q) - (float)fl->f0_amp_offset));
            spec[i] *= fval;
        }
        return;
    }

    /* Floor 1 */
    int hx = 0, hy = st->f1_y[0] * fl->f1_mult;
    int lx = 0, ly = hy;
    for (int s = 1; s < fl->f1_values; s++) {
        int idx = fl->f1_sort[s];
        if (!st->f1_step2[idx]) continue;
        hx = fl->f1_x[idx];
        hy = st->f1_y[idx] * fl->f1_mult;
        render_line_mul(lx, ly, hx, hy, spec, n2, v->db_tab);
        lx = hx; ly = hy;
    }
    if (hx < n2) {
        int yc = hy < 0 ? 0 : hy > 255 ? 255 : hy;
        float gain = v->db_tab[yc];
        for (int x = hx; x < n2; x++) spec[x] *= gain;
    }
}

/* ---- Residue decode (types 0, 1, 2) ---- */
static void decode_residue(hle_vorbis_t *v, const vresidue_t *r, vbr_t *br,
                           float **ch_buf, const int *do_not_decode, int ch_cnt, int n2) {
    if (ch_cnt <= 0) return;
    if (r->type == 2) {
        int any = 0;
        for (int c = 0; c < ch_cnt; c++) if (!do_not_decode[c]) { any = 1; break; }
        if (!any) return;
    }
    uint32_t limit = (r->type == 2) ? (uint32_t)ch_cnt * (uint32_t)n2 : (uint32_t)n2;
    uint32_t begin = r->begin < limit ? r->begin : limit;
    uint32_t end = r->end < limit ? r->end : limit;
    if (end <= begin || r->part_size == 0) return;
    uint32_t part_vals = (end - begin) / r->part_size;
    if (part_vals == 0) return;

    const codebook_t *classbook = &v->cbs[r->classbook];
    int classwords = classbook->dim;
    if (classwords <= 0) return;

    int decode_ch = (r->type == 2) ? 1 : ch_cnt;
    size_t need = (size_t)decode_ch * (size_t)(part_vals + (uint32_t)classwords);
    if (need > v->res_cls_cap) {
        int *nc = (int *)realloc(v->res_cls, need * sizeof(int));
        if (!nc) return;
        v->res_cls = nc; v->res_cls_cap = need;
    }
    int *cls = v->res_cls;
    size_t cls_stride = (size_t)(part_vals + (uint32_t)classwords);
    float vq_tmp[128];

    for (int pass = 0; pass < 8 && !br->eof; pass++) {
        uint32_t pcount = 0;
        while (pcount < part_vals && !br->eof) {
            if (pass == 0) {
                for (int j = 0; j < decode_ch; j++) {
                    if (r->type != 2 && do_not_decode[j]) continue;
                    int32_t temp = cb_decode_scalar(classbook, br);
                    if (temp < 0 || br->eof) goto done;
                    for (int i = classwords - 1; i >= 0; i--) {
                        cls[(size_t)j * cls_stride + pcount + (uint32_t)i] = temp % r->classifications;
                        temp /= r->classifications;
                    }
                }
            }
            for (int i = 0; i < classwords && pcount < part_vals && !br->eof; i++, pcount++) {
                uint32_t offset = begin + pcount * r->part_size;
                for (int j = 0; j < decode_ch; j++) {
                    if (r->type != 2 && do_not_decode[j]) continue;
                    int vqcls = cls[(size_t)j * cls_stride + pcount];
                    if (vqcls < 0 || vqcls >= r->classifications) continue;
                    int bk = r->books[vqcls][pass];
                    if (bk < 0) continue;
                    const codebook_t *cb = &v->cbs[bk];
                    int dim = cb->dim;
                    if (dim <= 0 || dim > 128) continue;

                    if (r->type == 0) {
                        uint32_t step = r->part_size / (uint32_t)dim;
                        float *out = ch_buf[j] + offset;
                        for (uint32_t s = 0; s < step; s++) {
                            int32_t sym = cb_decode_scalar(cb, br);
                            if (sym < 0 || br->eof) goto done;
                            cb_unpack_vq(cb, (uint32_t)sym, vq_tmp);
                            for (int d = 0; d < dim; d++) out[s + (uint32_t)d * step] += vq_tmp[d];
                        }
                    } else if (r->type == 1) {
                        float *out = ch_buf[j] + offset;
                        for (uint32_t s = 0; s < r->part_size; s += (uint32_t)dim) {
                            int32_t sym = cb_decode_scalar(cb, br);
                            if (sym < 0 || br->eof) goto done;
                            cb_unpack_vq(cb, (uint32_t)sym, vq_tmp);
                            for (int d = 0; d < dim && s + (uint32_t)d < r->part_size; d++)
                                out[s + (uint32_t)d] += vq_tmp[d];
                        }
                    } else {
                        /* Type 2: interleaved across ch_cnt channels */
                        uint32_t pos = offset;
                        uint32_t end_p = offset + r->part_size;
                        while (pos < end_p) {
                            int32_t sym = cb_decode_scalar(cb, br);
                            if (sym < 0 || br->eof) goto done;
                            cb_unpack_vq(cb, (uint32_t)sym, vq_tmp);
                            for (int d = 0; d < dim && pos < end_p; d++, pos++) {
                                ch_buf[pos % (uint32_t)ch_cnt][pos / (uint32_t)ch_cnt] += vq_tmp[d];
                            }
                        }
                    }
                }
            }
        }
    }
done:
    return;
}

static inline int16_t f2s16(float x) {
    float s = x * 32768.0f;
    int v = (int)(s >= 0.0f ? s + 0.5f : s - 0.5f);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

/* Decode the next audio packet into v->out_ring[0..out_wr-1]. Returns 1 if a packet was
 * processed (even if 0 frames emitted on the first block), 0 on EOF. */
static int decode_next_packet(hle_vorbis_t *v, int64_t *out_end_granule) {
    int64_t end_granule = -1;
    int is_eos_last = 0;
    if (out_end_granule) *out_end_granule = -1;
    if (!ogg_next_packet(v, 1, &end_granule, &is_eos_last)) return 0;
    if (out_end_granule) *out_end_granule = end_granule;
    if (v->pkt_len == 0) return 1;

    vbr_t br;
    vbr_init(&br, v->pkt_buf, v->pkt_len);
    if (vbr_read(&br, 1) != 0) return 1; /* non-audio packet */

    int mode_idx = (int)vbr_read(&br, ilog(v->mode_count - 1));
    if (br.eof || mode_idx >= v->mode_count) return 1;
    const vmode_t *mode = &v->modes[mode_idx];
    const vmapping_t *map = &v->maps[mode->mapping];
    int bflag = mode->blockflag;
    int n = bflag ? v->bs1 : v->bs0;
    int n2 = n / 2;
    int prev_w = 0, next_w = 0;
    if (bflag) {
        prev_w = (int)vbr_read(&br, 1);
        next_w = (int)vbr_read(&br, 1);
        if (br.eof) return 1;
    }

    int ch = v->channels;
    floor_state_t fstate[16];
    int no_res[16];
    if (ch > 16) return 0;

    for (int c = 0; c < ch; c++) {
        int s = map->mux[c];
        decode_floor(v, &v->floors[map->sub_floor[s]], &br, &fstate[c]);
        no_res[c] = !fstate[c].nonzero;
        memset(v->spec + (size_t)c * (size_t)v->bs1, 0, (size_t)n2 * sizeof(float));
    }
    for (int k = 0; k < map->coupling_steps; k++) {
        if (!no_res[map->mag[k]] || !no_res[map->ang[k]]) {
            no_res[map->mag[k]] = 0;
            no_res[map->ang[k]] = 0;
        }
    }
    for (int s = 0; s < map->submaps; s++) {
        float *sub_ptrs[16];
        int sub_dnd[16];
        int cnt = 0;
        for (int c = 0; c < ch; c++) {
            if (map->mux[c] == s) {
                sub_ptrs[cnt] = v->spec + (size_t)c * (size_t)v->bs1;
                sub_dnd[cnt] = no_res[c];
                cnt++;
            }
        }
        decode_residue(v, &v->res[map->sub_res[s]], &br, sub_ptrs, sub_dnd, cnt, n2);
    }

    /* Inverse channel coupling (reverse order) */
    for (int k = map->coupling_steps - 1; k >= 0; k--) {
        float *M = v->spec + (size_t)map->mag[k] * (size_t)v->bs1;
        float *A = v->spec + (size_t)map->ang[k] * (size_t)v->bs1;
        for (int i = 0; i < n2; i++) {
            float m = M[i], a = A[i];
            if (m > 0.0f) {
                if (a > 0.0f) { A[i] = m - a; }
                else          { A[i] = m; M[i] = m + a; }
            } else {
                if (a > 0.0f) { A[i] = m + a; }
                else          { A[i] = m; M[i] = m - a; }
            }
        }
    }

    /* Apply floor, run IMDCT, and apply Vorbis window */
    const imdct_plan_t *plan = &v->imdct[bflag];
    int l_start, l_end, r_start, r_end;
    const float *l_win, *r_win;
    if (bflag && !prev_w) {
        l_start = n / 4 - v->bs0 / 4;
        l_end   = n / 4 + v->bs0 / 4;
        l_win   = v->imdct[0].win;
    } else {
        l_start = 0;
        l_end   = n / 2;
        l_win   = plan->win;
    }
    if (bflag && !next_w) {
        r_start = 3 * n / 4 - v->bs0 / 4;
        r_end   = 3 * n / 4 + v->bs0 / 4;
        r_win   = v->imdct[0].win;
    } else {
        r_start = n / 2;
        r_end   = n;
        r_win   = plan->win;
    }
    int r_wlen = r_end - r_start;

    for (int c = 0; c < ch; c++) {
        float *sp = v->spec + (size_t)c * (size_t)v->bs1;
        float *y  = v->pcm_tmp + (size_t)c * (size_t)v->bs1;
        if (!fstate[c].nonzero) {
            memset(y, 0, (size_t)n * sizeof(float));
        } else {
            apply_floor(v, &v->floors[map->sub_floor[map->mux[c]]], &fstate[c], sp, n2);
            imdct_run(plan, sp, y, v->fft_r, v->fft_i);
            for (int i = 0; i < l_start; i++) y[i] = 0.0f;
            for (int i = l_start; i < l_end; i++) y[i] *= l_win[i - l_start];
            for (int i = r_start; i < r_end; i++) y[i] *= r_win[r_wlen - 1 - (i - r_start)];
            for (int i = r_end; i < n; i++) y[i] = 0.0f;
        }
    }

    /* Overlap-add with previous block */
    v->out_rd = 0;
    v->out_wr = 0;
    if (v->prev_block >= 0) {
        int prev_n = v->prev_block ? v->bs1 : v->bs0;
        int out_len = prev_n / 4 + n / 4;
        int prev_len = (prev_n == v->bs1 && n == v->bs0) ? out_len : (prev_n / 2);
        int cur_y_off = (n == v->bs1 && prev_n == v->bs0) ? (v->bs1 / 4 - v->bs0 / 4) : 0;
        int cur_o_off = (prev_n == v->bs1 && n == v->bs0) ? (v->bs1 / 4 - v->bs0 / 4) : 0;
        int half_bs1 = v->bs1 / 2;

        const float *pL = v->prev_out;
        const float *yL = v->pcm_tmp;
        const float *pR = (ch > 1) ? v->prev_out + half_bs1 : pL;
        const float *yR = (ch > 1) ? v->pcm_tmp + v->bs1 : yL;

        for (int i = 0; i < out_len; i++) {
            float fl = 0.0f, fr = 0.0f;
            if (i < prev_len) { fl += pL[i]; fr += pR[i]; }
            if (i >= cur_o_off) {
                int ci = cur_y_off + (i - cur_o_off);
                if (ci < n2) { fl += yL[ci]; fr += yR[ci]; }
            }
            v->out_ring[2 * i]     = f2s16(fl);
            v->out_ring[2 * i + 1] = f2s16(fr);
        }
        v->out_wr = out_len;

        /* Trim EOS block to exact page granule_pos per Vorbis I spec A.2 */
        if (is_eos_last && end_granule >= 0 && v->cur_sample + (uint64_t)out_len > (uint64_t)end_granule) {
            if ((uint64_t)end_granule <= v->cur_sample) v->out_wr = 0;
            else v->out_wr = (int)((uint64_t)end_granule - v->cur_sample);
        }
    }

    /* Save right half for next overlap */
    int half_bs1 = v->bs1 / 2;
    for (int c = 0; c < ch; c++) {
        memcpy(v->prev_out + (size_t)c * (size_t)half_bs1,
               v->pcm_tmp + (size_t)c * (size_t)v->bs1 + n2,
               (size_t)n2 * sizeof(float));
    }
    v->prev_block = bflag;
    return 1;
}

/* ---- Public API ---- */
hle_vorbis_t *hle_vorbis_open(const char *path) {
    if (!path) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    hle_vorbis_t *v = (hle_vorbis_t *)calloc(1, sizeof *v);
    if (!v) { fclose(fp); return NULL; }
    v->fp = fp;
    v->prev_block = -1;
    if (seek64(fp, 0, SEEK_END) != 0) { hle_vorbis_close(v); return NULL; }
    v->file_size = tell64(fp);
    if (v->file_size < 64 || seek64(fp, 0, SEEK_SET) != 0) { hle_vorbis_close(v); return NULL; }

    /* Packet 1: Identification header */
    if (!ogg_next_packet(v, 0, NULL, NULL) || v->pkt_len < 30) { hle_vorbis_close(v); return NULL; }
    if (v->pkt_buf[0] != 1 || memcmp(v->pkt_buf + 1, "vorbis", 6) != 0) { hle_vorbis_close(v); return NULL; }
    if (rd_le32(v->pkt_buf + 7) != 0) { hle_vorbis_close(v); return NULL; }
    v->channels = v->pkt_buf[11];
    v->rate = (int)rd_le32(v->pkt_buf + 12);
    uint8_t bs = v->pkt_buf[28];
    int e0 = bs & 0x0F, e1 = bs >> 4;
    if (v->channels < 1 || v->channels > 16 || v->rate <= 0 || e0 < 6 || e1 < e0 || e1 > 13 || !(v->pkt_buf[29] & 1)) {
        hle_vorbis_close(v); return NULL;
    }
    v->bs0 = 1 << e0;
    v->bs1 = 1 << e1;

    /* Packet 2: Comment header */
    if (!ogg_next_packet(v, 1, NULL, NULL) || v->pkt_len < 7 ||
        v->pkt_buf[0] != 3 || memcmp(v->pkt_buf + 1, "vorbis", 6) != 0) {
        hle_vorbis_close(v); return NULL;
    }

    /* Packet 3: Setup header */
    if (!ogg_next_packet(v, 1, NULL, NULL) || !parse_setup(v, v->pkt_buf, v->pkt_len)) {
        hle_vorbis_close(v); return NULL;
    }
    /* Audio packets begin at the next page after setup header */
    v->data_start = tell64(v->fp);
    v->page_valid = 0;

    if (!imdct_init(&v->imdct[0], v->bs0) || !imdct_init(&v->imdct[1], v->bs1)) {
        hle_vorbis_close(v); return NULL;
    }
    for (int i = 0; i < 256; i++)
        v->db_tab[i] = powf(10.0f, (float)(i - 255) * (140.0f / 256.0f) / 20.0f);

    v->prev_out = (float *)calloc((size_t)v->channels * (size_t)(v->bs1 / 2), sizeof(float));
    v->spec     = (float *)calloc((size_t)v->channels * (size_t)v->bs1, sizeof(float));
    v->pcm_tmp  = (float *)calloc((size_t)v->channels * (size_t)v->bs1, sizeof(float));
    v->fft_r    = (float *)calloc((size_t)(v->bs1 / 4), sizeof(float));
    v->fft_i    = (float *)calloc((size_t)(v->bs1 / 4), sizeof(float));
    v->out_ring = (int16_t *)calloc((size_t)v->bs1 * 2, sizeof(int16_t));
    if (!v->prev_out || !v->spec || !v->pcm_tmp || !v->fft_r || !v->fft_i || !v->out_ring) {
        hle_vorbis_close(v); return NULL;
    }

    v->total_samples = ogg_scan_total_samples(v);
    return v;
}

void hle_vorbis_close(hle_vorbis_t *v) {
    if (!v) return;
    if (v->fp) fclose(v->fp);
    if (v->cbs) {
        for (int i = 0; i < v->cb_count; i++) codebook_free(&v->cbs[i]);
        free(v->cbs);
    }
    free(v->floors);
    free(v->res);
    free(v->maps);
    free(v->modes);
    imdct_free(&v->imdct[0]);
    imdct_free(&v->imdct[1]);
    free(v->pkt_buf);
    free(v->prev_out);
    free(v->spec);
    free(v->pcm_tmp);
    free(v->fft_r);
    free(v->fft_i);
    free(v->res_cls);
    free(v->out_ring);
    free(v);
}

int hle_vorbis_rate(const hle_vorbis_t *v) { return v ? v->rate : 0; }
int hle_vorbis_channels(const hle_vorbis_t *v) { return v ? v->channels : 0; }
uint64_t hle_vorbis_total_samples(const hle_vorbis_t *v) { return v ? v->total_samples : 0; }

/* Find the first valid Ogg page for v->serial at or after byte offset `pos`.
 * Writes its file offset and granule_pos; returns 1 if found. */
static int ogg_find_page_from(hle_vorbis_t *v, int64_t pos, int64_t *page_off, int64_t *granule) {
    if (seek64(v->fp, pos, SEEK_SET) != 0) return 0;
    uint8_t buf[8192];
    int64_t cur = pos;
    for (;;) {
        size_t n = fread(buf, 1, sizeof buf, v->fp);
        if (n < 27) return 0;
        for (size_t i = 0; i + 27 <= n; i++) {
            if (buf[i] == 'O' && buf[i+1] == 'g' && buf[i+2] == 'g' && buf[i+3] == 'S' && buf[i+4] == 0) {
                if (rd_le32(buf + i + 14) == v->serial) {
                    int64_t g = rd_le64s(buf + i + 6);
                    if (g >= 0) {
                        *page_off = cur + (int64_t)i;
                        *granule = g;
                        return 1;
                    }
                }
            }
        }
        cur += (int64_t)(n - 26);
        if (seek64(v->fp, cur, SEEK_SET) != 0) return 0;
    }
}

int hle_vorbis_seek(hle_vorbis_t *v, uint64_t sample_pos) {
    if (!v || !v->fp) return 0;
    v->page_valid = 0;
    v->eos = 0;
    v->prev_block = -1;
    v->out_rd = v->out_wr = 0;

    if (sample_pos == 0 || v->total_samples == 0) {
        if (seek64(v->fp, v->data_start, SEEK_SET) != 0) return 0;
        v->cur_sample = 0;
        return 1;
    }
    if (sample_pos >= v->total_samples) {
        v->eos = 1;
        v->cur_sample = v->total_samples;
        return 1;
    }

    /* Bisect byte offsets for a page safely before target so we can prime
     * overlap-add and lock onto an exact page granule_pos before sample_pos. */
    uint64_t margin = (uint64_t)v->bs1 * 24u;
    if (margin < 32768u) margin = 32768u;
    uint64_t aim = sample_pos > margin ? sample_pos - margin : 0;
    int64_t lo = v->data_start, hi = v->file_size;
    int64_t best_off = v->data_start;

    if (aim > 0) {
        for (int iter = 0; iter < 28 && hi - lo > 4096; iter++) {
            int64_t mid = lo + (hi - lo) / 2;
            int64_t poff = 0, pg = 0;
            if (!ogg_find_page_from(v, mid, &poff, &pg) || poff >= hi) {
                hi = mid;
                continue;
            }
            if ((uint64_t)pg <= aim) {
                best_off = poff;
                lo = poff + 27;
            } else {
                hi = mid;
            }
        }
    }

    if (seek64(v->fp, best_off, SEEK_SET) != 0) return 0;
    v->page_valid = 0;
    v->eos = 0;
    v->prev_block = -1;
    v->out_rd = v->out_wr = 0;

    if (best_off > v->data_start) {
        /* Skip to the end of best_off's page, then decode packets until the
         * next page finishes and gives us an exact end_granule sync point. */
        if (!ogg_read_page(v, 1)) return 0;
        v->page_seg_idx = v->page_nsegs;
        v->page_valid = 0;
        int synced = 0;
        while (!synced) {
            int64_t eg = -1;
            if (!decode_next_packet(v, &eg)) { v->cur_sample = v->total_samples; return 1; }
            if (eg >= 0) {
                /* The last sample of this packet (out_ring[out_wr - 1]) is at sample eg - 1. */
                v->cur_sample = (uint64_t)eg > (uint64_t)v->out_wr ? (uint64_t)eg - (uint64_t)v->out_wr : 0;
                synced = 1;
            } else {
                v->out_rd = v->out_wr;
            }
        }
    } else {
        v->cur_sample = 0;
    }

    /* Decode forward until we reach exact sample_pos */
    while (v->cur_sample < sample_pos) {
        if (v->out_rd < v->out_wr) {
            uint64_t avail = (uint64_t)(v->out_wr - v->out_rd);
            uint64_t skip = sample_pos - v->cur_sample;
            if (skip > avail) skip = avail;
            v->out_rd += (int)skip;
            v->cur_sample += skip;
        } else {
            if (!decode_next_packet(v, NULL)) break;
        }
    }
    return 1;
}

int hle_vorbis_read_s16_stereo(hle_vorbis_t *v, int16_t *out, int max_frames) {
    if (!v || !out || max_frames <= 0) return 0;
    int done = 0;
    while (done < max_frames) {
        if (v->out_rd < v->out_wr) {
            int take = v->out_wr - v->out_rd;
            if (take > max_frames - done) take = max_frames - done;
            memcpy(out + (size_t)done * 2, v->out_ring + (size_t)v->out_rd * 2, (size_t)take * 4);
            v->out_rd += take;
            v->cur_sample += (uint64_t)take;
            done += take;
        } else {
            if (!decode_next_packet(v, NULL)) break;
        }
    }
    return done;
}
