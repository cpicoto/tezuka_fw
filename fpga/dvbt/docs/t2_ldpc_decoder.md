# DVB-T2 LDPC decoder (16k frames): design and synthesis gate

`rtl/dvbt2_ldpc_dec.v` decodes the 16 200-bit LDPC frames of DVB-T2 (EN 302 755, code rates
1/2, 3/5, 2/3, 3/4, 4/5, 5/6, selected per frame). This note is the go / no-go gate of phase T3
(`doc/dvbt2/implementation_plan.md`): the decoder alone, verified in simulation, synthesized,
placed and routed out of context for a Zynq-7020, with its size and speed.

Status: simulation, and out-of-context implementation of the decoder alone. It is not wired into
any design, no bitstream contains it, it has not run on a board.

## Result

**Go.** The decoder alone decodes 6 MHz DVB-T2 at 256-QAM in real time on a Zynq-7020, with 20
or more iterations for every frame, on a clock of 100 MHz. It does not fit comfortably next to
the complete DVB-T design: it belongs in the separate `dvbt2` bitstream of the plan.

| | Figure | From |
|---|---|---|
| Size, routed, xc7z020clg400-1 | 6 201 LUT (11.7 %), 5 635 FF (5.3 %), 27.5 block RAM tiles (26 RAMB36 + 3 RAMB18, 19.6 %), 0 DSP, 2 238 slices | Vivado 2023.2 `report_utilization` after `route_design` |
| Timing, routed, clock constraint 8.5 ns | met, WNS +0.454 ns, WHS +0.028 ns: 124 MHz (1 / 8.046 ns) | Vivado `report_timing_summary` |
| Clocks per frame, 20 iterations | 26 289 (rate 4/5) to 33 429 (rate 1/2), copy in and bytes out included | RTL simulation |
| Coded bits per second, 20 iterations, 100 MHz | 48.5 Mbit/s (rate 1/2) to 61.6 Mbit/s (rate 4/5) | the line above |
| Needed | 42.8 Mbit/s coded at most (256-QAM, 2K, GI 1/32, 48/7 MS/s, PP7) | section "What 6 MHz needs" |
| Smallest clock for 20 iterations at that rate | 88.2 MHz | 33 429 clocks in 378.9 us |
| Loss against the software float decoder at a frame error rate of 1e-2, 20 iterations | 0.15 dB at most (rate 3/5); 0.37 dB with 15, 0.04 dB with 30 | model simulation, BPSK, white noise |

The speed grade matters: the two boards carry -2 parts (`doc/dvbt2/dvbt2_port_plan.md` 1.1), the
figures above are for the slower -1 part named in the task, so on the boards there is more
margin than shown. Out-of-context timing has no neighbours: inside a design at 80 % LUT use the
same logic routes worse. 100 MHz against 124 MHz measured leaves 2 ns of the 10 ns for that.

## What 6 MHz needs

2K, guard interval 1/32, sample rate 48/7 MS/s: a symbol is 2048 + 64 samples = 308.0 us.
Data cells per data symbol (EN 302 755 table 47, `app/dvbt/src/dvbt2_frame.h`): 1 602 with pilot
pattern PP4, 1 646 with PP7. At 256-QAM a cell is 8 coded bits, a 16 200-bit frame is 2 025 cells.

| | PP4 | PP7 |
|---|---|---|
| While data symbols arrive | 1 602 x 8 / 308 us = 41.6 Mbit/s | 1 646 x 8 / 308 us = 42.8 Mbit/s |
| Over a T2 frame of P1 + 8 P2 + 200 data symbols (64.36 ms; a P2 symbol carries 1 118 cells), L1 with BPSK taken off, whole FEC blocks | 160 FEC blocks: 40.3 Mbit/s | 165 FEC blocks: 41.5 Mbit/s |
| Time for one FEC frame at the first rate | 389.4 us | 378.9 us |

The port plan's 40.6 Mbit/s is the PP4 average with its own estimate for L1. The decoder is
sized here for the worst line, 42.8 Mbit/s: one 16 200-bit frame every 378.9 us, which is 37 895
clocks at 100 MHz. 64-QAM needs three quarters of that, 16-QAM half.

## Architecture

### The code as the decoder sees it

A frame is 45 groups of 360 bits: `K/360` information groups, then `q` parity groups (parity
bit `r + q*m` is bit `m` of group `K/360 + r`). Check `r + q*m` ("layer `r`, lane `m`") reads,
for every (group, shift) the code table gives layer `r`, bit `(m - shift) mod 360` of that
group, its own parity bit and the parity bit before it. So all 360 checks of a layer do the
same thing, each one position further: the decoder handles P = 40 of them at once.

With lane `m = v + 9*u` (`v` = 0..8, `u` = 0..39) a memory word holds the 40 values `u` of one
(group, `v`), and "sub-layer" (`r`, `v`) is 40 checks whose every connection is exactly one
memory word, rotated by some lanes. 45 x 9 = 405 words hold a frame. One check, the first, has
no parity bit before it: lane 0 of that one connection is masked.

### Layered min-sum with two streams

Normalised min-sum (factor 13/16, as the 8-bit software decoder), layer by layer. Per connection
of a sub-layer, one word of 40 values goes through two streams, one connection per clock each:

- **Stream A** reads the word of stored sums, rotates it to the check lanes, subtracts the
  message this check sent last iteration, and searches the minimum, the second minimum, the
  index of the minimum and the sign product over the sub-layer. At the end of the sub-layer
  that is the check's new record (two magnitudes, an index and a sign bit per lane, plus one
  sign bit per connection).
- **Stream B** runs the same connections `Lc + 5` clocks later (`Lc` = connections per
  sub-layer): it forms new message minus old message, rotates that back to the bit lanes, reads
  the stored sum again, adds, saturates and writes.

Stream B adds a *difference* to whatever the memory holds at that moment. Two things follow.
A bit that appears twice in one sub-layer gets both updates. And stream A may read a word that
stream B has not rewritten yet (the two streams overlap, sub-layers follow each other without a
gap): that only delays the update by a layer, nothing is lost. No stalls, no conflict logic. The
price is a second read of the stored sums, hence a second copy of that memory (block RAM, which
is the resource the device has left), and a second rotator.

Two rules remain, kept by the order of the connections inside a layer, which the table generator
chooses and checks: the same word never comes twice within 3 connections (stream B reads,
adds and writes over 3 clocks), and never exactly `Lc + 8` connections apart (that would be a
read and a write of one word on the same clock edge; with the rule the behaviour of the RAM in
that case does not matter). All sub-layers of a rate are padded to the same `Lc` with idle
entries, so that stream B is stream A delayed by a constant: 0 to 23 % of the entries are idle
(rate 1/2 the most).

Pipeline (one clock per stage):

| Stream A | | Stream B | |
|---|---|---|---|
| S0 | ROM word; word address and rotation of this sub-layer | T0 | the same |
| S1 | address to the sums (copy a), the signs, the record | T1 | new message minus old message |
| S2 | word out, rotated | T2 | rotated back; address to the sums (copy b) |
| S3 | minus the old message; parity of the stored signs | T3 | added, saturated; decision changes |
| S4 | sign and clamped magnitude | T4 | written to both copies |
| S5 | minimum, second minimum, index, sign product | | |
| S6 | record (minima times 13/16) to the record memory and to stream B | | |

### Schedule ROM

One word per connection of a *layer* (925 words of 21 bits for the six rates): first word of
the group, the first sub-layer `sv`, the rotation, "idle" and "mask lane 0 in sub-layer 0".
Sub-layer `v` reads word `(v - sv) mod 9` of the group, rotated one lane less when that wraps;
one clock works that out. The nine sub-layers of a layer read the same ROM words in the same
order. `sim/gen_t2_ldpc_tables.cpp` writes the ROM (`rtl/dvbt2_ldpc_rom.mem`) and the sizes and
per-rate constants (`rtl/dvbt2_ldpc_tab.vh`) from the software library's code tables
(`dect2::ldpcFor`, `app/zynqrx`); the schedule itself is built in `sim/t2_ldpc_model.h`, the
code the model runs on.

### End of decoding

After every iteration: if every check, on the signs of the sums stream A read, had even parity
and stream B changed no decision in that iteration, the word is a codeword and decoding stops
(no sign changed during the iteration, so the parities are those of the final decisions). So a
frame needs one iteration more than it takes to converge; a clean frame takes one. Otherwise
it stops at `cfg_max_iter`. Every frame the model reports as decoded is checked in the bench
against the software library's parity-check matrix.

### Number formats

| Value | Bits | Notes |
|---|---|---|
| Input LLR | 6, signed | positive = bit 0; the bench scales a frame to a mean magnitude of 12 |
| Stored sum | 8, saturating at +-127 | |
| sum - old message, for the minimum search | sign + 6, clamped to 63 | |
| Message | sign + 6 (0..51 after the 13/16) | the 13/16 is a 64-entry table |
| New - old message | 8, signed | |

Five-bit messages (clamp 31) lose 0.4 dB or more at rate 1/2: chains of weak parity bits get
stuck when the messages cannot outgrow the channel values (measured with the model, mean
|LLR| 12: 39 of 600 frames stuck at Es/N0 -1.4 dB, none with 6 bits). Six bits cost about 10 %
of the logic.

### Memories

| Memory | Size | Block RAM (Vivado) |
|---|---|---|
| Input buffer, one frame, one byte enable per LLR | 405 x 320 bits | 5 RAMB36 |
| Stored sums, two copies | 2 x 405 x 320 bits | 2 x (4 RAMB36 + 1 RAMB18) |
| Check records | up to 225 sub-layers x 720 bits | 10 RAMB36 |
| Signs per connection | up to 1 575 x 40 bits | 2 RAMB36 + 1 RAMB18 |
| Schedule ROM, two read ports | 925 x 21 bits | 1 RAMB36 |
| Old message from stream A to stream B | 32 x 320 bits | distributed RAM, 214 LUT |

The record memory is half empty (block RAM is at least 512 deep at this width); it is the place
to save 4 to 5 tiles if they are needed. Vivado inferred every memory from plain Verilog,
`READ_FIRST` on the read/write memories.

## Interfaces

One clock, synchronous active-low reset. Parameter `ROM_FILE` (default `dvbt2_ldpc_rom.mem`).

| Port | Dir | |
|---|---|---|
| `cfg_rate[2:0]` | in | PLP_COD 0..5 = 1/2, 3/5, 2/3, 3/4, 4/5, 5/6; read with the first LLR of a frame |
| `cfg_max_iter[5:0]` | in | iteration limit 1..63; read when a frame starts decoding |
| `in_valid`, `in_ready`, `in_llr[5:0]` | in / out / in | the 16 200 LLRs of a frame in codeword order (bit 0 first), signed, positive = bit 0 |
| `st_valid`, `st_iters[5:0]`, `st_ok` | out | one clock per frame, before its data: iterations run, parity checks passed |
| `out_valid`, `out_ready`, `out_data[7:0]`, `out_last` | out / in / out / out | the K information bits as K/8 bytes, first bit in bit 7; `out_last` with the last byte |
| `busy` | out | a frame is being decoded or sent |

One frame is buffered: the next frame can be written (at up to one LLR per clock) while the
previous one is decoded, and `in_ready` drops only while a complete frame waits. A frame costs
410 clocks to copy in, the iterations (`entries + Lc + 13` clocks each, 1 196 to 1 595), and
about `(K/360) x 56` clocks to send (1 119 to 2 071, with `out_ready` held high) during which
the next frame cannot start.

A deinterleaver that writes LLRs in its own order (port plan, block 14) needs random-access
writes instead of the stream: the input buffer is already a RAM with one write enable per LLR,
the change is to bring its address out (`in_addr` and lane are computed from a counter today).

The decoder needs its own clock: 100 MHz, or anything from 88 MHz up. The existing hardware FEC
clock (50 MHz, an MMCM output in `dvbt_rx_axi.v`) is too slow: at 50 MHz the decoder does 10 to
13 iterations at the 256-QAM rate and 14 to 19 at the 64-QAM rate; 20 iterations hold up to
24 Mbit/s coded, which is 16-QAM. The crossings are the LLR stream in and the byte stream out, both with
handshakes, so two `dvbt_async_fifo` do it.

## Verification

`sim/run_t2_ldpc.sh` (WSL: g++ 13, Verilator 5.020), all passing:

1. The files in `rtl/` are what the generator writes today.
2. Verilator lint `-Wall` of the decoder: clean.
3. `tb_t2_ldpc rtl`: the RTL against the integer model `sim/t2_ldpc_model.h`, bit for bit:
   decoded bytes, `out_last`, iteration count and parity flag of every frame. Random codewords
   from the software encoder, BPSK, white noise, 6-bit LLRs; per rate: clean frames (one
   iteration), frames around the decoding threshold with limits 20 and 30, frames that cannot
   decode (they run to the limit), limit 1, inputs with the extreme values -32 and +31, pauses
   on the input and on the output; the rate changes with every frame and frames are fed back to
   back. Default 48 frames (8 per rate): 27 decoded and 21 not, 1.06 million clocks, identical;
   with `RTL_FRAMES=12`, 72 frames, 50 decoded and 22 not, 1.54 million clocks, identical.
4. `tb_t2_ldpc model 20`: the schedule builder and the model for 20 lanes decode (the RTL is
   generated for 40 only).
5. `tb_t2_ldpc fer`: frame error rate, below.

### Frame error rate

The integer model (bit-exact with the RTL) against the software floating-point decoder
`LdpcCode::decodeFast` with 50 iterations, on the same frames: BPSK, white noise, LLR = 2y /
sigma^2 for the float decoder; for the model the same scaled to a mean magnitude of 12 per
frame, rounded, clipped to +-31. A frame counts as wrong when the decoder does not report it
decoded or an information bit is wrong. Es/N0 in 0.1 dB steps; the loss is the distance of the
two curves at a frame error rate of 1e-2 (linear interpolation of log FER).

Float decoder with its stall test off (`DECT2_LDPC_STALL=0`), so that it runs all 50 iterations.
Loss in dB at a frame error rate of 1e-2, 40 lanes; negative = the model is better:

| Iteration limit | Frames per point | 1/2 | 3/5 | 2/3 | 3/4 | 4/5 | 5/6 | Largest |
|---|---|---|---|---|---|---|---|---|
| 15 | 1 000 | -0.26 | 0.37 | 0.26 | 0.13 | 0.16 | 0.16 | 0.37 |
| 20 | 2 000 | -0.45 | 0.15 | 0.11 | 0.08 | 0.04 | 0.06 | **0.15** |
| 25 | 1 000 | -0.73 | 0.11 | 0.06 | 0.01 | 0.03 | 0.06 | 0.11 |
| 30 | 1 000 | -0.79 | 0.03 | 0.02 | 0.00 | 0.02 | 0.04 | 0.04 |

Es/N0 (BPSK) at a frame error rate of 1e-2 with 20 iterations, model / float: 1/2 -1.75 / -1.30,
3/5 -0.59 / -0.74, 2/3 0.27 / 0.15, 3/4 1.14 / 1.06, 4/5 1.69 / 1.66, 5/6 2.25 / 2.19 dB. Average
iterations at that point with a limit of 20: 9.4 to 13.2. With 1 000 to 2 000 frames per point
the crossing at 1e-2 rests on 10 to 20 frame errors: the figures are good to about +-0.05 dB.
The check in `run_t2_ldpc.sh` (300 frames per point, 20 iterations, fails at 0.3 dB) gave 0.16 dB.

The model is *better* than the float decoder at rate 1/2: `decodeFast` is itself a normalised
min-sum (factor 0.78), not a sum-product decoder, and its factor suits the higher rates.
"Loss" here is against that software decoder, as the task asked, not against the code's limit.

Not covered: 16/64/256-QAM LLRs (their distribution differs from BPSK; the demapper's scale
will have to bring the mean magnitude near 12, the same quantity `decodeFast8` normalises in
software), error floors below 1e-3 (too few frames), the L1 codes.

## Size and speed (Vivado 2023.2, out of context)

`sim/t2_ldpc_ooc.tcl <output directory> [period] [synth|route]`: non-project,
`synth_design -mode out_of_context -part xc7z020clg400-1`, `opt_design`, `place_design`,
`phys_opt_design`, `route_design`, default strategies, one clock constraint, no I/O constraints
(out of context the ports are not timed). It copies the sources to the output directory and
refuses an output directory inside the repository.

Final run, constraint 8.5 ns, from `route_util.rpt`:

```
| Slice LUTs                 | 6201 |     0 |          0 |     53200 | 11.66 |
|   LUT as Logic             | 5971 |     0 |          0 |     53200 | 11.22 |
|   LUT as Memory            |  230 |     0 |          0 |     17400 |  1.32 |
| Slice Registers            | 5635 |     0 |          0 |    106400 |  5.30 |
| Slice                      | 2238 |     0 |          0 |     13300 | 16.83 |
| Block RAM Tile    | 27.5 |     0 |          0 |       140 | 19.64 |
|   RAMB36/FIFO*    |   26 |     0 |          0 |       140 | 18.57 |
| DSPs      |    0 |     0 |          0 |       220 |  0.00 |
```

from `route_timing.rpt`:

```
    WNS(ns)      TNS(ns)  TNS Failing Endpoints  TNS Total Endpoints      WHS(ns)      THS(ns)
      0.454        0.000                      0                15258        0.028        0.000
All user specified timing constraints are met.
Slack (MET) :             0.454ns  (required time - arrival time)
  Source:                 qb_nop_reg/C
  Destination:            d2_reg[96]/R
  Requirement:            8.500ns  (clk rise@8.500ns - clk rise@0.000ns)
  Data Path Delay:        7.533ns  (logic 0.518ns (6.877%)  route 7.015ns (93.123%))
```

The worst path is one control bit fanning out to the 320 registers of a stage (routing, no
logic), so there is some speed left in duplicating a register; it was not pursued.

Earlier runs of the same architecture, for the trend:

| Run | Constraint | Result | LUT | BRAM tiles |
|---|---|---|---|---|
| First version (schedule ROM per sub-layer, adders for the 13/16 and the sign changes) | 10 ns | met, WNS +0.923 ns | 6 955 | 35 |
| Sign-magnitude adders, 13/16 as a table, reset instead of multiplexers in the minimum search | 9 ns | met, WNS +0.752 ns | 6 201 | 35 |
| Schedule ROM per layer, registered decision-change flag (final) | 8.5 ns | met, WNS +0.454 ns | 6 201 | 27.5 |

### Throughput

Clocks per frame from the RTL simulation (`tb_t2_ldpc rtl` prints them): copy in 410, then
per iteration and to send:

| Rate | Clocks per iteration | To send | Frame, 20 iterations | Coded Mbit/s at 100 MHz, 20 iterations | Iterations that fit 378.9 us at 100 MHz | at 117.6 MHz (8.5 ns) |
|---|---|---|---|---|---|---|
| 1/2 | 1 595 | 1 119 | 33 429 | 48.5 | 22 | 26 |
| 3/5 | 1 480 | 1 511 | 31 521 | 51.4 | 24 | 28 |
| 2/3 | 1 373 | 1 679 | 29 549 | 54.8 | 26 | 30 |
| 3/4 | 1 430 | 1 847 | 30 857 | 52.5 | 24 | 29 |
| 4/5 | 1 196 | 1 959 | 26 289 | 61.6 | 29 | 35 |
| 5/6 | 1 400 | 2 071 | 30 481 | 53.1 | 25 | 30 |

These are worst cases: every frame running to the limit. Near the threshold (frame error rate
1e-2) the average is 9 to 13 iterations, with a good signal 2 to 4, and a frame that stops
early frees the decoder at once. The one-frame input buffer lets a slow frame borrow time from
the next one only if something upstream can hold LLRs back, so the limit is set from the
worst case: `cfg_max_iter` = 22 at 100 MHz covers every rate at 256-QAM.

## Does it fit

Free in the current bitstreams next to the complete DVB-T design (port plan 1.1): PlutoSky R2
about 12 300 LUT and 49.5 block RAM tiles, LibreSDR about 9 100 LUT and 49.5 tiles.

- Block RAM: 27.5 of 49.5 free tiles. The rest of a hardware T2 back end (deinterleavers, port
  plan block 14: 6 tiles estimated) still fits.
- LUT: 6 201 would take the LibreSDR from 82.9 % to about 94.5 % and the PlutoSky R2 from 76.9 %
  to about 88.6 %, before the demapper and the deinterleavers (1 400 to 2 000 LUT estimated in
  the port plan). The port plan treats 88 % as the ceiling for a build that still closes timing.
  So: not next to the DVB-T receive FEC. In the `dvbt2` bitstream that drops the DVB-T hardware
  receive FEC (Viterbi, Reed-Solomon, deinterleavers) it fits; how much that frees is not
  written down anywhere in the tree (port plan 1.1: the per-block breakdown is a phase 0 task),
  so the margin there is an estimate until that bitstream is built.
- DSP: none.

If LUT has to come down, in order of effort (all estimates, none built):

1. Fewer lanes. The lane logic is nearly all of it, so 30 lanes is about 4 700 LUT and does
   17 to 22 iterations at 100 MHz for 256-QAM (see the 15 and 20 iteration lines of the frame
   error rate table for what that costs), or 21 to 27 at the 124 MHz measured here. 20 lanes, about 3 300 LUT,
   covers 16-QAM with 20 iterations and 64-QAM with 15. The generator and the RTL take the lane
   count as a parameter of the generator (`gen_t2_ldpc_tables <dir> <P>`, P dividing 360);
   only 40 was simulated in RTL and synthesized, and the block RAM shapes were chosen for 40.
2. One rotator instead of two (about 900 LUT less, and 4.5 tiles): stream B would add the new
   message to a stored `sum - old message` instead of reading the sum again. That brings back
   the conflicts the two-stream scheme avoids, so it needs stalls or a conflict-free order.

## Limits

- 16k frames, the six T2-Base rates. No 64k frames, no T2-Lite rates 1/3 and 2/5, not the L1
  codes (software, as planned).
- The stream input wants the LLRs in codeword order; the bit deinterleaver is not part of it.
- No BCH: the information bits go out as they are (BCH stays in software in the plan). `st_ok`
  says the LDPC checks passed, which is what the software uses to skip BCH work.
- A reset in the middle of a frame is not handled specially: reset the upstream too.
- Not implemented in any design: no clock crossing, no register interface, no timing next to
  the rest of the receiver, never on hardware.

## Files

| File | |
|---|---|
| `rtl/dvbt2_ldpc_dec.v` | the decoder |
| `rtl/dvbt2_ldpc_ram.v`, `rtl/dvbt2_ldpc_ram_be.v`, `rtl/dvbt2_ldpc_rot.v` | block RAM, block RAM with byte enables, lane rotator |
| `rtl/dvbt2_ldpc_tab.vh`, `rtl/dvbt2_ldpc_rom.mem` | generated: sizes and per-rate constants, schedule ROM |
| `sim/gen_t2_ldpc_tables.cpp` | the generator |
| `sim/t2_ldpc_model.h` | schedule builder and bit-accurate integer model |
| `sim/tb_t2_ldpc.cpp` | bench: RTL against the model, model against the float decoder |
| `sim/run_t2_ldpc.sh` | builds and runs the checks |
| `sim/t2_ldpc_ooc.tcl` | Vivado out-of-context synthesis, place and route |
