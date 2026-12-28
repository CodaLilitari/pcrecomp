/* Private working directory for the file-based win32hle selftests.
 * Each test is a separate process. Remove only its own named fixtures. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static char test_parent[4096], test_dir[4096];

static int test_enter(void) {
    const char *tmp = getenv("TMPDIR");
#ifdef _WIN32
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = ".";
#else
    if (!tmp || !*tmp) tmp = "/tmp";
#endif
    if (!getcwd(test_parent, sizeof test_parent)) return 0;
    int n = snprintf(test_dir, sizeof test_dir, "%s/hle-test-XXXXXX", tmp);
    if (n < 0 || n >= (int)sizeof test_dir) return 0;
#ifdef _WIN32
    if (_mktemp_s(test_dir, sizeof test_dir) || mkdir(test_dir, 0700)) return 0;
#else
    if (!mkdtemp(test_dir)) return 0;
#endif
    if (!chdir(test_dir)) return 1;
    rmdir(test_dir);
    return 0;
}

static int test_leave(void) {
    return chdir(test_parent) == 0 && rmdir(test_dir) == 0;
}
