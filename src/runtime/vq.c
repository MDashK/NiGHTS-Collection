/* The queue between the Saturn model (game thread, the producer) and the renderer (the consumer):
 * VDP1 draw lists, erases and pictures in the order the console does them (see gpu_iface.h).
 *
 * A ring of events plus a pool of VQ_LISTS command lists with fixed capacities. The game thread
 * blocks when every list or every event slot is in use (backpressure: the game cannot run more
 * than a few frames ahead of the renderer); the consumer pops events in order and gives each
 * VQ_DRAW's list back with vq_done.
 * The host build has one thread: it installs a synchronous consumer (vq_set_sync_consumer) that
 * is called after every push and drains the queue at once, so nothing ever blocks there.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "saturn.h"

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
/* VitaSDK's pthread condition variables only work in threads made by pthread_create: a wait in the
 * game thread (made by sceKernelCreateThread, for its core, priority and 16 MB stack) crashed in
 * pte_osSemaphoreCancellablePend. So on the Vita a wait lets the mutex go for a short sleep and
 * looks again; the mutex itself is fine in any thread. */
#define WAIT_US 100
static void cv_wait(pthread_cond_t *cv, pthread_mutex_t *m)
{
    (void)cv;
    pthread_mutex_unlock(m);
    sceKernelDelayThread(WAIT_US);
    pthread_mutex_lock(m);
}
#define cv_signal(cv) ((void)(cv))
#define cv_broadcast(cv) ((void)(cv))
#else
#define cv_wait(cv, m) pthread_cond_wait(cv, m)
#define cv_signal(cv) pthread_cond_signal(cv)
#define cv_broadcast(cv) pthread_cond_broadcast(cv)
#endif

int vdp1_gpu;

#define VQ_LISTS 4
#define VQ_EVENTS 64             /* a frame is about 3 events (erase, draw, picture) */
#define LIST_CMDS 4096           /* the census saw at most 392 commands in a list */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_event = PTHREAD_COND_INITIALIZER;   /* an event was pushed */
static pthread_cond_t cv_space = PTHREAD_COND_INITIALIZER;   /* an event slot or a list was freed */
static VqEvent ring[VQ_EVENTS];
static int head, count, frames_queued;
static Vdp1List pool[VQ_LISTS];
static int list_busy[VQ_LISTS];
static uint32_t list_serial;
static int inited;
static void (*sync_consumer)(void);

static void init(void)
{
    /* called on the game thread before the first push; the consumer only sees lists after that */
    if (inited) return;
    for (int i = 0; i < VQ_LISTS; i++) {
        Vdp1List *l = &pool[i];
        l->cap_cmd = LIST_CMDS;
        l->cmd = (Vdp1Cmd *)malloc(sizeof(Vdp1Cmd) * LIST_CMDS);
        l->texels = vdp1_tex_arena(&l->cap_tex);        /* t43: one for all the lists (vdp1.c) */
        if (!l->cmd || !l->texels) { rt_log("FATAL: no memory for the VDP1 lists"); host_exit(5); }
    }
    inited = 1;
}

void vq_set_sync_consumer(void (*fn)(void)) { sync_consumer = fn; }

Vdp1List *vq_list_get(int buf)
{
    init();
    if (sync_consumer) sync_consumer();
    pthread_mutex_lock(&mu);
    uint64_t t0 = 0;
    for (;;) {
        for (int i = 0; i < VQ_LISTS; i++)
            if (!list_busy[i]) {
                list_busy[i] = 1;
                pool[i].serial = ++list_serial;
                pthread_mutex_unlock(&mu);
                if (t0) perf_acc[PERF_WAIT] += host_time_us() - t0;
                Vdp1List *l = &pool[i];
                l->buf = buf;
                l->ncmd = l->ntex = l->overflow = 0;
                return l;
            }
        if (!t0) t0 = host_time_us();                 /* every list in use: the renderer is behind */
        cv_wait(&cv_space, &mu);
    }
}

static void release(Vdp1List *l)
{
    pthread_mutex_lock(&mu);
    list_busy[l - pool] = 0;
    cv_broadcast(&cv_space);
    pthread_mutex_unlock(&mu);
}

void vq_list_release(Vdp1List *l) { release(l); }

/* 1 when no list numbered serial or less is in use any more. Waits for the renderer up to wait_us:
 * not for ever, a list held back (vita_main.c) may be waiting for what the caller queues next */
int vq_done_before(uint32_t serial, int wait_us)
{
    uint64_t t0 = 0;
    for (;;) {
        int busy = 0;
        pthread_mutex_lock(&mu);
        for (int i = 0; i < VQ_LISTS; i++) busy |= list_busy[i] && (int32_t)(pool[i].serial - serial) <= 0;
        pthread_mutex_unlock(&mu);
        if (!busy) break;
        if (sync_consumer) return 0;
        uint64_t now = host_time_us();
        if (!t0) t0 = now;
        if (now - t0 >= (uint64_t)wait_us) { perf_acc[PERF_WAIT] += now - t0; return 0; }
#ifdef __vita__
        sceKernelDelayThread(WAIT_US);
#endif
    }
    if (t0) perf_acc[PERF_WAIT] += host_time_us() - t0;
    return 1;
}

static void push(const VqEvent *e)
{
    init();
    pthread_mutex_lock(&mu);
    uint64_t t0 = count == VQ_EVENTS ? host_time_us() : 0;
    while (count == VQ_EVENTS) {
        if (sync_consumer) {                 /* cannot happen (drained after each push); be safe */
            pthread_mutex_unlock(&mu);
            sync_consumer();
            pthread_mutex_lock(&mu);
            continue;
        }
        cv_wait(&cv_space, &mu);
    }
    if (t0) perf_acc[PERF_WAIT] += host_time_us() - t0;
    ring[(head + count) % VQ_EVENTS] = *e;
    count++;
    if (e->type == VQ_FRAME) frames_queued++;
    cv_signal(&cv_event);
    pthread_mutex_unlock(&mu);
    if (sync_consumer) sync_consumer();
}

void vq_push_draw(Vdp1List *l)
{
    VqEvent e;
    memset(&e, 0, sizeof e);
    e.type = VQ_DRAW;
    e.buf = l->buf;
    e.list = l;
    push(&e);
}

void vq_push_erase(int buf, int x1, int y1, int x2, int y2, uint16_t word)
{
    VqEvent e;
    memset(&e, 0, sizeof e);
    e.type = VQ_ERASE;
    e.buf = buf;
    e.x1 = x1; e.y1 = y1; e.x2 = x2; e.y2 = y2;
    e.word = word;
    push(&e);
}

void vq_push_frame(int display_buf, void *user) { vq_push_frame_keep(display_buf, user, 0); }

void vq_push_frame_keep(int display_buf, void *user, int keep)
{
    VqEvent e;
    memset(&e, 0, sizeof e);
    e.type = VQ_FRAME;
    e.buf = display_buf;
    e.user = user;
    e.keep = keep;
    push(&e);
}

int vq_pop(VqEvent *e, int wait_us)
{
    pthread_mutex_lock(&mu);
    if (!count && wait_us != 0) {
        if (wait_us < 0) {
            while (!count) cv_wait(&cv_event, &mu);
        } else {
#ifdef __vita__
            uint64_t end = sceKernelGetProcessTimeWide() + (uint64_t)wait_us;
            while (!count && sceKernelGetProcessTimeWide() < end) cv_wait(&cv_event, &mu);
#else
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += wait_us / 1000000;
            ts.tv_nsec += (long)(wait_us % 1000000) * 1000;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            while (!count)
                if (pthread_cond_timedwait(&cv_event, &mu, &ts) == ETIMEDOUT) break;
#endif
        }
    }
    if (!count) { pthread_mutex_unlock(&mu); return 0; }
    *e = ring[head];
    head = (head + 1) % VQ_EVENTS;
    count--;
    if (e->type == VQ_FRAME) frames_queued--;
    cv_broadcast(&cv_space);
    pthread_mutex_unlock(&mu);
    return 1;
}

void vq_done(VqEvent *e)
{
    if (e->type == VQ_DRAW && e->list) release(e->list);
}

int vq_pending_frames(void)
{
    pthread_mutex_lock(&mu);
    int n = frames_queued;
    pthread_mutex_unlock(&mu);
    return n;
}

int vq_peek(VqEvent *out, int max)
{
    pthread_mutex_lock(&mu);
    int n = count < max ? count : max;
    for (int i = 0; i < n; i++) out[i] = ring[(head + i) % VQ_EVENTS];
    pthread_mutex_unlock(&mu);
    return n;
}
