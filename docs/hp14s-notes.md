# HP 14s-dq5xxx Verification Notes (v1.1.2)

Target: HP Laptop 14s-dq5xxx (Board 8A1F, Core i3-1215U), macOS Sonoma 14.8.9 (23J631).

## Root cause of the 2026-12-24 00:57 WindowServer SIGBUS crash

During logout (FinderQuit at 00:57:19.824), WindowServer faulted offset 0x5ca7000 inside compressed 16 KiB chunk [0x5ca4000, 0x5ca8000) of /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h (UF_COMPRESSED, flags 0x80020) and died with SIGBUS (apfs_announce_hash_mismatch / decmpfs_pagein_compressed error 94).

Byte-level proof on the live shared cache:
- Patched byte @ 0x5ca4adf (SkyLight 0x74 -> 0xEB): SHA-256 = 18fe4a922f7086706ac4068ae8404d8f33af97b5f635c06c849e2af805b01b32 (exact match to "got" hash in APFS log).
- Original byte @ 0x5ca4adf restored to 0x74: SHA-256 = 6511a40c1fc7c5707eeabb158fa555c4372465acd55a002f5a5cc17153c6b2b5 (exact match to "expected" hash in APFS log).
- Subcache dyld_shared_cache_x86_64h.02 (AppleGVA ke1 -> keX @ 0x36179a) is also UF_COMPRESSED (0x80020) and carries the same latent risk.

This matches the same kernel mechanism as acidanthera/bugtracker#2575 on bluetoothd.

## Fix architecture (PageGuard 1.1.2-apfs1)

- Tracks patched pages (vnode_t, vnode_vid, offset, original 4 KiB bytes, patched 4 KiB bytes).
- Hooks _vnode_pagein: when vp && !upl, pre-evicts tracked neighbour pages in the same 64 KiB window via ubc_msync(..., UBC_INVALIDATE) outside IOLock, using a per-thread ActiveThreadSet anti-recursion guard so concurrent threads faulting the shared cache do not bypass each other.
- Hooks _cs_validate_page and _cs_validate_range: restores original bytes before Apple's validator when a resident patched page is revalidated, then re-applies patch bytes.
- Active on Sonoma and newer (>= KernelVersion::Sonoma), disabled in safe mode (-x).
- Escape hatches: -xedrmfixoff, -xedrmfixdbg, -xedrmfixbeta, -xedrmnoevict, -xedrmnorevalidate.

## Live stress test and post-promotion logs

50-cycle mmap + msync(MS_INVALIDATE) refault stress test (SkyLight 0x5ca4000 x30 + AppleGVA .02 0x360000 x20):
```text
SkyLight 0x5ca4adf = 0xeb (intact after refault)
AppleGVA .02 0x36179a = 0x58 ('X', intact after refault)
XeDRMFixEvictions: 2 -> 52   XeDRMFixEvictionErrors = 0   XeDRMFixRevalidationFailures = 0
XeDRMFixKE1Hits: 1 -> 22     XeDRMFixWSYUVHits: 1 -> 31
WindowServer PID 165 unchanged; 0 hash_mismatch; 0 decmpfs error 94; 0 SIGBUS
```

Internal EFI post-sleep check (2026-12-24 13:26):
```text
XeDRMFixVersion = "1.1.2"   XeDRMFixPageGuardVersion = "1.1.2-apfs1"
XeDRMFixPageGuardActive = Yes   PatchedPages = 2   Evictions = 2   EvictionErrors = 0
XeDRMFixRevalidationFailures = 0   KE1Hits = 3   WSYUVHits = 1
```

Binary SHA-256 (v1.1.2): 1a3b806f468f1109b487a8b140d3dad5a40fcf48b2eaea6c0ac00bddc54a7a85
Info.plist SHA-256: bc3e0041886fd690f9e32178cb71a51f0e1c5e7f922efe1efd2d3299785a377c

## Notes for future sessions

- Offsets 0x5ca4adf and 0x36179a are pinned to macOS Sonoma 14.8.9 (23J631). Re-verify before enabling on other macOS builds.
- Pair with Lilu built with TempExecutableMemorySize = 16384 (AbyanDimas/Lilu v1.7.3-hp14s.16k) when loading multiple Lilu plugins alongside AppleALC so AppleHDA hooks do not exhaust the default 4096 B trampoline buffer.
- Companion plugins using the same PageGuard pattern: HPCamFix 1.2.2 and BlueToolFixup 2.7.3-apfs1.
