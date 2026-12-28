# Boot from a USB stick

A Harmony Hub with U-Boot-NG can run its whole Linux 6.18 system from a USB stick: kernel, root
file system, data and cache. The flash keeps its own system, untouched, and boots whenever the
stick is not there. One stick can hold several systems; one of them is the default.

This is the only way to keep the Hub's data on a USB stick. The older mode, where the flash system
kept only its data and cache on a stick, can no longer be set up. A Hub that has it becomes a stick
system named `main` by itself: at its next healthy boot with U-Boot-NG it fetches the USB kernel of
the release it runs, puts it and the root file system on the stick, and restarts onto it; the data
and cache move into `/harmony/main/` at that first boot. A Hub without U-Boot-NG keeps the old mode
until U-Boot-NG is installed (`tools/install_kernel6.py --uboot-ng`). The flash keeps the copy of
the data from the old set-up: without the stick, a converted Hub starts the rescue until
`usb_storage.sh disable` and a restart bring that old copy back (with the programs of that time).
If the stick system does not start, the Hub boots the flash with the data
on the stick as before, and Settings › System says so. While `tools/install_kernel6.py` or an
update runs, the conversion waits; the installer does it as its last step.

A Hub on its own build is not converted by itself: no release has its USB kernel. Convert it by
hand with that build's files: `sh /usr/lib/kernel6/usb_boot.sh convert main harmony-hub-usb.uImage
harmony-hub-rootfs.sqfs`, then restart.

## What you need

- A Hub with U-Boot-NG (`tools/install_kernel6.py --uboot-ng`). A Hub back on the stock firmware
  keeps U-Boot-NG and boots sticks too, but reliably only at the first start after a power cut: the
  stock system never marks a healthy boot (see [How it boots](#how-it-boots)).
- A USB stick on an **OTG Y cable** or a **powered USB hub** that also powers the Hub (see
  [Power](#power)): the Hub has one micro-USB port, which is then a USB host. Fastboot over USB
  needs the port back (unplug the stick, plug in the PC).
- The images of one build: `harmony-hub-usb.uImage` (`build/build_kernel6.sh` with `BUSYBOX`) and
  `harmony-hub-rootfs.sqfs` (`build/build_rootfs6.sh`), or `kernel6/` of a release bundle, which
  has both and `tools/install_usb_boot.py`.

## Power

The Hub takes its power and its USB devices through the same micro-USB port. In host mode it gives
no power to the port: something else must power both the Hub and the stick.

- **A powered USB hub, no Y cable.** Many powered hubs also put their 5 V on their upstream
  port (back-feeding). Such a hub powers the Hub through the same cable that carries the data:
  Hub micro-USB port, then an OTG adapter or a micro-USB cable to the hub's upstream port, and the
  hub's own power supply in the wall. The stick, and a USB network or Wi-Fi adapter, go in the
  hub's other ports. The Hub switches its port to host mode by itself, so the OTG adapter's ID pin
  does not matter.
- **How to check a hub**: plug only the hub's power supply and the cable to the Hub in. When the
  Hub's light comes on, the hub back-feeds and works this way. When it stays dark, the hub
  follows the USB rule that an upstream port takes no power: use a Y cable with it, or another
  hub.
- **An OTG Y cable**: one end in the Hub, one to the Hub's power supply, one for the stick (or a
  hub). The power supply feeds the Hub and the stick.
- **Supply**: the hub's or the Y cable's supply powers the Hub, the stick and any adapter at once.
  Use one of 2 A or more; a weak supply makes the Hub restart when the stick or an adapter draws a
  peak, which looks like a stick that does not boot.
- Fastboot over USB needs a PC on the port: the stick and the hub come off for that.

## Put a system on the stick

From a PC, with the Hub running its flash system and the stick plugged in:

    python tools/install_usb_boot.py <hub> --format /dev/sda --copy-data

`--format` erases the stick (one ext4 file system, label `HARMONYNG`). `--copy-data` starts the
stick system with the flash system's data: Harmony-NG, its settings, Wi-Fi and SSH keys; without
it the stick system has none of them (no Wi-Fi: Ethernet or the USB network then). More systems:
`--system <name>` (1 to 32 letters, digits, `.`, `_`, `-`, not starting with a dot), and
`--default` to boot it. `--list` shows them, `--off` stops booting from the stick (the systems
stay, and a system installed later does not turn it on again: `--use <name>` does).

A system that is on the stick already is not installed again, as that would erase its data:
`--update` puts a new build on it and keeps its data, `--replace` starts it anew. A new system is
built aside and takes the name only when it is complete.

On the Hub the same is `/usr/lib/kernel6/usb_boot.sh` (`format`, `install`, `default`, `off`,
`list`, `update`).

`install_usb_boot.py` also puts every kernel module package of the build on the system
(`kpkg/` beside the images: USB Wi-Fi 5, Wi-Fi 6/7 and the others, [KERNEL_PACKAGES.md](KERNEL_PACKAGES.md)),
so a stick system has all the drivers from its first boot; updates keep them, except
`usb-storage`, which a stick system does not use (its data are on the stick already).

## Updates

A stick system takes software updates as the flash system does, the Linux 6.18 system included:
the programs go to its `data/upper`, and the USB kernel (`kernel6/harmony-hub-usb.uImage` of the
release) and the root file system go to its folder on the stick. Nothing is written to the flash.
Both are copied beside the running ones first. Then the new root becomes `rootfs.sqfs.new` with the tag of its kernel
(`rootfs.sqfs.new.kernel`), then the new kernel takes the place of `uImage`. At the next boot
`usb_root.sh` puts the new root in place, but only under the kernel of its tag: an update cut
between the two steps boots the old kernel with the old root, and offers the update again. A
release from before the USB kernel was published updates only the programs when it has the
kernel build the stick runs, and stops for another build.

A root that still waits for its boot (two updates without a restart in between) is put in place
before the next update starts.

Before an update of the **flash** system, pull the stick or turn it off
(`tools/install_usb_boot.py <hub> --off`): the restart at the end of the update otherwise boots the
stick's default system, and the flash's new root file system waits for the next boot of the flash.

From a PC: `tools/install_usb_boot.py <hub> --update` (`kernel6/` of the release bundle), or on
the Hub `usb_boot.sh update <name> <rootfs.sqfs> [<uImage>]`. `tools/install_kernel6.py` writes
the flash only, and stops at once on a stick system.

## How it boots

1. The stock U-Boot starts U-Boot-NG, as always.
2. On the first try after a healthy boot, U-Boot-NG starts USB host mode and reads
   `/harmony/boot.env` (`hng_system=<name>`) from the stick: the whole disk, or partition 1 or 2.
3. It boots `/harmony/<name>/uImage` with `harmony.usb=<name>`, and gives Linux the flash
   **read-only** (one `flash` partition and `mfg` for the factory data: MAC, Wi-Fi calibration).
4. The kernel's init runs `usb_root.sh` from the image: the USB and storage drivers, host mode,
   the stick on `/usb`, `/harmony/<name>/rootfs.sqfs` on `/rom`. `data/upper` on the stick is the
   overlay's writable layer, `cache/` is `/cache`.
5. A healthy boot (network and SSH up) resets U-Boot-NG's boot count, as on the flash.

No stick, no `boot.env`, no kernel: the flash boots. U-Boot-NG tries the stick only at the first
start after a healthy boot or a power cut (its boot count is in RAM). A stick system that does not
reach a healthy boot is not tried at the next start: the flash boots. In a row of starts without a
healthy boot, the stick is start 1, the flash starts 2 to 7, and start 8 goes to fastboot (amber),
as before (`bootlimit` 7). Pair at power on still starts fastboot.

A stick system that never comes up is therefore tried again after each healthy boot of the flash
system (Linux 6.18) and after each power cut (unplugging the Hub). The way out is to pull the
stick, or `--off`. The stock firmware never marks a healthy boot: under it, the stick is tried
after a power cut, and its starts never lead to fastboot. It does not reserve the RAM that holds the
boot count either: once it has used that RAM (after a longer uptime), the count starts over, and the
next restart tries the stick once more.

## The stick

    /harmony/boot.env                  hng_system=<name>
    /harmony/<name>/uImage             harmony-hub-usb.uImage
    /harmony/<name>/rootfs.sqfs        the root file system of the same build
    /harmony/<name>/rootfs.sqfs.new    an update, in place at the next boot
    /harmony/<name>/rootfs.sqfs.new.kernel  the kernel it goes with (uImage header data CRC)
    /harmony/<name>/data/upper, work   the overlay's writable layer
    /harmony/<name>/cache/             /cache

A factory reset of a stick system: on it, `touch /cache/kernel6/factory-reset`, then restart
(`/data/harmony/safe_reboot.sh`). The next boot empties its `data/` and keeps the Bluetooth
PSKEY files, which `install` copies from the flash system (they are in no image); a power cut
during the reset leaves them in `pskeys-keep`, and the next boot finishes it.
