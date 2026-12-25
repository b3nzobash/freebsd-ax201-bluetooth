#!/bin/sh
# Applies the patches to /usr/src, rebuilds and installs the Bluetooth kernel
# modules, the virtual_oss Bluetooth backend and the Low Energy programs.
# Run as root from the repository directory. Needs the system sources in
# /usr/src matching your kernel.
# Run it again after freebsd-update, which puts the stock modules back.
# For a trial run as a normal user: SRC=<copy of the sources> DESTDIR=<empty dir>
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
SRC=${SRC:-/usr/src}
PATCHES="freebsd-bt-hfp:0 ubt-isoc-lazy:1 sco-voice:1 rfcomm-incoming:1 le-kernel:1 a2dp-quality:1 le-programs:1"
TREES="sys/netgraph/bluetooth lib/virtual_oss/bt usr.sbin/bluetooth"
[ -n "$DESTDIR" ] || [ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
[ -f "$SRC/sys/netgraph/bluetooth/drivers/ubt/ng_ubt_intel.c" ] || { echo "no $SRC"; exit 1; }
O=$(mktemp -d /var/tmp/ax201-bluetooth.XXXXXX)
trap 'rm -rf "$O"' EXIT

# --- patches.  Some may be applied already (an older version of this repo):
# find the first one from which the rest applies, on a copy.
copy() {
	rm -rf "$O/try"
	for t in $TREES; do mkdir -p "$O/try/$t"; cp -R "$SRC/$t/." "$O/try/$t/"; done
	chmod -R u+w "$O/try"
}
apply() {	# directory, how many to skip
	n=0
	for p in $PATCHES; do
		n=$((n + 1))
		[ $n -gt "$2" ] || continue
		(cd "$1" && patch -N -C -s -f -p"${p#*:}" < "$REPO/patches/${p%:*}.diff") >/dev/null 2>&1 || return 1
		(cd "$1" && patch -N -s -f -p"${p#*:}" < "$REPO/patches/${p%:*}.diff")
	done
}
present() {	# are the first $1 patches really there?  Take them out of a copy.
	copy
	n=$1
	while [ $n -gt 0 ]; do
		p=$(echo $PATCHES | cut -d' ' -f$n)
		(cd "$O/try" && patch -R -C -s -f -p"${p#*:}" < "$REPO/patches/${p%:*}.diff") >/dev/null 2>&1 || return 1
		(cd "$O/try" && patch -R -s -f -p"${p#*:}" < "$REPO/patches/${p%:*}.diff")
		n=$((n - 1))
	done
}
total=$(echo $PATCHES | wc -w | tr -d ' ')
skip=0
while :; do
	copy
	if apply "$O/try" $skip && present $skip; then break; fi
	skip=$((skip + 1))
	[ $skip -le $total ] || { echo "The patches do not apply to $SRC: they were made for FreeBSD 15.2"; exit 1; }
done
if [ $skip -eq $total ]; then
	echo "all patches are applied already"
else
	echo "applying patches $((skip + 1))-$total of $total"
	apply "$SRC" $skip
fi
cp "$REPO"/virtual_oss/hfp.[ch] "$SRC/lib/virtual_oss/bt/"

# --- kernel modules, with the options of the GENERIC kernel
mkdir "$O/k"
cp -R "$SRC/sys" "$O/k/sys"
chmod -R u+w "$O/k/sys"
# leftovers of builds inside the source tree would pull in /sys
find "$O/k/sys/modules/netgraph" \( -name '.depend*' -o -name '*.o' -o -name '*.ko*' \) -delete
(cd "$O/k/sys/amd64/conf" && config -d "$O/k/opt" GENERIC > /dev/null)
mkdir -p "$DESTDIR/boot/kernel"
for p in ubt:ubt hci:hci l2cap:l2cap socket:btsocket; do
	m=ng_${p#*:}
	echo "building $m"
	(cd "$O/k/sys/modules/netgraph/bluetooth/${p%:*}" &&
	 make SRCTOP="$O/k" SYSDIR="$O/k/sys" KERNBUILDDIR="$O/k/opt" DEBUG_FLAGS= > log 2>&1) ||
	    { tail -20 "$O/k/sys/modules/netgraph/bluetooth/${p%:*}/log"; exit 1; }
	f=$DESTDIR/boot/kernel/$m.ko
	[ ! -e "$f" ] || [ -e "$f.stock" ] || cp -p "$f" "$f.stock"
	install -m 555 "$O/k/sys/modules/netgraph/bluetooth/${p%:*}/$m.ko" "$f"
done
[ -n "$DESTDIR" ] || kldxref /boot/kernel

# --- audio backend
echo "building voss_bt.so"
mkdir "$O/v"
for f in bt avdtp sbc_encode hfp; do
	cc -O2 -pipe -fPIC -w -I"$SRC/lib/virtual_oss/bt" -I"$SRC/usr.sbin/virtual_oss/virtual_oss" \
	    -I/usr/include/private/samplerate -fstack-protector-strong \
	    -c "$SRC/lib/virtual_oss/bt/$f.c" -o "$O/v/$f.o"
done
cc -shared -Wl,-x -Wl,-soname,voss_bt.so -o "$O/v/voss_bt.so" "$O"/v/*.o -lbluetooth -lsdp -lm -lpthread
install -d "$DESTDIR/usr/local/lib/virtual_oss"
install -m 444 "$O/v/voss_bt.so" "$DESTDIR/usr/local/lib/virtual_oss/"

# --- Low Energy: bluezd (freebsd-bluezd) uses these instead of the ones in /usr/sbin
L=$DESTDIR/usr/local/libexec/bluezd-le
install -d "$L"
for p in hcsecd bthidd bthidcontrol hccontrol; do
	echo "building $p"
	(cd "$SRC/usr.sbin/bluetooth/$p" &&
	 env CFLAGS="-O2 -pipe -I$SRC/sys" make MAKEOBJDIRPREFIX="$O/le" SRCTOP="$SRC" WITHOUT_TESTS=yes obj > "$O/log" 2>&1 &&
	 env CFLAGS="-O2 -pipe -I$SRC/sys" make MAKEOBJDIRPREFIX="$O/le" SRCTOP="$SRC" WITHOUT_TESTS=yes $p >> "$O/log" 2>&1) ||
	    { tail -20 "$O/log"; exit 1; }
	install -m 555 "$(find "$O/le" -name $p -type f | head -1)" "$L/$p"
done
if [ -n "$DESTDIR" ]; then echo "Trial run: everything is in $DESTDIR"; exit 0; fi

# voss_bt.so belongs to the virtual_oss_bluetooth package: keep pkg upgrade
# from silently putting the stock one (no HFP) back
if pkg info -e virtual_oss_bluetooth; then
	pkg lock -y virtual_oss_bluetooth || true
fi

grep -q btsock_sco /etc/rc.d/bluetooth || patch /etc/rc.d/bluetooth < "$REPO/patches/rc.d-bluetooth.diff"
grep -q usb_isoc_alt /boot/loader.conf || echo 'net.bluetooth.usb_isoc_alt=2' >> /boot/loader.conf

# Firmware loading race: devd starts iwmbtfw before the kernel has finished
# probing the adapter, both talk to it at once and it can hang ("HCI command
# 0xfc05 timed out"). Load ng_ubt from the loader so the boot probe comes
# first, and run iwmbtfw through a wrapper that waits, checks and retries.
grep -q '^ng_ubt_load=' /boot/loader.conf || echo 'ng_ubt_load="YES"' >> /boot/loader.conf
install -m 555 "$REPO/firmware/iwmbtfw-load" /usr/local/libexec/iwmbtfw-load
D=/etc/devd/iwmbtfw.conf
if [ -f $D ] && ! grep -q iwmbtfw-load $D; then
	[ -f $D.orig ] || cp -p $D $D.orig
	sed -i '' 's|action[[:space:]]*"/usr/sbin/iwmbtfw [^"]*";|action "/usr/local/libexec/iwmbtfw-load $cdev \&";|' $D
	if grep -q iwmbtfw-load $D; then
		service devd restart
	else
		echo "WARNING: could not update $D, firmware loading race not fixed"
	fi
fi
echo "Done. Reboot (ng_hci can't be reloaded while Bluetooth sockets are in use)."
