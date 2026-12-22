/*
 * d3d_gpu.h - a renderer on the host's GPU in place of d3d_raster.c: d3d.c
 * hands it the same screen-space triangles, lines and clears, with the same
 * state, and it draws them into textures of its own.
 *
 * A surface Direct3D draws into then lives on the GPU. DirectDraw reads and
 * writes the pixels in memory, so the renderer hears from ddraw.c of each
 * surface it is about to touch (hle_dd_sync_hook) and brings that one into
 * memory first; it may do a blit itself, on the GPU, when an end of it is
 * there (hle_dd_blit_hook); and a surface whose pixels changed in memory goes
 * up again before the GPU draws into it. sync() brings every surface into
 * memory, for d3d.c's own reads (a texture Load, a new render target).
 */
#ifndef WIN32HLE_D3D_GPU_H
#define WIN32HLE_D3D_GPU_H
#include "d3d_raster.h"

typedef struct {
    const char *name;
    void (*triangle)(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c);
    void (*line)(const rstate_t *st, const rvert_t *a, const rvert_t *b);
    /* flags: 1 the colour, 2 the depth (D3DCLEAR_TARGET, D3DCLEAR_ZBUFFER) */
    void (*clear)(surf_t *target, int l, int t, int r, int b, uint32_t flags, uint32_t argb, float z);
    void (*end_scene)(surf_t *target);
    void (*sync)(void);
} d3d_gpu_t;

/* The renderer in use: NULL, d3d_raster.c's software. */
extern const d3d_gpu_t *hle_d3d_gpu;

/* The enhanced picture's drawing (d3d.c, hle_d3d_render_size): what it draws
 * a second time, at the host's size, on the graphics card instead of by
 * d3d_raster.c. The game's own target stays the software's, and the game sees
 * nothing of this one. Drawing is kept, in order, until finish(); rectangles
 * and vertices are in this target's pixels. */
typedef struct {
    const char *name;
    int  (*open)(int w, int h);          /* a target of that size, black; 0: it cannot be had */
    void (*close)(void);
    void (*clear)(int l, int t, int r, int b, uint32_t flags, uint32_t argb, float z);   /* flags as above */
    void (*triangle)(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c);
    void (*line)(const rstate_t *st, const rvert_t *a, const rvert_t *b);
    /* The CPU's drawing, between batches: a picture of w by h (0xFFRRGGBB, or
     * 0 where there is none; nothing outside l, t, r, b) into the target's
     * x_off to x_off + mid_w, all its height, each pixel over the whole ones
     * of the target that it scales to. */
    void (*pixels)(const uint32_t *argb, int w, int h, int l, int t, int r, int b, int x_off, int mid_w);
    /* The same as it stands at the end of a frame, all of it (l, t, r, b: what
     * is not as the last time): laid over the finished picture, for this frame,
     * each pixel over just as much of it as it scales to. It is read at finish(). */
    void (*over)(const uint32_t *argb, int w, int h, int l, int t, int r, int b, int x_off, int mid_w);
    /* The frame is done: draw it. layer: a picture of the target's size to
     * lay over it for this frame, or NULL; painted: what of it is not as the
     * last time (left, top, right, bottom), or NULL. */
    void (*finish)(const uint32_t *layer, const int *painted);
    void *(*texture)(void);              /* the finished picture, an SDL_GPUTexture (screen.c shows it) */
    int  (*read)(uint32_t *xrgb);        /* ...its pixels, in memory: slow, for screenshots and tests */
    int  (*current)(void);               /* 0: the target has to be opened again (another antialiasing) */
} d3d_enh_t;
/* In use when not NULL (d3d_sdlgpu.c: hle_d3d_enhanced_gpu). */
extern const d3d_enh_t *hle_d3d_enh;

/* Metal (d3d_metal.m, macOS): 0 and in use, or -1 with no Metal device. */
int hle_d3d_metal_enable(void);
/* Vulkan (d3d_vulkan.c, Linux): 0 and in use, or -1 with no Vulkan 1.3 GPU
 * (or built without Vulkan's headers). */
int hle_d3d_vulkan_enable(void);

#endif
