# SPDX-License-Identifier: GPL-2.0-only
#
# Out-of-tree build of the dma_bw_test kernel module.
#
# Usage:
#     make            # builds dma_bw_test.ko for $(uname -r)
#     sudo make load  # loads the resulting .ko
#     sudo make unload
#     make clean
#
# To build against a source tree other than /lib/modules/$(uname -r)/build,
# set KDIR:
#     make KDIR=/path/to/linux
#
# Feature autodetect:
#     Vinod Koul's dmaengine_prep_dma_memcpy_sg() series adds the
#     DMA_MEMCPY_SG capability and the matching prep helper.  If the
#     kernel-headers we are building against expose DMA_MEMCPY_SG in
#     <linux/dmaengine.h>, the module is built with -DDMA_BW_HAVE_MEMCPY_SG
#     and sg_mode=2 is enabled at runtime.  Otherwise mode 2 returns
#     -EOPNOTSUPP cleanly and modes 0 / 1 still work everywhere.
#

obj-m := dma_bw_test.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

# Autodetect whether the kernel exposes DMA_MEMCPY_SG (Vinod's series).
HAVE_MEMCPY_SG := $(shell grep -q '\bDMA_MEMCPY_SG\b' \
	$(KDIR)/include/linux/dmaengine.h 2>/dev/null && echo 1)
ifeq ($(HAVE_MEMCPY_SG),1)
ccflags-y += -DDMA_BW_HAVE_MEMCPY_SG
endif

default:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

load:
	insmod ./dma_bw_test.ko

unload:
	rmmod dma_bw_test

.PHONY: default clean load unload
