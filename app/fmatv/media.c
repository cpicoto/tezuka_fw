/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "media.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#define AUDIO_RATE 48000
#define AUDIO_RING (AUDIO_RATE * 4)
#define VIDEO_QUEUE 32

struct Media {
    AVFormatContext *format;
    AVCodecContext *video, *audio;
    AVFrame *frame, *vout, *aout;
    AVPacket *packet;
    struct SwsContext *scale;
    struct SwrContext *resample;
    AVAudioFifo *fifo;
    int transmit, vi, ai, width, height, eof, header;
    AVRational fps;
    double origin, video_end, last_video;
    int64_t picture, sample, audio_end, deadline;
    uint8_t *pictures[VIDEO_QUEUE];
    double times[VIDEO_QUEUE];
    int queued;
    float *pcm;
    volatile sig_atomic_t *stop;
};

static int fail(const char *what, int code) {
    char text[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(code, text, sizeof text);
    fprintf(stderr, "fmatv media: %s: %s\n", what, text);
    return -1;
}

static int interrupted(void *opaque) {
    Media *m = opaque;
    return *m->stop || av_gettime_relative() > m->deadline;
}

static AVCodecContext *decoder(Media *m, int index) {
    AVCodecParameters *p = m->format->streams[index]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(p->codec_id);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) { fail("decoder unavailable", AVERROR_DECODER_NOT_FOUND); return NULL; }
    int rc = avcodec_parameters_to_context(c, p);
    c->thread_count = 1;
    if (rc >= 0) rc = avcodec_open2(c, codec, NULL);
    if (rc < 0) { fail("open decoder", rc); avcodec_free_context(&c); }
    return c;
}

static AVCodecContext *encoder(Media *m, enum AVCodecID id) {
    const AVCodec *codec = avcodec_find_encoder(id);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) { fail("encoder unavailable", AVERROR_ENCODER_NOT_FOUND); return NULL; }
    c->thread_count = 1;
    if (id == AV_CODEC_ID_MPEG2VIDEO) {
        c->width = m->width; c->height = m->height;
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->time_base = av_inv_q(m->fps); c->framerate = m->fps;
        c->gop_size = 12; c->max_b_frames = 0;
    } else {
        c->sample_rate = AUDIO_RATE; c->sample_fmt = AV_SAMPLE_FMT_S16;
        c->time_base = (AVRational){1, AUDIO_RATE};
        av_channel_layout_default(&c->ch_layout, 1);
        c->bit_rate = 128000;
    }
    if (m->format->oformat->flags & AVFMT_GLOBALHEADER)
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    return c;
}

static int output_stream(Media *m, AVCodecContext *c) {
    int rc = avcodec_open2(c, c->codec, NULL);
    if (rc < 0) return fail("open encoder", rc);
    AVStream *stream = avformat_new_stream(m->format, NULL);
    if (!stream) return fail("allocate stream", AVERROR(ENOMEM));
    stream->time_base = c->time_base;
    rc = avcodec_parameters_from_context(stream->codecpar, c);
    return rc < 0 ? fail("stream parameters", rc) : stream->index;
}

Media *media_open(const char *url, int transmit, int width, int height,
                  int fps_num, int fps_den, int bitrate,
                  volatile sig_atomic_t *stop) {
    Media *m = calloc(1, sizeof *m);
    if (!m) { fail("allocate media", AVERROR(ENOMEM)); return NULL; }
    m->transmit = transmit; m->width = width; m->height = height;
    m->fps = (AVRational){fps_num, fps_den}; m->stop = stop; m->ai = -1;
    m->deadline = av_gettime_relative() + 10000000;
    m->last_video = -1;
    m->frame = av_frame_alloc(); m->packet = av_packet_alloc();
    if (!m->frame || !m->packet) goto memory_error;
    avformat_network_init();
    int rc;
    if (transmit) {
        m->format = avformat_alloc_context();
        if (!m->format) goto memory_error;
        m->format->interrupt_callback = (AVIOInterruptCB){interrupted, m};
        const AVInputFormat *ts = av_find_input_format("mpegts");
        if (!ts) { fail("MPEG-TS demuxer unavailable", AVERROR_DEMUXER_NOT_FOUND); goto error; }
        AVDictionary *probe = NULL;
        av_dict_set(&probe, "probesize", "262144", 0);
        av_dict_set(&probe, "analyzeduration", "500000", 0);
        rc = avformat_open_input(&m->format, url, ts, &probe);
        av_dict_free(&probe);
        if (rc < 0) { fail("open input", rc); goto error; }
        rc = avformat_find_stream_info(m->format, NULL);
        if (rc < 0) { fail("probe input", rc); goto error; }
        m->vi = av_find_best_stream(m->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (m->vi < 0) { fail("input needs video", m->vi); goto error; }
        m->ai = av_find_best_stream(m->format, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
        m->video = decoder(m, m->vi);
        if (m->ai >= 0) m->audio = decoder(m, m->ai);
        else fprintf(stderr, "fmatv media: input has no audio; transmitting silence\n");
        if (!m->video || (m->ai >= 0 && !m->audio)) goto error;
        m->origin = m->format->start_time == AV_NOPTS_VALUE ? 0 :
                    (double)m->format->start_time / AV_TIME_BASE;
        m->pcm = calloc(AUDIO_RING, sizeof *m->pcm);
        if (!m->pcm) goto memory_error;
    } else {
        rc = avformat_alloc_output_context2(&m->format, NULL, "mpegts", url);
        if (rc < 0) { fail("create MPEG-TS output", rc); goto error; }
        m->format->interrupt_callback = (AVIOInterruptCB){interrupted, m};
        m->format->max_interleave_delta = 100000;
        m->video = encoder(m, AV_CODEC_ID_MPEG2VIDEO);
        m->audio = encoder(m, AV_CODEC_ID_MP2);
        if (!m->video || !m->audio) goto error;
        m->video->bit_rate = bitrate;
        m->vi = output_stream(m, m->video); m->ai = output_stream(m, m->audio);
        if (m->vi < 0 || m->ai < 0) goto error;
        m->vout = av_frame_alloc(); m->aout = av_frame_alloc();
        if (!m->vout || !m->aout) goto memory_error;
        m->vout->format = m->video->pix_fmt;
        m->vout->width = width; m->vout->height = height;
        m->aout->format = m->audio->sample_fmt;
        m->aout->sample_rate = AUDIO_RATE;
        m->aout->nb_samples = m->audio->frame_size;
        rc = av_channel_layout_copy(&m->aout->ch_layout, &m->audio->ch_layout);
        if (rc >= 0) rc = av_frame_get_buffer(m->vout, 32);
        if (rc >= 0) rc = av_frame_get_buffer(m->aout, 0);
        if (rc < 0) { fail("frame buffers", rc); goto error; }
        m->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_S16, 1, 4096);
        if (!m->fifo) goto memory_error;
        rc = avio_open2(&m->format->pb, url, AVIO_FLAG_WRITE,
                       &m->format->interrupt_callback, NULL);
        if (rc < 0) { fail("open output", rc); goto error; }
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "mpegts_flags", "resend_headers", 0);
        rc = avformat_write_header(m->format, &opts);
        av_dict_free(&opts);
        if (rc < 0) { fail("write header", rc); goto error; }
        m->header = 1;
    }
    return m;
memory_error:
    fail("allocate buffers", AVERROR(ENOMEM));
error:
    media_close(m);
    return NULL;
}

static double frame_time(Media *m, AVFrame *f, int index, double fallback) {
    if (f->best_effort_timestamp == AV_NOPTS_VALUE) return fallback;
    return f->best_effort_timestamp * av_q2d(m->format->streams[index]->time_base) - m->origin;
}

static int decoded(Media *m, int video) {
    AVFrame *f = m->frame;
    if (video) {
        double time = frame_time(m, f, m->vi, m->last_video < 0 ? 0 :
                                 m->last_video + av_q2d(av_inv_q(m->fps)));
        if (m->queued == VIDEO_QUEUE)
            return fail("video timestamps exceed bounded queue", AVERROR_INVALIDDATA);
        uint8_t *rgb = malloc((size_t)m->width * m->height * 3);
        if (!rgb) return fail("picture allocation", AVERROR(ENOMEM));
        m->scale = sws_getCachedContext(m->scale, f->width, f->height, f->format,
                    m->width, m->height, AV_PIX_FMT_RGB24, SWS_BILINEAR, NULL, NULL, NULL);
        if (!m->scale) { free(rgb); return fail("video conversion", AVERROR(ENOMEM)); }
        uint8_t *dst[] = {rgb}; int stride[] = {m->width * 3};
        sws_scale(m->scale, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, stride);
        m->pictures[m->queued] = rgb; m->times[m->queued++] = time;
        m->last_video = time;
        m->video_end = time + av_q2d(av_inv_q(m->fps));
    } else {
        if (!m->resample) {
            AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
            int rc = swr_alloc_set_opts2(&m->resample, &mono, AV_SAMPLE_FMT_FLT, AUDIO_RATE,
                       &f->ch_layout, f->format, f->sample_rate, 0, NULL);
            if (rc >= 0) rc = swr_init(m->resample);
            if (rc < 0) return fail("audio resampler", rc);
        }
        int count = swr_get_out_samples(m->resample, f->nb_samples);
        float *buf = av_malloc_array(count, sizeof *buf);
        if (!buf) return fail("audio allocation", AVERROR(ENOMEM));
        uint8_t *out[] = {(uint8_t *)buf};
        int64_t delay = swr_get_delay(m->resample, f->sample_rate);
        int64_t first = llround(frame_time(m, f, m->ai, (double)m->audio_end / AUDIO_RATE) * AUDIO_RATE) -
                        av_rescale(delay, AUDIO_RATE, f->sample_rate);
        int rc = swr_convert(m->resample, out, count,
                            (const uint8_t **)f->extended_data, f->nb_samples);
        if (rc < 0) { av_free(buf); return fail("convert audio", rc); }
        if (first + rc > m->sample + AUDIO_RING) {
            av_free(buf);
            return fail("audio timestamps exceed bounded queue", AVERROR_INVALIDDATA);
        }
        for (int i = 0; i < rc; i++)
            if (first + i >= m->sample)
                m->pcm[(first + i) % AUDIO_RING] = buf[i];
        if (first + rc > m->audio_end) m->audio_end = first + rc;
        av_free(buf);
    }
    return 0;
}

static int decode_packet(Media *m, AVCodecContext *c, int video, AVPacket *p) {
    int rc = avcodec_send_packet(c, p);
    if (rc < 0) return fail("decode packet", rc);
    while ((rc = avcodec_receive_frame(c, m->frame)) >= 0) {
        int status = decoded(m, video);
        av_frame_unref(m->frame);
        if (status < 0) return -1;
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : fail("decoded frame", rc);
}

int media_read(Media *m, uint8_t *rgb, float *audio, int samples) {
    const double time = m->picture * av_q2d(av_inv_q(m->fps));
    m->deadline = av_gettime_relative() + 5000000;
    /* One future picture plus the corresponding audio prevents demux order
       from making a FIFO deadlock or advancing sound ahead of the picture. */
    while (!m->eof && (m->last_video < time + av_q2d(av_inv_q(m->fps)) ||
           (m->ai >= 0 && m->audio_end < m->sample + samples))) {
        int rc = av_read_frame(m->format, m->packet);
        if (rc == AVERROR_EOF) {
            if (decode_packet(m, m->video, 1, NULL) < 0) return -1;
            if (m->audio && decode_packet(m, m->audio, 0, NULL) < 0) return -1;
            m->eof = 1; break;
        }
        if (rc < 0) return fail("read input (stalled streams stop TX)", rc);
        int status = 0;
        if (m->packet->stream_index == m->vi)
            status = decode_packet(m, m->video, 1, m->packet);
        else if (m->packet->stream_index == m->ai)
            status = decode_packet(m, m->audio, 0, m->packet);
        av_packet_unref(m->packet);
        if (status < 0) return -1;
    }
    if (m->eof && time >= m->video_end - 1e-7) return 0;
    while (m->queued > 1 && m->times[1] <= time + 1e-6) {
        free(m->pictures[0]);
        memmove(m->pictures, m->pictures + 1, (--m->queued) * sizeof *m->pictures);
        memmove(m->times, m->times + 1, m->queued * sizeof *m->times);
    }
    if (!m->queued) return fail("no decoded video", AVERROR_INVALIDDATA);
    memcpy(rgb, m->pictures[0], (size_t)m->width * m->height * 3);
    for (int i = 0; i < samples; i++) {
        int64_t index = (m->sample + i) % AUDIO_RING;
        audio[i] = m->pcm[index]; m->pcm[index] = 0;
    }
    m->sample += samples; m->picture++;
    return 1;
}

static int encode_frame(Media *m, AVCodecContext *c, int index, AVFrame *f) {
    int rc = avcodec_send_frame(c, f);
    if (rc < 0) return fail("encode frame", rc);
    while ((rc = avcodec_receive_packet(c, m->packet)) >= 0) {
        av_packet_rescale_ts(m->packet, c->time_base, m->format->streams[index]->time_base);
        m->packet->stream_index = index;
        int written = av_interleaved_write_frame(m->format, m->packet);
        av_packet_unref(m->packet);
        if (written < 0) return fail("write transport stream", written);
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : fail("encoded packet", rc);
}

static int output_audio(Media *m, int final) {
    int size = m->audio->frame_size;
    while (av_audio_fifo_size(m->fifo) >= size || (final && av_audio_fifo_size(m->fifo))) {
        int rc = av_frame_make_writable(m->aout);
        if (rc < 0) return fail("audio frame writable", rc);
        memset(m->aout->data[0], 0, size * sizeof(int16_t));
        int count = av_audio_fifo_size(m->fifo);
        if (count > size) count = size;
        if (av_audio_fifo_read(m->fifo, (void **)m->aout->data, count) != count)
            return fail("read audio FIFO", AVERROR(EIO));
        m->aout->pts = m->sample; m->sample += size;
        if (encode_frame(m, m->audio, m->ai, m->aout) < 0) return -1;
    }
    return 0;
}

int media_write(Media *m, const uint8_t *rgb, const float *audio, int samples) {
    m->deadline = av_gettime_relative() + 5000000;
    int rc = av_frame_make_writable(m->vout);
    if (rc < 0) return fail("video frame writable", rc);
    m->scale = sws_getCachedContext(m->scale, m->width, m->height, AV_PIX_FMT_RGB24,
                   m->width, m->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
    if (!m->scale) return fail("video conversion", AVERROR(ENOMEM));
    const uint8_t *src[] = {rgb}; int stride[] = {m->width * 3};
    sws_scale(m->scale, src, stride, 0, m->height, m->vout->data, m->vout->linesize);
    m->vout->pts = m->picture++;
    if (encode_frame(m, m->video, m->vi, m->vout) < 0) return -1;
    int16_t *pcm = av_malloc_array(samples, sizeof *pcm);
    if (!pcm) return fail("audio conversion", AVERROR(ENOMEM));
    for (int i = 0; i < samples; i++)
        pcm[i] = (int16_t)lrintf(fmaxf(-1, fminf(1, audio[i])) * 32767);
    void *data[] = {pcm};
    rc = av_audio_fifo_write(m->fifo, data, samples);
    av_free(pcm);
    if (rc != samples) return fail("write audio FIFO", AVERROR(ENOMEM));
    if (output_audio(m, 0) < 0) return -1;
    avio_flush(m->format->pb);
    return m->format->pb->error < 0 ? fail("flush output", m->format->pb->error) : 0;
}

int media_close(Media *m) {
    if (!m) return 0;
    int rc = 0;
    if (m->header) {
        m->deadline = av_gettime_relative() + 2000000;
        if (output_audio(m, 1) < 0 ||
            encode_frame(m, m->video, m->vi, NULL) < 0 ||
            encode_frame(m, m->audio, m->ai, NULL) < 0) rc = -1;
        int status = av_write_trailer(m->format);
        if (status < 0) rc = fail("write trailer", status);
    }
    if (m->format) {
        if (m->transmit) avformat_close_input(&m->format);
        else {
            if (m->format->pb) {
                int status = avio_closep(&m->format->pb);
                if (status < 0) rc = fail("close output", status);
            }
            avformat_free_context(m->format);
        }
    }
    avcodec_free_context(&m->video); avcodec_free_context(&m->audio);
    av_frame_free(&m->frame); av_frame_free(&m->vout); av_frame_free(&m->aout);
    av_packet_free(&m->packet);
    sws_freeContext(m->scale); swr_free(&m->resample);
    if (m->fifo) av_audio_fifo_free(m->fifo);
    for (int i = 0; i < m->queued; i++) free(m->pictures[i]);
    free(m->pcm); free(m);
    return rc;
}
