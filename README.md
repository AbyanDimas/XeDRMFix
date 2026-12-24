# XeDRMFix

`Lilu` plugin enabling AppleGVA / SkyLight DRM fallback on macOS Sonoma (`14.8.9` / `23J631`) with an APFS compressed-page `PageGuard` (`1.1.2-apfs1`).

> Personal hobby project, no warranty, issues/PRs disabled.

## Why this exists

1. **DRM fallback (`ke1 -> keX` / `74 -> EB`):** AppleGVA (`dyld_shared_cache_x86_64h.02`) and SkyLight (`dyld_shared_cache_x86_64h`) reject unsupported board/GPU combinations during FairPlay / protected-playback fallback on Intel Hackintosh systems.
2. **APFS `decmpfs error 94` / `SIGBUS` crash fix (`PageGuard`):** On Sonoma `14.8.9`, both `dyld_shared_cache_x86_64h` and `.02` have `UF_COMPRESSED` (`0x80020`). When `cs_validate_page` modifies a page inside a `16 KiB` compressed chunk and memory pressure later evicts a neighbouring page in that same chunk, refaulting the neighbour fails APFS chunk hash verification (`apfs_announce_hash_mismatch` / `decmpfs_pagein_compressed error 94`), killing `WindowServer` with `SIGBUS` (same root cause as `acidanthera/bugtracker#2575` on `bluetoothd`).

`PageGuard` (`src/PageGuard.hpp`) prevents that mismatch without touching the sealed System Volume:

- Records each patched page (`vnode_t`, `vnode_vid`, offset, original bytes, patched bytes).
- Hooks `_vnode_pagein`: when `vp && !upl`, pre-evicts tracked neighbour pages in the same `64 KiB` window (`ubc_msync(..., UBC_INVALIDATE)`) outside the lock, with per-thread re-entrancy tracking (`ActiveThreadSet`) so concurrent threads faulting the shared cache do not bypass each other.
- Hooks `_cs_validate_page` / `_cs_validate_range`: restores original bytes before calling Apple's validator when a resident patched page is revalidated, then re-applies the patch bytes.

## Boot arguments

| Argument | Effect |
| :--- | :--- |
| `-xedrmfixoff` | Disable `XeDRMFix` completely |
| `-xedrmfixdbg` | Enable verbose debug logging |
| `-xedrmfixbeta` | Allow loading on newer unsupported macOS versions |
| `-xedrmnoevict` | Disable `_vnode_pagein` neighbour pre-eviction |
| `-xedrmnorevalidate` | Disable original-byte restore on `_cs_validate_page` / `_cs_validate_range` |

`PageGuard` activates on macOS Sonoma and newer (`>= KernelVersion::Sonoma`) and is automatically inactive in safe mode (`-x`).

## IORegistry properties

Published on the IORegistry root (`/`):

- `XeDRMFixVersion`, `XeDRMFixHooks`, `XeDRMFixWSYUVEnabled`
- `XeDRMFixKE1Hits`, `XeDRMFixWSYUVHits`
- `XeDRMFixPageGuardVersion` (`"1.1.2-apfs1"`), `XeDRMFixPageGuardActive`, `XeDRMFixPageGuardEviction`, `XeDRMFixPageGuardRevalidation`
- `XeDRMFixPatchedPages`, `XeDRMFixEvictions`, `XeDRMFixEvictionErrors`, `XeDRMFixRevalidations`, `XeDRMFixRevalidationFailures`

Live-verified on Sonoma `14.8.9` (`23J631`) with a 50-cycle `mmap` + `msync(MS_INVALIDATE)` refault stress test across both `SkyLight` (`0x5ca4000`, `30` cycles) and `AppleGVA` `.02` (`0x360000`, `20` cycles): `XeDRMFixEvictions: 2 -> 52`, `XeDRMFixEvictionErrors = 0`, `XeDRMFixRevalidationFailures = 0`, `0` `hash_mismatch` / `SIGBUS`, `WindowServer` intact.

## Build & test

Requires Xcode Command Line Tools and checkouts of `Lilu` and `MacKernelSDK`.

```sh
# Build XeDRMFix.kext
LILU_REPO=/path/to/Lilu MACKERNELSDK=/path/to/MacKernelSDK ./scripts/build.sh

# Host unit tests for PageGuard (ASan + UBSan)
clang++ -std=c++17 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror \
  -Isrc tests/test_page_guard.cpp -o /tmp/test_page_guard && /tmp/test_page_guard
```

Load `XeDRMFix.kext` after `Lilu.kext` in OpenCore (`Kernel -> Add`, `MinKernel = 20.0.0`). Because `Lilu` plugins on Sonoma share the static trampoline buffer, pair with a `Lilu` build providing sufficient `TempExecutableMemorySize` when running multiple plugins alongside `AppleALC` (e.g. `16384` bytes).

## Limitations

- Target patch offsets (`AppleGVA` `0x36179a` in `.02` and `SkyLight` `0x5ca4adf` in `dyld_shared_cache_x86_64h`) are pinned specifically to macOS Sonoma `14.8.9` (`23J631`) and will need re-verification on other builds.
- `XeDRMFix` does not replace hardware DRM keys; it only restores fallback behavior alongside whatever Intel graphics stack (`WhateverXe`) is installed.

## Credits

- [Acidanthera](https://github.com/acidanthera) (Lilu, MacKernelSDK, acidanthera/bugtracker#2575 root-cause analysis)

Detailed root-cause hashes, PageGuard notes, and 50-cycle verification logs: [docs/hp14s-notes.md](docs/hp14s-notes.md).
