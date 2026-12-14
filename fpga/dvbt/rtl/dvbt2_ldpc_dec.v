`timescale 1ns / 1ps

// ============================================================================
// DVB-T2 LDPC decoder, 16 200-bit frames, code rates 1/2 3/5 2/3 3/4 4/5 5/6
// ============================================================================
// Layered normalised min-sum (13/16) on the quasi-cyclic structure of the
// code, LDPC_P lanes in parallel (40 as generated). docs/t2_ldpc_decoder.md
// has the architecture; sim/t2_ldpc_model.h is the bit-accurate model and
// builds the schedule ROM (sim/gen_t2_ldpc_tables.cpp writes it to
// dvbt2_ldpc_rom.mem and dvbt2_ldpc_tab.vh).
//
// Input: one frame of 16 200 LLRs in codeword order (bit 0 first), 6 bits
// signed, positive = bit 0, in_valid / in_ready. cfg_rate (PLP_COD 0..5) is
// read with the first LLR of a frame, cfg_max_iter (1..63) when the frame
// starts decoding. One frame is buffered: the next can be written while the
// previous one is decoded.
//
// Second way in, for a source that has the LLRs in another order (the T2 bit
// de-interleaver, dvbt2_be_demap.v): ra_valid writes ra_llr to word ra_word,
// lane ra_lane of the input buffer (the layout under "input buffer" below),
// in any order, while in_ready is 1; ra_last, on a clock of its own at least
// two clocks after the last write, says the frame is complete and reads
// cfg_rate. A frame comes in one way or the other, never both. Tie ra_valid
// and ra_last to 0 when not used.
//
// Output: st_valid for one clock with st_iters (iterations run) and st_ok
// (all parity checks passed and no decision changed in the last iteration),
// then the K information bits as K/8 bytes, first bit in bit 7, out_valid /
// out_ready, out_last with the last byte.
//
// One clock (clk), synchronous active-low reset. Values: stored sums 8 bits
// (+-127), messages 6 bits + sign (0..51 after the 13/16), |sum - message|
// clamped to 63 for the minimum search.
//
// Two streams run through the schedule ROM, one entry (one word of P values)
// per clock:
//   A  S0 ROM word out, word address and rotation of this sub-layer worked
//      out, S1 address to the memories, S2 word out of copy a and rotated,
//      S3 minus the old message, S4 sign and magnitude, S5 minimum / second
//      minimum / index / sign product of the sub-layer, S6 the finished
//      record (scaled)
//   B  Lc + 5 clocks behind A on the same entries (Lc = entries of a
//      sub-layer): T0 as S0, T1 new message minus old message, T2 rotated
//      back, T3 added to the word out of copy b (saturating), T4 written to
//      both copies
// A stale read in stream A (a word stream B has not rewritten yet) only
// delays that update by a layer: stream B adds differences, so no update is
// ever lost. The schedule keeps a word from coming twice within 3 entries.
// ============================================================================

module dvbt2_ldpc_dec #(
    parameter ROM_FILE = "dvbt2_ldpc_rom.mem"
) (
    input  wire        clk,
    input  wire        rst_n,

    input  wire [2:0]  cfg_rate,
    input  wire [5:0]  cfg_max_iter,

    input  wire        in_valid,
    output wire        in_ready,
    input  wire [5:0]  in_llr,

    input  wire        ra_valid,
    input  wire [8:0]  ra_word,      // LDPC_WAW bits (45 groups x 9 words)
    input  wire [5:0]  ra_lane,
    input  wire [5:0]  ra_llr,
    input  wire        ra_last,

    output reg         out_valid,
    input  wire        out_ready,
    output reg  [7:0]  out_data,
    output reg         out_last,

    output reg         st_valid,
    output reg  [5:0]  st_iters,
    output reg         st_ok,
    output wire        busy
);

`include "dvbt2_ldpc_tab.vh"

    localparam integer P   = LDPC_P;
    localparam integer B   = LDPC_B;
    localparam integer NW  = LDPC_NW;
    localparam integer SW  = LDPC_SW;
    localparam integer WAW = LDPC_WAW;
    localparam integer RW  = LDPC_RW;
    localparam integer VW  = LDPC_VW;
    localparam integer RAW = LDPC_ROM_AW;
    localparam integer EW  = LDPC_EW;
    localparam integer SBW = LDPC_SUBW;
    localparam integer MB  = LDPC_MB;        // bits of a message magnitude
    localparam integer RCW = 2*MB + 6;       // bits of a lane's record: {sign product, index, second minimum, minimum}
    localparam integer FW  = MB + 2;         // old message (sign + MB) and one sign bit, stream A to stream B; also a difference
    /* verilator lint_off WIDTH */
    localparam [4:0]     B_L  = B - 1;
    localparam [5:0]     P_L  = P - 1;
    localparam [SW-1:0]  P_W  = P;
    localparam [WAW-1:0] B_W  = B;
    localparam [WAW-1:0] NW_W = NW;
    localparam [WAW-1:0] NW_E = NW + 2;
    /* verilator lint_on WIDTH */

    localparam [2:0] S_IDLE = 3'd0, S_COPY = 3'd1, S_ITER = 3'd2, S_DEC = 3'd3,
                     S_OUTR = 3'd4, S_OUTW = 3'd5, S_OUTB = 3'd6;
    reg [2:0] state;
    assign busy = (state != S_IDLE);

    // ------------------------------------------------------------------ input buffer
    // LLR number i of the frame goes to word g*B + v, lane u, with the lane number
    // m = v + B*u inside its group of 360: information bit c of group g is lane c;
    // parity bit j is lane j / q of group K/360 + j mod q.
    reg        in_full, in_started, in_par;
    reg [2:0]  in_rate;
    reg [5:0]  in_g, in_r, in_u;
    reg [4:0]  in_v;
    wire [2:0] in_rate_now = in_started ? in_rate : (cfg_rate > 3'd5 ? 3'd0 : cfg_rate);
    wire [5:0] in_kg = ldpc_kg(in_rate_now);
    wire [5:0] in_q  = ldpc_q(in_rate_now);
    assign in_ready = rst_n && !in_full;
    wire in_acc = in_valid && in_ready;
    wire [5:0] in_grp = in_par ? in_kg + in_r : in_g;
    wire [WAW-1:0] in_addr = {{(WAW-6){1'b0}}, in_grp} * B_W + {{(WAW-5){1'b0}}, in_v};
    wire in_v_last = (in_v == B_L);
    wire in_u_last = (in_u == P_L);
    reg  copy_done;

    reg           iw_we;
    reg [WAW-1:0] iw_wa;
    reg [5:0]     iw_lane, iw_d;

    always @(posedge clk) begin
        iw_we   <= in_acc || ra_valid;
        iw_wa   <= ra_valid ? ra_word : in_addr;
        iw_lane <= ra_valid ? ra_lane : in_u;
        iw_d    <= ra_valid ? ra_llr : in_llr;
        if (!rst_n) begin
            in_full <= 1'b0; in_started <= 1'b0; in_par <= 1'b0;
            in_g <= 6'd0; in_r <= 6'd0; in_u <= 6'd0; in_v <= 5'd0; in_rate <= 3'd0;
            iw_we <= 1'b0;
        end else begin
            if (copy_done) in_full <= 1'b0;
            if (ra_last && !in_full) begin in_full <= 1'b1; in_rate <= (cfg_rate > 3'd5) ? 3'd0 : cfg_rate; end
            if (in_acc) begin
                in_started <= 1'b1;
                in_rate    <= in_rate_now;
                if (!in_par) begin
                    in_v <= in_v_last ? 5'd0 : in_v + 5'd1;
                    if (in_v_last) begin
                        in_u <= in_u_last ? 6'd0 : in_u + 6'd1;
                        if (in_u_last) begin
                            in_g <= in_g + 6'd1;
                            if (in_g == in_kg - 6'd1) begin in_par <= 1'b1; in_g <= 6'd0; end
                        end
                    end
                end else begin
                    in_r <= (in_r == in_q - 6'd1) ? 6'd0 : in_r + 6'd1;
                    if (in_r == in_q - 6'd1) begin
                        in_v <= in_v_last ? 5'd0 : in_v + 5'd1;
                        if (in_v_last) begin
                            in_u <= in_u_last ? 6'd0 : in_u + 6'd1;
                            if (in_u_last) begin
                                in_par <= 1'b0; in_started <= 1'b0; in_full <= 1'b1;
                            end
                        end
                    end
                end
            end
        end
    end

    wire [P-1:0]   ib_we;
    wire [P*8-1:0] ib_q;
    reg  [WAW-1:0] cp_a;
    genvar gi;
    generate
        for (gi = 0; gi < P; gi = gi + 1) begin : g_ibwe
            assign ib_we[gi] = iw_we && (iw_lane == gi);
        end
    endgenerate
    dvbt2_ldpc_ram_be #(.NB(P), .AW(WAW), .DEPTH(1 << WAW)) u_inbuf (
        .clk(clk), .we(ib_we), .wa(iw_wa), .wd({P{iw_d[5], iw_d[5], iw_d}}), .ra(cp_a), .rd(ib_q));

    // ------------------------------------------------------------------ the frame being decoded
    reg [RAW-1:0] c_base;
    reg [EW-1:0]  c_ne_m1;
    reg [4:0]     c_lc_m1;
    reg [5:0]     c_kg_m1;
    reg [5:0]     c_max;
    reg [EW:0]    c_bstart, c_end;      // stream B starts at cnt = Lc + 5; the iteration ends at ne + Lc + 11
    reg [5:0]     iter;
    wire          it0 = (iter == 6'd0);

    // ------------------------------------------------------------------ schedule ROM, two read ports
    (* rom_style = "block" *) reg [RW-1:0] rom [0:LDPC_ROM_DEPTH-1];
    initial $readmemh(ROM_FILE, rom);
    reg [RAW-1:0] rom_aa, rom_ab;
    reg [RW-1:0]  rom_qa, rom_qb;
    always @(posedge clk) begin
        rom_qa <= rom[rom_aa];
        rom_qb <= rom[rom_ab];
    end
    // A ROM word is one connection of a layer: {idle, mask lane 0 in sub-layer 0, rotation, first
    // sub-layer sv, first word of the group}. Sub-layer v reads word (v - sv) mod B of the group,
    // rotated one lane less when that wraps (v < sv). One clock to work that out, for each stream.
    reg  [4:0]     va1, vb1v;                      // sub-layer number v of the ROM word, stream A and B
    wire [VW-1:0]  ra_sv  = rom_qa[WAW +: VW];
    wire [SW-1:0]  ra_sh0 = rom_qa[WAW + VW +: SW];
    wire           ra_ge  = (va1[VW-1:0] >= ra_sv);
    wire [VW-1:0]  ra_vp  = va1[VW-1:0] - ra_sv + (ra_ge ? {VW{1'b0}} : B_L[VW-1:0] + 1'b1);
    wire [VW-1:0]  rb_sv  = rom_qb[WAW +: VW];
    wire [SW-1:0]  rb_sh0 = rom_qb[WAW + VW +: SW];
    wire           rb_ge  = (vb1v[VW-1:0] >= rb_sv);
    wire [VW-1:0]  rb_vp  = vb1v[VW-1:0] - rb_sv + (rb_ge ? {VW{1'b0}} : B_L[VW-1:0] + 1'b1);
    reg  [WAW-1:0] qa_word, qb_word;
    reg  [SW-1:0]  qa_sh, qb_sh;
    reg            qa_mask, qa_nop, qb_mask, qb_nop;
    always @(posedge clk) begin
        qa_word <= rom_qa[WAW-1:0] + {{(WAW-VW){1'b0}}, ra_vp};
        qa_sh   <= ra_ge ? ra_sh0 : ((ra_sh0 == {SW{1'b0}}) ? P_L[SW-1:0] : ra_sh0 - 1'b1);
        qa_mask <= rom_qa[RW-2] && (va1 == 5'd0);
        qa_nop  <= rom_qa[RW-1];
        qb_word <= rom_qb[WAW-1:0] + {{(WAW-VW){1'b0}}, rb_vp};
        qb_sh   <= rb_ge ? rb_sh0 : ((rb_sh0 == {SW{1'b0}}) ? P_L[SW-1:0] : rb_sh0 - 1'b1);
        qb_mask <= rom_qb[RW-2] && (vb1v == 5'd0);
        qb_nop  <= rom_qb[RW-1];
    end

    // ------------------------------------------------------------------ the stored sums, two copies (one read port each)
    reg            we4;
    reg [WAW-1:0]  wa4;
    reg [P*8-1:0]  wd4;
    reg [WAW-1:0]  oaddr;
    wire [WAW-1:0] la_ra = (state == S_OUTR) ? oaddr : qa_word;
    reg  [WAW-1:0] word2;
    wire [P*8-1:0] la_q, lb_q;
    dvbt2_ldpc_ram #(.DW(P*8), .AW(WAW), .DEPTH(1 << WAW)) u_la (.clk(clk), .we(we4), .wa(wa4), .wd(wd4), .ra(la_ra), .rd(la_q));
    dvbt2_ldpc_ram #(.DW(P*8), .AW(WAW), .DEPTH(1 << WAW)) u_lb (.clk(clk), .we(we4), .wa(wa4), .wd(wd4), .ra(word2), .rd(lb_q));

    // ------------------------------------------------------------------ sequencer
    reg [EW:0]    cnt;
    reg           a_v0, b_v0;
    reg [EW-1:0]  ea0, eb0;
    reg [4:0]     pos0, posb0, va0, vb0;
    reg [RAW-1:0] lay_a, lay_b;         // ROM address of the layer's first word
    reg           a_v0b, b_v0b;
    reg [EW-1:0]  ea0b;
    reg [4:0]     eb0b;
    reg [4:0]     pos0b, posb0b;
    reg [SBW-1:0] sub0b;
    reg [SBW-1:0] sub0;
    reg           syn_fail, flip;
    // stream A pipeline
    reg           v1, v2, v3, v4, v5, fin6;
    reg [4:0]     pos1, pos2, pos3, pos4, pos5;
    reg [SBW-1:0] sub1, sub2, sub3, sub4, sub5, sub6;
    reg [EW-1:0]  e1, e2, e3, e4, e5;
    reg [SW-1:0]  sh2;
    reg           nop2, nop3, nop4, mask2, mask3, mask4;
    reg [P*8-1:0] lrot3;
    reg [P-1:0]   osign3;
    reg [P*RCW-1:0] aold, bnew;          // per lane {sign product, index, second minimum, minimum}
    reg [P-1:0]   par;
    reg           plast4;
    // stream B pipeline
    reg           vb1, we2, we3;
    reg [4:0]     eb1;
    reg [4:0]     posb1;
    reg [SW-1:0]  ish2;
    reg [WAW-1:0] word3;
    reg [P*FW-1:0] d2, drot3;
    reg [P-1:0]   flip3r;                // lanes whose decision changed in the word being written
    // output
    reg [5:0]     og, bk;
    reg [4:0]     ov, cap_ov;
    reg           cap_v;
    reg           cp_v1;
    reg [WAW-1:0] cp_a1;
    reg [359:0]   hard;

    wire [P*8-1:0]  rot_a_q;
    wire [P*FW-1:0] rot_b_q;
    wire [P-1:0]    sg_q, sg_wd, lsign3, flip3;
    wire [P*RCW-1:0] rec_q, rec_new;
    wire [P*FW-1:0] ff_wd, ff_q, d1;
    wire [P*8-1:0]  wsum;

    dvbt2_ldpc_rot #(.P(P), .W(8), .SW(SW)) u_rot_a (.d(la_q), .s(sh2), .q(rot_a_q));
    dvbt2_ldpc_rot #(.P(P), .W(FW), .SW(SW)) u_rot_b (.d(d2), .s(ish2), .q(rot_b_q));

    // signs of (sum - message) of every entry, for the old message one iteration later
    dvbt2_ldpc_ram #(.DW(P), .AW(EW), .DEPTH(1 << EW)) u_sign (.clk(clk), .we(v5), .wa(e5), .wd(sg_wd), .ra(e1), .rd(sg_q));
    // the record of every sub-layer
    dvbt2_ldpc_ram #(.DW(P*RCW), .AW(SBW), .DEPTH(1 << SBW)) u_rec (.clk(clk), .we(fin6), .wa(sub6), .wd(rec_new), .ra(sub1), .rd(rec_q));
    // old message and sign from stream A to stream B (Lc + 1 entries later)
    (* ram_style = "distributed" *) reg [P*FW-1:0] ff [0:31];
    always @(posedge clk) if (v5) ff[e5[4:0]] <= ff_wd;
    assign ff_q = ff[eb1];

    wire [SW-1:0] qb_ish = (qb_sh == {SW{1'b0}}) ? {SW{1'b0}} : P_W - qb_sh;
    wire last5 = (pos5 == c_lc_m1);

    always @(posedge clk) begin
        // ---- stream A
        a_v0b <= a_v0; pos0b <= pos0; sub0b <= sub0; ea0b <= ea0; va1 <= va0;
        v1 <= a_v0b; pos1 <= pos0b; sub1 <= sub0b; e1 <= ea0b;
        v2 <= v1; pos2 <= pos1; sub2 <= sub1; e2 <= e1; sh2 <= qa_sh; nop2 <= qa_nop; mask2 <= qa_mask;
        v3 <= v2; pos3 <= pos2; sub3 <= sub2; e3 <= e2; nop3 <= nop2; mask3 <= mask2;
        lrot3  <= rot_a_q;
        osign3 <= it0 ? {P{1'b0}} : sg_q;
        if (v2 && pos2 == 5'd0) aold <= it0 ? {(P*RCW){1'b0}} : rec_q;
        v4 <= v3; pos4 <= pos3; sub4 <= sub3; e4 <= e3; nop4 <= nop3; mask4 <= mask3;
        if (v3) par <= ((pos3 == 5'd0) ? {P{1'b0}} : par) ^ lsign3;
        plast4 <= v3 && (pos3 == c_lc_m1);
        v5 <= v4; pos5 <= pos4; sub5 <= sub4; e5 <= e4;
        fin6 <= v5 && last5; sub6 <= sub5;
        if (fin6) bnew <= rec_new;
        // ---- stream B
        b_v0b <= b_v0; posb0b <= posb0; eb0b <= eb0[4:0]; vb1v <= vb0;
        vb1 <= b_v0b; eb1 <= eb0b; posb1 <= posb0b;
        d2 <= d1; ish2 <= qb_ish; word2 <= qb_word; we2 <= vb1 && !qb_nop;
        drot3 <= rot_b_q; word3 <= word2; we3 <= we2;
        flip3r <= we3 ? flip3 : {P{1'b0}};
        if (state == S_COPY) begin
            we4 <= cp_v1; wa4 <= cp_a1; wd4 <= ib_q;
        end else begin
            we4 <= we3; wa4 <= word3; wd4 <= wsum;
        end
        cp_v1 <= (state == S_COPY) && (cp_a < NW_W);
        cp_a1 <= cp_a;
        // ---- hard decisions of one group for the output
        cap_v <= (state == S_OUTR); cap_ov <= ov;

        st_valid  <= 1'b0;
        copy_done <= 1'b0;
        if (!rst_n) begin
            state <= S_IDLE;
            a_v0 <= 1'b0; b_v0 <= 1'b0; a_v0b <= 1'b0; b_v0b <= 1'b0; v1 <= 1'b0; v2 <= 1'b0; v3 <= 1'b0; v4 <= 1'b0; v5 <= 1'b0; fin6 <= 1'b0;
            vb1 <= 1'b0; we2 <= 1'b0; we3 <= 1'b0; we4 <= 1'b0; cp_v1 <= 1'b0; cap_v <= 1'b0; plast4 <= 1'b0;
            out_valid <= 1'b0; out_last <= 1'b0; out_data <= 8'd0; st_iters <= 6'd0; st_ok <= 1'b0;
            syn_fail <= 1'b0; flip <= 1'b0; iter <= 6'd0; cnt <= 0; cp_a <= 0;
        end else begin
            if (plast4 && (|par)) syn_fail <= 1'b1;
            if (|flip3r) flip <= 1'b1;
            case (state)
            S_IDLE: if (in_full) begin
                state    <= S_COPY;
                cp_a     <= 0;
                c_base   <= ldpc_base(in_rate);
                c_ne_m1  <= ldpc_nem1(in_rate);
                c_lc_m1  <= ldpc_lcm1(in_rate);
                c_kg_m1  <= ldpc_kgm1(in_rate);
                c_bstart <= ldpc_bstart(in_rate);
                c_end    <= ldpc_end(in_rate);
                c_max    <= (cfg_max_iter == 6'd0) ? 6'd1 : cfg_max_iter;
                iter     <= 6'd0;
            end
            S_COPY: begin                 // input buffer to both copies; two more clocks for the last write to land
                cp_a <= cp_a + 1'b1;
                if (cp_a == NW_E) begin
                    copy_done <= 1'b1;
                    state <= S_ITER;
                    cnt <= 0; a_v0 <= 1'b1; ea0 <= 0; pos0 <= 5'd0; sub0 <= 0; va0 <= 5'd0; rom_aa <= c_base; lay_a <= c_base;
                    syn_fail <= 1'b0; flip <= 1'b0;
                end
            end
            S_ITER: begin
                cnt <= cnt + 1'b1;
                if (a_v0) begin
                    if (ea0 == c_ne_m1) a_v0 <= 1'b0;
                    ea0 <= ea0 + 1'b1;
                    if (pos0 == c_lc_m1) begin          // next sub-layer: the same ROM words again, or the next layer
                        pos0 <= 5'd0; sub0 <= sub0 + 1'b1;
                        if (va0 == B_L) begin va0 <= 5'd0; rom_aa <= rom_aa + 1'b1; lay_a <= rom_aa + 1'b1; end
                        else begin va0 <= va0 + 5'd1; rom_aa <= lay_a; end
                    end else begin
                        pos0 <= pos0 + 5'd1; rom_aa <= rom_aa + 1'b1;
                    end
                end
                if (cnt == c_bstart) begin
                    b_v0 <= 1'b1; eb0 <= 0; posb0 <= 5'd0; vb0 <= 5'd0; rom_ab <= c_base; lay_b <= c_base;
                end else if (b_v0) begin
                    if (eb0 == c_ne_m1) b_v0 <= 1'b0;
                    eb0 <= eb0 + 1'b1;
                    if (posb0 == c_lc_m1) begin
                        posb0 <= 5'd0;
                        if (vb0 == B_L) begin vb0 <= 5'd0; rom_ab <= rom_ab + 1'b1; lay_b <= rom_ab + 1'b1; end
                        else begin vb0 <= vb0 + 5'd1; rom_ab <= lay_b; end
                    end else begin
                        posb0 <= posb0 + 5'd1; rom_ab <= rom_ab + 1'b1;
                    end
                end
                if (cnt == c_end) state <= S_DEC;
            end
            S_DEC: begin
                if ((!syn_fail && !flip) || iter + 6'd1 == c_max) begin
                    st_valid <= 1'b1; st_iters <= iter + 6'd1; st_ok <= !syn_fail && !flip;
                    state <= S_OUTR; oaddr <= 0; og <= 6'd0; ov <= 5'd0;
                end else begin
                    iter <= iter + 6'd1;
                    state <= S_ITER;
                    cnt <= 0; a_v0 <= 1'b1; ea0 <= 0; pos0 <= 5'd0; sub0 <= 0; va0 <= 5'd0; rom_aa <= c_base; lay_a <= c_base;
                    syn_fail <= 1'b0; flip <= 1'b0;
                end
            end
            S_OUTR: begin                 // the B words of one information group
                oaddr <= oaddr + 1'b1;
                ov    <= ov + 5'd1;
                if (ov == B_L) state <= S_OUTW;
            end
            S_OUTW: begin
                state <= S_OUTB; bk <= 6'd0;
            end
            S_OUTB: if (!out_valid || out_ready) begin
                if (bk == 6'd45) begin
                    out_valid <= 1'b0; out_last <= 1'b0;
                    if (og == c_kg_m1) state <= S_IDLE;
                    else begin og <= og + 6'd1; ov <= 5'd0; state <= S_OUTR; end
                end else begin
                    out_valid <= 1'b1;
                    out_data  <= hbytes[bk*8 +: 8];
                    out_last  <= (bk == 6'd44) && (og == c_kg_m1);
                    bk        <= bk + 6'd1;
                end
            end
            default: state <= S_IDLE;
            endcase
        end
    end

    // bit c of the group is lane c mod B of... lane number c = v + B*u: word v, lane u. Byte k holds bits 8k .. 8k+7, first in bit 7.
    wire [359:0] hbytes;
    genvar gv, gu, gb;
    generate
        for (gv = 0; gv < B; gv = gv + 1) begin : g_hv
            for (gu = 0; gu < P; gu = gu + 1) begin : g_hu
                always @(posedge clk) if (cap_v && cap_ov == gv[4:0]) hard[gv + B*gu] <= la_q[gu*8 + 7];
            end
        end
        for (gb = 0; gb < 360; gb = gb + 1) begin : g_hb
            assign hbytes[gb] = hard[(gb/8)*8 + 7 - (gb % 8)];
        end
    endgenerate

    // ------------------------------------------------------------------ the P lanes
    generate
        for (gi = 0; gi < P; gi = gi + 1) begin : g_lane
            // S3: old message of this entry (sign and magnitude), sum minus old message in one adder
            wire [MB-1:0] o_m1  = aold[gi*RCW +: MB];
            wire [MB-1:0] o_m2  = aold[gi*RCW + MB +: MB];
            wire [4:0]    o_idx = aold[gi*RCW + 2*MB +: 5];
            wire          o_tot = aold[gi*RCW + 2*MB + 5];
            wire [MB-1:0] ro_mag = (pos3 == o_idx) ? o_m2 : o_m1;
            wire          ro_neg = o_tot ^ osign3[gi];
            wire signed [7:0] l3 = lrot3[gi*8 +: 8];
            wire [8:0] ro_x = {{(9-MB){1'b0}}, ro_mag} ^ {9{!ro_neg}};
            wire signed [8:0] t3 = {l3[7], l3} + ro_x + {8'd0, !ro_neg};
            assign lsign3[gi] = l3[7] && !(nop3 || (mask3 && gi == 0));
            reg signed [8:0] t4;
            reg [MB-1:0] rom4;
            reg          ron4;
            // S4: sign and clamped magnitude; an idle entry and the masked lane count as the largest magnitude
            wire       kill4 = nop4 || (mask4 && gi == 0);
            wire [8:0] abs4  = t4[8] ? -t4 : t4;
            wire       qs4   = !kill4 && t4[8];
            wire [MB-1:0] a4 = (kill4 || abs4[8:MB] != 0) ? {MB{1'b1}} : abs4[MB-1:0];
            reg        qs5;
            reg [MB-1:0] a5;
            reg [MB-1:0] rom5;
            reg          ron5;
            // S5: minimum, second minimum, index of the minimum, sign product; after the last entry of the
            // sub-layer the result goes to f_* and the search starts again
            reg [MB-1:0] am1, am2, fm1, fm2;
            reg [4:0]  aidx, fidx;
            reg        atot, ftot;
            wire       lt1 = (a5 < am1);
            wire       lt2 = (a5 < am2);
            wire [MB-1:0] n_1 = lt1 ? a5 : am1;
            wire [MB-1:0] n_2 = lt1 ? am1 : (lt2 ? a5 : am2);
            wire [4:0]    n_i = lt1 ? pos5 : aidx;
            wire          n_t = atot ^ qs5;
            always @(posedge clk) begin
                t4 <= t3; rom4 <= ro_mag; ron4 <= ro_neg;
                qs5 <= qs4; a5 <= a4; rom5 <= rom4; ron5 <= ron4;
                if (!rst_n || (v5 && last5)) begin
                    am1 <= {MB{1'b1}}; am2 <= {MB{1'b1}}; aidx <= 5'd0; atot <= 1'b0;
                end else if (v5) begin
                    am1 <= n_1; am2 <= n_2; aidx <= n_i; atot <= n_t;
                end
                if (v5 && last5) begin
                    fm1 <= n_1; fm2 <= n_2; fidx <= n_i; ftot <= n_t;
                end
            end
            // S6: the record, minima scaled by 13/16 (a table)
            assign rec_new[gi*RCW +: RCW] = {ftot, fidx, ldpc_scale(fm2), ldpc_scale(fm1)};
            assign sg_wd[gi] = qs5;
            assign ff_wd[gi*FW +: FW] = {qs5, ron5, rom5};
            // T1: new message minus old message, both as sign and magnitude: (+-a) - (+-b) in one adder
            wire [MB-1:0] n_m1  = bnew[gi*RCW +: MB];
            wire [MB-1:0] n_m2  = bnew[gi*RCW + MB +: MB];
            wire [4:0]    n_idx = bnew[gi*RCW + 2*MB +: 5];
            wire          n_tot = bnew[gi*RCW + 2*MB + 5];
            wire          f_qs  = ff_q[gi*FW + MB + 1];
            wire          f_ron = ff_q[gi*FW + MB];
            wire [MB-1:0] f_rom = ff_q[gi*FW +: MB];
            wire [MB-1:0] rn_mag = (posb1 == n_idx) ? n_m2 : n_m1;
            wire          rn_neg = n_tot ^ f_qs;
            wire [FW-1:0] dl_a = {{(FW-MB){1'b0}}, rn_mag} ^ {FW{rn_neg}};
            wire [FW-1:0] dl_b = {{(FW-MB){1'b0}}, f_rom} ^ {FW{!f_ron}};
            wire [FW-1:0] dl = dl_a + dl_b + {{(FW-1){1'b0}}, rn_neg} + {{(FW-1){1'b0}}, !f_ron};
            assign d1[gi*FW +: FW] = (qb_nop || (qb_mask && gi == 0)) ? {FW{1'b0}} : dl;
            // T3: add to the stored sum, saturate to +-127
            wire signed [7:0] lb3 = lb_q[gi*8 +: 8];
            wire signed [FW-1:0] dr3 = drot3[gi*FW +: FW];
            wire signed [8:0] sum = lb3 + dr3;
            wire [7:0] sat = (!sum[8] && sum[7]) ? 8'h7f :
                             (sum[8] && (!sum[7] || sum[7:0] == 8'h80)) ? 8'h81 : sum[7:0];
            assign wsum[gi*8 +: 8] = sat;
            assign flip3[gi] = sat[7] ^ lb3[7];
        end
    endgenerate

endmodule
