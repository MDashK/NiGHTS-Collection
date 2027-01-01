/* The polygon scale chosen from scene to scene (gpu.c, config scale_auto, with polygon_scale=2): 2 in
 * play, 1 in the menus (60 pictures a second leave the GPU half the time, and their rectangles look the
 * same at both). Plain C (no GL, no clock), so that it can be tested on the host.
 *
 * t50: it changes where nobody sees it: at a hidden moment, i.e. while the picture is faded to black or
 * white or has just changed its size (from the cards to play), and up to GA_OPEN pictures after one. Until
 * t49 it followed the GPU's load from second to second, and the edges were seen changing. Only when the
 * GPU keeps being late in a scene (GA_LATE pictures of the last GA_WIN, gpu.c disp_cb) it goes to 1 at once,
 * and stays there for that scene and, if that happens again, for more of the next ones. */
#ifndef VITA_GPU_AUTO_H
#define VITA_GPU_AUTO_H
#include <stdint.h>
#include <string.h>

#define GA_WIN 60                  /* pictures looked at */
#define GA_LATE 6                  /* late ones among them that are too many */
#define GA_OPEN 12                 /* pictures after a hidden moment in which the scale may still change */
#define GA_SKIP_MAX 4

typedef struct {
    int scale;                     /* for the next pictures: 2 or 1 */
    uint64_t late;                 /* the last pictures at scale 2, one bit each: late */
    int open;                      /* pictures to go in which a change is not seen */
    int hidden;                    /* the last picture was a hidden one */
    int skip;                      /* scenes still to be drawn at 1 after a failure */
    int fails;                     /* failures in a row */
    int good;                      /* pictures at scale 2 since the last one */
    unsigned drops;                /* changes in plain sight, so far */
} GpuAuto;

static inline void gpu_auto_init(GpuAuto *a)
{
    memset(a, 0, sizeof *a);
    a->scale = 1;
    a->open = GA_OPEN;
}

/* a picture is presented: hidden (above), play; late: pictures shown late since the last call. The scale */
static inline int gpu_auto_step(GpuAuto *a, unsigned late, int hidden, int play)
{
    if (hidden && !a->hidden && a->skip) a->skip--;       /* a new scene */
    a->hidden = hidden;
    if (hidden) a->open = GA_OPEN;
    else if (a->open) a->open--;
    if (a->scale == 2) {
        a->late = (a->late << 1 | (late && !a->open ? 1u : 0u)) & ((1ull << GA_WIN) - 1);
        if (++a->good == 1800) a->fails = 0;              /* a minute of play went well */
        if (__builtin_popcountll(a->late) >= GA_LATE) {
            a->scale = 1;
            a->fails++;
            a->skip = a->fails > GA_SKIP_MAX ? GA_SKIP_MAX : a->fails;
            a->drops++;
        }
    }
    if (a->open) {
        int want = play && !a->skip ? 2 : 1;
        if (want != a->scale) {
            a->scale = want;
            a->late = 0;
            a->good = 0;
        }
    }
    return a->scale;
}

#endif
