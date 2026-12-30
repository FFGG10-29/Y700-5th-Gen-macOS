// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Wifi core boot-args, stack watermark tracking, and deferred console logger.
#include "WifiInternal.h"
#include "WifiBa.h"
#include "WifiChannels.h"
#include "WifiDp.h"
#include "WifiLink.h"
#include "WifiLinkRest.h"
#include "WifiSta.h"
#include "WifiWlfw.h"

using namespace sm8750wifi;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_wifi_stage = 0;
}

namespace sm8750wifi_impl {

WifiUserControl gUserControl;
WifiBootPower gBootPower;
Args gArgs;
char gCountryWanted[3];
uint32_t gRejoinScanCause = 0;

thread_t gLadderThread;
vm_offset_t gStackStart = kStackBytes, gStackLeast = kStackBytes;
int32_t gStackLeastAt;

volatile uint32_t gSyncNotes;
volatile uint32_t gSyncAfterLevel5;
volatile uint32_t gStopRequested;
const char *volatile gStopWhy = "a stop";

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-wifi", 0);
  gArgs.spmi = bootArg("sm8750-wifi-spmi", 0);
  gArgs.smmu = bootArg("sm8750-wifi-smmu", 1);
  gArgs.cmddb = bootArg("sm8750-wifi-cmddb", 1);
  gArgs.hwcg = bootArg("sm8750-wifi-hwcg", 0);
  gArgs.delay = bootArg("sm8750-wifi-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.repeat = bootArg("sm8750-wifi-repeat", 0);
  if (gArgs.repeat > 3600) gArgs.repeat = 3600;
  gArgs.samples = bootArg("sm8750-wifi-samples", 3);
  if (gArgs.samples > 100) gArgs.samples = 100;
  const uint32_t baldurWifi = bootArg("baldur-wifi", 0) ? 1u : 0u;
  gArgs.gen = bootArg("sm8750-wifi-gen", kDefaultGen);
  if (!gArgs.gen || gArgs.gen > kMaxGen) gArgs.gen = kDefaultGen;
  gArgs.genDyn = bootArg("sm8750-wifi-gen-dyn", (baldurWifi && gArgs.gen == kGen2Speed) ? 1u : 0u) ? 1u : 0u;
  gArgs.physeq = bootArg("sm8750-wifi-physeq", 1);
  gArgs.rcg = bootArg("sm8750-wifi-rcg", 1);
  gArgs.blind = bootArg("sm8750-wifi-blind", baldurWifi);   // SM8850 (baldur) uses RPMh VRM votes directly when SPMI observer layout differs.
  gArgs.release = 0; // The platform shares DRV votes with consumers outside the WCN PMU.
  gArgs.stop = bootArg("sm8750-wifi-stop", 0);
  const uint32_t dmaDefault = (gArgs.level >= 5 ? kDmaWindowBytesL5 : kDmaWindowBytes) >> 20;
  gArgs.dmaMib = bootArg("sm8750-wifi-dma", dmaDefault);
  if (gArgs.dmaMib < 12 || gArgs.dmaMib > 96) gArgs.dmaMib = dmaDefault;
  gArgs.dmaMib &= ~1u;
  gArgs.fwTimeoutMs = bootArg("sm8750-wifi-fwtimeout", 20000);
  if (gArgs.fwTimeoutMs < 1000 || gArgs.fwTimeoutMs > 60000) gArgs.fwTimeoutMs = 20000;
  gArgs.iova = bootArg("sm8750-wifi-iova", baldurWifi);
  gArgs.mode = bootArg("sm8750-wifi-mode", gArgs.level >= 6 ? 1 : 0);
  gArgs.shadow = bootArg("sm8750-wifi-shadow", 1);
  gArgs.qmiTimeoutMs = bootArg("sm8750-wifi-qmitimeout", kWlfwTimeoutMs);
  if (gArgs.qmiTimeoutMs < 1000 || gArgs.qmiTimeoutMs > 60000) gArgs.qmiTimeoutMs = kWlfwTimeoutMs;
  gArgs.wmiTimeoutMs = bootArg("sm8750-wifi-wmitimeout", kWmiTimeoutMs);
  if (gArgs.wmiTimeoutMs < 1000 || gArgs.wmiTimeoutMs > 60000) gArgs.wmiTimeoutMs = kWmiTimeoutMs;
  gArgs.scanWaitMs = bootArg("sm8750-wifi-scanwait", kScanWaitMsDefault);
  if (gArgs.scanWaitMs < 1000 || gArgs.scanWaitMs > 60000) gArgs.scanWaitMs = kScanWaitMsDefault;
  gArgs.band = bootArg("sm8750-wifi-band", 1);
  gArgs.bssid = bootArg("sm8750-wifi-bssid", 0);
  gArgs.l6pre = bootArg("sm8750-wifi-l6pre", kPreDefault);
  gArgs.l6regwait = bootArg("sm8750-wifi-l6regwait", kPreRegWaitMsDefault);
  gArgs.l6pace = bootArg("sm8750-wifi-l6pace", kPrePaceMsDefault);
  gArgs.l6hold = bootArg("sm8750-wifi-l6hold", kPreHoldMsDefault);
  gArgs.noc = bootArg("sm8750-wifi-noc", 1);
  gArgs.socreset = bootArg("sm8750-wifi-socreset", 1);
  gArgs.msi = bootArg("sm8750-wifi-msi", 1);
  gArgs.ctxearly = bootArg("sm8750-wifi-ctxearly", 0);
  gArgs.ras = bootArg("sm8750-wifi-ras", 1);
  gArgs.rddm = bootArg("sm8750-wifi-rddm", 0);
  gArgs.defer = bootArg("sm8750-wifi-defer", 1);
  gArgs.wake = bootArg("sm8750-wifi-wake", 1);
  gArgs.deadlineMs = bootArg("sm8750-wifi-deadline", 60000);
  if (gArgs.deadlineMs < 10000 || gArgs.deadlineMs > 600000) gArgs.deadlineMs = 60000;
  gArgs.l7 = bootArg("sm8750-wifi-l7", kStaFlagsDefault);
  gArgs.l7wait = bootArg("sm8750-wifi-l7wait", kAssocProfileWaitMs);
  if (gArgs.l7wait > 3600000) gArgs.l7wait = kAssocProfileWaitMs;
  const uint32_t holdDefault = gArgs.level >= 8 ? 0 : kAssocHoldMs;
  gArgs.l7hold = bootArg("sm8750-wifi-l7hold", holdDefault);
  if (gArgs.l7hold > 3600000) gArgs.l7hold = holdDefault;
  gArgs.l7tries = bootArg("sm8750-wifi-l7tries", kAssocFrameTries);
  if (!gArgs.l7tries || gArgs.l7tries > 10) gArgs.l7tries = kAssocFrameTries;
  gArgs.l7scans = bootArg("sm8750-wifi-l7scans", 3);
  if (gArgs.l7scans > 10) gArgs.l7scans = 3;
  gArgs.nativeBoot = bootArg("sm8750-wifi-native-boot", 0) != 0;
  gArgs.currentJoinReceipt = bootArg("sm8750-wifi-join-current", 1) == 1;
  gArgs.l7file = !gArgs.nativeBoot && bootArg("sm8750-wifi-l7file", 1);
  gArgs.l7cands = bootArg("sm8750-wifi-l7cands", 4);
  if (!gArgs.l7cands || gArgs.l7cands > kStaCandidatesMax) gArgs.l7cands = 4;
  gArgs.l7frame = bootArg("sm8750-wifi-l7frame", kAssocFrameWaitMs);
  if (gArgs.l7frame < 50 || gArgs.l7frame > 10000) gArgs.l7frame = kAssocFrameWaitMs;
  gArgs.l7step = bootArg("sm8750-wifi-l7step", 3000);
  if (gArgs.l7step < 200 || gArgs.l7step > 30000) gArgs.l7step = 3000;
  gArgs.l8 = bootArg("sm8750-wifi-l8", kL8Default);
  gArgs.l8status = bootArg("sm8750-wifi-l8status", 5000);
  if (gArgs.l8status && gArgs.l8status < 500) gArgs.l8status = 500;
  gArgs.l8blocks = bootArg("sm8750-wifi-l8blocks", kDpBlocks - 1);
  if (gArgs.l8blocks >= kDpBlocks) gArgs.l8blocks = kDpBlocks - 1;
  gArgs.l8tracems = bootArg("sm8750-wifi-l8tracems", 5);
  if (gArgs.l8tracems > 2000) gArgs.l8tracems = 5;
  gArgs.awdlTx = bootArg("sm8750-wifi-awdl-tx", 0);
  gArgs.awdlIdleMs = bootArg("sm8750-wifi-awdl-idle-ms", 15000);
  gArgs.sleepOff = bootArg("sm8750-wifi-sleepoff", gArgs.level >= 8 ? 2 : 1);
  if (gArgs.sleepOff > 2) gArgs.sleepOff = gArgs.level >= 8 ? 2 : 1;
  gArgs.rejoin = bootArg("sm8750-wifi-rejoin", gArgs.level >= 8 ? 1 : 0);
  gArgs.dropTest = bootArg("sm8750-wifi-droptest", 0);
  if (gArgs.dropTest > 3600) gArgs.dropTest = 0;
  gArgs.clientWaitMs = bootArg("sm8750-wifi-clientwait", gArgs.level >= 8 ? 30000 : 0);
  if (gArgs.clientWaitMs > 600000) gArgs.clientWaitMs = 30000;
  gArgs.restart = bootArg("sm8750-wifi-restart", gArgs.level >= 8 ? 1 : 0);
  gBootPower.enabled = bootArg("sm8750-wifi-boot-on", gArgs.nativeBoot ? 0 : 1) != 0;
  gArgs.restartCap = bootArg("sm8750-wifi-restarts", 6);
  if (!gArgs.restartCap || gArgs.restartCap > 100) gArgs.restartCap = 6;
  gArgs.crashTest = bootArg("sm8750-wifi-crashtest", 0);
  if (gArgs.crashTest > 3600) gArgs.crashTest = 0;
  gArgs.fastRestart = bootArg("sm8750-wifi-fastrestart", 1);
  gArgs.haltWatch = bootArg("sm8750-wifi-haltwatch", 0);
  gArgs.ps = bootArg("sm8750-wifi-ps", baldurWifi) ? 1 : 0;
  gArgs.psIdleMs = bootArg("sm8750-wifi-psidle", 200);
  if (!gArgs.psIdleMs || gArgs.psIdleMs > 10000) gArgs.psIdleMs = 200;
  gArgs.linkRest = bootArg("sm8750-wifi-link", kLinkAwake);
  if (gArgs.linkRest > kLinkL12) gArgs.linkRest = kLinkL12;
  gArgs.phy = bootArg("sm8750-wifi-phy", baldurWifi ? kPhyHe : 0);
  if (gArgs.phy > kPhyHe) gArgs.phy = baldurWifi ? kPhyHe : 0;
  gArgs.rxba = bootArg("sm8750-wifi-rxba", kBaModeAcceptAmsdu);
  if (gArgs.rxba > kBaModeAcceptAmsdu) gArgs.rxba = kBaModeAcceptAmsdu;
  gArgs.reoPool = bootArg("sm8750-wifi-reopool", 1) ? 1 : 0;
  gArgs.kickoutEnds = bootArg("sm8750-wifi-kickout-ends", 0) ? 1 : 0;
  gArgs.apple80211 = bootArg("sm8750-wifi-apple80211", baldurWifi);
  gArgs.bgScanS = bootArg("sm8750-wifi-bgscan", gArgs.apple80211 ? 120 : 0);
  if (gArgs.bgScanS && gArgs.bgScanS < 30) gArgs.bgScanS = 30;
  if (gArgs.sleepOff == 2 && !(gArgs.level >= 8 && gArgs.restart)) gArgs.sleepOff = 1;
  char country[4] = {};
  if (PE_parse_boot_argn("sm8750-wifi-country", country, sizeof country) && countryValid(country) && !country[2]) {
    gArgs.country[0] = country[0];
    gArgs.country[1] = country[1];
  }
  for (unsigned i = 0; i < 3; ++i) gCountryWanted[i] = gArgs.country[i];
}

void stackMark()
{
  if (!gLadderThread || current_thread() != gLadderThread) return;
  const vm_offset_t left = ml_stack_remaining();
  if (left < gStackLeast) {
    gStackLeast = left;
    gStackLeastAt = sm8750_wifi_stage;
  }
}

namespace {

constexpr unsigned kDeferLines = 480, kDeferBytes = 300;   // 144 000 bytes of heap while the ladder runs
constexpr unsigned kDeferTickMs = 50, kDeferAgeMs = 1000, kWatchGraceMs = 2000, kWatchRepeatMs = 30000, kWatchLines = 20;
char *gDeferBuf;
unsigned gDeferCount, gDeferDropped;
unsigned gDeferPrinted;
uint64_t gDeferSince;
thread_t gDeferThread;
uint32_t gDeferPhase;
uint32_t gPrinterRun, gPrinterExited;
uint64_t gLevelDeadline;
uint32_t gLevelNow;

unsigned deferPrintHeld(const char *buffer)
{
  unsigned printed = 0;
  for (;;) {
    unsigned at = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE);
    const unsigned count = __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE);
    if (at >= count) return printed;
    if (!__atomic_compare_exchange_n(&gDeferPrinted, &at, at + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
    baldur_log::logLine("Sm8750Wifi: ", buffer + (at % kDeferLines) * kDeferBytes);
    ++printed;
  }
}

void deferPrinter(void *arg, wait_result_t)
{
  const char *buffer = static_cast<const char *>(arg);
  uint32_t phase = __atomic_load_n(&gDeferPhase, __ATOMIC_ACQUIRE);
  uint64_t pendingSince = 0, lastWatch = 0;
  unsigned watches = 0;
  while (__atomic_load_n(&gPrinterRun, __ATOMIC_ACQUIRE)) {
    IOSleep(lastWatch ? 1000 : kDeferTickMs);
    const uint64_t now = nowMs();
    const uint32_t nowPhase = __atomic_load_n(&gDeferPhase, __ATOMIC_ACQUIRE);
    const bool pending = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE) < __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE);
    if (!pending) pendingSince = 0;
    else if (!pendingSince) pendingSince = now;
    if (pending && (nowPhase != phase || now - pendingSince >= kDeferAgeMs)) {
      phase = nowPhase;
      deferPrintHeld(buffer);
      pendingSince = 0;
    }
    const uint64_t deadline = __atomic_load_n(&gLevelDeadline, __ATOMIC_ACQUIRE);
    const bool due = !lastWatch || now - lastWatch >= kWatchRepeatMs;
    if (deadline && now > deadline + kWatchGraceMs && watches < kWatchLines && due) {
      lastWatch = now;
      ++watches;
      deferPrintHeld(buffer);
      IOLog("Sm8750Wifi: watchdog: level %u is %llu ms past its hard deadline (sm8750-wifi-deadline) and the ladder's thread has "
            "not come back; last stage %d, %u line(s) held so far (all printed above)\n",
            __atomic_load_n(&gLevelNow, __ATOMIC_ACQUIRE), (unsigned long long)(now - deadline), sm8750_wifi_stage,
            __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE));
    }
  }
  __atomic_store_n(&gPrinterExited, 1u, __ATOMIC_RELEASE);
}

}  // namespace

void note(const char *fmt, ...)
{
  stackMark();
  char line[baldur_log::kFormatBufSize];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  if (gDeferBuf && current_thread() == gDeferThread && (gSyncNotes || gSyncAfterLevel5)) {
    deferPrintHeld(gDeferBuf);
    const size_t used = strlen(line);
    if (used + 1 < sizeof line)
      snprintf(line + used, sizeof line - used, " [+%llu ms, printed at once]", (unsigned long long)(nowMs() - gDeferSince));
    baldur_log::logLine("Sm8750Wifi: ", line);
    return;
  }
  if (gDeferBuf && current_thread() == gDeferThread) {
    const unsigned n = gDeferCount;
    if (n - __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE) < kDeferLines - 8) {
      snprintf(gDeferBuf + (n % kDeferLines) * kDeferBytes, kDeferBytes, "%s [+%llu ms]", line,
               (unsigned long long)(nowMs() - gDeferSince));
      __atomic_store_n(&gDeferCount, n + 1, __ATOMIC_RELEASE);
    } else {
      ++gDeferDropped;
    }
    return;
  }
  baldur_log::logLine("Sm8750Wifi: ", line);
}

void deferStart()
{
  if (!gArgs.defer || gDeferBuf) return;
  char *buffer = static_cast<char *>(IOMallocData(kDeferLines * kDeferBytes));
  if (!buffer) {
    note("log: no buffer to hold the lines while the firmware starts: they are printed as they come");
    return;
  }
  gDeferCount = gDeferDropped = gDeferPrinted = 0;
  gDeferSince = nowMs();
  gDeferThread = current_thread();
  __atomic_store_n(&gPrinterRun, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&gPrinterExited, 0u, __ATOMIC_RELEASE);
  thread_t printer = nullptr;
  const bool helper = gArgs.defer != 2 && kernel_thread_start(&deferPrinter, buffer, &printer) == KERN_SUCCESS;
  if (helper) thread_deallocate(printer);
  else __atomic_store_n(&gPrinterExited, 1u, __ATOMIC_RELEASE);
  note("log: from here until the ladder stops, this thread's lines are held with their time since now and printed by %s "
       "(sm8750-wifi-defer=0 prints them at once)",
       helper              ? "a helper thread at every phase change and within a second"
       : gArgs.defer == 2 ? "this thread when the ladder stops (sm8750-wifi-defer=2: no helper thread, no deadline watch)"
                          : "this thread when the ladder stops (no helper thread)");
  gDeferBuf = buffer;
}

void deferFlush()
{
  char *buffer = gDeferBuf;
  if (!buffer) return;
  gDeferBuf = nullptr;
  __atomic_store_n(&gPrinterRun, 0u, __ATOMIC_RELEASE);
  const uint64_t until = nowMs() + 3000;
  while (!__atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE) && nowMs() < until) IOSleep(kDeferTickMs);
  const unsigned before = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE);
  const unsigned here = deferPrintHeld(buffer);
  IOLog("Sm8750Wifi: log: %u line(s) held for %llu ms, %u printed by the helper thread and %u now%s\n", gDeferCount,
        (unsigned long long)(nowMs() - gDeferSince), before, here,
        __atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE) ? "" : " (the helper is still inside the console: its buffer is kept)");
  if (gDeferDropped)
    IOLog("Sm8750Wifi: log: %u line(s) came while %u held ones were not printed yet and were not kept\n", gDeferDropped,
          kDeferLines);
  if (__atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE)) IOFreeData(buffer, kDeferLines * kDeferBytes);
}

void deferPhase() { __atomic_add_fetch(&gDeferPhase, 1u, __ATOMIC_ACQ_REL); }

void reportStack(const char *where)
{
  if (!gLadderThread) return;
  stackMark();
  note("stack: %lu of %lu bytes free at the thread's start, the least so far %lu (at stage %d); %s", (unsigned long)gStackStart,
       (unsigned long)kStackBytes, (unsigned long)gStackLeast, gStackLeastAt, where);
}

void stage(int32_t value, const char *what)
{
  sm8750_wifi_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
  deferPhase();
}

void levelBegin(uint32_t level, uint32_t ms)
{
  __atomic_store_n(&gLevelNow, level, __ATOMIC_RELEASE);
  __atomic_store_n(&gLevelDeadline, nowMs() + ms, __ATOMIC_RELEASE);
}

void levelEnd() { __atomic_store_n(&gLevelDeadline, uint64_t(0), __ATOMIC_RELEASE); }

bool levelLate()
{
  if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) || gUserControl.radioStop()) return true;
  const uint64_t deadline = __atomic_load_n(&gLevelDeadline, __ATOMIC_ACQUIRE);
  return deadline && nowMs() > deadline;
}

}  // namespace sm8750wifi_impl
