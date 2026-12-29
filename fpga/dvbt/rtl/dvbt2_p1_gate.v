`timescale 1ns / 1ps

// ============================================================================
// DVB-T2: refuse P1 detections at the wrong time (docs/t2_rx_front_end.md)
// ============================================================================
// Strong pulses on the channel (radar) give P1 detections as strong as real
// ones, and each one moves the symbol grid of gi_sync by a P1. All frames of a
// signal have the same length, so once three detections in a row are the same
// distance apart (to 64 samples), only those near a multiple of that distance
// after the last good one are passed on.
//
// A P1 that does not come (a pulse hid it) is skipped and the next one is
// expected a frame later. After 3 missing ones the length is forgotten and
// everything passes again, as it does with enable = 0, before the first three
// and with a signal whose frames alternate with FEF parts.
//
// p1_hold comes before the strobe, by the length of the correlation peak; it is
// passed on from 2500 samples before the expected end of the P1.
// ============================================================================

module dvbt2_p1_gate (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        in_valid,
    input  wire        enable,
    input  wire        hold_in,      // dvbt2_p1_detect
    input  wire        strobe_in,
    output wire        hold_out,     // gi_sync
    output wire        strobe_out,
    output reg         armed,        // the frame length is known
    output reg  [15:0] refused       // detections not passed on since reset (wraps)
);
    localparam [21:0] TOL  = 22'd64;
    localparam [21:0] LEAD = 22'd2500;
    // the longest T2 frame, 250 ms at 64/7 MS/s, is 2.29 million samples
    localparam [21:0] MAXLEN = 22'd2400000;
    // shorter than any T2 frame with a 2K FFT: a run of pulses is not taken for frames
    localparam [21:0] MINLEN = 22'd16384;

    reg [21:0] since;                // samples since the last detection that counted, or since where it should have been
    reg [21:0] raw;                  // samples since the last detection of any kind, while not armed;
                                     // MAXLEN: none yet, so that the time since a reset is no distance
    reg [21:0] len1;                 // distance of the last two detections, 0 = none
    reg [21:0] period;
    reg [1:0]  missed;

    wire [21:0] diff  = (raw > len1) ? raw - len1 : len1 - raw;
    wire        near  = (since + TOL >= period) && (since <= period + TOL);
    wire        early = (since + LEAD >= period);
    wire        pass  = !enable || !armed || near;

    assign hold_out   = hold_in && (!enable || !armed || early);
    assign strobe_out = strobe_in && pass;

    always @(posedge clk) begin
        if (!rst_n) begin
            since <= 22'd0; raw <= MAXLEN; len1 <= 22'd0; period <= 22'd0; missed <= 2'd0;
            armed <= 1'b0; refused <= 16'd0;
        end else begin
            if (strobe_in && !pass)
                refused <= refused + 16'd1;
            if (in_valid) begin
                since <= since + 22'd1;
                if (raw != MAXLEN) raw <= raw + 22'd1;
            end
            if (!enable) begin
                armed <= 1'b0; len1 <= 22'd0; missed <= 2'd0; raw <= MAXLEN;
            end else if (!armed) begin
                if (strobe_in) begin
                    raw <= 22'd0;
                    if (raw == MAXLEN) begin
                        len1 <= 22'd0;
                    end else begin
                        len1 <= raw;
                        if (raw >= MINLEN && len1 != 22'd0 && diff <= TOL) begin
                            armed <= 1'b1; period <= raw; since <= 22'd0; missed <= 2'd0;
                        end
                    end
                end
            end else if (strobe_in && near) begin
                since <= 22'd0; missed <= 2'd0;
            end else if (in_valid && since == period + TOL) begin
                since <= TOL + 22'd1;             // as if the P1 had come at its time
                missed <= missed + 2'd1;
                if (missed == 2'd2) begin
                    armed <= 1'b0; len1 <= 22'd0; raw <= MAXLEN;
                end
            end
        end
    end
endmodule
