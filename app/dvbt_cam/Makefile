# Lightweight cross-platform C++20 LibreSDR DVB-T Webcam App (self-contained native desktop window)
CXX_LINUX ?= g++
CXX_WIN   ?= x86_64-w64-mingw32-g++
CXXFLAGS  := -Os -ffunction-sections -fdata-sections -std=c++20 -Wall -Wextra -Wno-unused-parameter -I.
CXXFLAGS_LINUX := $(CXXFLAGS) -flto
LDFLAGS_LINUX := -flto -Wl,--gc-sections -lpthread -ldl
OUT_DIR   ?= ../../build/dvbt-cam

SRCS := main.cpp cam_ctrl.cpp engine.cpp server.cpp native_window.cpp

.PHONY: all linux windows assets clean

all: linux

assets: embedded_assets.h

embedded_assets.h: ../../web/webcam.html ../../web/mpegts.js embed_assets.py
	python3 embed_assets.py embedded_assets.h

linux: embedded_assets.h
	@mkdir -p $(OUT_DIR)
	$(CXX_LINUX) $(CXXFLAGS_LINUX) -o $(OUT_DIR)/dvbt-cam-linux-x64 $(SRCS) $(LDFLAGS_LINUX)
	strip $(OUT_DIR)/dvbt-cam-linux-x64 || true
	ls -lh $(OUT_DIR)/dvbt-cam-linux-x64

windows: embedded_assets.h
	@mkdir -p $(OUT_DIR)
	$(CXX_WIN) $(CXXFLAGS) -DUNICODE -D_UNICODE -mwindows -static -static-libgcc -static-libstdc++ -Wl,--gc-sections \
		-o $(OUT_DIR)/dvbt-cam-win-x64.exe $(SRCS) \
		-lws2_32 -lole32 -loleaut32 -lshell32 -lshlwapi -luuid -lgdi32 -luser32 -ladvapi32 -lversion
	x86_64-w64-mingw32-strip $(OUT_DIR)/dvbt-cam-win-x64.exe || true
	ls -lh $(OUT_DIR)/dvbt-cam-win-x64.exe

clean:
	rm -f embedded_assets.h $(OUT_DIR)/dvbt-cam-linux-x64 $(OUT_DIR)/dvbt-cam-win-x64.exe
