.. SPDX-License-Identifier: GPL-2.0+

Zeratul fast boot
=================

Zeratul is Ingenic's firmware layout for battery-powered cameras and doorbells
built on the T23, T30 and T31 SoCs. Such a device is powered off until a button
or a motion sensor wakes it, so what counts is the time from power-on to the
first correctly exposed picture. The layout serves that in two ways: the
first-stage loader starts Linux itself, and a small RISC-V core in the SoC
programs the image sensor and settles exposure and white balance while Linux is
still booting.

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

Tag CRC
~~~~~~~

Vendor tags carry no checksum of their own. A tag may add one in a segment
of its own, which vendor loaders pass over like any segment they do not
know:

=========  ======  ==========================================================
Offset     Size    Content
=========  ======  ==========================================================
0          4       magic ``TCRC`` (0x43524354, little-endian like the others)
4          4       CRC-32, little-endian
8          4088    padding (0xff)
=========  ======  ==========================================================

The CRC-32 is that of zlib's ``crc32()`` and U-Boot's ``crc32()``: over the
whole segment area (64, 80 or 96 KiB, from the head to the end marker), 4 KiB
segment by segment, leaving out every segment that starts with ``TCRC``. A
copy of the segment may therefore sit in the backup half as well. The first
one, in the order of the area, holds the CRC that counts. In Python::

    crc = 0
    for offs in range(0, area, 4096):
        seg = tag[offs:offs + 4096]
        if offs and seg[:4] == b"TCRC":
            continue
        crc = zlib.crc32(seg, crc)

With CONFIG_ZRT_TAG_CRC (CONFIG_SPL_ZRT_TAG_CRC in SPL) the parser checks it
and fails the tag with -EBADMSG on a mismatch; a tag without the segment is
taken as before. A tag tool that writes the segment has to write it again
whenever it changes the tag. The check covers the segment area only, not the
firmware and the settings after it. It costs one CRC-32 over 60 KiB (one
sensor) per read of the tag; the SPL loader reads the tag again in a safer
way when it fails, and boots U-Boot when it keeps failing.

The kernel is a legacy uImage. The root filesystem is a compressed cpio
archive that the loader unpacks and passes to the kernel as ``rd_start`` and
``rd_size``. T31 systems compress both with LZO, T30 systems the root
filesystem only. T23 systems use JZLZMA, a
bit-packed LZMA variant that only the SoC's hardware decompressor reads; its
kernels carry the uImage compression ID that otherwise means LZ4.

The layout of the SENS and ATAB segments changed between releases of the T23
vendor SDK. The formats of the 2024 and 2025 SDKs name themselves with a
version string ("V1.0.0", "V4.0.0") in the head segment and are supported.
Tags without a known version string are booted without the fast start.

The tags of the T32, T33 and T32 Pro (vendor SDK 2.x, "V1.0.0" too) have a
layout of their own: a 256-byte header at the tag's head, under a CRC-32,
gives the offsets of the segments, which then sit at fixed places in a 64 KiB
area whose second half is the backup. Up to four sensors are chained inside
one SENS and one ATAB segment, the boot info segment names the images per
flash (``SFC0:kernel=... rootfs=...;SFC1:...``, the first section being the
boot flash's), and the sensor settings and RISC-V firmware follow the area
LZMA-packed. With CONFIG_ZRT_TAG_INFO (CONFIG_SPL_ZRT_TAG_INFO in SPL) the
parser takes a tag whose header has a good CRC in this layout and any other
in the one above; no loader uses it yet.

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

The T30 has no RISC-V core, and its tags no exposure tables. Its fast start
reads the light sensor, leaves the level in mV in the last word of RAM below
64 MiB (0x83fffffc), where the vendor ISP driver reads it, then powers and
clocks the sensor and writes its register list. Its command line carries
``rd_start`` and ``rd_size`` only.

The T30 has no LZMA engine either: its loader unpacks LZO, gzip and, with
the generic decoder, LZMA kernels. With CONFIG_SPL_LEGACY_IMAGE_CRC_CHECK
the loader checks the kernel's header and data CRCs first and takes a kernel
that fails them for a bad slot. The T30 defconfigs set it, the others do not.
A tag may name no root filesystem (``rootfs=0@0``) when the kernel mounts
one from flash; the command line then has no ``rd_start`` and ``rd_size``.

The T30 SPL runs with a write-through cache, which leaves reading and
unpacking the system CPU bound at about 7 MB/s;
CONFIG_XBURST_ZRT_UNPACK_WRITEBACK switches to write-back while the tag, the
kernel and the ramdisk are read, checked and unpacked, and ends each such
window with ``flush_dcache_all()`` and ``invalidate_icache_all()``. The T30
``flush_cache()`` takes the same whole-cache index operations for large
ranges (the jump to Linux flushes the kernel image). A falcon boot hands
Linux a cached KSEG0: on the way to Linux the SPL calls
``spl_board_prepare_for_linux()``, whose SoC hook marks the Linux boot, then
``spl_board_prepare_for_boot()``, which flushes the caches and sets K0 to
write-back instead of the uncached K0 U-Boot proper needs, and
``jump_to_image_linux()``. Linux 3.10 applies ``cca=`` only at the end of
setup_arch, and entered uncached it clears its BSS and builds its memory map
at about 5 MB/s.

A falcon boot never reaches U-Boot proper. The T30 clock driver starts the
VPLL and the EPLL, which the Linux 3.10 clock tree needs for the image
sensor clock, when it probes in the SPL, and waits 10 ms at most for each to
lock. GPIO levels that U-Boot proper would set from ``gpio_default`` in its
environment go into the board's device tree as ``gpio-hog`` nodes tagged
``bootph-pre-ram``, which an SPL with CONFIG_SPL_GPIO_HOG sets when the driver
model starts.

The ramdisk has no checksum of its own, but lzop stores an Adler-32 of every
block: with CONFIG_SPL_LZO_CHECKSUM lzop_decompress() checks them while it
unpacks (archives made with ``lzop --crc32`` and JZLZMA ramdisks pass
unchecked). The tag has none
either, unless it carries the TCRC segment described above.

A failed read or check is retried in a safer way through the SPI uclass,
each step once: SPI NOR that reads on two or four data lines is probed
again with SPI_RX_DUAL and SPI_RX_QUAD cleared in its platform data, so
spi-nor picks a read on one line (this needs CONFIG_SPL_DM_DEVICE_REMOVE);
then the flash's ``max_hz`` is halved from the speed in use, which the
uclass sets at the next bus claim. Then the second slot is tried.
Only errors that a different read can fix are retried (a read error or
timeout, a bad checksum, magic or size); a slot without a kernel or with a
compression the SPL cannot unpack goes straight on to the second slot.

CONFIG_XBURST_T30_CONSOLE_UART0 sends the TPL and early SPL output to UART0
(PB19/PB22) instead of UART1, a debug aid for boards whose UART1 is not
reachable; the DM console stays on UART1.

Device tree
-----------

The fast start is a device, ``ingenic,t31-zeratul``, ``ingenic,t30-zeratul``
or ``ingenic,t23-zeratul``
(doc/device-tree-bindings/misc/ingenic,zeratul.yaml). Its node says what the
board has around the sensor: the sensor clock and its pins, the ADC channel of
the light sensor, the LED's PWM, and the sensor's power and reset GPIOs for
tags that do not describe the power-up themselves. The tag names everything
else by number: the sensor's I2C bus, found through the ``i2cN`` aliases, and
the GPIOs of the LEDs and the IR-cut filter.

The ISVP boards' side of it is in ``arch/mips/dts/t31-isvp-zrt.dtsi``,
``t30-isvp-zrt.dtsi`` and ``t23-isvp-zrt.dtsi``, which the Zeratul
defconfigs append to the board's device tree with
CONFIG_DEVICE_TREE_INCLUDES. A board that differs gets a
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

* A board asks for reads on two or four data lines only where they have
  been seen to work. When they fail, the falcon boot's checks fail and the
  loader reads again on one line (with CONFIG_SPL_DM_DEVICE_REMOVE), but the
  SPL's plain U-Boot load and U-Boot itself read as the device tree says.
* On the T30 the SPL sets the SFC up at the vendor clock before the driver
  model starts; with the clock driver in the SPL (CONFIG_SPL_CLK), the SFC
  driver then sets twice ``spi-max-frequency`` as its input clock, the
  nearest step of the divider. The clock driver divides the MPLL, or the
  PLL that ``assigned-clock-parents`` gives the SFC clock in the board's
  device tree. From an input clock of 100 MHz on it samples half a cycle
  late, as the vendor's kernel does. ``t30-isvp-sfc-quad.dtsi`` asks for
  quad reads on boards with all six SFC pins wired; their defconfig wants
  CONFIG_SPL_DM_DEVICE_REMOVE for the retry on one line. The ABUS PPIC90520
  (``t30n-abus-ppic90520.dts``) reads on four lines at 64.3 MHz: the
  APLL's 900 MHz / 7 = 128.6 MHz input, the source its boot ROM leaves.

Building
--------

These defconfigs build Zeratul images:

=========================  ==========  ==========
Defconfig                  Boot flash  Tag offset
=========================  ==========  ==========
``isvp_t31l_zrt``          SPI NOR     0x80000
``isvp_t31x_zrt``          SPI NOR     0x80000
``isvp_t23zn_zrt``         SPI NOR     0x80000
``isvp_t30n_zrt``          SPI NOR     0x40000
``isvp_t30n_zrt320``       SPI NOR     0x40000
``isvp_t30n_abus_zrt320``  SPI NOR     0x40000
``isvp_t31x_zrt_nand``     SPI NAND    0x100000
``isvp_t23zn_zrt_nand``    SPI NAND    0x100000
=========================  ==========  ==========

The tag offset is CONFIG_XBURST_ZRT_TAG_OFFSET.

On SPI NOR the flash layout is:

==========  ======  ====================================================
Offset      Size    Content
==========  ======  ====================================================
0x000000    448 K   TPL, SPL and U-Boot (``u-boot-with-tpl-lzma.bin``)
0x070000    64 K    U-Boot environment
0x080000    352 K   tag
==========  ======  ====================================================

The T30 defconfigs keep the tag where vendor and Thingino firmware have it,
at 0x40000, with a smaller U-Boot. ``isvp_t30n_zrt`` fits the 192 KiB boot
partition:

==========  ======  =====================================================
Offset      Size    Content
==========  ======  =====================================================
0x000000    192 K   TPL, SPL and U-Boot, which starts at 0x1a000
0x030000    32 K    U-Boot environment
0x040000    64 K    tag
==========  ======  =====================================================

``isvp_t30n_zrt320`` has the fast start and needs a 320 KiB boot partition:

==========  ======  =====================================================
Offset      Size    Content
==========  ======  =====================================================
0x000000    256 K   TPL, SPL and U-Boot, which starts at 0x24000
0x040000    64 K    tag
0x050000    64 K    U-Boot environment
==========  ======  =====================================================

The fast start's SPL does not fit the 192 KiB boot partition with U-Boot.

``isvp_t30n_abus_zrt320`` builds the ABUS PPIC90520 from its own device tree
in the same layout, which its Thingino firmware uses, but without the fast
start: its tags have no sensor segment, and its IMX307 is on MIPI CSI. Its
flash reads on four lines at 64.3 MHz, and GPIO hogs set its IR-cut and LED
pins in the SPL.

On SPI NAND the loader has the first megabyte and the tag follows it, where
vendor firmware has it too. The U-Boot environment is a UBI volume. Everything
is read with bad blocks skipped: a block that carries a bad-block marker is
passed over and the data continues in the next one, so the images have to be
written the same way.

The kernel and root filesystem go wherever the tag's BTIF segment says. The
SPL of these builds is linked high in RAM (CONFIG_SPL_TEXT_BASE), clear of the
kernel's load address and of the unpacked root filesystem.

Mainline outlook
----------------

The tag, its loader and its checks are there to boot vendor and Thingino
firmware in their own layout. A board free to choose its layout gets the
same falcon boot from mainline code: a FIT image with the kernel, the
ramdisk and their hashes, loaded by the SPL with CONFIG_SPL_OS_BOOT
(:doc:`../../develop/falcon`), and the flash speed and bus width from the
device tree as above.
