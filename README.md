# c5-kernel (test)

A Linux kernel for the FlashForge Creator 5 / Creator 5 Pro, built from
Ingenic's X2600 SDK v5.0 (Linux 5.10.186, the same kernel version FlashForge's
is built from). It adds what FlashForge's kernel leaves out:

- **Swap:** `CONFIG_SWAP`, zram (compressed swap in RAM) and swap files.
- **Both NaN encodings:** `ieee754=relaxed` is built into the command line, so
  legacy-NaN and 2008-NaN programs both run. This replaces OpenCreator's
  `01-fixnan.sh`, which writes into kernel memory at an address that changes
  with each FlashForge kernel.
- **`/proc/config.gz`**, so its configuration can be read back.
- usb-serial and USB Ethernet built in (see
  [c5-usb-serial-modules](https://github.com/FlashForge-C5-Modding-Group/c5-usb-serial-modules)).
- **Boot messages on the touchscreen** (framebuffer console), when booted
  through `kexec/` (below).
- **Fewer USB interrupts:** the USB controller interrupts the CPU about 17,700
  times a second on a C5, on stock as well (start-of-frame, the camera, the
  ACE's USB serial adapter). A longer wait before retrying NAKed split bulk
  reads cuts about 1,500 of them; see patch 0004.
- Less debug overhead: `SCHED_DEBUG` and `DEBUG_NOTIFIERS` off. (Options that
  change structures FlashForge's modules use, `DEBUG_SPINLOCK` and
  `DETECT_HUNG_TASK`, stay.)

**Experimental.** It has been booted on a printer through `kexec/` (below),
not flashed. Flashing a kernel can leave the printer unable to boot;
the way back is Ingenic's USB flasher over the mainboard's ports.

## How it matches FlashForge's kernel

FlashForge's kernel has no embedded configuration, so this one was matched to
theirs (kernel package 2.0.7) by comparison:

- **Source:** SDK v5.0 (`ingenic-linux-kernel5.10-x2600-v5.0-20251115`) has
  Ingenic's own versions of what FlashForge's kernel has beyond the older
  v2.0 SDK: the newer USB controller driver (`dwc2`), USB PHY power-up, eMMC
  card detect, the RS485 transmit-enable timer in the serial driver (the VDS
  dryer's port), and GPIO drive strength, slew rate and Schmitt trigger.
- **Configuration:** Ingenic's `x2600_module_base_linux_mmc0_defconfig` plus
  `config/*.fragment`. `config/stock.fragment` adds what FlashForge's kernel
  has built in beyond the defconfig (ext4, overlayfs, FUSE, exFAT, NTFS,
  codepages, EHCI/OHCI, CAN, virtio, the watchdog and more), found by
  comparing the functions in its symbol table with this build's `System.map`.
- **Device tree:** `dts/creator5_stock.dts`, decompiled from the device tree
  built into FlashForge's kernel (identical to `/sys/firmware/fdt` on a running
  printer). The one built into this kernel is byte-identical to theirs.
- **Version string:** `5.10.186+ SMP preempt mod_unload MIPS32_R5 32BIT`, the
  same as FlashForge's, so their driver modules (`/module_driver`,
  `/usr/prog/modules`) load. Every symbol those modules import is in this
  kernel.
- **`patches/`:** applied where the SDK lacks the change (a `.skip-if` file
  names what to look for), so the same patches work on SDK v2.0 too:
  - `0001-gpio-strength-slew-schmitt.patch`: GPIO functions FlashForge's
    `soc_gpio.ko` needs, ported from Ingenic's kernel-6.6 SDK. v5.0 has them.
  - `0002-uart-rs485-tx-enable.patch`: the RS485 transmit enable, for SDKs
    without it. v5.0 has Ingenic's own.
  - `0003-console-init-gpio.patch`: FlashForge's kernel sets GPIO PC1 and PC2
    to pull-up inputs at the end of `console_init`; done here too, so pin
    states match. Their console mute on PC6 is left out: this kernel's
    console always prints.
  - `0004-dwc2-split-bulk-in-nak-delay.patch`: dwc2 retries a split bulk IN
    transfer the device NAKs after 1 ms; a full-speed USB serial adapter behind
    the C5's hub (the ACE) then costs ~2,700 interrupts a second. This waits
    4 ms instead, adjustable at run time:
    `/sys/module/dwc2/parameters/split_bulk_in_nak_delay_us`. Measured: 18,257
    interrupts/s at 1 ms, ~16,700 at 4 ms, the ACE working normally.
  - `0005-fbdev-generic-drawing-ops.patch`: FlashForge's display driver (jzfb
    in their `soc_fb.ko`) has no drawing operations, so the framebuffer console
    would call NULL. Framebuffers without them get the generic memory-mapped
    ones (in a copy of the driver's fb_ops) and a default palette, and the
    console takes them over a second after they register, holding only the
    console lock: taking jzfb over during registration, with its fb_info lock
    held too, hangs.

Remaining differences in the symbol table: the watchdog's restart handler,
which Ingenic disabled in v5.0 (rebooting goes through `jz_wdt_restart` in
both kernels, which runs first), and functions the compiler inlined
differently.

## Building

On Linux (WSL2 works), with the SDK and toolchain unpacked. Both are on
Ingenic's public FTP (`ftp://ingenic_public:BFdg2f9B12@ftp.ingenic.com.cn`):
the SDK is
`DevSupport/X2600E/01_SW/09_kernel5.10_x2600-sdk_v5.0-20251115/01_ingenic-linux-kernel5.10-x2600-v5.0-20251115/`
(only its `kernel/kernel-5.10` is needed); see c5-usb-serial-modules for the
toolchain. Unpack on a Linux file system: on NTFS, the netfilter files whose
names differ only by case overwrite each other.

```sh
./build.sh /path/to/ingenic-linux-kernel5.10-x2600-v5.0-20251115/kernel/kernel-5.10 \
           /path/to/mips-xburst2-linux-toolchain-r6.0.0 xImage
```

It applies `patches/` to the SDK tree, copies the device tree in, configures
with the defconfig and every fragment (and stops if `olddefconfig` drops an
option), and builds into `$OUT` (`~/c5-kernel-out`). The image is
`arch/mips/boot/compressed/xImage`: a U-Boot uImage with load and entry
address `0x80F00000`, the same format as FlashForge's `xImage`.

## Booting it without flashing (`kexec/`), experimental

> [!WARNING]
> **Don't try this on your printer.** It's a proof of concept that has run on
> one printer. If the jump goes wrong the printer can freeze and need a power
> cycle, a running print is lost, and a bug in the module can crash the stock
> kernel.

FlashForge's kernels have no kexec (`sys_kexec_load` is an empty stub), so
`kexec/c5_kexec.ko` adds it as a module. It boots another kernel image from the
running one, in RAM only: nothing on the eMMC changes, and any reboot or power
cycle boots stock again.

It loads into any kernel with the stock version string (`5.10.186+ SMP preempt
mod_unload MIPS32_R5 32BIT`): every FlashForge kernel in the
[firmware archive](https://github.com/FlashForge-C5-Modding-Group/creator-5-pro-firmware-archive)
(2.0.1, 2.0.5, 2.0.6, 2.0.7, 2.0.8) has it and every function the module uses,
and so does this repository's kernel, so one custom kernel can boot the next.
Dry-run on a printer from this kernel (the version before booted from 2.0.7);
the other FlashForge kernels are only checked against their symbol tables.

- **Dry run by default:** `c5-kexec.sh IMAGE` loads the module without `go`. It
  calls two unexported kernel functions, found through `kallsyms_lookup_name`:
  the script passes that function's address and `printk`'s from the running
  kernel's `/proc/kallsyms`, and the module refuses unless `printk`'s matches
  its own. It checks the uImage header and CRCs, stages the image in pages
  above 32 MB, logs the cache sizes and command line, then frees everything.
- **`c5-kexec.sh --go IMAGE`:** refuses during a print, syncs, takes the second
  core offline (Ingenic's SMP code then holds it in reset), shuts the drivers
  down as a reboot does (`kernel_restart_prepare`) and runs
  `c5_kexec_tramp.S` uncached: it copies the image to its load address, writes
  back and invalidates the L1 and L2 caches and jumps in with the current
  command line, as U-Boot would. The new kernel starts the second core itself.
- **Console:** the command line gets `console=tty0 fbcon=rotate:N`, N turned
  from GrumpyScreen's `display_rotate` (which counts the other way round), so
  boot messages scroll on the touchscreen. OpenCreator's UI scripts hand the
  screen back to the UI when it starts. `--no-console` leaves it out.
  `C5_KEXEC_EXTRA="..."` appends more options.
- If the new kernel panics it reboots into stock after 10 s; if it hangs, it
  needs a power cycle.

Tested with this repository's v5.0 build: both cores, all FlashForge modules,
Wi-Fi, screen, camera and Klipper (all MCUs) came up, zram swap worked, boot
messages showed on the touchscreen and the ACE answered. Not tested: the VDS
dryer (RS485), USB devices, printing.

OpenCreator's `01-fixnan.sh` skips custom kernels (`/proc/config.gz`) since
opencreator-fs `a4ffaa6`: before, it wrote a byte into kernel memory at an
address meant for the stock kernel.

Build (against a kernel tree configured like stock 2.0.7: the SDK v2.0
defconfig with `CONFIG_HIGHMEM=y` and `CONFIG_LOCALVERSION="+"`, then
`make modules_prepare`):

```sh
make -C /path/to/kernel-5.10 O=/path/to/stock-config-tree M=$PWD/kexec \
     ARCH=mips CROSS_COMPILE=mips-xburst2-linux-gnu- modules
```

## Kernel 6.6.166 (this branch)

Ingenic's 6.6 SDK is Linux 6.6.18 with the real-time patches, which this board
doesn't use. This branch puts Ingenic's own changes on Linux 6.6.166 instead,
without the real-time patches. It has been started on one Creator 5 Pro through
kexec: Klipper with all four boards, the touchscreen, camera and Wi-Fi came up.
**Nothing has been printed on it yet.**

```sh
./prepare.sh /path/to/ingenic-linux-kernel6.6-x2600-v1.0-20250221/kernel/kernel-6.6 ~/linux-c5
./build.sh ~/linux-c5 /path/to/prebuilts/toolchains/mips-gcc720-glibc238 xImage
```

`prepare.sh` needs the SDK's kernel as it comes out of the archive. It downloads
Linux 6.6.166 from kernel.org and adds:

- `sdk/added.txt`: the files and folders only the SDK has, copied from it.
- `sdk/changes.patch`: Ingenic's changes to Linux's own files, 58 of them.
  They also ran a formatter over 154 others: those are left as they are.
- `sdk/newer-6.6.patch`: what Ingenic's drivers need for 6.6.166.

Beyond the patches the 6.6 kernel already had:

- **`patches/0016`**: reading the time takes one register instead of three (four
  for the scheduler) and no lock shared by both cores. Programs read it
  themselves through the vDSO, without a system call.
- **`patches/0017`**: pull-ups and pull-downs on PE00 to PE20, from Ingenic's
  5.10 SDK. The 6.6 SDK sets them the wrong way round.
- **`patches/0018`**: the serial driver sends with the port locked. Without it,
  data written at the wrong moment waits until something else is written.
- **`patches/0019`**: `ntfs3` also mounts as `ntfs`, read-only unless it is
  remounted. Linux 6.6.166 no longer has the old NTFS driver.
- **`patches/0020`** and **`0021`**: a program that should go first interrupts
  the running one at once (`RUN_TO_PARITY` off), and a slice ends on time with a
  timer (`HRTICK`) instead of at the next 10 ms tick. `HRTICK` counted from the
  last switch, so a program that was picked again got no timer: it now goes by
  the EEVDF deadline.
- **`patches/0022`**: a CPU group's share was worked out in 32 bits. With
  `cpu.weight` 1000 and three busy threads at nice -20, as Klipper has, that
  overflowed and the group got the smallest share there is.

- **`patches/0023`**: `HRTICK` stopped and set its timer again at every switch,
  9 of 23 us. A timer that rings sooner than needed is left alone now.
- **`patches/0024`**: slices of 0.4 ms instead of 1.4. They can be changed in
  `/sys/module/kernel/parameters/sched_base_slice_ns`.
- **`config/observe.fragment`**: no groups, tracing, pressure stall information,
  allocator debugging or restartable sequences, which all ran on every switch or
  page fault, and `JUMP_LABEL` for what can still be switched. zram gives the
  room that memory limits were for.

How late a program wakes up from a 1 ms sleep with both cores busy, 8,000 times:

| | Over 1 ms late | Worst |
| --- | --- | --- |
| FlashForge's kernel, nice -20 | 39 | 10.5 ms |
| This one, nice -20 | 0 | 0.5 to 0.9 ms |
| FlashForge's kernel, nice 0 | 54 | 8.2 ms |
| This one, nice 0 | 25 to 49 | 9.4 to 12.0 ms |
| With CPU groups, in Klipper's, without `0022` | 464 to 653 | 455 to 842 ms |
| The same with `0022` | 134 to 171 | 2.4 to 2.8 ms |

One trip through the kernel, in microseconds, the best of seven rounds:

| | FlashForge's | This one |
| --- | --- | --- |
| Futex to another thread and back, one core | 9.2 | 8.3 to 8.5 |
| `sched_yield()` to another thread and back | 1.7 | 3.8 |
| A thread, started and ended | 74 | 117 to 119 |
| `fork()`, exit and wait | 387 to 397 | 432 to 452 |
| A new page of memory, written | 3.5 | 4.4 to 4.5 |
| `clock_gettime()` | 0.68 to 0.76 | 0.17 to 0.18 |

The short slices have a price: with both cores busy, a normal program's typical
wakeup is 0.24 ms late instead of 0.07.

Not taken from the 5.10 SDK: DMA for the serial ports and the display's layer
composer (the Creator 5 uses neither), SD card slots, and locking for the JPEG
hardware, which nothing in OpenCreator uses.

## Display on kernel 6.6

The 6.6 build drives the touchscreen itself with Ingenic's framebuffer driver
(`ingenicfb`, `fb_stage_wip` in the SDK) instead of keeping the previous
kernel's picture through simple-framebuffer:

- **Panel:** the KX070 is a 480x800 LVDS panel, 24-bit, VESA mapping, with no
  reset, power or init commands (FlashForge's `lcd_kx070.ko` has none).
  `drivers/panel-kx070.c` has the timings FlashForge's kernel programs into the
  display controller, read back from a running printer: horizontal sync, back
  and front porch 20/40/40, vertical 8/17/70, 31 MHz pixel clock (EPLL 434 MHz
  / 14), about 59.7 Hz. `panel_kx070.jeida=1` on the command line switches to
  the JEIDA mapping.
- **Framebuffer:** `/dev/fb0`, 480x800, 32 bpp, two pages (480x1600) for page
  flipping, mapped cached for programs as FlashForge's driver does.
- **`patches/0007`** builds the panel. **`0008`** masks the controller's
  interrupts before the driver requests its IRQ: after kexec the controller
  still runs the previous kernel's setup, and its end-of-frame interrupt
  otherwise reaches the handler before its wait queue exists (a panic with a
  blank screen). **`0009`** pads lines for the rotator only when rotating:
  padded to 2048 bytes, they didn't match the 480-pixel lines the controller
  reads, and the picture was sheared. **`0010`** sets up the composer's frame
  lists even with the composer off: the driver walks them every time the
  screen blanks, and with them never set up, screen sleep oopsed in
  `dpu_ctrl_suspend` (the screen stayed lit but blank and the screen program
  hung).
- The layer composer stays off (`composer-support` is deleted from the
  device tree), as in FlashForge's `soc_fb` setup.

Tested through kexec from the stock kernel: boot messages, GrumpyScreen and
Sonic Mania (copying a frame out takes about 3 ms instead of 38 ms through
simple-framebuffer's uncached mapping). Not tested: a cold boot into 6.6, and
screen sleep since the `0010` fix.

## eMMC on kernel 6.6

FlashForge's device tree caps the eMMC at 25 MHz (8-bit, HS200); the 6.6 device
tree raises it to 100 MHz, what Ingenic's `x2600_module_base` board runs the
same setup at. Measured through kexec: uncached reads went from about 21 MB/s
to 64 MB/s, a file written, synced and read back matched, and no CRC, timeout
or I/O errors were logged. Writes (about 9 MB/s) are limited by the flash, not
the bus. The bus clock doesn't change wear, which depends on what is written.

## 2D engine on kernel 6.6

`drivers/c5_2d.c` is the driver from
[c5-2d-module](https://github.com/FlashForge-C5-Modding-Group/c5-2d-module)
ported to 6.6, for `/dev/c5_2d`, which HappyScreen draws with. `patches/0015`
builds it as a module and exports what it needs. `build.sh` puts it in
`$OUT/c5-kexec/c5_2d.ko`. OpenCreator's `35-2d-engine.sh` loads it from
`/usr/data/opencreator/startup/2d-engine/c5_2d-$(uname -r).ko`.

The engine never stops reading its driver's memory, so the driver must not be
loaded when another kernel is started: `c5-kexec.sh --go` refuses then. Switch
it off first with `echo off > /usr/data/opencreator/2d-engine.state` and a reboot.

All jobs of `c5_2d_test` come out right on 6.6.166, scaling and video
included, and HappyScreen scrolls its file list at 54 frames per second with the
engine, 31 without.

## CPU fixes on kernel 6.6

Both were in the kernel that ran on a printer, see above:

- **`patches/0013`**: Ingenic's 5.10 SDK checks whether a TLB entry is gone
  before it updates it, the 6.6 SDK doesn't and could write to the wrong entry.
- **`patches/0014`**: Ingenic's idle routine turned interrupts back on, which
  the kernel does itself since 6.3.

## Wi-Fi on kernel 6.6

The 6.6 build drives the RTL8821CU on the internal USB hub with rtw88, its
firmware built in. Both power-saving paths are off, as the adapter doesn't
always come back from either and the link drops ("No networks found" on the
touchscreen until a power cycle):

- **In-chip power saving (LPS):** `CFG80211_DEFAULT_PS` is off.
- **USB autosuspend:** `usbcore.autosuspend=-1` is built into the command line,
  so no USB device is ever runtime-suspended.

## License

GPL-2.0, as the Linux kernel ([LICENSE](LICENSE)).
