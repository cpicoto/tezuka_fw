# DVB-T 2K RX/TX daemons for the tezuka *_dvbt board variants.
# Built by package/dvbt; for a quick cross build outside Buildroot:
#   make CC=arm-linux-gnueabihf-gcc CFLAGS="-O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard"

CC     ?= gcc
CXX    ?= g++
CFLAGS ?= -O3
CXXFLAGS ?= $(CFLAGS)
override CFLAGS += -Wall -Wextra
LDLIBS := -lm -pthread

BINS := dvbt_rx_daemon dvbt_tx_daemon dvbt_ssdpd dvbt2_bench dvbt_spectrum

all: $(BINS)

# DVB-T2 (dvbt2_mod.h): the transmit daemon links the T2 chain, which is C++ and uses the
# T2 coding library of app/zynqrx. Buildroot passes ZYNQRX, since it builds a copy of this
# directory alone.
ZYNQRX ?= ../zynqrx
T2_CXXFLAGS := -std=c++20 $(CXXFLAGS) -Wall -Wextra -Isrc -I$(ZYNQRX)/include -I$(ZYNQRX)/src
T2_OBJS := dvbt2_tx.o t2fec.o t2fec_tables.o ldpc.o
T2_HDRS := src/dvbt2_mod.h src/dvbt_narrow.h src/dvbt2_tx.h src/dvbt2_frame.h src/dvbt2_symword.h src/dvbt2_fast.h

dvbt2_tx.o: src/dvbt2_tx.cpp src/dvbt2_tx.h src/dvbt2_frame.h src/dvbt2_fast.h src/dvbt2_symword.h
	$(CXX) $(T2_CXXFLAGS) -c $< -o $@
t2fec.o t2fec_tables.o ldpc.o: %.o: $(ZYNQRX)/src/%.cpp
	$(CXX) $(T2_CXXFLAGS) -c $< -o $@
dvbt2_rx.o: src/dvbt2_rx.cpp src/dvbt2_rx.h src/dvbt2_frame.h src/dvbt2_fast.h
	$(CXX) $(T2_CXXFLAGS) -c $< -o $@

# dvbt2_demod.h on a recording of the FPGA receive word stream (made by fpga/dvbt/sim/run_checks.sh)
dvbt2_demod_check: test/dvbt2_demod_check.c src/dvbt2_demod.h src/dvbt2_rxword.h src/dvbt2_rx.h src/dvbt2_frame.h dvbt2_rx.o $(T2_OBJS)
	$(CC) $(CFLAGS) -Isrc -c $< -o dvbt2_demod_check.o
	$(CXX) $(LDFLAGS) dvbt2_demod_check.o dvbt2_rx.o $(T2_OBJS) $(LDLIBS) -o $@

# dvbt2_demod_be.h on a recording of the word stream behind the hardware back end (made by
# test/dvbt2_demod_be_rec.sh, which also runs this check)
dvbt2_demod_be_check: test/dvbt2_demod_be_check.c src/dvbt2_demod_be.h src/dvbt2_demod.h src/dvbt2_rxword.h src/dvbt2_rx.h src/dvbt2_frame.h dvbt2_rx.o $(T2_OBJS)
	$(CC) $(CFLAGS) -Isrc -c $< -o dvbt2_demod_be_check.o
	$(CXX) $(LDFLAGS) dvbt2_demod_be_check.o dvbt2_rx.o $(T2_OBJS) $(LDLIBS) -o $@

# The receiver's spectrum as a television service
dvbt_spectrum: src/dvbt_spectrum.c src/dvbt_spectrum_cfg.h src/dvbt_si.h src/dvbt_clock.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# DVB-T2 throughput of this processor, transmit chain and receive back end (no FPGA, no RF)
dvbt2_bench: test/dvbt2_bench.cpp $(T2_HDRS) src/dvbt2_rx.h $(T2_OBJS) dvbt2_rx.o
	$(CXX) $(T2_CXXFLAGS) $(LDFLAGS) $< $(T2_OBJS) dvbt2_rx.o $(LDLIBS) -o $@

# The DVB-T2 receiver at the speed of the signal and above it, with a model of the receive DMA
dvbt2_rx_load: test/dvbt2_rx_load.cpp src/dvbt2_demod.h src/dvbt2_rxword.h src/dvbt2_rx.h $(T2_HDRS) $(T2_OBJS) dvbt2_rx.o
	$(CXX) $(T2_CXXFLAGS) $(LDFLAGS) $< $(T2_OBJS) dvbt2_rx.o $(LDLIBS) -o $@

# L1 at low signal and at a wrong frequency offset, and the frames that are passed over
tb_t2_l1: test/tb_t2_l1.cpp src/dvbt2_demod.h src/dvbt2_rxword.h src/dvbt2_rx.h $(T2_HDRS) $(T2_OBJS) dvbt2_rx.o
	$(CXX) $(T2_CXXFLAGS) $(LDFLAGS) $< $(T2_OBJS) dvbt2_rx.o $(LDLIBS) -o $@

# The one-pass DVB-T2 paths against the library they replace, transmit word by word
dvbt2_fast_check: test/dvbt2_fast_check.cpp src/dvbt2_rx.h $(T2_HDRS) $(T2_OBJS) dvbt2_rx.o
	$(CXX) $(T2_CXXFLAGS) $(LDFLAGS) $< $(T2_OBJS) dvbt2_rx.o $(LDLIBS) -o $@

# DVB-T2 reception (dvbt2_demod.h) is C++ behind a C interface, as the transmit side
T2_RX_HDRS := src/dvbt2_demod.h src/dvbt2_demod_be.h src/dvbt2_search.h src/dvbt2_offset.h src/dvbt_narrow.h src/dvbt2_rxword.h src/dvbt2_rx.h src/dvbt2_frame.h src/dvbt_slide.h
dvbt_rx_daemon: src/dvbt_rx_daemon.c src/dvbt_rxfm.h src/dvbt_rxfm_run.h src/dvbt_amfir.h src/dvbt_fmrx.h src/dvbt_fmts.h src/dvbt_m2v.h src/dvbt_clock.h src/dvbt_auth.h src/iio_dma.h src/dvbt_gi_search.h src/dvbt_gain_hold.h src/dvbt_auto.h src/dvbt_detect.h src/dvbt_feed.h src/dvbt_asl_rx.h src/dvbt_si.h src/dvbt_codec.h src/dvbt_spectrum_cfg.h $(T2_RX_HDRS) dvbt2_rx.o t2fec.o t2fec_tables.o ldpc.o
	$(CC) $(CFLAGS) -c $< -o dvbt_rx_daemon.o
	$(CXX) $(LDFLAGS) dvbt_rx_daemon.o dvbt2_rx.o t2fec.o t2fec_tables.o ldpc.o $(LDLIBS) -o $@

dvbt_tx_daemon: src/dvbt_tx_daemon.c src/dvbt_clock.h src/dvbt_tx_fec.h src/dvbt_auth.h src/iio_dma.h src/dvbt_perf.h src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_aux.h src/dvbt_si.h src/dvbt_stream_key.h src/dvbt_feed.h src/dvbt_asl.h src/dvbt_c2voice.h src/dvbt_c2ts.h src/dvbt_asl_ws.h src/dvbt_codec.h src/dvbt_rtmp_front.h src/dvbt_tx_wd.h src/dvbt_fm.h src/dvbt_fmtx.h $(T2_HDRS) $(T2_OBJS)
	$(CC) $(CFLAGS) -c $< -o dvbt_tx_daemon.o
	$(CXX) $(LDFLAGS) dvbt_tx_daemon.o $(T2_OBJS) $(LDLIBS) -o $@

dvbt_ssdpd: src/dvbt_ssdpd.c
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@

# Codec 2 voice for the narrow channels (doc/dvbt_codec2_voice.md). Needs libcodec2, so it is not in "all": make dvbt_c2enc
dvbt_c2enc: src/dvbt_c2enc.c src/dvbt_c2ts.h src/dvbt_si.h
	$(CC) -D_GNU_SOURCE $(CFLAGS) $(LDFLAGS) $< -lcodec2 -lm -o $@

# Host checks (no hardware): make test
TESTS := tb_mux_overload tb_mux_narrow tb_c2ts tb_gi_search tb_gain_hold tb_auto tb_afc tb_t2_search tb_t2_offset tb_mux_feeds tb_mux_link tb_asl_rx tb_feed tb_codec tb_mux_hevc tb_si_t2 tb_tx_card tb_control_claim tb_rtmp_front tb_t2_l1 dvbt2_fast_check dvbt2_rx_load

tb_mux_overload: test/tb_mux_overload.c src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# The multiplexer in the narrow channels, where the packets are taken in bursts seconds apart
tb_mux_narrow: test/tb_mux_narrow.c src/dvbt_mux.h src/dvbt_narrow.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# The Codec 2 stream, and its way through the multiplexer at 12.5 kHz. With libcodec2 installed: test/codec2.sh
tb_c2ts: test/tb_c2ts.c src/dvbt_c2ts.h src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_gi_search: test/tb_gi_search.c src/dvbt_gi_search.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# Narrow channels: when the gain is fixed and when the AGC gets it back
tb_gain_hold: test/tb_gain_hold.c src/dvbt_gain_hold.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@
tb_auto: test/tb_auto.c src/dvbt_auto.h src/dvbt_detect.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_afc: test/tb_afc.c src/dvbt_afc.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_rtmp_front: test/tb_rtmp_front.c src/dvbt_rtmp_front.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_control_claim: test/tb_control_claim.c src/dvbt_auth.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# DVB-T2: the search for the offset and guard interval, and the restarts of an FFT out of step
tb_t2_search: test/tb_t2_search.c src/dvbt2_search.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# DVB-T2 in the narrow channels: the offset from the edge of the signal
tb_t2_offset: test/tb_t2_offset.c src/dvbt2_offset.h src/dvbt2_rxword.h src/dvbt2_frame.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_mux_feeds: test/tb_mux_feeds.c src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# The audio of the board's AllStarLink node in the multiplexer
tb_mux_link: test/tb_mux_link.c src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# The received sound for the AllStarLink node: which stream, and whose name
tb_asl_rx: test/tb_asl_rx.c src/dvbt_asl_rx.h src/dvbt_si.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_feed: test/tb_feed.c src/dvbt_feed.h src/dvbt_auth.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# H.264 / HEVC pass-through (phase H): codec detection, and the multiplexer with HEVC programs
tb_codec: test/tb_codec.c src/dvbt_codec.h src/dvbt_si.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_mux_hevc: test/tb_mux_hevc.c src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h src/dvbt_aux.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# NIT in DVB-T and DVB-T2 (T2 delivery descriptor against the L1 configuration), and the multiplexer at
# a DVB-T2 output rate. Uses dvbt2_mod_default_cfg(), so it links the T2 chain as the transmit daemon does.
tb_si_t2: test/tb_si_t2.c src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h $(T2_HDRS) $(T2_OBJS)
	$(CC) $(CFLAGS) -c $< -o tb_si_t2.o
	$(CXX) $(LDFLAGS) tb_si_t2.o $(T2_OBJS) $(LDLIBS) -o $@

# The transmit test card at the speed of the file in any channel, and the signal watchdog
tb_tx_card: test/tb_tx_card.c src/dvbt_aux.h src/dvbt_mux.h src/dvbt_rtmutex.h src/dvbt_si.h src/dvbt_codec.h src/dvbt_tx_wd.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# FM ATV: pictures and sound from a real ffmpeg (test/fm_src.sh makes the streams), and the signal of the FPGA model
tb_fm_src: test/tb_fm_src.c src/dvbt_fm.h src/dvbt_fmtx.h
	$(CC) $(CFLAGS) $(LDFLAGS) -D_GNU_SOURCE $< $(LDLIBS) -o $@
fmtx_gen: test/fmtx_gen.c test/fmtx_model.h test/fmtx_tab.h src/dvbt_fmtx.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# and the FM ATV receiver: the signal of that model through the model of the FPGA front end (test/fm_rx.sh)
tb_fmrx: test/tb_fmrx.c src/dvbt_fmrx.h ../fmatv/fmfront.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@
# AM ATV: the same signal over the air, through the receive filter of the radio chip and the front end
am_front: test/am_front.c src/dvbt_amfir.h ../fmatv/fmfront.h ../fmatv/fmfront_am.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@
# and its MPEG-2 video coder
tb_m2v: test/tb_m2v.c src/dvbt_m2v.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

test: $(TESTS) dvbt_tx_daemon
	./tb_mux_overload
	./tb_mux_narrow
	./tb_c2ts
	./tb_gi_search
	./tb_gain_hold
	./tb_auto
	./tb_afc
	./tb_control_claim
	./tb_rtmp_front
	./tb_t2_search
	./tb_t2_offset
	./tb_t2_l1
	./tb_mux_feeds
	./tb_mux_link
	./tb_asl_rx
	./tb_feed
	./tb_codec
	./tb_mux_hevc
	./tb_si_t2
	./tb_tx_card
	./dvbt2_fast_check --quick
	./dvbt2_rx_load --mode 0 2 --frames 80
	./dvbt2_rx_load --bw 2 --mode 0 0 --snr 4 --frames 80 --queue 0 --speed 2
	./dvbt2_rx_load --bw 2 --mode 1 2 --frames 80 --speed 2 --lose 4 --max-lost 40
	./dvbt2_rx_load --bw 2 --mode 1 2 --frames 80 --speed 2 --hit 20 --max-lost 8
	./dvbt2_rx_load --bw 2 --mode 1 2 --frames 80 --speed 2 --ti 1
	sh test/maia_start.sh
	bash test/tx_cal_mode.sh
	python3 test/tx_off_bursts.py --self-test

clean:
	rm -f $(BINS) $(TESTS) dvbt_c2enc tb_fm_src tb_fmrx tb_m2v fmtx_gen am_front dvbt2_demod_check dvbt2_demod_be_check *.o

.PHONY: all clean test
