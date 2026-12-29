# XeDRMFix

Lilu plugin (1.1.2) for macOS Sonoma (14.8.9 / 23J631) that fixes two dyld shared cache issues on Intel Gen12 Hackintosh systems (AppleGVA KE1 and SkyLight fullscreen YUV detach) and includes APFS compressed-page PageGuard (1.1.2-apfs1) so patched shared-cache pages do not trigger decmpfs error 94 / SIGBUS crashes in WindowServer.

Supports KernelVersion::BigSur through KernelVersion::Sequoia (PageGuard activates on Sonoma and newer and stays off in safe mode -x). Personal hobby project, no warranty, issues and PRs disabled. See [docs/hp14s-notes.md](docs/hp14s-notes.md) for crash hashes and 50-cycle test output.

## 1. What XeDRMFix patches

Both anchors are unique across Sonoma 14.8.9 (23J631) dyld_shared_cache_x86_64h.* and are guarded by compile-time static_assert checks so neither crosses a 4 KiB page boundary:

| Target | File & offset | Change | Why |
| :--- | :--- | :--- | :--- |
| AppleGVA.framework __cstring | dyld_shared_cache_x86_64h.02 @ 0x36178d (byte +13 = 0x36179a) | ke1 -> keX | Disables FairPlay KE1 (avoids ME not loaded) while keeping Mac-5F9802EFE386AA28 hwe/hweBGRA/facetimeDecode/facetimeLPEnc/burstSize/pp flags |
| SkyLight::supported_detachable_format | dyld_shared_cache_x86_64h @ 0x5ca4add (byte +2 = 0x5ca4adf) | 0x74 0x29 (je +0x29) -> 0xEB 0x29 (jmp +0x29) | Keeps detached YUV layers on the Metal YCbCr shader path (same as windowed mode / AMD / Apple Silicon), avoiding TGLVA standalone scaler transfer failures (err=5, TransferImageAsync -12212, fullscreen black screen) |

```cpp
// 1) AppleGVA.framework: "ance = %p\n\0ke1\0GVA error: isMode" (offset 0x78d in page)
static constexpr size_t kKe1AnchorPageOffset = 0x78d;
static constexpr size_t kKe1DigitOffsetInAnchor = 13;
static const uint8_t kKe1Anchor[32] = {
    'a','n','c','e',' ','=',' ','%','p','\n', 0x00,
    'k','e','1', 0x00,
    'G','V','A',' ','e','r','r','o','r',':',' ','i','s','M','o','d','e'
};

// 2) SkyLight::supported_detachable_format (offset 0xadd in page)
// 84 db             test bl, bl       ; isIntel
// 74 29             je   +0x29        ; patched to EB 29 (jmp +0x29)
static constexpr size_t kWsYuvAnchorPageOffset = 0xadd;
static constexpr size_t kWsYuvBranchOffsetInAnchor = 2;
static const uint8_t kWsYuvAnchor[22] = {
    0x84, 0xDB, 0x74, 0x29,
    0x44, 0x89, 0xF7,
    0xBE, 0x41, 0x52, 0x47, 0x42,
    0xF2, 0x0F, 0x10, 0x45, 0xE8,
    0xF2, 0x0F, 0x10, 0x4D, 0xE0
};
```

Fast pre-check: patchValidatedRegion() scans the page offsets 0x78d and 0xadd before calling vn_getpath(), so unrelated binaries take zero path-lookup overhead. When an anchor matches, isDyldSharedCacheSubcache() verifies the path contains /dyld_shared_cache_x86_64h and excludes .map, .symbols, and .atlas.

## 2. How PageGuard works (src/PageGuard.hpp)

On Sonoma 14.8.9, dyld_shared_cache_x86_64h and .02 both have UF_COMPRESSED (0x80020). When cs_validate_page modifies a resident page inside a 16 KiB compressed chunk and memory pressure later evicts a neighbour page in that chunk (for example faulting 0x5ca7000 while patched 0x5ca4000 stayed resident), APFS fails chunk hash verification (apfs_announce_hash_mismatch / decmpfs_pagein_compressed error 94) and kills WindowServer with SIGBUS (same kernel issue as acidanthera/bugtracker#2575 on bluetoothd).

Flow:

```text
Boot:
  setupPageProtection() routes _vnode_pagein BEFORE _cs_validate_page / _cs_validate_range

Page fault in XNU (_vnode_pagein, vp != NULL && upl == NULL):
  -> evictPatchedNeighbours(vp, f_offset, size, upl_offset)
  -> lock gTrackedLock: check ActiveThreadSet(thread, vp), collect tracked
     neighbours inside 64 KiB window (0x10000) excluding fault page (start + required)
  -> unlock gTrackedLock (never call ubc_msync under lock)
  -> call _ubc_msync(vp, off, off + 4096, NULL, UBC_INVALIDATE) on each neighbour
  -> remove (thread, vp) from ActiveThreadSet
  -> continue into original _vnode_pagein

Code-sign validation (_cs_validate_page / _cs_validate_range):
  -> restoreTrackedRegion() puts original 4 KiB bytes back if a tracked page is revalidated
  -> call original validator
  -> recordRevalidationOutcome()
  -> if validated ok and tainted == 0: patchValidatedRegion() applies ke1->keX / 74->EB
     and stores (vp, vid, offset, original 4 KiB, patched 4 KiB)
```

Design notes:
- Chunk window is 64 KiB (kChunkSize = 0x10000), covering 16, 32, and 64 KiB decmpfs chunks.
- ActiveThreadSet tracks (thread, vp) pairs (16 slots) instead of a global vnode flag, so same-thread recursion is blocked while concurrent threads faulting the shared cache still evict neighbours.
- Table holds 8 tracked pages (kMaxTrackedPages = 8) with ring wraparound and stale vid reuse, backed by one 68 KiB allocation ((2 * 8 + 1) * 4096 bytes including scratch page).
- _vnode_pagein hook only runs when upl == nullptr (before XNU collects pages into a UPL).

```cpp
static int patchedVnodePagein(vnode_t vp, upl_t upl, upl_offset_t upl_offset,
                              vm_object_offset_t f_offset, upl_size_t size,
                              int flags, int *errorp) {
    // Only pre-evict when XNU passed a NULL UPL (filesystem has not collected pages yet).
    if (vp != nullptr && upl == nullptr && __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE) != 0)
        evictPatchedNeighbours(vp, f_offset, size, upl_offset);
    return FunctionCast(patchedVnodePagein, origVnodePagein)(
        vp, upl, upl_offset, f_offset, size, flags, errorp);
}
```

## 3. Boot-args and IORegistry keys

Boot-args:
- -xedrmfixoff: disable XeDRMFix completely
- -xedrmfixdbg: enable verbose debug logging
- -xedrmfixbeta: allow loading on newer unsupported macOS versions
- -wex-ws-gva: disable the SkyLight WSYUV detach patch (patchWsYuvDetach = false)
- -xedrmnoevict: disable _vnode_pagein neighbour pre-eviction
- -xedrmnorevalidate: disable original-byte restore on _cs_validate_page / _cs_validate_range

IORegistry keys published on root (/):
- XeDRMFixVersion (1.1.2), XeDRMFixHooks, XeDRMFixWSYUVEnabled
- XeDRMFixKE1Hits, XeDRMFixWSYUVHits
- XeDRMFixPageGuardVersion (1.1.2-apfs1), XeDRMFixPageGuardActive, XeDRMFixPageGuardEviction, XeDRMFixPageGuardRevalidation
- XeDRMFixPatchedPages, XeDRMFixEvictions, XeDRMFixEvictionErrors, XeDRMFixRevalidations, XeDRMFixRevalidationFailures

Quick check:
```sh
ioreg -rd1 -l | grep -E 'XeDRMFix'
```

50-cycle mmap + msync(MS_INVALIDATE) refault test on Sonoma 14.8.9 (SkyLight 0x5ca4000 x30 + AppleGVA .02 0x360000 x20): XeDRMFixEvictions 2 -> 52, XeDRMFixEvictionErrors = 0, XeDRMFixRevalidationFailures = 0, 0 hash_mismatch / SIGBUS, WindowServer intact.

## 4. Build and tests

Requires macOS Xcode Command Line Tools, Lilu, and MacKernelSDK. scripts/build.sh compiles with -arch x86_64 -mmacosx-version-min=11.0 -mkernel -std=c++17 -fno-rtti -fno-exceptions -Os, links with ld -kext against -lkmodc++ -lkmod, runs plutil -lint on Info.plist, prints Mach-O headers/load commands, and checks required symbols (_kmod_info, __realmain, __antimain, __start, __stop, _XeDRMFix_kern_start, _XeDRMFix_kern_stop).

```sh
# Build XeDRMFix.kext
LILU_REPO=/path/to/Lilu MACKERNELSDK=/path/to/MacKernelSDK ./scripts/build.sh

# Host unit tests for PageGuard (ASan + UBSan)
clang++ -std=c++17 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror \
  -Isrc tests/test_page_guard.cpp -o /tmp/test_page_guard && /tmp/test_page_guard
```

tests/test_page_guard.cpp covers 7 cases: WindowServer 0x5ca4000/0x5ca7000 and AppleGVA 0x361000 neighbour selection (no self-evict, cluster straddle, wrong vid/vnode), selectInRange + overflow guard, stale vid reuse, invalid/unaligned inputs, ring wraparound at 8 slots, ActiveThreadSet concurrency and capacity, and patch -> revalidate -> repatch.

Load XeDRMFix.kext after Lilu.kext in OpenCore (Kernel -> Add, MinKernel = 20.0.0). Pair with a Lilu build that raises TempExecutableMemorySize (for example 16384 bytes) when running multiple Lilu plugins alongside AppleALC.

## 5. Limitations

- Anchor offsets (AppleGVA 0x36179a in .02 and SkyLight 0x5ca4adf in dyld_shared_cache_x86_64h) are pinned to macOS Sonoma 14.8.9 (23J631) and must be re-checked on other builds.
- XeDRMFix does not supply hardware DRM keys; it only adjusts the fallback path alongside WhateverXe.

## 6. Credits and references

- [Acidanthera](https://github.com/acidanthera): Lilu kernel patcher, MacKernelSDK, and the acidanthera/bugtracker#2575 analysis of APFS decmpfs error 94 / SIGBUS.
- [AbyanDimas/HPCamFix](https://github.com/AbyanDimas/HPCamFix) and [AbyanDimas/BrcmPatchRAM](https://github.com/AbyanDimas/BrcmPatchRAM/tree/hp14s-2.7.3-apfs1): companion plugins sharing the same PageGuard mechanism.
