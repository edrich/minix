# MINIX amd64 port

Status as of 2026-12-01: a complete amd64 (x86_64, LP64) system builds with
`build.sh`-style `release` into a disk image that boots by itself (the i386
boot loader loads the amd64 kernel), under QEMU (KVM or TCG) to a multiuser
login on the console or serial.  It passes the minix-posix suite at the i386
baseline, networks with the drivers for QEMU's emulated cards, and runs
with more than 4GB of memory (details below).  The out-of-tree GCC 13.3 /
binutils 2.43.1 toolchain, the foundational Wayland/libffi/pixman/
xkbcommon ports, libdrm, and Mesa/softpipe build for amd64 and pass their
in-guest gates, including DRM modesetting, PRIME, page flips, and EGL
surfaceless, dma-buf, and GBM rendering with screendump checks.  The input
stack, Weston, wlroots, Hyprland, foot, and the git/curl/OpenSSL, vim,
Links, and NetSurf applications also build.  The input, Weston pixman/GL,
tinywl, Hyprland/hyprctl, render-path, mouse, terminal, desktop session, and
application gates pass.

## Design in brief

* Triple `x86_64-elf64-minix`, `MACHINE=amd64`, `MACHINE_ARCH=x86_64`; the
  in-tree clang 3.6 and binutils 2.23 have an x86_64 MINIX target.  With
  `-m32` they build i386 code (the boot code).
* Messages are 128 bytes on LP64 (8-byte header, 120-byte payload) and 64
  bytes on ILP32; no message type was repacked
  (`minix/include/minix/ipcconst.h`).
* Kernel (`minix/kernel/arch/x86_64`): linked in the top 2GB and repackaged
  as ELF32 for Multiboot loaders; a 32-bit stub enters long mode.  All
  physical memory is direct-mapped in the kernel half, which replaces the
  i386 temporary mapping windows.  Traps use software interrupts only; PIC
  and PIT by default, with opt-in APIC and multiprocessor scheduling.
  Contexts that would return to a noncanonical address
  become SIGSEGV; `sigreturn` validates the context before using it.
* Boot: the 32-bit boot code (`sys/arch/i386/stand`: mbr, bootxx,
  boot_monitor) is built for amd64 too and loads the ELF32 kernel container
  and the modules as on i386.  On x86_64 it links a minimal i386 libkern
  (`sys/lib/libkern`) instead of the system's libminc.
* VM (`minix/servers/vm/arch/x86_64/pagetable_x86_64.c`): 4-level tables
  behind the existing `pt_*` interface, using a direct map of physical
  memory that the kernel gives VM.  Physically contiguous memory
  (`alloc_contig`, for device DMA) is allocated below 4GB.
* Userland is static by default as on i386; `ld.elf_so` works for the
  dynamically linked tests and processes `.init_array`/`.fini_array` on
  both x86 architectures.  test63 has an explicit shared-object constructor
  check.  No TLS, as on i386.

## Test results (2026-11-27)

minix-posix suite on amd64 (QEMU/KVM, 256MB, booted from the disk image):
**112 passed, 1 failed** (`isofs`, which fails on i386 too): the same as
the i386 baseline.  test64's out-of-memory messages and the VND diagnostics
are expected, as on i386.  i386 with all of the branch's changes: 112
passed, only `isofs` failed (baseline).  The full disk-boot suite was
repeated on 2026-11-29 after enabling `.init_array` in amd64 ld.elf_so, with
the same 112/1 result (`minix-ports/tests/last-amd64-full-after-initarray.log`).

NetBSD ATF tests (`cd /usr/tests && kyua test`, about an hour): 2552 of
3023 test cases pass on both architectures, and every case that fails on
amd64 also fails on i386 (most failures are kyua's own self-tests).  The
comparison found a use-after-free in sh (a running function redefined by a
sourced file), fixed, which crashed only on amd64.

Networking (DHCP, ping, an HTTP download from the host) works with QEMU's
e1000, virtio-net-pci, rtl8139, pcnet and ne2k_pci cards.

With 6GB of memory (about 2GB of it above 4GB): all of it is used; network
DMA, disk I/O (files read back match the build) and the memory tests 64,
74 and 87 work.

Earlier failures, for reference: test101 failed late in the suite because
calloc() zeroed all of a large allocation that started below the heap's old
high-water mark (it now clears only the reused part); test94 failed about
one run in three because the test aligned its BPF packet size arithmetic
differently from the capture code, which only matters on LP64.

## Build and test

All builds run in `docker/dev.sh`.  The object tree is `../obj.docker.amd64`.
Use that tree's `tooldir.*/bin/nbmake-amd64` (the tool directory name
contains the host kernel version: after a host kernel update build.sh would
build a new one, so name the existing one explicitly).

```sh
# first time: the cross toolchain
docker/dev.sh sh build.sh -m amd64 -O ../obj.docker.amd64 -U -u tools

# whole system + release sets + boot modules, then the disk image
T=$(realpath ../obj.docker.amd64/tooldir.*/bin)    # exactly one tooldir
docker/dev.sh $T/nbmake-amd64 -j12 build
docker/dev.sh $T/nbmake-amd64 -j12 release
docker/dev.sh env ARCH=amd64 OBJ=../obj.docker.amd64 CROSS_TOOLS=$T \
    CREATE_IMAGE_ONLY=1 ./releasetools/x86_hdimage.sh   # -> minix_amd64.img

# the image boots by itself
qemu-system-x86_64 -enable-kvm -m 256 -hda minix_amd64.img

# harness: boot (via -kernel, or --diskboot through the image's own boot
# loader), log in over serial, run commands
docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --raw \
    --cmd 'uname -mp' --expect amd64
docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --diskboot --raw \
    --cmd 'uname -mp' --expect amd64

# full regression suite (about 25 minutes)
docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --diskboot --raw \
    --timeout 3600 --cmd 'cd /usr/tests/minix-posix && ./run'

# networking (--nic: e1000, virtio-net-pci, rtl8139, pcnet, ne2k_pci),
# memory above 4GB (--mem, in MB)
docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --net --nic rtl8139 \
    --mem 6144 --raw --cmd 'dhcpcd -qM -4 rl0; ping -c 3 10.0.2.2'

# ramdisk-only boot smoke test (no disk), optionally with test programs
docker/dev.sh python3 releasetools/x86_boot_smoke.py --obj ../obj.docker.amd64 \
    --log .harness/amd64-smoke.log
```

### Secondary CPU startup

The default kernel uses the 8259 PIC and PIT. With `no_apic=0` it uses the
local and I/O APICs. A kernel built with `CONFIG_SMP=yes` and a CPU limit
above one also starts enabled xAPIC processors listed in the ACPI MADT.
Add `no_smp=1` to use the APIC on the boot CPU alone.

The boot CPU sends INIT and startup IPIs one processor at a time. A
trampoline below 1 MB switches each application processor (AP) to long
mode using a separate page table. Each AP loads a private GDT, TSS,
kernel stack, double-fault stack and GS base. By default the APs then halt
with interrupts disabled. In this mode only the boot CPU is available for
scheduling and the single-CPU userland and boot modules work unchanged.

Build a separate kernel against an existing amd64 release and check its
APs in QEMU. Start with an empty object directory when changing CPU
limits or switching between SMP and single-CPU builds.

```sh
T=$(realpath ../obj.docker.amd64/tooldir.*/bin)
D="$PWD/.harness/amd64-smp"
mkdir -p "$D/kernel" "$D/boot"
docker/dev.sh "$T/nbmake-amd64" -C minix/kernel -j12 \
    MAKEOBJDIR="$D/kernel" CONFIG_SMP=yes CONFIG_MAX_CPUS=8 dependall
cp "$D/kernel/kernel" ../obj.docker.amd64/destdir.amd64/boot/minix/.temp/mod* "$D/boot/"
for n in 2 4; do
    docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --raw \
        --bootdir "$D/boot" --kargs no_apic=0 --smp "$n" --check-parked-aps \
        --cmd 'uname -mp' --expect amd64 --cmd 'cat /proc/cpuinfo' \
        --log "$D/boot-$n.log" || exit 1
done
```

The harness checks the QEMU register dump after login and the guest
commands. Each AP must be halted in 64-bit kernel mode with interrupts
off and have its own stack, GS base, GDT and TSS.

### Experimental multiprocess scheduling

Use `no_apic=0 smp_sched=1` with the matching kernel and services below
to run processes and threads across CPUs. Once VM installs its page
table, the APs start local timers and join the scheduler. Kernel work is
serialized by the big kernel lock. The boot CPU keeps time and runs
init and system services. SCHED assigns each new ordinary process to the
CPU with the fewest assigned processes. With three or more CPUs it leaves
the boot CPU to the services: a user process there runs only when PM, VFS
and the drivers are idle, and a busy client on an AP can keep them busy
indefinitely. With two CPUs it uses both. SCHED keeps the assignment across
time slices and priority changes. Idle APs keep their local timers periodic
and halt with interrupts enabled. A scheduling IPI wakes them when work arrives.

Every cross-CPU wakeup costs an IPI, and under a hypervisor each xAPIC
register access is a VM exit. The kernel therefore sends an IPI with just
the two ICR writes. On QEMU/KVM a pipe round trip between processes on two
APs takes about 90 us and a signal round trip about 165 us, against about
17 us and 12 us when both run on one CPU. Signal-heavy workloads such as
test79 are therefore several times slower than on one CPU.

Threads can share a page table across CPUs. When VM changes access
rights or replaces a present mapping, it asks the kernel to invalidate
translations for that page table. The kernel tracks the physical root
loaded in CR3 on each CPU and waits for each affected CPU to reload CR3
before returning. VM completes invalidation before it returns from
`mprotect` or releases unmapped frames for reuse.

Boot the kernel and VM together. Until VM confirms support by flushing
its own root, the kernel reports one CPU to SCHED and rejects explicit
requests to schedule work on secondary CPUs. An older VM therefore
keeps user processes on the boot CPU. Use a disposable guest for testing
and keep the default single-CPU boot for normal use.

Run from the source root after building an amd64 release and disk image.
The helper refreshes the release sysroot's MINIX headers and builds a
separate kernel and services under `.harness/amd64-smp8`. It embeds the
new procfs in the memory driver and builds the TLB regression, test110 and
test111 as guest programs. The payload also carries the matching libpthread
and rtld. The installed boot modules and disk image stay intact.

```sh
docker/dev.sh sh releasetools/amd64_smp_build.sh
D="$PWD/.harness/amd64-smp8"
for n in 2 4; do
    docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --payload "$D/payload" \
        --bootdir "$D/boot" --kargs 'no_apic=0 smp_sched=1' --smp "$n" \
        --cmd /mnt/tlb --expect 'SMP TLB passed on APIC' \
        --cmd 'cp /mnt/ld.elf_so /usr/libexec/ld.elf_so.new && mv -f /usr/libexec/ld.elf_so.new /usr/libexec/ld.elf_so' \
        --cmd 'cd /tmp && LD_LIBRARY_PATH=/mnt /mnt/test111' \
        --expect 'Test 111 ok' \
        --cmd 'sysctl hw.ncpu hw.ncpuonline kern.cp_time' \
        --expect "hw.ncpu = $n" --expect "hw.ncpuonline = $n" \
        --cmd 'cat /proc/cpuinfo' --cmd 'ps -axo pid,cpuid,comm' \
        --check-smp --timeout 160 --log "$D/schedule-$n.log" || exit 1
done
```

The TLB test primes a writable mapping on an AP. A thread on another
CPU asks VM, on the boot CPU, to change the mapping. The test checks the fault address and page
contents for read-only and inaccessible mappings, then checks fixed
remapping and fork copy-on-write isolation. Before test111, the command
atomically renames the rebuilt rtld into the disposable root snapshot;
`LD_LIBRARY_PATH=/mnt` selects the rebuilt libpthread. The base image is
not modified.

The harness samples QEMU registers before, during and after a group of
CPU-bound shell jobs. All CPUs must start in interruptible idle, run
user code with distinct page tables in the same sample (with three or
more CPUs, all APs; the boot CPU then runs only services), and return to
interruptible idle. The guest then powers off. To check the parked APs
with these modules, use the secondary CPU startup command above with
`D="$PWD/.harness/amd64-smp8"`.

### Modern out-of-tree toolchain

`../minix-ports` can build its binutils 2.43.1 + GCC 13.3.0 toolchain for
amd64 without overwriting the i386 products.  Run these from this checkout:

```sh
docker/dev.sh env ARCH=amd64 ../minix-ports/build-toolchain.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/mksysroot.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/test-toolchain.sh

# Foundational Wayland stack and its in-guest gate
for p in libffi wayland wayland-protocols pixman xkeyboard-config libxkbcommon; do
    docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh "$p" || exit
done
docker/dev.sh env ARCH=amd64 ../minix-ports/test-wayland.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh libdrm
docker/dev.sh env ARCH=amd64 ../minix-ports/test-drm.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh mesa
docker/dev.sh env ARCH=amd64 ../minix-ports/test-gl.sh

# Input stack, wlroots/tinywl, and its weston-simple-egl client
for p in libevdev mtdev libudev-minix libinput libseat wlroots \
    os-pc libpng freetype fontconfig cairo dejavu-fonts libdisplay-info weston; do
    docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh "$p" || exit
done
docker/dev.sh env ARCH=amd64 ../minix-ports/test-input.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/test-weston.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/test-weston-gl.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/test-wlroots.sh
docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh hyprland
# The LP64 Hyprland + softpipe-client workload uses 512 MB (the gate's default).
docker/dev.sh env ARCH=amd64 ../minix-ports/test-hyprland.sh

# Terminal, applications, and the unprivileged desktop session
for p in tllist fcft foot zlib openssl curl git vim links libjpeg-turbo netsurf; do
    docker/dev.sh env ARCH=amd64 ../minix-ports/build-port.sh "$p" || exit
done
for t in blit foot mouse git vim links netsurf desktop; do
    docker/dev.sh env ARCH=amd64 ../minix-ports/test-$t.sh || exit
done
docker/dev.sh env ARCH=amd64 SPROF=1 ../minix-ports/test-perf.sh
```

The outputs are `build/amd64/`, `tc/amd64/`, `rootfs-amd64/`, and
`sysroot-amd64/` in `../minix-ports`.  On 2026-11-29 the gate passed on both
architectures: C and C++ static/dynamic executables, LP64 sizes and 64-bit
arithmetic, iostream/STL/exceptions, C++20 threads, and shared-libgcc
unwinding/emutls.  The amd64 target enables `dl_iterate_phdr()` and
`PT_GNU_EH_FRAME` in the shared unwinder; without that, shared-libgcc C++
exceptions terminate instead of reaching their catch blocks.  The Wayland
compositor/client gate also passes on both architectures.  On amd64 it needs
the `.init_array` support in ld.elf_so: pixman otherwise starts with a null
implementation chain and leaves filled buffers untouched.  On 2026-11-30 the
Weston headless and DRM gates also passed on both architectures with pixman
and GL rendering, including weston-terminal keyboard input, weston-simple-egl,
and pixel-checked desktop screendumps (`minix-ports/tests/last-weston-gate-amd64.log`
and `last-weston-gl-gate-amd64.log`).  On 2026-12-01 the blit, foot, mouse,
full networked git, vim, Links, and NetSurf gates passed on both
architectures.  The desktop gate also passed on both: `ARCH=amd64` prepares
`build/amd64/desktop/minix-desktop.img` and checks the unprivileged `desk`
session, foot input, client crash without a core dump, and rc.d autostart.
The performance probe and its sampling profiler also ran on both architectures
with `SPROF=1`, producing resolved softpipe symbols and no lost samples.

`--diskboot` uses SeaBIOS's serial console (fw_cfg `etc/sercon-port`) to
drive the boot monitor: it picks "Drop to boot prompt" and types the
`load_mods`/`multiboot` commands with its kernel arguments.  Without it the
harness loads `destdir.amd64/boot/minix/.temp` with QEMU's `-kernel`/
`-initrd`.  `kernel` there is the ELF32 container; `minix/kernel/kernel.elf64`
in the object tree has the symbols.

To audit code for LP64 truncations, build with `MINIX_LP64_AUDIT=yes`
(`-Wshorten-64-to-32` as a warning) and read the warnings.

## LP64 bug classes found so far

Most porting bugs fell into a few patterns, worth checking for in code that
has not been exercised on amd64 yet:

* Addresses or sizes in 32-bit message fields or `int`/`u32_t` variables
  (exec `ps_strings`, the VFS-to-VM file mapping request and its length,
  ioctl requests with bit 31 set kept in an `int`).
* Pointers smuggled through a 32-bit `cp_grant_id_t` for requests from SELF
  (TTY kernel messages, libblockdriver partition reads in ahci, virtio_blk,
  vnd and floppy, libfsdriver's peek emulation).  Use the `iovec_t`/`ptr`
  view, or keep the full `iov_addr`.
* Pointers through 32-bit typedefs (lance's `Address`).
* `int` functions returning sentinels such as `NO_MEM`, which do not survive
  widening to a 64-bit type (VM's `findbit`).
* Hardware layouts declared with `phys_bytes` or `long` (at_wini PRD
  entries, lance's init block); device registers written with the low half
  of a 64-bit physical address only (ahci).
* `long` used to mean "32 bits" (`ex64lo`/`ex64hi`/`make64`, test66), and
  APIs that pass `long` values through `int` (ptrace).
* Latent bugs that i386 survives by luck, such as use-after-free where the
  freed memory happens not to be reused (sh functions): amd64's different
  allocation sizes and layout expose them.
* NetBSD x86_64 assembly calling functions that are C on MINIX without an
  ABI-aligned stack (`setjmp` -> `sigprocmask`), and compiler-generated SSE
  accesses to device memory (VGA text memory under KVM).
* Stack and slab sizes tuned for 32-bit objects (VFS worker stacks, VM
  slab size range, VM's VFS request state).
* Build dependencies: a Makefile listing objects in `SRCS` (trace) gets no
  header dependencies, so header changes leave stale objects.

## Remaining work

* SMP still needs sustained IPI stress testing and full desktop and
  runtime tests before it can become the default. The pthread regression
  includes genuine DSO unload/reload. The kernel reads ACPI tables for
  power-off, processor discovery and interrupt routing. The userland ACPI driver
  remains disabled (`MKACPI=no`).
* No `syscall`/`sysret` fast path or NX.
* Memory above 4GB: drivers that DMA from static buffers obtained with
  `sys_umap` rather than `alloc_contig` (dec21140A, fxp, audio) are not
  built for amd64 and would need care; ATAPI transfers to buffers above
  4GB use PIO.  Only tested up to 6GB.
* Drivers not built for amd64: the other network drivers (3c90x, atl2,
  dec21140A, dpeth, fxp, ip1000, rtl8169, vt6105; fxp does not work with
  QEMU's 8255x models on i386 either), audio, and other i386-only drivers.
* trace(1) prints no stack traces (`-s`) on amd64: `kernel.c` only knows
  the i386 frame layout.
* During test73 (VM secondary cache test) at_wini logs one "timeout on
  command 0xc8" (READ DMA) on amd64 in every run, never on i386; the retry
  succeeds and the test passes.
* `minix-ports` has an x86_64 GNU toolchain and generic autotools/Meson/
  CMake support.  libffi, Wayland, wayland-protocols, pixman,
  xkeyboard-config and libxkbcommon are built and the Wayland gate passes.
  libdrm is built; test97 and the DRM gate (including PRIME and the card
  screendump) pass on both x86 architectures.  Mesa/softpipe and its EGL
  surfaceless, dma-buf, and GBM gates also pass.  The input stack, Weston,
  and wlroots are built; the input and Weston headless/DRM gates pass with
  pixman and GL rendering, as does tinywl with weston-simple-egl, including
  the screendump checks.
  Hyprland and hyprctl pass with a tiled weston-simple-egl client, active
  border, and triangle screendump; this gate uses 512 MB on LP64.  The blit,
  foot, mouse, desktop, git, vim, Links, and NetSurf gates pass on both x86
  architectures.  `run-hyprland.sh` also supports amd64 and defaults to 512 MB.
  `test-perf.sh` and the sprof sampling/symbol-resolution tools support both
  architectures as well.
