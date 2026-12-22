/*
 * win/posix.c - the bodies of win/posix.h and its stand-in headers: the
 * POSIX win32hle uses, on Windows (mingw-w64).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "posix.h"
#include "sys/mman.h"
#include "sys/statvfs.h"
#include "dlfcn.h"

/* Every file binary, as on POSIX: the game's data, the PE image, saves. Not
 * through _set_fmode, which the older msvcrt.dll lacks: cross-compilers on
 * Linux still link with that one. */
__attribute__((constructor)) static void binary_files(void) { _fmode = _O_BINARY; }

long sysconf(int name) {
    SYSTEM_INFO si;
    if (name != _SC_NPROCESSORS_ONLN) return -1;
    GetSystemInfo(&si);
    return (long)si.dwNumberOfProcessors;
}

char *realpath(const char *path, char *resolved) {
    char full[MAX_PATH * 4];
    if (!_fullpath(full, path, sizeof full) || GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) {
        errno = ENOENT;
        return NULL;
    }
    for (char *c = full; *c; c++) if (*c == '\\') *c = '/';
    size_t n = strlen(full);
    if (n > 3 && full[n - 1] == '/') full[--n] = 0;
    if (!resolved) return _strdup(full);
    if (n >= 4096) { errno = ENAMETOOLONG; return NULL; }   /* POSIX's PATH_MAX, the size callers pass */
    memcpy(resolved, full, n + 1);
    return resolved;
}

#undef getcwd
char *hle_win_getcwd(char *buf, size_t n) {
    char *r = _getcwd(buf, (int)n);
    for (char *c = r; c && *c; c++) if (*c == '\\') *c = '/';
    return r;
}

ssize_t readlink(const char *path, char *buf, size_t n) {
    if (strcmp(path, "/proc/self/exe") || !n) { errno = EINVAL; return -1; }
    DWORD len = GetModuleFileNameA(NULL, buf, (DWORD)n);
    if (!len || len >= n) { errno = ENAMETOOLONG; return -1; }
    for (DWORD i = 0; i < len; i++) if (buf[i] == '\\') buf[i] = '/';
    return (ssize_t)len;               /* not terminated, as readlink's isn't */
}

int futimens(int fd, const struct timespec ts[2]) {
    FILETIME ft[2], *use[2] = { NULL, NULL };
    for (int i = 0; i < 2; i++) {
        if (ts[i].tv_nsec == UTIME_OMIT) continue;
        uint64_t v = ((uint64_t)ts[i].tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts[i].tv_nsec / 100;
        ft[i].dwLowDateTime = (DWORD)v, ft[i].dwHighDateTime = (DWORD)(v >> 32), use[i] = &ft[i];
    }
    return SetFileTime((HANDLE)_get_osfhandle(fd), NULL, use[0], use[1]) ? 0 : -1;
}

/* mmap: a reservation is MEM_RESERVE, pages in it are committed (zeroed) or
 * decommitted over it with MAP_FIXED, as guest_mem.c's remap does. */
static DWORD page_prot(int prot) {
    if (prot & PROT_EXEC) return prot & PROT_WRITE ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    if (prot & PROT_WRITE) return PAGE_READWRITE;
    return prot & PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    (void)off;
    if (fd != -1 || !len) { errno = ENODEV; return MAP_FAILED; }
    if (flags & MAP_FIXED) {
        /* Fresh zero pages: decommit, then commit if wanted. */
        VirtualFree(addr, len, MEM_DECOMMIT);
        if (prot == PROT_NONE) return addr;
        return VirtualAlloc(addr, len, MEM_COMMIT, page_prot(prot)) == addr ? addr : MAP_FAILED;
    }
    void *p = VirtualAlloc(addr, len, prot == PROT_NONE ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT, page_prot(prot));
    if (!p && addr) p = VirtualAlloc(NULL, len, prot == PROT_NONE ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT, page_prot(prot));
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    return p;
}

int munmap(void *addr, size_t len) {
    /* A whole allocation goes; part of one (a range of the guest's 4 GB) is
     * decommitted, left reserved. */
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery(addr, &mi, sizeof mi) && mi.AllocationBase == addr && VirtualFree(addr, 0, MEM_RELEASE)) return 0;
    return VirtualFree(addr, len, MEM_DECOMMIT) ? 0 : -1;
}

int mprotect(void *addr, size_t len, int prot) {
    DWORD old;
    if (prot == PROT_NONE) return VirtualFree(addr, len, MEM_DECOMMIT) ? 0 : -1;
    if (!VirtualAlloc(addr, len, MEM_COMMIT, page_prot(prot))) return -1;   /* committed pages stay as they are */
    return VirtualProtect(addr, len, page_prot(prot), &old) ? 0 : -1;
}

int madvise(void *addr, size_t len, int advice) {
    if (advice != MADV_DONTNEED) return 0;
    VirtualFree(addr, len, MEM_DECOMMIT);
    return VirtualAlloc(addr, len, MEM_COMMIT, PAGE_READWRITE) ? 0 : -1;
}

int getpagesize(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwPageSize;
}

int statvfs(const char *path, struct statvfs *out) {
    ULARGE_INTEGER avail, total, free_;
    if (!GetDiskFreeSpaceExA(path, &avail, &total, &free_)) { errno = ENOENT; return -1; }
    out->f_bsize = out->f_frsize = 1;
    out->f_blocks = total.QuadPart, out->f_bfree = free_.QuadPart, out->f_bavail = avail.QuadPart;
    return 0;
}

void *dlopen(const char *name, int flags) { (void)flags; return (void *)LoadLibraryA(name); }
void *dlsym(void *lib, const char *name) { return (void *)GetProcAddress((HMODULE)lib, name); }
int dlclose(void *lib) { return FreeLibrary((HMODULE)lib) ? 0 : -1; }

int setenv(const char *name, const char *val, int overwrite) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, val ? val : "") == 0 ? 0 : -1;
}

char *mkdtemp(char *tmpl) {
    size_t len = tmpl ? strlen(tmpl) : 0;
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) { errno = EINVAL; return NULL; }
    static uint32_t seq;
    uint32_t seed = (uint32_t)GetCurrentProcessId() ^ (uint32_t)GetTickCount() ^ (++seq * 2654435761u);
    static const char hex[] = "0123456789abcdef";
    for (int tries = 0; tries < 256; tries++) {
        uint32_t v = seed + (uint32_t)tries * 0x9E3779B9u;
        for (int i = 0; i < 6; i++) tmpl[len - 6 + i] = hex[(v >> (i * 4)) & 0xFu];
        if (_mkdir(tmpl) == 0) return tmpl;
        if (errno != EEXIST) return NULL;
    }
    errno = EEXIST;
    return NULL;
}

char *strcasestr(const char *hay, const char *needle) {
    if (!needle || !*needle) return (char *)hay;
    size_t nlen = strlen(needle);
    for (; *hay; hay++) {
        if (!_strnicmp(hay, needle, nlen)) return (char *)hay;
    }
    return NULL;
}
#endif
