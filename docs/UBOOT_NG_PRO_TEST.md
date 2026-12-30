# Testing U-Boot-NG on a Harmony Pro 2400 (network fastboot)

U-Boot-NG is the recovery boot loader of Harmony-NG: a Hub that no longer starts can be repaired with
`fastboot`, without a serial cable. On the regular Hub fastboot runs over USB, or over a USB Ethernet
adapter plugged in at start (see [OFFLINE_UNBRICK_AND_ROOT_GUIDE.md](OFFLINE_UNBRICK_AND_ROOT_GUIDE.md)). The Pro 2400's micro-USB
carries power only, so on the Pro it runs over Ethernet: U-Boot-NG gets an address from your router (DHCP)
and listens for fastboot on UDP port 5554. One image, `u-boot-ng-hub.uImage`, serves both models: it reads
the factory skin number (115 on the Pro) and picks the network on the Pro by it; a regular Hub tries a
USB Ethernet adapter first, then USB.

Both tests run U-Boot-NG **from RAM only**. Neither writes U-Boot-NG or a kernel to the flash, and the next
power cycle starts the Pro exactly as before.

- **Test A**, steps 1 to 5: fastboot over the network.
- **Test B**: U-Boot-NG starts the Pro's own Linux. It needs a Pro that runs Harmony-NG on Linux 6.18.

## What you need

- A Pro 2400 with its serial console connected (3.3 V USB-serial adapter, 115200 8N1), as in
  [OFFLINE_UNBRICK_AND_ROOT_GUIDE.md](OFFLINE_UNBRICK_AND_ROOT_GUIDE.md).
- The Pro on your network by Ethernet, with a DHCP server (your router).
- A TFTP server on your computer with `u-boot-ng-hub.uImage` in its folder (from the release bundle's
  `kernel6/` folder, or the file you were sent), and UDP port 69 allowed through the firewall.
- `fastboot` from the Android SDK Platform-Tools (any recent version; it speaks UDP with `-s udp:ADDRESS`).

## Test A: fastboot over the network

1. **Stop the stock boot loader:** run `python tools/uboot_catch.py <port>`, plug the Pro in, close the tool
   at the `ar7240>` prompt and open a serial terminal on the same port. **Keep a log of everything the
   terminal shows from here on**: it is what we need back.
2. **Load U-Boot-NG into RAM and start it** (both addresses filled in, as in the unbrick guide):

   ```text
   setenv ipaddr <a free address on your network>
   setenv serverip <your computer's address>
   setenv ethact eth1
   tftpboot 0x81000000 u-boot-ng-hub.uImage
   bootm 0x81000000
   ```

3. **What should appear:**
   - `U-Boot 2026.10 ...`, then `Pair:  released` and a `Boot:` line.
   - `Net:   eth0: eth@0x1a000000`, the jack. A `setup failed` or `no switch on MDIO` line here is an error:
     send it back.
   - `EHCI timed out` lines: expected, the USB port carries power only.
   - `Wrong Image Type for bootm command` or a similar kernel error, then `Fastboot: kernel`. This is expected: the Pro's
     flash still has the old layout, so U-Boot-NG finds no kernel where it looks and goes to fastboot.
   - `BOOTP broadcast 1` ..., then `DHCP client bound to address A.B.C.D`.
   - `Using eth... device` and `Listening for fastboot command on A.B.C.D`.

   If DHCP gets no answer, U-Boot-NG asks again, about every 30 s, until it does. Note in your report how long
   it took. If the Pro is not powered over Ethernet (PoE), also try it once with the Ethernet cable unplugged
   at the start and plugged in a minute later. Ctrl-C does not stop the DHCP loop. For a prompt, start again and
   type `hub` within the second after `Type hub to stop autoboot`.
4. **Talk to it from your computer** (A.B.C.D from the `Listening` line). Delete a static ARP entry for the Pro
   first, if you made one: the Pro must answer without it.

   ```text
   fastboot -s udp:A.B.C.D getvar version-bootloader
   fastboot -s udp:A.B.C.D oem run:printenv hubskin hubnet ethaddr ethact
   fastboot -s udp:A.B.C.D stage <any file of a few MB>
   ```

   - The first line answers `version-bootloader: U-Boot 2026.10`.
   - The second answers `OKAY`. Its output shows on the serial terminal: `hubskin=115`, `hubnet=1`, the
     Pro's MAC address and the Ethernet device in use.
   - The third reports a transfer speed: note it.
5. **Finish:** `fastboot -s udp:A.B.C.D reboot`. The Pro restarts with its own system, unchanged.

**Do not run `fastboot flash`** in these tests. The partitions U-Boot-NG names are those of the new flash
layout, and on a Pro that has not been converted, they overwrite its kernel.

## Test B: U-Boot-NG starts Linux

U-Boot-NG sets up the Ethernet switch at every start, before Linux does. This test shows that Linux and its
Ethernet still work after that, as they must once U-Boot-NG is in flash.

1. Do steps 1 and 2 of test A again. Within the second after `Type hub to stop autoboot`, type `hub`. The
   `harmony-hub # ` prompt appears. (Missed it? Unplug the Pro and start again.)
2. Enter these three lines, one at a time. The first one looks for a USB stick, as a normal start does: its
   `EHCI timed out` and `Bad device specification` lines are expected.

   ```text
   run boot_usb
   setenv bootargs ${bootargs_base} mem=${ramsize_mb}M ubootng_test=1
   bootm 0x9f010000
   ```

   `bootm` prints `Linux-6.18...-harmony`, `Verifying Checksum ... OK` and `Starting kernel ...`. After that the
   serial console stays silent: that is normal.
3. Wait up to two minutes. Open the web app at the Pro's usual address, over Ethernet. Then run this over SSH:

   ```sh
   cat /proc/cmdline
   ifconfig eth1; cat /sys/class/net/lan*/carrier
   dmesg | grep -iE 'ag71xx|ar9331|dsa|lan[0-3]'
   ```

   `ubootng_test=1` in the output proves that U-Boot-NG started this Linux.
4. Use the Pro for a few minutes (a device command, the web app). Then restart it as usual: the stock boot
   loader starts it again, as before the test.

Do not hold Pair in test B: Linux still takes it as the factory reset there. If Linux does not come up, unplug
the Pro and plug it in again: it starts as before.

## What to send back

- The serial log of both tests, from step 1 to the end.
- For test B: the output of the SSH commands, and whether the web app and the Ethernet worked.
- The output of the `fastboot` commands.
- Whether the Pro started normally after each test.
- Which Ethernet port and switch you used, if the Pro was not plugged straight into the router.
