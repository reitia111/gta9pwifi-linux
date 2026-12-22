# SPDX-License-Identifier: GPL-2.0
# Out-of-tree build for the ChipOne ICNL9922C TDDI touchscreen driver.
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules
clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

obj-m += chipone_tddi.o
chipone_tddi-y := cts_driver.o cts_platform.o cts_core.o cts_firmware.o \
                  cts_oem.o cts_sysfs.o cts_charger_detect.o \
                  cts_earjack_detect.o cts_spi_flash.o cts_sfctrlv2.o \
                  cts_strerror.o cts_tcs.o cts_test.o cts_tool.o

# The tablet uses the ICNL9951R; select the driver's ICNL9951 support.
ccflags-y += -DCONFIG_CTS_IC_NAME_ICNL9951