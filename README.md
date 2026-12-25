# Intel AX201 Bluetooth on FreeBSD (+ headset microphone)

Kernel patches that make the Bluetooth part of the Intel AX201 Wi-Fi/Bluetooth
card work on FreeBSD 15.2, plus what headsets, phones and Low Energy keyboards
and mice need: Hands-Free Profile (HFP) for the microphone, better A2DP sound,
incoming connections, Bluetooth LE.

**Status:** works on my laptop every day, but it's a personal project. Tested
only on FreeBSD 15.2 with one AX201, a Logitech G435 headset and an Android
phone. Low Energy has not been tried with a real device here yet. Not checked
on 16-CURRENT; parts may already be fixed there or the patches may need
updating.

## What's wrong on stock FreeBSD

1. **The chip isn't detected at all.** `ng_ubt_intel.c` lists the AX201
   (USB `8087:0026`) as an older 8260-family chip, so it tries the wrong
   firmware loading method and `ubt` never attaches. The patch moves it to
   the 9260 family (TLV firmware), one line.
2. **Headset microphone (HFP) doesn't work.**
   - `ng_hci` opens voice (SCO) links with the old `Add_SCO_Connection`
     command. The AX201 rejects it ("Unknown HCI Command"), the link stays
     stuck and the controller hangs. The patch uses
     `Setup_Synchronous_Connection` instead and handles its completion event.
   - `ng_ubt` picks USB alternate setting 6 for voice data, which doesn't work
     here. A new tunable `net.bluetooth.usb_isoc_alt` (set to 2) chooses it.
   - `/etc/rc.d/bluetooth` never connects the HCI node to the SCO socket
     layer, so SCO sockets fail with "No route to host".
   - `virtual_oss` has no HFP backend. `virtual_oss/hfp.c` adds one:
     `/dev/bluetooth/hfp-<device>` is a full-duplex device (playback +
     microphone), 8 kHz CVSD resampled to 48 kHz.
   - `ng_ubt` puts voice packets together wrongly: when a USB frame holds the
     end of one packet and the start of the next, it copies from the start of
     the frame again, so the microphone was mostly crackle.
   - `ng_btsocket` sends voice packets several times ("Queue full").
3. **Nobody can connect to us over RFCOMM** (a phone sending a file). The
   listening socket loses its upcall in `solisten()`, so incoming connections
   were never accepted, and only one packet was read per wakeup, so transfers
   stalled.
4. **Music sounds worse than it has to.** The backend used SBC in plain
   stereo. Now it uses dual channel at the highest bitpool the device allows
   (492 kbit/s on the G435 instead of 264) and lowers it while the air is busy
   instead of dropping out. If a device can't play that:
   `touch /usr/local/etc/bluetooth-audio-compatible`.
5. **No Bluetooth Low Energy pairing**, so most new mice and keyboards don't
   work. `le-kernel.diff` and `le-programs.diff` are the
   [fbsd-ble](https://github.com/njohncock/fbsd-ble) project (see Credits).
   Devices that keep changing their address are not supported.
6. **Bluetooth sometimes hangs at boot or after sleep.** devd starts
   `iwmbtfw` (firmware loader) as soon as the USB device appears, before the
   kernel has finished probing it. Both talk to the adapter at the same time,
   replies get mixed up (`ng_ubt: HCI command 0xfc05 timed out`) and the
   adapter can get stuck until its USB port is powered off and on.
   `ng_ubt_load="YES"` in `/boot/loader.conf` makes the boot probe happen
   first, and `firmware/iwmbtfw-load` replaces the plain `iwmbtfw` call in
   `/etc/devd/iwmbtfw.conf`: it waits for the kernel probe, loads the
   firmware, checks that `ubt` attached and otherwise power-cycles the port
   and retries (up to 4 times). It logs to syslog with the tag `iwmbtfw-load`.

## Files

All in `patches/`, applied by `rebuild.sh` in this order:

- `freebsd-bt-hfp.diff`: `ng_ubt_intel.c` (AX201 detection),
  `ng_ubt.c` (isoc tunable), `ng_hci` (synchronous connections),
  `lib/virtual_oss/bt` (build the HFP backend). Apply with `patch -p0`, all
  others with `patch -p1`.
- `ubt-isoc-lazy.diff`: USB voice transfers run only while a voice link is open
  (they cost ~1500 interrupts per second).
- `sco-voice.diff`: the two voice packet bugs.
- `rfcomm-incoming.diff`: incoming RFCOMM connections.
- `le-kernel.diff`: Low Energy in `ng_hci`, `ng_l2cap`, `ng_btsocket`.
- `a2dp-quality.diff`: SBC dual channel and adaptive bitpool.
- `le-programs.diff`: Low Energy in `hcsecd`, `bthidd`, `bthidcontrol`,
  `hccontrol`. They are installed to `/usr/local/libexec/bluezd-le` for bluezd;
  the ones in `/usr/sbin` are not touched.

Others:

- `virtual_oss/hfp.c`, `hfp.h`: the HFP backend, copy to
  `/usr/src/lib/virtual_oss/bt/`.
- `patches/rc.d-bluetooth.diff` (for `/etc`): SCO socket hookup in `/etc/rc.d/bluetooth`.
- `firmware/iwmbtfw-load`: the firmware loader wrapper run by devd.
- `rebuild.sh`: does all of the above, installs the modules and the wrapper,
  updates `/etc/devd/iwmbtfw.conf` (original kept as `.orig`) and
  `/boot/loader.conf`.

If you only need Bluetooth to work (no headset mic), the one-line
`ng_ubt_intel.c` change is enough.

## Install

```sh
pkg install iwmbt-firmware
git clone https://github.com/b3nzobash/freebsd-ax201-bluetooth && cd freebsd-ax201-bluetooth
sudo sh rebuild.sh
sudo reboot
```

To see what it would do without installing anything, run it as a normal user:
`SRC=<copy of /usr/src> DESTDIR=<empty directory> sh rebuild.sh`.

Check: `hccontrol -n ubt0hci read_bd_addr` should print the adapter address.
The original modules are kept as `/boot/kernel/ng_*.ko.stock`. If the system
does not start with the new ones: in the loader menu press Esc, `set
ng_ubt_load=NO`, `boot -s`, then copy the `.stock` files back.

`freebsd-update` replaces the modules (and maybe `/etc/devd/iwmbtfw.conf`)
with the stock ones, so run `rebuild.sh` again after updating.

The patched `voss_bt.so` replaces the file from the `virtual_oss_bluetooth`
package, so `rebuild.sh` locks that package (`pkg lock`) to keep
`pkg upgrade` from putting the stock one back. To update it on purpose:
`pkg unlock virtual_oss_bluetooth`, upgrade, then run `rebuild.sh` again.

If the adapter still gets stuck: `usbconfig | grep 8087` to find it, then
`usbconfig -d ugenX.Y power_off; usbconfig -d ugenX.Y power_on`.

## Credits and license

BSD-2-Clause (see `LICENSE`) for what was written here: `virtual_oss/hfp.c`
(its SDP channel lookup is derived from `rfcomm_sppd(1)`, Copyright (c) 2003
Maksim Yevmenkin), `firmware/`, `rebuild.sh`.

The patches are changes to other people's code and stay under its license:

| Code | Authors | License |
|---|---|---|
| netgraph Bluetooth stack, `hcsecd`, `bthidd`, `bthidcontrol`, `hccontrol` | Maksim Yevmenkin and FreeBSD contributors | BSD-2-Clause |
| `virtual_oss` Bluetooth backend | Hans Petter Selasky, Nathanial Sloss, Google LLC (Richard Kralovic), Itronix Inc | BSD-2-Clause |
| Low Energy: `le-kernel.diff`, `le-programs.diff` | [The fbsd-ble authors](https://github.com/njohncock/fbsd-ble) | BSD-2-Clause, `licenses/fbsd-ble.txt` |

The fbsd-ble code was moved to the FreeBSD 15.2 sources and changed here:
`hcsecd -L` (Low Energy only, next to bluezd), battery level of keyboards and
mice, and a log line for refused L2CAP connections.

## See also

[freebsd-bluezd](https://github.com/b3nzobash/freebsd-bluezd): KDE Bluetooth applet on FreeBSD, uses
the HFP support from here to switch headsets between music and headset mode.
