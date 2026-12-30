// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750Dwc3Internal.h"

using namespace sm8750usb;

namespace dwc3_internal {

LogTail gLog;
volatile int gRewindRequest;   // 1 replay, 2 from now: set by the monitor, applied by the USB thread (the tail's only user)
struct selinfo gSelRead, gSelWrite;
bool gUserOpen;

namespace {
char gLine[256], gEdit[256];
uint32_t gEditLen;
bool gLineReady;
int gMajor = -1;
void *gDevNode;

bool parseNumber(const char *&s, uint64_t *out)
{
  while (*s == ' ') ++s;
  uint64_t v = 0;
  unsigned base = 10, digits = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
  for (;; ++s) {
    unsigned d;
    if (*s >= '0' && *s <= '9') d = unsigned(*s - '0');
    else if (base == 16 && *s >= 'a' && *s <= 'f') d = unsigned(*s - 'a' + 10);
    else if (base == 16 && *s >= 'A' && *s <= 'F') d = unsigned(*s - 'A' + 10);
    else break;
    v = v * base + d;
    ++digits;
  }
  *out = v;
  return digits > 0;
}

bool word(const char *&s, const char *w)
{
  while (*s == ' ') ++s;
  size_t n = strlen(w);
  if (strncmp(s, w, n) || (s[n] && s[n] != ' ')) return false;
  s += n;
  return true;
}

void dumpEntry(IORegistryEntry *e, unsigned depth, unsigned max)
{
  if (gAbort) return;
  char indent[66];
  unsigned n = depth * 2 < sizeof indent - 2 ? depth * 2 : sizeof indent - 2;
  for (unsigned i = 0; i < n; ++i) indent[i] = ' ';
  indent[n] = 0;
  IOService *service = OSDynamicCast(IOService, e);
  cprintf("%s+-o %s  <class %s%s>\n", indent, e->getName(gIOServicePlane), e->getMetaClass()->getClassName(),
          service && service->getBusyState() ? ", busy" : "");
  if (depth >= max) return;
  OSIterator *children = e->getChildIterator(gIOServicePlane);
  if (!children) return;
  while (OSObject *o = children->getNextObject()) {
    if (IORegistryEntry *c = OSDynamicCast(IORegistryEntry, o)) dumpEntry(c, depth + 1, max);
    if (gAbort) break;
  }
  children->release();
}

void peek(uint64_t pa, uint64_t count)
{
  if (pa & 3) { cprintf("peek: address must be 4-byte aligned\n"); return; }
  if (!count) count = 4;
  if (count > 256) count = 256;
  Region r = {};
  if (!mapRegion(r, pa, count * 4)) { cprintf("peek: cannot map %#llx\n", pa); return; }
  for (uint64_t i = 0; i < count; ++i) {
    if (!(i % 4)) cprintf("%s%010llx:", i ? "\n" : "", pa + 4 * i);
    cprintf(" %08x", rd32(r.va + uintptr_t(4 * i)));
  }
  cprintf("\n");
  r.map->release();
}

// ABL boots the installed OS after a reset unless the PMIC restart reason says otherwise: byte 0x48 of the SID 0 SDAM
// (PPID 0x071), bits 1-7 (2 = bootloader), bit 0 kept. The same SPMI arbiter v7 access as k27 0057's baldur-reset-to, here
// for one reset on request, so an installed system (no baldur-reset-to) can be sent to ABL fastboot from the Mac.
int setRestartReason(uint8_t reason)
{
  using namespace sm8750hw;
  constexpr uint32_t kPpid = 0x071, kOffset = 0x48;
  Region core = {}, cnfg = {}, v8Map = {}, v8Bus1 = {}, obsv = {}, chnl = {};
  int err = 0;
  uint32_t apid = 0, count = 0;
  bool isV8 = false;
  if (!mapRegion(core, kSpmiCore, 0x3000)) {
    err = -1;
  } else {
    const uint32_t ver = rd32(core.va);
    if (ver >= kSpmiV8VersionMin) {
      isV8 = true;
      const uint32_t b0 = rd32(core.va + 4) & 0x1fffu, b1 = rd32(core.va + 8) & 0x1fffu;
      count = b0 + b1;
      if (!b0 || count > 8192 || !mapRegion(v8Map, kSpmiV8ChnlMap, 0x8000) ||
          !mapRegion(cnfg, kSpmiV8Bus0Owner, 0x8000) || !mapRegion(v8Bus1, kSpmiV8Bus1Owner, 0x8000)) {
        err = -2;
      } else {
        for (apid = 0; apid < count; apid++) {
          const uint32_t entry = rd32(v8Map.va + 4 * apid);
          const uint32_t own = (apid < b0 ? rd32(cnfg.va + 4 * apid) : rd32(v8Bus1.va + 4 * (apid - b0))) & 7u;
          if (entry && (entry & 0x1fffu) == kPpid && own == 0) break;
        }
        if (apid == count) err = -3;
        else if (!mapRegion(obsv, kSpmiV8Obs + 0x20ull * apid, 0x20) ||
                 !mapRegion(chnl, kSpmiV8Chnl + uint64_t(kSpmiV8ChnlStride) * apid, 0x20)) err = -4;
      }
    } else if (!mapRegion(cnfg, kSpmiCnfg, 0x1000)) {
      err = -1;
    } else if (count = rd32(core.va + 4) & 0x7ffu, (ver >> 28) != 7 || !count || count > 1024) {
      err = -2;
    } else {
      for (apid = 0; apid < count; apid++) {
        const uint32_t map = rd32(core.va + 0x2000 + 4 * apid);
        if (map && ((map >> 8) & 0xfffu) == kPpid && (rd32(cnfg.va + 4 * apid) & 7u) == 0) break;
      }
      if (apid == count) err = -3;
      else if (!mapRegion(obsv, kSpmiObs + 0x20ull * apid, 0x20) ||
               !mapRegion(chnl, kSpmiChnl + uint64_t(kSpmiChnlStride) * apid, 0x20)) err = -4;
    }
  }
  // The three transactions (read, write, read back) are Sm8750Spmi.h's, each under the SPMI lock every kext shares.
  const uintptr_t o = obsv.va, c = chnl.va;
  auto obsRd = [o](uint32_t off) { return rd32(o + off); };
  auto obsWr = [o](uint32_t off, uint32_t v) { wr32(o + off, v); };
  auto chnRd = [c](uint32_t off) { return rd32(c + off); };
  auto chnWr = [c](uint32_t off, uint32_t v) {
    wr32(c + off, v);
    if (off == sm8750spmi::kCmd) dsb();
  };
  auto spin = [](unsigned us) { IODelay(us); };
  if (!err && isV8) {
    uint8_t oType[2] = {}, cType[2] = {};
    if (sm8750spmi::read(obsRd, obsWr, spin, 0x04, oType, 2) != sm8750spmi::Result::ok ||
        sm8750spmi::read(chnRd, chnWr, spin, 0x04, cType, 2) != sm8750spmi::Result::ok ||
        oType[0] != cType[0] || oType[1] != cType[1])
      err = -7;
  }
  uint8_t old = 0;
  if (!err && sm8750spmi::read(obsRd, obsWr, spin, uint8_t(kOffset), &old, 1) != sm8750spmi::Result::ok) err = -5;
  if (!err) {
    const uint8_t value = uint8_t((old & 1) | uint8_t(reason << 1));
    if (sm8750spmi::write(chnRd, chnWr, spin, uint8_t(kOffset), &value, 1) != sm8750spmi::Result::ok) err = -6;
    uint8_t now = 0;
    (void)sm8750spmi::read(obsRd, obsWr, spin, uint8_t(kOffset), &now, 1);
    cprintf("SDAM restart reason %#04x -> %#04x (APID %u)\n", old, now, apid);
  }
  Region *all[] = {&core, &cnfg, &v8Map, &v8Bus1, &obsv, &chnl};
  for (Region *r : all)
    if (r->map) r->map->release();
  return err;
}

void execute(const char *line)
{
  const char *s = line;
  gAbort = false;
  uint64_t a = 0, b = 0;
  if (word(s, "help") || word(s, "?")) {
    cprintf("Sm8750Dwc3 kernel monitor. Commands:\n"
            "  log            replay the retained console log from its oldest byte\n"
            "  live on|off    the live log stream on this port (output of commands is always sent)\n"
            "  echo on|off    echo typed characters\n"
            "  usb            controller and channel state\n"
            "  usb cold [sim M]  a cold start of the controller now (sm8750-usb-cold), after the test hook M (sm8750-usb-cold-sim)\n"
            "  spmi           the SPMI lock every kext shares: its owner now, every kext's counts, this kext's\n"
            "  ioreg [depth]  the IOService plane (default and limit: depth 32); Ctrl-C stops it\n"
            "  peek PA [n]    n 32-bit words at physical address PA (uncached mapping)\n"
            "  poke PA V      write V at PA (needs sm8750-usb-poke=1)\n"
            "  args           kernel boot arguments\n"
            "  uptime         time since boot\n"
            "  reset          restart through PSCI (with baldur-reset-to, back to ABL fastboot)\n"
            "  reset fastboot restart into ABL fastboot (sets the PMIC restart reason first)\n"
            "  panic          panic on purpose\n");
  } else if (word(s, "log")) {
    gRewindRequest = 1;
    gLive = true;
  } else if (word(s, "live")) {
    gLive = !word(s, "off");
    cprintf("live log %s\n", gLive ? "on" : "off");
    if (gLive) gRewindRequest = 2;
  } else if (word(s, "echo")) {
    gEcho = !word(s, "off");
  } else if (word(s, "usb")) {
    if (word(s, "cold")) {   // the USB thread does it in 0.5 s, after this reply went out; the link drops and the Mac enumerates again
      uint64_t mask = 0;
      if (word(s, "sim") && (!parseNumber(s, &mask) || mask > cold::kSimAll)) { cprintf("usb cold [sim MASK]: MASK 0..%#x\n", cold::kSimAll); return; }
      gColdAskAtMs = nowNs() / 1000000 + 500;
      __atomic_store_n(&gColdAsk, 0x80000000u | uint32_t(mask), __ATOMIC_RELEASE);
      usbKick();
      cprintf("cold restart in 0.5 s (test hook %#llx): the link drops now; usb-console.py reconnects once the Mac enumerates again\n",
              (unsigned long long)mask);
      return;
    }
    usbStatus();
  } else if (word(s, "spmi")) {   // Sm8750Spmi.h: the shared words (every kext's counts) and this kext's own
    char line[300], owner[5];
    sm8750_spmi_tag_text(__atomic_load_n(&sm8750_spmi_words.owner, __ATOMIC_ACQUIRE), owner);
    cprintf("SPMI lock: owner now %s, depth %u\n", owner, sm8750_spmi_words.depth);
    sm8750spmi::format(line, sizeof line, Sm8750SpmiLineAll);
    cprintf("%s\n", line);
    sm8750spmi::format(line, sizeof line, Sm8750SpmiLineOurs);
    cprintf("Sm8750Dwc3's: %s\n", line);
  } else if (word(s, "ioreg")) {
    if (!parseNumber(s, &a) || a > 32) a = 32;
    dumpEntry(IORegistryEntry::getRegistryRoot(), 0, unsigned(a));
  } else if (word(s, "peek")) {
    if (!parseNumber(s, &a)) { cprintf("peek PA [count]\n"); return; }
    if (!parseNumber(s, &b)) b = 4;
    peek(a, b);
  } else if (word(s, "poke")) {
    if (!gArgs.poke) { cprintf("poke: boot with sm8750-usb-poke=1\n"); return; }
    if (!parseNumber(s, &a) || !parseNumber(s, &b) || (a & 3)) { cprintf("poke PA VALUE (PA 4-byte aligned)\n"); return; }
    if (a >= sm8750hw::kQscratch && a < sm8750hw::kQscratch + 0x100 && gQs.va) {   // the glue: through the sleep guard
      const bool now = qsWrite(uint32_t(a - sm8750hw::kQscratch), uint32_t(b));
      cprintf("%010llx <- %08x %s, reads %08x\n", a, uint32_t(b), now ? "written" : "recorded for the wake (asleep or unclocked)",
              rd32(gQs.va + uintptr_t(a - sm8750hw::kQscratch)));
      return;
    }
    Region r = {};
    if (!mapRegion(r, a, 4)) { cprintf("poke: cannot map %#llx\n", a); return; }
    wr32(r.va, uint32_t(b));
    dsb();
    cprintf("%010llx <- %08x, reads %08x\n", a, uint32_t(b), rd32(r.va));
    r.map->release();
  } else if (word(s, "args")) {
    cprintf("%s\n", PE_boot_args());
  } else if (word(s, "uptime")) {
    const uint64_t ns = nowNs();
    cprintf("%llu.%03llu s\n", ns / 1000000000ull, ns / 1000000ull % 1000);
  } else if (word(s, "reset")) {
    // k27 0069: the restart begins here, before any reason is written: the boot guard's health decision (machine_routines.c) then
    // never writes the restart reason again, even if it falls in the restart (on 2026-11-14 one at 180 s set normal under a
    // "reset fastboot" sent at 170 s). The kernel waits for a guard write already in flight. Older kernels: ENOENT, as before.
    int one = 1;
    const int marked = kernel_sysctlbyname("machdep.sm8750_restart_started", nullptr, nullptr, &one, sizeof one);
    if (marked) cprintf("reset: no machdep.sm8750_restart_started (%d): the boot guard may still rewrite the restart reason\n", marked);
    if (word(s, "fastboot")) {
      const int err = setRestartReason(2);
      if (err) { cprintf("reset fastboot: SDAM write failed (%d); not restarting\n", err); return; }
      cprintf("restart reason: bootloader (ABL fastboot after this reset)\n");
    }
    cprintf("restarting\n");
    IOSleep(200);
    // Every reboot of the 27.3 line ends in IOPlatformExpert's "Halt/Restart Timed Out" panic 30 s later, and Sm8750Wifi's halt
    // watch saw no driver and no power change holding it: whether PEHaltRestart returns at all (the notifications done and the
    // platform's restart not taken) or stays inside them is what this line tells.
    const uint64_t began = nowNs();
    const int rc = PEHaltRestart(kPERestartCPU);
    IOLog("Sm8750Dwc3: reset: PEHaltRestart returned %d after %llu ms: the shutdown notifications are done and the platform did "
          "not restart\n", rc, (unsigned long long)((nowNs() - began) / 1000000ull));
  } else if (word(s, "panic")) {
    panic("Sm8750Dwc3: panic requested on the USB console");
  } else if (*s) {
    cprintf("unknown command: %s (help lists them)\n", s);
  }
}

int puOpen(dev_t, int, int, struct proc *)
{
  IOLockLock(gLock);
  const bool busy = gUserOpen;
  gUserOpen = true;
  IOLockUnlock(gLock);
  return busy ? EBUSY : 0;
}

int puClose(dev_t, int, int, struct proc *)
{
  IOLockLock(gLock);
  gUserOpen = false;
  gRx1.head = gRx1.tail;
  IOLockUnlock(gLock);
  usbKick();   // release backpressure if gRx1 filled before the reader closed
  return 0;
}

int puRead(dev_t, struct uio *uio, int ioflag)
{
  int error = 0;
  IOLockLock(gLock);
  while (!gRx1.used()) {
    if (ioflag & IO_NDELAY) { IOLockUnlock(gLock); return EWOULDBLOCK; }
    error = msleep(&gRx1, IOLockGetMachLock(gLock), PZERO | PCATCH, "sm8750usb", nullptr);
    if (error) { IOLockUnlock(gLock); return error; }
  }
  while (!error && uio_resid(uio) > 0 && gRx1.used()) {
    uint8_t tmp[512];
    const uint32_t want = uio_resid(uio) < user_ssize_t(sizeof tmp) ? uint32_t(uio_resid(uio)) : uint32_t(sizeof tmp);
    const uint32_t n = gRx1.get(tmp, want);
    IOLockUnlock(gLock);
    error = uiomove(reinterpret_cast<char *>(tmp), int(n), uio);
    IOLockLock(gLock);
  }
  IOLockUnlock(gLock);
  usbKick();   // room for the next bulk OUT transfer
  return error;
}

// Data written while the Mac does not have port 1 open is dropped (a `log stream` never blocks).
int puWrite(dev_t, struct uio *uio, int ioflag)
{
  int error = 0;
  while (!error && uio_resid(uio) > 0) {
    uint8_t tmp[512];
    const uint32_t n = uio_resid(uio) < user_ssize_t(sizeof tmp) ? uint32_t(uio_resid(uio)) : uint32_t(sizeof tmp);
    error = uiomove(reinterpret_cast<char *>(tmp), int(n), uio);
    if (error) break;
    IOLockLock(gLock);
    uint32_t done = 0;
    while (done < n) {
      if (!(gLines[1] & 1)) { gTx[1].dropped += n - done; break; }
      const uint32_t room = gTx[1].space(), k = room < n - done ? room : n - done;
      if (k) { gTx[1].put(tmp + done, k); done += k; usbKick(); continue; }
      if (ioflag & IO_NDELAY) { gTx[1].dropped += n - done; break; }
      error = msleep(&gTx[1], IOLockGetMachLock(gLock), PZERO | PCATCH, "sm8750usb", nullptr);
      if (error) break;
    }
    IOLockUnlock(gLock);
  }
  return error;
}

// select() and (the cdevsw being kqueue-capable, shellThread) poll() and kevent: the bytes ready (to read; room to write, a full ring
// when the Mac's end is closed, since writes are then dropped), or 0 with the selinfo recorded. kevent's data is this count.
int puSelect(dev_t, int which, void *wql, struct proc *p)
{
  int ready = 0;
  IOLockLock(gLock);
  if (which == FREAD) {
    if (gRx1.used()) ready = int(gRx1.used()); else selrecord(p, &gSelRead, wql);
  } else if (which == FWRITE) {
    if (!(gLines[1] & 1)) ready = gTx[1].size ? int(gTx[1].size) : 1;
    else if (gTx[1].space()) ready = int(gTx[1].space());
    else selrecord(p, &gSelWrite, wql);
  }
  IOLockUnlock(gLock);
  return ready;
}

int puIoctl(dev_t, u_long, caddr_t, int, struct proc *) { return ENOTTY; }

const struct cdevsw gCdev = {
  puOpen, puClose, puRead, puWrite, puIoctl, eno_stop, eno_reset, nullptr, puSelect, eno_mmap, eno_strat, eno_getc, eno_putc, 0,
};
}  // namespace

// Notes of the USB thread go through a ring to their own thread: with -v, IOLog draws on the 3200x2136 console and can take
// milliseconds, longer than the host allows for parts of a control transfer (SET_ADDRESS: 50 ms).
void noteLater(const char *line)
{
  if (!gNotes.buf) { baldur_log::logLine("Sm8750Dwc3: ", line); return; }
  const uint32_t n = uint32_t(strlen(line));
  IOLockLock(gLock);
  if (gNotes.space() > n) {
    gNotes.put(reinterpret_cast<const uint8_t *>(line), n);
    gNotes.put(reinterpret_cast<const uint8_t *>("\n"), 1);
  } else {
    gNotes.dropped += n + 1;
  }
  IOLockWakeup(gLock, &gNotes, false);
  IOLockUnlock(gLock);
}

void noteThread(void *, wait_result_t)
{
  for (;;) {
    char line[640];
    uint32_t n = 0;
    IOLockLock(gLock);
    while (!gNotes.used()) IOLockSleep(gLock, &gNotes, THREAD_UNINT);
    uint8_t c = 0;
    while (gNotes.used() && gNotes.get(&c, 1) && c != '\n')
      if (n + 1 < sizeof line) line[n++] = char(c);
    IOLockUnlock(gLock);
    line[n] = 0;
    baldur_log::logLine("Sm8750Dwc3: ", line);
  }
}

// Console output (port 0): '\n' -> "\r\n". wait: block up to 2 s for room while the Mac has the port open.
void consoleWrite(const char *s, size_t n, bool wait)
{
  uint8_t chunk[256];
  size_t i = 0;
  const uint64_t deadline = nowNs() + 2000000000ull;
  while (i < n) {
    uint32_t c = 0;
    while (i < n && c + 2 <= sizeof chunk) {
      if (s[i] == '\n') chunk[c++] = '\r';
      chunk[c++] = uint8_t(s[i++]);
    }
    IOLockLock(gLock);
    while (wait && gTx[0].space() < c && (gLines[0] & 1) && nowNs() < deadline) {
      IOLockUnlock(gLock);
      IOSleep(2);
      IOLockLock(gLock);
    }
    const bool open = gLines[0] & 1;
    if (open) gTx[0].put(chunk, c);
    IOLockUnlock(gLock);
    if (open) usbKick();
  }
}

static void cvprintf(bool wait, const char *fmt, va_list ap)
{
  char line[512];
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  if (n > 0) consoleWrite(line, size_t(n) < sizeof line ? size_t(n) : sizeof line - 1, wait);
}

// cprintf: from the monitor thread, may wait for room. cnotice: from the USB thread, never waits (it drains the ring).
void cprintf(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  cvprintf(true, fmt, ap);
  va_end(ap);
}

void cnotice(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  cvprintf(false, fmt, ap);
  va_end(ap);
}

void logInit()
{
  uint64_t base = 0, bytes = 0x200000;
  if (PE_parse_boot_argn("pstore-console", &base, sizeof base) && base) {
    (void)PE_parse_boot_argn("pstore-console-size", &bytes, sizeof bytes);
    if (bytes >= 0x10000 && bytes <= 0x1000000 && mapRegion(gLog.map, base, bytes, kIOMapWriteCombineCache)) {
      gLog.hdr = reinterpret_cast<const volatile uint32_t *>(gLog.map.va);
      const uint32_t sig = gLog.hdr[0];
      if (sig == 0x52474244u) {   // "DBGR"
        gLog.data = reinterpret_cast<const volatile uint8_t *>(gLog.map.va + 256);
        gLog.cap = uint32_t((bytes - 256) / 11);
        gLog.startWord = 4;
        gLog.sizeWord = 5;
        gLog.ok = true;
      } else if (sig == 0x43474244u) {   // "DBGC": Linux-compatible retained console ring
        gLog.data = reinterpret_cast<const volatile uint8_t *>(gLog.map.va + 12);
        gLog.cap = uint32_t(bytes - 12);
        gLog.startWord = 1;
        gLog.sizeWord = 2;
        gLog.ok = true;
      } else if (sig == 0x42474244u) {   // "DBGB"
        gLog.data = reinterpret_cast<const volatile uint8_t *>(gLog.map.va + 12);
        gLog.cap = uint32_t((bytes - 16) / 11);
        gLog.startWord = 1;
        gLog.sizeWord = 2;
        gLog.ok = true;
      }
      note("log source: pstore-console %#llx (+%#llx) signature %08x capacity %u: %s", base, bytes, sig, gLog.cap,
           gLog.ok ? "used" : "unknown layout");
    }
  }
  if (!gLog.ok && msgbufp && msgbufp->msg_size > 0 && msgbufp->msg_bufc) {
    gLog.msgbuf = true;
    gLog.cap = uint32_t(msgbufp->msg_size);
    gLog.ok = true;
    note("log source: the kernel message buffer (%u bytes)", gLog.cap);
  }
  if (gLog.ok) gLog.cur.init(gLog.cap, gLog.start(), gLog.size(), nowNs() / 1000);
}

// The writer's position taken (LogCursor::sync): every pass, and once a second through sm8750-usb-delay.
void logSync()
{
  if (gLog.ok) gLog.cur.sync(gLog.start(), nowNs() / 1000);
}

// Every pass of the USB thread, the port open or not (the writer's position stays known); sends while the port is open and live.
// True when it moved bytes (the USB thread's activity), or when bytes wait for their settle time (the next pass comes soon).
bool logPump()
{
  if (!gLog.ok) return false;
  logSync();
  if (const int request = gRewindRequest) {
    gRewindRequest = 0;
    gLog.cur.rewind(request == 1);
  }
  if (!(gLines[0] & 1) || !gLive) return false;
  bool moved = false;
  char chunk[512];
  for (unsigned round = 0; round < 32; ++round) {
    const uint32_t avail = gLog.cur.readable();   // a reader the writer overtook skips to the oldest byte first (counted)
    if (gLog.cur.lost > gLog.lostShown) {
      cnotice("\n[Sm8750Dwc3: %llu bytes of the log were overwritten before the console could send them]\n",
              (unsigned long long)(gLog.cur.lost - gLog.lostShown));
      gLog.lostShown = gLog.cur.lost;
    }
    if (!avail) break;
    IOLockLock(gLock);
    const uint32_t room = gTx[0].space();
    IOLockUnlock(gLock);
    if (room < 2 * sizeof chunk) return moved;   // '\n' may double; the host is behind (the wait tiers see the full queue)
    uint32_t n = 0, taken = 0;
    while (taken < avail && n < sizeof chunk) {
      const uint8_t c = gLog.at(gLog.cur.index(gLog.cur.sent + taken));
      ++taken;
      if (c) chunk[n++] = char(c);   // the message buffer starts zero-filled
    }
    gLog.cur.consume(taken);
    consoleWrite(chunk, n, false);
    moved = true;
  }
  return moved || gLog.cur.unsettled();
}

// Port 0 closed (the host closed it, a bus reset, a cold restart): what had not reached the host (queued for the port, or in its
// bulk IN) is sent again when it opens next; '\r's and the monitor's own lines in the queue make it a little more, never less.
void consoleClosed()
{
  if (!gLog.ok) return;
  IOLockLock(gLock);
  const uint32_t queued = gTx[0].used();
  IOLockUnlock(gLock);
  gLog.cur.close(uint64_t(queued) + gGadget.takeInUnconfirmed(kPortConsole));
}

void monitorThread(void *, wait_result_t)
{
  for (;;) {
    IOLockLock(gLock);
    while (!gLineReady) IOLockSleep(gLock, &gLineReady, THREAD_UNINT);
    char line[sizeof gLine];
    memcpy(line, gLine, sizeof line);
    gLineReady = false;
    IOLockUnlock(gLock);
    execute(line);
    consoleWrite("baldur> ", 7, true);
  }
}

// Bytes typed on port 0 (the USB thread): line editing, echo, Ctrl-C.
void consoleInput(const uint8_t *s, unsigned n)
{
  for (unsigned i = 0; i < n; ++i) {
    const char c = char(s[i]);
    if (c == 3) { gAbort = true; gEditLen = 0; consoleWrite("^C\n", 3, false); continue; }
    if (c == '\r' || c == '\n') {
      if (gEcho) consoleWrite("\n", 1, false);
      gEdit[gEditLen] = 0;
      IOLockLock(gLock);
      if (!gLineReady) {
        memcpy(gLine, gEdit, gEditLen + 1);
        gLineReady = true;
        IOLockWakeup(gLock, &gLineReady, false);
      }
      IOLockUnlock(gLock);
      gEditLen = 0;
      continue;
    }
    if (c == 0x7f || c == 0x08) {
      if (gEditLen) { --gEditLen; if (gEcho) consoleWrite("\b \b", 3, false); }
      continue;
    }
    if (uint8_t(c) < 0x20 || gEditLen + 1 >= sizeof gEdit) continue;
    gEdit[gEditLen++] = c;
    if (gEcho) consoleWrite(&c, 1, false);
  }
}

void shellThread(void *, wait_result_t)
{
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *bsd = IOService::waitForMatchingService(matching)) bsd->release();
    matching->release();
  }
  gMajor = cdevsw_add(-1, &gCdev);
  if (gMajor < 0) { note("/dev/sm8750usb: cdevsw_add failed"); return; }
  // poll() is kqueue in XNU, and a character device's knote attaches only when its cdevsw is marked kqueue-capable (spec_kqfilter,
  // filt_specattach: EINVAL, so poll() answers POLLNVAL at once): unmarked, sm8750-usb-shell's poll() loop spun and never read
  // (desk-dev, 2026-11-12). puSelect keeps the contract (a count when ready, selrecord otherwise). The helper uses select() anyway.
  const int kq = cdevsw_setkqueueok(gMajor, &gCdev, 0);
  gDevNode = devfs_make_node(makedev(gMajor, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "sm8750usb");
  note("/dev/sm8750usb %s (major %d): port 1 is the user pipe; select%s", gDevNode ? "created" : "NOT created", gMajor,
       kq == 0 ? ", poll and kqueue" : " only (cdevsw_setkqueueok refused)");
}

void usbStatus()
{
  using namespace dwc3;
  const GadgetStats &s = gGadget.stats;
  const uint32_t gctl = glueClocked() && gDwc.va ? gHal.rd(GCTL) : 0;   // first: the role rule
  if (glueClocked() && gDwc.va && roleOf(gctl) == ROLE_DEVICE)
    cprintf("sm8750-usb=%u stage %d; core %08x DCTL %08x DSTS %08x (link %u) DCFG %08x GEVNTCOUNT %08x\n", gArgs.level, sm8750_dwc3_stage,
            gSnpsId, gHal.rd(DCTL), gHal.rd(DSTS), dstsLinkState(gHal.rd(DSTS)), gHal.rd(DCFG), gHal.rd(GEVNTCOUNT));
  else if (glueClocked() && gDwc.va)
    cprintf("sm8750-usb=%u stage %d; core %08x GCTL %08x: the %s role, the device registers are not read\n", gArgs.level, sm8750_dwc3_stage,
            gSnpsId, gctl, cold::roleName(roleOf(gctl)));
  else
    cprintf("sm8750-usb=%u stage %d; the glue is NOT clocked: the core is not read\n", gArgs.level, sm8750_dwc3_stage);
  const cold::RoleSwitch &rs = gColdLast.role;
  if (gColdRan)
    cprintf("role: the last cold start's c2 found role %u (%s), xHCI %d, soft switch %s, block reset %s; role rule: %u accesses refused "
            "(the first at %#x)\n", rs.found, cold::roleName(rs.found), rs.xhci, !rs.soft ? "not tried" : rs.proven ? "proven" : "NOT proven",
            rs.blockReset ? rs.bcrWhy : "not taken", gRoleRefused, gRoleRefusedFirst);
  else
    cprintf("role: no cold start this boot; role rule: %u accesses refused (the first at %#x)\n", gRoleRefused, gRoleRefusedFirst);
  char why[480];
  cold::whyText(gColdReasons, why, sizeof why);
  cprintf("cold: sm8750-usb-cold=%s steps %#x sim %#x wait %u s; at the takeover the inherited state had: %s; cold starts %u (at most %u), "
          "breadcrumb %d, last soft failures %#x; link watch %s\n", cold::modeName(gArgs.cold), gArgs.coldSteps, gArgs.coldSim, gArgs.coldWait,
          why, gWatch.colds, cold::kColdTries, sm8750_dwc3_cold, gColdLast.soft, gWatch.armed ? "armed" : gWatch.hostSeen ? "done (a host came)" :
          "off");
  cprintf("speed %u address %u configuration %u; events %u (device %u): resets %u connects %u disconnects %u erratic %u overflows %u\n",
          s.speed, s.address, s.configuration, s.events, s.deviceEvents, s.resets, s.connects, s.disconnects, s.erratic, s.overflows);
  cprintf("setups %u stalls %u EP0 timeouts %u resyncs %u; command errors %u timeouts %u (last %08x) skipped %u start errors %u stale %u; "
          "notes dropped %llu\n", s.setups, s.stalls, s.ep0Timeouts, s.ep0Resyncs, s.cmdErrors, s.cmdTimeouts, s.lastCmdFailure, s.cmdSkipped,
          s.startErrors, s.stale, gNotes.dropped);
  cprintf("wedge: %s; wedges %u, controller recoveries %u (%u in a row, at most %u; %s); sm8750-usb-wedge-sim=%u\n",
          gGadget.wedged() ? gGadget.wedgeReason() : "no", s.wedges, s.recoveries, gGadget.recoveryRow, kWedgeTries,
          gGadget.recoveryGaveUp ? "given up" : "armed", gArgs.wedgeSim);
  cprintf("bulk in %u transfers %llu bytes, out %u transfers %llu bytes; ports DTR %x/%x; tx0 %u dropped %llu, tx1 %u dropped %llu, rx1 %u\n",
          s.inTransfers, s.inBytes, s.outTransfers, s.outBytes, gLines[0], gLines[1], gTx[0].used(), gTx[0].dropped, gTx[1].used(),
          gTx[1].dropped, gRx1.used());
  const LogCursor &lc = gLog.cur;
  cprintf("log: %s capacity %u; written %llu sent %llu (behind %llu), session %u, %llu bytes lost to an overtaking writer (%u times), "
          "%u header steps back ignored; /dev/sm8750usb %s\n", !gLog.ok ? "none" : gLog.msgbuf ? "msgbuf" : "pstore", gLog.cap,
          (unsigned long long)lc.written, (unsigned long long)lc.sent, (unsigned long long)lc.behind(), lc.sessions,
          (unsigned long long)lc.lost, lc.laps, lc.backSteps, gDevNode ? "present" : "absent");
  cprintf("sleep: %s (disconnect and restore); %u sleeps, %u wakes; QSCRATCH writes recorded %u (lost %u)\n", sleepStateName(gSleep.state()), gSleep.sleeps(), gSleep.wakes(), gSleep.deferred(), gSleep.lost());
  cprintf("wait: %s, tier %s; SPI 133: %s, %llu handled, %llu strays, %u missed\n",
          !gArgs.idle ? "1 ms loop (sm8750-usb-idle=0)" : gIrqMode ? "interrupt" : "polled, adaptive", tierName(gTier),
          gIrqLine.up ? (gIrqLine.tripped ? "disabled (storm)" : "attached") : "not attached", (unsigned long long)gIrqLine.count(),
          (unsigned long long)gIrqLine.strays, gIrqMiss.total);
  if (gArgs.hid)
    cprintf("hid: keyboard %s pointer %s; port 2 DTR %x; %u commands (keyboard %u consumer %u pointer %u), %u releases, %u auto-releases, "
            "%u bad lines, %u send errors\n", gHidDevice[0] ? "up" : "absent", gHidDevice[1] ? "up" : "absent", gLines[kPortInput],
            gHid.commands, gHid.keyboard, gHid.consumer, gHid.pointer, gHid.releases, gHid.autoReleases, gHid.errors, gHid.sendErrors);
  if (gGadget.net()) {
    const ncm::NetStats &n = gGadget.netStats;
    char line[512];
    sm8750net::status(line, sizeof line);
    cprintf("net: %s\n", line);
    cprintf("net: alternate %u, NTB input size %u, filter %#x, %u notifications, %u zero-length packets, %u alternate changes\n", n.alt,
            n.ntbInSize, n.filter, n.notifications, n.zlps, n.altChanges);
  } else if (gArgs.net) {
    cprintf("net: sm8750-usb-net=1 but the network function is left out (see the takeover's notes)\n");
  }
}

}  // namespace dwc3_internal
