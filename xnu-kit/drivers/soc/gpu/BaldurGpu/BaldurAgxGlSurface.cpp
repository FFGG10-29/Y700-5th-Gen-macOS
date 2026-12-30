#include "BaldurAgxInternal.h"

#if defined(XNU_TARGET_OS_OSX)

/* ---- OpenGL window-surface presentation (IOGPUSurfaceMTL type=0x20 + BaldurMetalGL broker type=0) -------------------- */

static IOService * agx_gl_surf_root;
static IOLock * agx_gl_surf_lock;
uint64_t agx_gl_surf_gen_seq;

BaldurGlSurfaceEntry agx_gl_surfs[baldur_gl_surface::kGlSurfaceTableSlots];

IOLock *
agx_gl_surf_lock_get(void)
{
	if (agx_gl_surf_lock == NULL) {
		IOLock * lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&agx_gl_surf_lock)) {
			IOLockFree(lock);
		}
	}
	return agx_gl_surf_lock;
}

IOService *
agx_iosurface_root(void)
{
	IOService * root = __atomic_load_n(&agx_gl_surf_root, __ATOMIC_ACQUIRE);
	if (root != NULL) {
		return root;
	}
	OSDictionary * matching = IOService::nameMatching("IOSurfaceRoot");
	IOService * found = matching != NULL ? IOService::copyMatchingService(matching) : NULL;
	OSSafeReleaseNULL(matching);
	if (found == NULL) {
		return NULL;
	}
	if (!found->metaCast("IOSurfaceRoot")) {
		found->release();
		return NULL;
	}
	IOService * expected = NULL;
	if (!__atomic_compare_exchange_n(&agx_gl_surf_root, &expected, found, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
		found->release();
		return expected;
	}
	return found;
}

OSObject *
agx_gl_create_iosurface(IOService * root, task_t task, const baldur_gl_surface::SurfaceBufferLayout & lay)
{
	OSDictionary * dict = OSDictionary::withCapacity(8);
	if (dict == NULL) {
		return NULL;
	}
	agx_set_u32(dict, "IOSurfaceWidth", lay.width);
	agx_set_u32(dict, "IOSurfaceHeight", lay.height);
	agx_set_u32(dict, "IOSurfaceBytesPerElement", lay.bpp);
	agx_set_u32(dict, "IOSurfaceBytesPerRow", lay.bytesPerRow);
	agx_set_u32(dict, "IOSurfaceAllocSize", static_cast<uint32_t>(lay.allocSize));
	agx_set_u32(dict, "IOSurfacePixelFormat", lay.fourcc);
	agx_set_u32(dict, "IOSurfaceCacheMode", kIOMapWriteCombineCache);

	OSObject * surf = agxIoSurfCreate(root, task != NULL ? task : kernel_task, dict);
	if (surf == NULL) {
		dict->removeObject("IOSurfaceCacheMode");
		surf = agxIoSurfCreate(root, task != NULL ? task : kernel_task, dict);
	}
	dict->release();
	if (surf != NULL) {
		agxIoSurfClientRetain(surf);
	}
	return surf;
}

int
agx_gl_find_slot_locked(uint32_t sid)
{
	if (sid == 0u) {
		return -1;
	}
	for (uint32_t i = 0; i < baldur_gl_surface::kGlSurfaceTableSlots; i++) {
		if (agx_gl_surfs[i].used && agx_gl_surfs[i].sid == sid) {
			return static_cast<int>(i);
		}
	}
	return -1;
}

int
agx_gl_find_or_alloc_slot_locked(uint32_t sid)
{
	const int existing = agx_gl_find_slot_locked(sid);
	if (existing >= 0 || sid == 0u) {
		return existing;
	}
	for (uint32_t i = 0; i < baldur_gl_surface::kGlSurfaceTableSlots; i++) {
		if (!agx_gl_surfs[i].used) {
			bzero(&agx_gl_surfs[i], sizeof(agx_gl_surfs[i]));
			agx_gl_surfs[i].used = true;
			agx_gl_surfs[i].sid = sid;
			agx_gl_surfs[i].mode = baldur_gl_surface::kGlSurfaceModeWindowedBit | 0x04u;
			agx_gl_surfs[i].bpp = 4u;
			agx_gl_surfs[i].fourcc = 0x42475241u; /* 'BGRA' */
			OSIncrementAtomic(&agx_gl_surf_active);
			return static_cast<int>(i);
		}
	}
	return -1;
}

void
agx_gl_release_entry_buffers_locked(BaldurGlSurfaceEntry * e, OSObject * oldOut[2])
{
	oldOut[0] = e->surfs[0];
	oldOut[1] = e->surfs[1];
	e->surfs[0] = NULL;
	e->surfs[1] = NULL;
	e->initialSeed[0] = 0u;
	e->initialSeed[1] = 0u;
	e->bufW = 0u;
	e->bufH = 0u;
	e->bufBpp = 0u;
	e->bufFourcc = 0u;
	e->touchedMask = 0u;
}

void
agx_gl_release_iosurfaces_unlocked(IOService * root, OSObject * oldSurfs[2])
{
	if (root == NULL) {
		return;
	}
	for (int i = 0; i < 2; i++) {
		if (oldSurfs[i] != NULL) {
			agxIoSurfReleaseAsync(root, oldSurfs[i]);
			oldSurfs[i] = NULL;
		}
	}
}

void
agx_gl_effective_dims_locked(const BaldurGlSurfaceEntry * e, uint32_t * outW, uint32_t * outH)
{
	uint32_t w = e->clipW ? e->clipW : e->boundsW;
	uint32_t h = e->clipH ? e->clipH : e->boundsH;
	if ((e->scaleOptions & baldur_gl_surface::kGlScaleFixedSourceBit) != 0u && e->scaledW != 0u && e->scaledH != 0u) {
		w = e->scaledW;
		h = e->scaledH;
	}
	*outW = w;
	*outH = h;
}

/* Allocate or resize the two backing IOSurfaces (slot 0 FRONT, slot 1 BACK) for entry e when dimensions or format change. */
IOReturn
agx_gl_ensure_buffers_locked(BaldurGlSurfaceEntry * e, task_t task, OSObject * oldOut[2])
{
	oldOut[0] = oldOut[1] = NULL;
	uint32_t effW = 0u, effH = 0u;
	agx_gl_effective_dims_locked(e, &effW, &effH);
	if (effW == 0u || effH == 0u) {
		return kIOReturnSuccess;
	}
	const uint32_t bpp = e->bpp ? e->bpp : 4u;
	const uint32_t fourcc = e->fourcc ? e->fourcc : 0x42475241u;
	if (e->surfs[0] != NULL && e->surfs[1] != NULL &&
	    e->bufW == effW && e->bufH == effH && e->bufBpp == bpp && e->bufFourcc == fourcc) {
		return kIOReturnSuccess;
	}
	baldur_gl_surface::SurfaceBufferLayout lay{};
	if (!baldur_gl_surface::computeBufferLayout(effW, effH, bpp, fourcc, &lay)) {
		return kIOReturnBadArgument;
	}
	IOService * root = agx_iosurface_root();
	if (root == NULL) {
		return kIOReturnNotReady;
	}
	OSObject * s0 = agx_gl_create_iosurface(root, task, lay);
	OSObject * s1 = s0 != NULL ? agx_gl_create_iosurface(root, task, lay) : NULL;
	if (s0 == NULL || s1 == NULL) {
		if (s0 != NULL) {
			agxIoSurfReleaseAsync(root, s0);
		}
		if (s1 != NULL) {
			agxIoSurfReleaseAsync(root, s1);
		}
		return kIOReturnNoMemory;
	}
	agx_gl_release_entry_buffers_locked(e, oldOut);
	e->surfs[0] = s0;
	e->surfs[1] = s1;
	e->initialSeed[0] = agxIoSurfGetUnlockSeed(s0);
	e->initialSeed[1] = agxIoSurfGetUnlockSeed(s1);
	e->bufW = lay.width;
	e->bufH = lay.height;
	e->bufBpp = lay.bpp;
	e->bufFourcc = lay.fourcc;
	e->touchedMask = 0u;
	e->gen = ++agx_gl_surf_gen_seq;
	return kIOReturnSuccess;
}

void
agx_gl_maybe_free_slot_locked(BaldurGlSurfaceEntry * e, OSObject * oldOut[2])
{
	oldOut[0] = oldOut[1] = NULL;
	if (e->used && e->ucRefs == 0u && e->brokerRefs == 0u) {
		agx_gl_release_entry_buffers_locked(e, oldOut);
		bzero(e, sizeof(*e));
		OSDecrementAtomic(&agx_gl_surf_active);
	}
}

#endif /* XNU_TARGET_OS_OSX */
