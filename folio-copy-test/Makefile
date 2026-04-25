# SPDX-License-Identifier: GPL-2.0-only
#
# Out-of-tree build of the folio-copy A/B bench module.
#
# Usage:
#     make            # builds folio_copy_ab_bench.ko for $(uname -r)
#     sudo make load  # loads the resulting .ko
#     sudo make unload
#     make clean
#
# To build against a source tree other than /lib/modules/$(uname -r)/build,
# set KDIR:
#     make KDIR=/path/to/linux
#

obj-m := folio_copy_ab_bench.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

default:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

load:
	insmod ./folio_copy_ab_bench.ko

unload:
	rmmod folio_copy_ab_bench

.PHONY: default clean load unload
