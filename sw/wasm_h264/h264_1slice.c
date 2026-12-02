// ============================================================================
// LibreSDR Single-Slice H.264 WebAssembly Encoder (minih264e + WASM SIMD128)
// ============================================================================
// Guarantees strict single-slice (slices=1, desired_nalu_bytes=0) Annex-B
// H.264 output inside a browser Web Worker — solves Linux Chrome/Chromium
// OpenH264 multi-slice horizontal banding artifacts without requiring
// SharedArrayBuffer / COOP / COEP headers.
// ============================================================================

#define H264E_SVC_API 0
#define H264E_MAX_THREADS 0
#define H264E_ENABLE_DENOISE 0
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define EXPORT
#endif

typedef struct {
    int width;
    int height;
    int fps;
    int gop;
    int speed;
    int stride_y;
    int stride_uv;
    int pad_h;

    H264E_persist_t* enc;
    H264E_scratch_t* scratch;

    uint8_t* y_plane;
    uint8_t* u_plane;
    uint8_t* v_plane;
    uint8_t* staging_buf; // RGBA or NV12 staging buffer
    size_t   staging_cap;

    unsigned char* last_out_ptr;
    int            last_out_len;
    int            last_is_key;
    uint32_t       frame_idx;
} WasmH264Ctx;

static WasmH264Ctx g_ctx;

static void* alloc_aligned64(size_t sz) {
    size_t rounded = (sz + 63U) & ~63U;
    if (rounded == 0) rounded = 64;
    void* p = NULL;
    if (posix_memalign(&p, 64, rounded) != 0) return NULL;
    memset(p, 0, rounded);
    return p;
}

EXPORT void enc_destroy(void) {
    if (g_ctx.enc)         { free(g_ctx.enc);         g_ctx.enc = NULL; }
    if (g_ctx.scratch)     { free(g_ctx.scratch);     g_ctx.scratch = NULL; }
    if (g_ctx.y_plane)     { free(g_ctx.y_plane);     g_ctx.y_plane = NULL; }
    if (g_ctx.u_plane)     { free(g_ctx.u_plane);     g_ctx.u_plane = NULL; }
    if (g_ctx.v_plane)     { free(g_ctx.v_plane);     g_ctx.v_plane = NULL; }
    if (g_ctx.staging_buf) { free(g_ctx.staging_buf); g_ctx.staging_buf = NULL; }
    memset(&g_ctx, 0, sizeof(g_ctx));
}

EXPORT int enc_create(int width, int height, int fps, int bitrate_bps, int gop, int speed) {
    enc_destroy();

    width  &= ~1;
    height &= ~1;
    if (width < 64 || height < 64 || width > 1920 || height > 1088) return -1;
    if (fps < 1 || fps > 60) fps = 30;
    if (gop < 1) gop = fps;
    if (bitrate_bps < 100000) bitrate_bps = 100000;
    if (speed < 0) speed = 0;
    if (speed > 10) speed = 10;

    int stride_y  = (width + 15) & ~15;
    int stride_uv = ((width >> 1) + 15) & ~15;
    int pad_h     = (height + 15) & ~15;

    H264E_create_param_t cp;
    memset(&cp, 0, sizeof(cp));
    cp.width  = width;
    cp.height = height;
    cp.gop    = gop;
    // 1.0 s VBV buffer for tight CBR suitable for DVB-T 2 MHz muxrate
    int vbv = bitrate_bps / 8;
    if (vbv < 32768) vbv = 32768;
    cp.vbv_size_bytes                = vbv;
    cp.vbv_overflow_empty_frame_flag = 0;
    cp.vbv_underflow_stuffing_flag   = 0;
    cp.fine_rate_control_flag        = 1;
    cp.const_input_flag              = 1;
    cp.max_long_term_reference_frames = 0;
    cp.enableNEON                    = 1;
    cp.temporal_denoise_flag         = 0;
    cp.sps_id                        = 0;

    int sz_persist = 0, sz_scratch = 0;
    int rc = H264E_sizeof(&cp, &sz_persist, &sz_scratch);
    if (rc != H264E_STATUS_SUCCESS) return -(100 + rc);

    g_ctx.enc     = (H264E_persist_t*)alloc_aligned64((size_t)sz_persist);
    g_ctx.scratch = (H264E_scratch_t*)alloc_aligned64((size_t)sz_scratch);
    g_ctx.y_plane = (uint8_t*)alloc_aligned64((size_t)stride_y * (size_t)pad_h);
    g_ctx.u_plane = (uint8_t*)alloc_aligned64((size_t)stride_uv * (size_t)(pad_h >> 1));
    g_ctx.v_plane = (uint8_t*)alloc_aligned64((size_t)stride_uv * (size_t)(pad_h >> 1));
    g_ctx.staging_cap = (size_t)width * (size_t)height * 4U;
    g_ctx.staging_buf = (uint8_t*)alloc_aligned64(g_ctx.staging_cap);

    if (!g_ctx.enc || !g_ctx.scratch || !g_ctx.y_plane || !g_ctx.u_plane ||
        !g_ctx.v_plane || !g_ctx.staging_buf) {
        enc_destroy();
        return -2;
    }

    rc = H264E_init(g_ctx.enc, &cp);
    if (rc != H264E_STATUS_SUCCESS) {
        enc_destroy();
        return -(200 + rc);
    }

    g_ctx.width     = width;
    g_ctx.height    = height;
    g_ctx.fps       = fps;
    g_ctx.gop       = gop;
    g_ctx.speed     = speed;
    g_ctx.stride_y  = stride_y;
    g_ctx.stride_uv = stride_uv;
    g_ctx.pad_h     = pad_h;
    g_ctx.frame_idx = 0;
    return 0;
}

EXPORT void enc_set_vbv(int bitrate_bps) {
    if (!g_ctx.enc) return;
    int vbv = bitrate_bps / 8;
    if (vbv < 32768) vbv = 32768;
    H264E_set_vbv_state(g_ctx.enc, vbv, -1);
}

EXPORT uint8_t* enc_get_y_ptr(void)       { return g_ctx.y_plane; }
EXPORT uint8_t* enc_get_u_ptr(void)       { return g_ctx.u_plane; }
EXPORT uint8_t* enc_get_v_ptr(void)       { return g_ctx.v_plane; }
EXPORT int      enc_get_stride_y(void)    { return g_ctx.stride_y; }
EXPORT int      enc_get_stride_uv(void)   { return g_ctx.stride_uv; }
EXPORT uint8_t* enc_get_staging_ptr(void) { return g_ctx.staging_buf; }
EXPORT uint8_t* enc_get_out_ptr(void)     { return (uint8_t*)g_ctx.last_out_ptr; }
EXPORT int      enc_get_out_len(void)     { return g_ctx.last_out_len; }
EXPORT int      enc_get_is_key(void)      { return g_ctx.last_is_key; }

// Copy tightly-packed or strided I420 from staging_buf into aligned Y/U/V planes
EXPORT void enc_copy_i420_from_staging(int y_off, int y_stride, int u_off, int u_stride, int v_off, int v_stride) {
    if (!g_ctx.enc) return;
    const int w = g_ctx.width, h = g_ctx.height;
    const int cw = w >> 1, ch = h >> 1;
    const uint8_t* src_y = g_ctx.staging_buf + y_off;
    const uint8_t* src_u = g_ctx.staging_buf + u_off;
    const uint8_t* src_v = g_ctx.staging_buf + v_off;
    for (int y = 0; y < h; ++y) {
        memcpy(g_ctx.y_plane + y * g_ctx.stride_y, src_y + y * y_stride, (size_t)w);
    }
    for (int y = 0; y < ch; ++y) {
        memcpy(g_ctx.u_plane + y * g_ctx.stride_uv, src_u + y * u_stride, (size_t)cw);
        memcpy(g_ctx.v_plane + y * g_ctx.stride_uv, src_v + y * v_stride, (size_t)cw);
    }
}

// De-interleave NV12 (Y + interleaved UV) from staging_buf into aligned I420 planes
EXPORT void enc_nv12_from_staging(int y_off, int y_stride, int uv_off, int uv_stride) {
    if (!g_ctx.enc) return;
    const int w = g_ctx.width, h = g_ctx.height;
    const int cw = w >> 1, ch = h >> 1;
    const uint8_t* src_y  = g_ctx.staging_buf + y_off;
    const uint8_t* src_uv = g_ctx.staging_buf + uv_off;
    for (int y = 0; y < h; ++y) {
        memcpy(g_ctx.y_plane + y * g_ctx.stride_y, src_y + y * y_stride, (size_t)w);
    }
    for (int y = 0; y < ch; ++y) {
        const uint8_t* row = src_uv + y * uv_stride;
        uint8_t* du = g_ctx.u_plane + y * g_ctx.stride_uv;
        uint8_t* dv = g_ctx.v_plane + y * g_ctx.stride_uv;
        for (int x = 0; x < cw; ++x) {
            du[x] = row[x * 2];
            dv[x] = row[x * 2 + 1];
        }
    }
}

// Fast BT.601 RGBA (or BGRA if is_bgra=1) -> I420 converter (2x2 block chroma averaging)
EXPORT void enc_rgba_from_staging(int is_bgra) {
    if (!g_ctx.enc) return;
    const int w = g_ctx.width, h = g_ctx.height;
    const int r_idx = is_bgra ? 2 : 0;
    const int b_idx = is_bgra ? 0 : 2;
    const uint8_t* src = g_ctx.staging_buf;
    const int src_stride = w * 4;

    for (int y = 0; y < h; y += 2) {
        const uint8_t* s0 = src + y * src_stride;
        const uint8_t* s1 = s0 + src_stride;
        uint8_t* dy0 = g_ctx.y_plane + y * g_ctx.stride_y;
        uint8_t* dy1 = dy0 + g_ctx.stride_y;
        uint8_t* du  = g_ctx.u_plane + (y >> 1) * g_ctx.stride_uv;
        uint8_t* dv  = g_ctx.v_plane + (y >> 1) * g_ctx.stride_uv;

        for (int x = 0; x < w; x += 2) {
            const int o0 = x * 4;
            const int o1 = o0 + 4;

            int r00 = s0[o0 + r_idx], g00 = s0[o0 + 1], b00 = s0[o0 + b_idx];
            int r01 = s0[o1 + r_idx], g01 = s0[o1 + 1], b01 = s0[o1 + b_idx];
            int r10 = s1[o0 + r_idx], g10 = s1[o0 + 1], b10 = s1[o0 + b_idx];
            int r11 = s1[o1 + r_idx], g11 = s1[o1 + 1], b11 = s1[o1 + b_idx];

            dy0[x]     = (uint8_t)(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
            dy0[x + 1] = (uint8_t)(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
            dy1[x]     = (uint8_t)(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
            dy1[x + 1] = (uint8_t)(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

            int r = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b = (b00 + b01 + b10 + b11 + 2) >> 2;

            du[x >> 1] = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            dv[x >> 1] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
    }
}

// Replicate bottom/right borders if width/height not multiple of 16 (e.g. 1920x1080)
static void pad_borders(void) {
    const int w = g_ctx.width, h = g_ctx.height;
    const int pad_h = g_ctx.pad_h;
    if (pad_h > h) {
        const uint8_t* last_y = g_ctx.y_plane + (h - 1) * g_ctx.stride_y;
        for (int y = h; y < pad_h; ++y) {
            memcpy(g_ctx.y_plane + y * g_ctx.stride_y, last_y, (size_t)g_ctx.stride_y);
        }
        const int ch = h >> 1, cpad_h = pad_h >> 1;
        const uint8_t* last_u = g_ctx.u_plane + (ch - 1) * g_ctx.stride_uv;
        const uint8_t* last_v = g_ctx.v_plane + (ch - 1) * g_ctx.stride_uv;
        for (int y = ch; y < cpad_h; ++y) {
            memcpy(g_ctx.u_plane + y * g_ctx.stride_uv, last_u, (size_t)g_ctx.stride_uv);
            memcpy(g_ctx.v_plane + y * g_ctx.stride_uv, last_v, (size_t)g_ctx.stride_uv);
        }
    }
    if (g_ctx.stride_y > w) {
        for (int y = 0; y < pad_h; ++y) {
            uint8_t* row = g_ctx.y_plane + y * g_ctx.stride_y;
            memset(row + w, row[w - 1], (size_t)(g_ctx.stride_y - w));
        }
    }
}

// Encode one frame -> strict single-slice Annex-B NALUs in enc_get_out_ptr()
EXPORT int enc_encode_frame(int force_key, int desired_frame_bytes, int speed_override) {
    if (!g_ctx.enc) return -1;

    pad_borders();

    H264E_io_yuv_t yuv;
    yuv.yuv[0]    = g_ctx.y_plane;
    yuv.yuv[1]    = g_ctx.u_plane;
    yuv.yuv[2]    = g_ctx.v_plane;
    yuv.stride[0] = g_ctx.stride_y;
    yuv.stride[1] = g_ctx.stride_uv;
    yuv.stride[2] = g_ctx.stride_uv;

    int is_key = (force_key || (g_ctx.frame_idx == 0) || (g_ctx.gop > 0 && (g_ctx.frame_idx % (uint32_t)g_ctx.gop) == 0)) ? 1 : 0;

    H264E_run_param_t rp;
    memset(&rp, 0, sizeof(rp));
    rp.encode_speed        = (speed_override >= 0 && speed_override <= 10) ? speed_override : g_ctx.speed;
    rp.frame_type          = is_key ? H264E_FRAME_TYPE_KEY : H264E_FRAME_TYPE_P;
    rp.desired_frame_bytes = (desired_frame_bytes > 512) ? desired_frame_bytes : 4096;
    rp.qp_min              = 18;
    rp.qp_max              = 46;
    rp.desired_nalu_bytes  = 0; // CRITICAL: 0 => STRICT SINGLE SLICE PER FRAME!

    unsigned char* out_ptr = NULL;
    int out_len = 0;
    int rc = H264E_encode(g_ctx.enc, g_ctx.scratch, &rp, &yuv, &out_ptr, &out_len);
    if (rc != H264E_STATUS_SUCCESS) {
        g_ctx.last_out_ptr = NULL;
        g_ctx.last_out_len = 0;
        g_ctx.last_is_key  = 0;
        return -(300 + rc);
    }

    g_ctx.last_out_ptr = out_ptr;
    g_ctx.last_out_len = out_len;
    g_ctx.last_is_key  = is_key;
    g_ctx.frame_idx++;
    return out_len;
}
