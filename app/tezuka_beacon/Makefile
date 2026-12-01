# tezuka_beacon -- beacon transmitter (cross-compiled by Buildroot)
CC ?= $(CROSS_COMPILE)gcc
CFLAGS ?= -O2
CFLAGS += -Wall -std=gnu11 -I.
LDLIBS += -liio -lm

FT8 = third_party/ft8/constants.c third_party/ft8/crc.c third_party/ft8/encode.c \
      third_party/ft8/message.c third_party/ft8/text.c
Q65 = third_party/q65/qracodes.c third_party/q65/npfwht.c third_party/q65/pdmath.c \
      third_party/q65/qra15_65_64_irr_e23.c
SRCS = main.c src.c modes.c card.c tv.c iio_tx.c q65enc.c $(FT8) $(Q65)
OBJS = $(SRCS:.c=.o)

all: tezuka_beacon

tezuka_beacon: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c beacon.h
	$(CC) $(CFLAGS) -c -o $@ $<

third_party/%.o: third_party/%.c
	$(CC) $(CFLAGS) -w -c -o $@ $<

clean:
	rm -f tezuka_beacon $(OBJS)

.PHONY: all clean
