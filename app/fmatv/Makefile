# fmatv: analogue FM-TV (FM ATV) transmitter / receiver.
#
#   Zynq (Buildroot SDK):  . <sdk>/host/environment-setup && make
#   This computer (test):  make HOST=1          (no libiio: IQ goes to / comes from cs16 files, see test/selftest.sh)
#   With libiio on host:   make HOST=1 IIO=1
HOST ?=
ifeq ($(HOST),1)
  ARCH_FLAGS ?= -march=native
  IIO ?= 0
else
  ARCH_FLAGS ?= -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -funsafe-math-optimizations
  IIO ?= 1
endif
CC ?= $(CROSS_COMPILE)gcc

CFLAGS_ALL := -std=gnu11 -O3 -DNDEBUG -Wall $(ARCH_FLAGS) $(if $(filter 1,$(IIO)),-DFMATV_IIO) $(CFLAGS)

fmatv: fmatv.c
	$(CC) $(CFLAGS_ALL) -o $@ $< -lm -lpthread $(if $(filter 1,$(IIO)),-liio) $(LDFLAGS)

clean:
	rm -f fmatv

.PHONY: clean
