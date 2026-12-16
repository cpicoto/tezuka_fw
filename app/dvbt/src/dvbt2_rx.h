// ============================================================================
// DVB-T2 receive back end in software: equalized cells to transport stream
// ============================================================================
// C interface of dvbt2_rx.cpp, the counterpart of dvbt2_tx.h. The front end
// (P1 detection, synchronisation, FFT, pilots, equalizer) is not here: it
// delivers, per T2 frame, the equalized data cells in transmission order.
//
//   dvbt2_rx_l1()     L1-pre and L1-post out of the 8 P2 symbols: the whole
//                     configuration of the signal, with no prior knowledge
//                     other than 2K SISO (which P1 says)
//   dvbt2_rx_frame()  frequency de-interleaver, frame de-mapper, cell / time
//                     de-interleaver, soft de-mapper, LDPC, BCH, BB
//                     de-scrambler, BB frames back to 188-byte packets
//
// The coding is the T2 library of app/zynqrx. One PLP, 16200-bit frames,
// normal mode, as dvbt2_tx.h.
// ============================================================================

#ifndef DVBT2_RX_H
#define DVBT2_RX_H

#include "dvbt2_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int frame_idx;          // FRAME_IDX of this T2 frame
    int num_plp;
    int plp_num_blocks;     // FEC blocks of the PLP in this frame
    int plp_num_blocks_max;
    int plp_fec_type;       // 0 = 16200-bit frames
    int plp_mode;           // 0 not signalled (version 1.1.1), 1 normal, 2 high efficiency
    int s1, s2;
    int pre_iterations, post_iterations; // LDPC iterations used
    int pre_bch, post_bch;  // bits corrected by BCH, -1 = not correctable
} dvbt2_l1_info_t;

// Decode the L1 signalling. `p2` holds the data cells of the 8 P2 symbols (8 x 1118, equalized
// to unit mean power, in carrier order, i.e. still frequency interleaved); `n0` is the noise
// variance per real dimension of those cells. Returns 0 and fills *cfg (ready for
// dvbt2_rx_open) and *info, or: 1 L1-pre did not pass its CRC, 2 L1-post did not pass its CRC,
// 3 the signalling is valid but describes a mode this back end does not handle (*cfg and *info
// are still filled as far as they apply).
int dvbt2_rx_l1(const dvbt2_cf* p2, float n0, dvbt2_cfg_t* cfg, dvbt2_l1_info_t* info);

typedef struct dvbt2_rx dvbt2_rx_t;

typedef struct {
    int blocks;         // FEC blocks in the frame
    int bad_blocks;     // not decoded (LDPC and BCH both failed)
    int ldpc_iterations;// sum over the blocks
    int bch_corrected;  // bits
    int bad_headers;    // BBHEADER CRC-8 failures among the decoded blocks
    int packets;        // TS packets completed in this frame
    int crc_errors;     // of those, packets whose CRC-8 did not match
} dvbt2_rx_stats_t;

dvbt2_rx_t* dvbt2_rx_open(const dvbt2_cfg_t* cfg, int* err); // errors as dvbt2_tx_open
void dvbt2_rx_close(dvbt2_rx_t* rx);
// Threads that share the FEC blocks of a frame (demapper, LDPC, BCH), 1 or 2, the caller's
// included. Default 1. The output does not depend on it.
void dvbt2_rx_set_threads(dvbt2_rx_t* rx, int threads);
// How many complete frames wait behind the one being decoded. A block that cannot be repaired costs as
// much time as hundreds of good ones, so one burst of interference could hold up the decoder for more
// than a second and cost the good frames after it. With frames waiting it gives up on a block sooner.
// May be called while a frame is being decoded.
void dvbt2_rx_set_waiting(dvbt2_rx_t* rx, int frames);
int dvbt2_rx_frame_bytes(const dvbt2_rx_t* rx);
const dvbt2_frame_t* dvbt2_rx_layout(const dvbt2_rx_t* rx);

// One T2 frame: `cells` are layout->frame_cells equalized cells in transmission order, `n0`
// their noise variance per real dimension. `ts` receives dvbt2_rx_frame_bytes() bytes of the
// transport stream (sync bytes restored); the stream continues from call to call and does not
// start on a packet boundary in general. Returns the number of FEC blocks not decoded.
int dvbt2_rx_frame(dvbt2_rx_t* rx, const dvbt2_cf* cells, float n0, uint8_t* ts, dvbt2_rx_stats_t* stats);

// ---- The same in two steps, which is what dvbt2_rx_frame does inside: the cells go to their
// places in the FEC blocks as they arrive, symbol by symbol, and the frame is then decoded from
// there. Cells are integers here, re in bits 15:0 and im in bits 31:16, DVBT2_RX_ONE = 1.0. ----
#define DVBT2_RX_ONE 4096
static inline uint32_t dvbt2_rx_cell(dvbt2_cf c) {
    float re = c.re * (float)DVBT2_RX_ONE, im = c.im * (float)DVBT2_RX_ONE;
    re = re > 32767.0f ? 32767.0f : re; re = re > -32767.0f ? re : -32767.0f;
    im = im > 32767.0f ? 32767.0f : im; im = im > -32767.0f ? im : -32767.0f;
    return ((uint32_t)(int)(re + 32768.5f) - 32768u) % 65536u | ((uint32_t)(int)(im + 32768.5f) - 32768u) << 16;
}
// Size of the buffer for one frame, in words
int dvbt2_rx_plp_cells(const dvbt2_rx_t* rx);
// The n data cells of symbol `sym`, the first of which is cell `first` of the frame (the sum of
// dvbt2_symbol_size() over the symbols before). Cell i is cells[pick[i]], or cells[i] when pick
// is NULL. May be called while another frame is being decoded.
void dvbt2_rx_put(const dvbt2_rx_t* rx, int sym, int first, int n, const uint16_t* pick, const uint32_t* cells, uint32_t* plp);
// Decodes the frame in `plp`; all its symbols must have been put there. Otherwise as dvbt2_rx_frame.
int dvbt2_rx_decode(dvbt2_rx_t* rx, const uint32_t* plp, float n0, uint8_t* ts, dvbt2_rx_stats_t* stats);

// ---- The end of the chain alone, for FEC blocks decoded elsewhere (the hardware back end of
// fpga/dvbt/docs/t2_rx_back_end.md: everything up to and including LDPC is in the FPGA) ----
//
// A handle for dvbt2_rx_block only: as dvbt2_rx_open, without the buffers for the cells of a
// frame (dvbt2_rx_frame on it decodes nothing). dvbt2_rx_layout works on it.
dvbt2_rx_t* dvbt2_rx_open_blocks(const dvbt2_cfg_t* cfg, int* err);
int dvbt2_rx_block_bits(const dvbt2_rx_t* rx);  // kLdpc: bits of one FEC block after LDPC
int dvbt2_rx_block_bytes(const dvbt2_rx_t* rx); // transport stream bytes one FEC block gives

// One FEC block after LDPC: the kLdpc hard bits (the BCH codeword) packed as in the FEC block
// record of the FPGA, words[0 .. ceil(kLdpc / 32)): bytes in the order of the bits, first bit
// in bit 7 of a byte, first byte in bits 7:0 of a word. BCH, BB de-scrambler, BBHEADER, CRC-8,
// sync bytes: the same code as the end of dvbt2_rx_frame, and the same continuing stream
// (blocks must be given in order). `ts` receives dvbt2_rx_block_bytes() bytes. The figures of
// this block are added to *stats (the caller clears it; ldpc_iterations is not touched).
// Returns 0, or 1 when BCH could not correct the block (its bytes are given out all the same,
// as dvbt2_rx_frame does). Works on a handle of either open function.
int dvbt2_rx_block(dvbt2_rx_t* rx, const uint32_t* words, uint8_t* ts, dvbt2_rx_stats_t* stats);

#ifdef __cplusplus
}
#endif

#endif // DVBT2_RX_H
