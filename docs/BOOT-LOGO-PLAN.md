# Boot logo plan

Goal: the full-color HyperWin logo shows as the OEM logo while Windows boots, with Windows' spinning dots under
it, in place of the Windows logo.

Status: built and seen on the phone 2026-11-26 (16:9 1280x720 and the phone's own shape 1950x900: the logo with
Windows' spinning dots under it, `gpu/work/triton-out/state-0926/boot/boot1-10.png`, `boot2-07.png`). How it was built
differs from the plan below in three places:
- `acpi.c` is not in the AVF build (`qemu_ring.c` stubs `HyperwinInstallAcpi`; the firmware owns the tables), so GOP.EFI
  installs BGRT through the firmware's ACPI table protocol, which adds the XSDT entry itself (`logo_install_bgrt`).
- The logo is drawn by GOP.EFI at start and again after every `SetMode` clear, at a fifth of the screen height (at most
  224 px, 2/5 of the width), its centre a third of the way down; the BMP BGRT points at is made at that size from a
  224 px source (`tools/efi/boot_logo.py`, bilinear).
- GOP.EFI grew to about 155 KiB, so `tools/mkfat12.py` makes a 512 KiB volume (3 FAT sectors; it also wrote the FAT
  copies wrongly for more than one sector, fixed). The app's boot cover needed no change: it lifts at the first drawn
  frame, which is now the logo.

## How Windows picks the boot logo

Windows Boot Manager looks for an ACPI table named BGRT (Boot Graphics Resource Table). The table says "a picture
is already on the screen, here is a copy of it and where it sits". When the table is there and the picture passes
Windows' checks, Windows keeps that picture and draws only its spinning dots. Otherwise it draws its own logo.

## Why this is small for us

No firmware rebuild is needed. Our own boot program already owns both halves:

- `guest/efi/gop_driver.c` (GOP.EFI) provides the boot screen over the shared frame and has its own `blt`.
- `guest/efi/acpi.c` builds the whole ACPI tree itself (`HyperwinInstallAcpi`, called from `gop_driver.c`): DSDT,
  SSDT, FADT, MADT, GTDT, MCFG, and an XSDT with five entries.

The boot files live in `setup-esp.img`, which the app copies out of its assets at every start
(`AvfLaunch.kt`). So the logo arrives with an app update. Nothing changes inside Windows.

## Changes

1. **The picture.** At build time, render the full-color launcher art
   (`app/src/main/res/drawable/ic_launcher_background.xml` + `ic_launcher_foreground.xml`) to a 24-bit
   uncompressed BMP, the same way `guest/manager/build.sh` renders the tray icon (SVG, then `rsvg-convert`).
   Emit it as a C header (`build/avf-esp/boot_logo.h`), like `el0_pmccntr.h` is today.
2. **Draw it.** In `gop_driver.c`, after the mode is known and before the ACPI install, clear the frame to black
   and paint the bitmap. Position: centered left to right, its center one third down the screen. That is where
   Windows expects it.
3. **Tell Windows.** In `acpi.c`, add a BGRT table and a sixth XSDT entry:
   - signature `BGRT`, length 56, revision 1
   - version 1, status bit 0 set (displayed), image type 0 (bitmap)
   - image address: a copy of the BMP file in `EfiBootServicesData` memory
   - image offset X and Y: the top-left corner where step 2 painted it
   `acpi_xsdt.entries` grows from 5 to 6. Check `cpu_acpi.c` and `pci_acpi.c` for any code that assumes five.
4. **Pack it.** `tools/efi/build-avf-compat.sh` generates the header before compiling GOP.EFI, then rebuilds
   `setup-esp.img` and copies it to `app/src/main/assets/` as it does now.
5. **The app's boot cover.** The app shows a "Starting Windows" cover for up to 60 s (`MainActivity.startWindows`,
   `hideBooting`). It may hide the logo. Shorten it to end when the first guest frame arrives, or drop it.
6. **Test on the phone.** One Windows start. Pull the frame during boot
   (`adb exec-out run-as dev.hyperwin.app cat files/win/frame.bgra`) and check the logo is still there under the
   dots. Then check Windows Setup on a new machine as well, since that boots the same ESP.

## Things that can make Windows refuse the logo

- **Too big.** Windows drops a logo larger than about 40 % of the screen in either direction. Aim for about a
  fifth of the screen height.
- **Wrong place.** It must be centered and sit in the upper part of the screen (center near one third down).
- **Wrong format.** 24-bit, uncompressed BMP only. No alpha, no RLE.
- **Screen cleared after drawing.** If anything clears the frame between our paint and Boot Manager (a mode set,
  for example), the table lies and Windows may show nothing. Paint again in `set_mode` if that turns out to happen.
- **Screen size choices.** The boot frame follows the machine's screen size. Compute the position from the live
  mode, never from constants.

## Fallback

If Boot Manager ignores the table on this boot path, the next step is the standard EDK II route: add
`MdeModulePkg/Logo/LogoDxe` and `MdeModulePkg/Universal/Acpi/BootGraphicsResourceTableDxe` to the edk2-gunyah
build. That needs a firmware rebuild and is only worth it if the simple route fails.

## What it does not touch

No driver, no Windows file, no HyperWin Manager code. It cannot clash with the hwtriton work. It needs one
Windows restart to test, so pick a gap in the main thread's testing.

## Size

About a day, most of it testing.
