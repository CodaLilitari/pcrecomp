/*
 * vorbis_dec.h - zero-dependency Ogg Vorbis I streaming decoder for win32hle.
 *
 * Decodes Ogg-encapsulated Vorbis I audio files (RFC 3533 + Xiph Vorbis I
 * specification) to interleaved 16-bit signed stereo PCM, with fast last-page
 * duration probing and bisection seeking by sample position.
 */
#ifndef HLE_VORBIS_DEC_H
#define HLE_VORBIS_DEC_H

#include <stdint.h>

typedef struct hle_vorbis hle_vorbis_t;

hle_vorbis_t *hle_vorbis_open(const char *path);
void          hle_vorbis_close(hle_vorbis_t *v);
int           hle_vorbis_rate(const hle_vorbis_t *v);
int           hle_vorbis_channels(const hle_vorbis_t *v);
uint64_t      hle_vorbis_total_samples(const hle_vorbis_t *v);
int           hle_vorbis_seek(hle_vorbis_t *v, uint64_t sample_pos);
/* Decode up to max_frames interleaved s16 stereo frames (mono is duplicated
 * to both channels; >2ch streams use the front L/R pair). Returns frames
 * written, or 0 on EOF. */
int           hle_vorbis_read_s16_stereo(hle_vorbis_t *v, int16_t *out, int max_frames);

#endif /* HLE_VORBIS_DEC_H */
