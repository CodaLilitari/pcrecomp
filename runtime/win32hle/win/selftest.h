/*
 * win/selftest.h - what the selftests alone use of POSIX, on Windows
 * (mingw-w64): force-included into each after posix.h (build_selftests.sh).
 */
#pragma once
#ifdef _WIN32
#include <errno.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline int setenv(const char *name, const char *value, int replace) {
    return !replace && getenv(name) ? 0 : _putenv_s(name, value);
}
static inline int unsetenv(const char *name) { return _putenv_s(name, ""); }
/* "/tmp/name-XXXXXX": in the user's own temporary folder, with forward slashes. */
static inline char *mkdtemp(char *path) {
    size_t n = strlen(path);
    for (unsigned k = 0; k < 10000; k++) {
        snprintf(path + n - 6, 7, "%06u", (unsigned)(_getpid() * 100 + (int)k) % 1000000u);
        if (!_mkdir(path)) return path;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}
static inline char *strcasestr(const char *s, const char *what) {
    size_t n = strlen(what);
    for (; *s; s++) if (!_strnicmp(s, what, n)) return (char *)s;
    return n ? NULL : (char *)s;
}
#endif
