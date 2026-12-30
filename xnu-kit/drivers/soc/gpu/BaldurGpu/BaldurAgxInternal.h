#pragma once
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-function"

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <libkern/OSKextLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include "BaldurGpuDiag.h"
#include "BaldurGlSurface.h"
#include "BaldurRecoveryGuard.h"
#include <Sm8750PowerContract.h>
#include <os/cpp_util.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>

#if defined(XNU_TARGET_OS_OSX)

extern "C" {
unsigned int pmap_cache_attributes(ppnum_t pn);
void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
uint32_t opd2515_gpu_agx_cc(void);
unsigned int ml_phys_read_word(vm_offset_t paddr);
void ml_phys_write_word(vm_offset_t paddr, unsigned int data);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
vm_map_address_t phystokv_range(uint64_t pa, vm_size_t * max_len);
boolean_t pmap_valid_address(uint64_t addr);
void _disable_preemption(void);
void _enable_preemption(void);
}

struct AGXGpu {
	const char * name;
	bool (*up)(void);
	int (*space_create)(uint32_t * space);
	void (*space_destroy)(uint32_t space);
	int (*map)(uint32_t space, uint64_t va, const uint64_t * pa, uint32_t pages, bool read_only);
	int (*unmap)(uint32_t space, uint64_t va, uint64_t size);
	int (*submit)(uint32_t space, const uint64_t * ib, const uint32_t * dwords, uint32_t n, uint32_t * fence);
	bool (*done)(uint32_t fence);
	int (*wait)(uint32_t fence, uint32_t ms);
	uint64_t (*ticks)(void);
	void (*facts)(uint32_t * chip, uint64_t * gmem_base, uint64_t * trap, uint64_t * va_start, uint64_t * va_size);
};

/* ---- Software stand-in GPU (BaldurAgxSoftGpu.cpp) ---- */
extern bool agx_soft_on;
extern uint32_t agx_soft_fence;
extern uint32_t agx_soft_writes;
extern const AGXGpu agx_softgpu;

/* ---- Cache maintenance, BO helpers, AGXBoView (BaldurAgxMemory.cpp) ---- */
struct AGXInv {
	uint32_t slot;
	uint64_t handle;
};

struct AGXBo {
	uint64_t handle;                /* 0: a free slot; never reused within a connection (Turnip keys BOs by it) */
	uint64_t bytes;
	uint64_t iova;                  /* 0: not in the GPU's space */
	uint64_t from;                  /* an import's first byte in `memory` */
	IOMemoryDescriptor * memory;    /* prepared (wired) */
	IOMemoryDescriptor * view;      /* the CPU view (made at the first BoCpuMap) */
	uint32_t leases;                /* BoCpuMap's not given back */
	uint32_t fence;                 /* the last submission that named it */
	bool imported, read_only;
	bool cc;                        /* CHX (G2): an owned BO made IO-coherent (agx_cc_now bit 0 at its BoAlloc) */
	bool snooped;                   /* KFP: an import whose GPU PTEs are write-back (BoMap's `cached`): never cleaned */
	bool kinv;                      /* KFP: the range below was invalidated at its tag, not only cleaned */
	uint8_t clean;                  /* KFIX: a mapped import's lines before each submission: 0 none, 1 clean, 2 clean+invalidate */
	bool ilisted;                   /* KINV: in the connection's list of imports invalidated after the GPU's completion */
	/* KFP: the manifest tag its lines were last cleaned at (0: none) and the 4 KiB pages [klo, khi) that covered */
	uint32_t klo, khi;
	uint64_t ktag;
	/* render1, iceagx_wcscan=2: the pages are known write-combined (no view event since a quiet walk); clean walks since */
	bool wc_clean;
	uint8_t wc_quiet;
	uint32_t meta_bytes;
	char meta[64];
	uint64_t wc_event;              /* iceagx_wcscan=2: absolute time of the last view event (map, mapping, last unmap) */
};

static inline void
agx_bo_view_event(AGXBo * bo)
{
	bo->wc_clean = false;
	bo->wc_quiet = 0;
	bo->wc_event = mach_absolute_time();
}

class AGXBoView : public IOGeneralMemoryDescriptor
{
	OSDeclareDefaultStructors(AGXBoView);
public:
	static AGXBoView * make(IOMemoryDescriptor * backing, uint64_t bytes, bool cached = false);
	virtual IOMemoryMap * makeMapping(IOMemoryDescriptor * owner, task_t intoTask, IOVirtualAddress atAddress,
	    IOOptionBits options, IOByteCount offset, IOByteCount length) APPLE_KEXT_OVERRIDE;
	bool cached_;                   /* CHX (G2): the view of an IO-coherent BO: every mapping copyback (AGXBo::cc) */
};

extern volatile UInt32 agx_cc_counts[4];
extern volatile UInt32 agx_imports[2];

void agx_push(const void * start, size_t size);
void agx_clean_range(IOMemoryDescriptor * md, uint64_t from, uint64_t len, bool invalidate);
bool agx_zero_and_push_phys(IOMemoryDescriptor * md, uint64_t len, bool push = true);
uint64_t agx_import_clean(IOMemoryDescriptor * md, uint64_t from, uint64_t bytes, bool invalidate);
bool agx_impclean(void);
bool agx_impinval(void);
uint32_t agx_bo_attr(IOMemoryDescriptor * md, uint64_t bytes, unsigned int attr, bool check, unsigned int * found = NULL);
bool agx_wc_explicit(void);
bool agx_bo_use_kva(void);
bool agx_owned_coherent(void);
bool agx_getstatus(void);
uint32_t agx_cc_now(void);
bool agx_nolock(void);
IOMemoryDescriptor * agx_import_range(mach_vm_address_t start, mach_vm_size_t bytes, IODirection direction, task_t task);

/* ---- OpenGL window-surface presentation (BaldurAgxGlSurface.cpp) ---- */
namespace agx_gl_kpi {
OSObject * agxIoSurfCreate(OSObject * root, task_t task, OSDictionary * dict)
	__asm("__ZN13IOSurfaceRoot13createSurfaceEP4taskP12OSDictionary");
IOReturn agxIoSurfCopyPortName(OSObject * root, task_t task, OSObject * surf, uint32_t * portOut)
	__asm("__ZN13IOSurfaceRoot28copyPortNameForSurfaceInTaskEP4taskP9IOSurfacePj");
void agxIoSurfReleaseAsync(OSObject * root, OSObject * surf)
	__asm("__ZN13IOSurfaceRoot21release_surface_asyncEP9IOSurface");
void agxIoSurfClientRetain(OSObject * surf)
	__asm("__ZN9IOSurface12clientRetainEv");
uint32_t agxIoSurfGetUnlockSeed(const OSObject * surf)
	__asm("__ZNK9IOSurface13getUnlockSeedEv");
IOReturn agxIoSurfDeviceLock(OSObject * surf, uint32_t options)
	__asm("__ZN9IOSurface17deviceLockSurfaceEj");
IOReturn agxIoSurfDeviceUnlock(OSObject * surf, uint32_t options)
	__asm("__ZN9IOSurface19deviceUnlockSurfaceEj");
OSObject * agxSharedEventRefGetEvent(const OSObject * ref)
	__asm("__ZNK29IOSurfaceSharedEventReference14getSharedEventEv");
void agxSharedEventSignalCompleted(OSObject * ev, uint64_t value)
	__asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");
IOReturn agxCopyObjectForPortName(task_t task, uint32_t portName, OSObject ** outObj)
	__asm("__ZN12IOUserClient27copyObjectForPortNameInTaskEP4taskjPP8OSObject");
} // namespace agx_gl_kpi
using namespace agx_gl_kpi;

struct BaldurGlSurfaceEntry {
	bool used;
	uint32_t sid;
	uint32_t mode;
	uint32_t bpp;
	uint32_t fourcc;
	uint32_t boundsW;
	uint32_t boundsH;
	uint32_t clipW;
	uint32_t clipH;
	uint32_t scaleOptions;
	uint32_t scaledW;
	uint32_t scaledH;
	uint32_t bufW;
	uint32_t bufH;
	uint32_t bufBpp;
	uint32_t bufFourcc;
	uint64_t gen;
	OSObject * surfs[2];    /* slot 0 = FRONT (GL idx 1 / 0x7fffffff), slot 1 = BACK (GL idx 0) */
	uint32_t initialSeed[2];
	uint32_t touchedMask;   /* bit 0 = slot 0 touched, bit 1 = slot 1 touched */
	uint32_t ucRefs;        /* active type=0x20 userclient refs */
	uint32_t brokerRefs;    /* active type=0 BaldurMetalGL drawable refs */
	bool clientAttached;
};

extern volatile SInt32 agx_gl_surf_active;
extern uint64_t agx_gl_surf_gen_seq;
extern BaldurGlSurfaceEntry agx_gl_surfs[baldur_gl_surface::kGlSurfaceTableSlots];

void agx_set_u32(OSDictionary * table, const char * key, uint32_t value);
IOLock * agx_gl_surf_lock_get(void);
IOService * agx_iosurface_root(void);
OSObject * agx_gl_create_iosurface(IOService * root, task_t task, const baldur_gl_surface::SurfaceBufferLayout & lay);
int agx_gl_find_slot_locked(uint32_t sid);
int agx_gl_find_or_alloc_slot_locked(uint32_t sid);
void agx_gl_release_entry_buffers_locked(BaldurGlSurfaceEntry * e, OSObject * oldOut[2]);
void agx_gl_release_iosurfaces_unlocked(IOService * root, OSObject * oldSurfs[2]);
void agx_gl_effective_dims_locked(const BaldurGlSurfaceEntry * e, uint32_t * outW, uint32_t * outH);
IOReturn agx_gl_ensure_buffers_locked(BaldurGlSurfaceEntry * e, task_t task, OSObject * oldOut[2]);
void agx_gl_maybe_free_slot_locked(BaldurGlSurfaceEntry * e, OSObject * oldOut[2]);

#endif /* XNU_TARGET_OS_OSX */
