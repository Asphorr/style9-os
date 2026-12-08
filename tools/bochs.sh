#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause
#
# Boot the kernel in Bochs and tally what the boot said, as accept.ps1 does
# for QEMU.  Run inside WSL, from the tree:
#
#   tools/bochs.sh [-c cpus] [-m model] [-t seconds] [-f] [kernel.elf]
#
# WHY A THIRD MACHINE.  QEMU's emulator has neither a TSC-deadline timer nor
# PCIDs.  Under WHPX the host's CPUID offers x2APIC and the deadline timer
# over a virtual APIC that has neither.  Bochs has both, with PCIDs, SMAP and
# SMEP beside them, and it holds the APIC to the manual where QEMU is
# lenient: here a write that changes the timer's mode disarms the timer.
#
# It also boots through GRUB, so through the multiboot2 header; QEMU's
# -kernel takes the PVH note.
#
# NEEDS, none of which the build does:
#
#   BOCHS	a Bochs built with --enable-smp --enable-x86-64 --enable-avx
#		(default ~/bochs-smp/bochs, else `bochs' on the PATH).  Its
#		BIOS images are looked for in $BXSHARE, else beside it.
#   GRUB	grub-mkrescue, its i386-pc modules, and xorriso.  Installed, or
#		unpacked without installing anything:
#		    apt-get download grub-pc-bin grub-common \
#			libefivar1t64 libefiboot1t64
#		    for d in *.deb; do dpkg -x "$d" ~/grubtools; done
#		GRUB_PREFIX (default ~/grubtools) is where they were unpacked.
#
# The kernel writes its volume, so the boot runs on a copy.  It is kept in
# BOCHS_WORK (default ~/.cache/style9-bochs: Bochs locks and seeks its
# images, which a Windows drive seen from WSL makes slow), made on first use
# and again by -f, and checked with apfsck after the boot.

set -u

cpus=4
model=broadwell_ult
secs=1500
fresh=0
while getopts c:m:t:f opt; do
	case $opt in
	c)	cpus=$OPTARG ;;
	m)	model=$OPTARG ;;
	t)	secs=$OPTARG ;;
	f)	fresh=1 ;;
	*)	echo "usage: $0 [-c cpus] [-m model] [-t seconds] [-f]" \
		    "[kernel.elf]" >&2; exit 2 ;;
	esac
done
shift $((OPTIND - 1))

# Every path absolute before the cd into the work directory below: the
# kernel is copied from there, and the others go into Bochs' own config.
root=$(cd "$(dirname "$0")/.." && pwd)
kernel=$(realpath -m "${1:-$root/kernel.elf}")
work=$(realpath -m "${BOCHS_WORK:-$HOME/.cache/style9-bochs}")
grub=$(realpath -m "${GRUB_PREFIX:-$HOME/grubtools}")

bochs=${BOCHS:-$HOME/bochs-smp/bochs}
[ -x "$bochs" ] || bochs=$(command -v bochs) ||
    { echo "bochs.sh: no Bochs -- set BOCHS" >&2; exit 1; }
bochs=$(realpath "$bochs")
share=$(realpath -m "${BXSHARE:-$(dirname "$bochs")/bios}")
vgabios=$share/VGABIOS-lgpl-latest.bin
[ -e "$vgabios" ] || vgabios=$share/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin
[ -e "$share/BIOS-bochs-latest" ] && [ -e "$vgabios" ] ||
    { echo "bochs.sh: no BIOS images in $share -- set BXSHARE" >&2; exit 1; }

if [ -x "$grub/usr/bin/grub-mkrescue" ]; then
	export LD_LIBRARY_PATH="$grub/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
	mkrescue=("$grub/usr/bin/grub-mkrescue" -d "$grub/usr/lib/grub/i386-pc")
else
	found=$(command -v grub-mkrescue) ||
	    { echo "bochs.sh: no grub-mkrescue -- see the top of this file" >&2
	      exit 1; }
	mkrescue=("$found")
fi

[ -e "$kernel" ] || { echo "bochs.sh: no kernel at $kernel" >&2; exit 1; }
mkdir -p "$work/iso/boot/grub" && cd "$work" || exit 1

cp "$kernel" iso/boot/kernel.elf || exit 1
cat > iso/boot/grub/grub.cfg <<'EOF'
set timeout=0
set default=0
menuentry "style9" {
	multiboot2 /boot/kernel.elf
	boot
}
EOF
"${mkrescue[@]}" -o style9.iso iso > mkrescue.log 2>&1 ||
    { echo "bochs.sh: grub-mkrescue failed:" >&2; tail -5 mkrescue.log >&2
      exit 1; }

if [ "$fresh" = 1 ] || [ ! -e style9.apfs ]; then
	cp "$root/obj/style9.apfs" style9.apfs || exit 1
fi
[ -e scratch.img ] || cp "$root/obj/scratch.img" scratch.img || exit 1

# ips is the TSC's rate, an instruction a cycle; the kernel measures it.
cat > bochsrc.txt <<EOF
memory: guest=128, host=128
cpu: count=$cpus, model=$model, ips=80000000, quantum=16, reset_on_triple_fault=0
romimage: file=$share/BIOS-bochs-latest
vgaromimage: file=$vgabios
display_library: nogui
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, path=style9.apfs, mode=flat
ata0-slave: type=disk, path=scratch.img, mode=flat
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata1-master: type=cdrom, path=style9.iso, status=inserted
boot: cdrom
com1: enabled=1, mode=file, dev=serial.txt
log: bochs.log
panic: action=fatal
error: action=report
info: action=report
debug: action=ignore
clock: sync=none, time0=utc
EOF

# A Bochs that was killed leaves its image locks, and the next refuses them.
# One still running here owns them: taking them away would put two on one
# volume.
for p in $(pgrep -x bochs); do
	if [ "$(readlink "/proc/$p/cwd")" = "$work" ]; then
		echo "bochs.sh: Bochs $p is still running in $work" >&2
		exit 1
	fi
done
rm -f serial.txt bochs.log ./*.lock

"$bochs" -q -f bochsrc.txt > bochs.out 2>&1 &
pid=$!
# However this script ends -- an interrupt reaches it and not a background
# child -- Bochs must not outlive it.
trap 'kill $pid 2>/dev/null' EXIT
trap 'exit 130' INT TERM
t0=$(date +%s)
why="TIMED OUT after $secs s"
while [ $(($(date +%s) - t0)) -lt "$secs" ]; do
	sleep 2
	if ! kill -0 $pid 2>/dev/null; then
		why="Bochs exited"
		break
	fi
	# The last thing the boot does on its own, as accept.ps1 waits for it.
	if grep -aq '\[demo\.sh\] done' serial.txt 2>/dev/null; then
		sleep 6
		why=done
		break
	fi
	if grep -aqE 'kernel panic|double fault|\*\*\* #|ddb>' serial.txt \
	    2>/dev/null; then
		sleep 4
		why="the kernel stopped"
		break
	fi
done
kill $pid 2>/dev/null
wait $pid 2>/dev/null
rm -f ./*.lock
cp serial.txt "$root/serial-bochs.log" 2>/dev/null

if ! grep -aq 'disk0 at ' serial.txt 2>/dev/null; then
	echo "[bochs] the kernel never reported a drive -- it ran against" \
	    "nothing ($why)"
	grep -a '>>PANIC<<' bochs.log | head -3
	exit 1
fi

# Counted as accept.ps1 counts, case and all.
pass=$(grep -ac 'PASS' serial.txt)
fail=$(grep -ac 'FAIL' serial.txt)
panic=$(grep -aci 'panic' serial.txt)
died=$(grep -ac 'with no parent to tell' serial.txt)
echo "[bochs] $model x$cpus, $(($(date +%s) - t0)) s ($why):" \
    "$pass PASS / $fail FAIL / $panic panic / $died DIED"
grep -a 'FAIL' serial.txt | sed 's/^/    /'
grep -a 'with no parent to tell' serial.txt | sed 's/^/    /'

/usr/sbin/apfsck -c style9.apfs > apfsck.log 2>&1
rc=$?
echo "[bochs] apfsck exit $rc"
[ $rc -eq 0 ] || sed 's/^/    /' apfsck.log
[ "$why" = done ] && [ "$fail" -eq 0 ] && [ "$panic" -eq 0 ] &&
    [ "$died" -eq 0 ] && [ $rc -eq 0 ]
