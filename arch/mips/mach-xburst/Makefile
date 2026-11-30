# SPDX-License-Identifier: GPL-2.0+

extra-$(CONFIG_XPL_BUILD)	:= start.o

obj-y				+= cpu.o

# Shared cache-as-RAM TPL board_init_f for the capped SoCs (T10/T20/T21/T30);
# each SoC's t<soc>/tpl.c supplies the xburst_tpl_soc hook table. Only built in
# the TPL phase, which only those SoCs have (SUPPORT_TPL).
obj-$(CONFIG_TPL_BUILD)		+= tpl.o

# Shared bare-metal SD readers for the MSC (SD-card) TPL boot: the legacy
# Ingenic MSC interface (T10-T31) and the SDHCI blocks the T32 and T33 carry
# instead. Each SoC's t<soc>/tpl.c selects one through its msc_read hook and
# --gc-sections drops the other. Pulled in only by the MSC build
# (CONFIG_SPL_MMC) and only in the TPL phase.
ifeq ($(CONFIG_TPL_BUILD),y)
obj-$(CONFIG_SPL_MMC)		+= msc.o msc-sdhci.o
endif

# The single-stage T33 SPL reads U-Boot proper off the SD with the same reader.
ifeq ($(CONFIG_SPL_T33_MSC_BOOT),y)
obj-$(CONFIG_XPL_BUILD)		+= msc-sdhci.o
endif

ifeq ($(CONFIG_SPL_BUILD),y)
obj-$(CONFIG_XBURST2_L2_128K)	+= l2.o
endif

# The T23/T31 SPI-NAND reader, for the TPL (to fetch the SPL) and the SPL.
obj-$(CONFIG_XPL_BUILD)		+= $(if $(CONFIG_SPL_XBURST1_SFC_NAND_BOOT),sfc-nand.o)

# U-Boot proper only (these hook misc_init_r / board_late_init, not the SPL).
ifndef CONFIG_XPL_BUILD
obj-y				+= efuse.o
obj-$(CONFIG_SET_DFU_ALT_INFO)	+= dfu.o
obj-$(CONFIG_XBURST_MAC_FROM_EFUSE)	+= ethaddr.o
obj-$(CONFIG_XBURST_LZMA)	+= lzma.o
obj-$(CONFIG_XBURST_ZRT)		+= zrt-flash.o zrt-load.o
obj-$(CONFIG_XBURST_ZRT_FAST_START)	+= zrt-start.o
obj-$(CONFIG_CMD_ZRT)		+= cmd_zrt.o
endif

# Zeratul falcon mode: SPL proper only, the TPL just brings up DDR.
ifeq ($(CONFIG_SPL_BUILD),y)
obj-$(CONFIG_SPL_XBURST_LZMA)	+= lzma.o
obj-$(CONFIG_SPL_XBURST_ZRT)	+= zrt-flash.o zrt-load.o spl_zrt.o
obj-$(CONFIG_SPL_XBURST_ZRT_FAST_START)	+= zrt-start.o
endif

obj-$(CONFIG_SOC_A1)		+= a1/
obj-$(CONFIG_SOC_T10)		+= t10/
obj-$(CONFIG_SOC_T20)		+= t20/
obj-$(CONFIG_SOC_T21)		+= t21/
obj-$(CONFIG_SOC_T23)		+= t23/
obj-$(CONFIG_SOC_T30)		+= t30/
obj-$(CONFIG_SOC_T31)		+= t31/
obj-$(CONFIG_SOC_T32)		+= t32/
obj-$(CONFIG_SOC_T33)		+= t33/
obj-$(CONFIG_SOC_T40)		+= t40/
obj-$(CONFIG_SOC_T41)		+= t41/
