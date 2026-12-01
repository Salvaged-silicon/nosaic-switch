# Out-of-tree build for fm6000_kdrv.ko.
#
# KDIR is set by the recipe's build.env to the staged linux-headers build tree
# ($(STAGING)/usr/lib/modules/<version>/build).  CROSS_COMPILE is passed on
# the command line by the NOSaic build system.
#
# `modules_install` writes into $(DESTDIR)/lib/modules/<version>/..., so
# the recipe uses install_args rather than a plain `make install`.

all:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) modules

install:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) \
		INSTALL_MOD_PATH="$(DESTDIR)" \
		INSTALL_MOD_DIR="kernel/drivers" \
		modules_install
	# Regenerate modules.dep so modprobe finds this module at runtime.
	# depmod -b sets the base directory; 6.12.105 is the kernel version.
	depmod -b "$(DESTDIR)" 6.12.105 2>/dev/null || true

clean:
	$(MAKE) -C "$(KDIR)" M=$(CURDIR) clean
