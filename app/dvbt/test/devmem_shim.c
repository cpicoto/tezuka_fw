// LD_PRELOAD shim for test/api_standard.sh: /dev/mem becomes the ordinary file named by DEVMEM_FILE, so the
// daemons find their FPGA cores (MAGIC and CAP_VER written by the script) on a PC. Registers are plain memory.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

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
