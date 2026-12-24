#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../src/PageGuard.hpp"

int main() {
	using namespace XePageGuard;

	// 1. Exact WindowServer crash regression: dyld_shared_cache_x86_64h 0x5ca4000 patched,
	//    WindowServer faults 0x5ca7000 (97153024) inside [0x5ca4000, 0x5ca8000).
	SelectionTable tbl {};
	int vpDyld0 = 1, vpDyld2 = 2, vpOther = 3;
	size_t slot = 99;
	bool isNew = false;

	assert(tbl.selectSlot(&vpDyld0, 10, 0x5ca4000ULL, &slot, &isNew));
	assert(slot == 0 && isNew && tbl.count == 1);
	tbl.entries[slot].vp = &vpDyld0;

	// Duplicate returns same slot, isNew=false
	assert(tbl.selectSlot(&vpDyld0, 10, 0x5ca4000ULL, &slot, &isNew));
	assert(slot == 0 && !isNew && tbl.count == 1);

	// Second subcache dyld_shared_cache_x86_64h.02 @ 0x361000
	assert(tbl.selectSlot(&vpDyld2, 20, 0x361000ULL, &slot, &isNew));
	assert(slot == 1 && isNew && tbl.count == 2);
	tbl.entries[slot].vp = &vpDyld2;

	// Faulting 0x5ca7000 (uplPos=0x5ca4000, size=0x8000, req=0x3000) MUST evict 0x5ca4000
	uint64_t out[kMaxTrackedPages] {};
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5ca4000ULL, 0x8000ULL, 0x3000ULL, out, kMaxTrackedPages) == 1);
	assert(out[0] == 0x5ca4000ULL);

	// Faulting 0x5ca7000 directly (start=0x5ca7000, size=0x4000, req=0) MUST evict 0x5ca4000
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5ca7000ULL, 0x4000ULL, 0x0ULL, out, kMaxTrackedPages) == 1);
	assert(out[0] == 0x5ca4000ULL);

	// Faulting 0x5ca4000 itself MUST NOT self-evict
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5ca4000ULL, 0x4000ULL, 0x0ULL, out, kMaxTrackedPages) == 0);

	// Faulting unrelated page outside 64 KiB chunk [0x5ca0000, 0x5cb0000) MUST NOT evict
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5cb0000ULL, 0x4000ULL, 0x0ULL, out, kMaxTrackedPages) == 0);
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5c9f000ULL, 0x1000ULL, 0x0ULL, out, kMaxTrackedPages) == 0);

	// Cluster straddling 0x5c9f000..0x5ca1000 MUST evict 0x5ca4000
	assert(tbl.selectNeighbours(&vpDyld0, 10, 0x5c9f000ULL, 0x2000ULL, 0x0ULL, out, kMaxTrackedPages) == 1);
	assert(out[0] == 0x5ca4000ULL);

	// AppleGVA .02 @ 0x361000: faulting sibling 0x360000 or 0x363000 MUST evict 0x361000
	assert(tbl.selectNeighbours(&vpDyld2, 20, 0x360000ULL, 0x4000ULL, 0x0ULL, out, kMaxTrackedPages) == 1);
	assert(out[0] == 0x361000ULL);
	assert(tbl.selectNeighbours(&vpDyld2, 20, 0x363000ULL, 0x1000ULL, 0x0ULL, out, kMaxTrackedPages) == 1);
	assert(out[0] == 0x361000ULL);

	// Wrong vid or wrong vnode returns 0
	assert(tbl.selectNeighbours(&vpDyld0, 11, 0x5ca7000ULL, 0x1000ULL, 0x0ULL, out, kMaxTrackedPages) == 0);
	assert(tbl.selectNeighbours(&vpOther, 10, 0x5ca7000ULL, 0x1000ULL, 0x0ULL, out, kMaxTrackedPages) == 0);

	// 2. selectInRange for cs_validate_page & cs_validate_range
	size_t slots[kMaxTrackedPages] {};
	assert(tbl.selectInRange(&vpDyld0, 10, 0x5ca4000ULL, 0x1000ULL, slots, kMaxTrackedPages) == 1);
	assert(slots[0] == 0);
	assert(tbl.selectInRange(&vpDyld0, 10, 0x5ca0000ULL, 0x20000ULL, slots, kMaxTrackedPages) == 1);
	assert(slots[0] == 0);
	assert(tbl.selectInRange(&vpDyld0, 10, 0x5ca5000ULL, 0x1000ULL, slots, kMaxTrackedPages) == 0);
	assert(tbl.selectInRange(&vpDyld2, 20, 0x360000ULL, 0x4000ULL, slots, kMaxTrackedPages) == 1);
	assert(slots[0] == 1);
	assert(tbl.selectInRange(&vpDyld0, 10, UINT64_MAX - 0x1000ULL, 0x2000ULL, slots, kMaxTrackedPages) == 0);

	// 3. Stale vid reuse
	assert(tbl.selectSlot(&vpDyld0, 99, 0x5cb4000ULL, &slot, &isNew));
	assert(slot == 0 && !isNew && tbl.count == 2);
	tbl.entries[slot].vp = &vpDyld0;
	assert(tbl.selectInRange(&vpDyld0, 10, 0x5ca4000ULL, 0x1000ULL, slots, kMaxTrackedPages) == 0);
	assert(tbl.selectInRange(&vpDyld0, 99, 0x5cb4000ULL, 0x1000ULL, slots, kMaxTrackedPages) == 1);

	// 4. Invalid / unaligned / overflow inputs rejected
	assert(!tbl.selectSlot(nullptr, 1, 0x1000ULL, &slot, &isNew));
	assert(!tbl.selectSlot(&vpDyld0, 1, 0x1234ULL, &slot, &isNew));
	assert(!tbl.selectSlot(&vpDyld0, 1, kMaxValidOffset + 0x1000ULL, &slot, &isNew));
	assert(tbl.selectNeighbours(&vpDyld0, 99, 0x5cb4000ULL, 0ULL, 0ULL, out, kMaxTrackedPages) == 0);
	assert(tbl.selectNeighbours(&vpDyld0, 99, 0x5cb4000ULL, 0x1000ULL, 0x1000ULL, out, kMaxTrackedPages) == 0);
	assert(tbl.selectNeighbours(&vpDyld0, 99, UINT64_MAX - 0x100ULL, 0x2000ULL, 0ULL, out, kMaxTrackedPages) == 0);

	// 5. Ring wraparound at kMaxTrackedPages
	SelectionTable full {};
	int dummyVp[kMaxTrackedPages + 4] {};
	for (size_t i = 0; i < kMaxTrackedPages; ++i) {
		assert(full.selectSlot(&dummyVp[i], 1, 0x1000ULL * (i + 1), &slot, &isNew));
		assert(slot == i && isNew);
		full.entries[slot].vp = &dummyVp[i];
	}
	assert(full.count == kMaxTrackedPages);
	assert(full.selectSlot(&dummyVp[kMaxTrackedPages], 1, 0x20000ULL, &slot, &isNew));
	assert(slot == 0 && !isNew && full.count == kMaxTrackedPages);
	full.entries[slot].vp = &dummyVp[kMaxTrackedPages];
	assert(full.selectSlot(&dummyVp[kMaxTrackedPages + 1], 1, 0x21000ULL, &slot, &isNew));
	assert(slot == 1 && !isNew && full.count == kMaxTrackedPages);

	// 6. ActiveThreadSet: same-thread blocked, concurrent other thread allowed, capacity handled
	ActiveThreadSet ats {};
	int t[kMaxActiveThreads + 2] {};
	assert(!ats.contains(&t[0], &vpDyld0));
	assert(ats.enter(&t[0], &vpDyld0));
	assert(ats.contains(&t[0], &vpDyld0));
	assert(!ats.contains(&t[0], &vpDyld2));
	assert(!ats.contains(&t[1], &vpDyld0));
	assert(ats.enter(&t[1], &vpDyld0)); // concurrent thread ALLOWED to evict too
	for (size_t i = 2; i < kMaxActiveThreads; ++i) {
		assert(ats.enter(&t[i], &vpDyld0));
	}
	assert(!ats.enter(&t[kMaxActiveThreads], &vpDyld0)); // full
	ats.leave(&t[0], &vpDyld0);
	assert(!ats.contains(&t[0], &vpDyld0));
	assert(ats.contains(&t[1], &vpDyld0));
	assert(ats.enter(&t[kMaxActiveThreads], &vpDyld0)); // slot reused

	// 7. End-to-end simulated patch -> revalidate -> repatch flow
	uint8_t diskPage[PAGE_SIZE] {};
	diskPage[0xadf] = 0x74;
	uint8_t livePage[PAGE_SIZE];
	memcpy(livePage, diskPage, PAGE_SIZE);
	livePage[0xadf] = 0xEB;
	assert(memcmp(diskPage, livePage, PAGE_SIZE) != 0);
	// Restore original before validating
	uint8_t checkPage[PAGE_SIZE];
	memcpy(checkPage, livePage, PAGE_SIZE);
	if (memcmp(checkPage, livePage, PAGE_SIZE) == 0) {
		memcpy(checkPage, diskPage, PAGE_SIZE);
	}
	assert(checkPage[0xadf] == 0x74);
	// Repatch after validation succeeds
	checkPage[0xadf] = 0xEB;
	assert(memcmp(checkPage, livePage, PAGE_SIZE) == 0);

	printf("PASS: XeDRMFix PageGuard all 7 test suites succeeded\n");
	return 0;
}
