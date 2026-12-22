/*
 * hle_path.c - Windows paths on a POSIX file system.
 *
 * A guest names files the Windows way: `C:\Westwood\Sun\SCORES.MIX`,
 * `..\Movies`, `data\rules.ini`, in any case. The host's files are on a
 * case-sensitive file system in whatever case they were installed in. So:
 *
 *   - a drive letter maps to a host directory (hle_set_drive; Z: is "/", as
 *     under Wine), and a path without one is relative to the host's cwd;
 *   - '\\' and '/' both separate;
 *   - each component that does not exist as spelled is looked up in its
 *     directory without regard to case.
 *
 * Lexical '..' traversal in a mapped-drive path stops at that drive's mapped
 * root. This is not a symlink sandbox: a filesystem symlink below the root
 * may still resolve outside it. Drive-relative forms such as C:folder are
 * currently treated as rooted at the mapped drive, not relative to a
 * per-drive current directory as on Win32.
 *
 * The reverse (a host directory as the guest should see it) is
 * hle_guest_path, for GetCurrentDirectoryA and GetModuleFileNameA.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
#include "win32hle.h"

/* ---- names outside ASCII ----
 * The guest writes names in Windows-1252, the code page GetACP tells it. The
 * host has them in UTF-8 (on Windows, where a program's manifest asks for that
 * code page), so names are converted on their way out and back. A host name
 * with a character that Windows-1252 lacks goes to the guest as it is, and a
 * name from the guest that is UTF-8 already is left alone. */
static int host_names_are_utf8(void) {
#ifdef _WIN32
    extern __declspec(dllimport) unsigned int __stdcall GetACP(void);
    return GetACP() == 65001;
#else
    return 1;
#endif
}
/* The character at *s, moving past it; -1 when it is not UTF-8. */
static int32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    int more = p[0] < 0x80 ? 0 : p[0] >= 0xC2 && p[0] < 0xE0 ? 1 : (p[0] & 0xF0) == 0xE0 ? 2 : p[0] >= 0xF0 && p[0] < 0xF5 ? 3 : -1;
    if (more < 0) return -1;
    int32_t c = more ? p[0] & (0x3F >> more) : p[0];
    for (int i = 1; i <= more; i++) {
        if ((p[i] & 0xC0) != 0x80) return -1;
        c = c << 6 | (p[i] & 0x3F);
    }
    if ((more == 2 && c < 0x800) || (more == 3 && c < 0x10000)) return -1;
    *s += more + 1;
    return c;
}
static int is_utf8(const char *s) {
    while (*s) if (utf8_next(&s) < 0) return 0;
    return 1;
}
void hle_host_name(const char *guest, char *out, size_t n) {
    if (!host_names_are_utf8() || is_utf8(guest)) { snprintf(out, n, "%s", guest); return; }
    size_t o = 0;
    for (; *guest && o + 4 <= n; guest++) {
        uint16_t c = hle_ansi_to_wide((uint8_t)*guest);
        if (c < 0x80) { out[o++] = (char)c; continue; }
        if (c < 0x800) out[o++] = (char)(0xC0 | c >> 6);
        else out[o++] = (char)(0xE0 | c >> 12), out[o++] = (char)(0x80 | (c >> 6 & 0x3F));
        out[o++] = (char)(0x80 | (c & 0x3F));
    }
    out[o] = 0;
}
void hle_guest_name(const char *host, char *out, size_t n) {
    size_t o = 0;
    for (const char *s = host; *s && o + 1 < n; ) {
        int32_t c = host_names_are_utf8() ? utf8_next(&s) : -1;
        int b = c < 0 || c > 0xFFFF ? -1 : hle_wide_to_ansi((uint16_t)c);
        if (b < 0) { snprintf(out, n, "%s", host); return; }
        out[o++] = (char)b;
    }
    out[o] = 0;
    if (o < strlen(host) && is_utf8(out)) snprintf(out, n, "%s", host);   /* it would come back as another name */
}

static char *g_drive[26];
static uint32_t g_drive_type[26];       /* 0: default (DRIVE_FIXED if mapped), 5: DRIVE_CDROM */
static char *g_drive_label[26];

void hle_set_drive(char letter, const char *host_root) {
    int i = (letter | 0x20) - 'a';
    if (i < 0 || i >= 26) return;
    free(g_drive[i]);
    g_drive[i] = host_root ? realpath(host_root, NULL) : NULL;
    g_drive_type[i] = 0;
    free(g_drive_label[i]);
    g_drive_label[i] = NULL;
}

void hle_set_cdrom(char letter, const char *host_root, const char *volume_label) {
    int i = (letter | 0x20) - 'a';
    if (i < 0 || i >= 26) return;
    hle_set_drive(letter, host_root);
    if (g_drive[i]) {
        g_drive_type[i] = 5u;           /* DRIVE_CDROM */
        if (volume_label && *volume_label) g_drive_label[i] = strdup(volume_label);
    }
}

uint32_t hle_drive_mask(void) {
    uint32_t mask = (1u << 2) | (1u << 25);   /* C: and Z: */
    for (int i = 0; i < 26; i++)
        if (g_drive[i]) mask |= 1u << i;
    return mask;
}

uint32_t hle_drive_type(char letter) {
    int i = (letter | 0x20) - 'a';
    if (i < 0 || i >= 26) return 1u;    /* DRIVE_NO_ROOT_DIR */
    if (g_drive_type[i]) return g_drive_type[i];
    if (g_drive[i] || i == 'z' - 'a') return 3u;   /* DRIVE_FIXED */
    return 1u;
}

const char *hle_drive_label(char letter) {
    int i = (letter | 0x20) - 'a';
    if (i >= 0 && i < 26 && g_drive_label[i]) return g_drive_label[i];
    return "HLE";
}

static const char *drive_root(int i) {
    if (g_drive[i]) return g_drive[i];
    return i == 'z' - 'a' ? "" : NULL;          /* Z: is the host's root */
}

static int at_or_under(const char *path, const char *root) {
    size_t len = strlen(root);
    if (strncmp(path, root, len)) return 0;
    if (len > 0 && root[len - 1] == '/') return 1;
    return path[len] == '/' || path[len] == 0;
}

/* ---- directory listings, kept ----
 * A guest path is matched component by component without case, which
 * lists the directory on every miss, and a game probes for files it does
 * not have thousands of times as it loads. On a storage whose every call
 * is a message to another thread (the browser's) that took minutes, so a
 * directory's listing is kept until something is written anywhere
 * (hle_path_changed: the writers call it). */
#define DIR_CACHE 16
typedef struct { char *name; int is_dir; } dent_t;
static struct { char *dir; dent_t *ents; int n; unsigned gen; } g_dc[DIR_CACHE];
static int g_dc_next;
static unsigned g_path_gen = 1;
static pthread_mutex_t g_dc_lock = PTHREAD_MUTEX_INITIALIZER;
void hle_path_changed(void) { __sync_fetch_and_add(&g_path_gen, 1); }
static void dc_drop(int i) {
    for (int k = 0; k < g_dc[i].n; k++) free(g_dc[i].ents[k].name);
    free(g_dc[i].ents), free(g_dc[i].dir);
    g_dc[i].ents = NULL, g_dc[i].dir = NULL, g_dc[i].n = 0;
}
/* The entry of dir named want (case aside): its name as the directory has
 * it, and whether it is a directory; 0 when there is none. */
static int dir_find(const char *dir, const char *want, char *name, size_t n, int *is_dir) {
    unsigned gen = g_path_gen;
    pthread_mutex_lock(&g_dc_lock);
    int slot = -1;
    for (int i = 0; i < DIR_CACHE; i++)
        if (g_dc[i].dir && !strcmp(g_dc[i].dir, dir)) { slot = i; break; }
    if (slot >= 0 && g_dc[slot].gen != gen) { dc_drop(slot); slot = -1; }
    if (slot < 0) {
        slot = g_dc_next, g_dc_next = (g_dc_next + 1) % DIR_CACHE;
        dc_drop(slot);
        int cap = 64, cnt = 0;
        dent_t *ents = (dent_t *)malloc(sizeof *ents * (size_t)cap);
        DIR *d = opendir(dir);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (cnt == cap) ents = (dent_t *)realloc(ents, sizeof *ents * (size_t)(cap *= 2));
            ents[cnt].name = strdup(e->d_name);
#ifdef _WIN32
            int t = -1;                      /* mingw's dirent has no d_type */
#else
            int t = e->d_type == DT_DIR ? 1 : e->d_type == DT_UNKNOWN ? -1 : 0;
#endif
            if (t < 0) {
                char full[1024];
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
                t = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            }
            ents[cnt++].is_dir = t;
        }
        if (d) closedir(d);
        g_dc[slot].dir = strdup(dir), g_dc[slot].ents = ents, g_dc[slot].n = cnt, g_dc[slot].gen = gen;
    }
    int found = 0;
    for (int k = 0; k < g_dc[slot].n && !found; k++)
        if (!strcasecmp(g_dc[slot].ents[k].name, want)) {
            snprintf(name, n, "%s", g_dc[slot].ents[k].name);
            if (is_dir) *is_dir = g_dc[slot].ents[k].is_dir;
            found = 1;
        }
    pthread_mutex_unlock(&g_dc_lock);
    return found;
}
/* stat, through the listings: 1 if there, with whether it is a directory. */
static int cached_stat(const char *path, int *is_dir) {
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) { struct stat st; int r = stat(path, &st) == 0; if (r && is_dir) *is_dir = S_ISDIR(st.st_mode); return r; }
    char dir[1024], name[512];
    size_t dl = (size_t)(slash - path);
    if (dl >= sizeof dir) return 0;
    memcpy(dir, path, dl), dir[dl] = 0;
#ifdef _WIN32
    if (dl == 2 && dir[1] == ':' && dl + 2 < sizeof dir) dir[2] = '/', dir[3] = 0;
#endif
    return dir_find(dl ? dir : "/", slash + 1, name, sizeof name, is_dir) && !strcmp(name, slash + 1);
}

/* Append one component to out (which holds an existing directory, or ""
 * for the cwd), matching it without case if it is not there as spelled.
 * Returns 1 if the result exists. An optional anchor clamps lexical parent
 * traversal at a mapped root. This does not sandbox symlink targets. */
static int join_component(char *out, size_t n, const char *anchor, const char *comp, size_t clen) {
    size_t len = strlen(out);
    if (clen == 1 && comp[0] == '.') return 1;
    if (clen == 2 && comp[0] == '.' && comp[1] == '.') {
        if (anchor) {
            size_t root_len = strlen(anchor);
            if (!at_or_under(out, anchor) || len <= root_len) {
                snprintf(out, n, "%s", anchor);
                return 1;
            }
            char *slash = strrchr(out, '/');
            if (!slash || (size_t)(slash - out) < root_len) snprintf(out, n, "%s", anchor);
            else if (slash == out) slash[1] = 0;
            else *slash = 0;
            if (!at_or_under(out, anchor)) snprintf(out, n, "%s", anchor);
            return 1;
        }
        if (!len || !strcmp(out, ".") ) { snprintf(out, n, ".."); return 1; }
        char *slash = strrchr(out, '/');
        if (slash && strcmp(slash + 1, "..")) { if (slash == out) slash[1] = 0; else *slash = 0; return 1; }
        snprintf(out + len, n - len, "%s..", len && out[len - 1] != '/' ? "/" : "");
        return 1;
    }
    char given[512], want[3 * sizeof given];
    if (clen >= sizeof given) clen = sizeof given - 1;
    memcpy(given, comp, clen), given[clen] = 0;
    hle_host_name(given, want, sizeof want);
    const char *sep = len && out[len - 1] != '/' ? "/" : "", *dir = len ? out : ".";
    char name[512];
    int found = dir_find(dir, want, name, sizeof name, NULL)
             || (strcmp(want, given) && dir_find(dir, given, name, sizeof name, NULL));   /* written before names were converted */
    snprintf(out + len, n - len, "%s%s", sep, found ? name : want);
    return found;
}

/* ---- an overlay: a mod's folder laid over the game's ----
 *
 * With hle_set_overlay(base, overlay), a file under base is looked for in
 * overlay first (at the same relative path, without case), so a mod's
 * rules.ini or map is read instead of the game's. Writes to files under base
 * go to the overlay (hle_host_path_for_write), so playing a mod never changes
 * the game's own files; FindFirstFileA lists both, the overlay's first. */
static char *g_overlay_base, *g_overlay;

void hle_set_overlay(const char *base, const char *overlay) {
    free(g_overlay_base), free(g_overlay);
    g_overlay_base = base && overlay ? realpath(base, NULL) : NULL;
    g_overlay = base && overlay ? realpath(overlay, NULL) : NULL;
    if (!g_overlay_base || !g_overlay) free(g_overlay_base), free(g_overlay), g_overlay_base = g_overlay = NULL;
}

#ifndef HLE_HOST_ABS                 /* a host path that is absolute (win/posix.h adds G:/...) */
#define HLE_HOST_ABS(p) ((p)[0] == '/')
#endif

/* host as an absolute path, if it is relative (to the cwd). */
static void absolute(const char *host, char *out, size_t n) {
    char cwd[768];
    if (HLE_HOST_ABS(host) || !getcwd(cwd, sizeof cwd)) snprintf(out, n, "%s", host);
    else snprintf(out, n, "%s/%s", cwd, strcmp(host, ".") ? host : "");
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
}

static int under(const char *path, const char *dir) {
    size_t l = strlen(dir);
    if (l > 0 && dir[l - 1] == '/') return !strncmp(path, dir, l);
    return !strncmp(path, dir, l) && (path[l] == '/' || !path[l]);
}

/* Lexically canonicalize an absolute host path (POSIX '/' or Windows 'X:/' / '//server/share')
 * without resolving symlinks. Used for overlay prefix classification, not filesystem isolation. */
static int normalize_absolute(const char *path, char *out, size_t n) {
    if (!path || !HLE_HOST_ABS(path) || !n) return 0;
    const char *p = path;
    size_t root_len = 1;
    if (p[0] != '/' && p[1] == ':') {
        if (snprintf(out, n, "%c:/", p[0]) >= (int)n) return 0;
        root_len = 3;
        p += 2;
    } else if (p[0] == '/' && p[1] == '/') {
        /* UNC prefix //server/share (leave two leading components fixed as root) */
        const char *q = p + 2;
        while (*q && *q != '/') q++;
        if (*q == '/') {
            q++;
            while (*q && *q != '/') q++;
        }
        size_t plen = (size_t)(q - p);
        if (plen + 1 >= n) return 0;
        memcpy(out, p, plen), out[plen] = 0;
        root_len = plen;
        p = q;
    } else {
        if (snprintf(out, n, "/") >= (int)n) return 0;
    }
    while (*p == '/') p++;
    while (*p) {
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') {
            /* skip */
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            size_t used = strlen(out);
            if (used > root_len) {
                char *slash = strrchr(out, '/');
                if (!slash || (size_t)(slash - out) < root_len) out[root_len] = 0;
                else *slash = 0;
            }
        } else if (len) {
            size_t used = strlen(out);
            const char *sep = (used > 0 && out[used - 1] != '/') ? "/" : "";
            int wrote = snprintf(out + used, n - used, "%s%.*s", sep, (int)len, p);
            if (wrote < 0 || (size_t)wrote >= n - used) return 0;
        }
        p = e;
        while (*p == '/') p++;
    }
    return 1;
}

int hle_overlay_of(const char *host, char *out, size_t n) {
    char abs[1024], normalized[1024];
    out[0] = 0;
    if (!g_overlay) return -1;
    absolute(host, abs, sizeof abs);
    if (!normalize_absolute(abs, normalized, sizeof normalized) ||
        under(normalized, g_overlay) || !under(normalized, g_overlay_base)) return -1;
    snprintf(out, n, "%s", g_overlay);
    const char *p = normalized + strlen(g_overlay_base);
    int exists = 1;
    while (*p) {
        while (*p == '/') p++;
        const char *e = p;
        while (*e && *e != '/') e++;
        if (e > p) exists = join_component(out, n, g_overlay, p, (size_t)(e - p)) && exists;
        p = e;
    }
    return exists;
}

/* The path a write to guest should go to: the overlay's copy when the file is
 * the game's (its directories made; with keep, the game's file copied there
 * first, so a write into the middle of it keeps the rest). */
int hle_host_path_for_write(const char *guest, char *out, size_t n, int keep) {
    int exists = hle_host_path(guest, out, n);
    char ov[1024];
    if (hle_overlay_of(out, ov, sizeof ov) < 0) return exists;
    for (char *s = ov + strlen(g_overlay); *s && (s = strchr(s + 1, '/')); ) {   /* mkdir -p its directory */
        *s = 0;
        mkdir(ov, 0755);
        *s = '/';
    }
    if (keep && exists) {
        FILE *in = fopen(out, "rb"), *to = in ? fopen(ov, "wb") : NULL;
        char buf[65536];
        size_t r;
        while (to && (r = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, r, to);
        if (in) fclose(in);
        if (to) fclose(to);
    }
    hle_path_changed();                                    /* what the caller writes next is new */
    snprintf(out, n, "%s", ov);
    return keep && exists;
}

static int host_path_plain(const char *guest, char *out, size_t n);

int hle_host_path(const char *guest, char *out, size_t n) {
    int exists = host_path_plain(guest, out, n);
    char ov[1024];
    struct stat st;
    /* A file only: a directory stays the game's (the cwd is set through here,
     * and FindFirstFileA lists both) */
    int is_dir = 0;
    (void)st;
    if (g_overlay && hle_overlay_of(out, ov, sizeof ov) == 1 && cached_stat(ov, &is_dir) && !is_dir) {
        snprintf(out, n, "%s", ov);
        return 1;
    }
    return exists;
}

/* The game's own path for guest, ignoring any overlay. */
int hle_host_path_base(const char *guest, char *out, size_t n) { return host_path_plain(guest, out, n); }

/* Fallback root for explicit C:\... paths when no host called hle_set_drive('C', ...).
 * Win32 guests assume C: exists (GetLogicalDrives reports C: and Z:, and games
 * write logs like C:\error.txt without checking fopen() for NULL). Uses cwd if
 * writable, otherwise TMPDIR/TEMP/TMP or /tmp. */
static const char *default_c_root(char *buf, size_t n) {
    if (getcwd(buf, n) && access(buf, W_OK) == 0) {
        for (char *q = buf; *q; q++) if (*q == '\\') *q = '/';
        return buf;
    }
#ifdef _WIN32
    const char *tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = getenv("TMP");
    if (!tmp || !*tmp) tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = ".";
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = getenv("TMP");
    if (!tmp || !*tmp) tmp = "/tmp";
#endif
    snprintf(buf, n, "%s", tmp);
    for (char *q = buf; *q; q++) if (*q == '\\') *q = '/';
    return buf;
}

static int host_path_plain(const char *guest, char *out, size_t n) {
    out[0] = 0;
    if (!guest) return 0;
    const char *p = guest;
    const char *anchor = NULL;
    char cbuf[768];
    if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') {
        int drv = (p[0] | 0x20) - 'a';
        const char *root = drive_root(drv);
#ifdef _WIN32
        if (!root && drv != 'z' - 'a') {
            cbuf[0] = (char)('A' + drv); cbuf[1] = ':'; cbuf[2] = '/'; cbuf[3] = 0;
            const char *q = p + 2;
            while (*q == '\\' || *q == '/') q++;
            int has_sub = strchr(q, '\\') != NULL || strchr(q, '/') != NULL;
            if (drv != 'c' - 'a') {
                if (access(cbuf, F_OK) == 0) root = cbuf;
            } else if (has_sub || access(cbuf, W_OK) == 0) {
                root = cbuf;
            } else {
                char probe[768];
                snprintf(probe, sizeof probe, "C:/%s", q);
                if (access(probe, F_OK) == 0) root = cbuf;
            }
        }
#endif
        if (!root && drv == 'c' - 'a') root = default_c_root(cbuf, sizeof cbuf);
        if (!root) return 0;
        anchor = *root ? root : "/";
        snprintf(out, n, "%s", anchor);
        p += 2;
        while (*p == '\\' || *p == '/') p++;
    } else if (*p == '\\' || *p == '/') {
        /* rooted without a drive: the C: drive's root, if there is one */
        const char *root = drive_root(2);
        anchor = root && *root ? root : "/";
        snprintf(out, n, "%s", anchor);
        while (*p == '\\' || *p == '/') p++;
    }
    while (*p) {
        const char *e = p;
        while (*e && *e != '\\' && *e != '/') e++;
        if (e > p) join_component(out, n, anchor, p, (size_t)(e - p));
        p = e;
        while (*p == '\\' || *p == '/') p++;
    }
    if (!out[0]) snprintf(out, n, ".");
    /* Through the kept listings (#148), not a stat per probe; a listing has
     * broken symlinks too, as lstat would (#146). */
    return cached_stat(out, NULL);
}

/* A host path (absolute) as the guest sees it: under a mapped drive, that
 * drive; otherwise Z: and the whole path. Backslashes. */
void hle_guest_path(const char *host, char *out, size_t n) {
    char abs[1024];
    if (!HLE_HOST_ABS(host)) {
        char cwd[768];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(abs, sizeof abs, "%s/%s", cwd, host);
    } else {
        snprintf(abs, sizeof abs, "%s", host);
    }
    char *real = realpath(abs, NULL);
    const char *h = real ? real : abs;
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < 26; i++) {
        const char *r = g_drive[i];
        size_t l = r ? strlen(r) : 0;
        if (r && !strncmp(h, r, l) && (h[l] == '/' || !h[l]) && l >= best_len) best = i, best_len = l;
    }
    const char *rest = best >= 0 ? h + best_len : h;
    if (best < 0 && ((h[0] | 0x20) >= 'a' && (h[0] | 0x20) <= 'z') && h[1] == ':') {
        snprintf(out, n, "%c:%s", h[0], h[2] ? "" : "\\");
        rest = h + 2;
    } else {
        snprintf(out, n, "%c:%s", best >= 0 ? 'A' + best : 'Z', *rest ? "" : "\\");
    }
    size_t k = strlen(out);
    char named[1024];
    hle_guest_name(rest, named, sizeof named);
    for (rest = named; *rest && k + 1 < n; rest++) out[k++] = *rest == '/' ? '\\' : *rest;
    out[k] = 0;
    free(real);
}
