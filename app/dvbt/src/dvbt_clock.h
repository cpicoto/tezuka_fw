// The AD9363 has one sample clock for both directions, and two daemons set it: the receiver for its bandwidth,
// the transmitter for its own while it is on the air. They share
//   - a lock, held from the check "may I change it" to the change itself (and, in the transmitter, until its
//     LO is on, which is what the receiver checks)
//   - the rate the receiver needs, which the transmitter gives back when it stops. The receiver keeps it
//     up to date, also when it is retuned during a transmission.
#ifndef DVBT_CLOCK_H
#define DVBT_CLOCK_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>

#define DVBT_CLOCK_DUPLEX_HZ 6857143L      // 2 and 6 MHz
#define DVBT_CLOCK_LOCK_FILE "/tmp/dvbt_clock.lock"
#define DVBT_CLOCK_RX_FILE   "/tmp/dvbt_rx_clock"

static inline int dvbt_clock_lock(void) {
    int fd = open(DVBT_CLOCK_LOCK_FILE, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0)
        while (flock(fd, LOCK_EX) != 0 && errno == EINTR) {}
    return fd;
}
static inline void dvbt_clock_unlock(int fd) {
    if (fd >= 0) close(fd);
}

// Both with the lock held
static inline void dvbt_clock_rx_set(long hz) {
    FILE* f = fopen(DVBT_CLOCK_RX_FILE, "w");
    if (!f) return;
    fprintf(f, "%ld\n", hz);
    fclose(f);
}
static inline long dvbt_clock_rx_get(void) {
    char b[32] = "";
    FILE* f = fopen(DVBT_CLOCK_RX_FILE, "r");
    if (f) {
        if (!fgets(b, sizeof(b), f)) b[0] = '\0';
        fclose(f);
    }
    long hz = strtol(b, NULL, 10);
    return (hz >= 3000000L && hz <= 10000000L) ? hz : DVBT_CLOCK_DUPLEX_HZ;
}

#endif
