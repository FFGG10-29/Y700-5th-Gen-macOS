// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Sm8750Sensors: the ADSP sensor hub of piano (SSC in msm/adsp/sensor_pd) for macOS 27, native at EL1, as a client of Sm8750Power's
// running DSP through package/include/Sm8750AdspContract.h (charging.md §9). Design, facts, ladder: docs/drivers/sensors.md. Never
// starts, stops or restarts the DSP, never votes a rail; requests follow DSP readiness (SensorsGuard.h, sensors.md §7).
//   sm8750-sensors=1  survey, read only: Sm8750Power's health (the DSP, the charger domain, the link) through the guard; the FastRPC
//                    channel registered (Sm8750Power answers the DSP's open, the state Linux keeps from boot; nothing is sent on it);
//                    a QRTR port following service 400 (no traffic); the sensor pack read from the ESP and checked; the apps SMMU's
//                    entries of the sensors PD's streams planned (loads only); the arena address checked, not mapped.
//   sm8750-sensors=2  + the FastRPC reverse file service (SensorsRpc.c): the arena mapped, the streams through a bypass bank, attach to
//                    the sensors PD, the listener, every DSP file call answered from the pack in memory, writes declined; the guard's
//                    tokens before the attach, its strikes after, its decline mode once off; between the attach and the listening a
//                    deadline and, at any stop, the session released first (sensors.md §7 rule 7: the PD is never left waiting).
//   sm8750-sensors=3  + the SNS client (SensorsClient.c): SUID lookups and attributes, the sensor list published; no stream.
//   sm8750-sensors=4  + the streams (SensorsStream.c, sensors.md §5c): the ambient light on change and the accelerometer at 10 Hz,
//                    each on a QRTR port (a QMI client) of its own, only while a consumer needs it (the light: native
//                    IOHIDEventService clients, the display on, the lid open; the accelerometer: sm8750-rotated, the display on, the
//                    cover detached); sm8750-sensors-lux, -edge, -seq published; joins the power tree: a system sleep
//                    disables both first (a port closed if the hub does not answer in time); an explicit disable ends them.
// Other arguments: sm8750-sensors-delay=S, -settle=S (0; optional diagnostic delay), -rpc-pa=ADDR (the arena; default the sensors' slice of the CDSP carveout,
// Sm8750DspMemory.h; 0: no file service), -bank=N (3),
// -smmu=0 (leave the SMMU alone), -nopack=1 (level 2 without a pack: every open fails, the paths are logged), -channel=0 (level 1
// does not register the channel), -log=0..2 (1), -rpc-frame=N (1: the file service's framing, SensorsRpc.h's SSR_FRAME_* bits: 1 Linux's
// metadata page with every invoke, 2 Linux's ctx numbering, 4 a thread id of its own; 0 PaganiSensors' framing, the 2026-11-14 control),
// -rpc-ladder=0 (an init2 answered with an error is not tried with the next framing), -rpc-deadline=S (15: the attach -> listening at
// most, then the session is released; 5..45); level 4: -als=0|1 (1: publish the native IOHIDEventService and stream while open; 0:
// never), -rotate=0|1|2 (1: follow sm8750-rotate; 2: always; 0: never), -accel-hz=N (10), -accel-batch=MS (0), -axes=a.. (a+y+x+z).
// Without sm8750-sensors the driver declines in probe() and maps nothing.
// Properties on the Sm8750Sensors service (stable; sensors.md §5 lists them with their units).
//
// Ambient light reference: DylanVanAssche/libssc 0cf77b93b55752da34dca2dcecc06fca8665184b
// (src/libssc-sensor-light.c): SSC "ambient_light" QMI 0x190 event 1025 reports calibrated
// illuminance in lux as an IEEE-754 float in data[0].
#include "Sm8750SensorsInternal.h"

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_sensors_stage = 0;
}

namespace sm8750sensors_int {

Args gArgs;
volatile uint32_t gMainEvents, gRpcEvents;
const uint32_t kSources[1 + SS_STREAMS] = {0, 1 + SS_LIGHT, 1 + SS_ACCEL};
ScClient *gClient;

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750Sensors: ", fmt, ap);
  va_end(ap);
}

void wake(volatile uint32_t *events, uint32_t bits)
{
  __atomic_fetch_or(events, bits, __ATOMIC_ACQ_REL);
  thread_wakeup((event_t)events);
}

namespace {

// ------------------------------------------------------------------------------------------------------------ arguments, time
uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-sensors", 0);
  if (gArgs.level > 4) gArgs.level = 4;
  gArgs.delay = bootArg("sm8750-sensors-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.settle = bootArg("sm8750-sensors-settle", 0);
  if (gArgs.settle > 600) gArgs.settle = 600;
  gArgs.bank = bootArg("sm8750-sensors-bank", PS_CONTEXT_BANK);
  gArgs.smmu = bootArg("sm8750-sensors-smmu", 1);
  gArgs.nopack = bootArg("sm8750-sensors-nopack", 0);
  gArgs.channel = bootArg("sm8750-sensors-channel", 1);
  gArgs.log = bootArg("sm8750-sensors-log", 1);
  if (gArgs.log > 2) gArgs.log = 2;
  uint64_t pa = 0;
  if (!PE_parse_boot_argn("sm8750-sensors-rpc-pa", &pa, sizeof pa)) pa = PS_ARENA_DEFAULT;   // 0 given: no arena
  gArgs.rpcPa = pa;
  gArgs.rpcFrame = bootArg("sm8750-sensors-rpc-frame", SSR_FRAME_DEFAULT) & 7u;
  gArgs.rpcLadder = bootArg("sm8750-sensors-rpc-ladder", 1) ? 1 : 0;
  gArgs.rpcDeadline = bootArg("sm8750-sensors-rpc-deadline", SSR_DEADLINE_MS / 1000);
  if (gArgs.rpcDeadline < 5) gArgs.rpcDeadline = 5;
  if (gArgs.rpcDeadline > 45) gArgs.rpcDeadline = 45;   // the sensor PD's watchdog fired 59 s after an attach left unserved
  gArgs.als = bootArg("sm8750-sensors-als", 1) ? 1 : 0;
  gArgs.rotate = bootArg("sm8750-sensors-rotate", 1);
  gArgs.accelCover = bootArg("sm8750-sensors-accel-cover", 0) == 1 && gArgs.rotate >= 2;
  gArgs.accelHz = bootArg("sm8750-sensors-accel-hz", SS_ACCEL_HZ);
  if (gArgs.accelHz < 1 || gArgs.accelHz > 100) gArgs.accelHz = SS_ACCEL_HZ;
  gArgs.accelBatch = bootArg("sm8750-sensors-accel-batch", 0);
  if (gArgs.accelBatch > 1000) gArgs.accelBatch = 1000;
  gArgs.conditionTrace = bootArg("sm8750-sensors-condition-trace", 0);
  gArgs.rotateAgent = bootArg("sm8750-rotate", 0);          // sm8750-rotated exits at 0
  gArgs.rotateTest = bootArg("sm8750-rotate-test", 0);      // 1: the agent takes its edges from a preference, not from here
  SfxAxes gyro, mag;
  sfx_axes_identity(&gArgs.axes);
  sfx_axes_identity(&gyro);
  sfx_axes_identity(&mag);
  gArgs.axesGiven = PE_parse_boot_arg_str("sm8750-sensors-axes", gArgs.axesText, sizeof gArgs.axesText);
  if (!gArgs.axesGiven) strlcpy(gArgs.axesText, PS_ACCEL_AXES, sizeof gArgs.axesText);
  gArgs.axesOk = sfx_axes_parse(gArgs.axesText, &gArgs.axes, &gyro, &mag) == 0;
  if (!gArgs.axesOk) {
    sfx_axes_identity(&gArgs.axes);
    sfx_axes_parse(PS_ACCEL_AXES, &gArgs.axes, &gyro, &mag);
  }
}

void stage(int32_t value, const char *what)
{
  sm8750_sensors_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint32_t waitEvents(volatile uint32_t *events, uint32_t ms)
{
  uint64_t deadline;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  for (;;) {
    uint32_t bits = __atomic_exchange_n(events, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    const uint64_t now = mach_absolute_time();
    if (now >= deadline) return 0;
    uint64_t left = 0;
    absolutetime_to_nanoseconds(deadline - now, &left);
    assert_wait_timeout((event_t)events, THREAD_UNINT, uint32_t(left / 1000000) + 1, kMillisecondScale);
    bits = __atomic_exchange_n(events, 0, __ATOMIC_ACQ_REL);
    if (bits) {clear_wait(current_thread(), THREAD_AWAKENED); return bits;}
    thread_block(THREAD_CONTINUE_NULL);
  }
}

// ------------------------------------------------------------------------------------------------------------ the guard
IOLock *gGuardLock;
SgGuard gGuard;

int guardState()
{
  IOLockLock(gGuardLock);
  const int s = gGuard.state;
  IOLockUnlock(gGuardLock);
  return s;
}
int guardMayRequest()
{
  IOLockLock(gGuardLock);
  const int ok = sg_may_request(&gGuard, nowMs());
  IOLockUnlock(gGuardLock);
  return ok;
}
void guardResult(int ok)
{
  IOLockLock(gGuardLock);
  sg_result(&gGuard, ok, nowMs());
  IOLockUnlock(gGuardLock);
}
int guardAdmit()
{
  IOLockLock(gGuardLock);
  sg_file_call(&gGuard, nowMs());
  const int serve = sg_serve_files(&gGuard);
  IOLockUnlock(gGuardLock);
  return serve;
}

// ------------------------------------------------------------------------------------------------------------ the file service
SsrCore *gCore;
Sm8750AdspChannel *gChannel;
volatile uint32_t gChannelUp, gChannelUps;

void channelState(void *, int up)   // Sm8750Power's DSP thread: record and wake only
{
  __atomic_store_n(&gChannelUp, up ? 1u : 0u, __ATOMIC_RELEASE);
  if (up) __atomic_fetch_add(&gChannelUps, 1u, __ATOMIC_ACQ_REL);
  if (gCore) ssr_core_channel(gCore, up);
  wake(&gRpcEvents, kEvChannel);
  wake(&gMainEvents, kEvChannel);
}
void channelReceive(void *, const uint8_t *data, uint32_t length)
{
  if (gCore) ssr_core_receive(gCore, data, length);
  wake(&gRpcEvents, kEvResponse);
}

uint64_t opNow(void *) { return nowMs(); }
int opSend(void *, const uint8_t *message, uint32_t length) { return sm8750_adsp_send(gChannel, message, length) ? -1 : 0; }
void opWait(void *, uint32_t ms) { waitEvents(&gRpcEvents, ms ? ms : 1); }
void opTrace(void *, const char *line) { note("rpc:%s%s", line[0] == ' ' ? "" : " ", line); }
void opPublish(void *)
{
  if (isBaldurAdsp() && gArena) flush_dcache64(reinterpret_cast<addr64_t>(gArena), 4096u, 0);
  dsb();
}
int opPrepare(void *) { return applySmmu(); }
int opPackSize(void *, uint64_t *size)
{
  const int32_t state = __atomic_load_n(&gPackState, __ATOMIC_ACQUIRE);
  if (state < 0) return SsrPackNotYet;
  *size = state == SL_OK ? gPackBytes : 0;
  return state == SL_OK ? SsrPackOk : state == SL_NOT_FOUND ? SsrPackAbsent : SsrPackError;
}
int opPackRead(void *, uint64_t offset, void *to, uint32_t length)
{
  if (!gPack || offset > gPackBytes || length > gPackBytes - offset) return -1;
  memcpy(to, gPack + offset, length);   // to: SensorsRpc's bounce buffer (normal memory)
  return 0;
}
void *opAlloc(void *, uint32_t bytes) { return IOMallocData(bytes); }
int opAdmit(void *) { return guardAdmit(); }
// Session identity belongs to the RPC thread, not to the guard's next generation.
uint32_t gRpcLink, gRpcCharger;
bool gRpcIdentity;
int opTellable(void *)
{
  Sm8750AdspHealth h;
  sm8750_adsp_health(&h);
  uint32_t baldurAdsp = 0;
  const bool ignoreCharger = PE_parse_boot_argn("baldur-adsp", &baldurAdsp, sizeof(baldurAdsp)) && baldurAdsp != 0;
  return gRpcIdentity && h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal &&
         (ignoreCharger || h.charger_pd == SG_CHARGER_UP) && h.link_generation == gRpcLink && h.charger_generation == gRpcCharger;
}
const SsrOps kRpcOps = {nullptr, opNow, opSend, opWait, opTrace, opPublish, opPrepare, opPackSize, opPackRead, opAlloc, opAdmit,
                        opTellable};

// ------------------------------------------------------------------------------------------------------------ the SNS ports
// Port 0 (gPort) carries the level-3 list; at level 4 each stream has a port of its own (a QMI client of its own at the hub). Every
// packet goes through one ring to the main thread, tagged with its port's source.
int gPort = -1;
struct Packet {
  uint32_t length, source;   // source: 0 the list, 1 + SS_LIGHT / SS_ACCEL
  uint8_t data[2048];
};
constexpr unsigned kRing = 32;
struct Ring {
  volatile uint32_t head, tail, dropped;   // head: the DSP thread's, tail: the main thread's
  Packet slot[kRing];
};
Ring *gRing;

void snsServer(void *, int, uint32_t, uint32_t, uint32_t) { wake(&gMainEvents, kEvSns); }
void snsReceive(void *context, uint32_t, uint32_t, const uint8_t *data, uint32_t length)   // the DSP thread: copy and wake
{
  if (!gRing || length > sizeof gRing->slot[0].data) return;
  const uint32_t head = __atomic_load_n(&gRing->head, __ATOMIC_RELAXED), tail = __atomic_load_n(&gRing->tail, __ATOMIC_ACQUIRE);
  if (head - tail >= kRing) {__atomic_fetch_add(&gRing->dropped, 1u, __ATOMIC_RELAXED); return;}
  Packet &p = gRing->slot[head % kRing];
  memcpy(p.data, data, length);
  p.length = length;
  p.source = context ? *static_cast<const uint32_t *>(context) : 0;
  __atomic_store_n(&gRing->head, head + 1, __ATOMIC_RELEASE);
  wake(&gMainEvents, kEvPacket);
}

Sm8750QrtrServer gSns;
volatile int gTypesDirty;
unsigned gSnsLines;

uint64_t scNow(void *) { return nowMs(); }
int scSend(void *, const uint8_t *data, uint32_t length)
{
  if (!gSns.up) return -1;
  return sm8750_qrtr_send(gPort, gSns.node, gSns.port, data, length) ? -1 : 0;
}
void scTrace(void *, const char *line)
{
  if (gArgs.log >= 2 || gSnsLines++ < 80) note("%s", line);
}
void scChanged(void *) { gTypesDirty = 1; }
const ScOps kScOps = {nullptr, scNow, scSend, scMayRequest, scResult, scTrace, scChanged};

// The power contract (Sm8750PowerContract.h): kOff asks the thread to disable the streams and acknowledge (at most kSleepWaitMs, then
// the ports of streams not off are closed); kOn lets them start again.
volatile uint32_t gAsleep, gAckDue;

// Retry released sessions with backoff; an unconfirmed release waits for a new channel.
void fileServiceStopped()
{
  static const char *const releases[] = {"no release needed", "released", "release refused", "release not answered", "release withheld"};
  const SsrStatus &s = gCore->status;
  const int r = s.release >= 0 && s.release <= SSR_RELEASE_WITHHELD ? s.release : 0;
  note("file service stopped: stage %d error %d frame %s inits %u: %s", s.stage, s.error, ssr_frame_name(s.frame), s.inits, releases[r]);
  guardResult(0);
  wake(&gMainEvents, kEvChannel);
}

}  // namespace

const Sm8750QrtrClient kSnsClient = {snsServer, snsReceive};
int scMayRequest(void *) { return guardMayRequest(); }
void scResult(void *, int ok) { guardResult(ok); }

}  // namespace sm8750sensors_int

using namespace sm8750sensors_int;

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Sensors : public IOService {
  OSDeclareDefaultStructors(Sm8750Sensors)
  void run();
  void runRpc();
  uint32_t runStreams(uint64_t now, int state, int reason, const Sm8750AdspHealth &h);
  void publishTypes();
  void publishStatus(const SgDsp &d, const Sm8750AdspHealth &h);
  static void mainThread(void *self, wait_result_t);
  static void rpcThread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Sensors, IOService)

IOService *Sm8750Sensors::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Sensors::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: sm8750-sensors=%u delay=%u settle=%u bank=%u smmu=%u rpc-pa=%#llx nopack=%u channel=%u log=%u", gArgs.level,
       gArgs.delay, gArgs.settle, gArgs.bank, gArgs.smmu, (unsigned long long)gArgs.rpcPa, gArgs.nopack, gArgs.channel, gArgs.log);
  note("a client of BaldurAdsp's DSP (Sm8750AdspContract.h): it never starts, stops or restarts the DSP");
  if (gArgs.level >= 2)
    note("file service: rpc-frame=%u (%s) ladder=%u deadline=%u s: a session that is not listening by then is released", gArgs.rpcFrame,
         ssr_frame_name(gArgs.rpcFrame), gArgs.rpcLadder, gArgs.rpcDeadline);
  if (gArgs.level >= 4)
    note("level 4: als=%u rotate=%u accel-hz=%u accel-batch=%u axes=%s%s; follows sm8750-rotate=%u sm8750-rotate-test=%u",
         gArgs.als, gArgs.rotate, gArgs.accelHz, gArgs.accelBatch, gArgs.axesText,
         gArgs.axesOk ? "" : " (not a map: the default " PS_ACCEL_AXES ")", gArgs.rotateAgent, gArgs.rotateTest);
  if (gArgs.level >= 4 && gArgs.accelCover)
    note("accel: bench acquisition with the cover allowed (sm8750-sensors-accel-cover=1); display, sleep and guard still gate it");
  if (gArgs.level == 4) registerFaultObserve();
  gSelf = this;
  setProperty("sm8750-sensors", gArgs.level, 32);
  registerService();   // consumers (sm8750-rotated) find the service by matching
  gGuardLock = IOLockAlloc();
  gCore = static_cast<SsrCore *>(IOMallocZeroData(sizeof(SsrCore)));
  gRing = static_cast<Ring *>(IOMallocZeroData(sizeof(Ring)));
  if (!gGuardLock || !gCore || !gRing || gArgs.bank < 3 || gArgs.bank > 8) {
    stage(-1, gArgs.bank < 3 || gArgs.bank > 8 ? "sm8750-sensors-bank must be 3..8 (the devicetree's compute banks)" : "no memory");
    return true;
  }
  SgConfig gc;
  sg_defaults(&gc);
  gc.settle_ms = gArgs.settle * 1000u;
  sg_init(&gGuard, &gc);
  // The arena first (level 2 only), then the core with its final configuration, then the channel: an open the DSP made already is
  // answered at the registration, and its state must find the core ready.
  const bool arena = mapArena();
  const SsrConfig cfg = {gArena, gArenaIova ? gArenaIova : gArgs.rpcPa, SSR_ARENA_BYTES, gBounce, 1 /* Linux's first client id */, gArgs.bank, gArgs.log,
                         gArgs.rpcFrame ? gArgs.rpcFrame : SSR_FRAME_PAG, gArgs.rpcLadder ? 0u : 1u, gArgs.rpcDeadline * 1000u, gShadow};
  ssr_core_init(gCore, &kRpcOps, &cfg);
  if (gArgs.channel || gArgs.level >= 2) {
    static const Sm8750AdspClient client = {channelState, channelReceive};
    gChannel = sm8750_adsp_channel(PS_GLINK_CHANNEL, 512, 16, 0 /* the DSP opens it */, &client, this);
    note("channel %s: %s", PS_GLINK_CHANNEL, gChannel ? "registered (the DSP's open is answered by BaldurAdsp)" : "NOT registered (taken or no slot)");
  }
  gPort = sm8750_qrtr_open(PS_QMI_SNS, SM8750_QRTR_ANY, &kSnsClient, const_cast<uint32_t *>(&kSources[0]));
  note("QRTR port for service %#x: %d", PS_QMI_SNS, gPort);
  if (gArgs.level >= 3) {
    gClient = static_cast<ScClient *>(IOMallocZeroData(sizeof(ScClient)));
    if (gClient) sc_init(gClient, &kScOps);
  }
  if (gArgs.level >= 4 && gClient && (gEngine = static_cast<SsEngine *>(IOMallocZeroData(sizeof(SsEngine))))) {
    SsConfig sc;
    ss_defaults(&sc);
    sc.accel_hz = gArgs.accelHz;
    sc.accel_batch_ms = gArgs.accelBatch;
    sc.axes = gArgs.axes;
    ss_init(gEngine, &kSsOps, &sc);
    for (int i = 0; i < SS_STREAMS; ++i) openStreamPort(i);
    setProperty("sm8750-sensors-edge", ps_edge_name(PS_EDGE_NONE));   // the level-4 interface from the start (sensors.md §5)
    setProperty("sm8750-sensors-seq", 0ull, 64);
  } else if (gArgs.level >= 4) {
    note("level 4: no memory for the streams");
  }
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Sensors::mainThread, this, &t) != KERN_SUCCESS) {stage(-1, "no thread"); return true;}
  thread_deallocate(t);
  if (gArgs.level >= 2) {
    if (!arena) {
      note("level %u: no file service: the arena: %s", gArgs.level, gArenaText);
    } else if (gChannel) {
      thread_t r = nullptr;
      if (kernel_thread_start(&Sm8750Sensors::rpcThread, this, &r) == KERN_SUCCESS) thread_deallocate(r);
      else note("no file service thread");
    }
  }
  return true;
}

void Sm8750Sensors::mainThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-sensors");
  static_cast<Sm8750Sensors *>(self)->run();
}

void Sm8750Sensors::rpcThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-sensors-rpc");
  static_cast<Sm8750Sensors *>(self)->runRpc();
}

void Sm8750Sensors::publishStatus(const SgDsp &d, const Sm8750AdspHealth &h)
{
  char line[200];
  snprintf(line, sizeof line, "stage %d up %u fatal %u/%u link %u charger_pd %#x gen %u%s%s", h.stage, h.dsp_up, h.fatal,
           h.fatal_reports, h.link_generation, h.charger_pd, h.charger_generation, h.crash[0] ? " crash: " : "", h.crash);
  setProperty("sm8750-sensors-dsp", line);
  IOLockLock(gGuardLock);
  const int state = gGuard.state, reason = gGuard.reason;
  IOLockUnlock(gGuardLock);
  setProperty("sm8750-sensors-guard", sg_state_name(state));
  setProperty("sm8750-sensors-guard-reason", sg_reason_name(reason));
  setProperty("sm8750-sensors-channel", uint64_t(__atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE)), 32);
  setProperty("sm8750-sensors-channel-ups", uint64_t(__atomic_load_n(&gChannelUps, __ATOMIC_ACQUIRE)), 32);
  if (gSns.up) snprintf(line, sizeof line, "node %u port %u instance %#x (generation %u)", gSns.node, gSns.port, gSns.instance, gSns.generation);
  else snprintf(line, sizeof line, "not announced (generation %u)", gSns.generation);
  setProperty("sm8750-sensors-sns", line);
  setProperty("sm8750-sensors-pack", gPackText);
  setProperty("sm8750-sensors-smmu", gSmmuText);
  setProperty("sm8750-sensors-arena", gArenaText);
  const SsrStatus &s = gCore->status;   // a snapshot for a line: a torn counter does no harm
  static const char *const releases[] = {"none", "done", "refused", "unanswered", "withheld"};
  char rpc[300];
  snprintf(rpc, sizeof rpc, "stage %d error %d attaches %u frame %s inits %u release %s calls %u opens %u missing %u reads %u refused %u "
           "declined %u bytes %llu%s%s", s.stage, s.error, s.attaches, ssr_frame_name(s.frame), s.inits,
           s.release >= 0 && s.release <= SSR_RELEASE_WITHHELD ? releases[s.release] : "?", s.calls, s.opens, s.missing, s.reads,
           s.refused, s.declined, (unsigned long long)s.bytes, s.note[0] ? " first missing " : "", s.note);
  setProperty("sm8750-sensors-rpc", rpc);
  if (gEngine) {
    const SsLight &l = gEngine->light;
    setProperty("sm8750-sensors-light-raw", uint64_t(l.raw_bits), 32);
    setProperty("sm8750-sensors-light-sample-valid", bool(l.sample_valid));
    setProperty("sm8750-sensors-light-status", uint64_t(gEngine->ch[SS_LIGHT].sample_status), 64);
    setProperty("sm8750-sensors-light-valid-samples", uint64_t(l.samples), 32);
    setProperty("sm8750-sensors-light-invalid-samples", uint64_t(l.invalid), 32);
    setProperty("sm8750-sensors-light-sample-ms", l.sample_ms, 64);
    setProperty("sm8750-sensors-light-valid-ms", l.valid_ms, 64);
    setProperty("sm8750-sensors-light-consumer", bool(gEngine->cond.light_consumer));
    if (OSDictionary *streams = OSDictionary::withCapacity(SS_STREAMS)) {
      for (int i = 0; i < SS_STREAMS; ++i) {
        char text[320];
        ss_status(gEngine, i, text, sizeof text);
        strlcat(text, "; consumer: ", sizeof text);
        strlcat(text, i == SS_LIGHT ? gLightWhy : gAccelWhy, sizeof text);
        if (OSString *v = OSString::withCString(text)) {
          streams->setObject(ss_stream_name(i), v);
          v->release();
        }
      }
      setProperty("sm8750-sensors-streams", streams);
      streams->release();
    }
  }
  (void)d;
}

void Sm8750Sensors::publishTypes()
{
  if (!gClient) return;
  OSDictionary *dict = OSDictionary::withCapacity(SC_TYPES);
  if (!dict) return;
  for (unsigned i = 0; i < SC_TYPES; ++i) {
    const ScSensor &s = gClient->sensor[i];
    char line[160];
    if (!gClient->up) snprintf(line, sizeof line, "service not announced");
    else if (s.lookup != SC_LOOKUP_ANSWERED) snprintf(line, sizeof line, "pending");
    else if (s.lookup_gave_up) snprintf(line, sizeof line, "no answer");
    else if (!s.found) snprintf(line, sizeof line, "none");
    else if (s.attr != SC_ATTR_READ) snprintf(line, sizeof line, "found %u%s, attributes %s", s.found, s.more ? "+" : "",
                                              s.attr == SC_ATTR_GAVE_UP ? "not read" : "pending");
    else {
      const SscAttrs &a = s.attrs;
      const int32_t low = a.rate_count ? sfx_milli(a.rates[0]) / 1000 : 0, high = a.rate_count ? sfx_milli(a.rates[a.rate_count - 1]) / 1000 : 0;
      snprintf(line, sizeof line, "found %u%s: %s (%s), available %d, %s, rates %d-%d Hz", s.found, s.more ? "+" : "", a.name, a.vendor,
               a.available, a.stream_type == SSC_STREAM_ON_CHANGE ? "on change" : a.stream_type == SSC_STREAM_STREAMING ? "streaming" : "other",
               low, high);
    }
    if (OSString *v = OSString::withCString(line)) {
      dict->setObject(sc_type_name[i], v);
      v->release();
    }
  }
  setProperty("sm8750-sensors-types", dict);
  dict->release();
}

void Sm8750Sensors::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  stage(1, "survey: health, the channel, the SNS service, the SMMU entries (loads only), the pack");
  surveySmmu();
  note("arena: %s", gArenaText);
  loadPack();
  stage(2, gArgs.level >= 2 ? "survey done; the file service waits for the guard" : "survey done (level 1: nothing else runs)");
  Sm8750AdspHealth last;
  bzero(&last, sizeof last);
  int lastState = -1;
  uint64_t published = 0;
  bool first = true;
  uint32_t waitMs = gClient ? 250 : 1000;
  if (gEngine) {   // joined once this loop runs, so that a sleep's kOff always finds the thread that acknowledges it
    const IOReturn r = sm8750power::join(this);
    note("streams: joined the power tree (%#x): a system sleep disables them first", r);
  }
  for (;;) {
    waitEvents(&gMainEvents, waitMs);
    const uint64_t t = nowMs();
    Sm8750AdspHealth h;
    sm8750_adsp_health(&h);
    SgDsp d = sensors_dsp_of(&h);
    uint32_t baldurAdsp = 0;
    if (PE_parse_boot_argn("baldur-adsp", &baldurAdsp, sizeof(baldurAdsp)) && baldurAdsp && h.dsp_up && !h.fatal) {
      d.charger_state = SG_CHARGER_UP;
      d.crash = nullptr;
    }
    IOLockLock(gGuardLock);
    const bool generationChanged = gGuard.started &&
        (d.link_generation != gGuard.link0 || d.charger_ups != gGuard.charger_ups0);
    const int state = sg_observe(&gGuard, &d, t), reason = gGuard.reason;
    IOLockUnlock(gGuardLock);
    if (first || h.stage != last.stage || h.dsp_up != last.dsp_up || h.fatal != last.fatal || h.fatal_reports != last.fatal_reports ||
        h.link_generation != last.link_generation || h.charger_pd != last.charger_pd || h.charger_generation != last.charger_generation ||
        strncmp(h.crash, last.crash, sizeof h.crash)) {
      note("dsp: stage %d up %u fatal %u/%u link %u charger_pd %#x gen %u%s%s%s", h.stage, h.dsp_up, h.fatal, h.fatal_reports,
           h.link_generation, h.charger_pd, h.charger_generation, h.crash[0] ? " crash: " : "", h.crash,
           h.crash[0] && sg_crash_is_sensors(h.crash) ? " (the sensor framework)" : "");
      last = h;
    }
    if (state != lastState) {
      note("guard: %s%s%s", sg_state_name(state), state == SG_OFF ? ": " : "", state == SG_OFF ? sg_reason_name(reason) : "");
      lastState = state;
    }
    if (generationChanged || (state == SG_WAIT && reason != SG_REASON_NONE)) {
      if (gClient) sc_service(gClient, 0, gSns.generation);
      gSns.up = 0;
      for (int i = 0; gEngine && i < SS_STREAMS; ++i) {
        ss_service(gEngine, i, 0, gStreamServer[i].generation);
        gStreamServer[i].up = 0;
      }
    }
    Sm8750QrtrServer s;
    if (state != SG_WAIT && gPort >= 0 && !sm8750_qrtr_server(gPort, &s) && (s.generation != gSns.generation || s.up != gSns.up)) {
      gSns = s;
      note("SNS service %#x: %s node %u port %u instance %#x (generation %u)", PS_QMI_SNS, s.up ? "announced at" : "not announced,", s.node,
           s.port, s.instance, s.generation);
      if (gClient) sc_service(gClient, s.up, s.generation);
    }
    if (gClient) {
      while (gRing->tail != __atomic_load_n(&gRing->head, __ATOMIC_ACQUIRE)) {
        const Packet &p = gRing->slot[gRing->tail % kRing];
        if (!p.source) sc_receive(gClient, p.data, p.length);
        else if (gEngine && p.source <= SS_STREAMS) ss_receive(gEngine, int(p.source) - 1, p.data, p.length);
        __atomic_store_n(&gRing->tail, gRing->tail + 1, __ATOMIC_RELEASE);
      }
      if (state == SG_RUN || state == SG_BACKOFF) sc_tick(gClient);
      if (gTypesDirty) {
        gTypesDirty = 0;
        publishTypes();
        if (sc_settled(gClient)) note("sensor list settled (sm8750-sensors-types)");
      }
    }
    if (gEngine) waitMs = runStreams(t, state, reason, h);
    if (first || t - published >= 1000) {
      publishStatus(d, h);
      published = t;
    }
    first = false;
  }
}

// Level 4, on the main thread after the list: the guard's word, the ports, the list's sensors, the conditions, a sleep under way, then
// the engine's tick. Returns how long the thread may wait: 250 ms while the display is on or a stream is busy (the conditions are
// polled), 1 s at rest with the display off, shorter when the engine has a deadline, 20 ms while a sleep waits for the disables.
uint32_t Sm8750Sensors::runStreams(uint64_t t, int state, int reason, const Sm8750AdspHealth &h)
{
  static bool closedAfterStrike;
  static uint32_t engineAsleep;
  static uint64_t sleepSince, reopenAt;
  const uint32_t asleep = __atomic_load_n(&gAsleep, __ATOMIC_ACQUIRE);
  if (state == SG_OFF && !gEngine->off) ss_off(gEngine);
  if (gEngine->off) {
    stopAlsService();
    // The ports that carried a request are closed (the hub forgets their streams) only while the DSP may still be told: the strike
    // was ours or the charger's restart, the DSP is up without a fatal sign and the charger domain up again.
    const bool tellable = reason == SG_REASON_ERRORS || reason == SG_REASON_FILE_STORM || reason == SG_REASON_DISABLED ||
                          reason == SG_REASON_CHARGER || reason == SG_REASON_FILES;
    if (!closedAfterStrike && tellable && h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal && h.charger_pd == SG_CHARGER_UP) {
      ss_close_all(gEngine);
      closedAfterStrike = true;
    }
    if (__atomic_exchange_n(&gAckDue, 0u, __ATOMIC_ACQ_REL)) acknowledgeSetPowerState();
    return 1000;
  }
  // A port the engine closed (a sleep's wait ran out, a new default sensor) is opened again, never during a sleep.
  for (int i = 0; i < SS_STREAMS; ++i) {
    if (gStreamPort[i] < 0 && !asleep && t >= reopenAt) {
      openStreamPort(i);
      if (gStreamPort[i] < 0) reopenAt = t + 5000;
    }
    Sm8750QrtrServer s;
    if (state != SG_WAIT && gStreamPort[i] >= 0 && !sm8750_qrtr_server(gStreamPort[i], &s) &&
        (s.generation != gStreamServer[i].generation || s.up != gStreamServer[i].up)) {
      gStreamServer[i] = s;
      ss_service(gEngine, i, s.up, s.generation);
    }
  }
  ss_from_list(gEngine, gClient);
  const SsConditions c = readConditions(t);
  ss_conditions(gEngine, &c);
  if (asleep != engineAsleep) {
    engineAsleep = asleep;
    sleepSince = t;
    ss_sleep(gEngine, int(asleep));
    note("streams: %s", asleep ? "system sleep: disabling them" : "awake");
  }
  ss_tick(gEngine);
  syncAlsService();
  if (asleep && __atomic_load_n(&gAckDue, __ATOMIC_ACQUIRE)) {
    const bool idle = ss_idle(gEngine) != 0;
    if (!idle && t - sleepSince < kSleepWaitMs) return 20;
    // Not off in time: their ports are closed (the hub drops a gone client's requests).
    if (!idle) ss_force_off(gEngine);
    note("streams: ready for the sleep after %llu ms%s", (unsigned long long)(t - sleepSince), idle ? "" : " (ports closed)");
    __atomic_store_n(&gAckDue, 0u, __ATOMIC_RELEASE);
    acknowledgeSetPowerState();
  }
  uint32_t wait = c.display != 0 || !ss_idle(gEngine) || !sc_settled(gClient) ? 250 : 1000;
  const uint64_t due = ss_deadline(gEngine);
  if (due && due <= t) wait = 10;
  else if (due && due - t < wait) wait = due - t < 10 ? 10 : uint32_t(due - t);
  return wait;
}

// The power contract (Sm8750PowerContract.h, docs/power.md §4): kOff is acknowledged by the thread once both streams are disabled (at
// most kSleepWaitMs: then the ports of those not off are closed); kOn lets them start again (fresh sessions: the room's light at once).
IOReturn Sm8750Sensors::setPowerState(unsigned long state, IOService *)
{
  if (!gEngine) return kIOPMAckImplied;
  if (state == sm8750power::kOff) {
    if (__atomic_load_n(&gAsleep, __ATOMIC_ACQUIRE)) return kIOPMAckImplied;
    __atomic_store_n(&gAckDue, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAsleep, 1u, __ATOMIC_RELEASE);
    wake(&gMainEvents, kEvPower);
    return (kSleepWaitMs + 1200) * 1000;   // microseconds: the thread acknowledges within kSleepWaitMs
  }
  __atomic_store_n(&gAsleep, 0u, __ATOMIC_RELEASE);
  wake(&gMainEvents, kEvPower);
  return kIOPMAckImplied;
}

void Sm8750Sensors::runRpc()
{
  // Level 2: a pack first (or sm8750-sensors-nopack=1), then the guard's word before each bring-up call, its strikes after.
  while (__atomic_load_n(&gPackState, __ATOMIC_ACQUIRE) < 0) waitEvents(&gRpcEvents, 1000);
  if (gPackState != SL_OK && !gArgs.nopack) {
    note("file service: not started without a valid pack (%s); sm8750-sensors-nopack=1 serves an empty one", gPackText);
    return;
  }
  stage(3, "the file service: attach when the guard allows, then serve");
  bool parked = false;
  for (;;) {
    const int state = guardState();
    const bool serving = gCore->status.stage >= SsrStListen;
    // Between the attach and the listening the sensor PD may already wait for us: the bring-up goes on without tokens and ends at the
    // guard's strike or the deadline with the session released (SensorsRpc.c), so no PD thread is left waiting into its watchdog.
    if (ssr_core_bringing_up(gCore)) {
      if (state == SG_OFF || ssr_core_overdue(gCore)) {
        ssr_core_abort(gCore, state == SG_OFF ? "the guard is off before the listening" : "the listener was not up within the deadline");
        fileServiceStopped();
        continue;
      }
      if (state == SG_WAIT) {
        waitEvents(&gRpcEvents, 100);
        continue;
      }
    } else if (!serving) {
      if (state == SG_OFF) {
        if (!parked) {
          IOLockLock(gGuardLock);
          const int reason = gGuard.reason;
          IOLockUnlock(gGuardLock);
          note("file service: not attaching (the guard is off: %s)", sg_reason_name(reason));
        }
        parked = true;
        waitEvents(&gRpcEvents, 60000);
        continue;
      }
      if (state != SG_RUN || (gCore->status.stage >= SsrStPack && !guardMayRequest())) {
        waitEvents(&gRpcEvents, 250);
        continue;
      }
    }
    if (gCore->status.stage < 0) {
      if (state != SG_RUN) { waitEvents(&gRpcEvents, 250); continue; }
      if (!ssr_core_retry(gCore) &&
          __atomic_load_n(&gCore->link_changes, __ATOMIC_ACQUIRE) == gCore->seen_changes) {
        waitEvents(&gRpcEvents, 1000);
        continue;
      }
    }
    if (!gCore->attached) {
      Sm8750AdspHealth h;
      sm8750_adsp_health(&h);
      gRpcIdentity = h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal;
      gRpcLink = h.link_generation;
      gRpcCharger = h.charger_generation;
    }
    const uint32_t attaches = gCore->status.attaches;
    if (!ssr_core_step(gCore)) {
      fileServiceStopped();
      continue;
    }
    if (gCore->status.attaches != attaches) guardResult(gCore->status.stage >= SsrStAttach);
  }
}
