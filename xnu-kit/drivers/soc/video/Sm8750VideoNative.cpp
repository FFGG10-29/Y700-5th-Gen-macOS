// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native decode/encode C ABI session lifecycle and zero-copy buffer management for Sm8750Video.
#include "Sm8750VideoInternal.h"

using namespace sm8750video;
using namespace sm8750video_internal;

namespace sm8750video_internal {

struct ZeroCopyPin {
  IOMemoryDescriptor *md = nullptr;
};

void freeZeroCopyPin(void *h)
{
  auto *pin = static_cast<ZeroCopyPin *>(h);
  if (!pin) return;
  if (pin->md) {
    pin->md->complete();
    pin->md->release();
  }
  delete pin;
}

}  // namespace sm8750video_internal

extern "C" bool sm8750_video_native_ready(void)
{
  return gArgs.level == 6 && gNativeLock && gBringup.dmaHeld;
}

extern "C" int sm8750_video_native_open(uint32_t *sessionId)
{
  if (!sm8750_video_native_ready()) return -45;
  IOLockLock(gNativeLock);
  const int rc = gNativeState.acquire(sessionId);
  const unsigned phase = unsigned(gNativeState.phase);
  const bool resident = !rc && gBringup.firstHfi;
  IOLockUnlock(gNativeLock);
  const uint64_t openUs = rc == 0 ? nowUs() : 0;
  note("V5 native reserve result %d session %08x firmware-open %u", rc, rc ? 0 : *sessionId, unsigned(resident));
  if (!rc) note("V9g native open session %08x uptime-us %llu", *sessionId, (unsigned long long)openUs);
  if (rc) note("V9c cycle refused reason reserve-%d phase %u no-bootstrap 1", rc, phase);
  return rc;
}

extern "C" int sm8750_video_native_prepare(uint32_t sid, const codec::Config *format)
{
  // All work here depends on the validated format, not an access unit. VT's
  // synchronous StartSession must finish it before item/window eligibility.
  if (!sm8750_video_native_ready() || !format || !codec::nativeAdmitted(*format)) return -22;
  IOLockLock(gNativeLock);
  const bool ours = gNativeState.owns(sid);
  IOLockUnlock(gNativeLock);
  if (!ours || gNativeOwner || gNativeEncOwner) return -22;
  if (!gCoreLock) return -45;
  IOLockLock(gCoreLock);
  if (gSystemSleeping) {
    IOLockUnlock(gCoreLock);
    note("V11 sleep deferred session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeOwner;
  if (!owner) { IOLockUnlock(gCoreLock); return kErrNoMemory; }
  const uint64_t prepareUs = nowUs();
  gNativeOwner = owner; owner->config = *format;
  note("V9c cycle begin reason session-format session %08x previous %08x previous-close %d previous-teardown %d",
       sid, gPreviousNative.sid, gPreviousNative.closeRc, gPreviousNative.teardownRc);
  owner->tx.timeoutObserver = nativeTimeoutSnapshot; owner->tx.observerContext = owner;
  owner->tx.history = &owner->history; owner->tx.streaming = true;
  owner->tx.sessionId = sid; owner->tx.checkGolden = false;
  owner->tx.initialRawCount = 0;
  owner->tx.accessUnit = nullptr; owner->tx.accessUnitBytes = 0;
  int rc = 0;
  const uint32_t align = format->codecAlign();
  const uint32_t codedWidth = caps::codedAlignUp(format->s.codedWidth, align);
  const uint32_t codedHeight = caps::codedAlignUp(format->s.codedHeight, align);
  owner->core.codec = format->codec();
  owner->core.avcWidth = codedWidth;
  owner->core.avcHeight = codedHeight;
  owner->core.bitdepth = format->depth;
  owner->core.minDpb = format->dpbFrames();
  auto &core = owner->core;
  const bool resident = core.firstHfi;
  if (resident) {
    rc = core.prepareResidentSession();
    if (!rc) irisIrqEnable();
    // Layout > arena or OOM returns kErrNoMemory before mapArena() touches SMMU or HFI.
    owner->residentCleanReject = (rc == kErrNoMemory && !core.watchdogSeen && !core.rep.fsr && !core.quarantineReason);
  } else {
    Options options; options.soc = gArgs.soc; options.level = 6; options.mmcxFloor = gArgs.mmcxFloor;
    rc = core.run(options);
    if (!rc) irisIrqEnable();
  }
  if (!rc) {
    owner->targetOpp = selectOppIndex(codedWidth, codedHeight);
    (void)core.setOpp(owner->targetOpp);
  }
  IOLockUnlock(gCoreLock);
  owner->prepared = rc == 0;
  nativeStartTrace(core, sid, resident, rc);
  if (!rc) {
    note("V11 session arena leased session %08x codec %08x backing %u layout %u dpb %u raw %u resident %u",
         sid, format->format(), core.dma.arenaBytes, core.layout.arenaBytes(),
         core.layout.dpbCount, core.layout.rawCount, unsigned(resident));
    owner->tx.expectedPoc = format->s.pocType;
    owner->tx.expectedProfile = format->hfiProfile();
    owner->tx.expectedLevel = format->hfiLevel();
    owner->tx.expectedDepth = format->depth;
    owner->tx.expectedTier = format->hfiTier();
    owner->tx.psc.poc = owner->tx.expectedPoc;
    owner->tx.psc.profile = owner->tx.expectedProfile;
    owner->tx.psc.level = owner->tx.expectedLevel;
    owner->tx.psc.depth = (format->depth << 16) | format->depth;
    owner->tx.psc.tier = format->hfiTier();
    const auto *ccaps = caps::findById(format->codec());
    owner->tx.psc.n = ccaps ? ccaps->defaultMinOutput : 4u;
    owner->tx.activeWidth = format->s.width;
    owner->tx.activeHeight = format->s.height;
    owner->tx.psc.resolution = (codedWidth << 16) | codedHeight;
    owner->tx.psc.crop[0] = (format->s.left << 16) | format->s.top;
    owner->tx.psc.crop[1] = ((format->s.right + codedWidth - format->s.codedWidth) << 16) |
                            (format->s.bottom + codedHeight - format->s.codedHeight);
    owner->tx.psc.color = format->s.color;
    owner->tx.initialPsc = owner->tx.psc;
    owner->attempted = true;
    rc = owner->tx.prepareInput();
  }
  if (rc) { owner->error = rc; nativeSnapshot(*owner, false); }
  exportBringupDiag("dec", sid, rc, core, resident, owner->prepared, owner->attempted);
  note("V9j eager-session input-ready session %08x status %d elapsed-us %llu before-dsta-reply 1 ETB %u",
       sid, rc, (unsigned long long)(nowUs() - prepareUs), owner->tx.r.etb);
  return rc;
}

extern "C" int sm8750_video_native_submit(uint32_t sid, const uint8_t *bytes, uint32_t size, uint64_t token,
                                          const codec::Config *format)
{
  codec::Picture pic;
  if (!sm8750_video_native_ready() || !format || !codec::nativeAdmitted(*format) ||
      !codec::normalized(bytes, size, *format, &pic)) return -22;
  const bool expectNoShow = (format->isAv1() || format->isVp9()) && !pic.showFrame;
  IOLockLock(gNativeLock);
  const bool ours = gNativeState.owns(sid);
  IOLockUnlock(gNativeLock);
  NativeOwner *owner = gNativeOwner;
  if (!ours || !owner || !owner->prepared || owner->error || !owner->config.same(*format) ||
      size > owner->core.layout.inputBytes()) return -22;
  int rc = 0;
  if (!owner->tx.r.etb) {
    if (!owner->tx.nativeInput(sid, bytes, size, token, expectNoShow)) return -22;
    const uint64_t inputUs = nowUs();
    rc = owner->tx.transaction();
    note("V11 native first-input session %08x status %d elapsed-us %llu output-ready %u",
         sid, rc, (unsigned long long)(nowUs() - inputUs), unsigned(owner->tx.rawStarted));
    gVideoStats.lastSid = sid;
    gVideoStats.lastRc = rc;
    gVideoStats.lastCodec = unsigned(owner->core.codec);
    gVideoStats.lastW = owner->core.layout.geo.width;
    gVideoStats.lastH = owner->core.layout.geo.height;
    gVideoStats.lastN = owner->tx.psc.n;
    gVideoStats.lastErrType = owner->tx.r.errorType;
    exportVideoStats();
    if (!rc) { IOLockLock(gNativeLock); gNativeState.start(sid); IOLockUnlock(gNativeLock); }
    if (rc) { owner->error = rc; nativeSnapshot(*owner, false); }
  } else {
    rc = owner->tx.streamSubmit(bytes, size, token, expectNoShow);
  }
  return rc;
}

extern "C" int sm8750_video_native_poll(uint32_t sid, native::Frame *frame)
{
  if (!frame || !gNativeOwner || !gNativeState.owns(sid)) return -22;
  NativeOwner &o = *gNativeOwner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) o.core.watchdogSeen |= wd;
  if (__atomic_load_n(&gIrisIrq.stormed, __ATOMIC_ACQUIRE) &&
      !__atomic_exchange_n(&gIrisIrq.stormLogged, 1u, __ATOMIC_ACQ_REL)) {
    note("irq: SPI %u stuck (status %08x, count %llu spurious %llu): line disabled until the next session or power-up",
         kIrisSpi, gIrisIrq.stormStatus, (unsigned long long)__atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&gIrisIrq.spurious, __ATOMIC_RELAXED));
  }
  // Caller may already hold one output loan during a guest request. Pumping
  // continues without replacing it; other RAW completions remain in the ledger.
  const int rc = o.tx.pump(); if (rc) return rc;
  if (o.tx.rawStarted && gCoreLock) {
    const unsigned wantOpp = selectOppIndex(o.core.layout.geo.width, o.core.layout.geo.height);
    if (wantOpp && wantOpp != o.targetOpp) {
      IOLockLock(gCoreLock);
      o.targetOpp = wantOpp;
      if (!gSystemSleeping && !o.core.residentCollapsed) (void)o.core.setOpp(wantOpp);
      IOLockUnlock(gCoreLock);
    }
  }
  if (o.core.mem.uc) {
    const uint32_t h = hfi::qhdr(hfi::kMsgq);
    if (o.core.mem.ld(h + hfi::kQRead) != o.core.mem.ld(h + hfi::kQWrite)) irisWake();
  }
  if (frame->hasFrame()) return 1;
  session::SelfTest<Bringup<KernelHw>>::OutputFrame f;
  if (!o.tx.popOutput(f)) return 1;
  if (f.index == ~0u) {
    // EBD+HFI_PROP_NO_OUTPUT without an output RAW loan: record has no image buffer.
    frame->memory = nullptr; frame->cpu = nullptr; frame->length = 0; frame->iova = 0;
    frame->token = f.token; frame->index = ~0u; frame->noOutput = true; frame->zeroCopySlot = -1;
    frame->layout = native::Layout{};
    frame->layout.codec = o.config.format();
    frame->layout.bitdepth = o.config.depth;
    frame->layout.format = o.config.pixelFormat();
    return 0;
  }
  auto *b = o.core.layout.find(session::Raw, f.index);
  if (!b || b->queued || b->pendingRelease || b->readonly || o.loanActive[f.index]) return kErrHfi;
  IOMemoryDescriptor *loan = nullptr;
  if (f.zeroCopySlot < 0) {
    loan = IOSubMemoryDescriptor::withSubRange(o.core.hw.arenaMem, b->off, b->size, kIODirectionInOut);
    if (!loan) return kErrNoMemory;
  }
  o.loans[f.index] = loan;
  o.loanActive[f.index] = true;
  frame->memory = loan; frame->cpu = loan ? (o.core.dma.arena + b->off) : nullptr; frame->length = b->size;
  frame->iova = b->iova(); frame->token = f.token; frame->index = f.index; frame->zeroCopySlot = f.zeroCopySlot;
  const auto &l = o.core.layout; const auto &psc = o.tx.psc;
  const uint32_t width = l.geo.width;
  const uint32_t height = l.geo.height;
  const uint32_t stride = l.geo.stride;
  const uint32_t scanlines = l.geo.scanlines;
  const uint32_t pixelBytes = o.config.depth == 10 ? 2 : 1;
  frame->layout.width = o.config.s.width; frame->layout.height = o.config.s.height;
  frame->layout.codedWidth = width; frame->layout.codedHeight = height;
  frame->layout.cropLeft = psc.crop[0] >> 16; frame->layout.cropTop = psc.crop[0] & 65535;
  frame->layout.stride = stride; frame->layout.scanlines = scanlines;
  frame->layout.yOffset = frame->layout.cropTop * stride + frame->layout.cropLeft * pixelBytes;
  frame->layout.uvOffset = l.uvOffset() + (frame->layout.cropTop / 2) * stride + frame->layout.cropLeft * pixelBytes;
  frame->layout.bytes = l.rawBytes(); frame->layout.codec = o.config.format(); frame->layout.bitdepth = o.config.depth; frame->layout.format = o.config.pixelFormat();
  frame->layout.rawCount = o.tx.rawQueueCount();
  frame->noOutput = !f.bytes;
  return 0;
}

extern "C" bool sm8750_video_native_layout(uint32_t sid, native::Layout *out)
{
  if (!out || !gNativeOwner || !gNativeState.owns(sid) || !gNativeOwner->tx.rawStarted) return false;
  NativeOwner &o = *gNativeOwner;
  const auto &l = o.core.layout;
  const auto &psc = o.tx.psc;
  const uint32_t pixelBytes = o.config.depth == 10 ? 2 : 1;
  out->width = o.config.s.width;
  out->height = o.config.s.height;
  out->codedWidth = l.geo.width;
  out->codedHeight = l.geo.height;
  out->cropLeft = psc.crop[0] >> 16;
  out->cropTop = psc.crop[0] & 65535;
  out->stride = l.geo.stride;
  out->scanlines = l.geo.scanlines;
  out->yOffset = out->cropTop * out->stride + out->cropLeft * pixelBytes;
  out->uvOffset = l.uvOffset() + (out->cropTop / 2) * out->stride + out->cropLeft * pixelBytes;
  out->bytes = l.rawBytes();
  out->codec = o.config.format();
  out->bitdepth = o.config.depth;
  out->format = o.config.pixelFormat();
  out->rawCount = o.tx.rawQueueCount();
  return true;
}

extern "C" bool sm8750_video_native_zerocopy_init(uint32_t sid)
{
  if (!gCoreLock) return false;
  IOLockLock(gCoreLock);
  bool ok = false;
  if (gNativeOwner && gNativeState.owns(sid) && gNativeOwner->tx.rawStarted &&
      !gSystemSleeping && !gNativeOwner->core.residentCollapsed) {
    const uint32_t rawBytes = gNativeOwner->core.layout.rawBytes();
    const auto &w = gNativeOwner->core.extSlots.window;
    ok = (w.count && w.stride == ((uint64_t(rawBytes) + 4095ull) & ~4095ull)) ||
         gNativeOwner->core.configureExternalBuffers(rawBytes);
  }
  IOLockUnlock(gCoreLock);
  return ok;
}

extern "C" int sm8750_video_native_zerocopy_bind(uint32_t sid, IOMemoryDescriptor *md, uint64_t offset,
                                                 uint32_t bytes, uint32_t *outIova, int *outSlot)
{
  if (!gCoreLock || !gNativeOwner || !gNativeState.owns(sid) || !md || !bytes || (bytes & 4095u) ||
      (offset & 4095u) || !outIova || !outSlot)
    return -22;
  NativeOwner &o = *gNativeOwner;
  IOLockLock(gCoreLock);
  if (gSystemSleeping || o.core.residentCollapsed) {
    IOLockUnlock(gCoreLock);
    return kErrNoMemory;
  }
  const uint32_t rawBytes = o.core.layout.rawBytes();
  if (!o.core.extSlots.window.count && rawBytes) (void)o.core.configureExternalBuffers(rawBytes);
  const int hitRc = o.core.tryExternalBufferHit(md, offset, bytes, outIova, outSlot);
  IOLockUnlock(gCoreLock);
  if (hitRc == kOk) return 0;
  if (hitRc != kErrNoMemory) return hitRc;
  if (offset > md->getLength() || bytes > md->getLength() - offset) return -22;
  if (md->prepare() != kIOReturnSuccess) return kErrNoMemory;
  const unsigned pageCount = bytes / 4096u;
  uint64_t *pages = static_cast<uint64_t *>(IOMalloc(uint64_t(pageCount) * sizeof(uint64_t)));
  if (!pages) {
    md->complete();
    return kErrNoMemory;
  }
  bool ok = true;
  for (unsigned i = 0; ok && i < pageCount;) {
    IOByteCount seg = 0;
    const uint64_t pa = md->getPhysicalSegment(offset + 4096ull * i, &seg, kIOMemoryMapperNone);
    if (seg < 4096 || (pa & 4095)) { ok = false; break; }
    unsigned run = uint32_t(seg / 4096);
    if (run > pageCount - i) run = pageCount - i;
    for (unsigned k = 0; k < run; ++k) {
      const uint64_t p = pa + 4096ull * k;
      if (!managedPage(p)) { ok = false; break; }
      pages[i + k] = p;
    }
    i += run;
  }
  ZeroCopyPin *pin = ok ? new ZeroCopyPin{} : nullptr;
  if (!ok || !pin) {
    IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
    if (pin) delete pin;
    md->complete();
    return ok ? kErrNoMemory : -22;
  }
  md->retain();
  pin->md = md;
  bool handleOwned = false;
  // Unbind order in core: unmap -> barrier -> per-bank tlbSync -> freeZeroCopyPin (complete+release).
  IOLockLock(gCoreLock);
  int rc = kErrNoMemory;
  if (!gSystemSleeping && !o.core.residentCollapsed) {
    if (!o.core.extSlots.window.count && rawBytes) (void)o.core.configureExternalBuffers(rawBytes);
    rc = o.core.importExternalBuffer(md, offset, bytes, pages, pageCount, pin,
                                     outIova, outSlot, freeZeroCopyPin, &handleOwned);
  }
  IOLockUnlock(gCoreLock);
  IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
  if (rc && !handleOwned) {
    md->complete();
    pin->md->release();
    delete pin;
  }
  return rc;
}

extern "C" void sm8750_video_native_zerocopy_release_inflight(uint32_t sid, int slot)
{
  if (!gCoreLock) return;
  IOLockLock(gCoreLock);
  if (gNativeOwner && gNativeState.owns(sid) && slot >= 0)
    (void)gNativeOwner->core.releaseExternalBufferInFlight(slot);
  IOLockUnlock(gCoreLock);
}

extern "C" int sm8750_video_native_raw_free_index(uint32_t sid)
{
  if (!gNativeOwner || !gNativeState.owns(sid)) return -22;
  return gNativeOwner->tx.findFreeRaw();
}

extern "C" int sm8750_video_native_raw_requeue(uint32_t sid, uint32_t index, uint32_t extIova, int extSlot)
{
  if (!gNativeOwner || !gNativeState.owns(sid) || index >= stream::Raws) return -22;
  return gNativeOwner->tx.requeueRaw(index, extIova, extSlot);
}

extern "C" int sm8750_video_native_frame_release_ext(uint32_t sid, native::Frame *frame,
                                                     uint32_t nextExtIova, int nextSlot, bool requeue)
{
  if (!frame || !gNativeOwner || !gNativeState.owns(sid)) return -22;
  NativeOwner &o = *gNativeOwner;
  if (frame->index == ~0u && !frame->memory && frame->noOutput) {
    const uint64_t tok = frame->token; *frame = native::Frame{};
    return o.tx.ledger.retire(tok) ? 0 : -22;
  }
  if (!frame->hasFrame() || frame->index >= stream::Raws) return -22;
  if (!o.loanActive[frame->index] || o.loans[frame->index] != frame->memory) return -22;
  const auto index = frame->index; const auto token = frame->token; const int oldSlot = frame->zeroCopySlot;
  if (o.loans[index]) { o.loans[index]->release(); o.loans[index] = nullptr; }
  o.loanActive[index] = false; *frame = native::Frame{};
  if (oldSlot >= 0 && (!requeue || oldSlot != nextSlot)) (void)o.core.releaseExternalBufferInFlight(oldSlot);
  return o.tx.releaseOutput(index, token, nextExtIova, nextSlot, requeue);
}

extern "C" int sm8750_video_native_frame_release(uint32_t sid, native::Frame *frame)
{
  return sm8750_video_native_frame_release_ext(sid, frame, 0, -1, true);
}

extern "C" void sm8750_video_native_cancel(uint32_t sid)
{
  if (gNativeOwner && gNativeState.owns(sid)) gNativeOwner->tx.cleanup = true;
}

extern "C" int sm8750_video_native_drain(uint32_t sid)
{
  if (!gNativeState.owns(sid)) return -22;
  return gNativeOwner ? gNativeOwner->tx.beginDrain() : 0;
}

extern "C" int sm8750_video_native_drain_status(uint32_t sid, uint64_t *noOutputToken)
{
  if (!gNativeState.owns(sid)) return -22;
  if (!gNativeOwner) return 1;
  auto &tx = gNativeOwner->tx;
  const int status = tx.drainStatus();
  if (status != 2) return status;
  // All FBDs preceding LAST must be copied/released first; no-output does not
  // consume a CVPixelBuffer. Never infer it merely from EBD.
  if (tx.outputCount || !tx.ledger.loansEmpty()) return 0;
  for (auto &f : tx.ledger.frames) if (f.phase == stream::Phase::Submitted) {
    if (!noOutputToken) return -22;
    *noOutputToken = f.token;
    return tx.retireNoOutput(f.token) ? kErrHfi : 2;
  }
  return 0;
}

extern "C" int sm8750_video_native_close(uint32_t sid)
{
  if (!gNativeLock) return -45;
  IOLockLock(gNativeLock);
  bool loans = false;
  if (gNativeOwner) for (unsigned i = 0; i < stream::Raws; ++i) loans |= (gNativeOwner->loans[i] != nullptr || gNativeOwner->loanActive[i]);
  const int start = gNativeState.closing(sid, loans);
  IOLockUnlock(gNativeLock);
  if (start) return start; // never free while worker or descriptor consumer owns it
  NativeOwner *owner = gNativeOwner;
  int rc = 0;
  bool held = false;
  if (gCoreLock) IOLockLock(gCoreLock);
  if (owner) {
    const int coreRc = owner->core.rep.error ? owner->core.rep.error :
                       owner->core.watchdogSeen ? kErrWatchdog :
                       owner->core.rep.fsr ? kErrFault :
                       owner->core.quarantineReason;
    const int sessionRc = owner->error ? owner->error : owner->tx.r.error;
    bool recovered = false;
    if (!coreRc && owner->residentCleanReject && !owner->prepared && !owner->attempted) {
      rc = 0;
      recovered = true;
      note("V9c cycle end reason resident-layout-rejected session %08x error %d close 0", sid, sessionRc);
    } else if (!coreRc && !sessionRc && owner->attempted) {
      owner->tx.ledger.cancel();
      rc = owner->tx.shutdown(true);
      note("V6 ownership session %08x input-reuse %u raw-reuse %u high-water %u cancelled %u loans %u zc-hits %llu zc-misses %llu zc-evictions %llu", sid,
           owner->tx.ledger.inputReuse, owner->tx.ledger.rawReuse, owner->tx.ledger.highWater, owner->tx.ledger.cancelled, unsigned(loans),
           (unsigned long long)owner->core.extSlots.hits, (unsigned long long)owner->core.extSlots.misses, (unsigned long long)owner->core.extSlots.evictions);
    } else if (!coreRc && sessionRc && owner->prepared && owner->attempted && owner->tx.sessionRecoverable()) {
      // Session-scoped failure on a healthy resident core (e.g. rejected PSC or
      // firmware HFI_ERROR_*): run bounded STOP/CLOSE to fence arena DMA so only
      // this session fails while keeping the VPU resident (Linux iris_common.c).
      owner->tx.ledger.cancel();
      const int closeRc = owner->tx.shutdown(true, true);
      note("V6 ownership session %08x input-reuse %u raw-reuse %u high-water %u cancelled %u loans %u zc-hits %llu zc-misses %llu zc-evictions %llu", sid,
           owner->tx.ledger.inputReuse, owner->tx.ledger.rawReuse, owner->tx.ledger.highWater, owner->tx.ledger.cancelled, unsigned(loans),
           (unsigned long long)owner->core.extSlots.hits, (unsigned long long)owner->core.extSlots.misses, (unsigned long long)owner->core.extSlots.evictions);
      if (!closeRc && (!owner->tx.openSent || owner->tx.r.closed) && !owner->tx.coreFatal &&
          !owner->core.watchdogSeen && !owner->core.rep.fsr) {
        rc = 0;
        recovered = true;
        note("V9c cycle end reason session-error-recovered session %08x error %d close 0", sid, sessionRc);
      } else {
        rc = closeRc ? closeRc : sessionRc;
      }
    } else {
      rc = coreRc ? coreRc : sessionRc;
    }
    if (rc) {
      nativeSnapshot(*owner, false);
      // A failed cold bring-up may already have entered quarantine.
      if (!owner->core.quarantineReason) owner->core.quarantineReason = rc;
      irisIrqDisable(owner->core);
      if (!owner->core.teardownRc) (void)owner->core.teardown();
    }
    if (owner->prepared && !recovered)
      note("V9c cycle end reason %s session %08x status %d", rc ? "native-failure" : "healthy-session-close", sid, rc);
    held = owner->core.dmaHeld;
    // Only after firmware STOP/CLOSE or core power-off/teardown: unmap -> bank tlbSync -> complete/release.
    const bool fwQuiesced = !owner->core.pst.on || !owner->core.fst.loaded ||
                            !owner->tx.rawStarted || owner->tx.r.stopRaw || owner->tx.r.closed;
    if (!owner->core.quarantineReason || !owner->core.pst.on) {
      const int zcRc = owner->core.unbindAllExternalBuffers(freeZeroCopyPin, fwQuiesced);
      if (zcRc && !rc) {
        rc = zcRc;
        nativeSnapshot(*owner, false);
        if (!owner->core.quarantineReason) owner->core.quarantineReason = rc;
        irisIrqDisable(owner->core);
        if (!owner->core.teardownRc) (void)owner->core.teardown();
        held = owner->core.dmaHeld;
      }
    } else {
      owner->core.extSlots.leaked += owner->core.extSlots.activeCount();
    }
    gPreviousNative = owner->tx.observation(); gPreviousNative.closeRc = rc;
    gPreviousNative.teardownRc = owner->core.teardownRc; gPreviousNative.dmaHeld = held;
    if (rc) ++gVideoStats.decErr; else if (owner->attempted) ++gVideoStats.decOk;
    gVideoStats.decFrames += owner->tx.r.decoded;
    gVideoStats.zcHits += owner->core.extSlots.hits;
    gVideoStats.lastSid = sid;
    gVideoStats.lastRc = rc;
    gVideoStats.lastCodec = unsigned(owner->core.codec);
    gVideoStats.lastW = owner->core.layout.geo.width;
    gVideoStats.lastH = owner->core.layout.geo.height;
    gVideoStats.lastN = owner->tx.psc.n;
    gVideoStats.lastDec = owner->tx.r.decoded;
    gVideoStats.lastErrType = owner->tx.r.errorType;
    note("V6 native close session %08x result %d ETB %u EBD %u PSC %u decoded %u drain-ack %u LAST %u STOP %u/%u CLOSE %u "
         "teardown %d dma-held %u watchdog %u fault-bits %08x zc-restored %llu zc-leaked %llu zc-tlb-fail %llu",
         sid, rc, owner->tx.r.etb, owner->tx.r.ebd, owner->tx.r.psc,
         owner->tx.r.decoded, unsigned(owner->tx.r.drainAck), unsigned(owner->tx.r.last), unsigned(owner->tx.r.stopRaw),
         unsigned(owner->tx.r.stopInput), unsigned(owner->tx.r.closed), owner->core.teardownRc, unsigned(held),
         unsigned(owner->core.watchdogSeen != 0), owner->core.rep.fsr,
         (unsigned long long)owner->core.extSlots.restored, (unsigned long long)owner->core.extSlots.leaked,
         (unsigned long long)owner->core.extSlots.tlbFailures);
    if (!rc) {
      rc = owner->core.releaseResidentSession();
      if (rc) {
        nativeSnapshot(*owner, false);
        irisIrqDisable(owner->core);
        if (!owner->core.teardownRc) (void)owner->core.teardown();
        held = owner->core.dmaHeld;
      }
    }
    if (!rc) {
      delete owner;
      gNativeOwner = nullptr;
    } else note("V9c cycle quarantined session %08x status %d dma-held %u no-reopen 1", sid, rc, unsigned(held));
  } else note("V5 native close session %08x result 0 no-input 1 firmware-open %u DMA 0", sid, unsigned(gBringup.firstHfi));
  if (gCoreLock) IOLockUnlock(gCoreLock);
  IOLockLock(gNativeLock);
  // Boot backing stays wired in both cases. Only quarantine poisons the lease.
  gNativeState.closed(rc && held, rc);
  IOLockUnlock(gNativeLock);
  exportVideoStats();
  return rc;
}

extern "C" uint32_t sm8750_video_native_event_seq(void)
{
  return __atomic_load_n(&gIrisIrq.eventGen, __ATOMIC_SEQ_CST);
}

extern "C" void sm8750_video_native_wake(void)
{
  irisWake();
}

extern "C" int sm8750_video_native_wait(uint32_t seen, uint64_t deadlineUs)
{
  IrisIrq &q = gIrisIrq;
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) return 0;
  if (deadlineUs != UINT64_MAX) {
    const uint64_t nowAbs = mach_absolute_time();
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const uint64_t now = nowNs / 1000;
    if (now >= deadlineUs) return 3;
    const uint64_t deltaUs = deadlineUs - now;
    const uint64_t clampedUs = deltaUs > (UINT64_MAX / 1000ull) ? (UINT64_MAX / 1000ull) : deltaUs;
    uint64_t deltaAbs = 0, oneUsAbs = 0;
    nanoseconds_to_absolutetime(clampedUs * 1000ull, &deltaAbs);
    nanoseconds_to_absolutetime(1000ull, &oneUsAbs);
    assert_wait_deadline((event_t)(uintptr_t)&q.eventGen, THREAD_UNINT, nowAbs + deltaAbs + oneUsAbs + 1);
  } else {
    // 60 s bounded wakeup (iris_core.h): avoid untimed sleep if an IRQ is lost.
    assert_wait_timeout((event_t)(uintptr_t)&q.eventGen, THREAD_UNINT, 60000u, kMillisecondScale);
  }
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) {
    clear_wait(current_thread(), THREAD_AWAKENED);
    return 0;
  }
  const wait_result_t r = thread_block(THREAD_CONTINUE_NULL);
  return (r == THREAD_AWAKENED || __atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) ? 1 : 2;
}

extern "C" uint64_t sm8750_video_native_deadline_us(uint32_t sid)
{
  if (!gNativeOwner || !gNativeState.owns(sid)) return UINT64_MAX;
  return gNativeOwner->tx.deadline;
}

extern "C" uint64_t sm8750_video_native_irq_count(void)
{
  return __atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED);
}

extern "C" int sm8750_video_native_enc_prepare(uint32_t sid, const session::EncParams *params)
{
  if (!sm8750_video_native_ready() || !params) return -22;
  session::EncGeometry geom;
  if (!geom.configure(params->width, params->height, params->stage1,
                      params->rateControl == 2 || params->rateControl == 3, params->hevc, params->bitDepth,
                      gArgs.soc == SocProfile::Sm8850))
    return -22;
  IOLockLock(gNativeLock);
  const bool ours = gNativeState.owns(sid);
  IOLockUnlock(gNativeLock);
  if (!ours || gNativeOwner || gNativeEncOwner) return -22;
  if (!gCoreLock) return -45;
  IOLockLock(gCoreLock);
  if (gSystemSleeping) {
    IOLockUnlock(gCoreLock);
    note("V11 sleep deferred enc session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeEncOwner;
  if (!owner) { IOLockUnlock(gCoreLock); return kErrNoMemory; }
  gNativeEncOwner = owner;
  auto &core = owner->core;
  int rc = 0;
  const bool resident = core.firstHfi;
  if (!session::populateEncLayout(core.layout, geom)) {
    rc = kErrNoMemory;
    owner->residentCleanReject = (!core.watchdogSeen && !core.rep.fsr && !core.quarantineReason);
  } else {
    core.customLayout = true;
    if (resident) {
      rc = core.prepareResidentSession();
      if (!rc) irisIrqEnable();
      // Layout > arena or OOM returns kErrNoMemory before mapArena() touches SMMU or HFI.
      owner->residentCleanReject = (rc == kErrNoMemory && !core.watchdogSeen && !core.rep.fsr && !core.quarantineReason);
    } else {
      core.codec = caps::CodecId::Avc;
      core.avcWidth = 0;
      core.avcHeight = 0;
      core.bitdepth = 8;
      core.minDpb = 0;
      Options options;
      options.soc = gArgs.soc;
      options.level = 6;
      options.mmcxFloor = gArgs.mmcxFloor;
      rc = core.run(options);
      if (!rc) irisIrqEnable();
    }
    core.customLayout = false;
  }
  if (!rc) {
    owner->targetOpp = selectOppIndex(params->width, params->height);
    (void)core.setOpp(owner->targetOpp);
  }
  IOLockUnlock(gCoreLock);
  owner->prepared = (rc == 0);
  nativeStartTrace(core, sid, resident, rc);
  if (!rc) {
    owner->attempted = true;
    rc = owner->tx.start(sid, *params);
    if (!rc) {
      IOLockLock(gNativeLock);
      gNativeState.start(sid);
      IOLockUnlock(gNativeLock);
      note("V11 native enc ready session %08x %ux%u layout %u backing %u resident %u",
           sid, params->width, params->height, core.layout.bytes, core.dma.arenaBytes, unsigned(resident));
    }
  }
  if (rc) owner->error = rc;
  exportBringupDiag("enc", sid, rc, core, resident, owner->prepared, owner->attempted);
  return rc;
}

extern "C" int sm8750_video_native_enc_acquire_input(uint32_t sid, uint32_t *index, uint8_t **cpu, uint32_t *capacity)
{
  if (!index || !cpu || !capacity || !gNativeEncOwner || !gNativeState.owns(sid)) return -22;
  return gNativeEncOwner->tx.acquireInput(*index, *cpu, *capacity);
}

extern "C" void sm8750_video_native_enc_abort_input(uint32_t sid, uint32_t index)
{
  if (gNativeEncOwner && gNativeState.owns(sid)) gNativeEncOwner->tx.abortInput(index);
}

extern "C" int sm8750_video_native_enc_submit_input(uint32_t sid, uint32_t index, uint64_t token, bool forceKeyFrame,
                                                    uint32_t dynamicBitrate, int32_t dynamicGop, uint32_t dynamicColorInfo)
{
  if (!gNativeEncOwner || !gNativeState.owns(sid)) return -22;
  return gNativeEncOwner->tx.submitInput(index, token, forceKeyFrame, dynamicBitrate, dynamicGop, dynamicColorInfo);
}

extern "C" int sm8750_video_native_enc_poll(uint32_t sid, native::EncOutput *out)
{
  if (!gNativeEncOwner || !gNativeState.owns(sid)) return -22;
  auto &o = *gNativeEncOwner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) o.core.watchdogSeen |= wd;
  const int rc = o.tx.pump();
  if (rc) return rc;
  if (!out) return 1;
  session::EncOutput f;
  if (!o.tx.popOutput(f)) return 1;
  const auto *b = o.core.layout.find(session::Bitstream, f.index);
  if (!b || f.offset > b->capacity || f.bytes > b->capacity - f.offset) return kErrHfi;
  out->cpu = o.core.dma.arena + b->off + f.offset;
  out->bytes = f.bytes;
  out->index = f.index;
  out->flags = f.flags;
  out->token = f.token;
  return 0;
}

extern "C" int sm8750_video_native_enc_release_output(uint32_t sid, uint32_t index)
{
  if (!gNativeEncOwner || !gNativeState.owns(sid)) return -22;
  return gNativeEncOwner->tx.releaseOutput(index);
}

extern "C" void sm8750_video_native_enc_cancel(uint32_t sid)
{
  if (gNativeEncOwner && gNativeState.owns(sid)) gNativeEncOwner->tx.cleanup = true;
}

extern "C" int sm8750_video_native_enc_close(uint32_t sid)
{
  if (!gNativeLock) return -45;
  IOLockLock(gNativeLock);
  const int start = gNativeState.closing(sid, false);
  IOLockUnlock(gNativeLock);
  if (start) return start;
  NativeEncOwner *owner = gNativeEncOwner;
  int rc = 0;
  bool held = false;
  if (gCoreLock) IOLockLock(gCoreLock);
  if (owner) {
    const int coreRc = owner->core.rep.error ? owner->core.rep.error :
                       owner->core.watchdogSeen ? kErrWatchdog :
                       owner->core.rep.fsr ? kErrFault :
                       owner->core.quarantineReason;
    const int sessionRc = owner->error ? owner->error : owner->tx.stats.error;
    bool recovered = false;
    if (!coreRc && owner->residentCleanReject && !owner->prepared && !owner->attempted) {
      rc = 0;
      recovered = true;
      note("V11 enc cycle end reason resident-layout-rejected session %08x error %d close 0", sid, sessionRc);
    } else {
      rc = coreRc ? coreRc : sessionRc;
      if (!rc && owner->attempted) rc = owner->tx.shutdown();
      if (rc) {
        if (!owner->core.quarantineReason) owner->core.quarantineReason = rc;
        irisIrqDisable(owner->core);
        if (!owner->core.teardownRc) (void)owner->core.teardown();
      }
    }
    held = owner->core.dmaHeld;
    if (rc) ++gVideoStats.encErr; else if (owner->attempted) ++gVideoStats.encOk;
    gVideoStats.encFrames += owner->tx.stats.bsDone;
    gVideoStats.lastSid = sid;
    gVideoStats.lastRc = rc;
    gVideoStats.lastErrType = owner->tx.stats.errorType;
    note("V11 native enc close session %08x result %d raw %u/%u bs %u/%u stop %u/%u close %u teardown %d",
         sid, rc, owner->tx.stats.rawQueued, owner->tx.stats.rawDone,
         owner->tx.stats.bsQueued, owner->tx.stats.bsDone,
         unsigned(owner->tx.stats.stopRawAck), unsigned(owner->tx.stats.stopBsAck),
         unsigned(owner->tx.stats.closeAck), owner->core.teardownRc);
    if (!rc && !recovered) {
      rc = owner->core.releaseResidentSession();
      if (rc) {
        irisIrqDisable(owner->core);
        if (!owner->core.teardownRc) (void)owner->core.teardown();
        held = owner->core.dmaHeld;
      }
    }
    if (!rc) { delete owner; gNativeEncOwner = nullptr; }
  }
  if (gCoreLock) IOLockUnlock(gCoreLock);
  IOLockLock(gNativeLock);
  gNativeState.closed(rc && held, rc);
  IOLockUnlock(gNativeLock);
  exportVideoStats();
  return rc;
}

extern "C" uint64_t sm8750_video_native_enc_deadline_us(uint32_t sid)
{
  if (!gNativeEncOwner || !gNativeState.owns(sid)) return UINT64_MAX;
  return gNativeEncOwner->tx.deadlineUs();
}
