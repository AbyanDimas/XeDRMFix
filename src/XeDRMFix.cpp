#include <Headers/kern_api.hpp>
#include <Headers/plugin_start.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/memory_object_types.h>
#include <sys/param.h>
#include <sys/ubc.h>
#include <sys/vnode.h>
#include "PageGuard.hpp"

static constexpr const char *kXeDRMFixVersion = "1.1.2";
static constexpr const char *kPageGuardVersion = "1.1.2-apfs1";

using t_csValidatePage = void (*)(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset, const void *data, int *validatedP, int *taintedP, int *nxP);
using t_csValidateRange = boolean_t (*)(vnode_t vp, memory_object_t pager, memory_object_offset_t rangeOffset, const void *data, memory_object_size_t dataSize, unsigned *tainted);
using t_ubc_msync = errno_t (*)(vnode_t, off_t, off_t, off_t *, int);
using t_vnode_vid = uint32_t (*)(vnode_t);

static mach_vm_address_t origCsValidatePage {0};
static mach_vm_address_t origCsValidateRange {0};
static mach_vm_address_t origVnodePagein {0};
static t_ubc_msync fnUbcMsync {nullptr};
static t_vnode_vid fnVnodeVid {nullptr};

static bool patchWsYuvDetach {true};
static bool gEvictionEnabled {false};
static bool gRevalidationEnabled {false};

static volatile SInt32 ke1Hits {0};
static volatile SInt32 wsYuvHits {0};

struct TrackedPayload {
	uint8_t *original;
	uint8_t *patched;
};

static constexpr size_t kTrackedStorageSize = (2U * XePageGuard::kMaxTrackedPages + 1U) * PAGE_SIZE;
static IOLock *gTrackedLock {nullptr};
static uint8_t *gTrackedStorage {nullptr};
static uint8_t *gScratchPage {nullptr};
static TrackedPayload gPayloads[XePageGuard::kMaxTrackedPages] {};
static XePageGuard::SelectionTable gSelection {};
static XePageGuard::ActiveThreadSet gActiveThreads {};
static size_t gTrackedCount {0};
static uint32_t gEvictionCount {0};
static uint32_t gEvictionErrors {0};
static uint32_t gRevalidationCount {0};
static uint32_t gRevalidationFailures {0};
static bool gEvictionLogged {false};
static bool gEvictionErrLogged {false};
static bool gRevalidationLogged {false};
static bool gRevalidationFailLogged {false};

// Verified unique across the entire macOS Sonoma 14.8.9 (23J631) dyld_shared_cache_x86_64h.*
// 1) AppleGVA.framework __cstring in dyld_shared_cache_x86_64h.02 @ 0x36178d (page offset 0x78d).
//    CFSTR("ke1") at va=0x7ffa40019780 -> 0x7ffa00361798 ("ke1\0", len 3).
//    Changing "ke1" -> "keX" disables FairPlay KE1 (avoids "ME not loaded" without losing
//    Mac-5F9802EFE386AA28's hwe/hweBGRA/facetimeDecode/facetimeLPEnc/burstSize/pp flags).
static constexpr size_t kKe1AnchorPageOffset = 0x78d;
static constexpr size_t kKe1DigitOffsetInAnchor = 13; // '1' in "ance = %p\n\0ke1\0GVA error: isMode"
static const uint8_t kKe1Anchor[32] = {
	'a','n','c','e',' ','=',' ','%','p','\n', 0x00,
	'k','e','1', 0x00,
	'G','V','A',' ','e','r','r','o','r',':',' ','i','s','M','o','d','e'
};

// 2) SkyLight::supported_detachable_format in dyld_shared_cache_x86_64h @ 0x5ca4add (page offset 0xadd).
//    84 db                test  bl, bl           ; isIntel
//    74 29                je    +0x29            ; if (!isIntel) return false (Metal YCbCr shader)
//    44 89 f7             mov   edi, r14d
//    be 41 52 47 42       mov   esi, 'BGRA'
//    f2 0f 10 45 e8       movsd xmm0, [rbp-0x18]
//    f2 0f 10 4d e0       movsd xmm1, [rbp-0x20]
//    Patching byte +2 (0x74 -> 0xEB) keeps detached YUV layers on the Metal YCbCr shader path
//    (same as windowed mode / AMD / Apple Silicon), avoiding WindowServer's broken TGLVA
//    standalone scaler transfer (err=5 -> TransferImageAsync -12212 -> fullscreen black screen).
static constexpr size_t kWsYuvAnchorPageOffset = 0xadd;
static constexpr size_t kWsYuvBranchOffsetInAnchor = 2;
static const uint8_t kWsYuvAnchor[22] = {
	0x84, 0xDB, 0x74, 0x29,
	0x44, 0x89, 0xF7,
	0xBE, 0x41, 0x52, 0x47, 0x42,
	0xF2, 0x0F, 0x10, 0x45, 0xE8,
	0xF2, 0x0F, 0x10, 0x4D, 0xE0
};

static bool isDyldSharedCacheSubcache(char *path, size_t len) {
	if (!path || len == 0)
		return false;
	char *pos = strnstr(path, "/dyld_shared_cache_x86_64h", len);
	if (!pos)
		return false;
	size_t rem = len - static_cast<size_t>(pos - path);
	if (strnstr(pos, ".map", rem) || strnstr(pos, ".symbols", rem) || strnstr(pos, ".atlas", rem))
		return false;
	return true;
}

static void freePageGuardTracking() {
	if (gTrackedLock != nullptr) {
		IOLockFree(gTrackedLock);
		gTrackedLock = nullptr;
	}
	if (gTrackedStorage != nullptr) {
		IOFree(gTrackedStorage, kTrackedStorageSize);
		gTrackedStorage = nullptr;
		gScratchPage = nullptr;
	}
}

static bool hasTrackedPointer(vnode_t vp) {
	const size_t count = __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < count; ++i) {
		if (__atomic_load_n(&gSelection.entries[i].vp, __ATOMIC_RELAXED) == vp)
			return true;
	}
	return false;
}

static void recordTrackedPageLocked(vnode_t vp, uint32_t vid, uint64_t offset, const uint8_t *original, const uint8_t *patched) {
	size_t slot = 0;
	bool isNew = false;
	if (!gSelection.selectSlot(vp, vid, offset, &slot, &isNew))
		return;
	memcpy(gPayloads[slot].original, original, PAGE_SIZE);
	memcpy(gPayloads[slot].patched, patched, PAGE_SIZE);
	__atomic_store_n(&gSelection.entries[slot].vp, vp, __ATOMIC_RELEASE);
	if (isNew)
		__atomic_store_n(&gTrackedCount, gSelection.count, __ATOMIC_RELEASE);
}

static size_t restoreTrackedRegion(vnode_t vp, memory_object_offset_t regionOffset, const void *data, size_t dataSize) {
	if (!gRevalidationEnabled || gTrackedLock == nullptr || fnVnodeVid == nullptr)
		return 0;
	if (regionOffset < 0 || !hasTrackedPointer(vp))
		return 0;

	const uint32_t vid = fnVnodeVid(vp);
	size_t slots[XePageGuard::kMaxTrackedPages];
	size_t restored = 0;
	uint8_t *base = const_cast<uint8_t *>(static_cast<const uint8_t *>(data));

	IOLockLock(gTrackedLock);
	const size_t n = gSelection.selectInRange(vp, vid, static_cast<uint64_t>(regionOffset),
	                                          static_cast<uint64_t>(dataSize), slots,
	                                          XePageGuard::kMaxTrackedPages);
	for (size_t i = 0; i < n; ++i) {
		const size_t slot = slots[i];
		const uint64_t rel = gSelection.entries[slot].offset - static_cast<uint64_t>(regionOffset);
		if (rel + PAGE_SIZE <= dataSize && memcmp(base + rel, gPayloads[slot].patched, PAGE_SIZE) == 0) {
			memcpy(base + rel, gPayloads[slot].original, PAGE_SIZE);
			++restored;
		}
	}
	IOLockUnlock(gTrackedLock);
	return restored;
}

static void recordRevalidationOutcome(size_t restored, bool validOk, memory_object_offset_t regionOffset) {
	if (restored == 0)
		return;
	__atomic_fetch_add(&gRevalidationCount, static_cast<uint32_t>(restored), __ATOMIC_RELAXED);
	if (!validOk) {
		__atomic_fetch_add(&gRevalidationFailures, static_cast<uint32_t>(restored), __ATOMIC_RELAXED);
		if (!__atomic_exchange_n(&gRevalidationFailLogged, true, __ATOMIC_RELAXED)) {
			SYSLOG("xedrm", "revalidation FAILED at offset 0x%llx (count=%zu)",
			       static_cast<unsigned long long>(regionOffset), restored);
		}
	} else if (!__atomic_exchange_n(&gRevalidationLogged, true, __ATOMIC_RELAXED)) {
		SYSLOG("xedrm", "revalidated %zu patched dyld page(s) at offset 0x%llx with original bytes (ok)",
		       restored, static_cast<unsigned long long>(regionOffset));
	}
}

static void evictPatchedNeighbours(vnode_t vp, vm_object_offset_t start, upl_size_t size, upl_offset_t required) {
	if (!hasTrackedPointer(vp))
		return;

	const uint32_t vid = fnVnodeVid(vp);
	const void *selfThread = static_cast<const void *>(current_thread());
	uint64_t victims[XePageGuard::kMaxTrackedPages];
	size_t victimCount = 0;
	bool entered = false;

	IOLockLock(gTrackedLock);
	if (!gActiveThreads.contains(selfThread, vp)) {
		victimCount = gSelection.selectNeighbours(vp, vid, static_cast<uint64_t>(start),
		                                          static_cast<uint64_t>(size),
		                                          static_cast<uint64_t>(required),
		                                          victims, XePageGuard::kMaxTrackedPages);
		if (victimCount > 0)
			entered = gActiveThreads.enter(selfThread, vp);
	}
	IOLockUnlock(gTrackedLock);

	if (victimCount == 0 || !entered)
		return;

	// Never call ubc_msync while holding gTrackedLock.
	for (size_t i = 0; i < victimCount; ++i) {
		const off_t off = static_cast<off_t>(victims[i]);
		const errno_t err = fnUbcMsync(vp, off, off + PAGE_SIZE, nullptr, UBC_INVALIDATE);
		if (err == 0) {
			__atomic_fetch_add(&gEvictionCount, 1U, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&gEvictionErrors, 1U, __ATOMIC_RELAXED);
			if (!__atomic_exchange_n(&gEvictionErrLogged, true, __ATOMIC_RELAXED)) {
				SYSLOG("xedrm", "ubc_msync eviction failed for dyld page 0x%llx (err %d)",
				       static_cast<unsigned long long>(off), err);
			}
		}
		if (!__atomic_exchange_n(&gEvictionLogged, true, __ATOMIC_RELAXED)) {
			SYSLOG("xedrm", "evicted patched dyld page 0x%llx before pagein 0x%llx+0x%x req=0x%x (err %d)",
			       static_cast<unsigned long long>(off), static_cast<unsigned long long>(start),
			       size, required, err);
		}
	}

	IOLockLock(gTrackedLock);
	gActiveThreads.leave(selfThread, vp);
	IOLockUnlock(gTrackedLock);
}

static int patchedVnodePagein(vnode_t vp, upl_t upl, upl_offset_t upl_offset, vm_object_offset_t f_offset, upl_size_t size, int flags, int *errorp) {
	// Only pre-evict when XNU passed a NULL UPL (filesystem has not collected pages yet).
	if (vp != nullptr && upl == nullptr && __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE) != 0)
		evictPatchedNeighbours(vp, f_offset, size, upl_offset);
	return FunctionCast(patchedVnodePagein, origVnodePagein)(vp, upl, upl_offset, f_offset, size, flags, errorp);
}

static void patchValidatedRegion(vnode_t vp, memory_object_offset_t regionOffset, const void *data, size_t dataSize) {
	if (!vp || !data || regionOffset < 0 || dataSize < PAGE_SIZE || dataSize > 32U * 1024U * 1024U)
		return;
	if ((static_cast<uint64_t>(regionOffset) & (PAGE_SIZE - 1)) != 0 || (dataSize & (PAGE_SIZE - 1)) != 0)
		return;

	// Fast pre-check before touching vn_getpath so unrelated binaries stay completely zero-overhead.
	const uint8_t *bytes = static_cast<const uint8_t *>(data);
	bool maybeKe1 = false;
	bool maybeWsYuv = false;
	static_assert(kKe1AnchorPageOffset + sizeof(kKe1Anchor) <= PAGE_SIZE, "ke1 anchor crosses page");
	static_assert(kWsYuvAnchorPageOffset + sizeof(kWsYuvAnchor) <= PAGE_SIZE, "wsyuv anchor crosses page");

	for (size_t off = 0; off + PAGE_SIZE <= dataSize; off += PAGE_SIZE) {
		const uint8_t *pg = bytes + off;
		if (pg[kKe1AnchorPageOffset] == 'a' &&
		    memcmp(pg + kKe1AnchorPageOffset, kKe1Anchor, sizeof(kKe1Anchor)) == 0) {
			maybeKe1 = true;
		}
		if (patchWsYuvDetach &&
		    pg[kWsYuvAnchorPageOffset] == 0x84 &&
		    pg[kWsYuvAnchorPageOffset + 1] == 0xDB &&
		    pg[kWsYuvAnchorPageOffset + 2] == 0x74 &&
		    memcmp(pg + kWsYuvAnchorPageOffset, kWsYuvAnchor, sizeof(kWsYuvAnchor)) == 0) {
			maybeWsYuv = true;
		}
	}
	if (!maybeKe1 && !maybeWsYuv)
		return;

	char path[MAXPATHLEN];
	int pathlen = MAXPATHLEN;
	if (vn_getpath(vp, path, &pathlen) != 0)
		return;
	size_t len = strnlen(path, MAXPATHLEN);
	if (!isDyldSharedCacheSubcache(path, len))
		return;

	const bool track = (gTrackedLock != nullptr && gScratchPage != nullptr && fnVnodeVid != nullptr &&
	                    (gEvictionEnabled || gRevalidationEnabled));
	const uint32_t vid = track ? fnVnodeVid(vp) : 0;

	uint8_t *base = const_cast<uint8_t *>(bytes);
	for (size_t off = 0; off + PAGE_SIZE <= dataSize; off += PAGE_SIZE) {
		uint8_t *pg = base + off;
		const bool hitKe1 = maybeKe1 &&
			memcmp(pg + kKe1AnchorPageOffset, kKe1Anchor, sizeof(kKe1Anchor)) == 0;
		const bool hitWsYuv = maybeWsYuv &&
			memcmp(pg + kWsYuvAnchorPageOffset, kWsYuvAnchor, sizeof(kWsYuvAnchor)) == 0;
		if (!hitKe1 && !hitWsYuv)
			continue;

		const uint64_t pageOff = static_cast<uint64_t>(regionOffset) + static_cast<uint64_t>(off);
		if (track) {
			IOLockLock(gTrackedLock);
			memcpy(gScratchPage, pg, PAGE_SIZE);
		}
		if (hitKe1)
			pg[kKe1AnchorPageOffset + kKe1DigitOffsetInAnchor] = 'X';
		if (hitWsYuv)
			pg[kWsYuvAnchorPageOffset + kWsYuvBranchOffsetInAnchor] = 0xEB;
		if (track) {
			recordTrackedPageLocked(vp, vid, pageOff, gScratchPage, pg);
			IOLockUnlock(gTrackedLock);
		}

		if (hitKe1) {
			SInt32 prev = OSIncrementAtomic(&ke1Hits);
			if (prev == 0) {
				SYSLOG("xedrm", "patched AppleGVA ke1 -> keX at offset 0x%llx",
				       static_cast<unsigned long long>(pageOff + kKe1AnchorPageOffset + kKe1DigitOffsetInAnchor));
			}
		}
		if (hitWsYuv) {
			SInt32 prev = OSIncrementAtomic(&wsYuvHits);
			if (prev == 0) {
				SYSLOG("xedrm", "patched SkyLight supported_detachable_format (74->EB) at offset 0x%llx",
				       static_cast<unsigned long long>(pageOff + kWsYuvAnchorPageOffset + kWsYuvBranchOffsetInAnchor));
			}
		}
	}
}

static void patchedCsValidatePage(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset, const void *data, int *validatedP, int *taintedP, int *nxP) {
	size_t restored = 0;
	if (vp != nullptr && data != nullptr && pageOffset >= 0 && (static_cast<uint64_t>(pageOffset) & (PAGE_SIZE - 1)) == 0)
		restored = restoreTrackedRegion(vp, pageOffset, data, PAGE_SIZE);

	FunctionCast(patchedCsValidatePage, origCsValidatePage)(vp, pager, pageOffset, data, validatedP, taintedP, nxP);
	const bool validOk = (validatedP != nullptr && *validatedP != 0 && (taintedP == nullptr || *taintedP == 0));
	recordRevalidationOutcome(restored, validOk, pageOffset);
	if (validOk)
		patchValidatedRegion(vp, pageOffset, data, PAGE_SIZE);
}

static boolean_t patchedCsValidateRange(vnode_t vp, memory_object_t pager, memory_object_offset_t rangeOffset, const void *data, memory_object_size_t dataSize, unsigned *tainted) {
	const bool saneRegion = (vp != nullptr && data != nullptr && rangeOffset >= 0 &&
	                         dataSize >= PAGE_SIZE && dataSize <= 32U * 1024U * 1024U &&
	                         (static_cast<uint64_t>(rangeOffset) & (PAGE_SIZE - 1)) == 0 &&
	                         (static_cast<uint64_t>(dataSize) & (PAGE_SIZE - 1)) == 0);
	size_t restored = 0;
	if (saneRegion)
		restored = restoreTrackedRegion(vp, rangeOffset, data, static_cast<size_t>(dataSize));

	boolean_t res = FunctionCast(patchedCsValidateRange, origCsValidateRange)(vp, pager, rangeOffset, data, dataSize, tainted);
	const bool validOk = (res && (tainted == nullptr || *tainted == 0));
	recordRevalidationOutcome(restored, validOk, rangeOffset);
	if (validOk && saneRegion)
		patchValidatedRegion(vp, rangeOffset, data, static_cast<size_t>(dataSize));
	return res;
}

static bool serializeU32Atomic(volatile uint32_t *val, OSSerialize *s) {
	auto n = OSNumber::withNumber(__atomic_load_n(val, __ATOMIC_RELAXED), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializeKe1Hits(void *, void *, OSSerialize *s) {
	auto n = OSNumber::withNumber(static_cast<uint32_t>(__atomic_load_n(&ke1Hits, __ATOMIC_RELAXED)), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializeWsYuvHits(void *, void *, OSSerialize *s) {
	auto n = OSNumber::withNumber(static_cast<uint32_t>(__atomic_load_n(&wsYuvHits, __ATOMIC_RELAXED)), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializePatchedPages(void *, void *, OSSerialize *s) {
	auto n = OSNumber::withNumber(static_cast<uint32_t>(__atomic_load_n(&gTrackedCount, __ATOMIC_RELAXED)), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializeEvictions(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gEvictionCount, s); }
static bool serializeEvictionErrors(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gEvictionErrors, s); }
static bool serializeRevalidations(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gRevalidationCount, s); }
static bool serializeRevalidationFailures(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gRevalidationFailures, s); }

static void setupPageProtection(KernelPatcher &patcher) {
	if (getKernelVersion() < KernelVersion::Sonoma) {
		SYSLOG("xedrm", "page guard not needed below Sonoma");
		return;
	}
	if (checkKernelArgument("-x")) {
		SYSLOG("xedrm", "page guard disabled in safe mode");
		return;
	}
	gEvictionEnabled = !checkKernelArgument("-xedrmnoevict");
	gRevalidationEnabled = !checkKernelArgument("-xedrmnorevalidate");

	fnVnodeVid = reinterpret_cast<t_vnode_vid>(patcher.solveSymbol(KernelPatcher::KernelID, "_vnode_vid"));
	if (fnVnodeVid == nullptr) {
		patcher.clearError();
		SYSLOG("xedrm", "failed to resolve _vnode_vid, page guard disabled");
		gEvictionEnabled = false;
		gRevalidationEnabled = false;
		return;
	}
	if (gEvictionEnabled) {
		fnUbcMsync = reinterpret_cast<t_ubc_msync>(patcher.solveSymbol(KernelPatcher::KernelID, "_ubc_msync"));
		if (fnUbcMsync == nullptr) {
			patcher.clearError();
			SYSLOG("xedrm", "failed to resolve _ubc_msync, eviction disabled");
			gEvictionEnabled = false;
		}
	}
	if (!gEvictionEnabled && !gRevalidationEnabled) {
		SYSLOG("xedrm", "page guard: eviction=0 revalidation=0");
		return;
	}

	gTrackedLock = IOLockAlloc();
	gTrackedStorage = static_cast<uint8_t *>(IOMalloc(kTrackedStorageSize));
	if (gTrackedLock == nullptr || gTrackedStorage == nullptr) {
		SYSLOG("xedrm", "failed to allocate page guard table, disabled");
		freePageGuardTracking();
		gEvictionEnabled = false;
		gRevalidationEnabled = false;
		return;
	}
	bzero(gTrackedStorage, kTrackedStorageSize);
	for (size_t i = 0; i < XePageGuard::kMaxTrackedPages; ++i) {
		gPayloads[i].original = gTrackedStorage + (2U * i) * PAGE_SIZE;
		gPayloads[i].patched = gTrackedStorage + (2U * i + 1U) * PAGE_SIZE;
	}
	gScratchPage = gTrackedStorage + 2U * XePageGuard::kMaxTrackedPages * PAGE_SIZE;

	if (gEvictionEnabled) {
		KernelPatcher::RouteRequest pageinRoute("_vnode_pagein", patchedVnodePagein, origVnodePagein);
		if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &pageinRoute, 1)) {
			patcher.clearError();
			SYSLOG("xedrm", "failed to route _vnode_pagein, eviction disabled");
			gEvictionEnabled = false;
			if (!gRevalidationEnabled)
				freePageGuardTracking();
		}
	}
	SYSLOG("xedrm", "page guard %s active: eviction=%d revalidation=%d chunk=0x%llx slots=%zu",
	       kPageGuardVersion, gEvictionEnabled ? 1 : 0, gRevalidationEnabled ? 1 : 0,
	       static_cast<unsigned long long>(XePageGuard::kChunkSize), XePageGuard::kMaxTrackedPages);
}

static void addSerializerProp(IORegistryEntry *root, const char *key, OSSerializerCallback action) {
	if (auto s = OSSerializer::forTarget(nullptr, action)) {
		root->setProperty(key, s);
		s->release();
	}
}

static void pluginStart() {
	patchWsYuvDetach = !checkKernelArgument("-wex-ws-gva");

	lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
		// Route _vnode_pagein before _cs_validate_page / _cs_validate_range.
		setupPageProtection(patcher);

		KernelPatcher::RouteRequest pageRoute("_cs_validate_page", patchedCsValidatePage, origCsValidatePage);
		bool pageOk = patcher.routeMultipleLong(KernelPatcher::KernelID, &pageRoute, 1);
		if (!pageOk) {
			SYSLOG("xedrm", "failed to route _cs_validate_page (%d)", patcher.getError());
			patcher.clearError();
		}
		KernelPatcher::RouteRequest rangeRoute("_cs_validate_range", patchedCsValidateRange, origCsValidateRange);
		bool rangeOk = patcher.routeMultipleLong(KernelPatcher::KernelID, &rangeRoute, 1);
		if (!rangeOk) {
			SYSLOG("xedrm", "failed to route _cs_validate_range (%d)", patcher.getError());
			patcher.clearError();
		}

		if (auto root = IORegistryEntry::getRegistryRoot()) {
			root->setProperty("XeDRMFixVersion", kXeDRMFixVersion);
			root->setProperty("XeDRMFixHooks", (pageOk || rangeOk) ? kOSBooleanTrue : kOSBooleanFalse);
			root->setProperty("XeDRMFixWSYUVEnabled", patchWsYuvDetach ? kOSBooleanTrue : kOSBooleanFalse);
			root->setProperty("XeDRMFixPageGuardVersion", kPageGuardVersion);
			root->setProperty("XeDRMFixPageGuardActive", (gEvictionEnabled || gRevalidationEnabled) ? kOSBooleanTrue : kOSBooleanFalse);
			root->setProperty("XeDRMFixPageGuardEviction", gEvictionEnabled ? kOSBooleanTrue : kOSBooleanFalse);
			root->setProperty("XeDRMFixPageGuardRevalidation", gRevalidationEnabled ? kOSBooleanTrue : kOSBooleanFalse);
			addSerializerProp(root, "XeDRMFixKE1Hits", serializeKe1Hits);
			addSerializerProp(root, "XeDRMFixWSYUVHits", serializeWsYuvHits);
			addSerializerProp(root, "XeDRMFixPatchedPages", serializePatchedPages);
			addSerializerProp(root, "XeDRMFixEvictions", serializeEvictions);
			addSerializerProp(root, "XeDRMFixEvictionErrors", serializeEvictionErrors);
			addSerializerProp(root, "XeDRMFixRevalidations", serializeRevalidations);
			addSerializerProp(root, "XeDRMFixRevalidationFailures", serializeRevalidationFailures);
		}
		SYSLOG("xedrm", "v%s active (page=%d range=%d wsyuv=%d pg=%d/%d)",
		       kXeDRMFixVersion, pageOk ? 1 : 0, rangeOk ? 1 : 0, patchWsYuvDetach ? 1 : 0,
		       gEvictionEnabled ? 1 : 0, gRevalidationEnabled ? 1 : 0);
	});
}

static const char *bootargOff[] { "-xedrmfixoff" };
static const char *bootargDebug[] { "-xedrmfixdbg" };
static const char *bootargBeta[] { "-xedrmfixbeta" };

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	arrsize(bootargBeta),
	KernelVersion::BigSur,
	KernelVersion::Sequoia,
	pluginStart
};
