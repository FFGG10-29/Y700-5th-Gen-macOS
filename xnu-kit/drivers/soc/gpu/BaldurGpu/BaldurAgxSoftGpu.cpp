#include "BaldurAgxInternal.h"

#if defined(XNU_TARGET_OS_OSX)

/*
 * The software stand-in (iceagx_selftest=3 only, the self-test's kernel connections only, one thread): a space is a list of
 * 4 KB pages; a submission runs its IBs' CP_MEM_WRITE packets (PM4 type 7, opcode 0x3d: address, values) on the CPU through
 * the physical pages, each write pushed out of the cache; every fence is done when it is returned. Nothing reaches hardware.
 */
struct AGXSoftPage {
	uint64_t va, pa;
};
static struct {
	bool used;
	AGXSoftPage * pages;
	uint32_t n, cap;
} agx_soft[8];
bool agx_soft_on;
uint32_t agx_soft_fence = 16;
uint32_t agx_soft_writes;

static bool
agx_soft_up(void)
{
	return agx_soft_on;
}

static int
agx_soft_create(uint32_t * space)
{
	for (uint32_t i = 0; i < 8; i++) {
		if (!agx_soft[i].used) {
			agx_soft[i].used = true;
			agx_soft[i].n = 0;
			*space = i;
			return 0;
		}
	}
	return -1;
}

static void
agx_soft_destroy(uint32_t space)
{
	if (space < 8 && agx_soft[space].used) {
		if (agx_soft[space].pages != NULL) {
			IODeleteData(agx_soft[space].pages, AGXSoftPage, agx_soft[space].cap);
		}
		bzero(&agx_soft[space], sizeof(agx_soft[space]));
	}
}

static int
agx_soft_map(uint32_t space, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only)
{
	(void)read_only;
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t i = 0; i < pages; i++) {
		if (agx_soft[space].n == agx_soft[space].cap) {
			uint32_t cap = agx_soft[space].cap ? 2 * agx_soft[space].cap : 64;
			AGXSoftPage * made = IONewData(AGXSoftPage, cap);

			if (made == NULL) {
				return -1;
			}
			if (agx_soft[space].pages != NULL) {
				memcpy(made, agx_soft[space].pages, agx_soft[space].n * sizeof(AGXSoftPage));
				IODeleteData(agx_soft[space].pages, AGXSoftPage, agx_soft[space].cap);
			}
			agx_soft[space].pages = made;
			agx_soft[space].cap = cap;
		}
		agx_soft[space].pages[agx_soft[space].n++] = { va + 4096ull * i, pa[i] };
	}
	return 0;
}

static int
agx_soft_unmap(uint32_t space, uint64_t va, uint64_t size)
{
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t i = 0; i < agx_soft[space].n;) {
		if (agx_soft[space].pages[i].va >= va && agx_soft[space].pages[i].va < va + size) {
			agx_soft[space].pages[i] = agx_soft[space].pages[--agx_soft[space].n];
		} else {
			i++;
		}
	}
	return 0;
}

static uint64_t
agx_soft_pa(uint32_t space, uint64_t va)
{
	for (uint32_t i = 0; i < agx_soft[space].n; i++) {
		if (agx_soft[space].pages[i].va == (va & ~0xfffull)) {
			return agx_soft[space].pages[i].pa | (va & 0xffc);
		}
	}
	return 0;
}

static int
agx_soft_submit(uint32_t space, const uint64_t * ib, const uint32_t * dwords, uint32_t n, uint32_t * fence)
{
	if (space >= 8 || !agx_soft[space].used) {
		return -1;
	}
	for (uint32_t b = 0; b < n; b++) {
		uint32_t w[64];
		uint32_t count = dwords[b] < 64 ? dwords[b] : 64;

		for (uint32_t i = 0; i < count; i++) {
			uint64_t pa = agx_soft_pa(space, ib[b] + 4ull * i);

			if (pa == 0) {
				return -1;              /* (a fault: the IB is not in the space) */
			}
			flush_dcache64(pa, 4, TRUE);    /* (the CPU wrote it through a write-combined view) */
			w[i] = ml_phys_read_word((vm_offset_t)pa);
		}
		for (uint32_t i = 0; i < count;) {
			uint32_t h = w[i], words = (h >> 28) == 7 ? (h & 0x3fff) : (h >> 28) == 4 ? (h & 0x7f) : 0;

			if ((h >> 28) == 7 && ((h >> 16) & 0x7f) == 0x3d && words >= 3 && i + words < count) {
				uint64_t at = w[i + 1] | (uint64_t)w[i + 2] << 32;

				for (uint32_t k = 3; k <= words; k++) {
					uint64_t pa = agx_soft_pa(space, at + 4ull * (k - 3));

					if (pa == 0) {
						return -1;
					}
					ml_phys_write_word((vm_offset_t)pa, w[i + k]);
					flush_dcache64(pa, 4, TRUE);
					agx_soft_writes++;
				}
			}
			i += 1 + words;
		}
	}
	*fence = ++agx_soft_fence;
	return 0;
}

static bool
agx_soft_done(uint32_t fence)
{
	return (int32_t)(agx_soft_fence - fence) >= 0;
}

static int
agx_soft_wait(uint32_t fence, uint32_t ms)
{
	(void)ms;
	return agx_soft_done(fence) ? 0 : -1;
}

static uint64_t
agx_soft_ticks(void)
{
	return mach_absolute_time();
}

static void
agx_soft_facts(uint32_t * chip, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size)
{
	*chip = 0x44050a31;             /* (the A840's, as the stand-in answers; Fedora's msm chip id) */
	*gmem_base = 0x4000000;
	*trap = 0x1fffffffff000ull;
	*va_start = 0x100000000ull;
	*va_size = 0x100000000ull;
}

const AGXGpu agx_softgpu = {
	"software stand-in", agx_soft_up, agx_soft_create, agx_soft_destroy, agx_soft_map, agx_soft_unmap, agx_soft_submit,
	agx_soft_done, agx_soft_wait, agx_soft_ticks, agx_soft_facts
};

#endif /* XNU_TARGET_OS_OSX */
