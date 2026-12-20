# Intel AX201 Bluetooth on FreeBSD (+ headset microphone)

Kernel patches that make the Bluetooth part of the Intel AX201 Wi-Fi/Bluetooth
card work on FreeBSD 15.1, plus Hands-Free Profile (HFP) support so the
microphone of a Bluetooth headset works.

**Status:** works on my laptop every day, but it's a personal project. Tested
only on FreeBSD 15.1 with one AX201 and a Logitech G435 headset. Not checked on
16-CURRENT; parts may already be fixed there or the patches may need updating.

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

## Files

- `patches/freebsd-bt-hfp.diff`: `ng_ubt_intel.c` (AX201 detection),
  `ng_ubt.c` (isoc tunable), `ng_hci` (synchronous connections),
  `lib/virtual_oss/bt` (build the HFP backend). Apply in `/usr/src` with
  `patch -p0`.
- `virtual_oss/hfp.c`, `hfp.h`: the HFP backend, copy to
  `/usr/src/lib/virtual_oss/bt/`.
- `patches/rc.d-bluetooth.diff`: SCO socket hookup in `/etc/rc.d/bluetooth`.
- `rebuild.sh`: does all of the above and installs the modules.

If you only need Bluetooth to work (no headset mic), the one-line
`ng_ubt_intel.c` change is enough.

## Install

```sh
pkg install iwmbt-firmware
git clone https://github.com/b3nzobash/freebsd-ax201-bluetooth && cd freebsd-ax201-bluetooth
sudo sh rebuild.sh
sudo reboot
```

Check: `hccontrol -n ubt0hci read_bd_addr` should print the adapter address.
The original modules are kept as `/boot/kernel/ng_*.ko.stock`.

`freebsd-update` replaces the modules with the stock ones, so run
`rebuild.sh` again after updating.

## See also

[freebsd-bluezd](https://github.com/b3nzobash/freebsd-bluezd): KDE Bluetooth applet on FreeBSD, uses
the HFP support from here to switch headsets between music and headset mode.
