# DVB-T 2K RX/TX daemons for the tezuka *_dvbt board variants.
# Built by package/dvbt; for a quick cross build outside Buildroot:
#   make CC=arm-linux-gnueabihf-gcc CFLAGS="-O3 -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard"

CC     ?= gcc
CFLAGS ?= -O3
override CFLAGS += -Wall -Wextra
LDLIBS := -lm -pthread

BINS := dvbt_rx_daemon dvbt_tx_daemon dvbt_ssdpd dvbt_slate

all: $(BINS)

dvbt_rx_daemon: src/dvbt_rx_daemon.c src/dvbt_auth.h src/iio_dma.h src/dvbt_gi_search.h src/dvbt_feed.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

dvbt_tx_daemon: src/dvbt_tx_daemon.c src/dvbt_tx_fec.h src/dvbt_auth.h src/iio_dma.h src/dvbt_perf.h src/dvbt_mux.h src/dvbt_aux.h src/dvbt_si.h src/dvbt_stream_key.h src/dvbt_feed.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

dvbt_ssdpd: src/dvbt_ssdpd.c
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@

# Idle slate renderer (run by dvbt_tx_daemon; minih264e is the encoder of the webcam page)
dvbt_slate: src/dvbt_slate.c src/dvbt_slate_font.h wasm_h264/minih264e.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< -lm -o $@

# Host checks (no hardware): make test
TESTS := tb_mux_overload tb_gi_search tb_mux_feeds tb_feed tb_slate

tb_mux_overload: test/tb_mux_overload.c src/dvbt_mux.h src/dvbt_si.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_gi_search: test/tb_gi_search.c src/dvbt_gi_search.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_mux_feeds: test/tb_mux_feeds.c src/dvbt_mux.h src/dvbt_si.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

tb_feed: test/tb_feed.c src/dvbt_feed.h src/dvbt_auth.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

# needs idle_slate.ts and tb_input.ts in the current directory, else it is skipped (doc/dvbt_repeater_dev.md)
tb_slate: test/tb_slate.c src/dvbt_aux.h src/dvbt_mux.h src/dvbt_si.h
	$(CC) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

test: $(TESTS)
	./tb_mux_overload
	./tb_gi_search
	./tb_mux_feeds
	./tb_feed
	./tb_slate

clean:
	rm -f $(BINS) $(TESTS)

.PHONY: all clean test
