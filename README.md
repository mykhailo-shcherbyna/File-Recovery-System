# Basic File Recovery System

A cross-platform C++17 **file carver**. It scans the raw blocks of a volume for
known file signatures and extracts what it finds, without using the filesystem's
directory structure. A single-threaded carver and a multi-threaded
producer-consumer carver run on the same input so you can compare their speed.

Course project for *Operating Systems and Security* by **Kawtar Bidoukhach** and
**Mykhailo Shcherbyna** (May 2026). Kawtar Bidoukhach ran the Windows tests
(`WinDiskReader`, on a 15.84 GB NTFS USB flash drive) and Mykhailo Shcherbyna
the Linux tests (`TskDiskReader`, on a 2 GB NTFS partition).

> **Warning: read this before you run it**
>
> * **Raw disk access needs elevated privileges.** On Linux, reading `/dev/sdX1`
>   needs `root` (`sudo`). On Windows, opening `\\.\E:` needs an Administrator
>   prompt.
> * **Never write the output to the drive you are recovering from.** Every byte
>   written there can overwrite the deleted data you are after. Run the program
>   from a folder on a *different* drive.
> * **The output folders are deleted on every run.** `extracted_files_single/`
>   and `extracted_files_multi/` in the current folder are removed and recreated
>   each time.
> * The tool only **reads** the source volume. Still, work on a copy (a `dd`
>   image) whenever you can, and only scan media you own or are authorized to
>   examine.

## How it works

```
main.cpp ── picks the platform reader ──► IDiskReader
                                            ├─ TskDiskReader  (Linux/macOS, The Sleuth Kit)
                                            └─ WinDiskReader  (Windows, Win32 API + FSCTL_GET_VOLUME_BITMAP)

Carver (base: discoveries, output, carve_file/save_file)
  ├─ SingleThreadCarver  2-block sliding window, one thread
  └─ MultiThreadCarver   1 reader ─► bounded queue (128 x 1 MiB chunks) ─► N scanners
```

* **Scan:** look for headers in unallocated blocks only (`--mode deleted`) or
  in the whole volume (`--mode full`).
* **Extract:** from each header, read contiguous blocks until the footer,
  `max_size`, the end of the disk, or (deleted-only mode) the first allocated
  block.
* **Validate:** format-specific checks (JPEG markers, PNG IEND position, MP3
  ID3/frame sync, MP4 `ftyp`/`moov`/`mdat`). Each carver writes into its own
  folder in the current directory, `extracted_files_single/` or
  `extracted_files_multi/`, under `valid/<type>/` or `corrupted/<type>/`, for
  example `extracted_files_multi/valid/png/file_<byte offset>.png`.

Supported formats (see `File.h`), with the `<type>` name used for folders and
file extensions: JPEG (`jpg`), PNG (`png`), GIF89a (`gif`), PDF (`pdf`), ZIP
(`zip`), 7z (`7z`), DOC/OLE2 (`doc`), TXT starting with `Name:` (`txt`), EXE
with `MZ` (`exe`), MP3 with ID3v2 (`mp3`), MP4 with one of four `ftyp` box
sizes (`mp4`, `mp4b`, `mp4c`, `mp4d`).

## Building

C++17 and a **64-bit** compiler are required (formats go up to 4 GiB, and
recovered files are held in memory).

### Linux / macOS (needs The Sleuth Kit)

```bash
sudo apt install build-essential cmake pkg-config libtsk-dev
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build -j
```

Fedora: `sudo dnf install sleuthkit-devel`. macOS: `brew install sleuthkit`.
If TSK is installed somewhere non-standard, add
`-DCMAKE_PREFIX_PATH=/path/to/tsk`. The Linux tests used TSK 4.12.1.

### Windows

* **Visual Studio 2022:** open `BasicFileRecoverySystem.sln`, choose
  **x64** (Debug or Release), and build. The x86/Win32 configurations stop with
  a "requires a 64-bit build" error on purpose.
* **CMake:** `cmake -S . -B build -A x64` then
  `cmake --build build --config Release`.

No TSK is needed on Windows.

### Self-test (no root, no TSK, no real disk)

`tests/carver_selftest.cpp` runs both carvers against an in-memory disk image
(a mock `IDiskReader`). It covers
chunk boundaries, read errors, 2 MiB clusters, re-scans, ZIP trailers, full vs
deleted mode and the validators.

```bash
cmake -S . -B build -DFRS_BUILD_APP=OFF
```

```bash
cmake --build build && ctest --test-dir build --output-on-failure
```

## Usage

```
file_recovery [options] [disk_path]

  --mode deleted|full            unallocated space only (default) or whole volume
  --threads N                    total threads for the multi-thread carver (N >= 2)
  --max-files N                  files to extract per carver, 0 = all
  --extract parallel|sequential  multi-thread carver extraction (default parallel)
  -h, --help
```

Any setting you leave out is asked for interactively. Press Enter to accept a
default.

```bash
# Linux: a partition or a partition image (not a whole disk with a partition table)
sudo ./build/file_recovery --mode deleted --threads 4 --max-files 100 /dev/sdb1
```

```bash
./build/file_recovery --mode full --threads 4 --max-files 0 partition.img
```

```bat
:: Windows (Administrator prompt), NTFS volume E:
file_recovery.exe --mode deleted --threads 16 --max-files 100 --extract sequential E:
```

`--extract parallel` (the default) sets `MultiThreadCarver::use_multi` to
`true`: the multi-thread carver splits the files to extract across its threads.
`--extract sequential` sets it to `false`: that carver extracts one file at a
time. Sequential is often as fast on USB flash drives, where I/O is the limit.

## Known limitations

* **Contiguous carving only.** Extraction reads blocks straight forward from
  the header. Fragmented files (common for large JPEG/MP4 on a busy drive) come
  out partial and usually end up in `corrupted/`. In deleted-only mode,
  extraction stops at the first allocated block. In full-disk mode it reads
  straight through, so a fragmented file comes out with another file's blocks
  spliced into it.
* **Validation is a set of spot checks.** PNG is only checked for the IEND
  chunk in its last 8 bytes; chunk lengths and CRCs are not verified. A
  fragmented PNG carved in full-disk mode can therefore land in `valid/` even
  though its image data is broken (seen in testing on an ext4 image). JPEG
  checks markers and byte statistics, MP3 checks the ID3 header and frame sync
  words, MP4 checks the `ftyp` box size and brand and looks for `moov`/`mdat`
  anywhere in the data, GIF, PDF and ZIP only need their footer near the end,
  and EXE, TXT, 7z and DOC get no checks beyond their signature and size
  limits.
* **Many false positives.** Short signatures (`MZ` for EXE, `Name:` for TXT)
  match random data all the time; in the Windows test on the 15.84 GB USB
  flash drive, most of the 105,435 hits were EXE false positives. Every ZIP
  member's local header (`PK 03 04`), including the members inside DOCX/XLSX
  files, is reported as its own `zip`.
  `valid/` means "passed the checks", not "guaranteed intact".
* **Footer handling is heuristic.** Extraction stops at the first block that
  contains a footer, taking the last footer inside that block. JPEGs with an
  embedded EXIF thumbnail (which has its own `FF D9`) and PDFs with incremental
  updates (several `%%EOF`) can be cut short. GIF's `00 3B` footer is very
  common, so GIFs can be cut short too.
* **No footer means a size cap.** MP3, MP4, 7z, DOC, EXE and TXT are extracted
  up to `max_size` (up to 4 GiB for MP4) and may carry trailing garbage. Each
  file is held in RAM while it is validated. With parallel extraction, several
  large files can be in memory at once, so use `--max-files` or
  `--extract sequential` on machines with little RAM.
* **Linux: filesystem at offset 0 only.** `TskDiskReader` opens the filesystem at
  byte 0 of the given path. For a whole-disk image, extract the partition first
  (find it with `mmls`, then use `dd`) or pass the partition device.
* **Windows: deleted-only mode needs NTFS.** The volume bitmap's cluster 0 is
  byte 0 only on NTFS. On FAT/exFAT, or when the bitmap cannot be read, the
  program says so and falls back to a full scan. Pass a volume (`E:`, `E:\` or
  `\\.\E:`; the first two are turned into `\\.\E:`), not `\\.\PhysicalDriveN`.
* **Test coverage.** The self-test runs on Linux under AddressSanitizer,
  UndefinedBehaviorSanitizer and ThreadSanitizer, and the Linux build is
  checked with TSK 4.12.1 on small synthetic NTFS and ext4 images.
  `WinDiskReader` is checked on Linux against a simulated volume only, so on
  Windows build it with MSVC and try it on a test volume before relying on it.
* ZIP: the EOCD comment (if any) is not included in the recovered file.

## Behaviour notes

* Both carvers extract through the same code (`Carver::carve_file()`), so for
  the same input they report the same valid and corrupted files. In
  deleted-only mode extraction stops at the first allocated block; in full-disk
  mode files in allocated space are extracted too.
* Every byte is scanned exactly once, so the "Duplicates" counter is normally
  0; it is a safety net.
* Windows: the cluster size comes from `GetDiskFreeSpace()` for the volume's
  drive letter.
