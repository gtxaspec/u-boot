.. SPDX-License-Identifier: GPL-2.0+

.. index::
   single: zrt (command)

zrt command
===========

Synopsis
--------

::

    zrt info
    zrt boot [1|2]

Description
-----------

The *zrt* command works with the tag partition of Ingenic Zeratul firmware
(see :doc:`../../board/ingenic/zeratul`). The tag is read from the boot flash,
SPI NOR or SPI NAND, at CONFIG_XBURST_ZRT_TAG_OFFSET.

zrt info
    shows what the tag says about booting: the size of its segment area, which
    segments were taken from their backup copy, the kernel command line, the
    vendor environment string and the flash extents of the kernel and root
    filesystem slots.

zrt boot
    boots the system that the tag describes. The root filesystem is read and
    unpacked to CONFIG_XBURST_ZRT_RAMDISK_ADDR, the kernel uImage is read, the
    command line is built from the tag and the kernel is started as *bootm*
    would start it. With CONFIG_XBURST_ZRT_FAST_START the image sensor and the
    RISC-V firmware are started first.

    Without an argument slot 1 is tried and, if it cannot be loaded, slot 2.
    The argument selects one slot.

Example
-------

::

    => zrt info
    area:    64 KiB, backup segments in use: 0x0
    sensors: 1
    cmdline: console=ttyS1,115200n8 mem=30M@0x0 rmem=28M@0x1E00000 root=/dev/ram0 rw rdinit=/linuxrc
    env:     senv;[HW];init_vw=1920;init_vh=1080;nrvbs=2;mode=0;debug=0;eenv;
    kernel:  0x500000 @ 0x98000
    rootfs:  0x300000 @ 0x598000
    => zrt boot
    ## Booting kernel from Legacy Image at 8000ffc0 ...
       Image Name:   Linux-3.10.14-Archon
       Image Type:   MIPS Linux Kernel Image (uncompressed)
       Data Size:    5258064 Bytes = 5 MiB
       Load Address: 80010000
       Entry Point:  8038dab0
       Verifying Checksum ... OK
       XIP Kernel Image to 80010000

    Starting kernel ...

Configuration
-------------

The command is only available if CONFIG_CMD_ZRT=y.

Return value
------------

*zrt info* sets the return value $? to 0 (true) if the tag could be read and
parsed, else to 1 (false).

*zrt boot* does not return when the system starts. If it cannot be loaded the
return value $? is 1 (false).
