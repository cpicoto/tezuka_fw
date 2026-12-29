// ============================================================================
// DVB-T2 transmit chain: transport stream bytes to the cells of a T2 frame
// ============================================================================
// C interface of dvbt2_tx.cpp, for dvbt_tx_daemon.c. One call per T2 frame:
//
//   TS bytes -> BB frames (normal mode: BBHEADER, CRC-8 in place of the sync
//   bytes) -> BB scrambler -> BCH -> LDPC -> bit interleaver -> mapper
//   (-> rotation) -> cell / time interleaver            [T2 library, app/zynqrx]
//   -> L1 signalling, T2 frame, frequency interleaver   [dvbt2_frame.h]
//
// The result is the frame's cells in transmission order. dvbt2_symbol_carriers()
// of dvbt2_frame.h then gives the carriers of each OFDM symbol with the pilots,
// and dvbt2_frame_t.p1 the P1 symbol.
//
// Checked against GNU Radio gr-dtv by fpga/dvbt/sim/grdtv/t2_tx_check.cpp.
// ============================================================================

#ifndef DVBT2_TX_H
#define DVBT2_TX_H

#include "dvbt2_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dvbt2_tx dvbt2_tx_t;

// Returns NULL when the mode is not supported or the FEC blocks do not fit in the frame;
// *err then holds the code of dvbt2_frame_init() (or -4 for out of memory). err may be NULL.
dvbt2_tx_t* dvbt2_tx_open(const dvbt2_cfg_t* cfg, int* err);
void dvbt2_tx_close(dvbt2_tx_t* tx);

// The largest number of 16200-bit FEC blocks that fit in a T2 frame of this configuration
// (cfg->fec_blocks is ignored). 0 when the mode is not supported.
int dvbt2_tx_max_fec_blocks(const dvbt2_cfg_t* cfg);

// Transport stream bytes one T2 frame carries: fec_blocks * (Kbch - 80) / 8
// 1 when the byte-wise BCH and word-wise LDPC encoders are in use (they passed their check
// against the library at open), 0 when the library's bit-wise encoders are. dvbt2_tx_set_fast
// with 0 turns the fast ones off, for comparison; they cannot be turned back on.
int dvbt2_tx_fast(const dvbt2_tx_t* tx);
void dvbt2_tx_set_fast(dvbt2_tx_t* tx, int on);
int dvbt2_tx_frame_bytes(const dvbt2_tx_t* tx);

// 2: share the work of a frame with a helper thread, which lives until dvbt2_tx_close (default 1: no thread)
void dvbt2_tx_set_threads(dvbt2_tx_t* tx, int threads);
// fn(ctx, item, thread) for the items 0..n-1, on both threads when there are two
typedef void (*dvbt2_tx_item_fn)(void* ctx, int item, int thread);
void dvbt2_tx_parallel(dvbt2_tx_t* tx, int n, dvbt2_tx_item_fn fn, void* ctx);

// Sizes, carrier maps and the P1 symbol of this configuration
const dvbt2_frame_t* dvbt2_tx_layout(const dvbt2_tx_t* tx);

// Build the next T2 frame. `ts` holds dvbt2_tx_frame_bytes() bytes of a continuous stream of
// 188-byte packets; the stream must start on a packet boundary at the first call and continue
// without a gap from call to call (packets cross frame boundaries). `cells` receives
// layout->frame_cells cells, frequency interleaved, ready for dvbt2_symbol_carriers().
void dvbt2_tx_frame(dvbt2_tx_t* tx, const uint8_t* ts, dvbt2_cf* cells);

// The same frame as the symbol records of dvbt2_symword.h (layout->symbols records of
// DVBT2_SYMWORD_SYM_WORDS words, what dvbt2_symbol_carriers() and dvbt2_symword_pack_symbol()
// make of the cells), without the cells in between: about a third of the processor time.
// dvbt2_tx_words_open() prepares it and fills `words` with everything that is the same in every
// frame; dvbt2_tx_frame_words() then needs that same buffer, unchanged, at every call. Returns 0
// when this configuration has to go through dvbt2_tx_frame() (rotated constellations, more than
// 8 frames per superframe, or encoders that failed their check). One stream uses one of the two.
int dvbt2_tx_words_open(dvbt2_tx_t* tx, uint32_t* words);
void dvbt2_tx_frame_words(dvbt2_tx_t* tx, const uint8_t* ts, uint32_t* words);

#ifdef __cplusplus
}
#endif

#endif // DVBT2_TX_H
