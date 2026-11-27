/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <signal.h>
#include <stdint.h>

typedef struct Media Media;
Media *media_open(const char *url, int transmit, int width, int height,
                  int fps_num, int fps_den, int bitrate,
                  volatile sig_atomic_t *stop);
/* One TV frame and its 48 kHz mono samples, all on the same timeline. */
int media_read(Media *m, uint8_t *rgb, float *audio, int samples);
int media_write(Media *m, const uint8_t *rgb, const float *audio, int samples);
int media_close(Media *m);
