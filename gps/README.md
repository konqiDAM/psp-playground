# GPS Info

Minimal live view for the Sony **PSP-290** GPS receiver: fix state, latitude
and longitude in decimal degrees and in degrees/minutes/seconds, satellites,
altitude, speed and a small diagnostic log. Read-only: the app never writes to
flash0 and never sends anything to the receiver.

Controls: **START** exits (HOME does too). The gesture is on screen at all
times.

## What it does at runtime

1. Loads the two firmware modules, in this order:
   1. `sceUtilityLoadUsbModule(PSP_USB_MODULE_ACC)`, then
      `sceUtilityLoadUsbModule(PSP_USB_MODULE_GPS)`. This is the firmware's own
      loader: it reads `flash0:/kd/usbacc.prx` and `flash0:/kd/usbgps.prx` for
      the app. Map This! 0.5.05 and later use exactly this route.
   2. If that fails, `sceKernelLoadModule("flash0:/kd/<name>.prx")` plus
      `sceKernelStartModule`.
   3. If that fails too, the same call on `<app dir>/<name>.prx`, the copies
      the old 3.03 OE-B guide told people to put next to `EBOOT.PBP`.
2. Starts the drivers: `sceUsbStart("USBBusDriver")`,
   `sceUsbStart("USBAccBaseDriver")`, `sceUsbStart("USBGps_Driver")`.
3. `sceUsbGpsOpen()`, then `sceUsbActivate(PSP_USBGPS_PID)`.
4. Polls `sceUsbGpsGetState()` / `sceUsbGpsGetData()` at 5 Hz and draws.

### Why this builds as a kernel-mode EBOOT

`pspmodulemgr.h` says it plainly: `sceKernelLoadModule()` "restricts where it
can load from (such as from flash0) unless you call it in kernel mode". The
app-folder fallback needs the same privilege. So `main.c` declares
`PSP_MODULE_KERNEL` and a kernel main thread. ARK-4 documents kernel-mode
homebrew as supported with 6.60/6.61 builds, launched from `ms0:/PSP/GAME/`
like any other app; this repo builds against pspdev's 6.60 kernel stubs, the
same as its other targets.

The first choice, `sceUtilityLoadUsbModule()`, works without that privilege —
so even a CFW that loads the EBOOT as user mode still gets a working GPS path;
only the two fallbacks would fail, with their error codes on screen.

## The NMEA line

`usbgps.prx` parses the receiver's NMEA sentences inside the firmware. User
code gets `SceUsbGpsPositionData` from `sceUsbGpsGetData()`; every export of
the GPS library is a `sceUsbGps*` control or data call and none returns
sentences. The line at the bottom is therefore a `$GPGGA` sentence **rebuilt**
from that struct, with a correctly computed checksum, and the screen says so
(`NMEA GGA (REBUILT, NOT RAW)`). It is drawn at 2× over two rows so it stays
readable.

Fields the struct does not carry (geoid separation, DGPS age/station) stay
empty, as NMEA allows.

## Screen

| Area | Contents |
|---|---|
| Header chip | `FIX`, `NO FIX`, `NO GPS`, `ERROR`, `BOOT` |
| LAT / LON | DMS at 4× the 3×5 font (about 20 px tall) and decimal degrees below |
| Stats | `SAT used/in view`, `ALT m`, `SPD km/h`, then `HDOP`, quality, mode and the receiver's UTC time (dashes and a search hint while there is no fix) |
| Bottom | The rebuilt GGA sentence |
| Footer | `START = EXIT` and the number of log lines written |

Failure screens replace the coordinates with one specific message, a hint and
the exact bring-up step plus the return code, for example:

| Situation | Message | Hint |
|---|---|---|
| No receiver | `NO GPS RECEIVER` | `CONNECT PSP-290 TO MINI-USB` |
| Not a GPS accessory | `NO GPS RECEIVER` | `CONNECT PSP-290 TO MINI-USB` |
| `usbacc.prx` missing | `NO USBACC.PRX` | `FLASH0:/KD/USBACC.PRX NOT FOUND` |
| `usbgps.prx` missing | `NO USBGPS.PRX` | `FLASH0:/KD/USBGPS.PRX NOT FOUND` |
| Module rejected | `USBACC.PRX REFUSED` / `USBGPS.PRX REFUSED` | `PRX REJECTED BY THIS FIRMWARE` |
| Driver start failed | `USBACC START FAILED` / `USBGPS START FAILED` | `CHECK CUSTOM FIRMWARE (ARK-4)` |
| Driver silent mid-run | `GPS DRIVER SILENT` / `GPS DATA ERROR` | `RECEIVER OR DRIVER GONE` |

Without a failure step (the driver reports a receiver state below "working"),
the screen shows `NO GPS RECEIVER` with the state spelled out:
`NO RECEIVER`, `NOT A PSP ACCESSORY` or `RECEIVER STARTING`.

![NO GPS screen in PPSSPPHeadless, screenshot-only build](../docs/screenshots/gps-nogps.png)

Every one of those also writes a line to the log, with the same step and code.

## Log

`ms0:/PSP/SAVEDATA/PSPGPS/gps.log` holds the boot sequence, every module
return code, each state change and one line per second while a fix is live.
It is bounded: at 32 KiB it is renamed to `gps.old`, which is replaced on the
next rotation, so the pair never exceeds about 64 KiB.

## Install on the PSP

1. Copy `EBOOT.PBP` to `ms0:/PSP/GAME/PSPGPS/EBOOT.PBP`.
2. ARK-4 (or another 6.60/6.61 CFW): start it from the XMB or the Custom
   Launcher. It is a kernel-mode EBOOT; no plugin or extra file is needed.
3. Plug the PSP-290 into the PSP's mini-USB port. The app keeps `NO GPS`
   while `sceUsbGpsGetState()` reports NOT_AVAILABLE or NOT_ACCESSORY, shows
   `NO FIX` once the receiver is running, and `FIX` when it has a position.
   The first fix after a cold start is the slow part: keep the puck outdoors
   with a clear view of the sky.
4. START exits and unloads both modules and the three drivers.

Optional fallback: if your firmware lacks one of the two modules, copy that
`.prx` from your own firmware dump next to `EBOOT.PBP` (the app dir it reports
in the log). It must be the decrypted module: an encrypted PRX is rejected by
the loader. The app never writes to flash0.

## Build and test

```sh
./scripts/build.sh                # every target, gps/EBOOT.PBP included
./scripts/test.sh                 # host tests, including tests/test_gps.c
./scripts/test-ppsspp.sh          # boots every target in PPSSPPHeadless
```

The portable half (`gps.c`: formatting, GGA reconstruction, messages, log
line) has no PSP headers and is covered by `tests/test_gps.c`.

`scripts/test-ppsspp.sh` cannot test the receiver: PPSSPP's HLE implements
`sceUsbGps` with a synthetic London fix, so the emulator always shows `FIX`
with `51.510357 / -0.116773`. To capture the `NO GPS` screen for the docs,
build with the screenshot-only option, which skips the receiver probe:

```sh
mkdir -p build/psp-shot && cd build/psp-shot
psp-cmake ../.. -DPSP_MEMSIZE=1 -DGPS_SCREENSHOT_NO_RECEIVER=ON
make psp_gps
```

Never ship that build. The real receiver test needs a PSP-2000/3000 with
ARK-4 and a PSP-290.
