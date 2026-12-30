// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "IOMobileFramebufferABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/device_tree.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "../Sm8750Dpu/Sm8750DpuFlipClient.h"   // the zero-copy flip's request (native-gop-display-flip=1)
#include "../Sm8750Dpu/DpuHw.h"
#include "GopCompose.h"                        // the composition and the swap pipeline (portable, tests/gop_host.cpp)
#include "GopScale.h"
#include "GopDensity.h"
#include "GopFence.h"
#include "GopPanelPower.h"
#include "BaldurBacklightClient.h"
#include "GopDpTransaction.h"
#include "BaldurTouchClient.h"
#include "GopRefresh.h"                        // the fixed refresh contract (tests/gop_host.cpp)
#include "GopExtDisplay.h"                     // secondary external DP display contract & mode table
#include "SwapChainTimeline.h"                 // swap_wait retirement & VBlank timeline
#include "GopColorLog.h"                       // the Night Shift observer (native-gop-display-color-log=1; tests/gop_host.cpp)
#include "GopShot.h"
#include "GopShotDiagnostics.h"
#include "CopyRows.h"
#include "BeamPacer.h"                         // copies ordered against the scanning beam (native-gop-display-beam)
#include "DisplayHold.h"
#include "FrameTrace.h"                       // the frame timeline ring (machdep.baldur_trace_display_on, off by default)

using gopcompose::Job;
using gopcompose::Rect;

extern "C" task_t kernel_task;

SYSCTL_DECL(_machdep);
extern volatile uint32_t gCopyThreads;
extern uint32_t gBeamPacing;
extern BaldurTraceRing gDisplayTrace;
extern BaldurTraceRing gDisplayTraceIdle;

// A line longer than the console's 254 characters goes out in pieces (drivers/common/log/LogLine.h).
#define GOPLOG(fmt, ...) baldur_log::logf("NativeGopDisplay: ", fmt, ##__VA_ARGS__)
#define GOPSTATUS(...) do { if (fStatusLog) GOPLOG(__VA_ARGS__); } while (0)

#ifndef NATIVE_GOP_IOMFB_ABI
#define NATIVE_GOP_IOMFB_ABI 1
#endif
#if NATIVE_GOP_IOMFB_ABI == 2
// IOMobileFramebufferLegacy (instance 0x23a0)
static constexpr size_t kCurrentSwap = 8192;
static constexpr size_t kSwapQueueFirst = 8200;
static constexpr size_t kSwapQueueLast = 8208;
static constexpr size_t kFenceQueueFirst = kSwapQueueFirst + 16;
static constexpr size_t kDisplayWidth = 8624;
static constexpr size_t kDisplayHeight = 8628;
static constexpr size_t kLastCompletedSwap = 8636;
static constexpr size_t kSystemPowerState = 8652;
static constexpr size_t kAPIPowerState = 8656;
static constexpr size_t kHardwarePowered = 8660;
static constexpr size_t kVsyncClients = 0x2078;
static constexpr size_t kSwapInfoTime = 264;
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 1144;
static constexpr size_t kSwapID = 1140;
static constexpr size_t kSwapDropReasons = 1164;
static constexpr size_t kSwapInfoA = 1072;
static constexpr size_t kSwapAcceptedTime = 1080;
static constexpr size_t kSwapInfoB = 1136;
static constexpr size_t kSwapMainSurface = 3336;
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 4040;
static constexpr size_t kSwapPrev = 4048;
static constexpr bool kRecBrightnessKnown = true;
static constexpr size_t kRecBrightnessSet = 0x3b4;
static constexpr size_t kRecBrightnessNits = 0x3be;
static constexpr size_t kRecSwapID = 0xd8;
static constexpr size_t kNotifyAsyncReference = 24;
static constexpr size_t kNotifyMask = 120;
static constexpr size_t kNotifyLastTime = 128;
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#else
// IOMobileFramebufferLegacy (instance 0x1dd8)
static constexpr size_t kCurrentSwap = 6720;
static constexpr size_t kSwapQueueFirst = 6728;
static constexpr size_t kSwapQueueLast = 6736;
static constexpr size_t kFenceQueueFirst = kSwapQueueFirst + 16;
static constexpr size_t kDisplayWidth = 7152;
static constexpr size_t kDisplayHeight = 7156;
static constexpr size_t kLastCompletedSwap = 7164;
static constexpr size_t kSystemPowerState = 7180;
static constexpr size_t kAPIPowerState = 7184;
static constexpr size_t kHardwarePowered = 7188;
static constexpr size_t kSwapInfoHeld = 7634;
static constexpr size_t kSwapInfoTime = 264;
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 984;
static constexpr size_t kSwapID = 980;
static constexpr size_t kSwapDropReasons = 1004;
static constexpr size_t kSwapInfoA = 912;
static constexpr size_t kSwapInfoB = 976;
static constexpr size_t kSwapMainSurface = 2944;
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 3384;
static constexpr size_t kSwapPrev = 3392;
static constexpr bool kRecBrightnessKnown = false;
static constexpr size_t kRecBrightnessSet = 0, kRecBrightnessNits = 0;
static constexpr size_t kRecSwapID = 0x98;
static constexpr size_t kNotifyAsyncReference = 24;
static constexpr size_t kNotifyMask = 120;
static constexpr size_t kNotifyLastTime = 128;
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#endif

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

static inline bool swapInfoHeld(void *display)
{
#if NATIVE_GOP_IOMFB_ABI == 2
    (void) display;
    return false;
#else
    return at<uint16_t>(display, kSwapInfoHeld) != 0;
#endif
}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
bool iomfbSetDisplayRefreshProperties(IOMobileFramebufferLegacy *) __asm("__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
#if NATIVE_GOP_IOMFB_ABI == 2
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
void iomfbSwapNotifyDispatch(IOMobileFramebufferLegacy *, uint64_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26swap_notify_dispatch_gatedEyyy");
#endif
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
struct IOSurfaceOriginAndExtents {
    uint32_t words[6];
};
IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(IOSurface *) __asm("__ZN9IOSurface24getImageOriginAndExtentsEv");
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

// Shared dictionary/timing helpers (defined in NativeGopColorTiming.cpp).
bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32);
bool appendString(OSDictionary *dictionary, const char *key, const char *value);
bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value);
OSDictionary *point(uint32_t x, uint32_t y);

class NativeGopDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeGopDisplay)
public:
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_start(unsigned int *, IOUserClient *) override;
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_matrix(unsigned int, unsigned long long const (*)[3][3]) override;
    IOReturn setBrightnessCorrection(unsigned int) override;
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *, IOMFBSwapCompletionState) override;
    bool are_timings_enabled() const override;
    IOReturn do_power_state_change_gated() override;
    IOReturn get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) const override;

private:
    uint32_t fRefreshHz;
    uint32_t fBootRefreshHz = 60;
    uint32_t fActiveTimingID = kTimingID;
    uint32_t fRefreshModeGen = 0;
    uint32_t fSeenRefreshGen = 0;
    bool fMultiRefreshModes = true;
    unsigned fRefreshModeCount = 0;
    goprefresh::RefreshMode fRefreshModes[goprefresh::kMaxRefreshModes]{};
    mutable uint32_t fTimingAttributeCalls = 0;
    uint32_t fWidthMM, fHeightMM;
    static constexpr uint32_t kColorID = 100, kTimingID = 1000;

    bool readFramebuffer();
    bool readExternalFramebuffer();
    bool isExternalRole() const;
    struct ExternalProperties;
    bool buildExternalProperties(ExternalProperties &, const gopext::ExtModeTable &, const gopext::ExtMode &,
                                 const baldurdp::BaldurDpDisplayInfo &, uint8_t, bool);
    bool publishExternalPlaceholder();
    void beginModeSwitch();
    void endModeSwitch();
    void releaseExternalLayers();
    void initDynamicScanout();
    bool unregisterDpService();
    IOReturn switchExternalMode(const gopext::ExtModeTable &, const gopext::ExtMode &,
                                const baldurdp::BaldurDpDisplayInfo &, uint8_t);
    static IOReturn externalModeAction(OSObject *, void *, void *, void *, void *);
    static IOReturn beginStopAction(OSObject *, void *, void *, void *, void *);
    bool tryRegisterDpService();
    void handleDpStateChange_gated();
    void applyExtDisconnect_gated();
    void applyExtConnect_gated(const baldurdp::BaldurDpDisplayInfo &info, uint32_t preferredIndex);
    static void dpHotplugCallback(void *context, uint32_t generation, uint32_t state);
    static void dpEventAction(OSObject *, IOInterruptEventSource *, int);
    static void dpPollFired(OSObject *, IOTimerEventSource *);
    bool clean_queue_gated();
    void program_hardware_gated();
    bool completeInFlight();
    struct FrameStats;
    void sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width, uint64_t height,
                   FrameStats &stats, bool thumb);
    void logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    struct BandResult;
    struct BandWork;
    static void copyBandThreadMain(void *, wait_result_t);
    void composeBand(const gopcompose::RowSource &, const gopcompose::RowSource &, bool, bool, const gopcompose::Overlay &,
                     const Rect &, const Rect &, const Job &, BandResult *, IOLock *, uint32_t *);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *, bool *cached);
    void releaseSurfaceMaps();
    void stopCopies();
    struct Mapped {
        IOMemoryDescriptor *memory;
        bool cached;
    };
    bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
    bool ensureBuffers();
    uint64_t fHardwareScaleRefusals = 0, fHardwareScaledFrames = 0;
    void runJob(const Job &, bool retired, bool covered, bool *flipped);
    bool overlayOf(IOSurface *, int32_t x, int32_t y, gopcompose::Overlay *);
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &, const Rect &onPanel, bool *copied);
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow);
    void queueRefresh(const Job &);
    static void retainJob(const Job &);
    static void releaseJob(const Job &);
    void noteLayers(const gopcompose::SwapLayers &, uint32_t swapID);
    static void jobDoneAction(OSObject *, IOInterruptEventSource *, int);
    bool createDisplayAttributes();
    void drawBars();
    static void vblFired(OSObject *, IOTimerEventSource *);

    struct SwapInfo {
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 6;

    PE_Video fVideo;
    uint64_t fVideoPhys;
    IOMemoryMap *fScanoutMap;
    uint8_t *fScanout;
    bool fShotEnabled, fShotRegistered, fShotDiagnostics;
    uint64_t fShotEpoch;
    gopshot::BusyCounts fShotBusy;
    struct sysctl_oid fShotOid;
    void registerShot();
    static int shotSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int shotRead(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t, uint32_t, uint32_t);
    gopcompose::Tables *fTables;
    uint8_t *fRow;
    uint32_t *fLine;
    uint32_t *fOverlayRow;
    uint64_t fRowBytes;
    uint64_t fAllocWidth = 0;
    bool fExternalDp = false;
    bool fExtConnected = false;
    bool fExtDpRegistered = false;
    bool fModeSwitchPause = false;
    uint32_t fExtGeneration = 0;
    uint32_t fExtDpPollAttempts = 0;
    uint64_t fExtBasePhys = 0;
    uint64_t fExtMaxBytes = 0;
    baldurdp::Registration fExtWindow{};
    IOBufferMemoryDescriptor *fExtScanoutBuf = nullptr;
    bool fExtCacheInitialized = false;
    bool fExtAllocationReleasable = true;
    uint32_t fExtActiveDpMode = baldurdp::kKeepActiveMode;
    uint8_t fExtActiveFormat = baldurdp::kInvalidFormat;
    gopcompose::ScanoutFormat fScanoutFormat = gopcompose::ScanoutFormat::Rgb8;
    baldurdp::BaldurDpDisplayInfo *fExtIdentity = nullptr;
    gopext::ExtModeTable fExtModes{};
    const gopext::ExtModeTable *fExtRefreshCandidate = nullptr;
    uint64_t fCompleteFrameContent = 0;
    IOService *fDpService = nullptr;
    const OSSymbol *fDpRegisterSymbol = nullptr;
    const OSSymbol *fDpGetInfoSymbol = nullptr;
    const OSSymbol *fDpSetModeSymbol = nullptr;
    IOInterruptEventSource *fDpEvent = nullptr;
    IOTimerEventSource *fDpPollTimer = nullptr;
    bool fDpStopped = false;
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
    uint64_t fFrames;
    struct LayerKind {
        uint32_t layer, width, height, format;
        bool off;
    };
    static constexpr unsigned kLayerKinds = 32;
    LayerKind fKinds[kLayerKinds];
    unsigned fKindCount;
    uint32_t fMasksSeen;
    struct FrameStats {
        uint64_t samples, lit, raw, red, green, blue;
        uint32_t centre;
    };
    struct BandResult {
        FrameStats stats = {};
        uint64_t readNs = 0, convertNs = 0, writeNs = 0, beamNs = 0;
        bool sample = false, thumb = false;
        bool aborted = false;
    };
    IOService *fBeam = nullptr;
    const OSSymbol *fBeamSymbol = nullptr;
    uint64_t fBeamLookupNext = 0;
    gopbeam::ScanLine fBeamLast{};
    uint64_t fBeamLastNs = 0;
    uint32_t fBeamPerLine = 0;
    uint64_t fBeamRowNs = 0;
    gopbeam::Pace fPace{};
    uint64_t fBeamPaced = 0, fBeamUnpaced = 0, fBeamWaitNs = 0;
    uint64_t fBeamRetryNs = 0;
    uint32_t fBeamStalls = 0;
    bool fBeamLogged = false;
    static uint64_t beamNow();
    bool sampleBeam(gopbeam::ScanLine *);
    void planPace(int32_t top, int32_t bottom, unsigned workers);
    uint64_t waitForBeam(int32_t endRow) const;
    uint64_t fLastLitPerMille, fLastMean, fLastCenter;
    uint64_t fFirstFrameMs = 0;
    bool fFirstLitLogged = false;
    static constexpr unsigned kThumbCols = 80, kThumbRows = 27, kSampleStep = 4;
    uint32_t fThumbPeriod;
    uint32_t fThumbLimit, fThumbsTaken;
    uint64_t fThumbNext;
    volatile bool fThumbRequested;
    uint32_t *fThumbLuma, *fThumbCount;
    uint64_t fTicks, fDropped, fReported;
    uint64_t fWaitFailures, fWaitReleased, fWaitTimeouts;
    uint64_t fCopies, fCopyNs, fCopyMaxNs, fReadNs, fConvertNs, fWriteNs, fPrepareNs;
    uint64_t fSubmitted, fStalled, fBehind;
    uint64_t fSubmitTime[16], fFenceWaits, fFenceWaitNs, fFenceWaitMaxNs;
    BaldurTraceRing *fTrace = &gDisplayTraceIdle;
    uint64_t fLastFrameTime, fSecondStart, fSecondFrames, fPeakFps;
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    struct SurfaceMap {
        IOSurface *surface;
        IOMemoryMap *map;
        uint64_t used;
    };
    static void dropSurfaceMap(SurfaceMap &);
    static constexpr unsigned kSurfaceMaps = 8;
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    IOLock *fCopyLock;
    gopcompose::Slot fSlot;
    gopcompose::Busy fBusy;
    gopcompose::CompletionBoundary fCompletion;
    uint64_t fWaitSerial;
    bool fCopyStop, fCopyThreadDone;
    uint64_t fCopiesSkipped;
    gopcompose::Pipeline fPipe;
    gopcompose::PanelState fPanel;
    uint32_t fDefer;
    uint32_t fRefreshPolicy;
    uint32_t fCursorMode;
    IOInterruptEventSource *fJobDone;
    gopcompose::InFlight<IOMFBSwapIORequest, 16> fInFlight;
    uint32_t fInFlightCount;
    volatile bool fLastFlipped;
    bool fFrameCovered;
    volatile bool fUnfinished;
    volatile uint64_t fAbortSerial;
    uint64_t fUnfinishedJobs, fRetries, fRefreshAborts;
    uint64_t fDeferred, fDeferNs, fDeferMaxNs;
    uint64_t fCursorJobs, fCursorNs, fCursorMaxNs, fCursorForced;
    int32_t fCursorX, fCursorY;
    uint32_t fCursorLogs;
    uint32_t fGlyphW, fGlyphH;
    Rect fGlyphLogged;
    bool fGpuFences;
    IOService *fGpu;
    const OSSymbol *fGpuFenceSymbol;
    uint64_t fGpuLookupNext;
    uint64_t fGpuWaits, fGpuWaitNs, fGpuWaitMaxNs, fGpuNotRetired;
    gopfence::Outcome fLastFence = gopfence::Outcome::Retired;
    uint64_t fUnfinishedTotal = 0;
    bool fBacklightCallout;
    IOService *fBacklight;
    bool fPowerPublished, fPowerPublishedOn;
    gopcompose::PanelPower fPanelPower;
    uint32_t fPanelSystem, fPanelAPI;
    bool fPanelWantsTouch, fPanelNeedsWake, fPanelBacklightOnly;
    IOService *fPanelTouch;
    IOService *fBaldurPanel;
    bool fVblDarkStop, fVblStopped;
    uint32_t fVblStops;
    bool fVblIdleStop, fVblIdle;
    uint64_t fIdleStops, fTickRuns, fReportNext, fReportStart;
    uint32_t fStatusLog;
    uint64_t fPresented = 0, fPresentedContent = 0, fPresentedFlips = 0, fPresentedCopies = 0;
    uint32_t fDamageMode, fDamageFullS;
    bool fDamageAuditOff;
    uint32_t fAuditState, fDirtyLogs;
    uint64_t fLastFullCompose;
    uint64_t fDirtyFrames, fPeriodFrames, fDirtyFramesAll;
    uint64_t fDamageCopies, fDamageNs, fDamageMaxNs, fDamagePixels, fDamageNothing, fDamageRefreshes;
    uint64_t fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther;
    uint64_t fAuditSamples, fAuditMismatches;
    bool fAuditFailedNow;
    gopcompose::SwapSequence fSequence;
    uint64_t fSwapGaps, fShapeChanges;
    uint64_t fLastShape;
    int32_t fAuditX, fAuditY;
    uint32_t fAuditShown, fAuditWanted, fAuditBad, fAuditCount;
    void publishDisplayPower(bool on);
    void backlightCallout(bool on);
    void setPanelPower(bool on, uintptr_t system, uintptr_t api);
    void swapBrightness(const uint8_t *rec);
    int32_t fSwapNitsLast = -1;
    uint32_t fSwapNitsSent = 0;
    bool fFlipMode;
    bool fHwCursor;
    bool fBuiltin;
    IOService *fDpu;
    const OSSymbol *fDpuFlipSymbol;
    uint64_t fDpuLookupNext;
    uint64_t fFlips, fFlipCopies;
    bool fLosslessLayoutLogged;
    uint64_t fLosslessFlips;
    IOSurface *fFlippedSurface = nullptr;
    gopcompose::BaseGeometry fFlippedGeometry{};
    void setFlippedSurface(IOSurface *surface, const gopcompose::BaseGeometry &geometry);
    bool dpuFlip(IOSurface *surface, Sm8750DpuFlipRequest *request, bool producerComplete = false,
                 const gopcompose::BaseGeometry *geometry = nullptr, bool keepBase = false,
                 IOSurface *cursorSurface = nullptr, const gopcompose::Overlay *cursorOverlay = nullptr,
                 const Rect *cursorOnPanel = nullptr);
    static constexpr unsigned kColorFunctions = gopcolor::kSwapColorFunctions, kGammaWords = 771;
    uint32_t fDpuPcc;
    bool fDpuPanel;
    IOService *fDpuSlices;
    uint64_t fDpuSlicesLookupNext;
    uint32_t fColorCalls, fColorChanges, fColorSeen, fGammaCalls, fGammaChanges, fGammaHash;
    uint32_t fColorFunction[kColorFunctions];
    uint64_t fColorLast[kColorFunctions][9];
    IOReturn fColorResult[kColorFunctions], fGammaResult;
    bool fColorLog, fDpuNightShift;
    uint32_t fMatrixCalls, fMatrixChanges, fMatrixHash, fCorrectionCalls, fCorrectionChanges, fCorrectionLast;
    IOService *dpuService(bool now);
    IOService *panelService();
    IOReturn nightShiftCall(const char *name, void *value = nullptr);
    static constexpr uint32_t kCopyFencedRefresh = 1, kCopyCachedRead = 2;
    uint32_t fCopyMode;
    uint32_t fCopyThreads = 6;
    bool fCopyThreadsSysctl = false;
    bool fCopyAB = false;
    volatile uint32_t fCopyModeWanted = 0;
    uint64_t fAbReads[2] = {}, fAbReadNs[2] = {}, fAbCopyNs[2] = {}, fAbSwitches = 0;
    bool fCachedMapRefused;
    uint64_t fReadOnlyPrepares = 0, fMapFailures = 0;
    uint64_t fRefreshSkipped, fInvalidateNs, fInvalidates;
    bool ensureGpu();
    bool gpuFence(uint32_t *fence, uint32_t *retiredOut = nullptr);
    bool gpuHoldSnapshot(DisplayHoldSnapshot *out);
    IOReturn waitGpuHold(IOService *, uint64_t watermark, DisplayHoldWaitResult *out);
    void armGpuFenceDeadline(uint32_t fence);
    gopfence::Outcome waitGpuFence(IOService *, uint32_t fence);
    bool waitJobSources(const Job &, bool &covered);
    const OSSymbol *fGpuWaitSymbol = nullptr;
    const OSSymbol *fGpuHoldSymbol = nullptr;
    const OSSymbol *fGpuDeadlineSymbol = nullptr;
    const OSSymbol *fDpuVsyncSymbol = nullptr;
    IOInterruptEventSource *fVsyncEvent = nullptr;
    bool fDpuVsyncRegistered = false;
    bool fHwVsyncLive = false;
    volatile uint64_t fVsyncAbs = 0;
    volatile uint64_t fVsyncPrevAbs = 0;
    volatile uint64_t fVsyncSeq = 0;
    volatile uint64_t fLastLatchAbs = 0;
    goprefresh::VblankPeriodTracker fPeriodTracker{};
    uint64_t fCalibratedPeriodAbs = 0;
    uint64_t fLastVsyncNotifyAbs = 0;
    uint64_t fPendingRelbufAbs = 0;
    uint64_t fHwVsyncTicks = 0;
    bool vsyncClientsWanted() const;
    uint64_t effectivePeriodAbs() const;
    void dispatchVsyncNotify(uint64_t edgeAbs, uint64_t periodAbs);
    bool swapNotDue(IOMFBSwapIORequest *swap) const;
    IOService *lookupDpuForVsync(bool allowThrottle);
    void ensureDpuVsync();
    void dpuVsyncActivity();
    void dpuVsyncDisable();
    static void vsyncIrqCallback(void *context, uint64_t tsAbs, uint64_t seq);
    static void vsyncAction(OSObject *, IOInterruptEventSource *, int);
    IOLock *fSwapWaitLock = nullptr;
    gopcompose::EntryGate fEntries;
    gopswap::SwapChainTimeline fSwapTimeline{};
    bool fSwapWaitStopping = false;
    uint32_t fSubmittingSwaps = 0;
    bool anySwapQueueActive() const;
    void finishSwap(uint32_t swapID);
    void reconcileIdle_gated();
    void recordVblankEdge(uint64_t edgeAbs, uint64_t hwSeq);
    void wakeSwapWaiters();
    void stopSwapWaiters();
    SwapInfo fSwapInfo[kSwapInfoRing];
    unsigned fSwapInfoRead, fSwapInfoWrite;
};
