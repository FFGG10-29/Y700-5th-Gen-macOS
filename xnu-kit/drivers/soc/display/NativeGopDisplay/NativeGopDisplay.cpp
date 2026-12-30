// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay: macOS 27's display on piano's panel without a display controller driver. An IOMobileFramebufferLegacy
// (IOMobileGraphicsFamily) whose scanout is the linear BGRA framebuffer the firmware left running: ABL's splash region, which
// UEFI's SimpleFbDxe exposes as the GOP and DarwinBoot hands to XNU as the boot console (boot_args Video, PE_state.video). The DPU
// pipeline ABL started keeps scanning that memory at the panel's refresh; this driver only writes it. No display register is touched.
//
// The CPU copy of each swap's main IOSurface into the boot framebuffer, with the family hooks AppleParavirtDisplay (vma2) overrides
// (provenance: UPSTREAM). There is no virtio-gpu scanout and no wait for a virtual GPU's 3D work; the defaults are the panel's.
//
// Since 2026-11-12 the copy is a composition (GopCompose.h, host-tested; docs/drivers/native-gop-display.md §5a): layer 0 (the frame)
// with layer 1 (WindowServer's cursor, 'BGRA' premultiplied) blended over it at the layer's origin, and a cursor-only swap redraws only
// the cursor's old and new rectangles. A swap that takes a surface off the screen while the copy thread still reads it completes only
// once that read is done (the family hands the surface back to WindowServer at the completion, and WindowServer draws into it at once:
// the flicker and white bands of 2026-11-11). Flip mode copies while a cursor is on the panel (no cursor pipe yet).
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) counts the DisplayPortCount of the AppleParavirtGPU
// services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for that many framebuffers. The native ADT has
// such a node (tooling/adt/make-sm8750-adt.py, configs/k27-gop-display.toml) and this kext provides the nub, AppleParavirtGPU (end of
// this file), so no other display kext is linked natively. probe() takes the nub only on a node marked native-gop-display (that
// opt-in ADT's own node), not with boot-arg native-gop-display=0, and not when an /arm-io/virtio-gpu exists (a virtual machine's
// ADT, where another display driver owns the nub); the refusal strings below still name the VM-era display kext of that case. One
// display is published either way.
//
// Every step logs "NativeGopDisplay: ..." (IOLog), so the pstore console mailbox of a headless boot tells how far it got.
#include "NativeGopInternal.h"

SYSCTL_DECL(_machdep);
volatile uint32_t gCopyThreads = 6;
static struct sysctl_oid gCopyThreadsOid;
static bool gCopyThreadsRegistered = false;

static int nativeGopCopyThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value < 1)
        value = 1;
    if (value > 6)
        value = 6;
    __atomic_store_n(&gCopyThreads, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

// machdep.native_gop_display_beam: 1 writes each row once the panel's beam has passed it, 0 writes at once (tears); live A/B.
uint32_t gBeamPacing = 1;
static struct sysctl_oid gBeamOid;

static void registerNativeGopCopyThreadsSysctl()
{
    if (gCopyThreadsRegistered)
        return;
    bzero(&gBeamOid, sizeof gBeamOid);
    gBeamOid.oid_parent = &sysctl__machdep_children;
    gBeamOid.oid_number = OID_AUTO;
    gBeamOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gBeamOid.oid_name = "native_gop_display_beam";
    gBeamOid.oid_handler = sysctl_handle_int;
    gBeamOid.oid_arg1 = &gBeamPacing;
    gBeamOid.oid_fmt = "I";
    gBeamOid.oid_descr = "NativeGopDisplay: order copies behind the panel's beam (tear-free)";
    gBeamOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gBeamOid);
    bzero(&gCopyThreadsOid, sizeof gCopyThreadsOid);
    gCopyThreadsOid.oid_parent = &sysctl__machdep_children;
    gCopyThreadsOid.oid_number = OID_AUTO;
    gCopyThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gCopyThreadsOid.oid_name = "native_gop_display_copy_threads";
    gCopyThreadsOid.oid_handler = nativeGopCopyThreadsSysctl;
    gCopyThreadsOid.oid_fmt = "I";
    gCopyThreadsOid.oid_descr = "NativeGopDisplay parallel row-copy workers (1..6)";
    gCopyThreadsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = true;
}

static void unregisterNativeGopCopyThreadsSysctl()
{
    if (!gCopyThreadsRegistered)
        return;
    sysctl_unregister_oid(&gCopyThreadsOid);
    sysctl_unregister_oid(&gBeamOid);
    gCopyThreadsRegistered = false;
}

// The panel's frame timeline (FrameTrace.h): swap submitted, programmed with its GPU fence, fence seen by the copy thread, flip call
// and its latch, content counted as shown.
BaldurTraceRing gDisplayTrace = {0, 16384, 0, nullptr}, gDisplayTraceIdle = {0, 1, 0, nullptr};
static struct sysctl_oid gDisplayTraceOids[2];
static bool gDisplayTraceRegistered = false;
static int displayTraceControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    return baldurTraceControl(&gDisplayTrace, oid, req);
}
static int displayTraceRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return baldurTraceRead(&gDisplayTrace, req);
}



OSDefineMetaClassAndStructors(NativeGopDisplay, IOMobileFramebufferLegacy)

// machdep.native_gop_flip_lossless: the '&BGA' plane-0 flip switch at run time (seeded from native-gop-display-flip-lossless,
// registered once, in flip mode only; by hand: sudo sysctl machdep.native_gop_flip_lossless=0|1). Filled in at run time like
// Sm8750Policy's: an OID's parent and handler are signed pointers on arm64e.
namespace {
volatile uint32_t gFlipLossless;
struct sysctl_oid gOidFlipLossless;
bool gOidFlipLosslessRegistered;

int sysctlFlipLossless(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    __atomic_store_n(&gFlipLossless, v ? 1u : 0u, __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: flip mode: '&BGA' plane-0 flips %s (machdep.native_gop_flip_lossless=%d)\n", v ? "on" : "off", v ? 1 : 0);
    return 0;
}
}  // namespace

SYSCTL_DECL(_machdep);

static void registerFlipLosslessSysctl()
{
    if (gOidFlipLosslessRegistered)
        return;
    gOidFlipLosslessRegistered = true;
    struct sysctl_oid &o = gOidFlipLossless;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = 0;
    o.oid_name = "native_gop_flip_lossless";
    o.oid_handler = sysctlFlipLossless;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay: '&BGA' frames flipped from plane 0 (1) or copied (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    o.oid_refcnt = 0;
    sysctl_register_oid(&o);
}

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

// The ADT node under the nub:
//   - primary panel: provider is AppleParavirtGPU, its provider is /arm-io/gop-display
//   - external DP:   provider is baldur-dp-port child nub, its provider is AppleParavirtGPU, grandparent is /arm-io/gop-display
static IORegistryEntry *adtNode(IOService *provider, bool external = false)
{
    if (!provider)
        return nullptr;
    IOService *parent = provider->getProvider();
    if (!external)
        return parent;
    return parent ? parent->getProvider() : nullptr;
}

bool NativeGopDisplay::isExternalRole() const
{
    OSString *role = OSDynamicCast(OSString, getProperty("NativeGopDisplayRole"));
    return role && role->isEqualTo("external-dp");
}

static bool adtNumber(IORegistryEntry *node, const char *key, uint64_t *value)
{
    OSData *data = node ? OSDynamicCast(OSData, node->getProperty(key)) : nullptr;
    if (!data || (data->getLength() != 4 && data->getLength() != 8))
        return false;
    *value = data->getLength() == 4 ? *static_cast<const uint32_t *>(data->getBytesNoCopy())
                                    : *static_cast<const uint64_t *>(data->getBytesNoCopy());
    return true;
}

// Whether this display takes the nub: the ADT node's native-gop-display marker (configs/k27-gop-display.toml, only in the ADT made with
// make-sm8750-adt.py --gop-display) says yes, boot-arg native-gop-display overrides it (0: leave the nub to another display driver,
// 1: take it), and never when an /arm-io/virtio-gpu exists.
IOService *NativeGopDisplay::probe(IOService *provider, SInt32 *score)
{
    if (getProperty("NativeGopDisplayRole")) {
        if (!isExternalRole())
            return nullptr;
        OSBoolean *extPort = provider ? OSDynamicCast(OSBoolean, provider->getProperty("BaldurExternalDpPort")) : nullptr;
        unsigned extEnabled = 0;
        PE_parse_boot_argn("native-gop-display-ext", &extEnabled, sizeof(extEnabled));
        IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
        const bool ok = extPort && extPort->isTrue() && extEnabled != 0 && !virtio;
        OSSafeReleaseNULL(virtio);
        GOPLOG("probe(external-dp) on %s: %s\n", provider ? provider->getName() : "?", ok ? "taking it" : "refused");
        return ok ? IOMobileFramebufferLegacy::probe(provider, score) : nullptr;
    }
    IORegistryEntry *node = adtNode(provider);
    uint64_t marker = 0;
    unsigned enabled = adtNumber(node, "native-gop-display", &marker) && marker;
    PE_parse_boot_argn("native-gop-display", &enabled, sizeof(enabled));
    IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
    const char *refusal = virtio ? "a virtio-gpu is present (the VM): DroidVMDisplay's display takes the nub"
                        : !enabled ? (marker ? "off (boot-arg native-gop-display=0): DroidVMDisplay's display takes the nub"
                                             : "the nub's ADT node is not marked native-gop-display: DroidVMDisplay's display takes the nub")
                        : nullptr;
    OSSafeReleaseNULL(virtio);
    GOPLOG("probe on %s (ADT %s): %s\n", provider ? provider->getName() : "?", node ? node->getName() : "?",
          refusal ? refusal : "taking it");
    if (refusal)
        return nullptr;
    return IOMobileFramebufferLegacy::probe(provider, score);
}

// The boot framebuffer: PE_state.video (DarwinBoot's boot_args Video, the GOP). The ADT node may describe it too (framebuffer-*):
// a mismatch is logged, and the ADT's description stands in only when the platform has no console info at all.
bool NativeGopDisplay::readFramebuffer()
{
    IORegistryEntry *node = adtNode(getProvider());
    uint64_t base = 0, width = 0, height = 0, stride = 0, size = 0;
    const bool described = adtNumber(node, "framebuffer-base", &base) && adtNumber(node, "framebuffer-width", &width) &&
                           adtNumber(node, "framebuffer-height", &height) && adtNumber(node, "framebuffer-stride", &stride);
    adtNumber(node, "framebuffer-size", &size);
    memset(&fVideo, 0, sizeof(fVideo));
    if (getPlatform()->getConsoleInfo(&fVideo) == kIOReturnSuccess && fVideo.v_baseAddr) {
        fVideoPhys = fVideo.v_baseAddr & ~3UL;
        GOPLOG("boot framebuffer %#llx %lux%lu row %lu depth %lu\n", fVideoPhys, fVideo.v_width, fVideo.v_height,
              fVideo.v_rowBytes, fVideo.v_depth);
        if (described && (base != fVideoPhys || width != fVideo.v_width || height != fVideo.v_height || stride != fVideo.v_rowBytes))
            GOPLOG("the ADT describes %#llx %llux%llu row %llu instead; the boot framebuffer stands\n", base, width,
                  height, stride);
    } else if (described) {
        GOPLOG("no console info; the ADT's framebuffer %#llx %llux%llu row %llu\n", base, width, height, stride);
        fVideoPhys = base;
        fVideo.v_baseAddr = base;
        fVideo.v_width = width;
        fVideo.v_height = height;
        fVideo.v_rowBytes = stride;
        fVideo.v_depth = 32;
    } else {
        GOPLOG("no boot framebuffer (no console info, no ADT framebuffer-* description)\n");
        return false;
    }
    if (fVideo.v_depth != 32 || !fVideo.v_width || !fVideo.v_height || fVideo.v_width > 16384 || fVideo.v_height > 16384 ||
        fVideo.v_rowBytes < fVideo.v_width * 4) {
        GOPLOG("unusable framebuffer: depth %lu, %lux%lu row %lu (needs 32-bit linear)\n", fVideo.v_depth,
              fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes);
        return false;
    }
    if (size && fVideo.v_rowBytes * fVideo.v_height > size)
        GOPLOG("the framebuffer (%lu bytes) is larger than the ADT's region (%llu bytes)\n",
              fVideo.v_rowBytes * fVideo.v_height, size);
    return true;
}

bool NativeGopDisplay::readExternalFramebuffer()
{
    IORegistryEntry *node = adtNode(getProvider(), true);
    uint64_t splashBase = 0, splashSize = 0, adtW = 0, adtH = 0, adtStride = 0;
    adtNumber(node, "framebuffer-base", &splashBase);
    adtNumber(node, "framebuffer-size", &splashSize);
    adtNumber(node, "framebuffer-width", &adtW);
    adtNumber(node, "framebuffer-height", &adtH);
    adtNumber(node, "framebuffer-stride", &adtStride);

    PE_Video primary{};
    uint64_t primaryPhys = splashBase;
    uint64_t primaryBytes = adtStride * adtH;
    if (getPlatform()->getConsoleInfo(&primary) == kIOReturnSuccess && primary.v_baseAddr) {
        primaryPhys = primary.v_baseAddr & ~3UL;
        primaryBytes = static_cast<uint64_t>(primary.v_rowBytes) * primary.v_height;
    }

    uint32_t ovBase = 0, ovSize = 0;
    PE_parse_boot_argn("native-gop-display-ext-fb", &ovBase, sizeof(ovBase));
    PE_parse_boot_argn("native-gop-display-ext-size", &ovSize, sizeof(ovSize));

    const gopext::ExtScanoutWindow win =
        gopext::computeExtScanout(splashBase, splashSize, primaryPhys, primaryBytes, ovBase, ovSize);
    if (!win.valid) {
        GOPLOG("external DP: no valid scanout window (splash %#llx+%#llx primary %#llx+%#llx)\n",
               splashBase, splashSize, primaryPhys, primaryBytes);
        return false;
    }
    fExtBasePhys = win.phys;
    fExtMaxBytes = win.size;
    uint32_t kind = win.kind;
    if (!(ovBase && ovSize) && fExtMaxBytes < gopext::kDesiredExtScanoutBytes) {
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
                static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                static_cast<IOOptionBits>(kIOMemoryMapperNone),
            gopext::kDesiredExtScanoutBytes,
            0x00000000ffff0000ULL);
        if (buf) {
            if (buf->prepare() == kIOReturnSuccess) {
                IOByteCount segLen = 0;
                const IOPhysicalAddress phys = buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
                if (buf->getBytesNoCopy() && gopext::isValidExtScanoutBuffer(
                                  static_cast<uint64_t>(phys), static_cast<uint64_t>(segLen),
                                  gopext::kDesiredExtScanoutBytes, primaryPhys, primaryBytes)) {
                    fExtScanoutBuf = buf;
                    fExtBasePhys = static_cast<uint64_t>(phys);
                    fExtMaxBytes = gopext::kDesiredExtScanoutBytes;
                    kind = baldurdp::kDynamicWindow;
                    GOPLOG("external DP: allocated %llu MiB contiguous scanout buffer at %#llx (splash remainder was %llu bytes)\n",
                           fExtMaxBytes >> 20, fExtBasePhys, win.size);
                } else {
                    buf->complete();
                    buf->release();
                }
            } else {
                buf->release();
            }
        }
        if (!fExtScanoutBuf)
            GOPLOG("external DP: contiguous %llu MiB alloc unavailable; falling back to splash window %#llx (+%llu bytes)\n",
                   gopext::kDesiredExtScanoutBytes >> 20, fExtBasePhys, fExtMaxBytes);
    }
    fExtWindow = {sizeof(fExtWindow), baldurdp::kContractVersion, 0, kind, fExtBasePhys, fExtMaxBytes,
                  primaryPhys, primaryBytes, dpHotplugCallback, this, 0, 0};
    fExtModes = gopext::fallbackExtModes(fExtMaxBytes);
    const gopext::ExtMode &initMode = fExtModes.modes[0];
    memset(&fVideo, 0, sizeof(fVideo));
    fVideoPhys = fExtBasePhys;
    fVideo.v_baseAddr = fExtBasePhys;
    fVideo.v_width = initMode.desc.hActive;
    fVideo.v_height = initMode.desc.vActive;
    fVideo.v_rowBytes = initMode.rowBytes;
    fVideo.v_depth = 32;
    GOPLOG("external DP scanout window %#llx size %#llx (%llu MiB), placeholder %lux%lu stride %lu\n",
           fExtBasePhys, fExtMaxBytes, fExtMaxBytes >> 20, fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes);
    return true;
}

void NativeGopDisplay::initDynamicScanout()
{
    if (!fExtScanoutBuf || fExtCacheInitialized)
        return;
    // Clean the prepared allocation's cacheable alias before the first WC write.
    const uintptr_t start = reinterpret_cast<uintptr_t>(fExtScanoutBuf->getBytesNoCopy());
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ull << ((ctr >> 16) & 15);
    for (uintptr_t p = start & ~(line - 1); p < start + fExtMaxBytes; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    fExtCacheInitialized = true;
}

// Eight vertical bars, white yellow cyan green magenta red blue black (boot-arg native-gop-display-bars=1): the channel order checks.
void NativeGopDisplay::drawBars()
{
    static const uint32_t colors[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = colors[x * 8 / fVideo.v_width];
    }
}

bool NativeGopDisplay::start(IOService *provider)
{
    fExternalDp = isExternalRole();
    fPresented = fPresentedContent = fPresentedFlips = fPresentedCopies = 0;
    setProperty("frames-shown", uint64_t(0), 64);
    setProperty("frames-shown-definition", "distinct content: DPU target latched or completed framebuffer copy; not full panel scan");
    fStatusLog = 0;
    PE_parse_boot_argn("native-gop-display-status", &fStatusLog, sizeof(fStatusLog));
    IORegistryEntry *node = adtNode(provider, fExternalDp);
    GOPLOG("start%s on %s (ADT %s)\n", fExternalDp ? "(external-dp)" : "", provider->getName(), node ? node->getName() : "?");
    if (fExternalDp) {
        fRefreshHz = gopext::kFallbackRefreshHz;
        fBootRefreshHz = fRefreshHz;
        fMultiRefreshModes = false;
        fRefreshModeCount = 0;
        fActiveTimingID = kTimingID;
        fRefreshModeGen = 0;
        fSeenRefreshGen = 0;
        fBuiltin = false;
        fWidthMM = gopext::kFallbackWidthMm;
        fHeightMM = gopext::kFallbackHeightMm;
        fRefreshPolicy = gopcompose::kRefreshUncovered;
        PE_parse_boot_argn("native-gop-display-refresh", &fRefreshPolicy, sizeof(fRefreshPolicy));
        if (fRefreshPolicy > gopcompose::kRefreshAlways)
            fRefreshPolicy = gopcompose::kRefreshUncovered;
        fDefer = gopcompose::kDeferAlways;
        PE_parse_boot_argn("native-gop-display-defer", &fDefer, sizeof(fDefer));
        if (fDefer > gopcompose::kDeferAlways)
            fDefer = gopcompose::kDeferAlways;
        fCursorMode = 1;
        PE_parse_boot_argn("native-gop-display-cursor", &fCursorMode, sizeof(fCursorMode));
        fThumbPeriod = 0;
        fThumbLimit = 0;
        unsigned gpuFence = 1;
        PE_parse_boot_argn("native-gop-display-gpu-fence", &gpuFence, sizeof(gpuFence));
        fGpuFences = gpuFence != 0;
        fGpuFenceSymbol = OSSymbol::withCStringNoCopy("native-adreno-fences");
        fGpuHoldSymbol = OSSymbol::withCStringNoCopy("native-adreno-display-hold");
        fGpuDeadlineSymbol = OSSymbol::withCStringNoCopy("sm8750-gpu-fence-deadline");
        fGpuWaitSymbol = OSSymbol::withCStringNoCopy(gopfence::kWaitFunction);
        fDpRegisterSymbol = OSSymbol::withCStringNoCopy(baldurdp::kFnRegisterDisplay);
        fDpGetInfoSymbol = OSSymbol::withCStringNoCopy(baldurdp::kFnGetDisplayInfo);
        fDpSetModeSymbol = OSSymbol::withCStringNoCopy(baldurdp::kFnSetMode);
        PE_parse_boot_argn("native-gop-display-copy", &fCopyMode, sizeof(fCopyMode));
        fCopyThreads = 6;
        PE_parse_boot_argn("native-gop-display-copy-threads", &fCopyThreads, sizeof(fCopyThreads));
        if (fCopyThreads < 1 || fCopyThreads > 6)
            fCopyThreads = 6;
        fCopyThreadsSysctl = false;
        fTrace = &gDisplayTraceIdle;
        fCopyAB = false;
        fCopyModeWanted = fCopyMode;
        fDamageMode = 1;
        PE_parse_boot_argn("native-gop-display-damage", &fDamageMode, sizeof(fDamageMode));
        if (fDamageMode > 1)
            fDamageMode = 1;
        fPipe.damage = fDamageMode != 0;
        fDamageFullS = 10;
        PE_parse_boot_argn("native-gop-display-damage-full", &fDamageFullS, sizeof(fDamageFullS));
        if (fDamageFullS > 3600)
            fDamageFullS = 10;
        fAuditState = 0x9e3779b9u;
        fVblDarkStop = true;
        fVblIdleStop = true;
        fBacklightCallout = false;
        fDpuPcc = 0;
        fDpuNightShift = false;
        fColorLog = false;
        fDpuPanel = false;
        fPanelWantsTouch = false;
        fFlipMode = false;
        fHwCursor = false;
        fShotEnabled = false;
        fShotDiagnostics = false;
        fShotRegistered = false;
        if ((fCopyMode & kCopyFencedRefresh) && fRefreshPolicy == gopcompose::kRefreshAlways)
            fRefreshPolicy = gopcompose::kRefreshUncovered;
        if (!readExternalFramebuffer())
            return false;
        if (fExtScanoutBuf) {
            fScanoutMap = fExtScanoutBuf->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        } else {
            IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(fExtBasePhys, fExtMaxBytes, kIODirectionInOut);
            if (memory) {
                fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
                memory->release();
            }
        }
        if (fScanoutMap && fScanoutMap->getLength() < fExtMaxBytes) {
            fExtMaxBytes = fScanoutMap->getLength();
            fExtWindow.bytes = fExtMaxBytes;
            fExtModes = gopext::fallbackExtModes(fExtMaxBytes);
        }
        const auto &placeholder = fExtModes.modes[0];
        if (!fScanoutMap || !fScanoutMap->getVirtualAddress() ||
            !baldurdp::validFrame(fExtWindow, placeholder.desc.hActive, placeholder.desc.vActive, placeholder.rowBytes)) {
            GOPLOG("external DP: cannot map scanout window at %#llx (%#llx bytes)\n", fExtBasePhys, fExtMaxBytes);
            OSSafeReleaseNULL(fScanoutMap);
            if (fExtScanoutBuf) {
                fExtScanoutBuf->complete();
                OSSafeReleaseNULL(fExtScanoutBuf);
            }
            return false;
        }
        fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
        fVideo.v_width = placeholder.desc.hActive;
        fVideo.v_height = placeholder.desc.vActive;
        fVideo.v_rowBytes = placeholder.rowBytes;
        setProperty("NativeGopExtScanoutBase", fExtBasePhys, 64);
        setProperty("NativeGopExtScanoutBytes", fExtMaxBytes, 64);
        setProperty("NativeGopExtConnected", kOSBooleanFalse);
        fCopyLock = IOLockAlloc();
        fSwapWaitLock = IOLockAlloc();
        fSwapTimeline.reset();
        fSwapWaitStopping = false;
        fSubmittingSwaps = 0;
        thread_t copier = nullptr;
        if (!fCopyLock || !fSwapWaitLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
            GOPLOG("external DP: no copy thread\n");
            if (fCopyLock) IOLockFree(fCopyLock);
            fCopyLock = nullptr;
            if (fSwapWaitLock) IOLockFree(fSwapWaitLock);
            fSwapWaitLock = nullptr;
            OSSafeReleaseNULL(fScanoutMap);
            if (fExtScanoutBuf) {
                fExtScanoutBuf->complete();
                OSSafeReleaseNULL(fExtScanoutBuf);
            }
            fScanout = nullptr;
            return false;
        }
        thread_deallocate(copier);
        if (!IOMobileFramebufferLegacy::start(provider)) {
            GOPLOG("external DP: IOMobileFramebufferLegacy::start failed\n");
            stopCopies();
            stopSwapWaiters();
            OSSafeReleaseNULL(fScanoutMap);
            if (fExtScanoutBuf) {
                fExtScanoutBuf->complete();
                OSSafeReleaseNULL(fExtScanoutBuf);
            }
            fScanout = nullptr;
            return false;
        }
        GOPLOG("external DP started (unplugged, waiting for Sm8750Dp hotplug; window %#llx +%#llx)\n", fExtBasePhys, fExtMaxBytes);
        return true;
    }
    uint64_t number = 0;
    // Linux lists the panel's modes preferred first (panel-novatek-nt36536.c novatek_get_modes); the boot chain scans that one out.
    fRefreshHz = sm8750dpu::kModes[0].hz;
    uint32_t hzArg = 0;
    if (PE_parse_boot_argn("native-gop-display-hz", &hzArg, sizeof(hzArg)) && hzArg >= 30 && hzArg <= 240)
        fRefreshHz = hzArg;
    fBootRefreshHz = fRefreshHz;
    uint32_t modesArg = 1;
    PE_parse_boot_argn("native-gop-display-modes", &modesArg, sizeof(modesArg));
    fMultiRefreshModes = (modesArg != 0);
    fRefreshModeCount = goprefresh::buildRefreshModes(fBootRefreshHz, fMultiRefreshModes, kTimingID, fRefreshModes);
    fActiveTimingID = fRefreshModes[0].timingId;
    fRefreshModeGen = 0;
    fSeenRefreshGen = 0;
    uint32_t builtin = 0;
    PE_parse_boot_argn("native-gop-display-builtin", &builtin, sizeof(builtin));
    fBuiltin = builtin == 1;
    fWidthMM = adtNumber(node, "panel-width-mm", &number) ? static_cast<uint32_t>(number) : 239;
    fHeightMM = adtNumber(node, "panel-height-mm", &number) ? static_cast<uint32_t>(number) : 163;
    char mm[32] = {};
    if (PE_parse_boot_arg_str("native-gop-display-mm", mm, sizeof(mm))) {
        uint32_t w = 0, h = 0;
        const char *c = mm;
        while (*c >= '0' && *c <= '9')
            w = w * 10 + uint32_t(*c++ - '0');
        if (*c == 'x')
            for (++c; *c >= '0' && *c <= '9';)
                h = h * 10 + uint32_t(*c++ - '0');
        if (w >= 50 && w <= 2000 && h >= 50 && h <= 2000) {
            fWidthMM = w;
            fHeightMM = h;
        }
    }
    if (fWidthMM < 50 || fWidthMM > 2000 || fHeightMM < 50 || fHeightMM > 2000) {
        fWidthMM = 239;
        fHeightMM = 163;
    }
    // native-gop-display-refresh: 0 none, 1 (default) all six after a frame no fence covered and only the last after one it did,
    // 2 all six after every frame (the default before 2026-11-12; native-gop-display-copy bit 0 brings it back to 1).
    fRefreshPolicy = gopcompose::kRefreshUncovered;
    PE_parse_boot_argn("native-gop-display-refresh", &fRefreshPolicy, sizeof(fRefreshPolicy));
    if (fRefreshPolicy > gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    // native-gop-display-defer: 0 a swap completes at once (before 2026-11-12), 1 at once unless the copy thread reads a surface it
    // takes off the screen, 2 (default) once its own job is done (flip mode's rule): a surface goes back to WindowServer only after
    // the copy of the frame that replaced it.
    fDefer = gopcompose::kDeferAlways;
    PE_parse_boot_argn("native-gop-display-defer", &fDefer, sizeof(fDefer));
    if (fDefer > gopcompose::kDeferAlways)
        fDefer = gopcompose::kDeferAlways;
    // native-gop-display-cursor: 0 layer 1 (the cursor) not drawn (before 2026-11-12), 1 (default) its glyph rectangle blended at the
    // layer's origin, 2 the whole cursor surface (should IOSurface's extents ever be wrong).
    fCursorMode = 1;
    PE_parse_boot_argn("native-gop-display-cursor", &fCursorMode, sizeof(fCursorMode));
    fThumbPeriod = 30;
    PE_parse_boot_argn("native-gop-display-thumb", &fThumbPeriod, sizeof(fThumbPeriod));
    fThumbLimit = 3;   // the console ring is 7 MiB and a thumbnail is about 3 KB: a few say what the panel showed
    PE_parse_boot_argn("native-gop-display-thumbs", &fThumbLimit, sizeof(fThumbLimit));
    unsigned gpuFence = 1;
    PE_parse_boot_argn("native-gop-display-gpu-fence", &gpuFence, sizeof(gpuFence));
    fGpuFences = gpuFence != 0;
    fGpuFenceSymbol = OSSymbol::withCStringNoCopy("native-adreno-fences");
    fGpuHoldSymbol = OSSymbol::withCStringNoCopy("native-adreno-display-hold");
    fGpuDeadlineSymbol = OSSymbol::withCStringNoCopy("sm8750-gpu-fence-deadline");
    fGpuWaitSymbol = OSSymbol::withCStringNoCopy(gopfence::kWaitFunction);
    fDpuVsyncSymbol = OSSymbol::withCStringNoCopy(kSm8750DpuVsyncFunction);
    PE_parse_boot_argn("native-gop-display-copy", &fCopyMode, sizeof(fCopyMode));
    fCopyThreads = 6;
    PE_parse_boot_argn("native-gop-display-copy-threads", &fCopyThreads, sizeof(fCopyThreads));
    if (fCopyThreads < 1 || fCopyThreads > 6)
        fCopyThreads = 6;
    __atomic_store_n(&gCopyThreads, fCopyThreads, __ATOMIC_RELEASE);
    PE_parse_boot_argn("native-gop-display-beam", &gBeamPacing, sizeof(gBeamPacing));
    registerNativeGopCopyThreadsSysctl();
    fCopyThreadsSysctl = true;
    fTrace = &gDisplayTrace;
    if (!gDisplayTraceRegistered) {
        baldurTraceRegister(gDisplayTraceOids, "baldur_trace_display_on", "baldur_trace_display", displayTraceControl, displayTraceRead);
        gDisplayTraceRegistered = true;
    }
    unsigned copyAB = 0;
    PE_parse_boot_argn("native-gop-display-copy-ab", &copyAB, sizeof(copyAB));
    fCopyAB = copyAB != 0;
    fCopyModeWanted = fCopyMode;
    // The display power's capability for its readers (docs/policy.md 5.6), before the service registers: each change of
    // sm8750-display-power is messaged, so Sm8750Policy (and any other reader) needs no polling.
    setProperty("sm8750-display-power-messages", true);
    // Damage copies (2026-11-12, §5c): native-gop-display-damage=0 brings back every frame copied whole and, unless
    // native-gop-display-vbl says otherwise, the 60 Hz tick while the display is on.
    fDamageMode = 1;
    PE_parse_boot_argn("native-gop-display-damage", &fDamageMode, sizeof(fDamageMode));
    if (fDamageMode > 1)
        fDamageMode = 1;
    fPipe.damage = fDamageMode != 0;
    fDamageFullS = 10;
    PE_parse_boot_argn("native-gop-display-damage-full", &fDamageFullS, sizeof(fDamageFullS));
    if (fDamageFullS > 3600)
        fDamageFullS = 10;
    fAuditState = 0x9e3779b9u;
    unsigned vbl = fDamageMode ? 2 : 1;
    PE_parse_boot_argn("native-gop-display-vbl", &vbl, sizeof(vbl));
    fVblDarkStop = vbl != 0;
    fVblIdleStop = vbl >= 2;
    unsigned backlight = 0;
    PE_parse_boot_argn("baldur-backlight", &backlight, sizeof(backlight));
    fBacklightCallout = backlight >= 2;
    PE_parse_boot_argn("sm8750-dpu-pcc", &fDpuPcc, sizeof(fDpuPcc));
    unsigned colorLog = 0;
    PE_parse_boot_argn("native-gop-display-color-log", &colorLog, sizeof(colorLog));
    unsigned nightShift = 0;
    PE_parse_boot_argn("native-gop-display-night-shift", &nightShift, sizeof(nightShift));
    fDpuNightShift = gopcolor::nightShiftEnabled(nightShift);
    fColorLog = colorLog == 1 || fDpuNightShift;
    if (fDpuNightShift) {
        fDpuPcc = 0;
        GOPLOG("night shift: set_matrix (slot 309, location 9) and setBrightnessCorrection (slot 314) routed to Sm8750Dpu\n");
    } else if (fColorLog)
        GOPLOG("color log: set_matrix (slot 309) and setBrightnessCorrection (slot 314) logged, then answered unsupported as the "
               "family does (native-gop-display-color-log=1; nothing applied)\n");
    unsigned dpuPanel = 0;
    PE_parse_boot_argn("sm8750-dpu-panel", &dpuPanel, sizeof(dpuPanel));
    fDpuPanel = dpuPanel == 1;
    if (fDpuPanel) {
        unsigned touch = 0;
        PE_parse_boot_argn("baldur-touch", &touch, sizeof(touch));
        fPanelWantsTouch = touch != 0;
    }
    if (fDpuPcc || fDpuPanel)
        GOPLOG("Sm8750Dpu callouts:%s%s\n", fDpuPcc ? " colour matrices and gamma tables (sm8750-dpu-pcc)" : "",
              fDpuPanel ? " display power (sm8750-dpu-panel)" : "");
    if ((fCopyMode & kCopyFencedRefresh) && fRefreshPolicy == gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    if (fCopyAB)
        GOPLOG("copy A/B: surface reads uncached and cached by turns, one report period each (native-gop-display-copy-ab); "
              "the period line counts each copy by the mode it used\n");
    if (fCopyMode)
        GOPLOG("copy mode %#x:%s%s (native-gop-display-copy)\n", fCopyMode,
              fCopyMode & kCopyFencedRefresh ? " refresh copies only when no GPU fence covered the frame (and the last one)" : "",
              fCopyMode & kCopyCachedRead ? " cached surface reads with DC CIVAC first" : "");
    GOPLOG("parallel row copy: %u workers (native-gop-display-copy-threads), runtime sysctl machdep.native_gop_display_copy_threads (1..6)\n",
           fCopyThreads);
    // Flip mode is on by default where Sm8750Dpu serves flips (sm8750-dpu=2 with sm8750-dpu-flip=4 or more, 2026-11-12): the ladder's
    // last step needs no argument of this driver; native-gop-display-flip=0 keeps the copy, =1 asks Sm8750Dpu whatever its level.
    unsigned dpuLevel = 0, dpuFlip = 1;
    PE_parse_boot_argn("sm8750-dpu", &dpuLevel, sizeof(dpuLevel));
    PE_parse_boot_argn("sm8750-dpu-flip", &dpuFlip, sizeof(dpuFlip));
    unsigned flip = dpuLevel >= 2 && dpuFlip >= 4 ? 1 : 0;
    PE_parse_boot_argn("native-gop-display-flip", &flip, sizeof(flip));
    fFlipMode = flip != 0;
    unsigned hwCursor = 1;
    PE_parse_boot_argn("native-gop-display-hw-cursor", &hwCursor, sizeof(hwCursor));
    fHwCursor = false;
    if (fFlipMode) {
        fDpuFlipSymbol = OSSymbol::withCString(kSm8750DpuFlipFunction);
        fFlipMode = fDpuFlipSymbol != nullptr;
        fHwCursor = fFlipMode && fCursorMode != 0 && hwCursor != 0;
        fDefer = gopcompose::kDeferAlways;
        GOPLOG("flip mode (native-gop-display-flip): each swap's surface to Sm8750Dpu's flip (sm8750-dpu=2 "
              "sm8750-dpu-flip=4), hw-cursor=%u; copied when refused; a swap completes once on the panel\n",
              fHwCursor ? 1u : 0u);
        unsigned lossless = 0;
        PE_parse_boot_argn("native-gop-display-flip-lossless", &lossless, sizeof(lossless));
        __atomic_store_n(&gFlipLossless, lossless ? 1u : 0u, __ATOMIC_RELEASE);
        if (lossless)
            GOPLOG("flip mode: '&BGA' plane-0 flips enabled (native-gop-display-flip-lossless=1): plane 0's offset and row bytes are "
                  "offered as linear 'BGRA'; other layouts are copied\n");
        if (fFlipMode) {
            registerFlipLosslessSysctl();
            GOPLOG("flip mode: machdep.native_gop_flip_lossless=%u (root writes 0/1: copied or flipped '&BGA' frames)\n", lossless ? 1u : 0u);
        }
    }
    static const char *const deferNames[3] = {"at once (native-gop-display-defer=0)",
                                              "at once unless the copy thread reads a surface it takes off the screen",
                                              "once its frame or cursor is on the panel"};
    static const char *const refreshNames[3] = {"none", "after frames no GPU fence covered (the last only after covered ones)",
                                                "after every frame"};
    GOPLOG("composition: layer 0 the frame, layer 1 the cursor %s; a swap completes %s; refresh copies %s; a frame is copied only "
           "once the GPU retired its fence\n",
           fCursorMode == 0 ? "not drawn (native-gop-display-cursor=0)" : fCursorMode == 2 ? "blended, its whole surface" :
                                                                                            "blended (its glyph rectangle, premultiplied alpha)",
           deferNames[fDefer], refreshNames[fRefreshPolicy]);
    if (fDamageMode)
        GOPLOG("damage: a fence-covered frame whose swap names its dirty region recomposes only that region and the cursor's (its "
               "refreshes what was drawn since the last whole one); %u panel pixels outside it are checked after each, one that "
               "differs turns damage off for the boot; the whole panel again every %u s while frames come%s; the VBL tick %s "
               "(native-gop-display-damage=0: every frame whole, as before)\n", gopcompose::kAuditPoints, fDamageFullS,
               fDamageFullS ? "" : " (0: never)", fVblIdleStop ? "stops while nothing moves" : "runs while the display is on");
    else
        GOPLOG("damage copies off (native-gop-display-damage=0): every frame composed whole; the VBL tick %s\n",
               fVblIdleStop ? "stops while nothing moves (native-gop-display-vbl=2)" : "runs while the display is on");
    if (!readFramebuffer())
        return false;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(fVideoPhys, fVideo.v_rowBytes * fVideo.v_height,
                                                                         kIODirectionInOut);
    if (memory) {
        fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        memory->release();
    }
    if (!fScanoutMap) {
        GOPLOG("cannot map the framebuffer at %#llx\n", fVideoPhys);
        return false;
    }
    fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
    GOPLOG("framebuffer mapped write-combined at %p (%lu bytes)\n", fScanout, fVideo.v_rowBytes * fVideo.v_height);
    // The panel until WindowServer's first frame (GopCompose.h startPlan): a verbose boot's text console keeps the framebuffer as it
    // drew it (it repaints only what changes, so a colour under it stays around the text, crossed by lines: the bluish background of
    // 2026-11-12), a graphics boot's is cleared to black; native-gop-display-fill=0xRRGGBB paints a colour, -bars=1 the colour bars.
    // The boot console stops drawing at WindowServer's first frame.
    unsigned bars = 0;
    PE_parse_boot_argn("native-gop-display-bars", &bars, sizeof(bars));
    uint32_t fillRgb = 0;
    const bool fillGiven = PE_parse_boot_argn("native-gop-display-fill", &fillRgb, sizeof(fillRgb));
    int verbose = 0;
    uint32_t vcText = 0;
    PE_parse_boot_argn("-v", &verbose, sizeof(verbose));
    PE_parse_boot_argn("vc-text", &vcText, sizeof(vcText));
    const bool textConsole = gopcompose::textConsole(fVideo.v_display, verbose != 0, vcText);
    const gopcompose::StartPlan plan = gopcompose::startPlan(bars != 0, fillGiven, fillRgb, textConsole);
    if (plan.kind == gopcompose::StartFill::Bars) {
        drawBars();
    } else if (plan.kind != gopcompose::StartFill::Keep) {
        for (unsigned long y = 0; y < fVideo.v_height; y++) {
            auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
            for (unsigned long x = 0; x < fVideo.v_width; x++)
                row[x] = plan.pixel;
        }
    }
    switch (plan.kind) {
    case gopcompose::StartFill::Bars:
        GOPLOG("framebuffer shows the colour bars\n");
        break;
    case gopcompose::StartFill::Colour:
        GOPLOG("framebuffer filled with #%06x (native-gop-display-fill)%s\n", plan.pixel & 0xffffff,
               textConsole ? "; the verbose console's text is drawn over it, around which the colour stays" : "");
        break;
    case gopcompose::StartFill::Keep:
        GOPLOG("framebuffer left to the boot console's text (%s) until WindowServer's first frame\n",
               verbose ? "-v" : vcText ? "vc-text" : "no graphics mode");
        break;
    case gopcompose::StartFill::Black:
        GOPLOG("framebuffer cleared to black\n");
        break;
    }
    unsigned shot = 0;
    fShotEnabled = PE_parse_boot_argn("native-gop-display-shot", &shot, sizeof shot) && shot == 1;
    unsigned snapshot = 0;
    fShotDiagnostics = fShotEnabled && PE_parse_boot_argn("sm8750-dpu-snapshot", &snapshot, sizeof snapshot) && snapshot == 1;
    fShotRegistered = false;
    fShotEpoch = 0;
    fShotBusy = {};
    fCopyLock = IOLockAlloc();
    fSwapWaitLock = IOLockAlloc();
    fSwapTimeline.reset();
    fSwapWaitStopping = false;
    fSubmittingSwaps = 0;
    thread_t copier = nullptr;
    if (!fCopyLock || !fSwapWaitLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        GOPLOG("no copy thread\n");
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        if (fSwapWaitLock)
            IOLockFree(fSwapWaitLock);
        fSwapWaitLock = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        fScanout = nullptr;
        return false;
    }
    thread_deallocate(copier);
    GOPLOG("copy thread started\n");
    // IOMobileFramebufferLegacy::start waits for IOSurfaceRoot, calls start_hardware, creates the default surface and registers.
    if (!IOMobileFramebufferLegacy::start(provider)) {
        GOPLOG("IOMobileFramebufferLegacy::start failed\n");
        stopCopies();
        stopSwapWaiters();
        OSSafeReleaseNULL(fScanoutMap);
        fScanout = nullptr;
        return false;
    }
    if (fShotEnabled)
        registerShot();
    GOPLOG("started, display %ux%u at %u Hz, %ux%u mm, %s copies, thumbnail %s%u s (at most %u, 0: no limit)\n",
          display_width(), display_height(), fRefreshHz, fWidthMM, fHeightMM, fRefreshPolicy ? "with refresh" : "no refresh",
          fThumbPeriod ? "every " : "off: ", fThumbPeriod, fThumbLimit);
    return true;
}

IOReturn NativeGopDisplay::beginStopAction(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeGopDisplay *>(owner);
    if (IOLock *lock = self->fSwapWaitLock) {
        IOLockLock(lock);
        self->fSwapWaitStopping = true;
        thread_wakeup(reinterpret_cast<event_t>(&self->fSwapTimeline));
        IOLockUnlock(lock);
    }
    if (self->fExternalDp)
        self->applyExtDisconnect_gated();
    else
        self->beginModeSwitch();
    return kIOReturnSuccess;
}

void NativeGopDisplay::stop(IOService *provider)
{
    GOPLOG("stop\n");
    fEntries.close();
    if (auto *loop = getWorkLoop())
        loop->runAction(beginStopAction, this);
    if (fShotRegistered) {
        sysctl_unregister_oid(&fShotOid);   // drains active handlers before the boot mapping is released
        fShotRegistered = false;
    }
    if (fCopyThreadsSysctl) {
        unregisterNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = false;
    }
    if (fTrace == &gDisplayTrace && gDisplayTraceRegistered) {
        __atomic_fetch_and(&gDisplayTrace.on, ~1u, __ATOMIC_RELEASE);   // writers in flight keep their count
        sysctl_unregister_oid(&gDisplayTraceOids[1]);
        sysctl_unregister_oid(&gDisplayTraceOids[0]);
        gDisplayTraceRegistered = false;
    }
    // Keep the family's resources live until admitted submissions and waits have returned.
    while (fEntries.busy())
        IOSleep(1);
    IOMobileFramebufferLegacy::stop(provider);
    stopCopies();
    stopSwapWaiters();
    releaseSurfaceMaps();
    if (fTables)
        IOFree(fTables, sizeof(gopcompose::Tables));
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, (fAllocWidth ? fAllocWidth : fVideo.v_width) * 4);
    if (fOverlayRow)
        IOFree(fOverlayRow, (fAllocWidth ? fAllocWidth : fVideo.v_width) * 4);
    fTables = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fOverlayRow = nullptr;
    fAllocWidth = 0;
    if (fThumbLuma)
        IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
    if (fThumbCount)
        IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    fThumbLuma = fThumbCount = nullptr;
    for (const void *&surface : fPipe.layers.surface) {   // the layers' references
        if (surface)
            reinterpret_cast<const OSObject *>(surface)->release();
        surface = nullptr;
    }
    OSSafeReleaseNULL(fScanoutMap);
    if (fExtIdentity) {
        IOFree(fExtIdentity, sizeof(baldurdp::BaldurDpDisplayInfo));
        fExtIdentity = nullptr;
    }
    if (fExtScanoutBuf && fExtAllocationReleasable) {
        fExtScanoutBuf->complete();
        OSSafeReleaseNULL(fExtScanoutBuf);
    } else if (fExtScanoutBuf) {
        GOPLOG("external DP: prepared scanout allocation retained without release confirmation\n");
    }
    fScanout = nullptr;
    OSSafeReleaseNULL(fGpu);
    OSSafeReleaseNULL(fGpuFenceSymbol);
    OSSafeReleaseNULL(fGpuHoldSymbol);
    OSSafeReleaseNULL(fGpuDeadlineSymbol);
    OSSafeReleaseNULL(fGpuWaitSymbol);
    OSSafeReleaseNULL(fDpu);
    OSSafeReleaseNULL(fDpuFlipSymbol);
    OSSafeReleaseNULL(fDpuVsyncSymbol);
    OSSafeReleaseNULL(fVsyncEvent);
    OSSafeReleaseNULL(fJobDone);
    OSSafeReleaseNULL(fDpuSlices);
    OSSafeReleaseNULL(fBeam);
    OSSafeReleaseNULL(fBeamSymbol);
    OSSafeReleaseNULL(fVBL);
    OSSafeReleaseNULL(fDpPollTimer);
    OSSafeReleaseNULL(fDpEvent);
    OSSafeReleaseNULL(fDpService);
    OSSafeReleaseNULL(fDpRegisterSymbol);
    OSSafeReleaseNULL(fDpGetInfoSymbol);
    OSSafeReleaseNULL(fDpSetModeSymbol);
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool NativeGopDisplay::start_hardware()
{
    if (fExternalDp) {
        if (!publishExternalPlaceholder() ||
            !setProperty("IOMFBRGBMultiPlaneSupportKey", kOSBooleanFalse) ||
            !setProperty("IOMFBRGBSupportsCursorOnSCLregionKey", kOSBooleanFalse) ||
            !setProperty("IOMFBYUVSupportKey", kOSBooleanFalse) ||
            !setProperty("IOMFBYUV420UnSupported", kOSBooleanTrue) ||
            !setProperty("IOMFBYUVPackedUnSupported", kOSBooleanTrue) ||
            !setProperty("IOMFBUUID", "4E474F50-4449-5350-0000-000000008751") ||
            !setProperty("external", true) || !setProperty("primary", 1ULL, 32))
            return false;
        fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
        if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {
            GOPLOG("external DP: failed to create VBL timer\n");
            OSSafeReleaseNULL(fVBL);
            return false;
        }
        fJobDone = IOInterruptEventSource::interruptEventSource(this, jobDoneAction);
        if (!fJobDone || getWorkLoop()->addEventSource(fJobDone) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fJobDone);
            fDefer = gopcompose::kDeferNever;
        }
        fDpEvent = IOInterruptEventSource::interruptEventSource(this, dpEventAction);
        if (!fDpEvent || getWorkLoop()->addEventSource(fDpEvent) != kIOReturnSuccess) {
            GOPLOG("external DP: failed to create DP hotplug event source\n");
            OSSafeReleaseNULL(fDpEvent);
        }
        fDpPollTimer = IOTimerEventSource::timerEventSource(this, dpPollFired);
        if (!fDpPollTimer || getWorkLoop()->addEventSource(fDpPollTimer) != kIOReturnSuccess) {
            GOPLOG("external DP: failed to create DP registration timer\n");
            OSSafeReleaseNULL(fDpPollTimer);
        }
        fVBL->enable();
        fVblStopped = true;
        fVBLDue = 0;
        if (IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(waitLock);
            fSwapWaitStopping = false;
            IOLockUnlock(waitLock);
        }
        at<uint8_t>(this, kHardwareStarted) = 1;
        PMinit();
        getPlatform()->PMRegisterDevice(getProvider(), this);
        registerPowerDriver(this, gPowerStates, 2);
#if NATIVE_GOP_IOMFB_ABI == 2
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
#endif
        hotPlug_notify(0);
        if (fDpEvent && fJobDone && fDpPollTimer)
            fDpPollTimer->setTimeoutMS(250);
        GOPLOG("external DP hardware started (hot plug 0, VBL stopped until DP connect)\n");
        return true;
    }
    if (!createDisplayAttributes())
        return false;
    GOPLOG("display attributes published (%u %lux%lu timing(s), default %u Hz, 8-bit SDR sRGB)\n",
           fRefreshModeCount, fVideo.v_width, fVideo.v_height, fRefreshHz);
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        GOPLOG("Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    // The completions of the swaps that wait for the copy thread, on the same work loop.
    fJobDone = IOInterruptEventSource::interruptEventSource(this, jobDoneAction);
    if (!fJobDone || getWorkLoop()->addEventSource(fJobDone) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fJobDone);
        fFlipMode = false;
        fDpuPanel = false;
        fDefer = gopcompose::kDeferNever;
        GOPLOG("no work-loop source for the deferred completions: every swap completes at once, flip mode off\n");
    }
    fVsyncEvent = IOInterruptEventSource::interruptEventSource(this, vsyncAction);
    if (!fVsyncEvent || getWorkLoop()->addEventSource(fVsyncEvent) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fVsyncEvent);
        GOPLOG("no work-loop source for hardware vsync ticks: keeping software timer\n");
    }
    fVBL->enable();
    if (IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(waitLock);
        fSwapWaitStopping = false;
        IOLockUnlock(waitLock);
    }
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers). Unplugged
    // (0), WindowServer kept the display disabled and composited a virtual one as the main display.
#if NATIVE_GOP_IOMFB_ABI == 2
    setProperty("SupportRelbufInfoCb", 1ULL, 32);
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL %u Hz, SupportRelbufInfoCb=1, power states registered, hot plug 1)\n", fRefreshHz);
#else
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug 1)\n", fRefreshHz);
#endif
    return true;
}

IOReturn NativeGopDisplay::stop_hardware_gated()
{
    fEntries.close();
    beginStopAction(this, nullptr, nullptr, nullptr, nullptr);
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
    }
    if (fDpPollTimer) {
        fDpPollTimer->cancelTimeout();
        getWorkLoop()->removeEventSource(fDpPollTimer);
    }
    if (!unregisterDpService())
        GOPLOG("external DP: provider already stopped or unavailable at unregister\n");
    if (fDpEvent)
        getWorkLoop()->removeEventSource(fDpEvent);
    if (fJobDone)   // released in stop(), once the copy thread (which fires it) has ended
        getWorkLoop()->removeEventSource(fJobDone);
    if (fVsyncEvent) {
        dpuVsyncDisable();
        fPeriodTracker.reset();
        __atomic_store_n(&fCalibratedPeriodAbs, 0ull, __ATOMIC_RELEASE);
        fLastVsyncNotifyAbs = 0;
        if (fDpuVsyncRegistered) {
            if (IOService *dpu = lookupDpuForVsync(false)) {
                Sm8750DpuVsyncRequest req{};
                req.size = sizeof(req);
                req.version = kSm8750DpuVsyncVersion;
                req.op = kSm8750DpuVsyncRegister;
                dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr);
            }
            fDpuVsyncRegistered = false;
        }
        getWorkLoop()->removeEventSource(fVsyncEvent);
    }
    return kIOReturnSuccess;
}

void NativeGopDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    gopcompose::Entry entry(display->fEntries);
    if (!entry)
        return;
    display->fTickRuns++;
    uint64_t now = mach_absolute_time(), late = 0;
    if (display->fVBLDue && now > display->fVBLDue)
        absolutetime_to_nanoseconds(now - display->fVBLDue, &late);
    if (late > 20000000) {
        display->fVBLLate++;
        if (late > display->fVBLLateMaxNs)
            display->fVBLLateMaxNs = late;
    }
    if (!display->fHwVsyncLive) {
        display->dispatchVsyncNotify(now, display->effectivePeriodAbs());
        display->recordVblankEdge(now, display->fTickRuns);
    }
    display->swap_begin_gated();
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool NativeGopDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return false;
    uint32_t queued[32];
    unsigned count = 0;
    for (IOMFBSwapIORequest *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst); it && count < 32; it = at<IOMFBSwapIORequest *>(it, kSwapNext))
        queued[count++] = at<uint32_t>(it, kSwapID);
    const bool obsolete = dropObsoleteSwaps_gated();
    if (!obsolete) {
        dropNoOpSwaps_gated();
        dropAbortedSwaps_gated(false);
        dropDummySwaps_gated();
    }
    for (unsigned i = 0; i < count; i++) {   // what the family dropped from its queue finished
        bool kept = false;
        for (IOMFBSwapIORequest *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst); it && !kept; it = at<IOMFBSwapIORequest *>(it, kSwapNext))
            kept = at<uint32_t>(it, kSwapID) == queued[i];
        if (!kept)
            finishSwap(queued[i]);
    }
    return !obsolete && at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
}

// AppleParavirtDisplay::swap_begin_gated: the family calls it when a swap is submitted, the VBL timer every refresh.
IOReturn NativeGopDisplay::swap_begin_gated()
{
    if (!fVBL)
        return kIOReturnNotReady;
    fVBL->cancelTimeout();
    if (fEntries.closed() || (fExternalDp && !fExtConnected)) {
        while (clean_queue_gated()) {
            IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
            const uint32_t swapID = at<uint32_t>(swap, kSwapID);
            // dropSwap_gated performs update_swap_info_state(9), sets kCurrentSwap, runs hardened
            // TAILQ_REMOVE on kSwapQueue, and completes the swap — leave swap linked before calling it.
            dropSwap_gated(swap, false);
            finishSwap(swapID);
            fDropped++;
            if (at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) == swap)
                break;
        }
        reconcileIdle_gated();
        fVblStopped = true;
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    if (fModeSwitchPause)
        return kIOReturnBusy;
    if (fDpuPanel && fPowerPublished && !fPowerPublishedOn) {
        fVblStopped = true;
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    uint64_t frames = fFrames;
    bool timedHeld = false;
    while (!fInFlight.full() && clean_queue_gated()) {
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        if (swapNotDue(swap)) {
            timedHeld = true;
            break;
        }
        if ((at<uint32_t>(swap, kSwapDropReasons) & ~8u) != 0) {
            const uint32_t swapID = at<uint32_t>(swap, kSwapID);
            dropSwap_gated(swap, false);
            finishSwap(swapID);
            fDropped++;
            if (at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) == swap)
                break;
            continue;
        }
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
        iomfbUpdateSwapInfoState(this, swap, 2);
        IOMFBSwapIORequest *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
        IOMFBSwapIORequest **prev = at<IOMFBSwapIORequest **>(swap, kSwapPrev);
        if (next)
            at<IOMFBSwapIORequest **>(next, kSwapPrev) = prev;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = prev;
        *prev = next;
        program_hardware_gated();
    }
    reconcileIdle_gated();
    // The refresh countdown of the frame on screen (none while a swap waits for the copy thread; the copy thread skips the ones a
    // fence-covered frame does not need, GopCompose.h refreshNeeded).
    Job refresh;
    if (fFrames == frames && fRefreshPolicy && fPipe.refreshJob(&refresh))
        queueRefresh(refresh);
    // A swap's job left undrawn (its GPU fence had not passed): the whole panel again from the current state, once the GPU is done.
    if (__atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) && fPipe.retryJob(true, &refresh)) {
        fRetries++;
        queueRefresh(refresh);
    }
    // A thumbnail that is due while no new frame comes: one refresh of the frame on screen takes it.
    if (fThumbPeriod && fThumbNext && !fThumbRequested && mach_absolute_time() >= fThumbNext && fPipe.forcedRefreshJob(&refresh)) {
        fThumbRequested = true;
        queueRefresh(refresh);
    }
    if (!timedHeld) {
        switch (gopcompose::queueTick(at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr, fInFlight.full())) {
        case gopcompose::QueueTick::Behind:
            fBehind++;
            break;
        case gopcompose::QueueTick::Stalled:
            fStalled++;
            break;
        case gopcompose::QueueTick::Idle:
            break;
        }
    }
    // About every 10 s while swaps arrive (by the clock since 2026-11-12: the tick stops while nothing moves, so counting its calls no
    // longer measures time; a period that spans such a stop is longer, and its length is logged).
    fTicks++;
    const uint64_t reportNow = mach_absolute_time();
    uint64_t tenSeconds = 0;
    nanoseconds_to_absolutetime(10000000000ull, &tenSeconds);
    if (!fReportNext) {
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
    }
    if (reportNow >= fReportNext && fSubmitted + fFrames + fDropped + fStalled != fReported) {
        fReported = fSubmitted + fFrames + fDropped + fStalled;
        uint64_t periodNs = 0;
        absolutetime_to_nanoseconds(reportNow - fReportStart, &periodNs);
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
        GOPSTATUS("period %llu ms: %llu VBL ticks, %llu times the tick stopped while nothing moved%s\n", periodNs / 1000000, fTickRuns,
              fIdleStops, fVblIdleStop || fFlipMode ? "" : " (native-gop-display-vbl < 2: it runs while the display is on)");
        fTickRuns = fIdleStops = 0;
        if (fDamageMode) {
            const uint64_t damageFrames = fDamageCopies + fDamageNothing + fWholeNoRegion + fWholeUncovered + fWholePeriodic + fWholeOther;
            GOPSTATUS("damage: %llu of %llu frames from their dirty regions, mean %llu.%llu%% of the panel, %llu us mean, %llu us max "
                  "(%llu with nothing of the frame to draw, %llu refreshes of what was drawn); whole: %llu without a region, %llu not "
                  "fence-covered, %llu periodic, %llu other (first, after a flip or an undrawn frame, damage off); %llu of %llu new "
                  "frames named a region; audit %llu points, %llu differed%s\n",
                  fDamageCopies, damageFrames,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) / 10 : 0,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) % 10 : 0,
                  fDamageCopies ? fDamageNs / fDamageCopies / 1000 : 0, fDamageMaxNs / 1000, fDamageNothing, fDamageRefreshes,
                  fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther, fDirtyFrames, fPeriodFrames,
                  fAuditSamples, fAuditMismatches, fDamageAuditOff ? " (damage off for this boot)" : "");
            fDamageCopies = fDamageNs = fDamageMaxNs = fDamagePixels = fDamageNothing = fDamageRefreshes = 0;
            fWholeNoRegion = fWholeUncovered = fWholePeriodic = fWholeOther = fDirtyFrames = fPeriodFrames = 0;
            fAuditSamples = fAuditMismatches = 0;
        }
        GOPSTATUS("%llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu.%llu%% "
              "non-black mean #%06llx centre #%06llx; %llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, "
              "%llu waits released, %llu timed out\n",
              fSubmitted, fFrames, fDropped, fStalled, at<IOMFBSwapIORequest *>(this, kCurrentSwap), fLastLitPerMille / 10,
              fLastLitPerMille % 10, fLastMean, fLastCenter,
              fCopies, fCopies ? fCopyNs / fCopies / 1000 : 0, fCopies ? fPrepareNs / fCopies / 1000 : 0,
              fCopies ? fReadNs / fCopies / 1000 : 0, fCopies ? fConvertNs / fCopies / 1000 : 0, fCopies ? fWriteNs / fCopies / 1000 : 0,
              fCopyMaxNs / 1000, fWaitReleased, fWaitTimeouts);
        if (fCopiesSkipped)
            GOPSTATUS("%llu copies skipped for newer ones\n", fCopiesSkipped);
        GOPSTATUS("at most %llu frames in a second\n", fPeakFps);
        if (IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lock);
            const uint64_t unseen = fSwapTimeline.reconciled, evicted = fSwapTimeline.evicted;
            IOLockUnlock(lock);
            setProperty("swap-finishes-unseen", unseen, 64);   // swaps that finished with no completion, drop or abort seen
            setProperty("swap-finishes-evicted", evicted, 64);
        }
        if (fFlipMode)
            GOPSTATUS("flip mode: %llu swaps flipped (no copy, no refresh copies; %llu '&BGA' plane 0), %llu copied (Sm8750Dpu refused "
                  "them, is not serving, or a cursor was on the panel: %llu); surface maps: %llu prepared read-only, %llu failed\n",
                  fFlips, fLosslessFlips, fFlipCopies, fCursorForced, fReadOnlyPrepares, fMapFailures);
        if (fCursorJobs)
            GOPSTATUS("cursor: %llu updates of its old and new rectangles, mean %llu us max %llu us, last at (%d, %d)\n", fCursorJobs,
                  fCursorNs / fCursorJobs / 1000, fCursorMaxNs / 1000, fCursorX, fCursorY);
        if (fDeferred || fBehind)
            GOPSTATUS("%llu swaps completed once the copy thread was done (native-gop-display-defer=%u), mean %llu us max %llu us after "
                  "they were programmed; %llu times swaps stayed queued behind a full in-flight list (not stalls)\n", fDeferred, fDefer,
                  fDeferred ? fDeferNs / fDeferred / 1000 : 0, fDeferMaxNs / 1000, fBehind);
        if (fRefreshSkipped)
            GOPSTATUS("%llu refresh copies not needed (their frame's fence wait saw the GPU done)\n", fRefreshSkipped);
        if (fUnfinishedJobs || fRetries || fRefreshAborts)
            GOPSTATUS("%llu jobs left undrawn (their frame's fence did not retire: the previous one stayed), %llu tick "
                  "retries, %llu refresh copies cut short by a swap\n", fUnfinishedJobs, fRetries, fRefreshAborts);
        fUnfinishedJobs = fRetries = fRefreshAborts = 0;
        fCursorJobs = fCursorNs = fCursorMaxNs = fDeferred = fDeferNs = fDeferMaxNs = fBehind = 0;
        if (fFenceWaits)
            GOPSTATUS("%llu swaps from submit to programmed mean %llu us max %llu us\n", fFenceWaits,
                  fFenceWaitNs / fFenceWaits / 1000, fFenceWaitMaxNs / 1000);
        GOPSTATUS("scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
              fWakeLate, fWakeMaxNs / 1000000, fVBLLate, fVBLLateMaxNs / 1000000);
        if (fGpuWaits) {
            uint32_t gIss = 0, gRet = 0;
            gpuFence(&gIss, &gRet);
            GOPSTATUS("%llu copies waited for the GPU's fence, mean %llu us max %llu us, %llu not retired (gpu %u/%u)\n", fGpuWaits,
                  fGpuWaitNs / fGpuWaits / 1000, fGpuWaitMaxNs / 1000, fGpuNotRetired, gRet, gIss);
        }
        if (fCopyMode) {   // what the copy mode saved: refresh copies not made (at this period's mean copy time), the reads' cost
            const uint64_t mean = fCopies ? fCopyNs / fCopies : 0;
            GOPSTATUS("copy mode %#x: %llu refresh copies skipped (about %llu ms of copying saved, mean copy %llu us); "
                  "%llu cache invalidations mean %llu us%s\n", fCopyMode, fRefreshSkipped, fRefreshSkipped * mean / 1000000, mean / 1000,
                  fInvalidates, fInvalidates ? fInvalidateNs / fInvalidates / 1000 : 0,
                  fCachedMapRefused ? " (a cacheable mapping was refused: those surfaces read uncached)" : "");
            fInvalidates = fInvalidateNs = 0;
        }
        if (fBeamPaced || fBeamUnpaced) {
            GOPSTATUS("beam: %llu copies ordered behind it, %llu not (no reading), %llu us waited per copy (all workers), %u ns/line\n",
                  fBeamPaced, fBeamUnpaced, fBeamPaced ? fBeamWaitNs / fBeamPaced / 1000 : 0, fBeamPerLine >> 8);
            fBeamPaced = fBeamUnpaced = fBeamWaitNs = 0;
        }
        if (fCopyAB) {
            GOPSTATUS("copy A/B: uncached %llu copies, read mean %llu us, copy mean %llu us; cached %llu copies, read mean %llu us, "
                  "copy mean %llu us; %llu switches; next period %s\n", fAbReads[0], fAbReads[0] ? fAbReadNs[0] / fAbReads[0] / 1000 : 0,
                  fAbReads[0] ? fAbCopyNs[0] / fAbReads[0] / 1000 : 0, fAbReads[1], fAbReads[1] ? fAbReadNs[1] / fAbReads[1] / 1000 : 0,
                  fAbReads[1] ? fAbCopyNs[1] / fAbReads[1] / 1000 : 0, fAbSwitches,
                  (fCopyModeWanted & kCopyCachedRead) ? "uncached" : "cached");
            fAbReads[0] = fAbReads[1] = fAbReadNs[0] = fAbReadNs[1] = fAbCopyNs[0] = fAbCopyNs[1] = 0;
            __atomic_store_n(&fCopyModeWanted, fCopyModeWanted ^ kCopyCachedRead, __ATOMIC_RELEASE);
        }
        fRefreshSkipped = 0;
        fGpuWaits = fGpuWaitNs = fGpuWaitMaxNs = fGpuNotRetired = 0;
        fFenceWaits = fFenceWaitNs = fFenceWaitMaxNs = 0;
        fPeakFps = 0;
        fWakeLate = fWakeMaxNs = fVBLLate = fVBLLateMaxNs = 0;
        fCopies = fCopyNs = fCopyMaxNs = fPrepareNs = fReadNs = fConvertNs = fWriteNs = 0;
    }
    const bool vsyncClients = vsyncClientsWanted();
    const bool hasActivity = fFrames != frames ||
                             at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr ||
                             !fInFlight.empty() || fPipe.refreshLeft != 0 ||
                             __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) ||
                             vsyncClients || timedHeld;
    if (fVsyncEvent) {
        ensureDpuVsync();
        if (hasActivity)
            dpuVsyncActivity();
    }
    const goprefresh::VblDecision vbl = goprefresh::chooseVblSource(
        fHwVsyncLive && fVsyncEvent != nullptr, fPowerPublished && !fPowerPublishedOn,
        fFlipMode || fVblIdleStop, fVblDarkStop, fPipe.refreshLeft,
        __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE), !fInFlight.empty(),
        at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr, hasActivity, vsyncClients, timedHeld);
    if (vbl.idleStopped && !fVblIdle)
        fIdleStops++;
    fVblIdle = vbl.idleStopped;
    if (vbl.darkStopped && !fVblStopped && (++fVblStops <= 4 || fVblStops % 64 == 0))
        GOPLOG("display off: the VBL tick stopped, nothing queued or to refresh (stop %u; native-gop-display-vbl=0 keeps it)\n", fVblStops);
    fVblStopped = vbl.darkStopped;
    if (!vbl.armSoftTimer) {
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    const uint32_t refreshGen = __atomic_load_n(&fRefreshModeGen, __ATOMIC_ACQUIRE);
    if (refreshGen != fSeenRefreshGen) {
        fSeenRefreshGen = refreshGen;
        fVBLDue = 0;
        fPeriodTracker.reset();
    }
    const uint32_t curRefreshHz = __atomic_load_n(&fRefreshHz, __ATOMIC_ACQUIRE);
    const uint32_t safeHz = curRefreshHz ? curRefreshHz : 60u;
    if (timedHeld) {
        const uint64_t effPeriod = effectivePeriodAbs();
        uint64_t periodNs = 0;
        absolutetime_to_nanoseconds(effPeriod, &periodNs);
        uint64_t waitUs = periodNs ? periodNs / 2000ull : (500000ull / safeHz);
        if (waitUs < 500ull)
            waitUs = 500ull;
        if (waitUs > 16000ull)
            waitUs = 16000ull;
        fVBLDue = mach_absolute_time() + effPeriod / 2;
        return fVBL->setTimeoutUS(static_cast<UInt32>(waitUs));
    }
    uint64_t period;
    nanoseconds_to_absolutetime(1000000000ULL / safeHz, &period);
    fVBLDue = goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period);   // a submission mid-period keeps the phase
    return fVBL->wakeAtTime(fVBLDue);
}

bool NativeGopDisplay::vsyncClientsWanted() const
{
#if NATIVE_GOP_IOMFB_ABI == 2
    void *head = nullptr;
    memcpy(&head, reinterpret_cast<const uint8_t *>(this) + kVsyncClients, sizeof(head));
    return head != nullptr;
#else
    return false;
#endif
}

uint64_t NativeGopDisplay::effectivePeriodAbs() const
{
    const uint64_t calibrated = __atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_ACQUIRE);
    if (calibrated)
        return calibrated;
    const uint32_t curRefreshHz = __atomic_load_n(&fRefreshHz, __ATOMIC_ACQUIRE);
    uint64_t nominal = 0;
    nanoseconds_to_absolutetime(1000000000ULL / (curRefreshHz ? curRefreshHz : 60u), &nominal);
    return nominal;
}

void NativeGopDisplay::dispatchVsyncNotify(uint64_t edgeAbs, uint64_t periodAbs)
{
    if (!edgeAbs || !periodAbs)
        return;
    if (fPowerPublished && !fPowerPublishedOn)
        return;
    if (!vsyncClientsWanted())
        return;
    if (fLastVsyncNotifyAbs && (edgeAbs <= fLastVsyncNotifyAbs || edgeAbs - fLastVsyncNotifyAbs < (periodAbs * 3) / 4))
        return;
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t nowCont = get_current_absolute_time();
    const uint64_t sleepDelta = nowCont >= nowAbs ? nowCont - nowAbs : 0;
    const uint64_t edgeCont = edgeAbs + sleepDelta;
    if (!edgeCont)
        return;
    fLastVsyncNotifyAbs = edgeAbs;
#if NATIVE_GOP_IOMFB_ABI == 2
    iomfbSwapNotifyDispatch(this, edgeAbs, edgeCont, periodAbs);
#else
    (void)edgeCont;
#endif
}

bool NativeGopDisplay::swapNotDue(IOMFBSwapIORequest *swap) const
{
#if NATIVE_GOP_IOMFB_ABI == 2
    if (!swap || !fHwVsyncLive)
        return false;
    uint64_t requestedCont = 0, acceptedCont = 0;
    memcpy(&requestedCont, reinterpret_cast<const uint8_t *>(swap) + kSwapInfoA, sizeof(requestedCont));
    if (!requestedCont)
        return false;
    memcpy(&acceptedCont, reinterpret_cast<const uint8_t *>(swap) + kSwapAcceptedTime, sizeof(acceptedCont));
    const uint64_t calibrated = __atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_ACQUIRE);
    const uint64_t periodAbs = effectivePeriodAbs();
    if (!periodAbs)
        return false;
    uint64_t horizonAbs = 0;
    nanoseconds_to_absolutetime(1000000000ULL, &horizonAbs);
    const goprefresh::PresentQuery query{
        mach_absolute_time(),
        get_current_absolute_time(),
        __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE),
        periodAbs,
        horizonAbs,
        acceptedCont,
        calibrated != 0,
    };
    return !goprefresh::presentReady(goprefresh::evaluatePresent(requestedCont, query));
#else
    (void)swap;
    return false;
#endif
}

IOService *NativeGopDisplay::lookupDpuForVsync(bool allowThrottle)
{
    IOService *dpu = dpuService(!allowThrottle);
    return dpu ? dpu : __atomic_load_n(&fDpu, __ATOMIC_ACQUIRE);
}

void NativeGopDisplay::ensureDpuVsync()
{
    if (!fDpuVsyncSymbol || !fVsyncEvent)
        return;
    IOService *dpu = lookupDpuForVsync(!fDpuVsyncRegistered);
    if (!dpu)
        return;
    Sm8750DpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kSm8750DpuVsyncVersion;
    req.op = fDpuVsyncRegistered ? kSm8750DpuVsyncQuery : kSm8750DpuVsyncRegister;
    req.callback = fDpuVsyncRegistered ? nullptr : &NativeGopDisplay::vsyncIrqCallback;
    req.context = fDpuVsyncRegistered ? nullptr : this;
    if (dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
        if (!fDpuVsyncRegistered) {
            fDpuVsyncRegistered = true;
            GOPLOG("hardware vsync subscribed via Sm8750Dpu (irqLive %u)\n", req.irqLive);
        }
        fHwVsyncLive = req.irqLive != 0;
        if (req.timestampAbs && !__atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fVsyncAbs, req.timestampAbs, __ATOMIC_RELEASE);
            __atomic_store_n(&fVsyncSeq, req.seq, __ATOMIC_RELEASE);
        }
    }
}

void NativeGopDisplay::dpuVsyncActivity()
{
    if (!fDpuVsyncSymbol)
        return;
    IOService *dpu = lookupDpuForVsync(true);
    if (!dpu)
        return;
    Sm8750DpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kSm8750DpuVsyncVersion;
    req.op = kSm8750DpuVsyncActivity;
    req.idleFrames = 0;   // Sm8750Dpu's off delay
    if (dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess)
        fHwVsyncLive = req.irqLive != 0;
}

void NativeGopDisplay::dpuVsyncDisable()
{
    if (!fDpuVsyncSymbol)
        return;
    IOService *dpu = lookupDpuForVsync(false);
    if (!dpu)
        return;
    Sm8750DpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kSm8750DpuVsyncVersion;
    req.op = kSm8750DpuVsyncDisable;
    dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr);
}

void NativeGopDisplay::vsyncIrqCallback(void *context, uint64_t tsAbs, uint64_t seq)
{
    auto *self = static_cast<NativeGopDisplay *>(context);
    gopcompose::Entry entry(self->fEntries);
    if (!entry)
        return;
    const uint64_t prev = __atomic_load_n(&self->fVsyncAbs, __ATOMIC_RELAXED);
    uint32_t deltaUs = 0;
    if (prev && tsAbs > prev) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(tsAbs - prev, &ns);
        deltaUs = ns / 1000ull > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(ns / 1000ull);
    }
    __atomic_store_n(&self->fVsyncPrevAbs, prev, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fVsyncAbs, tsAbs, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fVsyncSeq, seq, __ATOMIC_RELEASE);
    BALDUR_TRACE(self->fTrace, kBaldurTraceVsync, static_cast<uint32_t>(seq), deltaUs, 3u);
    if (self->fVsyncEvent)
        self->fVsyncEvent->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::vsyncAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    gopcompose::Entry entry(display->fEntries);
    if (!entry)
        return;
    const uint64_t edgeAbs = __atomic_load_n(&display->fVsyncAbs, __ATOMIC_ACQUIRE);
    const uint64_t edgeSeq = __atomic_load_n(&display->fVsyncSeq, __ATOMIC_ACQUIRE);
    const uint32_t refreshGen = __atomic_load_n(&display->fRefreshModeGen, __ATOMIC_ACQUIRE);
    if (refreshGen != display->fSeenRefreshGen) {
        display->fSeenRefreshGen = refreshGen;
        display->fVBLDue = 0;
        display->fPeriodTracker.reset();
    }
    const uint32_t curRefreshHz = __atomic_load_n(&display->fRefreshHz, __ATOMIC_ACQUIRE);
    uint64_t nominalAbs = 0;
    nanoseconds_to_absolutetime(1000000000ULL / (curRefreshHz ? curRefreshHz : 60u), &nominalAbs);
    if (edgeAbs && display->fPeriodTracker.record(edgeAbs, nominalAbs))
        __atomic_store_n(&display->fCalibratedPeriodAbs, display->fPeriodTracker.periodAbs, __ATOMIC_RELEASE);
    display->dispatchVsyncNotify(edgeAbs, display->effectivePeriodAbs());
    display->recordVblankEdge(edgeAbs, edgeSeq);
    display->fTickRuns++;
    display->fHwVsyncTicks++;
    display->swap_begin_gated();
}

bool NativeGopDisplay::anySwapQueueActive() const
{
    auto *self = const_cast<NativeGopDisplay *>(this);
    return __atomic_load_n(&fInFlightCount, __ATOMIC_ACQUIRE) != 0 ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kCurrentSwap), __ATOMIC_ACQUIRE) != nullptr ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kSwapQueueFirst), __ATOMIC_ACQUIRE) != nullptr ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kFenceQueueFirst), __ATOMIC_ACQUIRE) != nullptr;
}

void NativeGopDisplay::wakeSwapWaiters()
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return;
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));
    IOLockUnlock(lock);
}

void NativeGopDisplay::stopSwapWaiters()
{
    fEntries.close();
    if (fSwapWaitLock) {
        IOLockFree(fSwapWaitLock);
        fSwapWaitLock = nullptr;
    }
}

// On the work loop, where the family's queues and its current slot hold still: with nothing queued, current or in flight and no
// submit between its timeline note and the family's queue, whatever the timeline still has outstanding finished unseen.
void NativeGopDisplay::reconcileIdle_gated()
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return;
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock || !fInFlight.empty() || at<IOMFBSwapIORequest *>(this, kCurrentSwap) || at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) ||
        at<IOMFBSwapIORequest *>(this, kFenceQueueFirst))
        return;
    IOLockLock(lock);
    if (fSubmittingSwaps == 0 && fSwapTimeline.outstandingCount) {
        fSwapTimeline.reconcileIdleQueue();
        thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));
    }
    IOLockUnlock(lock);
}

// The family completed or dropped swapID (notify_swap_done_gated, clean_queue_gated) or aborted it (abort_swap_gated).
void NativeGopDisplay::finishSwap(uint32_t swapID)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return;
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    uint64_t latchAbs = __atomic_load_n(&fLastLatchAbs, __ATOMIC_ACQUIRE);
    if (!latchAbs)
        latchAbs = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
    uint64_t latchNs = 0;
    if (latchAbs)
        absolutetime_to_nanoseconds(latchAbs, &latchNs);
    IOLockLock(lock);
    fSwapTimeline.noteFinished(swapID, latchNs);
    thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));
    IOLockUnlock(lock);
}

void NativeGopDisplay::recordVblankEdge(uint64_t edgeAbs, uint64_t hwSeq)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return;
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    uint64_t tsNs = 0;
    if (edgeAbs)
        absolutetime_to_nanoseconds(edgeAbs, &tsNs);
    IOLockLock(lock);
    fSwapTimeline.noteVblank(hwSeq, tsNs);
    thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));
    IOLockUnlock(lock);
}

IOReturn NativeGopDisplay::abort_swap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *head,
                                            IOMFBSwapCompletionState state)
{
    const uint32_t abortedID = swap ? at<uint32_t>(swap, kSwapID) : 0;
    const IOReturn ret = IOMobileFramebufferLegacy::abort_swap_gated(swap, head, state);
    finishSwap(abortedID);
    reconcileIdle_gated();
    return ret;
}

// The swap_wait contract is SwapChainTimeline.h's; the wait ends at a latch, a VBlank or a completion, or with kIOReturnTimeout at
// the caller's deadline.
IOReturn NativeGopDisplay::swap_wait(IOMobileFramebufferUserClient *, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return kIOReturnOffline;
    IOLock *const waitLock = fSwapWaitLock;
    if (!waitLock)
        return kIOReturnNotReady;
    const bool powerWait = gopswap::isPowerWaitOption(options);
    if ((options & gopswap::kSwapWaitNonBlocking) == 0)
        dpuVsyncActivity();

    IOReturn result = kIOReturnSuccess;
    bool unexpectedFailure = false;
    IOLockLock(waitLock);
    if (fSwapWaitStopping) {
        IOLockUnlock(waitLock);
        return kIOReturnOffline;
    }
    const uint64_t entryVblanks = fSwapTimeline.vblankCount;
    uint64_t deadlineAbs = 0;   // timeout 0: none, as the family
    if (timeout)
        clock_interval_to_deadline(timeout, kMillisecondScale, &deadlineAbs);
    for (;;) {
        if (fSwapWaitStopping) {
            result = kIOReturnOffline;
            break;
        }
        const bool powered = __atomic_load_n(&at<uint32_t>(this, kHardwarePowered), __ATOMIC_ACQUIRE) != 0;
        if (!powerWait && !powered && (__atomic_load_n(&at<uint8_t>(this, kHardwareStarted), __ATOMIC_ACQUIRE) & 1u)) {
            result = kIOReturnOffline;
            break;
        }
        const bool queueActive = anySwapQueueActive() || fSubmittingSwaps != 0;
        const bool deadlinePassed = deadlineAbs && mach_absolute_time() >= deadlineAbs;
        const gopswap::WaitDecision decision = fSwapTimeline.evaluate(swapID, options, timeout, entryVblanks, queueActive, deadlinePassed);
        if (powerWait) {
            const bool wantsPower = (options & gopswap::kSwapWaitModeMask) == gopswap::kSwapWaitPowerOn;
            if (powered == wantsPower) {
                result = kIOReturnSuccess;
                break;
            }
            if (options & gopswap::kSwapWaitNonBlocking) {
                result = kIOReturnBusy;
                break;
            }
            if (deadlinePassed) {
                result = kIOReturnTimeout;
                break;
            }
        }
        if (decision.verdict == gopswap::WaitVerdict::CompleteNow) {
            fWaitReleased++;
            result = kIOReturnSuccess;
            break;
        }
        if (decision.verdict == gopswap::WaitVerdict::NonBlockingBusy) {
            result = kIOReturnBusy;
            break;
        }
        if (decision.verdict == gopswap::WaitVerdict::TimedOut) {
            fWaitTimeouts++;
            result = kIOReturnTimeout;
            break;
        }
        // Armed under fSwapWaitLock, woken by a flip latch, a hardware VBlank or a completion. Without a deadline the state is looked
        // at again every 5 s, the family's own sleep slice (swap_wait_gated: clock_interval_to_deadline(5000, kMillisecondScale)).
        uint64_t sliceAbs = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &sliceAbs);
        const wait_result_t wr = assert_wait_deadline(reinterpret_cast<event_t>(&fSwapTimeline), THREAD_ABORTSAFE,
                                                      deadlineAbs && deadlineAbs < sliceAbs ? deadlineAbs : sliceAbs);
        IOLockUnlock(waitLock);
        wait_result_t blockRes = wr;
        if (wr == THREAD_WAITING)
            blockRes = thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(waitLock);
        if (fSwapWaitStopping) {
            result = kIOReturnOffline;
            break;
        }
        if (blockRes == THREAD_INTERRUPTED) {
            result = kIOReturnAborted;
            unexpectedFailure = true;
            break;
        }
    }
    IOLockUnlock(waitLock);

    const uint32_t lastDone = __atomic_load_n(&at<uint32_t>(this, kLastCompletedSwap), __ATOMIC_ACQUIRE);
    BALDUR_TRACE(fTrace, kBaldurTraceSwapWait, swapID, goprefresh::packSwapWaitB(result, result),
                goprefresh::packSwapWaitC(lastDone, options));
    if (unexpectedFailure && (++fWaitFailures <= 20 || fWaitFailures % 1000 == 0))
        GOPLOG("swap_wait(%u, 0x%x, %u) = 0x%x (%llu failures): last %u power %u/%u powered %u started 0x%x current %p queue %p\n",
              swapID, options, timeout, result, fWaitFailures, lastDone, at<uint32_t>(this, kSystemPowerState),
              at<uint32_t>(this, kAPIPowerState), __atomic_load_n(&at<uint32_t>(this, kHardwarePowered), __ATOMIC_ACQUIRE),
              at<uint8_t>(this, kHardwareStarted),
              at<IOMFBSwapIORequest *>(this, kCurrentSwap), at<IOMFBSwapIORequest *>(this, kSwapQueueFirst));
    return result;
}

IOReturn NativeGopDisplay::swap_start(unsigned int *swapID, IOUserClient *client)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return kIOReturnOffline;
    const IOReturn result = IOMobileFramebufferLegacy::swap_start(swapID, client);
    BALDUR_TRACE(fTrace, kBaldurTraceSwapStart, swapID ? *swapID : 0u, static_cast<uint32_t>(result),
                at<uint32_t>(this, kLastCompletedSwap));
    return result;
}

// Diagnostic: when each swap arrives. The family holds a swap until its surfaces' fences have passed (swap_apply_fences_gated), so
// submit -> programmed is how long the swap waited for its renderer.
IOReturn NativeGopDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return kIOReturnOffline;
    uint32_t recSwapID = 0;
    if (rec) {
        memcpy(&recSwapID, reinterpret_cast<const uint8_t *>(rec) + kRecSwapID, sizeof(recSwapID));
        fSubmitTime[recSwapID % 16] = mach_absolute_time();
        baldurTrace(fTrace, kBaldurTraceSwapSubmit, recSwapID);
    }
    uint32_t prevSubmitted = 0;
    bool prevHadSubmitted = false;
    IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (waitLock) {
        IOLockLock(waitLock);
        ++fSubmittingSwaps;
        prevSubmitted = fSwapTimeline.submittedSwapID;
        prevHadSubmitted = fSwapTimeline.hasSubmitted;
        if (recSwapID)
            fSwapTimeline.noteSubmit(recSwapID);
        IOLockUnlock(waitLock);
    }
    dpuVsyncActivity();
    if (rec && fBacklightCallout)
        swapBrightness(reinterpret_cast<const uint8_t *>(rec));
    const IOReturn ret = IOMobileFramebufferLegacy::swap_submit(rec, client, out);
    if (waitLock) {
        IOLockLock(waitLock);
        --fSubmittingSwaps;
        if (ret != kIOReturnSuccess && recSwapID)
            fSwapTimeline.rollbackSubmit(recSwapID, prevSubmitted, prevHadSubmitted);
        thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));
        IOLockUnlock(waitLock);
    }
    return ret;
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification. The copy worker orders the opt-in physical
// transition around the jobs it presents, outside this gate.
IOReturn NativeGopDisplay::do_power_state_change_gated()
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return kIOReturnOffline;
    bool on = at<uint32_t>(this, kSystemPowerState) && at<uint32_t>(this, kAPIPowerState);
    if (fExternalDp) {
        if (on == fDisplayOn)
            return kIOReturnSuccess;
        fDisplayOn = on;
        __atomic_store_n(&at<uint32_t>(this, kHardwarePowered), uint32_t(on), __ATOMIC_RELEASE);
        GOPLOG("external DP display %s (connected=%u)\n", on ? "on" : "off", fExtConnected ? 1u : 0u);
        wakeSwapWaiters();
        powerstate_notify(true, on);
        if (on && fExtConnected && (fVblStopped || fVblIdle))
            swap_begin_gated();
        return kIOReturnSuccess;
    }
    if (fDpuPanel) {
        if (!on) {
            publishDisplayPower(false);
            if (fBacklightCallout)
                backlightCallout(false);
        }
        IOLockLock(fCopyLock);
        fPanelSystem = at<uint32_t>(this, kSystemPowerState);
        fPanelAPI = at<uint32_t>(this, kAPIPowerState);
        if (fPanelPower.request(on))
            IOLockWakeup(fCopyLock, &fSlot, true);
        const bool publishOn = on && fPanelPower.canPresent();
        IOLockUnlock(fCopyLock);
        if (publishOn) {
            publishDisplayPower(true);
            if (fBacklightCallout)
                backlightCallout(true);
        }
    } else {
        publishDisplayPower(on);
        if (fBacklightCallout)
            backlightCallout(on);
    }
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    fDisplayOn = on;
    __atomic_store_n(&at<uint32_t>(this, kHardwarePowered), uint32_t(on), __ATOMIC_RELEASE);
    GOPLOG("display %s\n", on ? "on" : "off");
    wakeSwapWaiters();
    if (!on) {
        dpuVsyncDisable();
        fPeriodTracker.reset();
        __atomic_store_n(&fCalibratedPeriodAbs, 0ull, __ATOMIC_RELEASE);
        fLastVsyncNotifyAbs = 0;
    }
    // y12m merge (M4 + M5): with sm8750-dpu-panel=1 the copy worker hands the transition to Sm8750Dpu synchronously (setPanelPower,
    // M5a), and Sm8750Dpu replays Night Shift inside that wake; Night Shift alone keeps M4's notify from this gate
    if (!fDpuPanel && fDpuNightShift) {   // PCC replay only (Sm8750Dpu's thread)
        IOService *dpu = dpuService(true);
        if (dpu)
            dpu->callPlatformFunction("Sm8750DpuPanel", false, reinterpret_cast<void *>(uintptr_t(on)), nullptr, nullptr, nullptr);
        else
            GOPLOG("display %s: no Sm8750Dpu service (Night Shift needs sm8750-dpu>=1)\n", on ? "on" : "off");
    }
    powerstate_notify(true, on);
    if (on && !fDpuPanel && (fVblStopped || fVblIdle))
        swap_begin_gated();
    return kIOReturnSuccess;
}

// The Sm8750Dpu slice service, looked up at once (now) or at most once a second (the swap
// path), retained once found.
IOService *NativeGopDisplay::dpuService(bool now)
{
    IOService *found = __atomic_load_n(&fDpuSlices, __ATOMIC_ACQUIRE);
    if (found)
        return found;
    if (!now) {
        const uint64_t t = mach_absolute_time();
        if (t < fDpuSlicesLookupNext)
            return nullptr;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuSlicesLookupNext = t + second;
    }
    OSDictionary *match = IOService::serviceMatching("Sm8750Dpu");
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!dpu)
        return nullptr;
    if (!__atomic_compare_exchange_n(&fDpuSlices, &found, dpu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   // another caller was first
        dpu->release();
        return found;
    }
    GOPLOG("Sm8750Dpu service found: %s\n", dpu->getName());
    return dpu;
}

// Who puts the panel to sleep: Sm8750Dpu where it runs, else baldur's own service, which answers the same call.
IOService *NativeGopDisplay::panelService()
{
    if (IOService *dpu = dpuService(true))
        return dpu;
    if (!fBaldurPanel) {
        OSDictionary *match = IOService::serviceMatching("BaldurPanel");
        fBaldurPanel = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
    }
    return fBaldurPanel;
}

// Every call: "sm8750-display-power" (Sm8750Policy, BaldurBacklight, BaldurKeyboard read it), and on a change of it a property-change
// message to the interested clients. Their handlers run here, inside the framebuffer's gated power change: they only record it.
void NativeGopDisplay::publishDisplayPower(bool on)
{
    setProperty("sm8750-display-power", on);
    if (fPowerPublished && on == fPowerPublishedOn)
        return;
    fPowerPublished = true;
    fPowerPublishedOn = on;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("sm8750-display-power"));
}

// The double as signed 16.16 with integer operations only (kernel code; the same as BaldurBacklight's nitsFixedFromDouble, whose
// host test covers it): 0 for a negative, zero, NaN or infinite value, saturated at INT32_MAX.
static inline int32_t swapNitsFixed(uint64_t bits)
{
    const uint32_t exponent = uint32_t(bits >> 52) & 0x7ffu;
    if ((bits >> 63) || exponent == 0 || exponent == 0x7ffu)
        return 0;
    const uint64_t mantissa = (bits & ((uint64_t(1) << 52) - 1)) | (uint64_t(1) << 52);
    const int shift = int(exponent) - 1075 + 16;
    if (shift >= 0)
        return shift > 10 ? INT32_MAX : (mantissa << shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa << shift);
    return shift <= -64 ? 0 : (mantissa >> -shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa >> -shift);
}

// 2026-11-21: a swap that carries WindowServer's brightness (CoreBrightness's slider, keys and ramps) hands the nits, as 16.16,
// to BaldurBacklight, which clamps, tells the user's moves from the ramps and applies them (BRIGHTNESS-SLIDER.md).
void NativeGopDisplay::swapBrightness(const uint8_t *rec)
{
    if (!kRecBrightnessKnown || !(rec[kRecBrightnessSet] & 1))
        return;
    uint64_t bits = 0;
    memcpy(&bits, rec + kRecBrightnessNits, sizeof bits);
    const bool zero = (bits << 1) == 0;
    if (!zero && ((bits >> 63) || ((bits >> 52) & 0x7ffu) == 0x7ffu))
        return;
    const int32_t decoded = swapNitsFixed(bits);
    const int32_t fixed = !zero && !decoded ? 1 : decoded;
    if (fixed == fSwapNitsLast)
        return;
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching("BaldurBacklight");
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight)
            return;
        fBacklight = backlight;
    }
    const IOReturn r = fBacklight->callPlatformFunction("BaldurBacklightNits", false, reinterpret_cast<void *>(uintptr_t(uint32_t(fixed))),
                                                        nullptr, nullptr, nullptr);
    if (r == kIOReturnSuccess) {
        fSwapNitsLast = fixed;
        setProperty("baldur-swap-brightness-nits-16.16", uint64_t(uint32_t(fixed)), 32);
        setProperty("baldur-swap-brightness-count", uint64_t(++fSwapNitsSent), 32);
    }
    if (r == kIOReturnSuccess && (fSwapNitsSent <= 8 || fSwapNitsSent % 64 == 0))
        GOPLOG("Sm8750SwapBrightnessV1 swap brightness 16.16 %d to BaldurBacklight: %#x (%u sent)\n", fixed, r, fSwapNitsSent);
}

// baldur-backlight=2: every call, with both power states as they are (BaldurBacklight logs their raw values, so an intermediate state
// WindowServer might use for dimming shows up), only records a request there: nothing waits for the backlight's I2C.
void NativeGopDisplay::backlightCallout(bool on)
{
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching("BaldurBacklight");
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight) {
            GOPLOG("display %s: no BaldurBacklight service yet (it reads sm8750-display-power when it starts)\n",
                  on ? "on" : "off");
            return;
        }
        fBacklight = backlight;
    }
    const uintptr_t system = at<uint32_t>(this, kSystemPowerState), api = at<uint32_t>(this, kAPIPowerState);
    fBacklight->callPlatformFunction("BaldurBacklightDisplay", false, reinterpret_cast<void *>(uintptr_t(on)),
                                     reinterpret_cast<void *>(system), reinterpret_cast<void *>(api), nullptr);
}

// The copy worker drains the in-flight job before it gets here. On wake the
// work loop publishes display power and allows the backlight to light again.
void NativeGopDisplay::setPanelPower(bool on, uintptr_t system, uintptr_t api)
{
    void *const enable = reinterpret_cast<void *>(uintptr_t(on));
    if (on) {
        if (fPanelNeedsWake) {
            fPanelNeedsWake = false;
            IOService *dpu = panelService();
            const IOReturn result = dpu ? dpu->callPlatformFunction("Sm8750DpuPanel", false, enable, nullptr, nullptr, nullptr)
                                        : kIOReturnNotReady;
            if (result != kIOReturnSuccess) {
                fPanelBacklightOnly = true;
                GOPLOG("panel wake failed (%#x), using backlight-only power for this boot\n", result);
            }
        } else if (fDpuNightShift) {
            // Backlight-only wake still needs the PCC replay.
            nightShiftCall("Sm8750DpuNightShiftModeSet");
        }
        if (fPanelTouch)
            fPanelTouch->callPlatformFunction(baldurtouch::kFunctionPanel, false, enable, nullptr, nullptr, nullptr);
        OSSafeReleaseNULL(fPanelTouch);
        return;
    }

    if (fPanelBacklightOnly)
        return;   // the display gate has already queued the backlight blank
    IOService *dpu = panelService();
    IOService *backlight = baldurbacklight::service();
    if (!dpu || !backlight || !fBacklightCallout || backlight->callPlatformFunction(
            baldurbacklight::kFunctionDisplay, false, nullptr, reinterpret_cast<void *>(system), reinterpret_cast<void *>(api),
            this) != kIOReturnSuccess) {
        GOPLOG("panel sleep refused: DPU service or confirmed backlight blank unavailable\n");
        return;
    }
    if (fPanelWantsTouch) {
        if (!fPanelTouch) {
            OSDictionary *match = IOService::serviceMatching(baldurtouch::kServiceClass);
            fPanelTouch = match ? IOService::copyMatchingService(match) : nullptr;
            OSSafeReleaseNULL(match);
        }
        if (!fPanelTouch || fPanelTouch->callPlatformFunction(baldurtouch::kFunctionPanel, false, nullptr, nullptr, nullptr,
                                                            nullptr) != kIOReturnSuccess) {
            GOPLOG("panel sleep refused: touch SPI did not park\n");
            return;
        }
    }
    const IOReturn result = dpu->callPlatformFunction("Sm8750DpuPanel", false, nullptr, nullptr, nullptr, nullptr);
    if (result == kIOReturnTimeout)
        fPanelBacklightOnly = true;
    // A refusal after DCS started still needs the wake call to check whether the panel recovered.
    fPanelNeedsWake |= result == kIOReturnSuccess || result == kIOReturnIOError;
    if (result != kIOReturnSuccess && result != kIOReturnNotReady)
        GOPLOG("panel sleep refused by Sm8750Dpu (%#x)\n", result);
}

// AppleParavirtDisplay::program_hardware_gated (its slot 473): show the swap, then complete it. Every layer the swap hands over goes into
// the composition (GopCompose.h, since 2026-11-12): layer 0 the frame at (0, 0), layer 1 WindowServer's cursor at its origin (it swaps
// the cursor as a layer of its own, also alone: 'swap layers 0x2: 1: 128x128'), layers 2 and 3 only logged (no position is known for
// them; none was seen with a surface). The swap completes at once, unless the copy thread is reading a surface it takes off the screen
// (native-gop-display-defer=1), in flip mode until its own job is done, or swaps programmed before it still wait: then it waits in
// fInFlight and jobDoneAction completes it.
void NativeGopDisplay::program_hardware_gated()
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    uint64_t &submitted = fSubmitTime[swapID % 16];
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        submitted = 0;
        fFenceWaits++;
        fFenceWaitNs += waited;
        if (waited > fFenceWaitMaxNs)
            fFenceWaitMaxNs = waited;
    }
    gopcompose::SwapLayers layers;
    layers.mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1);
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++)
        layers.surface[layer] = (layers.mask >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
    if (layers.mask & 2) {   // unaligned words
        memcpy(&layers.x1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1X, sizeof(layers.x1));
        memcpy(&layers.y1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1Y, sizeof(layers.y1));
    }
    if ((layers.mask & 1) && layers.surface[0]) {
        int32_t src[4], dst[4];
        memcpy(src, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect, sizeof(src));
        memcpy(dst, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect, sizeof(dst));
        layers.geometry = {{src[0], src[1], src[2], src[3]}, {dst[0], dst[1], dst[2], dst[3]}};
    }
    fSequence.next(swapID);
    if ((layers.mask & 1) && layers.surface[0]) {   // a new frame: what of it changed, if the swap says (unaligned words)
        uint32_t dirty[4];
        memcpy(dirty, reinterpret_cast<const uint8_t *>(swap) + kSwapDirtyRegion, sizeof(dirty));
        const bool valid = at<uint8_t>(swap, kSwapDirtyValid) & 1;
        layers.dirty = gopcompose::dirtyRegion(valid, dirty, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
        fPeriodFrames++;
        if (layers.dirty.known) {
            fDirtyFrames++;
            fDirtyFramesAll++;
        }
        // Another size, format or row length than the frame before (a display mode change): its region is about another picture.
        IOSurface *frame = static_cast<IOSurface *>(const_cast<void *>(layers.surface[0]));
        const uint64_t shape = (ioSurfaceWidth(frame) & 0xffff) << 48 | (ioSurfaceHeight(frame) & 0xffff) << 32 |
                               uint64_t(ioSurfacePixelFormat(frame) ^ uint32_t(ioSurfaceBytesPerRow(frame)));
        if (shape != fLastShape && fFrames && layers.dirty.known) {
            layers.dirty.known = false;
            if (++fShapeChanges <= 4)
                GOPLOG("damage: swap %u's frame is a %llux%llu surface of another shape than the last one: composed whole\n", swapID,
                       ioSurfaceWidth(frame), ioSurfaceHeight(frame));
        }
        fLastShape = shape;
        // A swap that never reached this driver since the last frame (dropped, aborted, cancelled) took its change along: whole.
        if (fSequence.takeGap() && layers.dirty.known && fFrames) {
            layers.dirty.known = false;
            if (++fSwapGaps <= 4 || fSwapGaps % 100 == 0)
                GOPLOG("damage: swap %u does not follow the last one programmed (%llu such gaps): its frame is composed whole\n", swapID,
                       fSwapGaps);
        }
        // The first regions, with the layer's own rectangles beside them (what WindowServer means by them is read from these lines).
        if (fDamageMode && (valid || fDirtyLogs < 2) && fDirtyLogs < 12) {
            fDirtyLogs++;
            uint32_t source[4], dest[4];
            memcpy(source, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect, sizeof(source));
            memcpy(dest, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect, sizeof(dest));
            GOPLOG("dirty region of swap %u: valid %u words %u %u %u %u -> %s %d,%d %dx%d; layer 0 source %u,%u %ux%u dest %u,%u %ux%u\n",
                   swapID, valid ? 1u : 0u, dirty[0], dirty[1], dirty[2], dirty[3],
                   layers.dirty.known ? (layers.dirty.rect.empty() ? "nothing changed:" : "rect") : "none (the frame is composed whole):",
                   layers.dirty.rect.x, layers.dirty.rect.y, layers.dirty.rect.w, layers.dirty.rect.h, source[0], source[1], source[2],
                   source[3], dest[0], dest[1], dest[2], dest[3]);
        }
        if (fDamageMode && fFrames == 99 && !fDirtyFramesAll)
            GOPLOG("damage: none of WindowServer's first 100 frames named a dirty region: every frame is composed whole\n");
    }
    noteLayers(layers, swapID);
    if (!fCursorMode) {   // native-gop-display-cursor=0: layer 1 is neither drawn nor held
        layers.mask &= ~2u;
        layers.surface[1] = nullptr;
    }
    DisplayHoldSnapshot holdSnap{};
    const bool hasHold = gpuHoldSnapshot(&holdSnap) && holdSnap.watermark != 0;
    uint32_t fence = 0, retired = 0;
    const bool fenced = gpuFence(&fence, &retired);
    gopcompose::LayerChange change;
    const void *provider = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    const gopcompose::GpuDependency dependency{provider, hasHold ? holdSnap.watermark : 0, fence, fenced,
                                               provider && !hasHold && !fenced};
    Job job = fPipe.swapJob(layers, fenced, fence, fFlipMode, &change, dependency);
    baldurTrace(fTrace, kBaldurTraceSwapProgram, swapID, fenced ? fence : 0, uint32_t(job.content));
    if (fenced && job.kind != Job::kNone && static_cast<int32_t>(retired - fence) < 0)
        armGpuFenceDeadline(fence);
    for (const void *taken : change.taken)   // the layers' own references
        if (taken)
            reinterpret_cast<const OSObject *>(taken)->retain();
    if (change.base) {
        if (!fFrames++) {   // WindowServer's first frame: the verbose boot console stops drawing over the framebuffer
            if (!fExternalDp)
                PE_initialize_console(nullptr, kPEDisableScreen);
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            fFirstFrameMs = ns / 1000000ull;
            GOPLOG("%sfirst frame (swap %u)%s (at %llu ms)\n", fExternalDp ? "external DP: " : "", swapID,
                   fExternalDp ? "" : "; boot console released from the screen", fFirstFrameMs);
        }
        setProperty("frames-selected", fFrames, 64); // Selection only; presentation is counted by runJob.
        uint64_t now = mach_absolute_time(), second = 0;
        fLastFrameTime = now;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
    }
    // The job and the completion rule in one step under the lock: the copy thread cannot take a job that reads a surface this swap
    // releases between the check and the offer (the offer merges such a job into this one, which reads only what stays on screen).
    retainJob(job);
    IOLockLock(fCopyLock);
    const gopcompose::Admission admission = gopcompose::admitSwap(fSlot, fBusy, job, change, fExternalDp && fDefer == gopcompose::kDeferNever ? gopcompose::kDeferWhenRead : fDefer);
    const uint64_t waitSerial = admission.waitSerial > fInFlight.lastSerial() ? admission.waitSerial : fInFlight.lastSerial();
    const bool wait = !fInFlight.empty() || (waitSerial && fCompletion.done < waitSerial);
    if (wait && fInFlight.empty())
        fWaitSerial = waitSerial;
    if (wait && admission.abortBusy)   // the refresh in the way stops at its next row
        __atomic_store_n(&fAbortSerial, fBusy.serial, __ATOMIC_RELEASE);
    if (admission.hadJob) {
        if (admission.offer == gopcompose::Offer::Taken)
            fCopyRequestTime = mach_absolute_time();
        IOLockWakeup(fCopyLock, &fSlot, true);
    }
    IOLockUnlock(fCopyLock);
    if (admission.hadJob && admission.offer == gopcompose::Offer::Merged) {
        if (!admission.displaced.refresh)
            fCopiesSkipped++;   // a swap's job the copy thread had no time for: this newer state replaces it
        releaseJob(admission.displaced);
    }
    for (const void *released : change.released)   // still held by any job that reads them
        if (released)
            reinterpret_cast<const OSObject *>(released)->release();
    if (wait) {
        fInFlight.push({swap, swapID, waitSerial, mach_absolute_time()});
        __atomic_store_n(&fInFlightCount, fInFlight.count, __ATOMIC_RELEASE);
        fPipe.pending = true;
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = nullptr;
        return;
    }
    swap_complete_gated();
}

void NativeGopDisplay::setFlippedSurface(IOSurface *surface, const gopcompose::BaseGeometry &geometry)
{
    if (surface)
        reinterpret_cast<OSObject *>(surface)->retain();
    if (fFlippedSurface)
        reinterpret_cast<OSObject *>(fFlippedSurface)->release();
    fFlippedSurface = surface;
    fFlippedGeometry = surface ? geometry : gopcompose::BaseGeometry{};
}

// Sm8750Dpu's "Sm8750DpuFlip" (the copy thread only): surface on the panel, or with nullptr the boot framebuffer back. True once the
// hardware latched it. Sm8750Dpu's service is looked up once a second until found (it registers only with sm8750-dpu=2).
bool NativeGopDisplay::dpuFlip(IOSurface *surface, Sm8750DpuFlipRequest *request, bool producerComplete,
                               const gopcompose::BaseGeometry *geometry, bool keepBase,
                               IOSurface *cursorSurface, const gopcompose::Overlay *cursorOverlay,
                               const Rect *cursorOnPanel)
{
    if (!fDpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fDpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching(kSm8750DpuServiceClass);
        IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!dpu)
            return false;
        fDpu = dpu;
        GOPLOG("flips through %s: a 'BGRA' swap is shown by the DPU itself, the others are copied\n", dpu->getName());
    }
    *request = {};
    request->size = sizeof(*request);
    request->version = kSm8750DpuFlipVersion;
    request->keepBase = keepBase ? 1u : 0u;
    bool normalized = false;
    if (!keepBase && surface) {
        const uint32_t format = ioSurfacePixelFormat(surface), planes = ioSurfacePlaneCount(surface);
        // plane 0 is read only for an '&BGA' surface that has one (no plane accessor with a plane count of 0)
        const bool planar = format == gopcompose::kFormatBGRALossless && planes >= 1;
        const gopcompose::FlipLayout layout = gopcompose::flipLayout(
            format, planes, ioSurfaceBaseOffset(surface), ioSurfaceBytesPerRow(surface), planar ? ioSurfacePlaneOffset(surface, 0) : 0,
            planar ? ioSurfacePlaneBytesPerRow(surface, 0) : 0, planar ? ioSurfacePlaneBytesPerElement(surface, 0) : 0,
            __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0);
        normalized = format == gopcompose::kFormatBGRALossless && layout.format == gopcompose::kFormatBGRA;
        request->surface = surface;
        request->memory = ioSurfaceMemory(surface);
        request->offset = layout.offset;
        request->rowBytes = layout.rowBytes;
        request->width = ioSurfaceWidth(surface);
        request->height = ioSurfaceHeight(surface);
        if (geometry) {
            request->sourceX = geometry->source.x;
            request->sourceY = geometry->source.y;
            request->sourceWidth = geometry->source.w;
            request->sourceHeight = geometry->source.h;
        }
        request->format = layout.format;
        request->planes = planes;
        request->copyUs = fCopies ? static_cast<uint32_t>(fCopyNs / fCopies / 1000) : 0;
        if (normalized && !fLosslessLayoutLogged) {
            fLosslessLayoutLogged = true;
            GOPLOG("flip '&BGA': plane 0 offset %llu row %llu, 4-byte pixels -> 'BGRA' request (linear; no decode, no copy)\n",
                  request->offset, request->rowBytes);
        }
    }
    if (!keepBase && !surface) {
        request->cursor.op = kSm8750DpuCursorHide;
    } else if (fHwCursor && cursorSurface && cursorOverlay && cursorOverlay->visible && cursorOnPanel && !cursorOnPanel->empty()) {
        request->cursor.op = kSm8750DpuCursorShow;
        request->cursor.surface = cursorSurface;
        request->cursor.memory = ioSurfaceMemory(cursorSurface);
        request->cursor.offset = ioSurfaceBaseOffset(cursorSurface);
        request->cursor.rowBytes = ioSurfaceBytesPerRow(cursorSurface);
        request->cursor.width = ioSurfaceWidth(cursorSurface);
        request->cursor.height = ioSurfaceHeight(cursorSurface);
        request->cursor.format = ioSurfacePixelFormat(cursorSurface);
        request->cursor.panelX = cursorOverlay->x;
        request->cursor.panelY = cursorOverlay->y;
        request->cursor.glyphX = cursorOverlay->glyph.x;
        request->cursor.glyphY = cursorOverlay->glyph.y;
        request->cursor.glyphW = cursorOverlay->glyph.w;
        request->cursor.glyphH = cursorOverlay->glyph.h;
    } else if (fHwCursor) {
        request->cursor.op = kSm8750DpuCursorHide;
    }
    void *handoff = producerComplete ? reinterpret_cast<void *>(kSm8750DpuFlipProducerComplete) : nullptr;
    if (fDpu->callPlatformFunction(fDpuFlipSymbol, false, request, handoff, nullptr, nullptr) != kIOReturnSuccess)
        return false;
    static unsigned refusals;
    if ((surface || keepBase) && request->result != kSm8750DpuFlipShown && refusals++ < 8)
        GOPLOG("flip refused (%s): %llux%llu row %llu format %#x%s%s; copied\n", sm8750DpuFlipResultName(request->result),
              request->width, request->height, request->rowBytes, request->format, normalized ? " (from '&BGA' plane 0)" : "",
              keepBase ? " (cursor-only)" : "");
    if (normalized && request->result == kSm8750DpuFlipShown)
        fLosslessFlips++;
    return request->result == kSm8750DpuFlipShown;
}

// On the work loop: a job swaps wait for is done (their read of the surfaces they take off the screen is over; in flip mode their state
// is on the panel), or the panel woke. The swaps it covers complete in the order they were programmed, then the queue is taken again.
void NativeGopDisplay::jobDoneAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    gopcompose::Entry entry(display->fEntries);
    if (!entry)
        return;
    IOLockLock(display->fCopyLock);
    const bool wake = display->fPanelPower.wakeComplete;
    display->fPanelPower.wakeComplete = false;
    IOLockUnlock(display->fCopyLock);
    if (wake) {
        display->publishDisplayPower(true);
        if (display->fBacklightCallout)
            display->backlightCallout(true);
    }
    if (display->completeInFlight() || wake)
        display->swap_begin_gated();
}

bool NativeGopDisplay::completeInFlight()
{
    bool completed = false;
    for (;;) {
        IOLockLock(fCopyLock);
        const uint64_t done = fCompletion.done;
        IOLockUnlock(fCopyLock);
        decltype(fInFlight)::Entry e;
        if (!fInFlight.popDone(done, &e))
            break;
        completed = true;
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - e.start, &waited);
        fDeferred++;
        fDeferNs += waited;
        if (waited > fDeferMaxNs)
            fDeferMaxNs = waited;
        fPendingRelbufAbs = __atomic_load_n(&fLastLatchAbs, __ATOMIC_ACQUIRE);
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = e.swap;
        swap_complete_gated();
        fPendingRelbufAbs = 0;
        IOLockLock(fCopyLock);
        fWaitSerial = fInFlight.empty() ? 0 : fInFlight.front().serial;
        IOLockUnlock(fCopyLock);
    }
    __atomic_store_n(&fInFlightCount, fInFlight.count, __ATOMIC_RELEASE);
    if (completed && fInFlight.empty())
        fPipe.swapDone(__atomic_load_n(&fLastFlipped, __ATOMIC_ACQUIRE));
    return completed;
}

void NativeGopDisplay::retainJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->retain();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->retain();
}

void NativeGopDisplay::releaseJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->release();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->release();
}

// A refresh job (the work loop): dropped when a swap's job waits (that one draws a newer state anyway).
void NativeGopDisplay::queueRefresh(const Job &job)
{
    retainJob(job);
    Job displaced;
    IOLockLock(fCopyLock);
    const gopcompose::Offer result = gopcompose::offer(fSlot, job, &displaced);
    if (result == gopcompose::Offer::Taken)
        fCopyRequestTime = mach_absolute_time();
    if (result != gopcompose::Offer::Dropped)
        IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    if (result == gopcompose::Offer::Dropped)
        releaseJob(job);
    else if (result == gopcompose::Offer::Merged)
        releaseJob(displaced);
}

static void fourcc(uint32_t format, char code[5])
{
    for (unsigned i = 0; i < 4; i++) {
        const char c = static_cast<char>(format >> (24 - 8 * i));
        code[i] = c >= 32 && c < 127 ? c : '?';
    }
    code[4] = 0;
}

// Each new combination of layers and each new kind of layer (its index, size and format, or off), once a boot (the first kLayerKinds).
void NativeGopDisplay::noteLayers(const gopcompose::SwapLayers &swap, uint32_t swapID)
{
    if (!(fMasksSeen >> swap.mask & 1)) {
        fMasksSeen |= 1u << swap.mask;
        GOPLOG("swap layers %#x first seen (swap %u)\n", swap.mask, swapID);
    }
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        if (!(swap.mask >> layer & 1))
            continue;
        IOSurface *surface = static_cast<IOSurface *>(const_cast<void *>(swap.surface[layer]));
        LayerKind kind = {layer, 0, 0, 0, !surface};
        if (surface) {
            kind.width = static_cast<uint32_t>(ioSurfaceWidth(surface));
            kind.height = static_cast<uint32_t>(ioSurfaceHeight(surface));
            kind.format = ioSurfacePixelFormat(surface);
        }
        bool seen = false;
        for (unsigned i = 0; i < fKindCount && i < kLayerKinds && !seen; i++)
            seen = fKinds[i].layer == kind.layer && fKinds[i].off == kind.off && fKinds[i].width == kind.width &&
                   fKinds[i].height == kind.height && fKinds[i].format == kind.format;
        if (seen)
            continue;
        if (fKindCount >= kLayerKinds) {
            if (fKindCount++ == kLayerKinds)
                GOPLOG("more than %u kinds of layers: the others are not logged\n", kLayerKinds);
            continue;
        }
        fKinds[fKindCount++] = kind;
        char code[5];
        fourcc(kind.format, code);
        if (kind.off)
            GOPLOG("layer %u off (swap %u)%s\n", layer, swapID,
                   layer == 0 ? ": no frame, the panel shows black (the cursor still drawn)" : layer == 1 ? ": the cursor hidden" : "");
        else if (layer == 0)
            GOPLOG("layer 0: %ux%u '%s' (swap %u): the frame, composed at (0, 0)\n", kind.width, kind.height, code, swapID);
        else if (layer == 1)
            GOPLOG("layer 1: %ux%u '%s' at (%d, %d) (swap %u): the cursor, %s\n", kind.width, kind.height, code, swap.x1, swap.y1, swapID,
                   !fCursorMode ? "not drawn (native-gop-display-cursor=0)"
                   : kind.format != gopcompose::kFormatBGRA ? "not drawn (only 'BGRA' is blended)"
                                                            : "blended over the frame at that origin (premultiplied alpha)");
        else
            GOPLOG("layer %u: %ux%u '%s' (swap %u): not composed (no position is known for layers 2 and 3)\n", layer, kind.width,
                   kind.height, code, swapID);
    }
}

// Layer 1's geometry for a job (the copy thread): its glyph rectangle (IOSurface's origin and extents; the whole surface with
// native-gop-display-cursor=2 or when the words are not consistent) with the surface's pixel (0, 0) at the layer's origin. False: not
// drawn (none, the cursor off, not 'BGRA').
bool NativeGopDisplay::overlayOf(IOSurface *surface, int32_t x, int32_t y, gopcompose::Overlay *o)
{
    *o = gopcompose::Overlay();
    if (!surface || !fCursorMode)
        return false;
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    if (ioSurfacePixelFormat(surface) != gopcompose::kFormatBGRA || !width || !height || width > 16384 || height > 16384)
        return false;
    IOSurfaceOriginAndExtents extents = {};
    if (fCursorMode == 1)
        extents = ioSurfaceOriginAndExtents(surface);
    o->visible = true;
    o->x = x;
    o->y = y;
    o->glyph = gopcompose::glyphRect(uint32_t(width), uint32_t(height), fCursorMode == 1 ? extents.words : nullptr);
    gopcompose::hotSpot(extents.words, &o->hotX, &o->hotY);
    if ((width != fGlyphW || height != fGlyphH || !(o->glyph == fGlyphLogged)) && fCursorLogs < 8) {   // the first few shapes
        fCursorLogs++;
        fGlyphW = uint32_t(width);
        fGlyphH = uint32_t(height);
        fGlyphLogged = o->glyph;
        GOPLOG("cursor: surface %llux%llu, glyph %d,%d %dx%d, hot spot (%d, %d) (origin-and-extents words %u %u %u %u %u %u); its "
               "pixel (0, 0) at (%d, %d) on the panel\n", width, height, o->glyph.x, o->glyph.y, o->glyph.w, o->glyph.h, o->hotX, o->hotY,
               extents.words[0], extents.words[1], extents.words[2], extents.words[3], extents.words[4], extents.words[5], x, y);
    }
    return true;
}

// One job on the copy thread, after its fence wait: whether it is drawn at all (GopCompose.h verdict: never a frame the GPU has not
// finished), the plan of what the panel shows (planJob), then a flip, a composition, or both (a refused flip is composed and the boot
// framebuffer put back).
void NativeGopDisplay::runJob(const Job &job, bool retired, bool covered, bool *flipped)
{
    *flipped = false;
    if (job.kind == Job::kFull && !job.refresh)
        fFrameCovered = covered;
    switch (retired ? gopcompose::verdict(job, true, fRefreshPolicy, fFrameCovered, true)
                    : gopcompose::Verdict::Unfinished) {
    case gopcompose::Verdict::NotNeeded:
        fRefreshSkipped++;   // the GPU had finished the frame before its copy read it; the last refresh still runs
        return;
    case gopcompose::Verdict::Unfinished: { // the previous composition stays on the panel; the ticks retry (swap_begin_gated)
        ++fUnfinishedTotal;
        setProperty("frames-unfinished", fUnfinishedTotal, 64);
        bool bootBack = false, preserved = false;
        if (!job.refresh) {
            fPanel.current = false;   // the next job composes the whole panel
            fUnfinishedJobs++;
            const Rect whole = gopcompose::panelRect(uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
            const gopcompose::UnfinishedBootBack fallback =
                gopcompose::unfinishedBootBack(fPanel, job.refresh, fFlippedSurface, fFlippedGeometry, whole);
            bootBack = fallback.bootBack;
            if (fallback.bootBack) {  // flip mode: the swap completes, so the surface the DPU scans must not stay on the panel
                if (fallback.preserve)
                    compose(fallback.plan, fallback.job, fFlippedSurface, nullptr, gopcompose::Overlay{}, Rect{}, &preserved);
                Sm8750DpuFlipRequest request;
                dpuFlip(nullptr, &request);
                setFlippedSurface(nullptr, {});
                fPanel.flipped = false;
                fPanel.cursor = Rect();
                GOPLOG("flip mode: the boot framebuffer (%s) is back until the GPU finishes the frame\n",
                       preserved ? "last flipped frame copied" : "an older frame");
            }
            static unsigned undrawn;
            if (++undrawn <= 8 || undrawn % 100 == 0)
                GOPLOG("the fence of %s did not retire (fence %u: %s): not copied, the previous frame stays; retried at the next "
                       "ticks (%u so far)\n", job.kind == Job::kFull ? "a frame" : "the frame under a cursor move", job.fence,
                       gopfence::name(fLastFence), undrawn);
        }
        baldurTrace(fTrace, kBaldurTraceUnfinished, uint32_t(job.content), job.fence,
                   (job.refresh ? 1u : 0u) | (bootBack ? 2u : 0u) | (preserved ? 4u : 0u) |
                   (uint32_t(fUnfinishedTotal) << 8));
        __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
        return;
    }
    case gopcompose::Verdict::Draw:
        break;
    }
    IOSurface *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    IOSurface *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay o;
    overlayOf(cursor, job.x1, job.y1, &o);
    const uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    const Rect onPanel = gopcompose::overlayOnPanel(o, width, height), whole = gopcompose::panelRect(width, height);
    const auto geometry = base ? gopscale::resolve(job.geometry, uint32_t(ioSurfaceWidth(base)), uint32_t(ioSurfaceHeight(base)), width, height)
                               : gopcompose::BaseGeometry{};
    const bool scaled = base && !gopscale::identity(geometry, uint32_t(ioSurfaceWidth(base)), uint32_t(ioSurfaceHeight(base)), width, height);
    // Damage (§5c): only for a frame the GPU's fence covered (a refresh: the frame on screen was), never once an audit failed, and not
    // when the periodic whole composition is due.
    const uint64_t jobStart = mach_absolute_time();
    bool fullDue = false;
    if (fDamageFullS && fLastFullCompose) {
        uint64_t period = 0;
        nanoseconds_to_absolutetime(uint64_t(fDamageFullS) * 1000000000ull, &period);
        fullDue = jobStart - fLastFullCompose >= period;
    }
    const bool frameCovered = job.refresh ? fFrameCovered : covered;
    gopcompose::Plan plan = gopscale::plan(fPanel, job, geometry, onPanel, whole, scaled, fFlipMode,
                                           __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE),
                                           gopcompose::damageAllowed(fDamageMode && !fDamageAuditOff, frameCovered, fullDue),
                                           fHwCursor);
    Sm8750DpuFlipRequest request{};
    bool copied = false, latched = false;
    if (plan.tryFlip) {
        baldurTrace(fTrace, kBaldurTraceFlipRequest, uint32_t(job.content));
        const bool flipOk = dpuFlip(plan.cursorOnlyFlip ? nullptr : base, &request, frameCovered,
                                    (!plan.cursorOnlyFlip && scaled) ? &geometry : nullptr,
                                    plan.cursorOnlyFlip, cursor, &o, &onPanel);
        baldurTrace(fTrace, kBaldurTraceFlipDone, uint32_t(job.content), request.result | (request.latched ? 1u << 16 : 0u),
                   request.latchUs);
        if (flipOk) {
            *flipped = true;
            latched = request.latched != 0;
            fFlips++;
            if (!plan.cursorOnlyFlip) {
                setFlippedSurface(base, geometry);
                if (scaled)
                    setProperty("frames-dpu-scaled", ++fHardwareScaledFrames, 64);
            } else {
                fCursorJobs++;
            }
        } else if (scaled && !plan.cursorOnlyFlip) {
            setProperty("hardware-scale-refusals", ++fHardwareScaleRefusals, 64);
        }
    }
    if (fDamageMode && !*flipped && job.kind == Job::kFull && !job.refresh) {   // why a frame was composed whole, or that none of it was
        if (plan.full)
            ++*(job.frameAll ? &fWholeNoRegion : !frameCovered ? &fWholeUncovered : fullDue ? &fWholePeriodic : &fWholeOther);
        else if (plan.damage && !plan.count)
            fDamageNothing++;
    }
    if (!*flipped && plan.count && compose(plan, job, base, cursor, o, onPanel, &copied)) {   // a refresh a swap cut short
        fCompleteFrameContent = 0;
        fRefreshAborts++;
        gopcompose::abortedJob(fPanel, plan, onPanel);
        return;
    }
    if (fAuditFailedNow) {   // the region left out a pixel that changed: damage off, the whole panel now
        fAuditFailedNow = false;
        fDamageAuditOff = true;
        GOPLOG("damage: a frame's dirty region %d,%d %dx%d left out a change: panel (%d, %d) showed #%08x, the frame has #%08x (%u of "
               "%u points differ); damage copies off for this boot, the whole panel composed now (the cursor %d,%d %dx%d)\n",
               plan.frameRect.x, plan.frameRect.y, plan.frameRect.w, plan.frameRect.h, fAuditX, fAuditY, fAuditShown, fAuditWanted,
               fAuditBad, fAuditCount, onPanel.x, onPanel.y, onPanel.w, onPanel.h);
        plan = gopcompose::planJob(fPanel, job, onPanel, whole, false);
        if (compose(plan, job, base, cursor, o, onPanel, &copied)) {
            fCompleteFrameContent = 0;
            return;
        }
    }
    if (!*flipped && plan.full && plan.count)
        fLastFullCompose = jobStart;
    if (!*flipped && plan.count) {
        if (plan.bootBack && (fDpu || fPanel.flipped)) { // Count the copy only after the boot target is back on the panel.
            if (!dpuFlip(nullptr, &request)) return;
            setFlippedSurface(nullptr, {});
        }
        if (job.flip && (plan.full || plan.damage) && !job.refresh) {
            fFlipCopies++;
            if (plan.cursorForced && !fCursorForced++)
                GOPLOG("flip mode: a cursor is on the panel: frames are composed into the boot framebuffer (the DPU has no cursor "
                       "pipe yet); flips resume once it hides\n");
        }
    }
    if (!onPanel.empty()) {
        fCursorX = o.x;
        fCursorY = o.y;
    }
    if (*flipped || (plan.count && plan.full))   // the panel shows the whole current state again
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    gopcompose::commitJob(fPanel, plan, *flipped, onPanel);
    if (fPanel.current)
        fCompleteFrameContent = job.content;
    // One count per content generation, including a previously unfinished frame's successful retry.
    // Refresh copies, a reshow without a latch, dropped jobs and failed/partial copies do not count.
    if ((latched || copied) && job.content && job.content != fPresentedContent) {
        fPresentedContent = job.content;
        ++fPresented;
        uint64_t latchAbs = 0;
        if ((*flipped && latched && request.latchTimeAbs) || (copied && plan.bootBack && request.latchTimeAbs)) {
            latchAbs = request.latchTimeAbs;
        } else {
            const uint64_t hwVsyncAbs = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
            latchAbs = hwVsyncAbs ? hwVsyncAbs : mach_absolute_time();
        }
        __atomic_store_n(&fLastLatchAbs, latchAbs, __ATOMIC_RELEASE);
        baldurTrace(fTrace, kBaldurTraceShown, uint32_t(job.content), latched ? 1u : 0u,
                   static_cast<uint32_t>(__atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_RELAXED)));
        if (latched) ++fPresentedFlips; else ++fPresentedCopies;
        setProperty("frames-shown", fPresented, 64);
        setProperty("frames-flipped", fPresentedFlips, 64);
        setProperty("frames-copied", fPresentedCopies, 64);
    }
}



// UniXNU-piano (2026-11-11): the display's nub, here so the native collection needs no other display kext. IOMobileFramebuffer.framework
// counts the DisplayPortCount of the AppleParavirtGPU services (it matches the class name) when an /arm-io node is compatible
// "paravirtualizedgraphics,gpu" (make-sm8750-adt.py's /arm-io/gop-display). One display port, as the VM-era nub (UPSTREAM).
class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t portCount = 1;
    uint64_t marker = 0;
    unsigned gopEnabled = adtNumber(provider, "native-gop-display", &marker) && marker;
    PE_parse_boot_argn("native-gop-display", &gopEnabled, sizeof(gopEnabled));
    unsigned extEnabled = 0;
    PE_parse_boot_argn("native-gop-display-ext", &extEnabled, sizeof(extEnabled));
    IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
    bool wantExt = (!virtio && gopEnabled && extEnabled != 0);
    OSSafeReleaseNULL(virtio);

    // Pre-validate the external scanout window BEFORE announcing DisplayPortCount = 2 so WindowServer
    // can never wait for a secondary display whose start() would later fail on missing splash space.
    if (wantExt) {
        uint64_t splashBase = 0, splashSize = 0, adtH = 0, adtStride = 0;
        adtNumber(provider, "framebuffer-base", &splashBase);
        adtNumber(provider, "framebuffer-size", &splashSize);
        adtNumber(provider, "framebuffer-height", &adtH);
        adtNumber(provider, "framebuffer-stride", &adtStride);
        PE_Video primary{};
        uint64_t primaryPhys = splashBase;
        uint64_t primaryBytes = adtStride * adtH;
        if (getPlatform()->getConsoleInfo(&primary) == kIOReturnSuccess && primary.v_baseAddr) {
            primaryPhys = primary.v_baseAddr & ~3UL;
            primaryBytes = static_cast<uint64_t>(primary.v_rowBytes) * primary.v_height;
        }
        uint32_t ovBase = 0, ovSize = 0;
        PE_parse_boot_argn("native-gop-display-ext-fb", &ovBase, sizeof(ovBase));
        PE_parse_boot_argn("native-gop-display-ext-size", &ovSize, sizeof(ovSize));
        const gopext::ExtScanoutWindow win =
            gopext::computeExtScanout(splashBase, splashSize, primaryPhys, primaryBytes, ovBase, ovSize);
        if (!win.valid) {
            IOLog("NativeGopDisplay: AppleParavirtGPU external DP requested but no scanout window; staying at 1 port\n");
            wantExt = false;
        }
    }

    IOService *extNub = nullptr;
    if (wantExt) {
        OSDictionary *props = OSDictionary::withCapacity(2);
        IOService *nub = OSTypeAlloc(IOService);
        if (props && nub && props->setObject("BaldurExternalDpPort", kOSBooleanTrue) && nub->init(props)) {
            nub->setName("baldur-dp-port");
            if (nub->attach(this)) {
                extNub = nub;
                portCount = 2;
            } else {
                nub->release();
            }
        } else {
            OSSafeReleaseNULL(nub);
        }
        OSSafeReleaseNULL(props);
    }

    setProperty("DisplayPortCount", static_cast<uint64_t>(portCount), 32);
    registerService();
    if (extNub) {
        extNub->registerService();
        extNub->release();
    }
    IOLog("NativeGopDisplay: AppleParavirtGPU nub on %s, %u display port(s)\n", provider->getName(), portCount);
    return true;
}
