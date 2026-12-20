# BaldurUfs

SM8850P (TB323FU / baldur) UFS 4.x transport and persistent storage, ported
from the UniXNU public-source ShengUfs UFS driver.

The driver adopts the controller the ABL left running (the firmware-owned HS-G5
link and its SMMU SID 0x60 identity window are inherited read-only, never
reprogrammed) and serves the root image windows as read-only block devices.

## Build and interface

`scripts/build-baldur-source-storage.py` compiles this driver together with the
public IOStorageFamily `IOBlockStorageDevice` adapter, `BaldurSourceStorage` and
the verified-root provider into `build/baldur-source-storage/libBaldurSourceStorage.a`.

The arm64e source-storage runtime loads the original IOStorageFamily and APFS,
checks the original base class size, authenticates the owner root policies,
registers the source classes, and starts NativeUfs on the platform root. Its
runtime metadata has a separate name and inherits the original storage
metaclass; its C++ class name is preserved for compiler-generated arm64e
pointer authentication.

`native-source-storage=1 native-ufs-root=1` selects this path. The root policy
tables travel in `kernel.macho.vroot`; only the owner public anchor is linked
into the kernel.

| Boot argument | Effect |
| --- | --- |
| `baldur-root-partition=NAME` | Root GPT partition name (default `unixnu`; the compile-time `BALDUR_ROOT_PARTITION`) |
| `native-ufs-lun=N` | Root LUN (0 or 4) |
| `native-ufs-wait=0|1|2` | Completion wait mode: paced, spin (default), sleep |

## Command path

Up to 32 commands run at once, one per command slot. The request list sits on a
write-combined page of its own, so slot s uses list entry s; without that page
16 slots use the even entries of the DMA region, so no two entries share a cache
line on this non-coherent stream. Region A holds slots 0 to 15 (slot 0 keeps the
original layout), region B slots 16 to 31. The last slot serves the panic path;
a full pool hands a freed slot to its oldest waiter.

Completion uses the controller interrupt (GIC SPI 265) with UTRCE and the UTRD
interrupt bit, as Linux ufshcd. The handler wakes the waiters of the commands
whose doorbell bits cleared. A wait polls for its first 200 microseconds
without blocking, one WFE between two polls, and sleeps on the interrupt after
that or as soon as a preemption is pending on its CPU. Bring-up and the panic
path poll with `IODelay`.

Page-aligned buffers are read and written by DMA straight into their pages
through a PRDT of up to 64 entries and 1 MiB per command; other buffers use the
slot's 128 KiB data area. Data is cleaned to memory before the doorbell; after
the command only data the device wrote is invalidated, so the source of a write
stays as the CPU has it. A command answered with BUSY or TASK SET FULL is sent
again after a pause. Root window reads each take their own bounce buffer.

A window device is read-only and reports a solid state medium, which XNU reads
through DKIOCISSOLIDSTATE for its I/O throttle periods, read-ahead and page-in
cluster sizes.

## Verified-root tables

Every window block is checked against its SHA-256 in the owner-signed table
before it is served. A header-only policy keeps its table in the root image
object `<window>.vroot`. At bring-up the whole table is read once and checked
against the digest in the signed header; only a SHA-256 of each 4096-byte table
page stays in memory, read-only. A block's table page then comes from a wired
cache shared by all windows, or is read from the object on LUN 0 through the
transport (never through a window), checked against its kept page hash and
cached.

| Boot argument | Effect |
| --- | --- |
| `native-vroot-cache=N` | Table page cache in MiB (default 8: 2048 pages, 1 GiB of image) |
| `native-vroot-cache=0` | Keep every window's whole table wired, no cache |

## SM8850P facts

- UFS host controller `0x01d84000`, size `0x3000` (SPI 265); GCC `0x00100000`.
- apps-smmu `0x15000000` is a qsmmu-v500: 81 context banks, 128 global pages,
  `kUfsSmmuMapBytes = 0x200000`; UFS SID 0x60 is left on CB0 passthrough by
  the ABL and is validated read-only (`BALDUR_INHERITED_UFS_DMA = 1`).
- Runs with `NATIVE_UFS_SM8850 = 1`, `NATIVE_UFS_READ_ONLY = 1`,
  `BALDUR_UFS_DATA_TAIL = 1`.
