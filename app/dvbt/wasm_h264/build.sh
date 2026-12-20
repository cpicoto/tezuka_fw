#!/usr/bin/env bash
# Build web/h264_1slice.js + web/h264_1slice.wasm (WASM SIMD128 single-slice H.264 encoder)
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# ROOT is app/dvbt: this script lives in app/dvbt/wasm_h264, the output goes to app/dvbt/web.
ROOT="$(cd "${DIR}/.." && pwd)"
OUT_JS="${ROOT}/web/h264_1slice.js"

EMCC_FLAGS=(
  -O3
  -msimd128
  -msse2
  -DNDEBUG
  -sMODULARIZE=1
  -sEXPORT_NAME=H264_1Slice
  -sENVIRONMENT=worker,node
  -sALLOW_MEMORY_GROWTH=1
  -sINITIAL_MEMORY=33554432
  -sMAXIMUM_MEMORY=134217728
  -sFILESYSTEM=0
  -sASSERTIONS=0
  -sEXPORTED_FUNCTIONS='["_enc_create","_enc_destroy","_enc_set_vbv","_enc_get_y_ptr","_enc_get_u_ptr","_enc_get_v_ptr","_enc_get_stride_y","_enc_get_stride_uv","_enc_get_staging_ptr","_enc_get_out_ptr","_enc_get_out_len","_enc_get_is_key","_enc_copy_i420_from_staging","_enc_nv12_from_staging","_enc_rgba_from_staging","_enc_encode_frame"]'
  -sEXPORTED_RUNTIME_METHODS='["HEAPU8"]'
)

if command -v emcc >/dev/null 2>&1; then
  emcc "${DIR}/h264_1slice.c" "${EMCC_FLAGS[@]}" -o "${OUT_JS}"
else
  podman run --rm -v "${ROOT}:/src:Z" -w /src docker.io/emscripten/emsdk:latest \
    emcc wasm_h264/h264_1slice.c "${EMCC_FLAGS[@]}" -o web/h264_1slice.js
fi

ls -lh "${ROOT}/web/h264_1slice.js" "${ROOT}/web/h264_1slice.wasm"
