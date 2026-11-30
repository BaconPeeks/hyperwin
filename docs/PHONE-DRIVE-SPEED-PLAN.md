# Phone drive speed plan (0.1.3)

Goal: games stored on the phone load faster. `P:` is the Phone drive (shared storage); `F:` will be the Fast
drive (the app's own storage).

Approved by the user 2026-11-26 for 0.1.3, in the order below. Nothing here is built yet.

## What is already there (checked in the code)

- The drive does not use vsock. Requests go through 24 shared-memory slots of 256 KiB each
  (`include/hw_files.h`), served in parallel by the phone (`app/src/main/cpp/files.c`).
- Read-ahead for small sequential reads (`guest/files/hwfiles.c`, `AHEAD_*`).
- Windows may cache file information for 4 seconds (`FileInfoTimeout = 4000`).
- The phone caches folder listings for 3 seconds (`LIST_CACHE_MS`).

So the link between Windows and the phone is not the limit. The limit is Android's storage layer: everything
under `/storage/emulated/0` passes through the MediaProvider FUSE daemon, which is slow for opening, listing
and looking up files, and adds delay to uncached reads.

## Step 1: remember "file not found"

Games probe many paths that do not exist (DLL search, `.ini` overrides, language packs). Each probe crosses to
the phone and through FUSE today.

- Where: `guest/files/hwfiles.c`, in the open/lookup path. A small table of paths that answered
  `STATUS_OBJECT_NAME_NOT_FOUND`, each kept for 1 to 2 seconds.
- **Invalidation is the whole risk.** Any create, rename, new folder or successful open-for-create through the
  drive must drop that path, and every path under a folder that is created or renamed, at once. Otherwise a
  game that checks for `save.dat`, creates it, and reopens it inside the window does not find its own file.
- A file that another Android app creates is not seen until the entry times out. That is why the time stays
  short. Do not raise it.
- Keys must follow the volume's case rule (see "Case" below).
- Measure: count of lookups that reach the phone during one game start, before and after.

Smallest change, no change for the user. First.

## Step 2: launch prefetch

The drive sees every read. Record them per program and read the same ranges early at the next launch.

- Record on the phone (`files.c`): program name, file path, offset, length, for the first minutes after a
  program first opens a file. Store a small list per program in the app's files folder. No file data is stored.
- At the next launch of that program (its first open through the drive), a background thread calls
  `posix_fadvise(fd, offset, length, POSIX_FADV_WILLNEED)` for the recorded ranges, in recorded order. The
  Linux kernel pulls those blocks into its page cache, so the later real reads do not wait for flash. The
  app's own memory stays small.
- How the phone learns which program is asking: the guest side adds the requesting process's image name to the
  open request (WinFsp gives the process id of the caller).
- **Memory bound, required.** On 2026-11-26 Android killed our games process during a low-memory burst
  (MemAvailable 1.8 of 11.8 GB) with a game running. Prefetch must not make that worse: cap the bytes advised
  per launch, skip it when free memory is low, and stop when the game starts reading faster than the warmer.
- Lists go stale when a game updates. Drop an entry whose file changed size or time, and rebuild the list
  from the next run.
- Works for files anywhere, slow storage included.
- Windows' own Prefetch files were considered and not chosen: they cover only the first seconds of a start
  and their format is undocumented. Our own record is exact. One free check: see whether Windows' SysMain
  service is on in our image and already warms files through `P:`.
- Measure: time from launch to menu for one large game, cold phone cache, with and without the list.

## Step 3: the fast drive, `F:`

Built 2026-11-27, ahead of steps 1 and 2 and without the measurement, by the user's decision. `F:` ("Fast") shows
one folder, `files/fast` in the app's storage, and nothing else of the app's (`HWF_VOL_FAST`; `files.c` refuses
"..", symbolic links and changes to the folder itself). The folder is casefolded (`chattr +F`), so names match in
any case without a search. If `F:` is taken in Windows, the drive gets another free letter.

Open: "Move to fast storage" / "Move back" in the app; a `DocumentsProvider` so Android's Files app can browse the
folder; the load-time measurement.

Decided by the user 2026-11-26: two drives with plain names.

- `P:` = **P**hone. Shared storage, as today. Other apps see it. Slower.
- `F:` = **F**ast. The app's own internal storage. Nothing else on the phone slows it down.

Files in the app's internal storage (`context.filesDir`, `/data/user/0/dev.hyperwin.app/files/...`) sit
directly on the phone's file system with no FUSE in between.

- `F:` is one more volume in the list the phone already publishes; `hwfiles.exe` runs one WinFsp file system
  per volume, so this is the existing design, not a new one. Its drive letter must be fixed to `F` (check how
  letters are given out today, and what happens if `F:` is taken), and its label should read "Fast".
- Being its own drive settles what a folder inside `P:` would have made awkward: a move between `P:` and `F:`
  is a copy by Windows' own rules, free space is reported per drive, and nothing can collide with a folder in
  shared storage.
- **Measure first.** One heavy game, same files, loaded from `P:` and from `F:`. Build the rest only if the
  difference is clear.

Things the design must settle:

- **Case.** Shared storage matches names without regard to case; the internal file system may not. Windows
  programs expect case not to matter. `files.c` already probes each volume for this (`Probes whether a volume
  root matches names case-insensitively`). `F:` needs the same care, and a per-folder name cache if lookups
  have to be matched by hand, or it will be slower than what it replaces.
- **Getting files in and out.** Other Android apps cannot see the app's internal storage. Inside Windows the
  user can simply copy from `P:` to `F:`. Also add "Move to fast storage" and "Move back" in the app, and offer
  the folder to Android's Files app through a `DocumentsProvider` so it can still be browsed.
- **Uninstall deletes it.** Say so in the app and in the drive's label or a readme file on it. Save games
  that live on `F:` are lost with it; a game's saves usually live under the Windows user profile on `C:`, but
  not always.
- **Space.** `F:` and Windows' own disk image share the same partition. Report the partition's free space.
- **No switch.** Decided by the user 2026-11-26: `F:` is always there, since it is the app's own storage and
  needs no permission. "Phone storage in Windows" keeps turning only `P:` on and off, and `F:` must not depend
  on the all-files permission that `P:` needs.

## Not chosen

- Having the graphics side fetch game files straight from Android storage. The game unpacks its own files in
  Windows and hands over finished textures; nothing tells the phone which file they came from.
- Replacing the transport. It is already shared memory.

## Order

1. Negative lookup cache.
2. Launch prefetch.
3. The fast drive `F:`, after its measurement.

All three are for 0.1.3. They do not touch the GPU driver work and can be done by a side thread.
