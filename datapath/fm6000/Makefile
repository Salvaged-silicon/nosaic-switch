# nosd-fm6000, and the probe tool that comes with it.
#
# The simplest datapath makefile in this tree, and for a good reason: there is
# no SDK. Every other ASIC here links against openbcm -- 874 MB of static
# archives that have to be staged before anything compiles -- and this one
# links against libc and libpthread. A contributor with no vendor tree at all
# can build this in full, which is not true of any other board.
#
# CROSS_COMPILE is honoured because the package builder passes it, and ignoring
# it is not a harmless default: it silently produces a binary linked against the
# build container's glibc rather than the one the image ships, which builds
# cleanly, packages cleanly, and fails on the switch with a symbol version error
# that names neither cause.
#
# The recipe asks for `clean build strip` in one invocation and the package
# builder passes -j. Those are a sequence, not independent goals: run in
# parallel, clean deletes a binary another target has just decided is up to
# date, and strip then fails on a file that is not there.
.NOTPARALLEL:

CC      = $(CROSS_COMPILE)gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -Wno-unused-parameter
# Shared with the other ASIC datapaths: MMIO ordering that differs per host
# architecture and has no business being written twice. Only mmio.h, props.c
# and portmode.c in there are chip-agnostic -- tapbridge.c, query.c, l3sync.c
# and acl.c are all built on bcm_* calls and do not apply to this chip.
CFLAGS  += -I../common
CFLAGS  += -DNOSAIC_QUERY_DRIVER=\"fm6000\"
# The capture oracle: a diagnostic nosd that can play the generated vendor
# captures (player*_eos.h, not committed) for an A/B boot. Never shipped.
ifeq ($(CAPTURE_ORACLE),1)
CFLAGS  += -DFM_CAPTURE_ORACLE
endif
LDLIBS  += -lpthread

COMMON_OBJS       = pci.o sbus.o spico.o serdes.o bist.o saf.o esched.o ssched.o cmwm.o cmrest.o parser.o lbs.o mrl.o crm.o memfill.o
DAEMON_OBJS       = main.o boot.o pcie_init.o sock.o glort.o l2f.o ffu.o dma.o tap.o routed.o vlan.o replay.o vidtab.o tables.o porttab.o ucode.o inert.o mod.o dmask.o mapper.o l3ar.o l2ar.o ffu_own.o aging.o fdb.o esched_own.o qos_own.o mtu.o glob_own.o sram.o sram_tab.o ring_own.o boot_own.o $(COMMON_OBJS)
PROBE_OBJS        = probe.o boot.o pcie_init.o $(COMMON_OBJS)
MEMFILL_OBJS      = memfill_main.o boot.o pcie_init.o $(COMMON_OBJS)
PCIE_INIT_OBJS    = pcie_init_main.o pcie_init.o boot.o $(COMMON_OBJS)
ESCHED_INIT_OBJS  = esched_init_main.o boot.o pcie_init.o $(COMMON_OBJS)
SI5338_OBJS       = si5338_main.o

all: nosd-fm6000 fm6000-probe fm6000-memfill fm6000-pcie-init fm6000-esched-init fm6000-si5338

nosd-fm6000: $(DAEMON_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(DAEMON_OBJS) $(LDLIBS)

# A separate binary on purpose. At the point where somebody needs to look at
# this chip, the daemon is very likely the thing that is wrong -- so the tool
# for looking at it must not be part of the daemon.
fm6000-probe: $(PROBE_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(PROBE_OBJS) $(LDLIBS)

# Standalone memory-fill tool: initialises all 134 ECC-protected SRAM banks
# in the correct order. Run between --boot and --ssched.
fm6000-memfill: $(MEMFILL_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(MEMFILL_OBJS) $(LDLIBS)

main.o: main.c pci.h regs.h boot.h sock.h dma.h ffu.h glort.h l2f.h lbs.h tap.h portmap.h routed.h vlan.h replay.h
glort.o: glort.c glort.h pci.h
ffu.o: ffu.c ffu.h pci.h
l2f.o: l2f.c l2f.h pci.h
dma.o: dma.c dma.h pci.h regs.h
tap.o: tap.c tap.h
routed.o: routed.c routed.h l2ar.h l3ar.h replay.h portmap.h pci.h
replay.o: replay.c replay.h glob_own.h saf.h lbs.h cmrest.h cmwm.h parser.h vidtab.h tables.h porttab.h routed.h ucode.h inert.h mod.h dmask.h mapper.h l3ar.h l2ar.h pci.h
vidtab.o: vidtab.c vidtab.h pci.h
tables.o: tables.c tables.h portmap.h pci.h
porttab.o: porttab.c porttab.h portmap.h pci.h
mod.o: mod.c mod.h pci.h
dmask.o: dmask.c dmask.h portmap.h pci.h
mapper.o: mapper.c mapper.h pci.h
l3ar.o: l3ar.c l3ar.h pci.h
ffu_own.o: ffu_own.c ffu_own.h pci.h
aging.o: aging.c aging.h pci.h
fdb.o: fdb.c fdb.h pci.h portmap.h
esched_own.o: esched_own.c esched_own.h pci.h
qos_own.o: qos_own.c qos_own.h pci.h
boot_own.o: boot_own.c boot_own.h boot.h pci.h regs.h
ring_own.o: ring_own.c ring_own.h regs.h ssched.h
sram.o: sram.c sram.h pci.h regs.h
sram_tab.o: sram_tab.c sram.h
glob_own.o: glob_own.c glob_own.h pci.h
mtu.o: mtu.c mtu.h l3ar.h pci.h regs.h serdes.h
l2ar.o: l2ar.c l2ar.h l3ar.h pci.h
ucode.o: ucode.c ucode.h portmap.h pci.h
inert.o: inert.c inert.h pci.h
vlan.o: vlan.c vlan.h routed.h portmap.h pci.h
pci.o:  pci.c pci.h regs.h ../common/mmio.h
boot.o: boot.c boot.h memfill.h pci.h pcie_init.h regs.h
sock.o: sock.c sock.h pci.h regs.h
sbus.o: sbus.c sbus.h pci.h regs.h
spico.o: spico.c spico.h sbus.h pci.h
serdes.o: serdes.c serdes.h sbus.h pci.h regs.h
bist.o: bist.c bist.h pci.h regs.h
saf.o:  saf.c saf.h portmap.h pci.h regs.h
esched.o: esched.c esched.h portmap.h pci.h regs.h
cmwm.o: cmwm.c cmwm.h portmap.h pci.h regs.h
cmrest.o: cmrest.c cmrest.h portmap.h pci.h regs.h
parser.o: parser.c parser.h portmap.h pci.h regs.h
lbs.o: lbs.c lbs.h portmap.h pci.h regs.h
mrl.o: mrl.c mrl.h pci.h regs.h
crm.o: crm.c crm.h pci.h regs.h
ssched.o: ssched.c ssched.h sbus.h spico.h pci.h regs.h boot.h crm.h esched.h
probe.o: probe.c serdes.h bist.h saf.h esched.h ssched.h cmwm.h cmrest.h parser.h lbs.h mrl.h crm.h pci.h regs.h boot.h

# Stripping is a separate target rather than -s at link time, so a debug build
# is one target away rather than a makefile edit. Unlike the Broadcom datapaths
# it is not a size emergency here -- there is no SDK to carry, and these are
# tens of kilobytes rather than hundreds of megabytes.
memfill.o: memfill.c memfill.h pci.h boot.h
memfill_main.o: memfill_main.c memfill.h pci.h boot.h

# Short-lived tool: configures FM6000 PCIe SerDes and enables the endpoint,
# then exits immediately so the daemon can restart and attach via resource0.
fm6000-pcie-init: $(PCIE_INIT_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(PCIE_INIT_OBJS) $(LDLIBS)

fm6000-esched-init: $(ESCHED_INIT_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(ESCHED_INIT_OBJS) $(LDLIBS)

fm6000-si5338: $(SI5338_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(SI5338_OBJS) $(LDLIBS)

esched_init_main.o: esched_init_main.c esched.h pci.h

si5338_main.o: si5338_main.c

pcie_init.o:      pcie_init.c pcie_init.h pci.h regs.h sbus.h
pcie_init_main.o: pcie_init_main.c pcie_init.h boot.h pci.h

strip: nosd-fm6000 fm6000-probe fm6000-memfill fm6000-pcie-init fm6000-esched-init fm6000-si5338
	$(CROSS_COMPILE)strip nosd-fm6000 fm6000-probe fm6000-memfill fm6000-pcie-init fm6000-esched-init fm6000-si5338
	@echo "    nosd-fm6000 $$(stat -c%s nosd-fm6000) bytes, fm6000-probe $$(stat -c%s fm6000-probe) bytes, fm6000-memfill $$(stat -c%s fm6000-memfill) bytes, fm6000-pcie-init $$(stat -c%s fm6000-pcie-init) bytes, fm6000-esched-init $$(stat -c%s fm6000-esched-init) bytes, fm6000-si5338 $$(stat -c%s fm6000-si5338) bytes"

# Tests run on the build host, not the switch. Everything here that can be
# checked without a chip should be, because the alternative is checking it on
# a switch that goes off the bus when it disagrees with you.
TESTS = esched-test parser-test lbs-test epl-test mrl-test vlan-test fib-test replay-test ucode-test mod-test mapper-test ffu-own-test aging-test fdb-test esched-own-test mtu-test

esched-test: esched_test.c esched.c esched.h portmap.h pci.h regs.h
	$(CC) $(CFLAGS) -DFM6000_SKIP_PCIE_INLINE -o $@ esched_test.c esched.c

parser-test: parser_test.c parser.c parser.h portmap.h pci.h regs.h
	$(CC) $(CFLAGS) -o $@ parser_test.c parser.c

lbs-test: lbs_test.c lbs.c lbs.h portmap.h pci.h regs.h
	$(CC) $(CFLAGS) -o $@ lbs_test.c lbs.c

epl-test: epl_test.c regs.h
	$(CC) $(CFLAGS) -o $@ epl_test.c

replay-test: replay_test.c replay.c replay.h
	$(CC) $(CFLAGS) -o $@ replay_test.c

fib-test: fib_test.c routed.c routed.h l2ar.c l2ar.h pci.h
	$(CC) $(CFLAGS) -o $@ fib_test.c routed.c l2ar.c -lpthread

vlan-test: vlan_test.c vlan.c vlan.h routed.c routed.h l2ar.c l2ar.h portmap.h pci.h
	$(CC) $(CFLAGS) -o $@ vlan_test.c vlan.c routed.c l2ar.c -lpthread

ucode-test: ucode_test.c ucode.c ucode.h portmap.h pci.h
	$(CC) $(CFLAGS) -o $@ ucode_test.c ucode.c

esched-own-test: esched_own_test.c esched_own.c esched_own.h pci.h
	$(CC) $(CFLAGS) -o $@ esched_own_test.c esched_own.c

fdb-test: fdb_test.c fdb.c fdb.h pci.h portmap.h
	$(CC) $(CFLAGS) -o $@ fdb_test.c fdb.c

mtu-test: mtu_test.c mtu.c mtu.h l3ar.h pci.h
	$(CC) $(CFLAGS) -o $@ mtu_test.c mtu.c -lpthread
aging-test: aging_test.c aging.c aging.h pci.h
	$(CC) $(CFLAGS) -o $@ aging_test.c aging.c

ffu-own-test: ffu_own_test.c ffu_own.c ffu_own.h pci.h
	$(CC) $(CFLAGS) -o $@ ffu_own_test.c ffu_own.c

mod-test: mod_test.c mod.c mod.h pci.h
	$(CC) $(CFLAGS) -o $@ mod_test.c mod.c

l2ar-dump: l2ar_dump.c l2ar.c l2ar.h l3ar.h pci.h
	$(CC) $(CFLAGS) -o $@ l2ar_dump.c l2ar.c

l3ar-dump: l3ar_dump.c l3ar.c l3ar.h pci.h
	$(CC) $(CFLAGS) -o $@ l3ar_dump.c l3ar.c

mapper-test: mapper_test.c mapper.c mapper.h pci.h
	$(CC) $(CFLAGS) -o $@ mapper_test.c mapper.c

mrl-test: mrl_test.c mrl.c mrl.h pci.h regs.h
	$(CC) $(CFLAGS) -o $@ mrl_test.c mrl.c

test: $(TESTS)
	@for t in $(TESTS); do ./$$t || exit 1; done

clean:
	rm -f nosd-fm6000 fm6000-probe fm6000-memfill fm6000-pcie-init fm6000-esched-init fm6000-si5338 $(TESTS) *.o ../common/*.o

.PHONY: all clean strip test
