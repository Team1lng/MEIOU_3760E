# MEIOU AK3760E field upgrade

This tool requires the factory-installed 64MiB boot environment and trusted
upgrade launcher. APP-only OTA fits in `/tmp`; system packages stay on the mounted
SD card. Factory programming continues to use the separate factory-image path.

The installed engine is `/usr/sbin/meiou-upgrade`. Only the prepared launcher may
use `--apply`: it must hold `/tmp/meiou-upgrade.lock`, stage the static engine at
`/tmp/meiou-upgrade.runtime/engine`, quiesce applications and supervision, and
prepare mounts and disable the watchdog before writing. The engine checks that it
is executing from that exact path and that the runtime directory, engine, and lock directory are owned
by root, have the expected types, are not symlinks, and are not writable by group
or other users. This prevents accidental direct use; it is not authentication
against privileged code. The engine does not kill processes, change mounts,
reboot, or write a success marker.

## Build and package

From the SDK directory:

```sh
make -C upgrade/meiou \
  CC=/opt/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi-gcc \
  OUTPUT=/tmp/meiou-upgrade
python3 -B upgrade/meiou/build_package.py --kind app --version 20261116 \
  --input-dir upgrade/platform --output /tmp/two_wire_indoor.update
```

`CROSS_COMPILE` and `OUTPUT` are overridable. Production derives `CC` from
`CROSS_COMPILE`, ignoring an ambient environment `CC`; an explicit make command
line `CC=...` overrides that choice. `HOSTCC` applies only to host-test builds.
Production always links
statically and removes `MEIOU_UPGRADE_TEST` even if supplied in compiler flags.
The Makefile does not install or run the binary.

Use `--kind system` for the six-image SD package. Input filenames are fixed by the
table below; unrelated files in an old staging directory are ignored. Each input
must be a nonempty regular file, within its partition capacity. Symlinks, devices,
FIFOs, output aliases of inputs, and unsafe output file types are rejected. Open
input descriptors are locked and checked for changes. Container header sanity is
checked for SquashFS v4, uImage, and DTB; this does not fully validate their internal
filesystems or bootability. The builder writes and syncs a temporary file beside
the destination, then atomically replaces the destination and syncs its directory.
It prints the complete package SHA256.

## Format version 1

A package is a 4096-byte ASCII manifest with NUL padding, followed immediately by
the listed payload bytes. There is no outer compression or executable script.
Every line below ends in a single LF; all bytes after `END\n` within the header
are zero. Unknown, duplicate, missing, or out-of-order fields are rejected.

```text
MEIOU-UPGRADE 1
product MEIOU
chip AK3760E
layout nor16m-v1
kind app
version 20261116
files 1
APP app.sqsh4 <decimal bytes> <64 lowercase hex SHA256>
END
```

`version` contains 1–64 ASCII characters from `[A-Za-z0-9._-]`. APP packages have
exactly one APP row. System packages use `kind system`, `files 6`, and exactly this
order, with ROOTFS last:

| Partition | Filename | Maximum bytes |
| --- | --- | ---: |
| DTB | EVB_CBDM_AK3760E_V1.0.1.dtb | 77,824 |
| KERNEL | uImage | 1,740,800 |
| LOGO | anyka_logo.rgb | 204,800 |
| USR | usr.sqsh4 | 3,276,800 |
| APP | app.sqsh4 | 5,120,000 |
| ROOTFS | root.sqsh4 | 2,560,000 |

Lengths count actual file bytes, including any image-internal padding. The
package must end exactly after the last payload. The header adds 4096 bytes to
the sum of the payload lengths. SHA256 detects corruption; this format does not
provide cryptographic signer authentication.

## Engine contract

`meiou-upgrade --check app|sd PACKAGE` checks the complete package and current
hardware layout without erasing or programming. Success prints only its complete
64-digit SHA256 and LF on stdout. Errors go to stderr. `app` accepts only an APP
package; `sd` accepts either kind.

`meiou-upgrade --apply app|sd PACKAGE` repeats all checks and then programs the
targets. Success is exit 0 with no stdout; progress and failures go to stderr.
Exit 2 is a usage/preflight failure with no erase attempted. Exit 3 means an erase
was attempted: the launcher must remain in maintenance, report failure, and never
resume normal use or automatically proceed to another partition. Signals or a
crash during apply must also be treated conservatively as possible partial writes.

`meiou-upgrade --watchdog-off` takes no package argument. The launcher invokes it
after quiescing all other users and immediately before apply. It has the same
production runtime guard as apply. It opens `/dev/watchdog` read-only with
`O_NOFOLLOW`/`O_CLOEXEC`, requires exclusive access through the driver, verifies
`WDIOC_GETSUPPORT` identity `ANYKA ak Watchdog`, issues `WDIOC_SETTIMEOUT` with
integer `-1`, and checks close. That vendor-specific request is implemented by
the SDK's `drivers/watchdog/ak_top_wdt.c` to stop the timer and clear NOWAYOUT.
Simply terminating a process or closing its watchdog descriptor is insufficient.
This command performs no MTD access and returns 0 on success, 2 on failure, with
no stdout. The launcher must not erase anything after a failure. Opening the
device starts its timer, so a query/disable failure may leave it running; unknown
watchdog identities are never sent the vendor-specific disable request.

`meiou-upgrade --run-status 3 PROGRAM [ARGS...]` is an internal process-status
helper, separate from firmware operations. It requires a writable FIFO on inherited
descriptor 3, leaves stdin/stdout/stderr intact, closes other inherited descriptors,
resets its own `SIGCHLD` disposition, and forks/execs `PROGRAM` directly with the
provided arguments. The worker closes descriptor 3 before exec. The helper waits
for the real worker status and writes exactly one byte: 0 for exit 0, 1 otherwise.
It exits 0 after successful work and delivery, 1 for worker/setup/delivery failure,
or 2 for invalid usage or a non-writable/non-FIFO status descriptor. Callers must
treat EOF without a status byte as failure. A broken result pipe is checked as an
I/O failure instead of terminating the reporter through SIGPIPE.

The application must fork and immediately exec this static helper, passing a
non-CLOEXEC status pipe as descriptor 3; it must not retain an APP-sized broker
while waiting for the worker. Descriptor enumeration and the waiting fork happen
after the helper has replaced the APP address space. This also isolates the wait
from the application's global `SIGCHLD=SIG_IGN` policy. This mode performs no MTD
or watchdog operations, requires no prepared runtime or root identity, invokes no
shell, and does not grant additional execution privilege. The application passes
only trusted installed program paths.

Package checking and applying require the following preflight:

- A regular package opened with `O_NOFOLLOW`, bounded length, full payload hashes,
  and an unchanged descriptor snapshot. Advisory locks reject cooperating writers
  where supported. The launcher must preserve the source for the whole operation;
  an advisory lock cannot stop a writer that ignores locking.
- Exactly one `mem=64M` and one `memsize=64M` token in `/proc/cmdline`. Missing,
  repeated, or conflicting values reject an older or ambiguous boot environment.
- The entire `/proc/mtd` layout: UBOOT 512000, ENV 4096, ENVBK 4096, DTB 77824,
  KERNEL 1740800, LOGO 204800, ROOTFS 2560000, CONFIG 307200, USR 3276800,
  APP 5120000, and DATA 2969600 bytes. Every label/index is unique; no additional
  partitions are accepted. Device indices are resolved by label, not fixed legacy
  numbers. Character-device identities are checked against their MTD indices.
- The kernel's `/sys/class/mtd/mtdN/offset` decimal attributes must match the
  actual layout: UBOOT `0`, ENV `0x7d000`, ENVBK `0x7e000`, DTB `0x7f000`,
  KERNEL `0x92000`, LOGO `0x23b000`, ROOTFS `0x26d000`, CONFIG `0x4de000`,
  USR `0x529000`, APP `0x849000`, DATA `0xd2b000`. A moved partition is rejected
  even if its label and capacity match. Missing offset attributes fail preflight.
- `MEMGETINFO` for all 11 devices: NOR type, expected capacity, 4096-byte erase
  blocks and the 256-byte write page reported by the enabled `ak_spiflash` driver
  (`FLASH_PAGESIZE`). Other write page sizes are rejected. Upgrade targets must
  also advertise write capability.
  Every target and its separate sync descriptor is opened and checked in preflight.
  UBOOT, ENV, ENVBK, CONFIG and DATA are always opened read-only and never targeted.

The engine uses one 64KiB I/O buffer plus bounded headers and SHA contexts. It
erases each full target with adjacent 4096-byte `MEMERASE` requests, checking each
result before continuing. This avoids the bundled `ak_spiflash` driver's large
erase path, which can omit trailing sectors for these partition offsets and sizes.
Any erase failure stops before further erases, payload writes or later targets.
The driver accepts a partial final write page, so the engine writes the exact
payload length without adding padding. It checks every read/write (including
partial writes and zero-byte failures), hashes the source again as it writes,
synchronizes, and reads the payload back for SHA256 verification. Any failure
stops the sequence.

The bundled Linux kernel's `drivers/mtd/mtdchar.c` has no `.fsync` operation;
`fsync()` therefore returns `EINVAL`. Its `mtdchar_close()` invokes `mtd_sync()`
for a writable open. The engine attempts `fsync`, permits only `EINVAL`/`ENOSYS`
as unsupported-operation results, then closes a separately pre-opened descriptor
to invoke that driver sync hook before readback. It retains the original locked
descriptor throughout, so there is no post-erase path lookup. `EIO` and all other
sync errors fail the upgrade. The kernel's `mtd_sync` hook has no error result;
real hardware flush behavior still requires device testing.

There is a single system image, so interruption or power loss can leave a partial
system and require factory recovery. Host tests cannot establish cold-boot,
power-loss, hardware timing, or actual flash-driver behavior.

## Host tests and license

```sh
python3 -B tests/test_upgrade_engine.py
```

Tests build a native engine with the explicit `MEIOU_UPGRADE_TEST` flag. This
variant requires `MEIOU_UPGRADE_TEST_ROOT` and never falls back to real host MTD.
It uses `proc_mtd`, `proc_cmdline`, ordinary `mtdN` files, `mtdN.offset` decimal
offsets, and `mtdN.info` geometry
fixtures beneath that temporary directory. The information fixture fields are
decimal `type size erasesize writesize flags`. Fault injection is confined to this
build. Erase tests use the same request iteration as production, with optional
`MEIOU_UPGRADE_TEST_TRACE_ERASE` tracing and
`MEIOU_UPGRADE_TEST_FAIL=erase@OFFSET+4096:PARTITION` fault injection. They check
every adjacent 4KiB request across all target capacities and ensure an internal
sector failure stops before further erases, writes, or later targets. Tracing is
enabled only by the sector tests to keep routine operation logs small.
Watchdog tests use an ordinary locked `watchdog` file, `watchdog.info`, and
`watchdog.state` beneath that same explicit test root; they never open a real host
watchdog. Production binaries contain none of the test environment overrides. The
runtime guard is tested separately with fake `readlink`/`lstat` system calls; tests
never run an ARM executable or a production engine against host devices.
Status-helper tests run real successful, failing, missing, and signalled host
programs with inherited `SIGCHLD=SIG_IGN`, and check descriptor closure, standard
I/O, rejection of invalid result descriptors, EOF and broken-pipe behavior.

The C implementation and Python builder are GPL-2.0-or-later. `sha256.c` is adapted
from `AK37E_SDK_V1.05/os/uboot/lib/sha256.c`, copyright 2001–2003 Christophe Devine,
original SPDX `GPL-2.0+`. Only the U-Boot includes and unused watchdog wrapper were
removed; the SHA256 implementation is unchanged. The header is adapted from that
SDK's `os/uboot/include/sha256.h`. Standard vectors and streaming results are tested
against Python `hashlib`. See [COPYING](COPYING) for GPL version 2.
