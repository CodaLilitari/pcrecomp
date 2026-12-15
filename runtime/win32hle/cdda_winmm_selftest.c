/*
 * cdda_winmm_selftest.c - self-contained unit test for winmm.c MCI CDDA
 * (runtime/cdda BIN/CUE playback + MM_MCINOTIFY) and host joystick provider
 * hook (hle_joy_set_provider -> joyGetNumDevs / joyGetDevCapsA / joyGetPos /
 * joyGetPosEx).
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
static uint32_t call(const char *name, int n, const uint32_t *a) {
    return hle_call_guest(hle_resolve(name), n, a);
}
#define A(p) hle_va(p)

/* MCI constants matching Win32 mmsystem.h */
#define MCI_OPEN                    0x0803u
#define MCI_CLOSE                   0x0804u
#define MCI_PLAY                    0x0806u
#define MCI_STOP                    0x0808u
#define MCI_PAUSE                   0x0809u
#define MCI_SET                     0x080Du
#define MCI_STATUS                  0x0814u
#define MCI_RESUME                  0x0855u

#define MCI_NOTIFY                  0x00000001u
#define MCI_WAIT                    0x00000002u
#define MCI_FROM                    0x00000004u
#define MCI_TO                      0x00000008u
#define MCI_TRACK                   0x00000010u
#define MCI_OPEN_SHAREABLE          0x00000100u
#define MCI_OPEN_TYPE               0x00002000u
#define MCI_STATUS_ITEM             0x00000100u
#define MCI_SET_TIME_FORMAT         0x00000400u

#define MCI_FORMAT_MILLISECONDS     0u
#define MCI_FORMAT_MSF              2u
#define MCI_FORMAT_TMSF             10u

#define MCI_STATUS_LENGTH           1u
#define MCI_STATUS_POSITION         2u
#define MCI_STATUS_NUMBER_OF_TRACKS 3u
#define MCI_STATUS_MODE             4u
#define MCI_STATUS_MEDIA_PRESENT    5u
#define MCI_STATUS_READY            7u
#define MCI_CDA_STATUS_TYPE_TRACK   0x4001u

#define MCI_MODE_STOP               525u
#define MCI_MODE_PLAY               526u
#define MCI_MODE_PAUSE              529u
#define MCI_CDA_TRACK_AUDIO         0x400Bu
#define MCI_CDA_TRACK_OTHER         0x400Cu

#define MCIERR_HARDWARE             262u
#define MM_MCINOTIFY                0x03B9u
#define MCI_NOTIFY_SUCCESSFUL       1u
#define MCI_NOTIFY_ABORTED          4u

#define JOYERR_UNPLUGGED            167u
#define MMSYSERR_INVALPARAM         11u

/* Audio tap capture for CDDA PCM verification */
static volatile int g_seen_t2, g_seen_t3;
static volatile uint32_t g_cdda_frames;
static void cdda_tap(int id, int rate, int channels, const int16_t *pcm, int frames) {
    (void)id;
    if (rate != 44100 || channels != 2) return;
    g_cdda_frames += (uint32_t)frames;
    for (int i = 0; i < frames; i++) {
        if (pcm[i * 2] == 2000 && pcm[i * 2 + 1] == -2000) g_seen_t2 = 1;
        if (pcm[i * 2] == 4000 && pcm[i * 2 + 1] == -4000) g_seen_t3 = 1;
    }
}

/* Mock joystick provider */
static int g_mock_present;
static hle_joy_state_t g_mock_state;
static int mock_joy_present(int id) { return (id == 0 && g_mock_present) ? 1 : 0; }
static int mock_joy_poll(int id, hle_joy_state_t *out) {
    if (id != 0 || !g_mock_present) return 0;
    *out = g_mock_state;
    return 1;
}

static int make_temp_disc(const char *dir, char *cue_out, size_t n) {
    char p1[256], p2[256], p3[256];
    snprintf(p1, sizeof p1, "%s/t1.bin", dir);
    snprintf(p2, sizeof p2, "%s/t2.bin", dir);
    snprintf(p3, sizeof p3, "%s/t3.bin", dir);
    snprintf(cue_out, n, "%s/disc.cue", dir);

    FILE *f = fopen(p1, "wb");
    if (!f) return 0;
    uint8_t zero[2352] = { 0 };
    for (int s = 0; s < 10; s++) fwrite(zero, 1, sizeof zero, f);
    fclose(f);

    f = fopen(p2, "wb");
    if (!f) return 0;
    int16_t s2[588 * 2];
    for (int i = 0; i < 588; i++) { s2[i * 2] = 2000; s2[i * 2 + 1] = -2000; }
    for (int s = 0; s < 200; s++) fwrite(s2, sizeof s2, 1, f);
    fclose(f);

    f = fopen(p3, "wb");
    if (!f) return 0;
    int16_t s3[588 * 2];
    for (int i = 0; i < 588; i++) { s3[i * 2] = 4000; s3[i * 2 + 1] = -4000; }
    for (int s = 0; s < 5; s++) fwrite(s3, sizeof s3, 1, f);
    fclose(f);

    f = fopen(cue_out, "w");
    if (!f) return 0;
    fprintf(f,
            "FILE \"t1.bin\" BINARY\n"
            "  TRACK 01 MODE1/2352\n"
            "    INDEX 01 00:00:00\n"
            "FILE \"t2.bin\" BINARY\n"
            "  TRACK 02 AUDIO\n"
            "    INDEX 01 00:00:00\n"
            "FILE \"t3.bin\" BINARY\n"
            "  TRACK 03 AUDIO\n"
            "    INDEX 01 00:00:00\n");
    fclose(f);
    return 1;
}

static void cleanup_temp_disc(const char *dir) {
    char p[256];
    snprintf(p, sizeof p, "%s/t1.bin", dir); unlink(p);
    snprintf(p, sizeof p, "%s/t2.bin", dir); unlink(p);
    snprintf(p, sizeof p, "%s/t3.bin", dir); unlink(p);
    snprintf(p, sizeof p, "%s/disc.cue", dir); unlink(p);
    rmdir(dir);
}

static int drain_mci_notify(uint32_t expected_flag, uint32_t expected_dev) {
    uint32_t msg, wp, lp;
    while (hle_msg_pop(&msg, &wp, &lp)) {
        if (msg == MM_MCINOTIFY && wp == expected_flag && lp == expected_dev) return 1;
    }
    return 0;
}

int main(void) {
    recomp_host_init();
    hle_dsound_set_master(0.0f);
    hle_audio_stream_tap = cdda_tap;

    /* ---- Part 1: MCI_OPEN fails cleanly when no CUE is loaded (.MOD fallback) ---- */
    uint32_t *openp = (uint32_t *)hle_alloc(20);
    uint32_t s_cdaudio = hle_guest_strdup("cdaudio");
    uint32_t s_avi     = hle_guest_strdup("avivideo");
    openp[0] = 0; openp[1] = 0; openp[2] = s_cdaudio;
    ok("MCI_OPEN without CUE returns MCIERR_HARDWARE",
       call("mciSendCommandA", 4, (uint32_t[]){ 0, MCI_OPEN, MCI_WAIT | MCI_OPEN_SHAREABLE | MCI_OPEN_TYPE, A(openp) }) == MCIERR_HARDWARE);

    /* ---- Part 2: Synthetic BIN/CUE CDDA through mciSendCommandA ---- */
    char dir_tmpl[] = "/tmp/hle_cdda_st_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    ok("mkdtemp succeeded", dir != NULL);
    if (!dir) return 1;

    char cue[256];
    ok("synthetic BIN/CUE created", make_temp_disc(dir, cue, sizeof cue));
    ok("hle_cdda_find loads synthetic CUE", hle_cdda_find(dir) == 1);

    /* Non-cdaudio device rejected even when CUE loaded */
    openp[1] = 0; openp[2] = s_avi;
    ok("MCI_OPEN avivideo rejected",
       call("mciSendCommandA", 4, (uint32_t[]){ 0, MCI_OPEN, MCI_OPEN_TYPE, A(openp) }) != 0);

    /* Open cdaudio */
    openp[1] = 0; openp[2] = s_cdaudio;
    ok("MCI_OPEN cdaudio succeeds",
       call("mciSendCommandA", 4, (uint32_t[]){ 0, MCI_OPEN, MCI_WAIT | MCI_OPEN_SHAREABLE | MCI_OPEN_TYPE, A(openp) }) == 0 && openp[1] != 0);
    uint32_t dev = openp[1];

    /* Status queries */
    uint32_t *statp = (uint32_t *)hle_alloc(16);
    statp[2] = MCI_STATUS_NUMBER_OF_TRACKS;
    ok("MCI_STATUS NUMBER_OF_TRACKS == 3",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == 3u);
    statp[2] = MCI_STATUS_MEDIA_PRESENT;
    ok("MCI_STATUS MEDIA_PRESENT == 1",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == 1u);
    statp[2] = MCI_STATUS_READY;
    ok("MCI_STATUS READY == 1",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == 1u);
    statp[2] = MCI_STATUS_MODE;
    ok("MCI_STATUS MODE == STOP",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == MCI_MODE_STOP);
    statp[2] = MCI_CDA_STATUS_TYPE_TRACK; statp[3] = 1;
    ok("Track 1 is DATA",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM | MCI_TRACK, A(statp) }) == 0 && statp[1] == MCI_CDA_TRACK_OTHER);
    statp[2] = MCI_CDA_STATUS_TYPE_TRACK; statp[3] = 2;
    ok("Track 2 is AUDIO",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM | MCI_TRACK, A(statp) }) == 0 && statp[1] == MCI_CDA_TRACK_AUDIO);

    /* Set TMSF format (as Hellbender does) and check track length */
    uint32_t *setp = (uint32_t *)hle_alloc(12);
    setp[1] = MCI_FORMAT_TMSF;
    ok("MCI_SET TMSF",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_SET, MCI_SET_TIME_FORMAT, A(setp) }) == 0);
    statp[2] = MCI_STATUS_LENGTH; statp[3] = 2;
    /* 200 sectors = 0m 2s 50f -> MSF = 0 | (2<<8) | (50<<16) */
    ok("Track 2 length == 00:02:50",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM | MCI_TRACK, A(statp) }) == 0 &&
       statp[1] == ((2u << 8) | (50u << 16)));

    /* Play Track 2 (from 2 to 3) with MCI_NOTIFY, verify audio, pause, resume, stop */
    uint32_t fake_hwnd = 0x00110001u;
    uint32_t *playp = (uint32_t *)hle_alloc(12);
    playp[0] = fake_hwnd; playp[1] = 2u; playp[2] = 3u;
    ok("MCI_PLAY track 2..3",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_PLAY, MCI_FROM | MCI_TO | MCI_NOTIFY, A(playp) }) == 0);
    statp[2] = MCI_STATUS_MODE;
    ok("MODE == PLAY",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == MCI_MODE_PLAY);
    hle_cdda_tick();
    ok("Track 2 PCM pushed to hle_audio_stream", g_seen_t2 && g_cdda_frames > 0);

    uint32_t *genp = (uint32_t *)hle_alloc(4);
    genp[0] = fake_hwnd;
    ok("MCI_PAUSE", call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_PAUSE, MCI_WAIT, A(genp) }) == 0);
    statp[2] = MCI_STATUS_MODE;
    ok("MODE == PAUSE",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == MCI_MODE_PAUSE);
    ok("MCI_RESUME", call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_RESUME, MCI_WAIT, A(genp) }) == 0);
    statp[2] = MCI_STATUS_MODE;
    ok("MODE == PLAY after resume",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == MCI_MODE_PLAY);
    ok("MCI_STOP", call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STOP, MCI_WAIT, A(genp) }) == 0);
    statp[2] = MCI_STATUS_MODE;
    ok("MODE == STOP after stop",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) == 0 && statp[1] == MCI_MODE_STOP);
    ok("MCI_STOP posted MCI_NOTIFY_ABORTED", drain_mci_notify(MCI_NOTIFY_ABORTED, dev));

    /* Play short Track 3 (5 sectors) to lead-out (no MCI_TO) and wait for MM_MCINOTIFY SUCCESSFUL */
    playp[0] = fake_hwnd; playp[1] = 3u; playp[2] = 0u;
    ok("MCI_PLAY track 3 to lead-out",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_PLAY, MCI_FROM | MCI_NOTIFY, A(playp) }) == 0);
    int got_done = 0;
    for (int i = 0; i < 40 && !got_done; i++) {
        hle_cdda_tick();
        if (drain_mci_notify(MCI_NOTIFY_SUCCESSFUL, dev)) got_done = 1;
        else usleep(5000);
    }
    ok("Track 3 PCM pushed and MM_MCINOTIFY SUCCESSFUL posted", g_seen_t3 && got_done);

    /* Close MCI device and CDDA */
    ok("MCI_CLOSE", call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_CLOSE, MCI_WAIT, A(genp) }) == 0);
    ok("MCI_STATUS after close fails",
       call("mciSendCommandA", 4, (uint32_t[]){ dev, MCI_STATUS, MCI_STATUS_ITEM, A(statp) }) != 0);
    hle_cdda_close();
    openp[1] = 0; openp[2] = s_cdaudio;
    ok("MCI_OPEN after hle_cdda_close returns MCIERR_HARDWARE",
       call("mciSendCommandA", 4, (uint32_t[]){ 0, MCI_OPEN, MCI_OPEN_TYPE, A(openp) }) == MCIERR_HARDWARE);

    cleanup_temp_disc(dir);

    /* ---- Part 3: Joystick provider hook ---- */
    uint8_t  *jcaps = (uint8_t  *)hle_alloc(404);
    uint32_t *jinfo = (uint32_t *)hle_alloc(16);
    uint32_t *jex   = (uint32_t *)hle_alloc(52);

    ok("no provider: joyGetNumDevs==0", call("joyGetNumDevs", 0, NULL) == 0);
    ok("no provider: joyGetDevCapsA UNPLUGGED", call("joyGetDevCapsA", 3, (uint32_t[]){ 0, A(jcaps), 404 }) == JOYERR_UNPLUGGED);
    ok("no provider: joyGetPos UNPLUGGED", call("joyGetPos", 2, (uint32_t[]){ 0, A(jinfo) }) == JOYERR_UNPLUGGED);
    jex[0] = 52;
    ok("no provider: joyGetPosEx UNPLUGGED", call("joyGetPosEx", 2, (uint32_t[]){ 0, A(jex) }) == JOYERR_UNPLUGGED);

    /* Register mock provider (initially disconnected) */
    g_mock_present = 0;
    hle_joy_set_provider(mock_joy_present, mock_joy_poll);
    ok("provider disconnected: joyGetNumDevs==0", call("joyGetNumDevs", 0, NULL) == 0);
    ok("provider disconnected: joyGetPos UNPLUGGED", call("joyGetPos", 2, (uint32_t[]){ 0, A(jinfo) }) == JOYERR_UNPLUGGED);

    /* Connect mock pad */
    g_mock_present = 1;
    g_mock_state = (hle_joy_state_t){
        .x = 12345u, .y = 54321u, .z = 40000u,
        .r = 32768u, .u = 10000u, .v = 20000u,
        .buttons = 0x05u, /* buttons 1 + 3 */
        .pov = 9000u
    };
    ok("provider connected: joyGetNumDevs==1", call("joyGetNumDevs", 0, NULL) == 1);
    memset(jcaps, 0xCC, 404);
    ok("joyGetDevCapsA(0) succeeds", call("joyGetDevCapsA", 3, (uint32_t[]){ 0, A(jcaps), 404 }) == 0);
    ok("joyGetDevCapsA fields accurate",
       strcmp((char *)(jcaps + 4), "SDL GameController") == 0 &&
       *(uint32_t *)(jcaps + 0x24) == 0u && *(uint32_t *)(jcaps + 0x28) == 65535u &&
       *(uint32_t *)(jcaps + 0x2C) == 0u && *(uint32_t *)(jcaps + 0x30) == 65535u &&
       *(uint32_t *)(jcaps + 0x34) == 0u && *(uint32_t *)(jcaps + 0x38) == 65535u &&
       *(uint32_t *)(jcaps + 0x3C) == 4u && *(uint32_t *)(jcaps + 0x6C) == 4u &&
       (*(uint32_t *)(jcaps + 0x60) & 1u) != 0);
    ok("joyGetDevCapsA(1) UNPLUGGED", call("joyGetDevCapsA", 3, (uint32_t[]){ 1, A(jcaps), 404 }) == JOYERR_UNPLUGGED);

    ok("joyGetPos(0) succeeds", call("joyGetPos", 2, (uint32_t[]){ 0, A(jinfo) }) == 0);
    ok("joyGetPos values",
       jinfo[0] == 12345u && jinfo[1] == 54321u && jinfo[2] == 40000u && jinfo[3] == 0x05u);

    memset(jex, 0, 52);
    jex[0] = 52u; jex[1] = 0x00FFu;
    ok("joyGetPosEx(0) succeeds", call("joyGetPosEx", 2, (uint32_t[]){ 0, A(jex) }) == 0);
    ok("joyGetPosEx values",
       jex[2] == 12345u && jex[3] == 54321u && jex[4] == 40000u &&
       jex[5] == 32768u && jex[6] == 10000u && jex[7] == 20000u &&
       jex[8] == 0x05u && jex[9] == 2u && jex[10] == 9000u);
    jex[0] = 16u; /* too small */
    ok("joyGetPosEx small dwSize rejected", call("joyGetPosEx", 2, (uint32_t[]){ 0, A(jex) }) == MMSYSERR_INVALPARAM);

    hle_joy_set_provider(NULL, NULL);
    ok("unregistered provider: joyGetNumDevs==0", call("joyGetNumDevs", 0, NULL) == 0);

    hle_free(openp); hle_free(statp); hle_free(setp); hle_free(playp); hle_free(genp);
    hle_free(jcaps); hle_free(jinfo); hle_free(jex);
    hle_free(hle_ptr(s_cdaudio)); hle_free(hle_ptr(s_avi));

    printf(fails ? "cdda_winmm_selftest: %d FAILED\n" : "cdda_winmm_selftest: ok\n", fails);
    return fails != 0;
}
