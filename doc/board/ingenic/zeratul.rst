.. SPDX-License-Identifier: GPL-2.0+

Zeratul fast boot
=================

Zeratul is Ingenic's firmware layout for battery-powered cameras and
doorbells built on the T23 and T31 SoCs. Such a device is powered off until a
button or a motion sensor wakes it, so what counts is the time from power-on to
the first correctly exposed picture. The layout serves that in two ways: the
first-stage loader starts Linux itself, and a small RISC-V core in the SoC
programs the image sensor and settles exposure and white balance while Linux
is still booting.

The tag partition
-----------------

Everything the loader needs is in a *tag* partition next to the bootloader. It
starts with a segment area of 64 KiB (80 KiB with two sensors, 96 KiB with
three), made of 4 KiB segments that each open with a four-character magic. The
segments of the first half are repeated in the second half as backup copies,
and the area ends with a marker word.

======  ===================================================================
Magic   Content
======  ===================================================================
SENS    sensor: master clock, pins, I2C address, register list
CMDL    kernel command line
ENVI    vendor environment string, appended to the command line
BTIF    flash extents: ``kernel=SIZE@OFFSET rootfs=SIZE@OFFSET``, and
        optionally ``kernel2=`` and ``rootfs2=`` for a second slot
ATAB    light sensor threshold, IR-cut and LED pins, start exposure tables
======  ===================================================================

The firmware for the RISC-V core and the sensor's image-tuning data follow the
segment area.

The kernel is a legacy uImage. The root filesystem is a compressed cpio
archive that the loader unpacks and passes to the kernel as ``rd_start`` and
``rd_size``. T31 systems compress both with LZO. T23 systems use JZLZMA, a
bit-packed LZMA variant that only the SoC's hardware decompressor reads; its
kernels carry the uImage compression ID that otherwise means LZ4.

The layout of the SENS and ATAB segments changed between releases of the T23
vendor SDK. The formats of the 2024 and 2025 SDKs name themselves with a
version string ("V1.0.0", "V4.0.0") in the head segment and are supported.
Tags without a known version string are booted without the fast start.

Two and three sensors
---------------------

T23 tags can describe up to three image sensors. The size of the segment
area tells how many:

=======  ============  ==========================  ======================
Sensors  Segment area  Sensor segments             Exposure tables
=======  ============  ==========================  ======================
1        64 KiB        SENS                        ATAB
2        80 KiB        SENS, SEN1                  ATAB, ATA1
3        96 KiB        SENS, SEN1, SEN2            ATAB, ATA1, ATA2
=======  ============  ==========================  ======================

One firmware serves all sensors, and each sensor has settings of its own
after it, so the tag grows: 544 KiB for two sensors. A tag for three has
everything after the segment area packed for the SoC's LZMA engine and stays
at 352 KiB.

The sensors share the clock, which the first one's segment sets, and the
light sensor. Each has its own I2C address, on either bus, its own power-up
sequence, LEDs, IR-cut filter and start exposure. The board has to make both
I2C buses available.

Booting
-------

``zrt boot`` (see :doc:`../../usage/cmd/zrt`) boots the tag's system from the
U-Boot prompt, from SPI NOR or SPI NAND.

With CONFIG_SPL_XBURST_ZRT the SPL does the same and never starts U-Boot
(:doc:`../../develop/falcon`). U-Boot is loaded as usual when the tag or the
images it names are unusable, or when the running system asked for it by
storing 0x1a1a in the CPM scratch register (CPSPR) before a reset.

With CONFIG_XBURST_ZRT_FAST_START the loader first powers and clocks the
sensor, reads the light sensor, selects day or night with a start exposure
from the tag's tables, switches the IR-cut filter and LEDs, and starts the
tag's firmware on the RISC-V core. A tag without firmware has the loader write
the sensor's register list itself. The kernel command line tells the vendor
ISP driver what was done.

T30
~~~

The T30 has no RISC-V core and no LZMA engine: the loader does the falcon
boot only, without the fast start, and unpacks LZO, gzip or (with the
generic decoder) LZMA kernels. A tag may list no ramdisk ("rootfs=0@0") when
the kernel mounts its root filesystem from flash.

A falcon boot never reaches U-Boot proper, which starts the VPLL and the
EPLL and applies ``gpio_default`` on the way to the kernel. The SPL does that
instead (CONFIG_XBURST_ZRT_T30_VPLL, CONFIG_XBURST_ZRT_T30_EPLL and
CONFIG_XBURST_ZRT_GPIO_DEFAULT): the Linux 3.10 clock tree of the T30 needs
both PLLs for the image sensor clock. The SPL waits 10 ms at most for each PLL
to lock and then goes on, so a wrong value fails in Linux and does not hang
the SPL.

The T30 SPL runs with a write-through cache. CONFIG_XBURST_ZRT_UNPACK_WRITEBACK
switches to write-back while the tag, the kernel and the ramdisk are read,
checked and unpacked; without it that work runs at about 7 MB/s. The T30
flush_cache() flushes the caches whole by index for large ranges (the jump
to Linux flushes the kernel image), and a falcon boot hands Linux a cached
KSEG0: Linux 3.10 applies ``cca=`` only at the end of setup_arch, and
entered uncached it clears its BSS and builds its memory map at ~5 MB/s.

The kernel's header and data CRCs are always checked, on every SoC. The
ramdisk has no checksum of its own; CONFIG_SPL_XBURST_ZRT_RAMDISK_CHECK
checks the Adler-32 of every lzop block after unpacking (archives made with
``lzop --crc32`` and JZLZMA ramdisks pass unchecked). The tag has no
checksum either: a bad read of it is only found when it no longer parses.

A failed read or check retries on one data line, then at the vendor flash
clock, then tries the second slot. Only errors that a different read can fix
are retried (a read error or timeout, a bad checksum, magic or size); a slot
without a kernel or with a compression the SPL cannot unpack goes straight
on to the second slot.

CONFIG_XBURST_T30_CONSOLE_UART0 sends the TPL and early SPL output to UART0
(PB19/PB22) instead of UART1, a debug aid for boards whose UART1 is not
reachable; the DM console stays on UART1.

Device tree
-----------

The fast start is a device, ``ingenic,t31-zeratul`` or ``ingenic,t23-zeratul``
(doc/device-tree-bindings/misc/ingenic,zeratul.yaml). Its node says what the
board has around the sensor: the sensor clock and its pins, the ADC channel of
the light sensor, the LED's PWM, and the sensor's power and reset GPIOs for
tags that do not describe the power-up themselves. The tag names everything
else by number: the sensor's I2C bus, found through the ``i2cN`` aliases, and
the GPIOs of the LEDs and the IR-cut filter.

The ISVP boards' side of it is in ``arch/mips/dts/t31-isvp-zrt.dtsi`` and
``t23-isvp-zrt.dtsi``, which the Zeratul defconfigs append to the board's
device tree with CONFIG_DEVICE_TREE_INCLUDES. A board that differs gets a
file of its own.

In SPL the fast start needs the clock, pin, GPIO and I2C drivers, and ADC and
PWM where the board has a light sensor or a dimmed LED, so these builds have
a larger SPL than the others: CONFIG_SPL_MAX_SIZE and the offset of U-Boot
after it are raised to match. The build fails when the SPL outgrows that
(CONFIG_SPL_SIZE_LIMIT, which follows CONFIG_SPL_MAX_SIZE); a build that
changes one in a configuration fragment has to set the other too.

On a T23 the firmware starts the ISP, and the ISP stalls the whole SoC unless
the VPU and IVDC clocks are open and the VPU clock has its rate. The
decompressor's node (``ingenic,t23-lzma``) carries that setup, so the fast
start brings the decompressor up before it releases the core, and a T23
fast-start build needs CONFIG_SPL_XBURST_LZMA whatever the root filesystem's
packing.

Flash speed
-----------

Most of the time before the kernel starts goes into reading the kernel and
the root filesystem, so the flash node is where a board's boot time is
decided:

* ``spi-max-frequency`` is the frequency of the flash's clock line. The SoC
  device trees ask for what the vendor's loaders run; a board whose flash and
  wiring allow more can raise it in its own file, on the controller and on
  the flash node.
* ``spi-rx-bus-width = <4>`` with the ``pins_sfc_quad`` pins reads on four
  data lines, as the vendor's Zeratul loaders do. It is not set anywhere yet:
  it has only been tested under emulation, and on the one camera it was
  tried on (a T23ZN) the SPL read garbage with it. On a board whose flash
  lines are wired (PA25/PA26 on a T31, PB15/PB16 on a T23) it is for the
  board's own file to add, once it has been seen to work there:

  .. code-block:: none

     &sfc {
             pinctrl-0 = <&pins_sfc &pins_sfc_quad>;

             flash@0 {
                     spi-rx-bus-width = <4>;
             };
     };

     &pins_sfc_quad { bootph-pre-ram; };

* On the T30 the SPL has no clock driver: CONFIG_XBURST_T30_SSI_RATE sets the
  SFC input clock (the line runs at half of it) instead of
  ``spi-max-frequency``. ``t30-isvp-sfc-quad.dtsi`` asks for quad reads on
  boards with all six SFC pins wired. Before the first read the loader
  compares 64 bytes read on four lines and on one, and stays on one line when
  they differ; after a read error it tries once more on one line and then at
  the vendor clock. The comparison finds lines that do not work at all, not
  marginal timing; that is left to the CRC checks.

Building
--------

These defconfigs build Zeratul images:

=======================  ==========  ==========
Defconfig                Boot flash  Tag offset
=======================  ==========  ==========
``isvp_t31l_zrt``        SPI NOR     0x80000
``isvp_t31x_zrt``        SPI NOR     0x80000
``isvp_t23zn_zrt``       SPI NOR     0x80000
``isvp_t31x_zrt_nand``   SPI NAND    0x100000
``isvp_t23zn_zrt_nand``  SPI NAND    0x100000
``isvp_t30n_zrt``        SPI NOR     0x40000
``isvp_t30n_zrt320``     SPI NOR     0x40000
=======================  ==========  ==========

The tag offset is CONFIG_XBURST_ZRT_TAG_OFFSET.

The T30 defconfigs follow the Thingino flash layout. ``isvp_t30n_zrt`` keeps
the 192 KiB boot partition (TPL, SPL and a slim U-Boot, environment at
0x30000, tag in the 64 KiB partition at 0x40000); ``isvp_t30n_zrt320`` uses a
320 KiB boot partition with the tag inside it at 0x40000 and the environment
at 0x50000.

On SPI NOR the flash layout is:

==========  ======  ====================================================
Offset      Size    Content
==========  ======  ====================================================
0x000000    448 K   TPL, SPL and U-Boot (``u-boot-with-tpl-lzma.bin``)
0x070000    64 K    U-Boot environment
0x080000    352 K   tag
==========  ======  ====================================================

On SPI NAND the loader has the first megabyte and the tag follows it, where
vendor firmware has it too. The U-Boot environment is a UBI volume. Everything
is read with bad blocks skipped: a block that carries a bad-block marker is
passed over and the data continues in the next one, so the images have to be
written the same way.

The kernel and root filesystem go wherever the tag's BTIF segment says. The
SPL of these builds is linked high in RAM (CONFIG_SPL_TEXT_BASE), clear of the
kernel's load address and of the unpacked root filesystem.
