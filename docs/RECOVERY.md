# Recovery partition: a setup toggle (not built)

Asked for on 2026-11-30, for later.

## Why

That day a forced power-off (the app closed while Windows hung in shutdown) left 14 system files filled with zeros.
Windows stopped at the boot screen with `tcpip.sys`, `0xc000007b`.

## The idea

A switch in setup, "Add a recovery partition", off by default.

## What exists

- The install image has `Windows\System32\Recovery\winre.wim` (checked in tiny11a64 r1; check each ISO).
- `core/machine_prep.c` writes the partition table, the ESP and the Windows partition.

## What it takes

1. A third partition (about 1 GB, type "Windows recovery") holding `winre.wim`.
2. BCD entries for it (ramdisk boot), and a way to choose it from the app. Windows' own keys do not reach a phone.
3. Boot test: the recovery kernel is a different build from the installed one. COMPAT.EFI must patch it. On
   2026-11-17 it did not, and recovery looped (`PANIC_STACK_SWITCH`).

## Why it is off today

`hw_bcd_harden` turns recovery off before every start, so a cut-short boot does not land in recovery by itself.
Keep that. The recovery partition should be entered only on request.

## What it would not have fixed

Startup Repair and `sfc` restore from `WinSxS`, and those files are hard links to the damaged ones. Repairing that
needs the ISO: `dism /image:C:\ /cleanup-image /restorehealth /source:wim:X:\sources\install.esd:1`.
(Not tried here.)

## Cheaper things that help more

- Never force-stop a running or stopping machine without asking.
- A copy of `system.img` before risky changes (about 27 GB used; it did not fit on the phone that day).
- An offline check in the app: look for zeroed program files in the Windows partition and restore them from the ISO.
  This is what fixed it by hand.
