#!/bin/sh
# Applies the patches to /usr/src, rebuilds and installs ng_ubt, ng_hci and
# the virtual_oss Bluetooth backend. Run as root from the repository
# directory. Needs the system sources in /usr/src matching your kernel.
# Run it again after freebsd-update, which puts the stock modules back.
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
O=/usr/obj/ax201-bluetooth
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
[ -f /usr/src/sys/netgraph/bluetooth/drivers/ubt/ng_ubt_intel.c ] || { echo "no /usr/src"; exit 1; }

cd /usr/src
if patch -N -p0 --dry-run -s < "$REPO/patches/freebsd-bt-hfp.diff" >/dev/null 2>&1; then
	patch -N -p0 -b -z .orig < "$REPO/patches/freebsd-bt-hfp.diff"
else
	echo "patches already applied (or do not apply cleanly), continuing"
fi
cp "$REPO"/virtual_oss/hfp.[ch] lib/virtual_oss/bt/

for m in ubt hci; do
	(cd sys/modules/netgraph/bluetooth/$m && make MAKEOBJDIRPREFIX=$O SYSDIR=/usr/src/sys obj all)
	cp -p /boot/kernel/ng_$m.ko /boot/kernel/ng_$m.ko.stock 2>/dev/null || true
	install -m 555 $O/usr/src/sys/modules/netgraph/bluetooth/$m/ng_$m.ko /boot/kernel/
done
kldxref /boot/kernel
(cd lib/virtual_oss/bt && make MAKEOBJDIRPREFIX=$O obj all)
install -m 444 $O/usr/src/lib/virtual_oss/bt/voss_bt.so /usr/local/lib/virtual_oss/

grep -q btsock_sco /etc/rc.d/bluetooth || patch /etc/rc.d/bluetooth < "$REPO/patches/rc.d-bluetooth.diff"
grep -q usb_isoc_alt /boot/loader.conf || echo 'net.bluetooth.usb_isoc_alt=2' >> /boot/loader.conf
echo "Done. Reboot (ng_hci can't be reloaded while Bluetooth sockets are in use)."
