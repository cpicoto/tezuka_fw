// iiod_capture.c - record RX IQ from a board through iiod (libiio network context), the way the app reads it
// in dvbt_iq mode. Writes cs16 (interleaved little-endian int16 I, Q) of one RX channel pair.
//
//   gcc -O2 -Wall tools/iiod_capture.c -liio -o iiod_capture
//   iiod_capture <host> <channel 1|2> <samples> <out.cs16>
#include <iio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s <host> <channel 1|2> <samples> <out.cs16>\n", argv[0]);
        return 2;
    }
    const char* host = argv[1];
    int ch = atoi(argv[2]);
    long want = atol(argv[3]);
    if ((ch != 1 && ch != 2) || want <= 0) { fprintf(stderr, "bad channel or sample count\n"); return 2; }
    struct iio_context* ctx = iio_create_network_context(host);
    if (!ctx) { fprintf(stderr, "iiod_capture: no iiod at %s\n", host); return 1; }
    struct iio_device* dev = iio_context_find_device(ctx, "cf-ad9361-lpc");
    if (!dev) { fprintf(stderr, "iiod_capture: cf-ad9361-lpc not found\n"); iio_context_destroy(ctx); return 1; }
    unsigned nch = iio_device_get_channels_count(dev);
    for (unsigned i = 0; i < nch; i++) iio_channel_disable(iio_device_get_channel(dev, i));
    char ni[16], nq[16];
    snprintf(ni, sizeof(ni), "voltage%d", ch == 2 ? 2 : 0);
    snprintf(nq, sizeof(nq), "voltage%d", ch == 2 ? 3 : 1);
    struct iio_channel* ci = iio_device_find_channel(dev, ni, false);
    struct iio_channel* cq = iio_device_find_channel(dev, nq, false);
    if (!ci || !cq) { fprintf(stderr, "iiod_capture: %s/%s not found\n", ni, nq); iio_context_destroy(ctx); return 1; }
    iio_channel_enable(ci);
    iio_channel_enable(cq);
    struct iio_buffer* buf = iio_device_create_buffer(dev, 262144, false);
    if (!buf) { fprintf(stderr, "iiod_capture: cannot create the RX buffer (busy?)\n"); iio_context_destroy(ctx); return 1; }
    FILE* f = fopen(argv[4], "wb");
    if (!f) { perror(argv[4]); iio_buffer_destroy(buf); iio_context_destroy(ctx); return 1; }
    long got = 0;
    int rc = 0;
    while (got < want) {
        ssize_t n = iio_buffer_refill(buf);
        if (n < 0) { fprintf(stderr, "iiod_capture: refill failed (%zd)\n", n); rc = 1; break; }
        const char* p = (const char*)iio_buffer_start(buf);
        long samples = (long)(((const char*)iio_buffer_end(buf) - p) / 4);
        if (samples > want - got) samples = want - got;
        if (fwrite(p, 4, (size_t)samples, f) != (size_t)samples) { perror("write"); rc = 1; break; }
        got += samples;
    }
    fclose(f);
    iio_buffer_destroy(buf);
    iio_context_destroy(ctx);
    fprintf(stderr, "iiod_capture: %ld samples from %s RX%d\n", got, host, ch);
    return rc;
}
