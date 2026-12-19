#!/bin/sh
# Build an experimental boot directory against an existing amd64 release.
# Run from the source root inside docker/dev.sh. Keep the normal modules,
# ramdisk, kernel objects and disk image intact.
set -eu

obj=$(realpath "${1:-../obj.docker.amd64}")
work="$PWD/.harness/amd64-smp8"
set -- "$obj"/tooldir.*/bin/nbmake-amd64
if [ "$#" -ne 1 ] || [ ! -x "$1" ]; then
	echo "Expected one nbmake-amd64 under $obj" >&2
	exit 1
fi
nb=$1
mkdir -p "$work/boot" "$work/ramdisk"
build() {
	src=$1
	shift
	dir="$work/${src##*/}"
	mkdir -p "$dir"
	"$nb" -C "minix/$src" -j"${JOBS:-8}" MAKEOBJDIR="$dir" "$@" dependall
}

# Refresh the installed VMCTL and syslib headers.
"$nb" -C minix/include includes
build kernel CONFIG_SMP=yes CONFIG_MAX_CPUS=8
build servers/pm
build servers/sched CONFIG_SMP=yes CONFIG_MAX_CPUS=8
build servers/mib
build servers/vm
build servers/vfs
build fs/procfs

# Keep the pthread regression on the same userland as the source tree. The
# disk image's older libpthread otherwise remains in use behind the modules.
mkdir -p "$work/libpthread"
"$nb" -C lib/libpthread -j"${JOBS:-8}" MAKEOBJDIR="$work/libpthread" dependall
# libc too: sigreturn() used one static message for all threads.
mkdir -p "$work/libc"
"$nb" -C lib/libc -j"${JOBS:-8}" MAKEOBJDIR="$work/libc" dependall
mkdir -p "$work/ld.elf_so"
"$nb" -C libexec/ld.elf_so -j"${JOBS:-8}" MAKEOBJDIR="$work/ld.elf_so" \
    CLIBOBJ="$obj/lib/libc" dependall

# procfs is started from the memory driver's embedded ramdisk. The
# prototype refers to the other files relative to the release ramdisk.
(
	cd "$obj/minix/drivers/storage/ramdisk"
	awk -v procfs="$work/procfs/procfs" '
		$1 == "procfs" && NF == 5 { $5 = procfs; found = 1 }
		{ print }
		END { if (!found) exit 1 }
	' proto.gen > "$work/ramdisk/proto"
	"${nb%/*}/nbmkfs.mfs" "$work/ramdisk/image" "$work/ramdisk/proto"
)
build drivers/storage/memory

cp "$obj"/destdir.amd64/boot/minix/.temp/mod* "$work/boot/"
cp "$work/kernel/kernel" "$work/boot/kernel"
cp "$work/pm/pm" "$work/boot/mod03_pm"
cp "$work/sched/sched" "$work/boot/mod04_sched"
cp "$work/memory/memory" "$work/boot/mod06_memory"
cp "$work/mib/mib" "$work/boot/mod08_mib"
cp "$work/vm/vm" "$work/boot/mod09_vm"
cp "$work/vfs/vfs" "$work/boot/mod05_vfs"
mkdir -p "$work/payload" "$work/tests"
# Link flags determine whether libm stays loaded for test111f; relink even
# when an earlier object directory considers the binary up to date.
rm -f "$work/tests/test111"
"$nb" -C minix/tests MAKEOBJDIR="$work/tests" test110 test111
cp "$work/tests/test110" "$work/tests/test111" "$work/payload/"
cp "$work/libpthread/libpthread.so.1" "$work/payload/"
cp "$work/libc/libc.so.12" "$work/payload/"
cp "$work/ld.elf_so/ld.elf_so" "$work/payload/"
root="$obj/destdir.amd64"
"${nb%/*}/x86_64-elf64-minix-clang" --sysroot="$root" -L"$root/usr/lib" \
    -O2 -Wall -static -o "$work/payload/tlb" releasetools/amd64_smp_tlb.c -lpthread
echo "SMP boot modules in $work/boot and guest tests in $work/payload"
echo "Run test111 with LD_LIBRARY_PATH=/mnt to use the rebuilt libpthread"
echo "Install the rebuilt rtld in the snapshot with: cp /mnt/ld.elf_so /usr/libexec/ld.elf_so.new && mv -f /usr/libexec/ld.elf_so.new /usr/libexec/ld.elf_so"
echo "and libc with: cp /mnt/libc.so.12 /usr/lib/libc.so.12.new && mv -f /usr/lib/libc.so.12.new \$(readlink -f /usr/lib/libc.so.12)"
