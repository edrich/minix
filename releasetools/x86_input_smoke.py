#!/usr/bin/env python3
"""Exercise a built pckbd and test99 in a disposable MINIX QEMU snapshot.

Run inside docker/dev.sh after building minix/drivers/hid/pckbd and
minix/tests/test99. The installed disk image is never modified.
With --desktop --image <prepared-desktop-image>, also check NetSurf scrolling
in the unprivileged Hyprland session, including before/after screenshots.
"""

import argparse
import pathlib
import shutil
import subprocess
import sys
import tempfile


DESKTOP_SCRIPT = """#!/bin/sh
set -eu
S=/usr/pkg/bin/start-hyprland
trap 'if [ "$?" -ne 0 ]; then cat /tmp/wheel-browser.log; tail -30 /tmp/hyprland-desk.out; fi' 0
$S
$S ctl dispatch exec '/usr/pkg/bin/netsurf-fb -f wl file:///mnt/scroll.html > /tmp/wheel-browser.log 2>&1'
n=0
until $S ctl clients | grep -q 'class: netsurf'; do
    n=$((n+1)); [ "$n" -lt 90 ]; sleep 1
done
sleep 5
echo HARNESS:INPUT:scrolltop
sleep 30
echo HARNESS:INPUT:scrolldown
sleep 30
echo HARNESS:INPUT:scrollup
sleep 30
$S status
$S ctl dispatch closewindow netsurf
n=0
while $S ctl clients | grep -q 'class: netsurf'; do
    n=$((n+1)); [ "$n" -lt 15 ]; sleep 1
done
$S stop
echo WHEEL-BROWSER-OK
"""

SCROLL_PAGE = """<!doctype html>
<html><head><title>MINIX wheel check</title>
<style>body {margin:0} div {height:1000px;font-size:40px}</style>
</head><body><div style="background:#20a040">TOP</div>
<div style="background:#2040d0">MIDDLE</div>
<div style="background:#d0a020">BOTTOM</div></body></html>
"""


def check_screenshots(shots):
    for path, color in zip(shots, [(32, 160, 64), (208, 160, 32), (32, 160, 64)]):
        magic, dims, maxval, data = path.read_bytes().split(b"\n", 3)
        if (magic != b"P6" or dims != b"1024 768" or maxval != b"255" or
                len(data) != 1024 * 768 * 3):
            raise ValueError(f"{path}: expected a 1024x768 QEMU screendump")
        matches = sum(data[(y * 1024 + x) * 3:(y * 1024 + x) * 3 + 3] == bytes(color)
                      for y in range(400, 500) for x in range(400, 500))
        if matches < 9000:
            raise ValueError(f"{path}: expected browser page color {color}")
        print(f"PASS: {path.name} shows the expected page section")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("i386", "amd64"), default="amd64")
    parser.add_argument("--obj", type=pathlib.Path, required=True)
    parser.add_argument("--image", type=pathlib.Path)
    parser.add_argument("--bootdir", type=pathlib.Path)
    parser.add_argument("--keep-driver", action="store_true",
                        help="test the driver started at boot instead of replacing it")
    parser.add_argument("--desktop", action="store_true",
                        help="also check browser scrolling in a prepared desktop image")
    parser.add_argument("--log", type=pathlib.Path, required=True)
    args = parser.parse_args()
    if args.desktop and not args.image:
        parser.error("--desktop requires --image with Hyprland and NetSurf installed")
    args.log = args.log.resolve()
    args.log.parent.mkdir(parents=True, exist_ok=True)
    repo = pathlib.Path(__file__).resolve().parent.parent
    binaries = [args.obj / "minix/drivers/hid/pckbd/pckbd",
                args.obj / "minix/tests/test99"]
    elf_class = 2 if args.arch == "amd64" else 1
    for binary in binaries:
        with binary.open("rb") as f:
            if f.read(5) != b"\x7fELF" + bytes([elf_class]):
                parser.error(f"{binary} is not an ELF binary for {args.arch}")

    work = repo / ".harness"
    work.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="input-smoke-", dir=work) as temp:
        for binary in binaries:
            shutil.copy2(binary, temp)
        guest = "cd /tmp && /mnt/test99 -wheel"
        if not args.keep_driver:
            guest = ("minix-service down pckbd && sleep 1 && "
                     "minix-service -c up /mnt/pckbd && sleep 1 && " + guest)
        # HMP's dz is positive for wheel-up, opposite to the PS/2 byte.
        command = [sys.executable, str(repo / "releasetools/x86_qemu.py"),
                   "--arch", args.arch, "--payload", temp, "--timeout", "120",
                   "--log", str(args.log.resolve()),
                   "--input", "wheelup=mouse_move 0 0 1;sleep 0.3;mouse_move 0 0 1",
                   "--input", "wheeldown=mouse_move 0 0 -1;sleep 0.3;mouse_move 0 0 -1",
                   "--input", "keys=sendkey a;sleep 0.3;sendkey shift-b",
                   "--input", "mouse=mouse_move 10 5;sleep 0.3;mouse_button 1;"
                   "sleep 0.3;mouse_button 0",
                   "--expect", "HARNESS:DONE:0"]
        if args.desktop:
            pathlib.Path(temp, "desktop-wheel.sh").write_text(DESKTOP_SCRIPT)
            pathlib.Path(temp, "scroll.html").write_text(SCROLL_PAGE)
            guest += " && sh /mnt/desktop-wheel.sh"
            shots = [args.log.with_suffix(f".{name}.ppm")
                     for name in ("top", "down", "up")]
            if any(any(c.isspace() for c in str(p)) for p in shots):
                parser.error("desktop screenshot paths cannot contain whitespace")
            for shot in shots:
                shot.unlink(missing_ok=True)
            home = ";".join(["mouse_move -50 -50;sleep 0.03"] * 28 +
                            ["mouse_move 50 50;sleep 0.03"] * 6)
            down = ";".join(["mouse_move 0 0 -1;sleep 0.1"] * 24)
            up = ";".join(["mouse_move 0 0 1;sleep 0.1"] * 24)
            command += ["--timeout", "300", "--mem",
                        "512" if args.arch == "amd64" else "256",
                        "--input", f"scrolltop={home};sleep 1;screendump {shots[0]}",
                        "--input", f"scrolldown={down};sleep 3;screendump {shots[1]}",
                        "--input", f"scrollup={up};sleep 3;screendump {shots[2]}",
                        "--expect", "WHEEL-BROWSER-OK"]
        command += ["--cmd", guest]
        if args.image:
            command += ["--image", str(args.image.resolve())]
        if args.bootdir:
            command += ["--bootdir", str(args.bootdir.resolve())]
        result = subprocess.run(command).returncode
        if result == 0 and args.desktop:
            check_screenshots(shots)
        return result


if __name__ == "__main__":
    sys.exit(main())
