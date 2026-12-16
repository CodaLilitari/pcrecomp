/*
 * mci_cdaudio.c - portable MCI "cdaudio" implementation for win32hle.
 *
 * Plays CD audio tracks through dsound.c's hle_audio_stream_* mixer API,
 * supporting:
 *   - Ogg Vorbis track files (MUSIC/Track02.ogg, TrackNN.ogg, NN.ogg) via
 *     vorbis_dec.c (zero external dependencies)
 *   - WAV PCM track files (TrackNN.wav, NN.wav; 8/16-bit mono/stereo)
 *   - Red Book BIN/CUE disc images (*.cue + raw 2352-byte/sector *.bin)
 *
 * Implements mciSendCommandA (MCI_OPEN, MCI_CLOSE, MCI_SET, MCI_STATUS,
 * MCI_PLAY, MCI_SEEK, MCI_STOP, MCI_PAUSE, MCI_RESUME, MCI_INFO,
 * MCI_GETDEVCAPS), mciSendStringA, and mciGetErrorStringA, with full
 * TMSF/MSF/milliseconds time formats and MM_MCINOTIFY delivery.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "win32hle.h"
#include "vorbis_dec.h"

#define CD_DEV_ID                    0x4344u
#define CD_RATE                      44100u
#define CD_FRAMES_PER_SEC            75u
#define CD_SAMPLES_PER_SECTOR        588u    /* 44100 / 75 */
#define MAX_TRACKS                   99

/* Win32 MCI constants */
#define MCI_OPEN                     0x0803u
#define MCI_CLOSE                    0x0804u
#define MCI_ESCAPE                   0x0805u
#define MCI_PLAY                     0x0806u
#define MCI_SEEK                     0x0807u
#define MCI_STOP                     0x0808u
#define MCI_PAUSE                    0x0809u
#define MCI_INFO                     0x080Au
#define MCI_GETDEVCAPS               0x080Bu
#define MCI_SET                      0x080Du
#define MCI_STATUS                   0x0814u
#define MCI_RESUME                   0x0855u

#define MCI_NOTIFY                   0x00000001u
#define MCI_WAIT                     0x00000002u
#define MCI_FROM                     0x00000004u
#define MCI_TO                       0x00000008u
#define MCI_TRACK                    0x00000010u

#define MCI_OPEN_SHAREABLE           0x00000100u
#define MCI_OPEN_ELEMENT             0x00000200u
#define MCI_OPEN_ALIAS               0x00000400u
#define MCI_OPEN_TYPE_ID             0x00001000u
#define MCI_OPEN_TYPE                0x00002000u

#define MCI_DEVTYPE_CD_AUDIO         516u
#define MCI_ALL_DEVICE_ID            0xFFFFu

#define MCI_SET_DOOR_OPEN            0x00000100u
#define MCI_SET_DOOR_CLOSED          0x00000200u
#define MCI_SET_TIME_FORMAT          0x00000400u
#define MCI_SET_AUDIO                0x00000800u

#define MCI_FORMAT_MILLISECONDS      0u
#define MCI_FORMAT_MSF               2u
#define MCI_FORMAT_TMSF              10u

#define MCI_STATUS_ITEM              0x00000100u
#define MCI_STATUS_START             0x00000200u
#define MCI_STATUS_LENGTH            1u
#define MCI_STATUS_POSITION          2u
#define MCI_STATUS_NUMBER_OF_TRACKS  3u
#define MCI_STATUS_MODE              4u
#define MCI_STATUS_MEDIA_PRESENT     5u
#define MCI_STATUS_TIME_FORMAT       6u
#define MCI_STATUS_READY             7u
#define MCI_STATUS_CURRENT_TRACK     8u
#define MCI_CDA_STATUS_TYPE_TRACK    0x00004001u

#define MCI_CDA_TRACK_AUDIO          0x0000400Bu
#define MCI_CDA_TRACK_OTHER          0x0000400Cu

#define MCI_MODE_NOT_READY           524u
#define MCI_MODE_STOP                525u
#define MCI_MODE_PLAY                526u
#define MCI_MODE_PAUSE               529u

#define MCI_SEEK_TO_START            0x00000100u
#define MCI_SEEK_TO_END              0x00000200u

#define MCI_GETDEVCAPS_ITEM          0x00000100u
#define MCI_GETDEVCAPS_CAN_PLAY      0x00004002u
#define MCI_GETDEVCAPS_CAN_EJECT     0x00004007u
#define MCI_GETDEVCAPS_HAS_AUDIO     0x00004005u
#define MCI_GETDEVCAPS_DEVICE_TYPE   0x00004004u

#define MM_MCINOTIFY                 0x03B9u
#define MCI_NOTIFY_SUCCESSFUL        1u
#define MCI_NOTIFY_SUPERSEDED        2u
#define MCI_NOTIFY_ABORTED           4u

#define MCIERR_BASE                  256u
#define MCIERR_INVALID_DEVICE_ID     257u
#define MCIERR_UNRECOGNIZED_COMMAND  261u
#define MCIERR_CANNOT_LOAD_DRIVER    266u
#define MCIERR_UNSUPPORTED_FUNCTION  274u
#define MCIERR_DEVICE_NOT_READY      277u
#define MCIERR_OUTOFRANGE            282u
#define MCIERR_MISSING_PARAMETER     273u

#define MAKE_MSF(m, s, f)       (((uint32_t)(m) & 0xFFu) | (((uint32_t)(s) & 0xFFu) << 8) | (((uint32_t)(f) & 0xFFu) << 16))
#define MAKE_TMSF(t, m, s, f)   (((uint32_t)(t) & 0xFFu) | (((uint32_t)(m) & 0xFFu) << 8) | (((uint32_t)(s) & 0xFFu) << 16) | (((uint32_t)(f) & 0xFFu) << 24))
#define MSF_M(v)  ((v) & 0xFFu)
#define MSF_S(v)  (((v) >> 8) & 0xFFu)
#define MSF_F(v)  (((v) >> 16) & 0xFFu)
#define TMSF_T(v) ((v) & 0xFFu)
#define TMSF_M(v) (((v) >> 8) & 0xFFu)
#define TMSF_S(v) (((v) >> 16) & 0xFFu)
#define TMSF_F(v) (((v) >> 24) & 0xFFu)

static int seek64_cd(FILE *f, int64_t off, int whence) {
#ifdef _WIN32
    return _fseeki64(f, off, whence);
#else
    return fseeko(f, (off_t)off, whence);
#endif
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* ---- Track metadata ---- */
enum { TRK_DATA = 0, TRK_OGG = 1, TRK_WAV = 2, TRK_BIN = 3 };

typedef struct {
    int kind;
    char path[1024];
    uint64_t disc_start;        /* start frame at 44100 Hz on the virtual disc */
    uint64_t disc_frames;       /* duration in 44100 Hz frames */
    /* Source-specific fields */
    uint32_t src_rate;
    int src_channels, src_bits;
    uint64_t src_data_off;      /* byte offset of audio data (WAV or BIN) */
    uint64_t src_frames;        /* total source frames at src_rate */
} cd_track_t;

/* ---- Active track decoder handle ---- */
typedef struct {
    int track_idx;              /* 0-based index into g_tracks, or -1 */
    hle_vorbis_t *ogg;
    FILE *fp;
    uint64_t src_pos;           /* next source frame index */
    double resamp_frac;         /* fractional source position when src_rate != 44100 */
    int16_t prev_s[2], cur_s[2];
    int have_cur;
} cd_dec_t;

enum { CD_STOPPED = 0, CD_PLAYING = 1, CD_PAUSED = 2 };

static pthread_mutex_t g_cd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cd_cv   = PTHREAD_COND_INITIALIZER;
static int             g_cd_open;
static int             g_cd_state = CD_STOPPED;
static uint32_t        g_cd_fmt = MCI_FORMAT_MSF;
static uint32_t        g_notify_hwnd;
static char            g_cd_alias[64];
static char            g_cd_explicit_path[1024];
static float           g_cd_gain = 1.0f;
static int             g_cd_trace = -1;

static cd_track_t      g_tracks[MAX_TRACKS];
static int             g_num_tracks;
static uint64_t        g_disc_total_frames;

static uint64_t        g_cur_frame;         /* current logical disc frame (updated live) */
static uint64_t        g_decoded_frame;     /* how far feeder has pushed into audio stream */
static uint64_t        g_play_end;          /* stop target frame */
static int             g_eof_draining;      /* feeder reached g_play_end, waiting for ring drain */

static int             g_stream_id = -1;
static cd_dec_t        g_dec = { .track_idx = -1 };
static int             g_thread_started;
static int             g_thread_quit;
static pthread_t       g_thread;
static int             g_atexit_set;

static int cd_trace(void) {
    if (g_cd_trace < 0) {
        const char *m = getenv("HLE_MCITRACE"), *a = getenv("HLE_AUDIOTRACE");
        g_cd_trace = ((m && *m && strcmp(m, "0") != 0) || (a && *a && strcmp(a, "0") != 0)) ? 1 : 0;
    }
    return g_cd_trace;
}

static void post_notify_unlocked(uint32_t hwnd, uint32_t flag, int need_mach) {
    if (!hwnd) return;
    if (cd_trace())
        fprintf(stderr, "[mci] MM_MCINOTIFY hwnd=0x%X flag=%u dev=0x%X\n", hwnd, flag, CD_DEV_ID);
    if (need_mach) mach_enter();
    hle_post_message(hwnd, MM_MCINOTIFY, flag, CD_DEV_ID);
    if (need_mach) mach_leave();
}

/* ---- WAV probing ---- */
static int probe_wav(const char *path, uint32_t *rate, int *ch, int *bits, uint64_t *data_off, uint64_t *nframes) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f); return 0;
    }
    int got_fmt = 0, got_data = 0;
    uint16_t fmt_tag = 0, nch = 0, bps = 0;
    uint32_t sr = 0, data_sz = 0;
    uint64_t doff = 0;
    for (;;) {
        uint8_t chdr[8];
        if (fread(chdr, 1, 8, f) != 8) break;
        uint32_t csz = rd32(chdr + 4);
        if (memcmp(chdr, "fmt ", 4) == 0 && csz >= 16) {
            uint8_t fb[16];
            if (fread(fb, 1, 16, f) != 16) break;
            fmt_tag = rd16(fb + 0);
            nch = rd16(fb + 2);
            sr = rd32(fb + 4);
            bps = rd16(fb + 14);
            got_fmt = 1;
            if (csz > 16) seek64_cd(f, (int64_t)(csz - 16), SEEK_CUR);
        } else if (memcmp(chdr, "data", 4) == 0) {
#ifdef _WIN32
            doff = (uint64_t)_ftelli64(f);
#else
            doff = (uint64_t)ftello(f);
#endif
            data_sz = csz;
            got_data = 1;
            break;
        } else {
            seek64_cd(f, (int64_t)csz + (csz & 1u), SEEK_CUR);
        }
    }
    fclose(f);
    if (!got_fmt || !got_data || fmt_tag != 1 || sr == 0 || (nch != 1 && nch != 2) || (bps != 8 && bps != 16))
        return 0;
    uint32_t blk = (uint32_t)nch * (uint32_t)(bps / 8);
    *rate = sr; *ch = nch; *bits = bps; *data_off = doff;
    *nframes = blk ? (uint64_t)data_sz / blk : 0;
    return *nframes > 0;
}

/* ---- CUE/BIN parsing ---- */
static void dir_of_path(const char *path, char *out, size_t n) {
    const char *s1 = strrchr(path, '/'), *s2 = strrchr(path, '\\');
    const char *s = s1 > s2 ? s1 : s2;
    if (!s) { snprintf(out, n, "."); return; }
    size_t l = (size_t)(s - path);
    if (l >= n) l = n - 1;
    memcpy(out, path, l);
    out[l] = 0;
}

static int join_path(char *out, size_t n, const char *dir, const char *name) {
    size_t dl = strlen(dir), nl = strlen(name);
    if (dl + 1 + nl + 1 > n) return 0;
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, name, nl + 1);
    return 1;
}

static int resolve_in_dir(const char *dir, const char *name, char *out, size_t n) {
    if (join_path(out, n, dir, name)) {
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 1;
    }
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        if (strcasecmp(e->d_name, name) == 0 && join_path(out, n, dir, e->d_name)) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static int load_cue(const char *cue_path) {
    FILE *f = fopen(cue_path, "r");
    if (!f) return 0;
    char dir[1024];
    dir_of_path(cue_path, dir, sizeof dir);

    typedef struct {
        int num, is_audio;
        char file[1024];
        uint64_t file_size;
        uint64_t idx01_sec;
        int has_idx;
    } cue_trk_t;
    cue_trk_t tmp[MAX_TRACKS];
    int ntmp = 0;
    char cur_file[1024] = "";
    uint64_t cur_fsize = 0;
    int cur = -1;

    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (strncasecmp(p, "FILE ", 5) == 0) {
            p += 5;
            while (*p && isspace((unsigned char)*p)) p++;
            char fname[512];
            size_t fl = 0;
            if (*p == '"') {
                p++;
                while (*p && *p != '"' && fl + 1 < sizeof fname) fname[fl++] = *p++;
            } else {
                while (*p && !isspace((unsigned char)*p) && fl + 1 < sizeof fname) fname[fl++] = *p++;
            }
            fname[fl] = 0;
            cur_file[0] = 0; cur_fsize = 0;
            if (resolve_in_dir(dir, fname, cur_file, sizeof cur_file)) {
                struct stat st;
                if (stat(cur_file, &st) == 0) cur_fsize = (uint64_t)st.st_size;
            }
        } else if (strncasecmp(p, "TRACK ", 6) == 0) {
            int num = 0; char type[64] = "";
            if (sscanf(p + 6, "%d %63s", &num, type) >= 2 && num >= 1 && num <= MAX_TRACKS && ntmp < MAX_TRACKS) {
                cur = ntmp++;
                memset(&tmp[cur], 0, sizeof tmp[cur]);
                tmp[cur].num = num;
                tmp[cur].is_audio = (strcasecmp(type, "AUDIO") == 0);
                snprintf(tmp[cur].file, sizeof tmp[cur].file, "%s", cur_file);
                tmp[cur].file_size = cur_fsize;
            }
        } else if (strncasecmp(p, "INDEX ", 6) == 0 && cur >= 0) {
            int idx = 0, mm = 0, ss = 0, ff = 0;
            if (sscanf(p + 6, "%d %d:%d:%d", &idx, &mm, &ss, &ff) == 4 && idx == 1) {
                tmp[cur].idx01_sec = (uint64_t)((mm * 60 + ss) * 75 + ff);
                tmp[cur].has_idx = 1;
            }
        }
    }
    fclose(f);
    if (ntmp == 0) return 0;

    int audio_count = 0;
    g_num_tracks = 0;
    uint64_t disc_cursor = 0;
    for (int i = 0; i < ntmp; i++) {
        if (!tmp[i].file[0] || !tmp[i].has_idx) continue;
        uint64_t total_sec = tmp[i].file_size / 2352u;
        uint64_t end_sec = total_sec;
        if (i + 1 < ntmp && strcmp(tmp[i].file, tmp[i + 1].file) == 0 && tmp[i + 1].has_idx)
            end_sec = tmp[i + 1].idx01_sec;
        uint64_t len_sec = end_sec > tmp[i].idx01_sec ? end_sec - tmp[i].idx01_sec : 0;
        if (len_sec == 0) continue;

        cd_track_t *t = &g_tracks[g_num_tracks++];
        memset(t, 0, sizeof *t);
        t->kind = tmp[i].is_audio ? TRK_BIN : TRK_DATA;
        snprintf(t->path, sizeof t->path, "%s", tmp[i].file);
        t->disc_start = disc_cursor;
        t->disc_frames = len_sec * CD_SAMPLES_PER_SECTOR;
        t->src_rate = CD_RATE;
        t->src_channels = 2;
        t->src_bits = 16;
        t->src_data_off = tmp[i].idx01_sec * 2352u;
        t->src_frames = t->disc_frames;
        disc_cursor += t->disc_frames;
        if (tmp[i].is_audio) audio_count++;
    }
    if (audio_count == 0) { g_num_tracks = 0; return 0; }
    g_disc_total_frames = disc_cursor;
    return 1;
}

/* Parse a filename like "Track02.ogg", "track2.wav", or "02.ogg".
 * Returns track number (1..99) and sets *kind (TRK_OGG / TRK_WAV), or 0. */
static int parse_track_filename(const char *name, int *kind) {
    size_t len = strlen(name);
    if (len < 5) return 0;
    if (strcasecmp(name + len - 4, ".ogg") == 0) *kind = TRK_OGG;
    else if (strcasecmp(name + len - 4, ".wav") == 0) *kind = TRK_WAV;
    else return 0;

    const char *p = name;
    if (strncasecmp(p, "track", 5) == 0) {
        p += 5;
        if (*p == '_' || *p == '-' || *p == ' ') p++;
    }
    const char *end = name + len - 4;
    if (p >= end) return 0;
    int num = 0;
    for (const char *q = p; q < end; q++) {
        if (!isdigit((unsigned char)*q)) return 0;
        num = num * 10 + (*q - '0');
        if (num > MAX_TRACKS) return 0;
    }
    return num;
}

static int scan_track_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;

    char cue_found[1024] = "";
    cd_track_t found[MAX_TRACKS + 1];
    int has_trk[MAX_TRACKS + 1];
    memset(found, 0, sizeof found);
    memset(has_trk, 0, sizeof has_trk);
    int max_num = 0, min_num = MAX_TRACKS + 1, audio_cnt = 0;

    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t l = strlen(e->d_name);
        if (!cue_found[0] && l > 4 && strcasecmp(e->d_name + l - 4, ".cue") == 0) {
            join_path(cue_found, sizeof cue_found, dir, e->d_name);
        }
        int kind = 0;
        int num = parse_track_filename(e->d_name, &kind);
        if (num <= 0 || num > MAX_TRACKS) continue;
        /* Prefer .ogg if both .ogg and .wav exist for the same track number */
        if (has_trk[num] && found[num].kind == TRK_OGG) continue;

        char full[1024];
        if (!join_path(full, sizeof full, dir, e->d_name)) continue;
        if (kind == TRK_OGG) {
            hle_vorbis_t *v = hle_vorbis_open(full);
            if (!v) continue;
            uint32_t sr = (uint32_t)hle_vorbis_rate(v);
            int ch = hle_vorbis_channels(v);
            uint64_t total = hle_vorbis_total_samples(v);
            hle_vorbis_close(v);
            if (!sr || !total) continue;
            found[num].kind = TRK_OGG;
            snprintf(found[num].path, sizeof found[num].path, "%s", full);
            found[num].src_rate = sr;
            found[num].src_channels = ch;
            found[num].src_bits = 16;
            found[num].src_frames = total;
            found[num].disc_frames = (sr == CD_RATE) ? total : (total * CD_RATE + sr - 1) / sr;
            if (!has_trk[num]) audio_cnt++;
            has_trk[num] = 1;
        } else if (kind == TRK_WAV) {
            uint32_t sr = 0; int ch = 0, bits = 0; uint64_t doff = 0, nfr = 0;
            if (!probe_wav(full, &sr, &ch, &bits, &doff, &nfr)) continue;
            found[num].kind = TRK_WAV;
            snprintf(found[num].path, sizeof found[num].path, "%s", full);
            found[num].src_rate = sr;
            found[num].src_channels = ch;
            found[num].src_bits = bits;
            found[num].src_data_off = doff;
            found[num].src_frames = nfr;
            found[num].disc_frames = (sr == CD_RATE) ? nfr : (nfr * CD_RATE + sr - 1) / sr;
            if (!has_trk[num]) audio_cnt++;
            has_trk[num] = 1;
        }
        if (has_trk[num]) {
            if (num > max_num) max_num = num;
            if (num < min_num) min_num = num;
        }
    }
    closedir(d);

    if (cue_found[0] && load_cue(cue_found)) return 1;
    if (audio_cnt == 0) return 0;

    /* Populate g_tracks[0..max_num-1]; tracks before min_num (e.g. Track 1 on
     * a mixed-mode game CD where audio starts at Track02.ogg) become virtual
     * data tracks so track numbering matches MCI expectations exactly. */
    g_num_tracks = max_num;
    uint64_t cursor = 0;
    for (int num = 1; num <= max_num; num++) {
        cd_track_t *dst = &g_tracks[num - 1];
        if (has_trk[num]) {
            *dst = found[num];
            dst->disc_start = cursor;
        } else {
            memset(dst, 0, sizeof *dst);
            dst->kind = TRK_DATA;
            dst->disc_start = cursor;
            dst->disc_frames = 300u * CD_SAMPLES_PER_SECTOR; /* 4-second placeholder data track */
        }
        cursor += dst->disc_frames;
    }
    g_disc_total_frames = cursor;
    return 1;
}

static int try_path(const char *path) {
    if (!path || !*path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (S_ISREG(st.st_mode)) return load_cue(path);
    if (S_ISDIR(st.st_mode)) return scan_track_dir(path);
    return 0;
}

static int discover_disc(void) {
    g_num_tracks = 0;
    g_disc_total_frames = 0;

    if (g_cd_explicit_path[0]) return try_path(g_cd_explicit_path);
    const char *envp = getenv("HLE_CDAUDIO_PATH");
    if (envp && *envp && try_path(envp)) return 1;

    char host[1024];
    if (hle_host_path("MUSIC", host, sizeof host) && try_path(host)) return 1;
    if (hle_host_path(".", host, sizeof host) && try_path(host)) return 1;

    /* Check mapped CD-ROM drives first, then C: */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 26; i++) {
            char drv = (char)('A' + i);
            uint32_t dt = hle_drive_type(drv);
            if (pass == 0 ? (dt != 5u) : (drv != 'C')) continue;
            char gpath[32];
            snprintf(gpath, sizeof gpath, "%c:\\MUSIC", drv);
            if (hle_host_path(gpath, host, sizeof host) && try_path(host)) return 1;
            snprintf(gpath, sizeof gpath, "%c:\\", drv);
            if (hle_host_path(gpath, host, sizeof host) && try_path(host)) return 1;
        }
    }
    return 0;
}

/* ---- Track decoder (OGG / WAV / BIN) ---- */
static void dec_close(void) {
    if (g_dec.ogg) { hle_vorbis_close(g_dec.ogg); g_dec.ogg = NULL; }
    if (g_dec.fp)  { fclose(g_dec.fp); g_dec.fp = NULL; }
    g_dec.track_idx = -1;
    g_dec.src_pos = 0;
    g_dec.resamp_frac = 0.0;
    g_dec.have_cur = 0;
}

static int track_index_of(uint64_t disc_frame) {
    for (int i = 0; i < g_num_tracks; i++) {
        if (disc_frame >= g_tracks[i].disc_start &&
            disc_frame < g_tracks[i].disc_start + g_tracks[i].disc_frames)
            return i;
    }
    return g_num_tracks > 0 ? g_num_tracks - 1 : -1;
}

static int dec_seek_disc(uint64_t disc_frame) {
    int ti = track_index_of(disc_frame);
    if (ti < 0) { dec_close(); return 0; }
    const cd_track_t *t = &g_tracks[ti];
    if (t->kind == TRK_DATA) { dec_close(); g_dec.track_idx = ti; return 1; }

    if (g_dec.track_idx != ti) {
        dec_close();
        if (t->kind == TRK_OGG) {
            g_dec.ogg = hle_vorbis_open(t->path);
            if (!g_dec.ogg) return 0;
        } else {
            g_dec.fp = fopen(t->path, "rb");
            if (!g_dec.fp) return 0;
        }
        g_dec.track_idx = ti;
    }

    uint64_t rel_44k = disc_frame > t->disc_start ? disc_frame - t->disc_start : 0;
    uint64_t src_pos = (t->src_rate == CD_RATE) ? rel_44k : (rel_44k * t->src_rate) / CD_RATE;
    if (src_pos > t->src_frames) src_pos = t->src_frames;

    g_dec.src_pos = src_pos;
    g_dec.resamp_frac = 0.0;
    g_dec.have_cur = 0;

    if (t->kind == TRK_OGG) {
        return hle_vorbis_seek(g_dec.ogg, src_pos);
    }
    uint32_t blk = (uint32_t)t->src_channels * (uint32_t)(t->src_bits / 8);
    return seek64_cd(g_dec.fp, (int64_t)(t->src_data_off + src_pos * blk), SEEK_SET) == 0;
}

/* Read raw stereo s16 frames at track's native src_rate. */
static int dec_read_native(const cd_track_t *t, int16_t *out, int max_frames) {
    if (g_dec.src_pos >= t->src_frames) return 0;
    uint64_t rem = t->src_frames - g_dec.src_pos;
    int want = (uint64_t)max_frames < rem ? max_frames : (int)rem;
    if (want <= 0) return 0;

    if (t->kind == TRK_OGG) {
        int got = hle_vorbis_read_s16_stereo(g_dec.ogg, out, want);
        g_dec.src_pos += (uint64_t)got;
        return got;
    }
    if (t->kind == TRK_BIN) {
        size_t got = fread(out, 4, (size_t)want, g_dec.fp);
        g_dec.src_pos += (uint64_t)got;
        return (int)got;
    }
    if (t->kind == TRK_WAV) {
        uint32_t blk = (uint32_t)t->src_channels * (uint32_t)(t->src_bits / 8);
        uint8_t raw[4096];
        int done = 0;
        while (done < want) {
            int chunk = want - done;
            if ((size_t)chunk * blk > sizeof raw) chunk = (int)(sizeof raw / blk);
            size_t got = fread(raw, blk, (size_t)chunk, g_dec.fp);
            if (!got) break;
            for (size_t i = 0; i < got; i++) {
                const uint8_t *p = raw + i * blk;
                int16_t l, r;
                if (t->src_bits == 16) {
                    l = (int16_t)rd16(p);
                    r = (t->src_channels > 1) ? (int16_t)rd16(p + 2) : l;
                } else {
                    l = (int16_t)(((int)p[0] - 128) << 8);
                    r = (t->src_channels > 1) ? (int16_t)(((int)p[1] - 128) << 8) : l;
                }
                out[2 * (done + (int)i)]     = l;
                out[2 * (done + (int)i) + 1] = r;
            }
            done += (int)got;
            g_dec.src_pos += (uint64_t)got;
        }
        return done;
    }
    return 0;
}

/* Decode `want` stereo frames at 44100 Hz starting at `g_decoded_frame`. */
static int dec_read_44k(int16_t *out, int want) {
    int written = 0;
    while (written < want && g_decoded_frame < g_play_end) {
        int ti = track_index_of(g_decoded_frame);
        if (ti < 0) break;
        const cd_track_t *t = &g_tracks[ti];
        uint64_t trk_end = t->disc_start + t->disc_frames;
        uint64_t lim = trk_end < g_play_end ? trk_end : g_play_end;
        int take = (int)((lim - g_decoded_frame) < (uint64_t)(want - written)
                         ? (lim - g_decoded_frame) : (uint64_t)(want - written));
        if (take <= 0) break;

        if (t->kind == TRK_DATA) {
            memset(out + (size_t)written * 2, 0, (size_t)take * 4);
            written += take;
            g_decoded_frame += (uint64_t)take;
            continue;
        }
        if (g_dec.track_idx != ti) {
            if (!dec_seek_disc(g_decoded_frame)) {
                memset(out + (size_t)written * 2, 0, (size_t)take * 4);
                written += take;
                g_decoded_frame += (uint64_t)take;
                continue;
            }
        }
        if (t->src_rate == CD_RATE) {
            int got = dec_read_native(t, out + (size_t)written * 2, take);
            if (got < take) memset(out + (size_t)(written + got) * 2, 0, (size_t)(take - got) * 4);
            written += take;
            g_decoded_frame += (uint64_t)take;
        } else {
            double step = (double)t->src_rate / (double)CD_RATE;
            for (int f = 0; f < take; f++) {
                while (!g_dec.have_cur || g_dec.resamp_frac >= 1.0) {
                    if (g_dec.have_cur) {
                        g_dec.prev_s[0] = g_dec.cur_s[0];
                        g_dec.prev_s[1] = g_dec.cur_s[1];
                        g_dec.resamp_frac -= 1.0;
                    }
                    int16_t s[2] = { 0, 0 };
                    int got = dec_read_native(t, s, 1);
                    if (!g_dec.have_cur) {
                        g_dec.prev_s[0] = s[0]; g_dec.prev_s[1] = s[1];
                        g_dec.cur_s[0]  = s[0]; g_dec.cur_s[1]  = s[1];
                        g_dec.have_cur = 1;
                        if (!got) break;
                    } else {
                        g_dec.cur_s[0] = s[0]; g_dec.cur_s[1] = s[1];
                        if (!got) { g_dec.resamp_frac = 0.0; break; }
                    }
                }
                float fr = (float)g_dec.resamp_frac;
                out[2 * (written + f)]     = (int16_t)((float)g_dec.prev_s[0] + ((float)g_dec.cur_s[0] - (float)g_dec.prev_s[0]) * fr);
                out[2 * (written + f) + 1] = (int16_t)((float)g_dec.prev_s[1] + ((float)g_dec.cur_s[1] - (float)g_dec.prev_s[1]) * fr);
                g_dec.resamp_frac += step;
            }
            written += take;
            g_decoded_frame += (uint64_t)take;
        }
    }
    return written;
}

static uint64_t live_pos_locked(void) {
    if (g_cd_state != CD_PLAYING || g_stream_id < 0) return g_cur_frame;
    int q = hle_audio_stream_queued(g_stream_id);
    uint64_t p = g_decoded_frame > (uint64_t)q ? g_decoded_frame - (uint64_t)q : 0;
    if (p > g_play_end) p = g_play_end;
    return p;
}

/* ---- Background feeder thread ---- */
static void *cd_feeder(void *arg) {
    (void)arg;
    int16_t pcm[2048 * 2];
    pthread_mutex_lock(&g_cd_lock);
    while (!g_thread_quit) {
        if (g_cd_state != CD_PLAYING) {
            pthread_cond_wait(&g_cd_cv, &g_cd_lock);
            continue;
        }
        if (g_stream_id < 0) {
            g_stream_id = hle_audio_stream_open((int)CD_RATE, 2);
            if (g_stream_id >= 0) hle_audio_stream_gain(g_stream_id, g_cd_gain);
        }
        int q = g_stream_id >= 0 ? hle_audio_stream_queued(g_stream_id) : 0;
        g_cur_frame = live_pos_locked();

        if (!g_eof_draining && g_decoded_frame < g_play_end) {
            if (q < 12288) {
                int n = dec_read_44k(pcm, 2048);
                if (n > 0 && g_stream_id >= 0) hle_audio_stream_push(g_stream_id, pcm, n);
                if (g_decoded_frame >= g_play_end || n == 0) g_eof_draining = 1;
                continue;
            }
        } else {
            g_eof_draining = 1;
            if (q == 0 || g_stream_id < 0) {
                /* Playback finished cleanly: stop and deliver MM_MCINOTIFY */
                g_cur_frame = g_play_end;
                g_cd_state = CD_STOPPED;
                g_eof_draining = 0;
                uint32_t hwnd = g_notify_hwnd;
                g_notify_hwnd = 0;
                pthread_mutex_unlock(&g_cd_lock);
                post_notify_unlocked(hwnd, MCI_NOTIFY_SUCCESSFUL, 1);
                pthread_mutex_lock(&g_cd_lock);
                continue;
            }
        }
        pthread_mutex_unlock(&g_cd_lock);
        usleep(10000);
        pthread_mutex_lock(&g_cd_lock);
    }
    pthread_mutex_unlock(&g_cd_lock);
    return NULL;
}

static void ensure_thread_locked(void) {
    if (!g_atexit_set) { g_atexit_set = 1; atexit(hle_mci_shutdown); }
    if (g_thread_started) return;
    g_thread_quit = 0;
    if (pthread_create(&g_thread, NULL, cd_feeder, NULL) == 0) g_thread_started = 1;
}

/* ---- Time format conversions ---- */
static uint64_t lba_to_frame(uint32_t lba) { return (uint64_t)lba * CD_SAMPLES_PER_SECTOR; }
static uint32_t frame_to_lba(uint64_t fr)  { return (uint32_t)(fr / CD_SAMPLES_PER_SECTOR); }

static uint64_t parse_time_val(uint32_t v) {
    if (g_cd_fmt == MCI_FORMAT_TMSF) {
        int t = (int)TMSF_T(v);
        if (t < 1) t = 1;
        if (t > g_num_tracks) return g_disc_total_frames;
        uint32_t sec = (TMSF_M(v) * 60u + TMSF_S(v)) * CD_FRAMES_PER_SEC + TMSF_F(v);
        uint64_t p = g_tracks[t - 1].disc_start + lba_to_frame(sec);
        return p > g_disc_total_frames ? g_disc_total_frames : p;
    }
    if (g_cd_fmt == MCI_FORMAT_MSF) {
        uint32_t sec = (MSF_M(v) * 60u + MSF_S(v)) * CD_FRAMES_PER_SEC + MSF_F(v);
        uint32_t lba = sec > 150u ? sec - 150u : 0u;
        uint64_t p = lba_to_frame(lba);
        return p > g_disc_total_frames ? g_disc_total_frames : p;
    }
    /* MCI_FORMAT_MILLISECONDS */
    uint64_t p = ((uint64_t)v * CD_RATE) / 1000u;
    return p > g_disc_total_frames ? g_disc_total_frames : p;
}

static uint32_t fmt_length(uint64_t frames) {
    if (g_cd_fmt == MCI_FORMAT_MILLISECONDS)
        return (uint32_t)((frames * 1000u) / CD_RATE);
    uint32_t sec = frame_to_lba(frames);
    return MAKE_MSF(sec / 4500u, (sec / 75u) % 60u, sec % 75u);
}

static uint32_t fmt_position(uint64_t frames) {
    if (g_cd_fmt == MCI_FORMAT_TMSF) {
        int ti = track_index_of(frames);
        if (ti < 0) return MAKE_TMSF(1, 0, 0, 0);
        uint64_t rel = frames > g_tracks[ti].disc_start ? frames - g_tracks[ti].disc_start : 0;
        uint32_t sec = frame_to_lba(rel);
        return MAKE_TMSF((uint32_t)(ti + 1), sec / 4500u, (sec / 75u) % 60u, sec % 75u);
    }
    if (g_cd_fmt == MCI_FORMAT_MSF) {
        uint32_t sec = frame_to_lba(frames) + 150u;
        return MAKE_MSF(sec / 4500u, (sec / 75u) % 60u, sec % 75u);
    }
    return (uint32_t)((frames * 1000u) / CD_RATE);
}

/* ---- Host API ---- */
void hle_mci_set_cd_gain(float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    pthread_mutex_lock(&g_cd_lock);
    g_cd_gain = gain;
    if (g_stream_id >= 0) hle_audio_stream_gain(g_stream_id, g_cd_gain);
    pthread_mutex_unlock(&g_cd_lock);
}

float hle_mci_get_cd_gain(void) {
    pthread_mutex_lock(&g_cd_lock);
    float g = g_cd_gain;
    pthread_mutex_unlock(&g_cd_lock);
    return g;
}

int hle_mci_set_cd_path(const char *path) {
    pthread_mutex_lock(&g_cd_lock);
    if (path && *path) snprintf(g_cd_explicit_path, sizeof g_cd_explicit_path, "%s", path);
    else g_cd_explicit_path[0] = 0;
    pthread_mutex_unlock(&g_cd_lock);
    return 1;
}

void hle_mci_shutdown(void) {
    pthread_mutex_lock(&g_cd_lock);
    int had_thread = g_thread_started;
    g_cd_state = CD_STOPPED;
    g_notify_hwnd = 0;
    g_thread_quit = 1;
    pthread_cond_broadcast(&g_cd_cv);
    pthread_mutex_unlock(&g_cd_lock);

    if (had_thread) {
        pthread_join(g_thread, NULL);
        pthread_mutex_lock(&g_cd_lock);
        g_thread_started = 0;
        pthread_mutex_unlock(&g_cd_lock);
    }

    pthread_mutex_lock(&g_cd_lock);
    dec_close();
    if (g_stream_id >= 0) {
        hle_audio_stream_close(g_stream_id);
        g_stream_id = -1;
    }
    g_cd_open = 0;
    g_cd_alias[0] = 0;
    pthread_mutex_unlock(&g_cd_lock);
}

/* ---- Core MCI command processor ---- */
static uint32_t mci_status_locked(uint32_t flags, uint32_t parm_va) {
    if (!parm_va) return MCIERR_MISSING_PARAMETER;
    uint32_t item = MEM32(parm_va + 8);
    uint32_t trk = MEM32(parm_va + 12);
    uint32_t ret = 0;

    switch (item) {
    case MCI_STATUS_NUMBER_OF_TRACKS:
        ret = (uint32_t)g_num_tracks;
        break;
    case MCI_STATUS_LENGTH:
        if (flags & MCI_TRACK) {
            if (trk < 1 || (int)trk > g_num_tracks) return MCIERR_OUTOFRANGE;
            ret = fmt_length(g_tracks[trk - 1].disc_frames);
        } else {
            ret = fmt_length(g_disc_total_frames);
        }
        break;
    case MCI_STATUS_POSITION:
        if (flags & MCI_TRACK) {
            if (trk < 1 || (int)trk > g_num_tracks) return MCIERR_OUTOFRANGE;
            ret = fmt_position(g_tracks[trk - 1].disc_start);
        } else if (flags & MCI_STATUS_START) {
            ret = fmt_position(0);
        } else {
            g_cur_frame = live_pos_locked();
            ret = fmt_position(g_cur_frame);
        }
        break;
    case MCI_STATUS_MODE:
        ret = g_cd_state == CD_PLAYING ? MCI_MODE_PLAY
            : g_cd_state == CD_PAUSED  ? MCI_MODE_PAUSE
            : MCI_MODE_STOP;
        break;
    case MCI_STATUS_MEDIA_PRESENT:
    case MCI_STATUS_READY:
        ret = g_num_tracks > 0 ? 1u : 0u;
        break;
    case MCI_STATUS_TIME_FORMAT:
        ret = g_cd_fmt;
        break;
    case MCI_STATUS_CURRENT_TRACK: {
        g_cur_frame = live_pos_locked();
        int ti = track_index_of(g_cur_frame);
        ret = ti >= 0 ? (uint32_t)(ti + 1) : 1u;
        break;
    }
    case MCI_CDA_STATUS_TYPE_TRACK:
        if (trk < 1 || (int)trk > g_num_tracks) return MCIERR_OUTOFRANGE;
        ret = (g_tracks[trk - 1].kind != TRK_DATA) ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
        break;
    default:
        return MCIERR_UNSUPPORTED_FUNCTION;
    }
    MEM32(parm_va + 4) = ret;
    return 0;
}

uint32_t hle_mci_send_command(uint32_t id, uint32_t msg, uint32_t flags, uint32_t parm_va) {
    if (msg == MCI_OPEN) {
        if (!parm_va) return MCIERR_MISSING_PARAMETER;
        int is_cd = 0;
        if (flags & MCI_OPEN_TYPE) {
            uint32_t dt = MEM32(parm_va + 8);
            if (flags & MCI_OPEN_TYPE_ID) {
                is_cd = ((dt & 0xFFFFu) == MCI_DEVTYPE_CD_AUDIO);
            } else if (dt) {
                const char *s = (const char *)hle_ptr(dt);
                is_cd = (s && strcasecmp(s, "cdaudio") == 0);
            }
        }
        if (!is_cd) {
            if (cd_trace()) fprintf(stderr, "[mci] MCI_OPEN non-cdaudio flags=0x%X -> unsupported\n", flags);
            return MCIERR_CANNOT_LOAD_DRIVER;
        }
        pthread_mutex_lock(&g_cd_lock);
        if (!g_cd_open) {
            if (!discover_disc()) {
                pthread_mutex_unlock(&g_cd_lock);
                if (cd_trace()) fprintf(stderr, "[mci] MCI_OPEN cdaudio: no audio tracks found\n");
                return MCIERR_DEVICE_NOT_READY;
            }
            g_cd_open = 1;
            g_cd_state = CD_STOPPED;
            g_cd_fmt = MCI_FORMAT_MSF;
            g_notify_hwnd = 0;
            g_cur_frame = 0;
            for (int i = 0; i < g_num_tracks; i++) {
                if (g_tracks[i].kind != TRK_DATA) { g_cur_frame = g_tracks[i].disc_start; break; }
            }
            g_decoded_frame = g_cur_frame;
            g_play_end = g_disc_total_frames;
            g_eof_draining = 0;
            ensure_thread_locked();
        }
        if ((flags & MCI_OPEN_ALIAS) && MEM32(parm_va + 16)) {
            const char *al = (const char *)hle_ptr(MEM32(parm_va + 16));
            if (al) snprintf(g_cd_alias, sizeof g_cd_alias, "%s", al);
        }
        MEM32(parm_va + 4) = CD_DEV_ID;
        int ntrk = g_num_tracks;
        pthread_mutex_unlock(&g_cd_lock);
        if (cd_trace()) {
            fprintf(stderr, "[mci] MCI_OPEN cdaudio -> id=0x%X (%d tracks, %.1fs total)\n",
                    CD_DEV_ID, ntrk, (double)g_disc_total_frames / CD_RATE);
            for (int i = 0; i < ntrk; i++)
                fprintf(stderr, "  track %02d: %s %.2fs %s\n", i + 1,
                        g_tracks[i].kind == TRK_DATA ? "DATA" : g_tracks[i].kind == TRK_OGG ? "OGG" :
                        g_tracks[i].kind == TRK_WAV ? "WAV" : "BIN",
                        (double)g_tracks[i].disc_frames / CD_RATE, g_tracks[i].path);
        }
        if ((flags & MCI_NOTIFY) && MEM32(parm_va + 0))
            post_notify_unlocked(MEM32(parm_va + 0), MCI_NOTIFY_SUCCESSFUL, 0);
        return 0;
    }

    if (id != CD_DEV_ID && id != MCI_ALL_DEVICE_ID) return MCIERR_INVALID_DEVICE_ID;

    uint32_t err = 0;
    uint32_t deferred_hwnd = 0, deferred_flag = 0;
    int send_immediate_notify = 0;

    pthread_mutex_lock(&g_cd_lock);
    if (!g_cd_open) {
        pthread_mutex_unlock(&g_cd_lock);
        return MCIERR_INVALID_DEVICE_ID;
    }

    switch (msg) {
    case MCI_CLOSE:
        g_cd_state = CD_STOPPED;
        g_eof_draining = 0;
        if (g_stream_id >= 0) hle_audio_stream_clear(g_stream_id);
        dec_close();
        deferred_hwnd = g_notify_hwnd; deferred_flag = MCI_NOTIFY_ABORTED; g_notify_hwnd = 0;
        g_cd_open = 0;
        g_cd_alias[0] = 0;
        if (cd_trace()) fprintf(stderr, "[mci] MCI_CLOSE\n");
        send_immediate_notify = 1;
        break;

    case MCI_SET:
        if (flags & MCI_SET_TIME_FORMAT) {
            if (!parm_va) { err = MCIERR_MISSING_PARAMETER; break; }
            uint32_t tf = MEM32(parm_va + 4);
            if (tf == MCI_FORMAT_MILLISECONDS || tf == MCI_FORMAT_MSF || tf == MCI_FORMAT_TMSF) {
                g_cd_fmt = tf;
                if (cd_trace()) fprintf(stderr, "[mci] MCI_SET time_format=%u\n", tf);
            } else {
                err = MCIERR_OUTOFRANGE;
            }
        }
        send_immediate_notify = 1;
        break;

    case MCI_STATUS:
        err = mci_status_locked(flags, parm_va);
        send_immediate_notify = 1;
        break;

    case MCI_PLAY: {
        uint64_t from, to;
        int resuming = (g_cd_state == CD_PAUSED && !(flags & (MCI_FROM | MCI_TO)));
        if (flags & MCI_FROM) {
            if (!parm_va) { err = MCIERR_MISSING_PARAMETER; break; }
            from = parse_time_val(MEM32(parm_va + 4));
        } else {
            from = live_pos_locked();
        }
        if (flags & MCI_TO) {
            if (!parm_va) { err = MCIERR_MISSING_PARAMETER; break; }
            to = parse_time_val(MEM32(parm_va + 8));
        } else if (resuming && g_play_end > from) {
            to = g_play_end;
        } else {
            to = g_disc_total_frames;
        }
        if (to <= from) { err = MCIERR_OUTOFRANGE; break; }

        if (g_notify_hwnd) {
            deferred_hwnd = g_notify_hwnd;
            deferred_flag = MCI_NOTIFY_SUPERSEDED;
            g_notify_hwnd = 0;
        }
        if (g_stream_id >= 0) hle_audio_stream_clear(g_stream_id);
        g_cur_frame = from;
        g_decoded_frame = from;
        g_play_end = to;
        g_eof_draining = 0;
        dec_seek_disc(from);
        if ((flags & MCI_NOTIFY) && parm_va) g_notify_hwnd = MEM32(parm_va + 0);
        g_cd_state = CD_PLAYING;
        pthread_cond_broadcast(&g_cd_cv);
        if (cd_trace())
            fprintf(stderr, "[mci] MCI_PLAY flags=0x%X from=%.2fs to=%.2fs track=%d notify=0x%X\n",
                    flags, (double)from / CD_RATE, (double)to / CD_RATE,
                    track_index_of(from) + 1, g_notify_hwnd);
        break;
    }

    case MCI_STOP:
        g_cur_frame = live_pos_locked();
        g_cd_state = CD_STOPPED;
        g_eof_draining = 0;
        if (g_stream_id >= 0) hle_audio_stream_clear(g_stream_id);
        if (g_notify_hwnd) { deferred_hwnd = g_notify_hwnd; deferred_flag = MCI_NOTIFY_ABORTED; g_notify_hwnd = 0; }
        if (cd_trace()) fprintf(stderr, "[mci] MCI_STOP at %.2fs\n", (double)g_cur_frame / CD_RATE);
        send_immediate_notify = 1;
        break;

    case MCI_PAUSE:
        if (g_cd_state == CD_PLAYING) {
            g_cur_frame = live_pos_locked();
            g_decoded_frame = g_cur_frame;
            g_cd_state = CD_PAUSED;
            g_eof_draining = 0;
            if (g_stream_id >= 0) hle_audio_stream_clear(g_stream_id);
            if (g_notify_hwnd) { deferred_hwnd = g_notify_hwnd; deferred_flag = MCI_NOTIFY_ABORTED; g_notify_hwnd = 0; }
        }
        if (cd_trace()) fprintf(stderr, "[mci] MCI_PAUSE at %.2fs\n", (double)g_cur_frame / CD_RATE);
        send_immediate_notify = 1;
        break;

    case MCI_RESUME:
        if (g_cd_state == CD_PAUSED && g_cur_frame < g_play_end) {
            g_decoded_frame = g_cur_frame;
            g_eof_draining = 0;
            dec_seek_disc(g_cur_frame);
            g_cd_state = CD_PLAYING;
            pthread_cond_broadcast(&g_cd_cv);
        }
        if (cd_trace()) fprintf(stderr, "[mci] MCI_RESUME at %.2fs\n", (double)g_cur_frame / CD_RATE);
        send_immediate_notify = 1;
        break;

    case MCI_SEEK: {
        g_cd_state = CD_STOPPED;
        g_eof_draining = 0;
        if (g_stream_id >= 0) hle_audio_stream_clear(g_stream_id);
        if (g_notify_hwnd) { deferred_hwnd = g_notify_hwnd; deferred_flag = MCI_NOTIFY_ABORTED; g_notify_hwnd = 0; }
        if (flags & MCI_SEEK_TO_START) g_cur_frame = 0;
        else if (flags & MCI_SEEK_TO_END) g_cur_frame = g_disc_total_frames;
        else if ((flags & MCI_TO) && parm_va) g_cur_frame = parse_time_val(MEM32(parm_va + 4));
        g_decoded_frame = g_cur_frame;
        if (cd_trace()) fprintf(stderr, "[mci] MCI_SEEK to %.2fs\n", (double)g_cur_frame / CD_RATE);
        send_immediate_notify = 1;
        break;
    }

    case MCI_GETDEVCAPS:
        if (!parm_va) { err = MCIERR_MISSING_PARAMETER; break; }
        switch (MEM32(parm_va + 8)) {
        case MCI_GETDEVCAPS_CAN_PLAY:
        case MCI_GETDEVCAPS_HAS_AUDIO:
        case MCI_GETDEVCAPS_CAN_EJECT:
            MEM32(parm_va + 4) = 1u;
            break;
        case MCI_GETDEVCAPS_DEVICE_TYPE:
            MEM32(parm_va + 4) = MCI_DEVTYPE_CD_AUDIO;
            break;
        default:
            MEM32(parm_va + 4) = 0u;
            break;
        }
        send_immediate_notify = 1;
        break;

    case MCI_INFO:
        if (parm_va && MEM32(parm_va + 4) && MEM32(parm_va + 8)) {
            char *dst = (char *)hle_ptr(MEM32(parm_va + 4));
            snprintf(dst, MEM32(parm_va + 8), "HLE CD Audio");
        }
        send_immediate_notify = 1;
        break;

    default:
        send_immediate_notify = 1;
        break;
    }
    pthread_mutex_unlock(&g_cd_lock);

    if (deferred_hwnd) post_notify_unlocked(deferred_hwnd, deferred_flag, 0);
    if (!err && send_immediate_notify && (flags & MCI_NOTIFY) && parm_va && MEM32(parm_va + 0))
        post_notify_unlocked(MEM32(parm_va + 0), MCI_NOTIFY_SUCCESSFUL, 0);
    return err;
}

/* ---- mciSendStringA ---- */
static uint32_t parse_str_pos(const char *s) {
    uint32_t f[4] = { 0, 0, 0, 0 };
    int n = 0;
    for (const char *c = s; *c && n < 4; c++) {
        if (*c == ':') n++;
        else if (*c >= '0' && *c <= '9') f[n] = f[n] * 10u + (uint32_t)(*c - '0');
    }
    if (g_cd_fmt == MCI_FORMAT_MILLISECONDS || n == 0)
        return (uint32_t)strtoul(s, NULL, 10);
    uint32_t r = 0;
    for (int k = 0; k <= n; k++) r |= (f[k] & 0xFFu) << (8 * k);
    return r;
}

static void fmt_str_pos(char *ret, uint32_t nret, uint32_t v, int is_len) {
    if (!ret || !nret) return;
    if (g_cd_fmt == MCI_FORMAT_MILLISECONDS) {
        snprintf(ret, nret, "%u", v);
    } else if (g_cd_fmt == MCI_FORMAT_TMSF && !is_len) {
        snprintf(ret, nret, "%02u:%02u:%02u:%02u", TMSF_T(v), TMSF_M(v), TMSF_S(v), TMSF_F(v));
    } else {
        snprintf(ret, nret, "%02u:%02u:%02u", MSF_M(v), MSF_S(v), MSF_F(v));
    }
}

uint32_t hle_mci_send_string(const char *cmd, char *ret, uint32_t nret, uint32_t cb_hwnd) {
    if (ret && nret) ret[0] = 0;
    if (!cmd || !*cmd) return MCIERR_UNRECOGNIZED_COMMAND;

    char buf[256];
    snprintf(buf, sizeof buf, "%s", cmd);
    char *w[16];
    int n = 0;
    for (char *p = buf; *p && n < 16; ) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (!*p) break;
        w[n++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        if (*p) *p++ = 0;
    }
    if (n < 2) return MCIERR_UNRECOGNIZED_COMMAND;

    int ours = (strcasecmp(w[1], "cdaudio") == 0) || (strcasecmp(w[1], "all") == 0);
    if (!ours) {
        pthread_mutex_lock(&g_cd_lock);
        ours = (g_cd_alias[0] && strcasecmp(w[1], g_cd_alias) == 0);
        pthread_mutex_unlock(&g_cd_lock);
    }
    if (!ours) return MCIERR_INVALID_DEVICE_ID;

    uint32_t notify = 0;
    for (int i = 2; i < n; i++) if (strcasecmp(w[i], "notify") == 0) notify = MCI_NOTIFY;

    uint32_t mark = hle_scratch_mark();
    uint32_t pva = hle_scratch(64);
    MEM32(pva + 0) = cb_hwnd;
    uint32_t r = 0;

    if (strcasecmp(w[0], "open") == 0) {
        uint32_t fl = MCI_OPEN_TYPE | MCI_OPEN_TYPE_ID | notify;
        MEM32(pva + 8) = MCI_DEVTYPE_CD_AUDIO;
        for (int i = 2; i + 1 < n; i++) {
            if (strcasecmp(w[i], "alias") == 0) {
                uint32_t ava = hle_scratch((uint32_t)strlen(w[i + 1]) + 1);
                strcpy((char *)hle_ptr(ava), w[i + 1]);
                MEM32(pva + 16) = ava;
                fl |= MCI_OPEN_ALIAS;
            }
        }
        r = hle_mci_send_command(0, MCI_OPEN, fl, pva);
        if (!r && ret && nret) snprintf(ret, nret, "%u", MEM32(pva + 4));
    } else if (strcasecmp(w[0], "close") == 0) {
        r = hle_mci_send_command(CD_DEV_ID, MCI_CLOSE, notify, pva);
    } else if (strcasecmp(w[0], "stop") == 0) {
        r = hle_mci_send_command(CD_DEV_ID, MCI_STOP, notify, pva);
    } else if (strcasecmp(w[0], "pause") == 0) {
        r = hle_mci_send_command(CD_DEV_ID, MCI_PAUSE, notify, pva);
    } else if (strcasecmp(w[0], "resume") == 0) {
        r = hle_mci_send_command(CD_DEV_ID, MCI_RESUME, notify, pva);
    } else if (strcasecmp(w[0], "set") == 0) {
        uint32_t fl = notify;
        for (int i = 2; i + 2 < n; i++) {
            if (strcasecmp(w[i], "time") == 0 && strcasecmp(w[i + 1], "format") == 0) {
                if (strcasecmp(w[i + 2], "tmsf") == 0) MEM32(pva + 4) = MCI_FORMAT_TMSF;
                else if (strcasecmp(w[i + 2], "msf") == 0) MEM32(pva + 4) = MCI_FORMAT_MSF;
                else MEM32(pva + 4) = MCI_FORMAT_MILLISECONDS;
                fl |= MCI_SET_TIME_FORMAT;
                break;
            }
        }
        r = hle_mci_send_command(CD_DEV_ID, MCI_SET, fl, pva);
    } else if (strcasecmp(w[0], "play") == 0) {
        uint32_t fl = notify;
        for (int i = 2; i + 1 < n; i++) {
            if (strcasecmp(w[i], "from") == 0) { MEM32(pva + 4) = parse_str_pos(w[i + 1]); fl |= MCI_FROM; }
            if (strcasecmp(w[i], "to") == 0)   { MEM32(pva + 8) = parse_str_pos(w[i + 1]); fl |= MCI_TO; }
        }
        r = hle_mci_send_command(CD_DEV_ID, MCI_PLAY, fl, pva);
    } else if (strcasecmp(w[0], "seek") == 0) {
        uint32_t fl = notify;
        for (int i = 2; i + 1 < n; i++) {
            if (strcasecmp(w[i], "to") == 0) {
                if (strcasecmp(w[i + 1], "start") == 0) fl |= MCI_SEEK_TO_START;
                else if (strcasecmp(w[i + 1], "end") == 0) fl |= MCI_SEEK_TO_END;
                else { MEM32(pva + 4) = parse_str_pos(w[i + 1]); fl |= MCI_TO; }
            }
        }
        r = hle_mci_send_command(CD_DEV_ID, MCI_SEEK, fl, pva);
    } else if (strcasecmp(w[0], "status") == 0 && n >= 3) {
        uint32_t fl = MCI_STATUS_ITEM | notify;
        uint32_t item = 0;
        if (strcasecmp(w[2], "number") == 0) item = MCI_STATUS_NUMBER_OF_TRACKS;
        else if (strcasecmp(w[2], "media") == 0) item = MCI_STATUS_MEDIA_PRESENT;
        else if (strcasecmp(w[2], "ready") == 0) item = MCI_STATUS_READY;
        else if (strcasecmp(w[2], "mode") == 0) item = MCI_STATUS_MODE;
        else if (strcasecmp(w[2], "current") == 0) item = MCI_STATUS_CURRENT_TRACK;
        else if (strcasecmp(w[2], "length") == 0) item = MCI_STATUS_LENGTH;
        else if (strcasecmp(w[2], "position") == 0) item = MCI_STATUS_POSITION;
        else if (strcasecmp(w[2], "type") == 0) item = MCI_CDA_STATUS_TYPE_TRACK;
        else { hle_scratch_release(mark); return MCIERR_UNSUPPORTED_FUNCTION; }
        MEM32(pva + 8) = item;
        for (int i = 3; i + 1 < n; i++) {
            if (strcasecmp(w[i], "track") == 0) {
                MEM32(pva + 12) = (uint32_t)strtoul(w[i + 1], NULL, 10);
                fl |= MCI_TRACK;
            }
        }
        r = hle_mci_send_command(CD_DEV_ID, MCI_STATUS, fl, pva);
        if (!r && ret && nret) {
            uint32_t v = MEM32(pva + 4);
            if (item == MCI_STATUS_MEDIA_PRESENT || item == MCI_STATUS_READY)
                snprintf(ret, nret, "%s", v ? "true" : "false");
            else if (item == MCI_STATUS_MODE)
                snprintf(ret, nret, "%s", v == MCI_MODE_PLAY ? "playing" : v == MCI_MODE_PAUSE ? "paused" : "stopped");
            else if (item == MCI_CDA_STATUS_TYPE_TRACK)
                snprintf(ret, nret, "%s", v == MCI_CDA_TRACK_AUDIO ? "audio" : "other");
            else if (item == MCI_STATUS_LENGTH)
                fmt_str_pos(ret, nret, v, 1);
            else if (item == MCI_STATUS_POSITION)
                fmt_str_pos(ret, nret, v, 0);
            else
                snprintf(ret, nret, "%u", v);
        }
    } else {
        r = MCIERR_UNRECOGNIZED_COMMAND;
    }

    hle_scratch_release(mark);
    return r;
}

int hle_mci_get_error_string(uint32_t err, char *out, uint32_t len) {
    if (!out || !len) return 0;
    const char *msg;
    switch (err) {
    case 0:                          msg = "No error."; break;
    case MCIERR_INVALID_DEVICE_ID:   msg = "Invalid MCI device ID."; break;
    case MCIERR_UNRECOGNIZED_COMMAND: msg = "Unrecognized MCI command."; break;
    case MCIERR_CANNOT_LOAD_DRIVER:  msg = "Cannot load MCI device driver."; break;
    case MCIERR_MISSING_PARAMETER:   msg = "Missing MCI parameter."; break;
    case MCIERR_UNSUPPORTED_FUNCTION: msg = "Unsupported MCI function."; break;
    case MCIERR_DEVICE_NOT_READY:    msg = "MCI device is not ready."; break;
    case MCIERR_OUTOFRANGE:          msg = "MCI parameter out of range."; break;
    default:                         msg = "MCI error."; break;
    }
    snprintf(out, len, "%s", msg);
    return 1;
}
