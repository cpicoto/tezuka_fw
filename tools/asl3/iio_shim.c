// LD_PRELOAD shim for test_fm.sh: stands in for the radio chip and its two DMA devices, so that asl_fm can run on a PC.
//
// FM_SIM is a directory. What the program writes under /sys and /run lands in files there. Samples of the receiver
// come from FM_SIM/rx.iq (over and over; without it, zeros) at the speed of the real radio, samples for the
// transmitter go to FM_SIM/tx.iq while its buffer runs. FM_SIM/events has one line per thing that matters, with the
// time in ms: settings of the chip, buffer on and off, first block, underrun.
// FM_SIM/hang_rx or hang_tx: that device stops. Not simulated: everything analog, and what the real driver refuses.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RATE 3072000.0
typedef struct { uint32_t type, size, count, id; } Alloc;
typedef struct { uint32_t id, size, used, type, flags, offset; uint64_t ts; } Block;
typedef struct { int fd, tx, n; uint32_t size; uint8_t* mem; int q[8]; int qn; double due; int file; int started, dry; } Dev;
static Dev dev[2] = {{.fd = -1}, {.fd = -1, .tx = 1}};        // 0 receiver, 1 transmitter
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

static void* sym(const char* n) { return dlsym(RTLD_NEXT, n); }
static int (*r_open)(const char*, int, ...);
static __attribute__((constructor)) void init(void) { r_open = (int (*)(const char*, int, ...))sym("open"); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static const char* dir(void) { const char* d = getenv("FM_SIM"); return d ? d : "/nonexistent"; }
static int in_dir(const char* name, char* p, size_t n) { snprintf(p, n, "%s/%s", dir(), name); return access(p, F_OK) == 0; }

static void event(const char* fmt, ...) {
    char s[200], p[300];
    va_list ap;
    int n = snprintf(s, sizeof(s), "%.1f ", now() * 1000);
    va_start(ap, fmt);
    n += vsnprintf(s + n, sizeof(s) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    s[n++] = '\n';
    in_dir("events", p, sizeof(p));
    int fd = r_open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) { (void)!((ssize_t (*)(int, const void*, size_t))sym("write"))(fd, s, (size_t)n); ((int (*)(int))sym("close"))(fd); }   // not the ones below: the lock may be held
}

// /sys/bus/iio/devices/iio:device0/x -> FM_SIM/phy/x, device1 (receiver) -> rx, device2 (transmitter) -> tx
static const char* map(const char* path, char* p, size_t n) {
    static const char* const from[] = {"/sys/bus/iio/devices/iio:device0/", "/sys/bus/iio/devices/iio:device1/", "/sys/bus/iio/devices/iio:device2/",
                                       "/sys/kernel/debug/iio/iio:device0/", "/sys/class/leds/ptt/", "/run/", "/tmp/dvbt_"};
    static const char* const to[] = {"phy/", "rx/", "tx/", "dbg_", "led_", "run_", "tmp_dvbt_"};
    if (strncmp(path, "/sys/bus/iio/devices/", 21) == 0 && strncmp(path + 21, "iio:device", 10) == 0 && path[31] > '2') return "/nonexistent";
#ifdef SHARED_FILES                                           // lock and TX INHIBIT are shared with dvbt_tx_daemon
    const int n_map = 5;
#else
    const int n_map = 7;
#endif
    for (int i = 0; i < n_map; i++)
        if (strncmp(path, from[i], strlen(from[i])) == 0) { snprintf(p, n, "%s/%s%s", dir(), to[i], path + strlen(from[i])); return p; }
    return path;
}

static char watch[256][72];                                   // what is behind a descriptor that is open for writing

int open(const char* path, int flags, ...) {
    char p[400], id[20];
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    for (int i = 0; i < 2; i++) {
        snprintf(id, sizeof(id), "/dev/iio:device%d", i + 1);
        if (strcmp(path, id) != 0) continue;
        pthread_mutex_lock(&lk);
        Dev* d = &dev[i];
        d->fd = r_open("/dev/null", O_RDWR | O_CLOEXEC);
        d->n = d->qn = d->started = d->dry = 0;
        d->file = in_dir(i ? "tx.iq" : "rx.iq", p, sizeof(p)) || i ? r_open(p, i ? O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC : O_RDONLY | O_CLOEXEC, 0644) : -1;
        pthread_mutex_unlock(&lk);
        return d->fd;
    }
    const char* q = map(path, p, sizeof(p));
    if (q != path && (flags & O_ACCMODE) == O_WRONLY && !(flags & O_CREAT)) flags |= O_TRUNC;
    int fd = r_open(q, flags, mode);
    if (fd >= 0 && fd < 256) { watch[fd][0] = 0; if (q != path && (flags & O_ACCMODE) != O_RDONLY) snprintf(watch[fd], sizeof(watch[fd]), "%s", q + strlen(dir()) + 1); }
    return fd;
}

int access(const char* path, int mode) {
    static int (*r)(const char*, int);
    char p[400];
    if (!r) r = (int (*)(const char*, int))sym("access");
    return r(map(path, p, sizeof(p)), mode);
}

int unlink(const char* path) {
    static int (*r)(const char*);
    char p[400];
    if (!r) r = (int (*)(const char*))sym("unlink");
    return r(map(path, p, sizeof(p)));
}

FILE* fopen(const char* path, const char* mode) {
    static FILE* (*r)(const char*, const char*);
    char p[400];
    if (!r) r = (FILE* (*)(const char*, const char*))sym("fopen");
    return r(map(path, p, sizeof(p)), mode);
}

ssize_t write(int fd, const void* b, size_t n) {
    static ssize_t (*r)(int, const void*, size_t);
    if (!r) r = (ssize_t (*)(int, const void*, size_t))sym("write");
    if (fd >= 0 && fd < 256 && watch[fd][0] && n < 64) {
        event("%s %.*s", watch[fd], (int)n, (const char*)b);
        // the debug file: "0x27" selects, "0x27 0x10" writes; reading gives the value
        if (strcmp(watch[fd], "dbg_direct_reg_access") == 0) {
            static char val[64] = "0x03";
            const char* sp = memchr(b, ' ', n);
            if (sp) snprintf(val, sizeof(val), "%.*s", (int)(n - (size_t)(sp + 1 - (const char*)b)), sp + 1);
            (void)!r(fd, val, strlen(val));
            return (ssize_t)n;
        }
        if (strcmp(watch[fd], "tx/buffer/enable") == 0 && *(const char*)b == '1') { pthread_mutex_lock(&lk); dev[1].started = 1; pthread_mutex_unlock(&lk); }
        if (strcmp(watch[fd], "rx/buffer/enable") == 0 && *(const char*)b == '1') { pthread_mutex_lock(&lk); dev[0].started = 1; dev[0].due = now(); pthread_mutex_unlock(&lk); }
    }
    return r(fd, b, n);
}

int close(int fd) {
    static int (*r)(int);
    if (!r) r = (int (*)(int))sym("close");
    pthread_mutex_lock(&lk);
    for (int i = 0; i < 2; i++)
        if (fd >= 0 && dev[i].fd == fd) { if (dev[i].file >= 0) r(dev[i].file); dev[i].mem = NULL; dev[i].fd = -1; }
    pthread_mutex_unlock(&lk);
    if (fd >= 0 && fd < 256) watch[fd][0] = 0;
    return r(fd);
}

static Dev* of(int fd) { return fd >= 0 && dev[0].fd == fd ? &dev[0] : fd >= 0 && dev[1].fd == fd ? &dev[1] : NULL; }

void* mmap(void* a, size_t n, int prot, int flags, int fd, off_t off) {
    static void* (*r)(void*, size_t, int, int, int, off_t);
    if (!r) r = (void* (*)(void*, size_t, int, int, int, off_t))sym("mmap");
    Dev* d = of(fd);
    if (!d) return r(a, n, prot, flags, fd, off);
    return r(d->mem + off, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    Dev* d = of(fd);
    if (!d) return ((int (*)(int, unsigned long, void*))sym("ioctl"))(fd, req, arg);
    int rc = 0;
    Block* b = (Block*)arg;
    pthread_mutex_lock(&lk);
    switch (req & 0xff) {
    case 0xa0: {
        Alloc* q = (Alloc*)arg;
        d->size = q->size; d->n = (int)q->count;
        d->mem = ((void* (*)(void*, size_t, int, int, int, off_t))sym("mmap"))(NULL, (size_t)d->size * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        break; }
    case 0xa2: b->size = d->size; b->offset = b->id * d->size; break;
    case 0xa3:
        if (d->tx) {
            double t = now();
            if (d->qn == 0) {
                if (!d->dry) event("tx first_block"); else event("tx underrun %.1f", (t - d->due) * 1000);
                d->dry = 1; d->due = t;
            }
            if (d->file >= 0) (void)!((ssize_t (*)(int, const void*, size_t))sym("write"))(d->file, d->mem + (size_t)b->id * d->size, b->used);
        }
        d->q[d->qn++] = (int)b->id;
        break;
    case 0xa4:
        if (!d->qn || now() < d->due + d->size / 4 / RATE) { errno = EAGAIN; rc = -1; break; }
        memset(b, 0, sizeof(*b));
        b->id = (uint32_t)d->q[0]; b->size = b->used = d->size;
        memmove(d->q, d->q + 1, (size_t)--d->qn * sizeof(int));
        d->due += d->size / 4 / RATE;
        if (!d->tx) {
            uint8_t* m = d->mem + (size_t)b->id * d->size;
            ssize_t g = d->file >= 0 ? read(d->file, m, d->size) : -1;
            if (g != (ssize_t)d->size) { memset(m, 0, d->size); if (d->file >= 0) { lseek(d->file, 0, SEEK_SET); (void)!read(d->file, m, d->size); } }
        }
        break;
    default: break;
    }
    pthread_mutex_unlock(&lk);
    return rc;
}

// A block is ready when the radio would have filled or sent it
int poll(struct pollfd* f, nfds_t n, int ms) {
    static int (*r)(struct pollfd*, nfds_t, int);
    char p[300];
    if (!r) r = (int (*)(struct pollfd*, nfds_t, int))sym("poll");
    Dev* d = n == 1 ? of(f->fd) : NULL;
    if (!d) return r(f, n, ms);
    double end = now() + ms / 1000.0;
    for (;;) {
        pthread_mutex_lock(&lk);
        double at = d->qn && d->started && !in_dir(d->tx ? "hang_tx" : "hang_rx", p, sizeof(p)) ? d->due + d->size / 4 / RATE : 1e18;
        pthread_mutex_unlock(&lk);
        double t = now();
        if (t >= at) { f->revents = f->events; return 1; }
        if (t >= end) { f->revents = 0; return 0; }
        double w = (at < end ? at : end) - t;
        struct timespec s = {0, (long)((w > 0.01 ? 0.01 : w) * 1e9) + 1000};
        nanosleep(&s, NULL);
    }
}
