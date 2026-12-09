# Hyprland desktop input

The PC keyboard/mouse driver (`pckbd`) supports vertical wheel scrolling on
PS/2 IntelliMouse-compatible devices. It negotiates the wheel packet format
before enabling reporting, consumes command acknowledgements, and uses the
returned device ID to select three- or four-byte packets. Ordinary mice
retain three-byte motion and button packets. Mouse command waits and resend
retries are bounded; failure to initialize a mouse leaves the keyboard usable.

Wheel events use the existing HID-style input events and evdev `REL_WHEEL`
translation, so libinput, wlroots and Hyprland need no changes. The wheel
format follows [Microsoft's PS/2 mouse protocol documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/hid/keyboard-and-mouse-hid-client-drivers#activating-buttons-4-5-and-wheel-on-ps2-mice).
The driver also recognizes the wheel nibble of a device already in Explorer
mode. It does not negotiate five-button mode or add horizontal scrolling.

## Build and install

Build inside `docker/dev.sh shell`. Set `NB` to the existing architecture's
`nbmake-amd64` or `nbmake-i386` wrapper under `../obj.docker.<arch>/tooldir.*`:

```sh
"$NB" -C minix/include includes
"$NB" -C minix/drivers/hid/pckbd dependall
"$NB" -C minix/tests test99
"$NB" -C minix/drivers/storage/ramdisk dependall
"$NB" -C minix/drivers/storage/memory dependall
```

Install the rebuilt driver and regenerate/install the boot image through the
usual release/image workflow. `pckbd` starts from the ramdisk embedded in the
memory driver; replacing the installed `/service/pckbd` alone is insufficient
for the next boot. The desktop image must also receive the new boot image.

## Repeatable QEMU checks

From the same container shell, test the newly built driver against an
existing OS disk image without changing that disk:

```sh
python3 releasetools/x86_input_smoke.py --arch amd64 \
    --obj ../obj.docker.amd64 --log .harness/input-amd64.log
python3 releasetools/x86_input_smoke.py --arch i386 \
    --obj ../obj.docker.i386 --log .harness/input-i386.log
```

The runner injects `pckbd` and `test99` through a temporary payload, restarts
the driver, and runs `test99 -wheel`. It checks wheel steps in both directions,
then keyboard events, pointer motion and button press/release to catch packet
desynchronization. The existing `test99` and `test99 -input` modes remain
available for systems without a wheel.

Add `--keep-driver` to test the driver started at boot. Add `--bootdir <dir>`
to select a staged kernel and `mod*` boot modules, including the rebuilt
`mod06_memory`. Without `--bootdir`, the QEMU harness uses the architecture's
usual staged boot modules.

To test scrolling all the way through Hyprland into NetSurf, use a prepared
desktop image from `minix-ports`:

```sh
python3 releasetools/x86_input_smoke.py --arch amd64 \
    --obj ../obj.docker.amd64 --desktop \
    --image ../minix-ports/build/amd64/desktop/minix-desktop.img \
    --log .harness/desktop-input-amd64.log
python3 releasetools/x86_input_smoke.py --arch i386 \
    --obj ../obj.docker.i386 --desktop \
    --image ../minix-ports/build/desktop/minix-desktop.img \
    --log .harness/desktop-input-i386.log
```

The desktop check opens a local page as the desktop user, scrolls from its
green top section to its gold bottom section and back, and checks all three
screenshots. It then closes the browser and stops the session. Screenshots
share the log's basename with `.top.ppm`, `.down.ppm` and `.up.ppm` suffixes.
Both checks use disposable QEMU disk snapshots. HMP `mouse_move 0 0 1`
injects wheel-up; `mouse_move 0 0 -1` injects wheel-down.
