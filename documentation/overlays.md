# Emu68 overlays

## Introduction

Starting with Emu68 26.0 the use of cmdline.txt for adjusting Emu68 parameters
is obsolete. Instead, device tree overlays can be injected through config.txt into
the device tree visible and maintained by Emu68.

This change has several advantages over the previous use of cmdline.txt. First, the
command line text file had to be really a single line. The startup subsystem of RaspberryPi
is not capable of merging several lines together. Further, the overlay mechanism allows one
to selectively load the overlay objects (.dtbo files) depending on the Pi model or depenending
on other parameters such as e.g. GPIO configuration at the moment where start.elf is active.

## Loading overlays

Loading the overlays is simple. Just open the config.txt file (or any part of config which
gets included) and add following:

```
dtoverlay=overlay_file_name
```

where ```overlay_file_name``` stands for the overlay that should be loaded, **without the .dtbo
extension**. If there are some boot-time adjustable parameters for that overlay, you can append
them, comma-separated, right after the overlay file name. For example, if unicam overlay shall 
be loaded, enabled on boot and set to smooth pixel scaling mode and scanlines parameter set to 3,
 the proper line for loading it would be

```
dtoverlay=unicam,boot,smooth,sc=3
```

Another way to parametrize the overlay is to use the ``dtparam=`` entry in config.txt, followed with
the parameter that should be applied to the overlay. This entry does refer to **the last loaded** 
overlay file and can be repeated many times. Therefore, one could re-write the example above to 
following version:

```
dtoverlay=unicam
dtparam=boot
dtparam=smooth
dtparam=sc=3
```

Please remember, one ``dtoverlay=`` loads a single overlay object, only. If you want to load another
overlay, simple put an additional line in config.txt starting with ``dtoverlay=``.

## Main overlay and CM4 antenna option

During the boot process of the raspberry pi, the start.elf file applies one "silent" overlay to the
device tree, which adjusts some of the device tree entries based on the Pi model. This overlay has 
no name, but may be very important for CM4 users willing to work with the WiFi and external antenna.
This overlay is active before and other overlay file has been loaded, but can be re-referenced in the
config file at any time by using empty overlay name, as shown below:

```
dtoverlay=
```

Once this overlay is activated, CM4 users can enable the external antenna by applying the ``ant2`` parameter:

```
dtparam=ant2
```

## List of overlays and their parameters

Below you will find the list of the overlays and their parameters

### emu68.dtbo

Main overlay controlling behavior of Emu68 with following parameters:

| Parameter             | Description                                                                                   |
| --------------------- | --------------------------------------------------------------------------------------------- |
| ``no_fpu``            | Disables the FPU entirely. Every FPU instruction will throw an exception                      |
| ``interpreter``       | Enable interpreter which activates when instruction cache is disabled. Alias: ``INT``         |
| ``vbr_move``          | Requests 68040.library to move VBR to FAST memory                                             |
| ``z3_disable``        | Disables all virtual Zorro boards of Emu68, including the one with boot-time drivers          |
| ``m68k_jit_size=num`` | Size of the M68k JIT cache in MB, at least 4, rounded up to an even number, default is 64     |
| ``ppc_enable``        | Activates PPC JIT translator running in parallel on another AArch64 CPU core                  |
| ``ppc_jit_size=num``  | Size of the PPC JIT cache in MB, limits and default as above. Used only if PPC is enabled     |
| ``ICNT=num``          | Maximal number of m68k instructions per JIT block, 1 to 256, default is 256                   |
| ``CCRD=num``          | Maximal scan depth for CCR optimizer in instructions, 0 (off) to 31, default is 20            |
| ``IRNG=num``          | Maximal distance for branch inlining in bytes, 0 (off) to 65535, default is 8191              |
| ``SC``                | Slows down code running from CHIP memory by adding extra reads. Alias: ``chip_slowdown``      |
| ``SCS=num``           | Number of instructions skipped between two slowdowns, 0 (none) to 7, default is 1             |
| ``BW``                | CPU accesses to blitter registers will be held as long as blitter is active                   |
| ``DBF``               | Empty DBF loops in CHIP memory will be explicitly slowed down. Alias: ``dbf_slowdown``        |
| ``args=text``         | Stores ``text`` in the ``args`` property of the ``/emu68`` node. Emu68 itself does not use it |

Values outside of the allowed range are adjusted to the nearest valid one.

### m68k.dtbo

This overlay controls the M68k CPU with following parameters:

| Parameter        | Description                                                                               |
| ---------------- | ----------------------------------------------------------------------------------------- |
| ``mmu``          | Allows software to turn on the MMU of the 68040. Without it the MMU always stays off      |
| ``jit_size=num`` | Size of the M68k JIT cache in MB, the same as ``m68k_jit_size`` of emu68.dtbo             |

Example:

```
dtoverlay=m68k,mmu,jit_size=128
```

### ppc.dtbo

When loaded, this overlay activates the PPC JIT translator, exactly like the ``ppc_enable`` parameter of
emu68.dtbo does. It is sufficient to use one of them. It has the following parameter:

| Parameter        | Description                                                                               |
| ---------------- | ----------------------------------------------------------------------------------------- |
| ``jit_size=num`` | Size of the PPC JIT cache in MB, the same as ``ppc_jit_size`` of emu68.dtbo               |

If the size of a JIT cache is given twice, the overlay loaded last wins.

### diagnostic.dtbo

This overlay controls several diagnostic features of Emu68 with following parameters:

| Parameter                 | Description                                                                                    |
| ------------------------- | ---------------------------------------------------------------------------------------------- |
| ``buptest``               | Enables simplistic bus test of the pistorm. Overwrites the tested CHIP memory                  |
| ``bupiter=num``           | The integer ``num`` determines number of bus test loops to run, default is 5                   |
| ``bupsize=num``           | Number of kilobytes to test, starting from address 0, default is 256                           |
| ``membench``              | Enables small memory benchmark of the pistorm. Overwrites the tested CHIP memory               |
| ``membase=num``           | Reserved, has no effect yet. Reads start at address ``0x1000``, writes at address 0            |
| ``memsize=num``           | Block size in kilobytes where benchmarks shall run, default is 256                             |
| ``debug_not_implemented`` | When enabled, unimplemented instructions will be also reported over the debug interface        |
| ``debug``                 | Enables debug output of JIT translator. Use with care as it will generate really a lot of data |
| ``disassemble``           | Enables side-by-side debug output of M68k/PPC and translated AArch64 code                      |
| ``dump_dt``               | Writes whole device tree to the debug output on Emu68 start                                    |

The disassembler is included only if Emu68 was built with the ``ENABLE_DISASM`` option, which is disabled
by default. The bus test and memory benchmark are not implemented on Pi5.

### logger.dtbo

This overlay controls the serial debug output of Emu68 on Pi3 and Pi4 with following parameters:

| Parameter   | Description                                                                        |
| ----------- | ---------------------------------------------------------------------------------- |
| ``fast``    | Use fast synchronous serial protocol. Requires proper hardware such as e.g. FT232H |
| ``async``   | Write the log asynchronously from another CPU core, using a 2 MB ring buffer       |
| ``disable`` | Reserved, has no effect yet                                                        |

### logo.dtbo

This overlay selects the color theme of the boot logo:

| Parameter      | Description                                  |
| -------------- | -------------------------------------------- |
| ``color=name`` | Name of the color theme, default is ``gray`` |

Available themes are ``gray``, ``black``, ``purple``, ``clay``, ``regal``, ``reef``, ``orchid``, ``dune``,
``ember``, ``moss``, ``bone``, ``wb13``, ``wb20`` and ``wb20i``.

### pistorm.dtbo

This overlay is meant to control the PiStorm bus protocol. Its parameters are reserved for future use and have
no effect yet, PiStorm32-lite always uses the two-slot protocol:

| Parameter    | Description                                  |
| ------------ | -------------------------------------------- |
| ``one_slot`` | Reserved for selecting the one-slot protocol |
| ``two_slot`` | Reserved for selecting the two-slot protocol |

### slowram.dtbo

This overlay controls the "slow" memory regions. It has no effect unless at least one parameter is given:

| Parameter        | Description                                                                                  |
| ---------------- | -------------------------------------------------------------------------------------------- |
| ``enable_c0``    | Maps 512 KB of ARM memory at ``0xc00000 - 0xc7ffff``                                         |
| ``enable_c8``    | Maps 512 KB of ARM memory at ``0xc80000 - 0xcfffff``                                         |
| ``enable_d0``    | Maps 512 KB of ARM memory at ``0xd00000 - 0xd7ffff``                                         |
| ``slow_to_chip`` | Moves the 512 KB trapdoor expansion of A500 from ``0xc00000`` to CHIP memory at ``0x080000`` |

### swap_df0.dtbo

This overlay swaps the internal floppy drive DF0 with another one. Use only one of the parameters:

| Parameter    | Description        |
| ------------ | ------------------ |
| ``with_df1`` | Swaps DF0 with DF1 |
| ``with_df2`` | Swaps DF0 with DF2 |
| ``with_df3`` | Swaps DF0 with DF3 |

### noscsi.dtbo

This is a parameter-less overlay. When loaded, Emu68 will shadow IDE interface registers
effectively disallowing AmigaOS to detect any harddrive on the IDE bus. Useful if your
amiga tends to hang for a long time attempting to detect a non existing harddisk.

### softreset.dtbo

This is a parameter-less overlay. It selects what happens when the Amiga gets reset externally, e.g. with
Ctrl-Amiga-Amiga. Without the overlay the whole RaspberryPi is restarted. When loaded, only the M68k and PPC, the
peripherals of the RaspberryPi, the PiStorm firmware (PiStorm32-lite and PiStorm16) and the Amiga are reset, which is
much faster. If the M68k or PPC does not react to the reset, the whole RaspberryPi is restarted nevertheless.

The overlay has no effect on Pi5, which never restarts entirely on external reset.

### ntsc.dtbo

This is a parameter-less overlay. When loaded, Emu68 will attempt to convince AmigaOS, that 
it is running on a NTSC Amiga model.

### pal.dtbo

This is a parameter-less overlay. When loaded, Emu68 will attempt to convince AmigaOS, that 
it is running on a PAL Amiga model.

### z2ram.dtbo

This overlay allows to add Zorro II memory mapped to fast ARM memory to the Amiga. This memory
will be autodetected and configured by AmigaOS automatically. By default, 4 megabytes are mapped, 
but the amount can be controlled through an overlay parameter:

| Parameter    | Description                                                                       |
| ------------ | --------------------------------------------------------------------------------- |
| ``size=num`` | The integer ``num`` determines size of the Zorro II memory expansion in megabytes |

Allowed sizes are 1, 2, 4 and 8 megabytes. With any other value the memory expansion will be disabled.

### sdhc.dtbo

This overlay controls behavior of the ``brcm-sdhc.device`` driver used by Pi3 and PiZero2 models.
Without the overlay the driver is enabled on these models automatically. Loading the overlay enables the
driver regardless of the Pi model, unless ``disable`` is given. It controls the device driver through
following parameters:

| Parameter       | Description                                                                         |
| --------------- | ----------------------------------------------------------------------------------- |
| ``disable``     | Deactivates the device driver entirely                                              |
| ``low_speed``   | Disables high-speed (usually 50MHz) mode of operation                               |
| ``clock=num``   | Overclocks high-speed mode to ``num`` MHz, default is 50                            |
| ``verbose=num`` | Increases verbosity of the driver to ``num``, default is 0                          |
| ``rawputchar``  | Reserved, not evaluated by the driver embedded in Emu68 yet                         |
| ``unit0=``      | Makes the unit 0 hidden (``off``), read-only (``ro``, default) or writable (``rw``) |

**Warning:** Unit 0 represents the entire card, including its partition table and the boot partition.
Use ``unit0=rw`` with care.

### emmc.dtbo

This overlay controls behavior of the ``brcm-emmc.device`` driver used by Pi4, CM4 and Pi5 models.
Without the overlay the driver is enabled on these models automatically. Loading the overlay enables the
driver regardless of the Pi model, unless ``disable`` is given. It controls the device driver through
following parameters:

| Parameter       | Description                                                                         |
| --------------- | ----------------------------------------------------------------------------------- |
| ``disable``     | Deactivates the device driver entirely                                              |
| ``low_speed``   | Disables high-speed (usually 50MHz) mode of operation                               |
| ``clock=num``   | Overclocks high-speed mode to ``num`` MHz, default is 50                            |
| ``verbose=num`` | Increases verbosity of the driver to ``num``, default is 0                          |
| ``rawputchar``  | Additionally redirects the debug output to RawPutChar exec function                 |
| ``unit0=``      | Makes the unit 0 hidden (``off``), read-only (``ro``, default) or writable (``rw``) |
| ``irq``         | Enables using of IRQs by the driver                                                 |
| ``dma``         | Enables using of DMA by the driver, auto-enables IRQs too                           |

The warning about ``unit0=rw`` given for sdhc.dtbo applies here, too.

### videocore.dtbo

This overlay adjusts the memory reserved for the VideoCore P96 graphics driver:

| Parameter   | Description                                             |
| ----------- | ------------------------------------------------------- |
| ``mem=num`` | Size of the graphics memory in megabytes, default is 16 |

The minimum is 8 megabytes, larger values are rounded up to a multiple of 2 megabytes.

### cma.dtbo

This overlay reserves a contiguous block of uncached memory, which AmigaOS software can allocate from through
``cma.resource``. Without this overlay no memory is reserved.

| Parameter    | Description                                         |
| ------------ | --------------------------------------------------- |
| ``size=num`` | Size of the memory block in megabytes, default is 4 |

The size is rounded up to a multiple of 2 megabytes. Values of 1024 and above are treated as size in bytes.

### pcie.dtbo

This overlay adjusts the size of the PCIe memory window which is visible to the Amiga on models with
PCIe, such as Pi4 and CM4. It is not used on Pi5.

| Parameter           | Description                                                     |
| ------------------- | --------------------------------------------------------------- |
| ``window_size=num`` | Size of the PCIe window in megabytes, default and minimum is 64 |

The size is rounded up to a multiple of 2 megabytes. Values above 1024 are treated as size in bytes.

### vc5-hdmi.dtbo

This overlay is for Pi5 only. It selects the video mode of the first HDMI output instead of the one chosen by
the firmware:

| Parameter       | Description                                                     |
| --------------- | --------------------------------------------------------------- |
| ``width=num``   | Width of the screen in pixels                                   |
| ``height=num``  | Height of the screen in pixels                                  |
| ``refresh=num`` | Refresh rate in Hz, 50 or 60, default is 60                     |
| ``dvi=num``     | Set to 1 in order to use DVI mode instead of HDMI, default is 0 |

Supported resolutions are 640x480, 800x600, 1024x768, 1280x720, 1280x800, 1280x1024, 1360x768, 1366x768,
1440x900, 1600x900, 1680x1050, 1920x1080 and 1920x1200. If the resolution is not supported, the mode set by the
firmware is kept. With ``dvi=1`` and without ``width`` and ``height`` the firmware mode is kept too, but
switched to DVI.

### unicam.dtbo

This is the overlay to enable and control unicam interface which allows using either Framethrower
or C790 compatible HDMI to CSI converters. Please note that due to large number of parameters, this
overlay may eventually need the ``dtparam=`` entries. Following parameters are most important:

| Parameter   | Description                                                                                       |
| ----------- | ------------------------------------------------------------------------------------------------- |
| ``boot``    | Enable Framethrower/c790 on boot                                                                  |
| ``w=num``   | Limit visible width of the image to ``num`` pixels, default is 720                                |
| ``h=num``   | Limit visible height of the image to ``num`` pixels, default is 576                               |
| ``x=num``   | If visible image width is smaller than the full width, define horizontal offset to ``num`` pixels |
| ``y=num``   | If visible image height is smaller than the full height, define vertical offset to ``num`` pixels |
| ``asp=num`` | Correct aspect ratio of the image, 1000 is default, other values stretch the image                |
| ``smooth``  | Enable smooth upscaling of the image                                                              |
| ``int``     | Allow only integer upscaling (x1, x2, etc)                                                        |
| ``ph=num``  | Adjust phase parameter for upscaler with ``num`` between 0 and 255, default is 64                 |
| ``b=num``   | Adjust B parameter of Mitchell-Netravali upscaler with ``num`` between 0 and 1000, default is 200 |
| ``c=num``   | Adjust C parameter of Mitchell-Netravali upscaler with ``num`` between 0 and 1000, default is 400 |
| ``sc=num``  | Adjust Framethrower scanlines for non-laced modes, from 0 (strongest) to 4 (none, default)        |
| ``scl=num`` | Adjust Framethrower scanlines for laced modes, from 0 (strongest) to 4 (none, default)            |
| ``type=x``  | Allows to switch from default Framethrower mode (``ft``) to C790 mode (``c790``)                  |

The remaining parameters describe the signal received from the converter and usually do not need to be changed.
The ``type`` parameter sets ``bpp``, ``mode`` and ``order`` to matching values, so if you want to change any of
them, do it after ``type``:

| Parameter           | Description                                                                                               |
| ------------------- | --------------------------------------------------------------------------------------------------------- |
| ``full_width=num``  | Full width of the received image in pixels, default is 720                                                |
| ``full_height=num`` | Full height of the received image in pixels, default is 576                                               |
| ``bpp=num``         | Bits per pixel of the received image, 16 for Framethrower (default), 24 for C790                          |
| ``mode=num``        | CSI data type of the received image, 34 for Framethrower (default), 36 for C790                           |
| ``order=x``         | Order of color components, ``rgb`` (default) or ``bgr``                                                   |
| ``scaler=num``      | Scaler mode, default is 3                                                                                 |
| ``lanes=num``       | Number of CSI data lanes, default is 1. Not evaluated by the embedded unicam.resource                     |
| ``ftmode=x``        | Framethrower mode, ``a1000``, ``ocs`` (default) or ``ecs``. Not evaluated by the embedded unicam.resource |
