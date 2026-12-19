# MINIX 3 — Modern Desktop Support

This fork of [MINIX 3](https://www.minix3.org) (release 4.0.0) gives MINIX
the system interfaces a modern desktop needs, the ones Linux provides,
while keeping it a microkernel: drivers and servers stay isolated,
restartable processes.

It is the operating system of **[HyprMinix](https://github.com/hyprminix/hyprminix)**,
MINIX with a [Hyprland](https://hyprland.org) desktop, a terminal, a web
browser and a package manager. **To try it, download the HyprMinix image:**
see the [quick start](https://github.com/hyprminix/hyprminix#quick-start).

| Repository | What it is |
|---|---|
| hyprminix/minix (this one) | the operating system |
| [hyprminix/minix-ports](https://github.com/hyprminix/minix-ports) | ported software (Hyprland, Mesa, WebKit, toolchains, Rust, Go, …), the `mpkg` package manager, the package repository |
| [hyprminix/hyprminix](https://github.com/hyprminix/hyprminix) | the distribution: desktop session, branding, images |

> **Status:** a working desktop in QEMU on x86-64: Hyprland with
> animations and blur (Mesa llvmpipe), terminals, WebKit, git, neovim,
> Python, Rust and Go programs. The desktop uses one CPU by default.
> [Experimental SMP](docs/amd64.md#experimental-multiprocess-scheduling)
> is available in a separate build. Real-hardware graphics and audio
> are still missing. See the [Roadmap](#roadmap).

---

## Mission

Give MINIX 3 the system interfaces that modern desktop software expects,
so that unmodified or lightly patched open-source desktop software
(Wayland compositors, toolkits, terminals, GL) builds and runs on it.

Linux desktop software uses Linux interfaces beyond POSIX:
- `epoll`, `eventfd`, `timerfd`, `signalfd`
- writable shared memory mappings
- DRM/KMS for display
- evdev/libinput for input
- logind/libseat for seat management
- udev for device discovery
- dma-buf for buffer sharing
- real threads

This project builds each of these on MINIX. Where possible, a piece is a
library or user-space driver. A change to the core servers is made only
when the feature cannot work without it.

## Vision

A MINIX that runs a modern graphical desktop: a reliable, inspectable
microkernel system that people can actually use day to day, and a
platform for showing that a fault-isolating design and a modern user
experience are compatible.

In concrete terms:

1. **Same desktop interfaces as Linux.** A program written against the
   Linux desktop stack (Wayland, libdrm, libinput, Mesa, pthreads)
   compiles for MINIX with a cross toolchain and small, documented
   patches. The patches should get smaller over time.
2. **Microkernel properties kept.** Graphics, input and seat services are
   ordinary isolated MINIX processes that the reincarnation server can
   restart. A crashing display driver should not take the system down.
3. **Tested at every step.** Every feature ships with in-guest regression
   tests and a reproducible gate run in a headless QEMU harness. "It
   booted once" is not a result.
4. **Upstream-quality changes.** In-tree work follows MINIX and NetBSD
   conventions: set lists, `system.conf` privileges, `docs/UPDATING`
   entries and `#ifdef __minix` guards in NetBSD-derived code. That way it
   stays reviewable and could be sent upstream.

### Linux parity scorecard

This compares what the Linux desktop stack relies on with what this fork
has. Status: ✅ done, 🟡 partial or emulated, ❌ missing.

| Capability | Linux | MINIX (this fork) |
|---|---|---|
| Modern toolchains | gcc/clang, Rust, Go | ✅ gcc 13.3 + binutils 2.43 cross toolchain; Rust nightly with std; Go |
| Threads | 1:1 kernel threads | ✅ kernel threads behind `libpthread`, ELF TLS on amd64, one CPU per process |
| `eventfd` / `timerfd` / `signalfd` | kernel | 🟡 libc emulation (socketpair, multiplexed itimer, pipe) |
| `epoll` | kernel | 🟡 libc emulation over `poll()`; level-triggered only; epoll fds can be polled and nested |
| POSIX shm + writable `MAP_SHARED` files | ✅ | 🟡 works, including sparse files; changes are not written back to disk |
| `mmap` of device memory | ✅ | ✅ character-device `mmap` (`FIOMMAP`) with VM privilege checks |
| DRM/KMS display | DRM drivers | 🟡 "DRM-lite" `/dev/drm0` for QEMU's Bochs/stdvga card: dumb buffers, mode setting, page flips, vblank events, PRIME buffer sharing; libdrm emulates the KMS API |
| Wayland compositor | ✅ | ✅ Hyprland (wlroots) and Weston |
| OpenGL / EGL / GBM | Mesa + GPU | 🟡 Mesa 24 llvmpipe (software), EGL and GBM over DRM-lite |
| Input (evdev/libinput) | ✅ | ✅ evdev devices in the input server, libevdev and libinput; PS/2 keyboard and mouse with wheel |
| Seat/session (logind, libseat) | ✅ | 🟡 libseat with its no-op backend; no VT switching |
| Device discovery (udev) | ✅ | 🟡 `libudev-minix`: the libudev API over a fixed device list; no hotplug |
| Packages | apt, dnf, … | ✅ `mpkg` with signed repositories |
| GPU acceleration, real hardware display | ✅ | ❌ QEMU's display only |
| SMP | ✅ | 🟡 opt-in amd64 scheduling across CPUs for processes and threads |
| Audio, USB HID, power management | ✅ | ❌ not started |

---

## Roadmap

Each phase has a gate: a test that must pass inside MINIX under QEMU
before the phase counts as done.

| Phase | Goal | Status |
|---|---|---|
| 0 | Headless QEMU test harness | ✅ |
| 1 | Modern cross toolchain (gcc 13) | ✅ |
| 2 | libc and VM gaps: event fds, shm, writable shared `mmap` | ✅ |
| 3 | Graphics device: DRM-lite driver, device `mmap`, libdrm | ✅ |
| 4 | Wayland library stack, epoll, pthread compatibility | ✅ |
| 5 | Input: evdev, libinput, libseat, libudev replacement | ✅ |
| 6 | Weston with software rendering | ✅ |
| 7 | OpenGL: Mesa, EGL, GBM | ✅ |
| 8 | **Hyprland**: PRIME, wlroots, Hyprland | ✅ |
| 9 | Session: foot, fonts, configuration, desktop image | ✅ |
| 10 | Applications: git, vim, links, NetSurf | ✅ |
| 11 | Desktop polish: Waybar, wallpaper, mouse wheel, … | 🚧 ongoing |
| 12 | Faster graphics: llvmpipe | ✅ |
| 13 | Kernel threads; WPE WebKit browser | ✅ |
| 14 | Rust target and Rust programs | 🚧 std and crates work; more ports |
| 15 | kitty terminal | ✅ |
| 16 | Go | ✅ |
| 17 | Package manager (`mpkg`), desktop from packages, the HyprMinix distribution | ✅ |
| 18 | amd64 SMP | 🟡 cross-CPU TLB invalidation tested in QEMU, desktop and runtime checks pending |

The amd64 (x86-64) port is the main architecture. i386 support stays in
the tree but is no longer built or tested. Other possible next steps
include display drivers for real hardware, audio, more ports (Firefox
needs Rust), and shrinking the patch set.

---

## Building from source

All host-side work runs inside a Docker container (`minix-dev`, Debian
12), so build results do not depend on the host distribution. Details:
[`docker/README.md`](docker/README.md).

```sh
git clone https://github.com/hyprminix/minix.git
git clone https://github.com/hyprminix/minix-ports.git
cd minix
docker/dev.sh image                    # one-time: the dev container

# The OS and a bootable disk image (-> minix_amd64.img)
docker/dev.sh env ARCH=amd64 OBJ=../obj.docker.amd64 JOBS=$(nproc) \
    ./releasetools/x86_hdimage.sh

# Boot it headless and run a command inside
docker/dev.sh ./releasetools/x86_qemu.py --arch amd64 --raw --cmd 'uname -a'
```

The image comes with `mpkg` when the ports have been built (see below);
on a network, `mpkg install minix-desktop` turns it into the desktop.

The ports, the cross toolchains and the packages are built in
`../minix-ports`: see its
[README](https://github.com/hyprminix/minix-ports#readme). In short,
`build-toolchain.sh` and `build-port.sh <name>` build and
`pkg/mkpkgs.py` packages. The desktop image and the downloadable image
are made in the [hyprminix](https://github.com/hyprminix/hyprminix)
repository.

**Distributions.** `x86_hdimage.sh` takes `DISTRO_HOOK=<script>`: run on
the image's root directory before the file systems are made, it changes
or adds files (its name in the boot menu, `/etc/os-release`, motd, …);
the image's file lists follow. `update_bootcfg` names boot menu entries
after `NAME` in `/etc/os-release`. HyprMinix's is
[`branding/brand.sh`](https://github.com/hyprminix/hyprminix/blob/main/branding/brand.sh).

### Tests

`releasetools/x86_qemu.py` boots an image headless, logs in over a
serial console, can attach a disk with test files (`--payload`), runs
`--cmd` commands and checks for `--expect` text; it can capture the
screen and send keys and mouse input. Exit status 0 means every command
succeeded. All gates use it (`test-*.sh` in minix-ports). The MINIX
regression suite runs inside the guest:
`cd /usr/tests/minix-posix && ./run`.

---

## What changed in the OS

The full list is in [`PLAN.md`](PLAN.md); upgrade notes are in
[`docs/UPDATING`](docs/UPDATING), the amd64 port in
[`docs/amd64.md`](docs/amd64.md).

- **amd64:** a native 64-bit (LP64) port of the kernel, servers, drivers,
  libraries and boot path.
- **Threads:** kernel-scheduled threads (each thread a process-table
  slot in the kernel and the servers, sharing its leader's address
  space), `libpthread` on top, ELF thread-local storage.
- **VM / VFS:** writable `MAP_SHARED` file mappings; `mmap()` of
  character devices (`FIOMMAP`); `MAP_ALIGNED`, `mprotect` with
  `PROT_NONE` guard pages; `*at()` system calls.
- **Kernel:** fixed stale copy windows that sent system call results to
  the wrong memory, and idle freezes under KVM.
- **libc:** `eventfd`, `timerfd`, `signalfd`, `epoll`, `shm_open`,
  `sigaltstack` with `SA_SIGINFO`, `posix_memalign`, and more.
- **Drivers:** `bochs`, the DRM-lite display driver for QEMU's
  Bochs/stdvga card (`/dev/drm0`); evdev devices in the input server;
  PS/2 mouse wheel.
- **Networking:** base `ftp` and libfetch work with GitHub's HTTPS
  downloads.
- **Release:** 4.0.0; the image comes with `mpkg`; distributions brand
  images with `DISTRO_HOOK`.
- **Tests:** new regression tests `test95` and up (shared mmap, event
  fds, device mmap, epoll, evdev, threads, …).

## Repository layout

The tree has NetBSD's source layout. Most top-level directories (`bin`,
`lib`, `usr.bin`, `sys`, `external`, …) are NetBSD userland and build
infrastructure. MINIX-specific code is under `minix/`:

| Path | Contents |
|---|---|
| `minix/kernel/` | the microkernel |
| `minix/servers/` | system servers: `pm`, `vfs`, `vm`, `rs`, `ds`, … |
| `minix/drivers/` | device drivers, each its own process (including `video/bochs`) |
| `minix/fs/` | file system servers |
| `minix/lib/` | MINIX libraries (`libsys`, driver frameworks, libc parts, `libmthread`) |
| `minix/tests/` | MINIX regression suite (runs inside the guest) |
| `releasetools/` | image builders and the QEMU harness |
| `docker/` | container dev environment |
| `PLAN.md` | roadmap, status and known pitfalls |

## Contributing

- Every installed file must be listed in `distrib/sets/lists/`, or the
  release build fails its file-list check.
- New tests go in `minix/tests/Makefile` and the `alltests` list in
  `minix/tests/run`.
- A new or changed service needs its privileges declared in
  `system.conf`.
- Record changes that affect upgrades in `docs/UPDATING`.

## License and credits

MINIX 3 is © Vrije Universiteit Amsterdam and contributors, under a
BSD-style license (see [`LICENSE`](LICENSE)). The NetBSD-derived parts
keep their original licenses. Ported third-party software keeps its own
license.

This project builds on the work of the MINIX 3 team and the Stichting
MINIX Research Foundation.
