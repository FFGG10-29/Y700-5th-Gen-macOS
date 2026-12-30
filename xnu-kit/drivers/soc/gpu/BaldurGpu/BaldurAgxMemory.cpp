#include "BaldurAgxInternal.h"

#if defined(XNU_TARGET_OS_OSX)

/* the CPU's lines of [start, start + size) cleaned and invalidated (DC CIVAC works on the physical line whatever the view) */
void
agx_push(const void * start, size_t size)
{
	for (uintptr_t a = (uintptr_t)start & ~(uintptr_t)63; a < (uintptr_t)start + size; a += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * KFP (6 Dec), batched cache maintenance: the CPU's lines of [from, from + len) of a wired descriptor cleaned (the GPU
 * reads: DC CVAC) or cleaned and invalidated (the GPU writes: DC CIVAC), so that the GPU's non-cacheable view and the
 * CPU's cached one agree. The method is caihong's (breezeczz/UniXNU-caihong 53670d2 PadA750CacheRanges.inc, MIT; written
 * here): the physical runs gathered first, at most 16 runs and 256 KiB a batch; each batch with preemption off, one
 * barrier before and one after instead of one a page; the operation chosen once; the lines reached through the
 * kernel's own alias of the pages (phystokv_range; a page outside managed RAM is left alone); the line size read from
 * CTR_EL0. sheng cleans the same ranges through publishForDevice (Adreno740 a8a41de NativeAdrenoVm.cpp:706-790).
 */
void
agx_clean_range(IOMemoryDescriptor * md, uint64_t from, uint64_t len, bool invalidate)
{
	enum { kRuns = 16, kBatch = 256u << 10 };
	uint64_t ctr = 0, off = from;
	const uint64_t end = from + len;
	uintptr_t line;

	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	line = (uintptr_t)4 << ((ctr >> 16) & 15);
	while (off < end) {
		struct {
			uintptr_t va;
			size_t n;
		} run[kRuns];
		uint32_t runs = 0;
		size_t bytes = 0;

		while (off < end && runs < kRuns && bytes < kBatch) {
			IOByteCount got = 0;
			addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
			vm_size_t n = (vm_size_t)(end - off);

			if (pa == 0 || got == 0 || !pmap_valid_address(pa)) {
				off = (off | 4095) + 1;         /* (not RAM the kernel maps: nothing of the CPU's to clean) */
				continue;
			}
			n = n > got ? got : n;
			n = n > kBatch - bytes ? kBatch - bytes : n;
			run[runs].va = (uintptr_t)phystokv_range(pa, &n);       /* (n: no further than the alias runs) */
			run[runs].n = n;
			runs++;
			bytes += n;
			off += n;
		}
		if (runs == 0) {
			continue;
		}
		_disable_preemption();
		__asm__ volatile ("dsb sy" ::: "memory");
		for (uint32_t i = 0; i < runs; i++) {
			const uintptr_t stop = run[i].va + run[i].n;

			if (invalidate) {
				for (uintptr_t a = run[i].va & ~(line - 1); a < stop; a += line) {
					__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
				}
			} else {
				for (uintptr_t a = run[i].va & ~(line - 1); a < stop; a += line) {
					__asm__ volatile ("dc cvac, %0" : : "r" (a) : "memory");
				}
			}
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		_enable_preemption();
	}
}

bool
agx_zero_and_push_phys(IOMemoryDescriptor * md, uint64_t len, bool push)
{
	enum { kBatch = 256u << 10 };
	uint64_t ctr = 0, off = 0;
	uintptr_t line;

	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	line = (uintptr_t)4 << ((ctr >> 16) & 15);
	while (off < len) {
		IOByteCount got = 0;
		addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
		vm_size_t n = (vm_size_t)(len - off);

		if (pa == 0 || got == 0 || (pa & PAGE_MASK) || (pa >> 36) != 0 || !pmap_valid_address(pa)) {
			return false;
		}
		if (n > got) {
			n = (vm_size_t)got;
		}
		if (n > kBatch) {
			n = kBatch;
		}
		uintptr_t va = (uintptr_t)phystokv_range(pa, &n);
		if (va == 0 || n == 0) {
			return false;
		}
		bzero((void *)va, n);
		__asm__ volatile ("dsb sy" ::: "memory");
		if (push) {
			const uintptr_t stop = va + n;
			for (uintptr_t a = va & ~(line - 1); a < stop; a += line) {
				__asm__ volatile ("dc civac, %0" : : "r" (a) : "memory");
			}
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		off += n;
	}
	return true;
}

uint64_t
agx_import_clean(IOMemoryDescriptor * md, uint64_t from, uint64_t bytes, bool invalidate)
{
	agx_clean_range(md, from, bytes, invalidate);
	return (bytes + 4095) / 4096;
}

bool
agx_impclean(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("iceagx_impclean", &v, sizeof(v));
	return v != 0;
}

bool
agx_impinval(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("iceagx_impinval", &v, sizeof(v));
	return v != 0;
}

uint32_t
agx_bo_attr(IOMemoryDescriptor * md, uint64_t bytes, unsigned int attr, bool check, unsigned int * found)
{
	uint32_t changed = 0;

	for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
		IOByteCount got = 0;
		addr64_t pa = md->getPhysicalSegment(off, &got, kIOMemoryMapperNone);
		ppnum_t pn;
		unsigned int had;

		if (pa == 0 || got < PAGE_SIZE) {
			continue;
		}
		pn = (ppnum_t)atop_64(pa);
		had = pmap_cache_attributes(pn) & VM_WIMG_MASK;
		if (check && had == (attr & VM_WIMG_MASK)) {
			continue;
		}
		if (found != NULL) {
			*found = had;
		}
		pmap_set_cache_attributes(pn, attr);
		changed++;
	}
	return changed;
}

bool
agx_wc_explicit(void)
{
	static int wc = -1;

	if (wc < 0) {
		uint32_t v = 1;

		(void)PE_parse_boot_argn("iceagx_wc", &v, sizeof(v));
		wc = v != 0;
		if (!wc) {
			IOLog("agx: iceagx_wc=0: owned buffers are g6b-1's (pageable write-combined, reset by XNU at the reap)\n");
		}
	}
	return wc != 0;
}

bool
agx_bo_use_kva(void)
{
	static int use_kva = -1;

	if (use_kva < 0) {
		uint32_t v = 0;

		(void)PE_parse_boot_argn("iceagx_kva", &v, sizeof(v));
		use_kva = v != 0;
		IOLog("agx: owned BO backing: %s (iceagx_kva=%u)\n",
		    use_kva ? "kernel_task KVA (legacy)" : "KVA-free pageable (inTask=NULL, explicit pmap WC + Query flag 2)",
		    (unsigned)use_kva);
	}
	return use_kva != 0;
}

bool
agx_owned_coherent(void)
{
	static int cc = -1;

	if (cc < 0) {
		uint32_t v = 2;

		(void)PE_parse_boot_argn("iceagx_cc", &v, sizeof(v));
		cc = v != 0 && agx_wc_explicit();
		IOLog("agx: Query flag 2 (owned-coherent) %s\n", cc ? (opd2515_gpu_agx_cc() & 1) ? "on: IO-coherent for real "
		    "(iceagx_cc=2, the coherence probe passed: cached CPU views, write-back pages, GPU PTEs write-back inner-shareable)" :
		    "on: cached CPU views made write-combined, GPU PTEs non-cacheable" : v != 0 ? "off (iceagx_wc=0)" : "off (iceagx_cc=0)");
	}
	return cc != 0;
}

bool
agx_getstatus(void)
{
	uint32_t v = 1;

	(void)PE_parse_boot_argn("agx-getstatus", &v, sizeof(v));
	return v != 0;
}

uint32_t
agx_cc_now(void)
{
	return agx_wc_explicit() ? opd2515_gpu_agx_cc() : 0;
}

volatile UInt32 agx_cc_counts[4];        /* CHX: owned BOs made coherent, read-only imports snooped, their pages, mixed-wimg imports */

bool
agx_nolock(void)
{
	static int on = -1;

	if (on < 0) {
		uint32_t v = 1, k3 = 0;

		if (!PE_parse_boot_argn("iceagx_nolock", &v, sizeof(v)) && PE_parse_boot_argn("icekit3", &k3, sizeof(k3)) && (k3 & 32)) {
			v = 1;          /* KIT3: icekit3 bit 5 */
		}
		on = v != 0;
		if (on) {
			IOLog("agx: iceagx_nolock=1: user clients without default locking (map / unmap never wait behind WaitFence / "
			    "Submit); BoMap walks each physical run once\n");
		}
	}
	return on != 0;
}

volatile UInt32 agx_imports[2];  /* [0] persistent, [1] plain */

IOMemoryDescriptor *
agx_import_range(mach_vm_address_t start, mach_vm_size_t bytes, IODirection direction, task_t task)
{
	IOMemoryDescriptor * md = IOMemoryDescriptor::withAddressRange(start, bytes, direction | kIOMemoryPersistent, task);

	if (md != NULL) {
		OSIncrementAtomic((volatile SInt32 *)&agx_imports[0]);
		return md;
	}
	md = IOMemoryDescriptor::withAddressRange(start, bytes, direction, task);
	if (md != NULL && OSIncrementAtomic((volatile SInt32 *)&agx_imports[1]) < 4) {
		IOLog("agx: an import of %llu bytes without a memory entry of its own (kIOMemoryPersistent refused)\n", bytes);
	}
	return md;
}

OSDefineMetaClassAndStructors(AGXBoView, IOGeneralMemoryDescriptor);

AGXBoView *
AGXBoView::make(IOMemoryDescriptor * backing, uint64_t bytes, bool cached)
{
	uint32_t count = 0, cap = (uint32_t)(bytes / PAGE_SIZE) + 1;
	IOAddressRange * ranges = IONewData(IOAddressRange, cap);
	AGXBoView * view = NULL;

	if (ranges == NULL) {
		return NULL;
	}
	for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
		IOByteCount got = 0;
		addr64_t pa = backing->getPhysicalSegment(off, &got, kIOMemoryMapperNone);

		if (pa == 0 || (pa & PAGE_MASK) || got < PAGE_SIZE) {
			count = 0;
			break;
		}
		if (count != 0 && ranges[count - 1].address + ranges[count - 1].length == pa) {
			ranges[count - 1].length += PAGE_SIZE;
		} else if (count < cap) {
			ranges[count].address = pa;
			ranges[count].length = PAGE_SIZE;
			count++;
		}
	}
	view = count != 0 ? new AGXBoView : NULL;
	/* (the cache mode of a physical descriptor is its pager's, kIOMemoryBufferCacheMask: IOMemoryDescriptor.cpp:796-807) */
	if (view != NULL && !view->initWithOptions(ranges, count, 0, NULL, (IOOptionBits)kIODirectionInOut |
	    (IOOptionBits)kIOMemoryTypePhysical64 | ((IOOptionBits)(cached ? kIOCopybackCache : kIOWriteCombineCache) <<
	    kIOMemoryBufferCacheShift), NULL)) {
		view->release();
		view = NULL;
	}
	if (view != NULL) {
		view->cached_ = cached;
	}
	IODeleteData(ranges, IOAddressRange, cap);
	return view;
}

IOMemoryMap *
AGXBoView::makeMapping(IOMemoryDescriptor * owner, task_t intoTask, IOVirtualAddress atAddress, IOOptionBits options,
    IOByteCount offset, IOByteCount length)
{
	static volatile UInt32 told;
	IOOptionBits mode = options & kIOMapCacheMask;
	IOMemoryMap * made;

	if (cached_) {
		/* CHX (G2): an IO-coherent BO's pages are write-back: every mapping copyback, so no view aliases them otherwise */
		options = (options & ~kIOMapCacheMask) | kIOMapCopybackCache;
		if ((options & kIOMap64Bit) && atAddress != 0) {
			IOMemoryMap * mapping = (IOMemoryMap *)atAddress;

			mapping->fOptions = (mapping->fOptions & ~kIOMapCacheMask) | kIOMapCopybackCache;
		}
		return IOGeneralMemoryDescriptor::makeMapping(owner, intoTask, atAddress, options, offset, length);
	}
	if (mode != kIOMapDefaultCache && mode != kIOMapWriteCombineCache) {
		/* Allow kernel read-only copyback mappings (NativeGopDisplay copy=3 runs explicit DC CIVAC before reading). */
		if (intoTask == kernel_task && (options & kIOMapReadOnly) && mode == kIOMapCopybackCache) {
			return IOGeneralMemoryDescriptor::makeMapping(owner, intoTask, atAddress, options, offset, length);
		}
		/* (createMappingInTask hands the new IOMemoryMap in atAddress, kIOMap64Bit: IOMemoryDescriptor.cpp:6128-6138) */
		options = (options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
		if ((options & kIOMap64Bit) && atAddress != 0) {
			IOMemoryMap * mapping = (IOMemoryMap *)atAddress;

			mapping->fOptions = (mapping->fOptions & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
		}
	}
	made = IOGeneralMemoryDescriptor::makeMapping(owner, intoTask, atAddress, options, offset, length);
	/* BUILD-684: the first view asked another mode (Turnip's cached one with Query flag 2): what the mapping became, once */
	if (mode != kIOMapDefaultCache && mode != kIOMapWriteCombineCache && OSCompareAndSwap(0, 1, &told)) {
		IOLog("agx: a CPU view asked cache mode %#x: mapped %#x (write-combined %#x)\n", (unsigned)mode,
		    made != NULL ? (unsigned)(made->getMapOptions() & kIOMapCacheMask) : ~0u, (unsigned)kIOMapWriteCombineCache);
	}
	return made;
}

#endif /* XNU_TARGET_OS_OSX */
