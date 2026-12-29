// LD_PRELOAD shim for test/api_standard.sh: /dev/mem becomes the ordinary file named by DEVMEM_FILE, so the
// daemons find their FPGA cores (MAGIC and CAP_VER written by the script) on a PC. Registers are plain memory.
// With IIO_SYSFS the settings of the radio are files in that directory.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int open(const char* path, int flags, ...) {
    static int (*real_open)(const char*, int, ...);
    if (!real_open) real_open = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    const char* f = getenv("DEVMEM_FILE");
    if (f && strcmp(path, "/dev/mem") == 0) { path = f; flags &= ~O_SYNC; }
    return real_open(path, flags, mode);
}

// NO_SLAVE: the address of a page where the bitstream has nothing. Reading there ends the program, as on the board
void* mmap(void* a, size_t n, int prot, int flags, int fd, off_t off) {
    static void* (*real_mmap)(void*, size_t, int, int, int, off_t);
    if (!real_mmap) real_mmap = (void* (*)(void*, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
    const char* s = getenv("NO_SLAVE");
    if (s && off && off == (off_t)strtoull(s, NULL, 16)) prot = PROT_NONE;
    return real_mmap(a, n, prot, flags, fd, off);
}

FILE* fopen(const char* path, const char* mode) {
    static FILE* (*real_fopen)(const char*, const char*);
    if (!real_fopen) real_fopen = (FILE* (*)(const char*, const char*))dlsym(RTLD_NEXT, "fopen");
    static const char dev[] = "/sys/bus/iio/devices/iio:device0/";
    const char* d = getenv("IIO_SYSFS");
    char p[512];
    if (d && strncmp(path, dev, sizeof(dev) - 1) == 0) { snprintf(p, sizeof(p), "%s/%s", d, path + sizeof(dev) - 1); path = p; }
    return real_fopen(path, mode);
}
