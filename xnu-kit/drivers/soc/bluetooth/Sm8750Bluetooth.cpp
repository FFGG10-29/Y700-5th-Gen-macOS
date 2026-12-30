// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Bluetooth: the WCN7860's Bluetooth side (QUP2 SE6 "UART14" at 0x898000 as a 4-wire UART to the chip, BT_EN on GPIO 3 of
// the pm8550ve "f" PMIC at SPMI SID 5, the PMU's six rails shared with the Wi-Fi driver). Facts and their sources: BtHw.h.
// sm8750-bt=N (nonzero) runs it: a read-only survey of the clocks, pins, SE6, SMMU stream and BT_EN; then power (the PMU lock,
// the shared rails, BT_EN high), the UART (QUP2 votes, SE6 at 115200 8N1 with RTS/CTS, the pins to qup2_se6) and the controller
// (QcaCodec.h: the rampatch and NVM from the tablet's own bluetooth_a, 3.2 Mbit/s, the unit's address), and publishes the POSIX H4
// endpoint that the unmodified BlueTool and bluetoothd use. The first failure leaves everything safe (BtBringup.h safeOff); system
// sleep takes the radio down the same way and the wake brings it back.
// The host's LE Set Event Mask gets LE Data Length Change and LE PHY Update Complete ORed in: bluetoothd's type-zero mask lacks
// both, and its LE link-ready state machine waits for them.
#include "Sm8750BluetoothInternal.h"

using namespace sm8750bt;
using namespace sm8750bt_internal;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_bt_stage = 0;
}

namespace sm8750bt_internal {

Args gArgs;
unsigned gPageCount, gMapFailures;
uint64_t gLoads;
Bringup gB;   // the port's buffers (3 KiB): a global, not on the kernel stack
uint8_t gNvm[kNvmMaxBytes];

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.enabled = bootArg("sm8750-bt", 0) != 0;
  gArgs.baldur = bootArg("baldur-bt", 0) != 0;
  // The Wi-Fi driver reads the same PMIC peripherals over the observer channel without the PMU lock: start after it.
  gArgs.delay = bootArg("sm8750-wifi", 0) >= 1 ? 2 : 0;
}

void note(const char *fmt, ...)
{
  char line[baldur_log::kFormatBufSize];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  baldur_log::logLine("Sm8750Bluetooth: ", line);
}

void stage(int32_t value, const char *what)
{
  sm8750_bt_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

namespace {
// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Level 1: GeniUart.h decides which addresses are loaded (host-tested); a page is mapped the first time one of its words is loaded.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}
}  // namespace

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

}  // namespace sm8750bt_internal

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Bluetooth : public IOService {
  OSDeclareDefaultStructors(Sm8750Bluetooth)
  void run();
  void survey();
  void levels();
  bool publishRadio();
  bool openEndpoint();
  void transportResult();
  void pump();
  void tracePush(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
  void publishTrace();
  void linkEvent(const uint8_t *event, size_t bytes);
  static void transportWake(void *);
  static int transportPower(void *, bool);
  static void thread(void *self, wait_result_t);
  IOLock *fLock = nullptr;
  bool fWant = false, fSuspended = false, fUartSuspended = false, fJoined = false;
  unsigned fRuns = 0;
  bool fTransport = false, fPowerRequest = false;
  int fBootError = EAGAIN;
  IOService *fRadio = nullptr;
  uint64_t fNextStats = 0;
  uint64_t fTxPackets = 0, fRxPackets = 0, fCompletions = 0, fLeReports = 0, fShimRxDelivered = 0;
  // The LE link's events (bt-lemask1): connections (LE [Enhanced] Connection Complete), Data Length Change, PHY Update Complete,
  // Disconnection Complete; the first few are logged with status/handle/reason only (never an address).
  uint64_t fLeConnections = 0, fLeLengthChanges = 0, fLePhyUpdates = 0, fDisconnections = 0, fLinkEventsLogged = 0;
  H4Decoder fRxDecoder;
  BaldurBtHciShim *fShim = nullptr;
  BaldurBtUartIrq fUartIrq;
  bool fSessionActive = false;
  size_t fObserved = 0;
  uint64_t fSessions = 0;
  uint32_t fNonZeroCcLogged = 0;
  static constexpr unsigned kTraceCap = 48;
  char fTrace[kTraceCap][24] = {};
  unsigned fTracePos = 0, fTraceCount = 0;

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void quiesce(const char *why);
  void tearDownRadio(int err);
};

OSDefineMetaClassAndStructors(Sm8750Bluetooth, IOService)

IOService *Sm8750Bluetooth::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.enabled || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Bluetooth::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: delay=%u baldur=%u (WCN7860 Bluetooth on %s %#llx, SPI %u, BT_EN PPID 0x%03x)", gArgs.delay,
       gArgs.baldur ? 1u : 0u, gArgs.baldur ? "QUP3 SE5" : "QUP2 SE6",
       (unsigned long long)btSeBase(gArgs.baldur), gArgs.baldur ? kBaldurSpiUart : kSpiUart14,
       gArgs.baldur ? kBaldurBtEnPpid : kBtEnPpid);
  fLock = IOLockAlloc();
  if (!fLock || !fUartIrq.init(fLock, &fWant)) {
    stage(-1, "no lock");
    return true;
  }
  {
    void *shimMem = IOMallocZeroData(sizeof(BaldurBtHciShim));
    if (!shimMem) {
      stage(-1, "no HCI shim buffer");
      return true;
    }
    fShim = ::new (shimMem) BaldurBtHciShim();
    fShim->resetController();
  }
  fJoined = sm8750power::join(this) == kIOReturnSuccess;   // kOff takes the radio down before a sleep
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Bluetooth::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    fBootError = ENOMEM;
    if (fTransport) transportResult();
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750Bluetooth::stop(IOService *provider)
{
  fUartIrq.destroy();
  if (fTransport) qbt_transport_unregister_sysctls();
  if (fShim) {
    fShim->~BaldurBtHciShim();
    IOFreeData(fShim, sizeof(BaldurBtHciShim));
    fShim = nullptr;
  }
  IOService::stop(provider);
}

// The bluetooth service and its H4 endpoint, on the bring-up thread: the address comes from the seed NativeUfs publishes, and
// NativeUfs matches the same provider as this driver, so a start() that waited for it could hold NativeUfs's own start back.
bool Sm8750Bluetooth::openEndpoint()
{
  baldurunit::waitForSeed();
  if (!publishRadio()) {
    stage(-500, "bt-path1: no valid address or bluetooth service; the H4 endpoint stays absent");
    return false;
  }
  const qbt_transport_ops ops = {this, transportWake, transportPower};
  const int error = qbt_transport_init(&ops);
  if (error) {
    note("bt-path1: transport initialization failed (%d)", error);
    return false;
  }
  fTransport = true;
  publishResource("Sm8750BluetoothStack", this);
  note("bt-path1: bluetooth service published, address present, POSIX H4 endpoint requested at 3200000");
  return true;
}

void Sm8750Bluetooth::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-bt");
  auto *me = static_cast<Sm8750Bluetooth *>(self);
  if (me->openEndpoint()) me->run();
}

// The service's name is the actual IOServiceNameMatching contract in 26C5035r.
// Its three wire properties are OSData, not OSNumber or formatted address text.
bool Sm8750Bluetooth::publishRadio()
{
  if (!readAddress()) return false;
  IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  uint32_t encoding = 3, baud = kOperBaud;
  bool ok = node && chosen && node->setProperty("local-mac-address", gAddress, 6) &&
            chosen->setProperty("mac-address-bluetooth0", gAddress, 6);
  if (node) {
    ok = ok && node->setProperty("transport-encoding", &encoding, sizeof encoding) &&
               node->setProperty("transport-speed", &baud, sizeof baud);
    node->release();
  }
  if (chosen) chosen->release();
  if (!ok) return false;
  IOService *radio = new IOService;
  if (!radio) return false;
  if (!radio->init()) { radio->release(); return false; }
  radio->setName("bluetooth");
  ok = radio->setProperty("device_type", "bluetooth") &&
       radio->setProperty("transport-encoding", &encoding, sizeof encoding) &&
       radio->setProperty("transport-speed", &baud, sizeof baud) &&
       radio->setProperty("local-mac-address", gAddress, 6);
  if (!ok || !radio->attach(IOService::getPlatform())) { radio->release(); return false; }
  fRadio = radio;
  radio->registerService();
  return true;
}

void Sm8750Bluetooth::transportWake(void *context)
{
  static_cast<Sm8750Bluetooth *>(context)->fUartIrq.kick();
}

int Sm8750Bluetooth::transportPower(void *context, bool enabled)
{
  Sm8750Bluetooth *self = static_cast<Sm8750Bluetooth *>(context);
  if (!enabled) return ENOTSUP;
  IOLockLock(self->fLock);
  if (self->fSuspended) { IOLockUnlock(self->fLock); return ENETDOWN; }
  // Re-run hardware bring-up when a previous bring-up or runtime TX failure left the controller down.
  if ((!gB.up || self->fBootError) && self->fBootError != EAGAIN) {
    self->fWant = true;
    self->fBootError = EAGAIN;
    if (self->fTransport) qbt_transport_boot_pending();
  } else {
    self->fPowerRequest = true;
  }
  self->fUartIrq.kick();
  IOLockUnlock(self->fLock);
  return 0;
}

namespace {
// The owner retains bytes the tty cannot take. portPoll refuses to pop a FIFO
// snapshot unless it fits here, including when portSend polls RX while waiting.
uint8_t gStream[QBT_TTY_FIFO_BYTES];
}

void Sm8750Bluetooth::transportResult()
{
  if (!fBootError) {
    const bool freshBringup = (gB.port.raw != gStream);
    gB.port.raw = gStream;
    gB.port.rawCap = sizeof gStream;
    // Reset shim/stream state only on a fresh bring-up so a repeated healthy power query keeps live LE handles intact.
    if (freshBringup) {
      gB.port.rawHave = 0;
      fObserved = 0;
      fRxDecoder.reset();
      fShim->resetController();
    }
    uint32_t rb = 0;
    const bool wasAtt = fUartIrq.attached;
    const uint32_t spi = gArgs.baldur ? kBaldurSpiUart : kSpiUart14;
    const IOReturn irc = fUartIrq.bindAndAttach(gWin[kWinSe].va, rb, spi);
    if (!wasAtt) note("bt-irq: spi=%u intid=%u rc=%#x readback=%#x", spi, spi + 32u, irc, rb);
  } else {
    fUartIrq.mask(true);
  }
  setProperty("sm8750-bt-irq-active", fUartIrq.attached);
  qbt_transport_boot_result(fBootError, gB.setup.build, kOperBaud);
  setProperty("sm8750-bt-host-ready", fBootError == 0);
  note("bt-path1: H4 controller %s error=%d (fixed 3200000, IBS disabled)", fBootError ? "unavailable" : "ready", fBootError);
}

// LE Meta 0x3e: [0x3e][len][subevent][status][handle lo][handle hi]...; Disconnection Complete 0x05: [05][04][status][handle][reason].
void Sm8750Bluetooth::linkEvent(const uint8_t *ev, size_t bytes)
{
  const char *what = nullptr;
  unsigned status = 255, handle = 0xffff, extra = 0;
  if (bytes >= 6 && ev[0] == 0x3e && (ev[2] == 0x01 || ev[2] == 0x0a || ev[2] == 0x29)) {
    ++fLeConnections;
    what = "LE connection complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = bytes >= 7 ? ev[6] : 255;   // role
  } else if (bytes >= 13 && ev[0] == 0x3e && ev[2] == 0x07) {
    ++fLeLengthChanges;
    what = "LE data length change";
    status = 0;
    handle = le16(ev + 3) & 0xfffu;
    extra = le16(ev + 5);   // max TX octets
  } else if (bytes >= 8 && ev[0] == 0x3e && ev[2] == 0x0c) {
    ++fLePhyUpdates;
    what = "LE PHY update complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = ev[6];   // TX PHY
  } else if (bytes >= 6 && ev[0] == 0x05) {
    ++fDisconnections;
    what = "disconnection complete";
    status = ev[2];
    handle = le16(ev + 3) & 0xfffu;
    extra = ev[5];   // reason
  }
  if (what && ++fLinkEventsLogged <= 32)
    note("bt-lemask1: %s status=%02x handle=%03x %s=%u", what, status, handle,
         ev[0] == 0x05 ? "reason" : ev[2] == 0x07 ? "tx-octets" : ev[2] == 0x0c ? "tx-phy" : "role", extra);
}

void Sm8750Bluetooth::tracePush(const char *fmt, ...)
{
  char *slot = fTrace[fTracePos % kTraceCap];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(slot, 24, fmt, ap);
  va_end(ap);
  if (n < 0) slot[0] = '\0';
  ++fTracePos;
  if (fTraceCount < kTraceCap) ++fTraceCount;
}

void Sm8750Bluetooth::publishTrace()
{
  char buf[1024];
  size_t at = 0;
  buf[0] = '\0';
  const unsigned start = fTracePos >= fTraceCount ? (fTracePos - fTraceCount) : 0;
  for (unsigned i = 0; i < fTraceCount; ++i) {
    const char *e = fTrace[(start + i) % kTraceCap];
    const int w = snprintf(buf + at, sizeof(buf) - at, "%s%s", i ? " " : "", e);
    if (w <= 0 || size_t(w) >= sizeof(buf) - at) break;
    at += size_t(w);
  }
  setProperty("sm8750-bt-trace", buf);
  if (fShim) {
    char st[192];
    snprintf(st, sizeof st,
             "sess=%llu scanT=%u advT=%u scanTr=%llu hasLeF=%u leF=%02x%02x%02x%02x%02x%02x%02x%02x lastVsc=%04x(%02x,%02x,p%u)=%02x",
             fSessions, (unsigned)fShim->scanTrans, (unsigned)fShim->advRandTrans, fShim->scanTranslated,
             fShim->hasLeFeatures ? 1u : 0u,
             fShim->leFeatures[0], fShim->leFeatures[1], fShim->leFeatures[2], fShim->leFeatures[3],
             fShim->leFeatures[4], fShim->leFeatures[5], fShim->leFeatures[6], fShim->leFeatures[7],
             fShim->lastVscOp, fShim->lastVscSub1, fShim->lastVscSub2, fShim->lastVscPlen, fShim->lastVscStatus);
    setProperty("sm8750-bt-shim-state", st);
  }
}

void Sm8750Bluetooth::pump()
{
  Port &p = gB.port;
  const bool attached = qbt_transport_active();
  if (attached != fSessionActive) {
    if (attached) {
      ++fSessions;
      tracePush("OPEN#%llu", fSessions);
    } else {
      tracePush("CLOSE#%llu", fSessions);
      publishTrace();
      fShim->resetSession();
    }
    fSessionActive = attached;
  }
  auto deliverToTty = [&](const uint8_t *buf, size_t len) -> size_t {
    const size_t n = qbt_transport_receive(buf, uint32_t(len));
    fShimRxDelivered += n;
    return n;
  };
  auto drainShimRx = [&]() {
    if (fShim->rxFramer.pos != 0 || !fShim->rxAvailable()) return;
    (void)fShim->drainRx(deliverToTty);
  };
  auto flush = [&]() {
    (void)fShim->drainHeldRx(deliverToTty);
    drainShimRx();
    if (p.rawHave > fObserved) {
      fRxDecoder.feed(gStream + fObserved, p.rawHave - fObserved, [&](uint8_t type, const uint8_t *packet, size_t bytes) {
        if (!packet) return;
        ++fRxPackets;
        if (type == kH4Event && bytes >= 5 && packet[0] == kEvCommandComplete) {
          ++fCompletions;
          const uint16_t op = le16(packet + 3);
          const uint8_t st = bytes > 5 ? packet[5] : 255;
          tracePush("C:%04x=%02x", op, st);
          if (fCompletions <= 48 || (st != 0 && ++fNonZeroCcLogged <= 32))
            note("bt-path1: command complete opcode=%04x status=%02x", op, st);
        } else if (type == kH4Event && bytes >= 6 && packet[0] == 0x0f) {
          const uint8_t st = packet[2];
          const uint16_t op = le16(packet + 4);
          tracePush("S:%04x=%02x", op, st);
          if (st != 0 && ++fNonZeroCcLogged <= 32)
            note("bt-path1: command status opcode=%04x status=%02x", op, st);
        } else if (type == kH4Event && bytes >= 2 && !(packet[0] == 0x3e && bytes >= 3 && (packet[2] == 2 || packet[2] == 0x0d))) {
          tracePush("E:%02x(%02x)", packet[0], bytes >= 3 ? packet[2] : 0);
        }
        if (type == kH4Event && bytes >= 3 && packet[0] == 0x3e && (packet[2] == 2 || packet[2] == 0x0d)) ++fLeReports;
        if (type == kH4Event) linkEvent(packet, bytes);
      });
      fObserved = p.rawHave;
    }
    while (p.rawHave && !(fShim->rxFramer.pos == 0 && fShim->rxAvailable())) {
      const size_t taken = fShim->forwardRealRx(gStream, p.rawHave, [](const uint8_t *buf, size_t len) -> size_t {
        return qbt_transport_receive(buf, uint32_t(len));
      });
      if (!taken) break;
      memmove(gStream, gStream + taken, p.rawHave - taken);
      p.rawHave -= taken;
      fObserved -= taken;
      drainShimRx();
    }
  };
  flush();
  (void)portPoll(p);
  flush();
  if (!attached) {
    qbt_transport_finish_close();
  } else {
    size_t budget = QBT_TTY_FIFO_BYTES;
    while (budget > 0) {
      drainShimRx();
      const int action = fShim->pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
        const uint32_t cap = max < budget ? max : uint32_t(budget);
        if (!cap) return 0;
        const uint32_t got = qbt_transport_tx_take(dst, cap);
        budget -= got;
        return got;
      });
      if (!action) break;
      if (action == 2) {
        tracePush("V:%04x(%02x,%02x)=%02x", fShim->lastVscOp, fShim->lastVscSub1, fShim->lastVscSub2, fShim->lastVscStatus);
        drainShimRx();
        continue;
      }
      const uint32_t n = uint32_t(fShim->txHave);
      if (n >= 4 && fShim->txBuf[0] == 0x01u) {
        const uint16_t txOp = uint16_t(fShim->txBuf[1]) | (uint16_t(fShim->txBuf[2]) << 8);
        tracePush("T:%04x(%u)", txOp, fShim->txBuf[3]);
      }
      if (fShim->sawLeMaskThisFrame && fShim->leMaskCount <= 16)
        note("bt-lemask1: LE event mask %016llx -> %016llx", (unsigned long long)fShim->lastLeMaskFrom,
             (unsigned long long)fShim->lastLeMaskTo);
      ++fTxPackets;
      // Bounded 1000 ms per-frame GENI UART TX deadline (BtBringup.h portSend).
      const int rc = portSend(p, fShim->txBuf, n, 1000);
      fShim->consumeForwarded();
      if (rc && rc != kBtCancelled) {
        fBootError = EIO;
        note("bt-path1: H4 TX failed (%d); endpoint unavailable", rc);
        fUartIrq.mask(true);
        safeOff(gB, gHw, bringupOptions(4, false));
        gB.port.raw = nullptr;
        gB.port.rawHave = 0;
        fObserved = 0;
        fRxDecoder.reset();
        fShim->resetController();
        fSessionActive = false;
        qbt_transport_power_result(false, EIO, nullptr, kOperBaud);
        qbt_transport_finish_close();
        setProperty("sm8750-bt-host-ready", false);
        return;
      }
      (void)portPoll(p);
      flush();
    }
    if (__atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE)) {
      const bool wireIdle = !fShim->txPending() &&
                            !(detail::seRd(p, kGeniStatus) & kMCmdActive) &&
                            !(detail::seRd(p, kTxFifoStatus) & kTxWordsMask);
      if (wireIdle) (void)qbt_transport_wire_idle();
    }
  }
  if (nowUs() >= fNextStats) {
    fNextStats = nowUs() + 5000000;
    setProperty("sm8750-bt-h4-rx-bytes", p.rxBytes, 64);
    setProperty("sm8750-bt-h4-tx-bytes", p.txBytes, 64);
    setProperty("sm8750-bt-h4-completions", fCompletions, 64);
    setProperty("sm8750-bt-h4-le-reports", fLeReports, 64);
    setProperty("sm8750-bt-h4-le-connections", fLeConnections, 64);
    setProperty("sm8750-bt-h4-le-length-changes", fLeLengthChanges, 64);
    setProperty("sm8750-bt-h4-le-phy-updates", fLePhyUpdates, 64);
    setProperty("sm8750-bt-h4-disconnections", fDisconnections, 64);
    setProperty("sm8750-bt-h4-le-masks", fShim->leMaskCount, 64);
    setProperty("sm8750-bt-h4-le-masks-patched", fShim->leMaskPatched, 64);
    setProperty("sm8750-bt-h4-le-mask-from", fShim->lastLeMaskFrom, 64);
    setProperty("sm8750-bt-h4-le-mask-to", fShim->lastLeMaskTo, 64);
    setProperty("sm8750-bt-h4-le-ready-synth", fShim->leReadySynth, 64);
    setProperty("sm8750-bt-vsc-count", fShim->vscCount, 64);
    setProperty("sm8750-bt-h4-le-pb-fixed", fShim->leAclPbFixed, 64);
    setProperty("sm8750-bt-h4-adv-rand-replayed", fShim->advRandReplayed, 64);
    fUartIrq.publish(this);
    setProperty("sm8750-bt-h4-backpressure", p.backpressurePolls, 64);
    const auto &framing = fRxDecoder.stats();
    setProperty("sm8750-bt-h4-resyncs", framing.resyncs, 64);
    setProperty("sm8750-bt-h4-oversized", framing.oversized, 64);
    setProperty("sm8750-bt-h4-ibs", framing.ibs, 64);
    publishTrace();
    note("bt-path1: H4 stats rx=%llu tx=%llu packets=%llu/%llu completions=%llu LE-reports=%llu retained=%lu backpressure=%llu TX-timeouts=%u resyncs=%llu oversized=%llu IBS=%llu",
         p.rxBytes, p.txBytes, fRxPackets, fTxPackets, fCompletions, fLeReports, (unsigned long)p.rawHave, p.backpressurePolls, p.txTimeouts,
         framing.resyncs, framing.oversized, framing.ibs);
  }
}

void Sm8750Bluetooth::survey()
{
  char line[300];
  const bool codecOk = codecSelfCheck(line, sizeof line);
  note("codec self check: %s", line);

  stage(1, "GCC: the QUP wrapper's and SE's clocks, the SE clock source (read only)");
  const Clocks c = surveyClocks(load, false, gArgs.baldur);
  reportClocks(c);

  stage(2, "TLMM: the UART's pins and the PMU's WLAN_EN (read only)");
  const Pins p = surveyPins(load);
  reportPins(p);

  stage(3, "QUP wrapper and SE (read only, only when clocked; never the FIFO windows)");
  const Se s = surveySe(c, true, load, gArgs.baldur);
  reportSe(s, c);

  stage(4, "SMMU: the entries of the wrapper's stream 0x423 (read only)");
  const SmmuStream m = surveySmmu(kStreamQup2, [](uint32_t off) { return load(kSmmu + off); });
  reportSmmu(m);

  stage(5, "BT_EN over the SPMI observer channel (observer reads)");
  // The PMU lock keeps the Wi-Fi driver off the same peripheral meanwhile.
  gWcn.rails.bound_ms = 5000;
  const bool held = !sm8750_wcn_pmu_lock(&gWcn.rails, 1);
  gBtEn = readBtEn();
  if (held) sm8750_wcn_pmu_lock(&gWcn.rails, 0);
  gWcn.rails.bound_ms = 0;
  reportBtEn(gBtEn);

  // The summary (one line, also the sm8750-bt-survey property) and what it means for the next levels.
  bool pinsAsDt = true;
  for (unsigned i = kPinCts; i <= kPinRx; ++i) pinsAsDt = pinsAsDt && pinAsDt(kPins[i], decodePin(p.pin[i].cfg, p.pin[i].io));
  const int level = btEnLevel(gBtEn);
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const PinDecode wlan = decodePin(p.pin[kPinWlanEn].cfg, p.pin[kPinWlanEn].io);
  char summary[240];
  snprintf(summary, sizeof summary, "bt_en %s owner %s | wlan_en %u | se6 %s%s | uart pins %s | smmu 0x423 %s | codec %s",
           level < 0 ? "?" : level ? "high" : "low", gBtEn.read ? (gBtEn.owner == 0 ? "apps" : "other") : "?", wlan.out,
           c.seOn ? "clocked" : "unclocked", s.read ? (fw.protocol == kProtoUart ? " uart" : " NOT-uart") : "", pinsAsDt ? "as dt" : "not as dt",
           m.error ? "?" : !m.count ? "none" : ((m.found[0].s2cr >> 16) & 3u) == 1 ? "bypass" : "translate",
           codecOk ? "ok" : "FAILED");
  setProperty("sm8750-bt-survey", summary);
  note("summary: %s", summary);
  if (s.read && fw.protocol != kProtoUart)
    note("verdict: SE6 does not carry the UART protocol (protocol %u): stop; the boot chain configures SE6 differently than "
         "for Ubuntu", fw.protocol);
  else if (gBtEn.read && gBtEn.owner != 0)
    note("verdict: BT_EN's SPMI peripheral is owned by EE %u, not the apps processor: power-up cannot drive it from here", gBtEn.owner);
  else
    note("verdict: the UART %s; power-up %s", c.seOn ? "finds SE6 clocked already" : "votes SE6's clocks first",
         level == 1 ? "finds BT_EN already high (something powered the Bluetooth side)" : "raises BT_EN after the shared rails");
  stage(6, "the survey is done");
  note("survey: %llu MMIO loads, 0 MMIO stores; %u SPMI observer reads; %u pages mapped, %u map failures", (unsigned long long)gLoads,
       gSpmiReads, gPageCount, gMapFailures);
  {   // the SPMI lock every kext shares (Sm8750Spmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    sm8750spmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }
  unmapAll();
}

// One climb of the ladder (at start, and after every wake), under fLock; a pending sleep ends it at once (gAbort).
void Sm8750Bluetooth::levels()
{
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fBootError = EIO;
  ++fRuns;
  note("bring-up %u%s", fRuns, fRuns > 1 ? " (after a wake)" : "");
  if (!fTransport) return;
  if (!mapWindows()) {
    stage(-200, "the windows could not be mapped; nothing was written");
    transportResult();
    return;
  }
  const char *partition = nullptr;
  int rc = Sm8750BtFwNotReady;
  for (unsigned i = 0; i < 30 && rc == Sm8750BtFwNotReady && !hwCancelled(nullptr); ++i) {
    rc = sm8750_bt_firmware_open(&partition);
    if (rc == Sm8750BtFwNotReady) IOSleep(1000);
  }
  if (rc) {
    note("no firmware partition (%d: %s)", rc, sm8750_bt_firmware_error(rc));
    stage(-500, "bt-path3: firmware unavailable; no power/UART/controller attempted");
    transportResult();
    return;
  }
  if (!readAddress()) {
    sm8750_bt_firmware_close();
    stage(-500, "bt-path1: controller identity unavailable; bring-up refused");
    transportResult();
    return;
  }
  note("level 4: a private address is in this ADT: it will be set (never logged)");
  const Options o = bringupOptions(4, true);
  stage(200, "level 2: the shared rails and BT_EN");
  rc = powerOn(gB, gHw, o);
  reportPower(gB.power);
  writeSummary("level 2");
  if (rc) {
    stage(gB.power.step, "level 2 stopped here");
    note("level 2: FAILED at step %d (%s): BT_EN low, the rails put; nothing above this level ran", -gB.power.step,
         bringupErrorName(rc));
  }
  if (!rc) {
    stage(300, "level 3: the UART (clocks, source, engine, pins)");
    rc = uartUp(gB, gHw, o);
    reportUart(gB.uart, gB.port);
    writeSummary("level 3");
    if (rc) {
      stage(gB.uart.step, "level 3 stopped here");
      note("level 3: FAILED at step %d (%s): the UART stopped, BT_EN low, clocks and rails back", -gB.uart.step, bringupErrorName(rc));
    }
  }
  if (!rc) {
    stage(400, "level 4: the controller (HCI over the UART)");
    rc = controllerUp(gB, gHw, o, gFwIo, gNvm, sizeof gNvm);
    reportSetup(gB.setup, gB.port, true);
    writeSummary("level 4");
    if (rc) stage(-401, "level 4 stopped before the controller was set up");
  }
  fwDrop();
  sm8750_bt_firmware_close();
  memset(gAddress, 0, sizeof gAddress);
  gB.up = !rc;
  char state[160];
  snprintf(state, sizeof state, "%s step %d%s%s", !rc ? "up" : "FAILED", !rc ? gB.setup.step : sm8750_bt_stage, rc ? " " : "",
           rc ? bringupErrorName(rc) : "");
  setProperty("sm8750-bt-state", state);
  note("state: %s; rails %#x", state, sm8750_wcn_load(&sm8750_wcn_rails_state));
  if (!rc) stage(499, "the controller is up");
  fBootError = !rc && gB.setup.step == kStepLocalVersion ? 0 : EIO;
  if (fBootError) safeOff(gB, gHw, bringupOptions(4, false));
  transportResult();
}

void Sm8750Bluetooth::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.baldur && bootArg("sm8750-wifi", 0) >= 2) {
    for (unsigned i = 0; i < 150 && !(sm8750_wcn_load(&sm8750_wcn_rails_state) & SM8750_WCN_UP); ++i)
      IOSleep(100);
    note("baldur: WCN rails state before survey = %#x", sm8750_wcn_load(&sm8750_wcn_rails_state));
  }
  survey();
  IOLockLock(fLock);
  fWant = !fSuspended;
  for (;;) {
    while (fSuspended || (!fWant && !fPowerRequest && (!fTransport || fBootError))) {
      if (fTransport && !qbt_transport_active()) {
        if (fSessionActive) {
          fShim->resetSession();
          fSessionActive = false;
        }
        qbt_transport_finish_close();
      }
      IOLockSleep(fLock, &fWant, THREAD_UNINT);
    }
    if (fWant) {
      fWant = false;
      fPowerRequest = false;
      levels();
    }
    // A BlueTool request on an initialized controller only acknowledges the
    // current result. It never races or repeats firmware download.
    if (fPowerRequest) {
      fPowerRequest = false;
      transportResult();
    }
    bool slept = false, fastYield = false;
    if (fTransport && !fBootError && gB.up && !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE)) {
      const uint32_t obs = fUartIrq.wake.load();
      const uint64_t rxBefore = gB.port.rxBytes, txBefore = fTxPackets, shimBefore = fShimRxDelivered;
      pump();
      const bool rxPending = (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      const bool drainPending = __atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE) != 0;
      const bool attached = qbt_transport_active();
      const bool txWork = attached && fShim->hasTxWork();
      const bool idle = !fWant && !fPowerRequest && !fSuspended && !fBootError &&
                        !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE) &&
                        !gB.port.rawHave && !qbt_transport_tx_pending() &&
                        !txWork && !fShim->hasDrainableRx() && !drainPending;
      slept = fUartIrq.sleepIfIdle(idle, obs, rxPending);
      const bool rxNow = !slept && !fSuspended && gB.uart.clocked &&
                         (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      // Never put stalled/backpressured shim RX buffers into fastYield: let IOSleep(1) pace retries.
      fastYield = !slept && (gB.port.rxBytes != rxBefore || fTxPackets != txBefore ||
                             fShimRxDelivered != shimBefore || txWork ||
                             fWant || fPowerRequest || fSuspended ||
                             fUartIrq.wake.load() != obs ||
                             (rxNow && gB.port.rawHave < gB.port.rawCap));
    }
    if (!slept) {
      IOLockUnlock(fLock);
      if (!fastYield) IOSleep(1);  // GeniUart.h polled fallback if IRQ unattached, draining TX, or RX-backpressured
      IOLockLock(fLock);
    }
  }
}

void Sm8750Bluetooth::tearDownRadio(int err)
{
  fUartIrq.mask(true);
  safeOff(gB, gHw, bringupOptions(4, false));
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fBootError = err;
  fUartSuspended = false;
  setProperty("sm8750-bt-host-ready", false);
  if (fTransport) {
    fShim->resetController();
    fSessionActive = false;
    qbt_transport_power_result(false, err, nullptr, kOperBaud);
    qbt_transport_finish_close();
  }
}

// Off: whatever runs stops at its next poll, then everything this driver holds is let go (BtBringup.h safeOff). Synchronous: the
// engine's cancels, one SPMI write, the vote word and at most six rail transactions.
void Sm8750Bluetooth::quiesce(const char *why)
{
  __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
  IOLockLock(fLock);
  const bool wasUp = gB.up;
  tearDownRadio(ENETDOWN);
  fSuspended = true;
  __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
  IOLockUnlock(fLock);
  note("%s: the radio is off (%s; BT_EN low, the UART stopped, the clock votes and the rails let go; rails state %#x)", why,
       wasUp ? "it was up" : "it was not up", sm8750_wcn_load(&sm8750_wcn_rails_state));
}

IOReturn Sm8750Bluetooth::setPowerState(unsigned long state, IOService *)
{
  if (!fLock) return sm8750power::kAckNow;
  if (state == sm8750power::kOff) {
    __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
    IOLockLock(fLock);
    if (fSuspended) {
      __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
      IOLockUnlock(fLock);
      return sm8750power::kAckNow;
    }
    if (sleepMode(fTransport && !fBootError, gB.up, gB.power.high, gB.power.railsHeld, gB.port.baud) == SleepMode::kParkUart) {
      fUartIrq.mask(true);
      const int rc = uartSuspend(gB, gHw);
      if (rc == kBtOk) {
        fSuspended = true;
        fUartSuspended = true;
        __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
        const size_t buffered = gB.port.rawHave;
        IOLockUnlock(fLock);
        note("system sleep: UART parked at %u baud (BT_EN high, rails %#x kept, %zu RX bytes buffered)", gB.port.baud,
             sm8750_wcn_load(&sm8750_wcn_rails_state), buffered);
        return sm8750power::kAckNow;
      }
    }
    IOLockUnlock(fLock);
    quiesce("system sleep");
    return sm8750power::kAckNow;
  }
  IOLockLock(fLock);
  if (fSuspended) {
    fSuspended = false;
    if (fUartSuspended) {
      fUartSuspended = false;
      const int rc = uartResume(gB, gHw, bringupOptions(4, false));
      if (rc == kBtOk) {
        uint32_t rb = 0;
        (void)fUartIrq.bindAndAttach(gWin[kWinSe].va, rb, gArgs.baldur ? kBaldurSpiUart : kSpiUart14);
        fUartIrq.kick();
        const uint32_t ios = gB.uart.ios;
        const uint32_t baud = gB.port.baud;
        IOLockUnlock(fLock);
        note("system wake: UART restored at %u baud (IOS %08x, BT_EN high, rails %#x)", baud, ios,
             sm8750_wcn_load(&sm8750_wcn_rails_state));
        return sm8750power::kAckNow;
      }
      tearDownRadio(EIO);
      IOLockUnlock(fLock);
      note("system wake: UART resume FAILED (%d: %s); radio off", rc, bringupErrorName(rc));
      return sm8750power::kAckNow;
    }
    fWant = true;
    fBootError = EAGAIN;
    if (fTransport) qbt_transport_boot_pending();
    fUartIrq.kick();
    note("wake: the bring-up runs again");
  }
  IOLockUnlock(fLock);
  return sm8750power::kAckNow;
}

void Sm8750Bluetooth::systemWillShutdown(IOOptionBits specifier)
{
  if (fLock) quiesce("shutdown or restart");
  IOService::systemWillShutdown(specifier);
}
