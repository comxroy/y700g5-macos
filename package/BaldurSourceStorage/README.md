# BaldurSourceStorage

Verified-root storage runtime for TB323FU / baldur (SM8850P), built by
`scripts/build-baldur-source-storage.py` into
`build/baldur-source-storage/libBaldurSourceStorage.a`.

| File | Exports |
| --- | --- |
| `SourceStorage.cpp` | `native_source_storage_start()`, `native_source_storage_parent()` |
| `SourceRootBinding.cpp` | `native_verified_block_root_authorized(dev_t)`, `native_owner_root_accepted`, `native_owner_root_mount_device` |
| `BootWatchdogPolicy.c` | `native_boot_watchdog_policy_apply(proc_t, user_addr_t)` |
| `SourceRootPolicies.cpp` | `native_source_root_policies_load()` (VROOTB01 handoff) |
| `RootPolicyBundle.h` | VROOTB01 bundle parser |

`native_source_storage_start()` is the `bsd_init.c` hook (XNU 0013): it gates on
`native-source-storage=1`, loads IOStorageFamily and APFS, authenticates the
owner root policies, registers the deferred source classes and starts NativeUfs.

The owner-root trust globals (`native_owner_root_accepted`,
`native_owner_root_mount_device`) are strong C definitions here; XNU's
`bsd_init.c` / `vfs_syscalls.c` owner-root code only references them.

## SM8850P storage facts

- UFS host controller base `0x01d84000`, size `0x3000`, SPI 265; GCC `0x00100000`.
- apps-smmu@15000000 is a qsmmu-v500 with 81 context banks; the map window is
  `kUfsSmmuMapBytes = 0x200000` (128 global pages, 0xd1000 bytes used).
- Root GPT partition name defaults to `unixnu` (`BALDUR_ROOT_PARTITION`).
