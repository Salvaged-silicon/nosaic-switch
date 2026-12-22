# Out-of-tree build for xcat_kdrv.ko, the GPL half of the EX2200's datapath.
#
# KDIR is set by the recipe's build.env to the staged linux-headers build tree
# ($(STAGING)/usr/lib/modules/<version>/build) and ARCH to the kernel's
# architecture; CROSS_COMPILE comes from the build system. KVER names the module directory depmod indexes; it
# defaults to the version of the tree in KDIR, which is the one that matters.
KVER ?= $(shell $(MAKE) -s -C "$(KDIR)" kernelrelease 2>/dev/null)

all:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) modules

install:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) \
		INSTALL_MOD_PATH="$(DESTDIR)" \
		INSTALL_MOD_DIR="kernel/drivers" \
		modules_install
	depmod -b "$(DESTDIR)" $(KVER) 2>/dev/null || true

clean:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) clean

.PHONY: all install clean
