# XeDRMFix

Lilu plugin enabling AppleGVA/SkyLight DRM fallback on macOS Sonoma (`14.8.9` / `23J631`) with APFS compressed-page `PageGuard` (`1.1.2-apfs1`).

## Features
- Patches AppleGVA (`ke1` -> `keX`) and SkyLight (`74` -> `EB`) in `dyld_shared_cache_x86_64h` on Sonoma.
- `PageGuard`: pre-evicts tracked neighbour pages on `_vnode_pagein` (`64 KiB` window, per-thread re-entrancy tracking) and restores original bytes before `_cs_validate_page` / `_cs_validate_range` revalidation to prevent `apfs_announce_hash_mismatch` / `decmpfs error 94` `SIGBUS` crashes.
- Escape hatches: `-xedrmfixoff`, `-xedrmnoevict`, `-xedrmnorevalidate`.

## Build
```sh
LILU_REPO=/path/to/Lilu MACKERNELSDK=/path/to/MacKernelSDK ./scripts/build.sh
```
