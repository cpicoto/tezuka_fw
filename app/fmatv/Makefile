CC ?= cc
PKG_CONFIG ?= pkg-config
IIO ?= 1
B ?= build
LIBS = libavformat libavcodec libavutil libswscale libswresample
ifeq ($(IIO),1)
LIBS += libiio
CPPFLAGS += -DFMATV_IIO
endif
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(LIBS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(LIBS)) -lm
CFLAGS ?= -O3
CFLAGS += -std=c11 -Wall -Wextra -Werror

$(B)/fmatv: fmatv.c media.c media.h
	mkdir -p $(B)
	$(CC) $(CPPFLAGS) $(CFLAGS) fmatv.c media.c $(LDFLAGS) $(LDLIBS) -o $@

test: $(B)/fmatv
	python3 tests/test_roundtrip.py $(B)/fmatv

.PHONY: test
