# nosd-xcat -- Prestera xCat datapath, for the Juniper EX2200-C-12T-2G.
#
# No vendor SDK: the chip-level work is in the kernel module xcat_kdrv
# (kmod/xcat), and this links against libc alone. xcat_uapi.h is a copy of the
# module's; the two must match, which the daemon checks at start.
#
# The recipe asks for `clean nosd-xcat strip` in one invocation and the package
# builder passes -j; those are a sequence.
.NOTPARALLEL:

CC      = $(CROSS_COMPILE)gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -Wno-unused-parameter
# From common, only what builds without the SDK: props.c, and lldp.c and
# rstp.c in their NO_BCM forms. tapbridge.c and the rest are built on bcm_*.
CFLAGS  += -I../common -DNOSAIC_LLDP_NO_BCM -DLLDP_PORT_MIN=0 -DNOSAIC_RSTP_NO_BCM
LDFLAGS ?=

OBJS = main.o sock.o route.o vlan.o counters.o ../common/props.o ../common/lldp.o ../common/rstp.o
LDLIBS += -lpthread

all: nosd-xcat

nosd-xcat: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

main.o: main.c xcat.h xcat_uapi.h ../common/props.h ../common/rstp.h
sock.o: sock.c xcat.h ../common/rstp.h
route.o: route.c xcat.h
vlan.o: vlan.c xcat.h xcat_uapi.h ../common/rstp.h
counters.o: counters.c xcat.h
../common/props.o: ../common/props.c ../common/props.h
../common/lldp.o: ../common/lldp.c ../common/lldp.h
../common/rstp.o: ../common/rstp.c ../common/rstp.h

strip: nosd-xcat
	$(CROSS_COMPILE)strip -s nosd-xcat

clean:
	rm -f *.o ../common/props.o ../common/lldp.o ../common/rstp.o nosd-xcat

.PHONY: all clean strip
