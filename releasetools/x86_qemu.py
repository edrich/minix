#!/usr/bin/env python3
#
# x86_qemu.py - headless MINIX i386/amd64 QEMU test harness
#
# Boots minix_x86.img in QEMU via the multiboot path (kernel + modules from
# the release staging dir), redirects the MINIX console to a serial unix
# socket (boot arg console=tty00 => COM1, 115200 8N1), logs in as root
# (no password on stock images), optionally attaches an extra ext2 disk
# image built from a payload directory, runs shell commands inside the
# guest, and reports pass/fail via HARNESS markers in the serial log.
#
# This is the verification loop for all bare-metal-adjacent work that
# cannot run on the host (cross-compiled binaries, driver tests, ...).
#
# Usage:
#   x86_qemu.py [options] [--cmd "shell command" ...]
#
# Options:
#   --image PATH      boot disk image        (default: minix_x86.img in repo root)
#   --arch ARCH       i386 (default) or amd64: QEMU binary, objdir, image
#   --bootdir PATH    dir with kernel + mod* (default: ../obj.docker.<arch> or ../obj.<arch> destdir .temp)
#   --diskboot        boot through the image's own boot loader (bootxx +
#                     boot_monitor + boot.cfg) instead of loading the kernel
#                     and modules with QEMU's -kernel/-initrd.  SeaBIOS
#                     mirrors the BIOS console to the serial port (fw_cfg
#                     etc/sercon-port), so the harness picks "Drop to boot
#                     prompt" in the menu and types the boot command
#                     (kernel and modules from /boot/minix_default)
#   --payload DIR     directory whose contents are put on the ext2 test disk
#   --disk-free MB    extra free space on the test disk (default: 0; the
#                     disk has the payload, a quarter more and 16 MB)
#   --cmd CMD         shell command to run in the guest (repeatable); each
#                     command's exit status is checked
#   --expect TEXT     literal text that must appear in guest output (repeatable)
#   --timeout SEC     overall timeout        (default: 240)
#   --mem MB          guest memory           (default: 256)
#   --smp N           virtual CPUs (default 1)
#   --check-parked-aps  check amd64 AP registers after the guest commands
#   --check-smp       exercise user scheduling and interruptible idle on amd64
#   --screendump PPM  take a VGA screendump after the gate, before poweroff
#   --log FILE        serial log destination (default: x86_qemu.log)
#   --persist         write guest changes to the image itself; by default
#                     the image is attached with snapshot=on, so every run
#                     starts from the image as built (core dumps, /tmp
#                     files and installed payloads do not accumulate)
#   --keep            leave qemu running after the commands (implies exit 0
#                     once commands are sent; for interactive debugging)
#   --input NAME=CMDS inject input: whenever the guest prints a line
#                     "HARNESS:INPUT:NAME", send the ';'-separated QEMU
#                     monitor commands CMDS (e.g. "sendkey a", "mouse_move
#                     10 5", "mouse_button 1"; "sleep 0.5" pauses) - lets
#                     in-guest tests read keyboard/mouse input (repeatable)
#   -h,--help         show this text
#
# Exit status: 0 when every --cmd returned 0 in the guest, every --expect
# text was seen and the guest powered off by itself at the end (a guest
# still running 25 s after "poweroff" is killed and its VGA text shown:
# late shutdown panics print there, not on serial); 1 otherwise; 2 on
# infrastructure failure (qemu/mke2fs missing, serial handshake failed,
# timeout).
#
# Guest-side flow (driven over serial):
#   login: -> "root" -> shell -> mkdir /mnt; mount /dev/c0d<N> /mnt
#   -> sh /mnt/minix-harness.sh  (generated; runs cmds.txt, prints markers)
#   -> host sends "poweroff"
#
# QEMU storage topology note: the boot disk is IDE (at_wini, /dev/c0d0).
# Extra IDE drives on other positions hang/error under at_wini in QEMU, so
# the test disk is attached via virtio-blk: the harness starts the in-guest
# virtio_blk service onto /dev/c1d0 (a virtio instance serves only minors
# 0..4, i.e. drive 0 of the c1 series), then mounts it — the same trick the
# ramdisk rc uses for virtio root disks, plus `virtio_blk=no` on the kernel
# cmdline so the rc does not mistake the test disk for the root device.
#
# Markers (searched in the serial log):
#   HARNESS:CMD:RC:<rc>:<cmd>   per command
#   HARNESS:DONE:<worst-rc>     end of run
#

import argparse
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# Per architecture: QEMU binary, default image name.
ARCHES = {
    "i386": ("qemu-system-i386", "minix_x86.img"),
    "amd64": ("qemu-system-x86_64", "minix_amd64.img"),
}


def default_obj(arch):
    """Docker-built objdir is canonical since the docker/ workflow; fall
    back to a host build if that's what exists."""
    for cand in (f"obj.docker.{arch}", f"obj.{arch}"):
        p = os.path.normpath(os.path.join(REPO, "..", cand))
        if os.path.isdir(p):
            return p
    return os.path.normpath(os.path.join(REPO, "..", f"obj.docker.{arch}"))

GUEST_DRIVER = """\
#!/bin/sh
# generated by x86_qemu.py - do not edit
PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH
echo HARNESS:START
worst=0
while IFS= read -r cmd; do
    [ -z "$cmd" ] && continue
    echo "HARNESS:CMD:START:$cmd"
    sh -c "$cmd"
    rc=$?
    echo "HARNESS:CMD:RC:$rc:$cmd"
    [ $rc -ne 0 ] && worst=$rc
done < /mnt/harness-cmds.txt
echo "HARNESS:DONE:$worst"
"""


def fail(msg):
    print(f"x86_qemu: {msg}", file=sys.stderr)
    sys.exit(2)


class QemuMinix:
    completed = False   # the run got to the gate evaluation
    powered_off = True  # the guest shut down by itself (checked at the end)

    def __init__(self, args):
        self.args = args
        self.qemu = None
        self.serial = None
        self.buf = ""
        self.logf = open(args.log, "wb", buffering=0)
        self.inputs = {}
        for spec in args.input:
            name, _, cmds = spec.partition("=")
            self.inputs[name] = [c.strip() for c in cmds.split(";") if c.strip()]
        self.input_pos = 0

    def log(self, data: bytes):
        self.logf.write(data)
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()

    def spawn(self, testdisk):
        a = self.args
        bootdir = a.bootdir
        kernel = os.path.join(bootdir, "kernel")
        if a.diskboot:
            mods = []
        else:
            mods = sorted(f for f in os.listdir(bootdir) if f.startswith("mod"))
            if not os.path.exists(kernel) or not mods:
                fail(f"bootdir {bootdir} lacks kernel/mod* files")
        initrd = ",".join(mods)

        sockdir = tempfile.mkdtemp(prefix="x86_qemu-")
        self.sockdir = sockdir
        sersock = os.path.join(sockdir, "serial")
        monsock = os.path.join(sockdir, "monitor")

        append = "rootdevname=c0d0p0 console=tty00"
        if a.kargs:
            append += " " + a.kargs
        extra = []
        if a.smp > 1:
            extra += ["-smp", str(a.smp)]
        if testdisk:
            # ramdisk rc defaults to treating a found virtio disk as the
            # root device; we boot from IDE and attach the virtio test disk
            # later, in-guest, on demand.
            append += " virtio_blk=no"
            extra += ["-drive",
                      f"file={testdisk},format=raw,if=none,id=testdisk",
                      "-device", "virtio-blk-pci,drive=testdisk"]

        cmd = [
            ARCHES[a.arch][0],
            "-machine", "pc",
            "-m", str(a.mem),
            "-vga", "std",
            "-display", "none",
            "-no-reboot",
            "-serial", f"unix:{sersock},server=on,wait=off",
            "-monitor", f"unix:{monsock},server=on,wait=off",
            "-drive", f"file={a.image},format=raw,if=ide,index=0,media=disk"
                      + ("" if a.persist else ",snapshot=on"),
        ] + extra
        if a.diskboot:
            # SeaBIOS serial console: BIOS text output (the boot loader's
            # menu and prompt) is copied to COM1 and COM1 input is fed to
            # the BIOS keyboard.  The fw_cfg file holds the port, binary.
            port = os.path.join(sockdir, "sercon-port")
            with open(port, "wb") as f:
                f.write((0x3f8).to_bytes(2, "little"))
            cmd += ["-fw_cfg", f"name=etc/sercon-port,file={port}"]
            # start paused: output before the harness connects to the
            # serial socket is lost, and the menu appears within a second
            cmd += ["-S"]
            self.boot_args = append
        else:
            cmd += ["-kernel", kernel, "-initrd", initrd, "-append", append]
        if a.net:
            # user-mode (slirp) network: guest 10.0.2.15, gateway 10.0.2.2,
            # DNS 10.0.2.3.  The guest autostarts the e1000 driver (PCI
            # detection in /usr/etc/rc); the interface still needs
            # configuring, e.g. `dhcpcd -qM -4 em0` (see netconf(8)).
            cmd += ["-netdev", "user,id=net0",
                    "-device", f"{a.nic},netdev=net0"]
        accel = "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"
        cmd += ["-accel", accel]

        env = dict(os.environ)
        self.errlog = tempfile.NamedTemporaryFile(prefix="x86_qemu-err-", delete=False)
        self.qemu = subprocess.Popen(cmd, env=env, cwd=bootdir,
                                     stdout=subprocess.DEVNULL,
                                     stderr=self.errlog)
        self.monsock = monsock
        self.serial = self._connect(sersock)
        self.serial.settimeout(0.5)
        if a.diskboot:
            self.monitor_cmd("cont", wait=0.3)

    def qemu_died(self):
        self.qemu.wait(timeout=2)
        err = ""
        try:
            err = open(self.errlog.name, "r", errors="replace").read().strip()
        except OSError:
            pass
        fail(f"qemu exited early (rc={self.qemu.returncode}): {err}")

    def _connect(self, path, tries=100):
        for _ in range(tries):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                s.connect(path)
                return s
            except OSError:
                s.close()
                if self.qemu.poll() is not None:
                    self.qemu_died()
                time.sleep(0.2)
        fail("could not connect to qemu serial socket")

    def pump(self, seconds):
        """Read serial output for up to `seconds`, appending to self.buf."""
        end = time.time() + seconds
        while time.time() < end:
            if self.qemu.poll() is not None:
                return False
            try:
                data = self.serial.recv(4096)
                if not data:
                    return False
                self.log(data)
                self.buf += data.decode("utf-8", "replace")
                self.check_inputs()
            except socket.timeout:
                pass
        return True

    def check_inputs(self):
        """Run the --input monitor commands for every new complete
        HARNESS:INPUT:<name> output line."""
        rx = re.compile(r"[\r\n]HARNESS:INPUT:(\w+)[\r\n]")
        while True:
            m = rx.search(self.buf, self.input_pos)
            if not m:
                return
            self.input_pos = m.end() - 1
            cmds = self.inputs.get(m.group(1))
            if cmds is None:
                print(f"x86_qemu: no --input for {m.group(1)!r}")
                continue
            self.monitor(cmds)

    def monitor(self, cmds):
        """Send QEMU monitor (HMP) commands; "sleep N" pauses."""
        s = self._connect(self.monsock, tries=10)
        s.settimeout(0.2)
        def drain():
            try:
                while s.recv(4096):
                    pass
            except (socket.timeout, BlockingIOError):
                pass
        drain()
        for c in cmds:
            if c.startswith("sleep "):
                time.sleep(float(c.split()[1]))
                continue
            s.sendall((c + "\n").encode())
            time.sleep(0.15)
            drain()
        s.close()

    def wait_for(self, pattern, timeout, what=""):
        end = time.time() + timeout
        while time.time() < end:
            if pattern in self.buf:
                return
            if not self.pump(0.5):
                time.sleep(0.2)
                if self.qemu.poll() is not None:
                    self.qemu_died()
        self.timeout_fail(f"timeout waiting for {what or pattern!r}")

    def wait_re(self, regex, timeout, what=""):
        r"""Like wait_for but takes a regex. Always prefer this for guest
        markers: echoed input contains the marker text with "$?" instead of
        digits, so requiring a \d suffix filters the echo out."""
        rx = re.compile(regex)
        end = time.time() + timeout
        while time.time() < end:
            if rx.search(self.buf):
                return
            if not self.pump(0.5):
                time.sleep(0.2)
                if self.qemu.poll() is not None:
                    self.qemu_died()
        self.timeout_fail(f"timeout waiting for {what or regex!r}")

    def send(self, text):
        self.serial.sendall(text.encode())

    def boot_from_disk(self, timeout):
        """--diskboot: drive the boot loader over the SeaBIOS serial console:
        leave its menu for the boot prompt, then load the default kernel and
        modules with the harness's kernel arguments."""
        menu = re.compile(r"(\d+)\. Drop to boot prompt")
        self.wait_re(menu.pattern, timeout, "boot menu")
        self.wait_for("Choose an option", timeout, "boot menu prompt")
        self.send(menu.search(self.buf).group(1))
        self.wait_re(r"[\r\n]> ", timeout, "boot prompt")
        # Two lines: older boot monitors read at most 79 characters a line.
        for line in ("load_mods /boot/minix_default/mod*",
                     "multiboot /boot/minix_default/kernel " + self.boot_args):
            for ch in line:
                # The BIOS console polls the UART and drops characters that
                # arrive faster than it reads them: wait for each echo.
                mark = len(self.buf)
                self.send(ch)
                end = time.time() + 2
                while ch not in self.buf[mark:] and time.time() < end:
                    self.pump(0.05)
            self.send("\r")
            if line.startswith("load_mods"):
                self.wait_re(r"[\r\n]> ", timeout, "boot prompt after load_mods")

    def login(self, timeout):
        """Wait for getty's login prompt and log in as root, tolerating
        getty's input flush dropping early keystrokes.
        The root shell prompt is "<hostname># " (default "minix# ")."""
        prompt = re.compile(r"[\r\n]\S{0,15}# ")
        self.wait_for("login:", timeout, "login prompt")
        time.sleep(1.0)
        self.pump(1.0)
        for attempt in range(4):
            self.send("root\r")
            end = time.time() + 15
            while time.time() < end:
                if prompt.search(self.buf):
                    return
                self.pump(0.5)
            # no prompt - nudge with a bare CR (fresh prompt / retry)
            self.send("\r")
        fail("could not log in as root over serial")

    def monitor_cmd(self, cmd, wait=1.0):
        """Run one QEMU monitor command and return its output."""
        s = self._connect(self.monsock, tries=10)
        s.settimeout(0.3)
        s.sendall((cmd + "\n").encode())
        out, end = b"", time.time() + wait
        while time.time() < end:
            try:
                d = s.recv(65536)
                if not d:
                    break
                out += d
            except (socket.timeout, BlockingIOError):
                pass
        s.close()
        return out.decode(errors="replace")

    def vga_text(self):
        """The 80x25 VGA text screen (where kernel panics and other direct
        console output go, not to the serial line), as text lines."""
        out = self.monitor_cmd("xp /2000xh 0xb8000", wait=2.0)
        cells = []
        for line in out.splitlines():
            if ":" not in line or not line.strip().startswith("00000000000b8"):
                continue
            for w in line.split(":", 1)[1].split():
                try:
                    cells.append(int(w, 16) & 0xff)
                except ValueError:
                    pass
        chars = "".join(chr(c) if 32 <= c < 127 else " " for c in cells)
        rows = [chars[i:i + 80].rstrip() for i in range(0, len(chars), 80)]
        while rows and not rows[-1]:
            rows.pop()
        return rows

    def timeout_fail(self, msg):
        """On a timeout, show what the guest console says (a panic, a hung
        boot) and keep a screendump next to the log, then fail."""
        try:
            rows = self.vga_text()
            text = "\n".join(rows)
            self.log(("\n[x86_qemu] VGA text at timeout:\n" + text +
                      "\n").encode())
            print("x86_qemu: VGA text at timeout:\n" + text, file=sys.stderr)
            if self.args.log:
                self.screendump(os.path.abspath(self.args.log) +
                                ".timeout.ppm")
        except Exception as e:  # diagnostics must not mask the timeout
            print(f"x86_qemu: (no VGA diagnostics: {e})", file=sys.stderr)
        fail(msg)

    def screendump(self, path):
        s = self._connect(self.monsock, tries=10)
        s.sendall(f"screendump {path}\n".encode())
        time.sleep(1.0)
        s.close()

    def monitor_query(self, cmd):
        """Run a QEMU monitor command, return its output."""
        try:
            s = self._connect(self.monsock, tries=10)
        except OSError as e:
            return f"(monitor: {e})\n"
        s.settimeout(2.0)
        buf = b""

        def until_prompt():
            nonlocal buf
            buf = b""
            while not buf.rstrip().endswith(b"(qemu)"):
                try:
                    d = s.recv(65536)
                except OSError:
                    break
                if not d:
                    break
                buf += d
        until_prompt()              # banner
        s.sendall(cmd.encode() + b"\n")
        until_prompt()
        s.close()
        out = buf.decode(errors="replace").replace("\r", "")
        out = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out)
        return out.replace("(qemu)", "").strip() + "\n"

    def cpu_registers(self):
        dump = self.monitor_query("info registers -a")
        cpus = dict(re.findall(r"^CPU#(\d+)\s*\n(.*?)(?=^CPU#|\Z)", dump,
                               re.MULTILINE | re.DOTALL))
        return dump, [cpus.get(str(i), "") for i in range(self.args.smp)]

    def check_smp(self, left):
        """Sample idle, simultaneous user execution and return to idle."""
        def halted(regs):
            flags = re.search(r"RFL=([0-9a-fA-F]+)", regs)
            return (flags and int(flags[1], 16) & 0x200 and
                    "CPL=0" in regs and "HLT=1" in regs)

        def sample(idle):
            end = time.monotonic() + min(10, left())
            while True:
                dump, cpus = self.cpu_registers()
                # With two or more APs, SCHED keeps user processes off
                # the BSP (CPU 0), which then serves only the services.
                user = cpus if len(cpus) < 3 else cpus[1:]
                if idle:
                    ok = all(map(halted, cpus))
                else:
                    # Independent workers must have distinct page tables.
                    roots = {root for regs in user if "CPL=3" in regs and
                             "HLT=0" in regs for root in
                             re.findall(r"CR3=([0-9a-fA-F]+)", regs)}
                    ok = len(roots) == len(user)
                if ok or time.monotonic() >= end:
                    self.logf.write(("\n[x86_qemu] info registers -a:\n" +
                                     dump).encode())
                    state = "idle" if idle else "running user code"
                    n = len(cpus) if idle else len(user)
                    print(f"x86_qemu: all {n} CPUs {state}: {ok}")
                    return ok
                self.pump(0.1)

        if not sample(True):
            return False
        # Oversubscribe the guest to exercise timer preemption. Use the
        # shell's own children so that cleanup only targets our workers.
        self.send(f"pids=; i={3 * self.args.smp}; while [ $i -gt 0 ]; do "
                  "while :; do :; done & pids=\"$pids $!\"; "
                  "i=$((i-1)); done; echo H:WORKERS:$?; read reply; "
                  "kill $pids; rc=$?; wait $pids; echo H:STOPPED:$rc\r")
        try:
            self.wait_re(r"H:WORKERS:\d", left(), "SMP worker startup")
            ok = "H:WORKERS:0" in self.buf and sample(False)
        finally:
            self.send("\r")
            self.wait_re(r"H:STOPPED:\d", left(), "SMP worker cleanup")
        return ok and "H:STOPPED:0" in self.buf and sample(True)

    def check_parked_aps(self):
        """Check the amd64 AP startup state independently of serial output."""
        dump, cpus = self.cpu_registers()
        self.logf.write(("\n[x86_qemu] info registers -a:\n" + dump).encode())
        fields = {"GDT": r"GDT=\s*(\w+)", "TSS": r"TR\s*=\w+ (\w+)",
                  "GS": r"GS\s*=\w+ (\w+)", "stack": r"RSP=(\w+)"}
        seen = {name: set() for name in fields}
        for cpu, regs in enumerate(cpus):
            # The BSP can be running user code when sampled. Its GDT
            # and task register remain valid across privilege changes.
            flags = re.search(r"RFL=([0-9a-fA-F]+)", regs)
            if cpu and (not flags or int(flags[1], 16) & 0x200 or
                        not all(f in regs for f in ("CS64", "CPL=0", "HLT=1"))):
                print(f"x86_qemu: CPU {cpu} is not halted in 64-bit kernel mode")
                return False
            for name, pattern in fields.items():
                if cpu == 0 and name in ("GS", "stack"):
                    continue
                match = re.search(pattern, regs)
                if (not match or not match[1].startswith("ffffffff") or
                        match[1] in seen[name]):
                    print(f"x86_qemu: CPU {cpu} has missing or shared {name}")
                    return False
                seen[name].add(match[1])
        print(f"x86_qemu: parked APs verified: {self.args.smp - 1}")
        return True

    def hang_dump(self):
        """IS debug dumps (function keys on the console keyboard) of a
        guest that hangs, into the log: kernel process table, IRQ hooks,
        VFS and PM tables, stack traces."""
        for rnd in range(3):        # does the CPU state move?
            for cmd in ("info registers", "info lapic", "info pic",
                        "info irq"):
                self.logf.write(f"\n[x86_qemu] ({rnd}) {cmd}:\n".encode())
                self.logf.write(self.monitor_query(cmd).encode())
            time.sleep(1)
        self.logf.write(b"\n[x86_qemu] hang dump (IS function keys)\n")
        for key in ("f1", "f6", "shift-f3", "shift-f1", "shift-f9"):
            try:
                s = self._connect(self.monsock, tries=10)
                s.sendall(f"sendkey {key}\n".encode())
                time.sleep(0.3)
                s.close()
            except OSError:
                return
            t0 = time.time()
            while time.time() - t0 < 4:
                try:
                    if not self.pump(1.0):
                        time.sleep(0.5)
                except OSError:
                    time.sleep(0.5)

    def poweroff(self, grace=25, report=True):
        """Shut the guest down; True if it powered off within `grace`
        seconds.  The shutdown output is logged.  A guest that does not
        power off (a panic late in shutdown prints only on the VGA screen,
        not on the serial line) is killed and, with `report`, reported
        with its screen (without it, e.g. after a timeout, the shell may
        never have run the command)."""
        if self.qemu.poll() is not None:
            return True
        t0 = time.time()
        try:
            self.send("poweroff\r")
        except OSError:
            pass
        while time.time() - t0 < grace:
            try:
                if not self.pump(1.0):      # serial closed
                    time.sleep(0.5)
            except OSError:
                time.sleep(0.5)
            if self.qemu.poll() is not None:
                return True
        if not report:
            self.qemu.kill()
            self.qemu.wait()
            return False
        if self.args.hang_dump:
            self.hang_dump()
        msg = f"guest did not power off within {grace} s"
        try:
            text = "\n".join(self.vga_text())
            msg += ("; VGA text:\n" + text) if text else "; VGA screen blank"
            if self.args.log:
                self.screendump(os.path.abspath(self.args.log) +
                                ".poweroff.ppm")
        except Exception as e:  # diagnostics must not mask the failure
            msg += f" (no VGA diagnostics: {e})"
        self.logf.write(("\n[x86_qemu] " + msg + "\n").encode())
        print("\nx86_qemu: " + msg, file=sys.stderr)
        self.qemu.kill()
        self.qemu.wait()
        return False

    def run(self):
        args = self.args
        testdisk = None
        staging = None
        if args.payload or (args.cmd and not args.raw):
            staging = tempfile.mkdtemp(prefix="x86_qemu-payload-")
            if args.payload:
                # cp -a keeps symbolic and hard links (a ports tree has
                # three names per shared library and hard-linked tools;
                # dereferenced, it no longer fits the guest's /usr).
                # Links that would dangle in the guest (absolute, or
                # pointing outside the payload) are replaced by copies.
                for entry in os.listdir(args.payload):
                    src = os.path.join(args.payload, entry)
                    r = subprocess.run(["cp", "-a", src, staging],
                                       capture_output=True, text=True)
                    if r.returncode != 0:
                        fail(f"payload copy failed: {r.stderr.strip()}")
                top = os.path.realpath(staging)
                for root, dirs, files in os.walk(staging):
                    for n in dirs + files:
                        p = os.path.join(root, n)
                        if not os.path.islink(p):
                            continue
                        t = os.readlink(p)
                        real = os.path.realpath(p)
                        if (not os.path.isabs(t) and
                                (real == top or real.startswith(top + os.sep))):
                            continue
                        if not os.path.exists(real):
                            continue    # dangling on the host too: keep
                        os.unlink(p)
                        if os.path.isdir(real):
                            shutil.copytree(real, p, symlinks=True)
                        else:
                            shutil.copy2(real, p)
            with open(os.path.join(staging, "minix-harness.sh"), "w") as f:
                f.write(GUEST_DRIVER)
            with open(os.path.join(staging, "harness-cmds.txt"), "w") as f:
                for c in args.cmd:
                    f.write(c + "\n")
            # Conservative ext2 for MINIX's libSFFS-era ext2 server:
            # 4K blocks (it rejects block sizes below PAGE_SIZE),
            # 128-byte inodes, minimal feature set. The image must
            # live OUTSIDE the staging dir (mke2fs -d populates from it).
            # Size: 64 MB, or the payload (in 4K blocks) plus a quarter
            # and 16 MB for metadata if that is more; plus --disk-free.
            used = 0
            seen = set()        # hard links: count the file once
            for root, dirs, files in os.walk(staging):
                for n in files + dirs:
                    st = os.lstat(os.path.join(root, n))
                    if (st.st_dev, st.st_ino) in seen:
                        continue
                    seen.add((st.st_dev, st.st_ino))
                    used += (st.st_size + 4095) // 4096 * 4096 + 4096
            size_mb = max(64, (used * 5 // 4) // (1 << 20) + 16) + args.disk_free
            fd, testdisk = tempfile.mkstemp(prefix="x86_qemu-disk-", suffix=".img")
            os.close(fd)
            os.unlink(testdisk)
            mk = ["mke2fs", "-F", "-q", "-t", "ext2", "-b", "4096",
                  "-I", "128", "-O", "filetype,sparse_super", "-m", "0",
                  "-d", staging, testdisk, f"{size_mb}M"]
            r = subprocess.run(mk, capture_output=True, text=True)
            if r.returncode != 0:
                fail(f"mke2fs failed: {r.stderr.strip()}")

        self.spawn(testdisk)
        # --timeout is the budget for the whole session (boot, login and
        # all commands); each wait gets whatever is left of it.
        deadline = time.time() + args.timeout
        left = lambda: max(1.0, deadline - time.time())
        try:
            if args.diskboot:
                self.boot_from_disk(left())
            self.login(left())
            self.send("export TERM=vt100; export PATH=/sbin:/bin:/usr/sbin:/usr/bin\r")
            time.sleep(0.5)
            self.pump(1.0)

            if args.raw:
                # raw probe mode: run commands directly on the login shell,
                # no test disk; completion detected via per-command marker.
                for i, c in enumerate(args.cmd):
                    self.send(f"{c}; echo H:RC{i}:$?\r")
                    self.wait_re(rf"H:RC{i}:\d", left(), f"raw command {i}")
            elif testdisk:
                # virtio test disk gets the c1 controller series (block
                # major 8, unused in QEMU where there is no 2nd IDE bus).
                # NOTE: a virtio_blk instance serves only minors 0..4, i.e.
                # drive 0 of its series -> the node must be c1d0 (not c1dN).
                # at_wini's second instance may own major 8; retire it first.
                dev = "/dev/c1d0"
                self.send("minix-service down at_wini_1 2>/dev/null; "
                          "minix-service -c up /service/virtio_blk "
                          f"-dev {dev} -label virtio_blk_t -args instance=0; "
                          "echo H:VIRT:$?\r")
                self.wait_re(r"H:VIRT:\d", 90, "virtio_blk service start")
                if "H:VIRT:0" not in self.buf:
                    fail("virtio_blk service failed to start (see log)")
                self.send(f"mkdir -p /mnt; mount {dev} /mnt; echo H:MOUNT:$?\r")
                try:
                    self.wait_re(r"H:MOUNT:\d", 90, "ext2 mount")
                except SystemExit:
                    print("x86_qemu: mount of the test disk hung or failed; "
                          "check the log")
                    raise
                if "H:MOUNT:0" not in self.buf:
                    fail(f"mount {dev} returned non-zero (see log)")
                self.send("sh /mnt/minix-harness.sh || echo HARNESS:FAIL:MOUNT\r")
                self.wait_re(r"HARNESS:DONE:\d", left(), "harness completion")

            if args.screendump:
                self.screendump(args.screendump)

            # Evaluate gate
            ok = not args.check_parked_aps or self.check_parked_aps()
            if args.check_smp:
                ok = self.check_smp(left)
            for m in re.finditer(r"HARNESS:CMD:RC:(\d+):", self.buf):
                if m.group(1) != "0":
                    ok = False
            for m in re.finditer(r"H:RC\d+:(\d+)", self.buf):
                if m.group(1) != "0":
                    ok = False
            for pat in args.expect:
                if pat not in self.buf:
                    print(f"x86_qemu: MISSING expected text: {pat!r}")
                    ok = False
            # Match markers only as OUTPUT lines: marker text that appears in
            # the sent command lines gets echoed by the tty and must not
            # count (e.g. "|| echo HARNESS:FAIL:MOUNT").
            if re.search(r"[\r\n]HARNESS:FAIL", self.buf):
                ok = False
            self.completed = True
            return ok
        finally:
            if args.screendump:
                try:
                    self.screendump(args.screendump)
                except OSError:
                    pass
            if not args.keep:
                self.powered_off = self.poweroff(report=self.completed)
            self.logf.close()
            shutil.rmtree(self.sockdir, ignore_errors=True)
            if staging:
                shutil.rmtree(staging, ignore_errors=True)
            if testdisk and os.path.exists(testdisk):
                os.unlink(testdisk)


def main():
    ap = argparse.ArgumentParser(
        prog="x86_qemu.py",
        description="Headless MINIX i386/amd64 QEMU test harness (see header comment).")
    ap.add_argument("--arch", choices=sorted(ARCHES), default="i386",
                    help="guest architecture (selects QEMU, objdir, image)")
    ap.add_argument("--image",
                    help="disk image (default: minix_x86.img, "
                         "minix_amd64.img for --arch amd64)")
    ap.add_argument("--bootdir",
                    help="dir with kernel + mod* (default: the objdir's "
                         "destdir.<arch>/boot/minix/.temp)")
    ap.add_argument("--diskboot", action="store_true",
                    help="boot via the image's boot loader, not -kernel")
    ap.add_argument("--payload")
    ap.add_argument("--cmd", action="append", default=[])
    ap.add_argument("--expect", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--disk-free", type=int, default=0, metavar="MB",
                    help="extra free space on the test disk in MB")
    ap.add_argument("--mem", type=int, default=256,
                    help="guest memory in MB (default 256)")
    ap.add_argument("--screendump")
    ap.add_argument("--log", default="x86_qemu.log")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--input", action="append", default=[],
                    help="NAME=CMD;CMD: monitor commands to send when the "
                         "guest prints HARNESS:INPUT:NAME")
    ap.add_argument("--raw", action="store_true",
                    help="run --cmd directly on the login shell; no test disk")
    ap.add_argument("--net", action="store_true",
                    help="attach a NIC on QEMU user-mode networking")
    ap.add_argument("--nic", default="e1000",
                    help="QEMU NIC model for --net (default e1000; also "
                         "virtio-net-pci, rtl8139, pcnet, ne2k_pci, i82557b)")
    ap.add_argument("--persist", action="store_true",
                    help="write guest changes to the image (default: snapshot)")
    ap.add_argument("--kargs", default="",
                    help="extra kernel boot variables, e.g. 'no_apic=0' "
                         "(with --diskboot: added to the menu entry the "
                         "harness boots)")
    ap.add_argument("--hang-dump", action="store_true",
                    help="if the guest does not power off, log the IS "
                         "debug dumps (process tables, stack traces)")
    ap.add_argument("--smp", type=int, default=1,
                    help="number of virtual CPUs (default 1)")
    checks = ap.add_mutually_exclusive_group()
    checks.add_argument("--check-parked-aps", action="store_true",
                        help="verify halted amd64 APs and per-CPU state in QEMU")
    checks.add_argument("--check-smp", action="store_true",
                        help="check amd64 idle, wakeup and parallel scheduling")
    args = ap.parse_args()
    if (args.check_parked_aps or args.check_smp) and (
            args.arch != "amd64" or args.smp < 2):
        ap.error("AP checks require --arch amd64 and --smp >= 2")
    if args.image is None:
        args.image = os.path.join(REPO, ARCHES[args.arch][1])
    if args.bootdir is None:
        args.bootdir = os.path.join(default_obj(args.arch),
                                    f"destdir.{args.arch}", "boot", "minix",
                                    ".temp")
    # qemu runs with cwd=bootdir, so paths it opens itself (the image,
    # monitor screendumps) must not stay relative to the caller's cwd.
    for attr in ("image", "bootdir", "payload", "screendump", "log"):
        if getattr(args, attr):
            setattr(args, attr, os.path.abspath(getattr(args, attr)))

    for tool in (ARCHES[args.arch][0], "mke2fs"):
        if shutil.which(tool) is None:
            fail(f"{tool} not found in PATH")
    if not os.path.exists(args.image):
        fail(f"image {args.image} not found (build it with releasetools/x86_hdimage.sh)")

    qm = QemuMinix(args)
    ok = qm.run()
    if not qm.powered_off:
        print("x86_qemu: guest did not power off (see above)")
        ok = False
    print("x86_qemu: GATE:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
