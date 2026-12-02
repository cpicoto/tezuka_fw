# Official LibreSDR DVB-T Native Desktop Webcam App (Rust, zero external crates, Linux + Windows x64)
CARGO ?= $(shell which cargo 2>/dev/null || echo $(HOME)/.cargo/bin/cargo)
OUT_DIR ?= ../../build/dvbt-cam

.PHONY: all linux windows assets clean

all: linux

assets: assets/webcam.html.gz assets/mpegts.js.gz

assets/webcam.html.gz: ../../web/webcam.html
	@mkdir -p assets
	gzip -9 -n -c ../../web/webcam.html > assets/webcam.html.gz

assets/mpegts.js.gz: ../../web/mpegts.js
	@mkdir -p assets
	gzip -9 -n -c ../../web/mpegts.js > assets/mpegts.js.gz

linux: assets
	@mkdir -p $(OUT_DIR)
	$(CARGO) build --release
	cp -f target/release/dvbt-cam-rs $(OUT_DIR)/dvbt-cam-linux-x64
	ls -lh $(OUT_DIR)/dvbt-cam-linux-x64

windows: assets
	@mkdir -p $(OUT_DIR)
	$(CARGO) build --release --target x86_64-pc-windows-gnu
	cp -f target/x86_64-pc-windows-gnu/release/dvbt-cam-rs.exe $(OUT_DIR)/dvbt-cam-win-x64.exe
	ls -lh $(OUT_DIR)/dvbt-cam-win-x64.exe

clean:
	rm -rf assets target $(OUT_DIR)/dvbt-cam-linux-x64 $(OUT_DIR)/dvbt-cam-win-x64.exe
