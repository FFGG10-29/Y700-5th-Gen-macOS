// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750DpInternal.h"

namespace {

void busyDelayUs(unsigned us)
{
  if (!us) return;
  uint64_t interval = 0;
  nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
  const uint64_t start = mach_absolute_time();
  while (mach_absolute_time() - start < interval) __asm__ volatile("yield");
}

void bitI2cDelayUs(void *, unsigned us) { busyDelayUs(us); }

}  // namespace

namespace baldurdp_hal {

using sm8750i2c::I2c;

__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
  uint32_t v = 0;
  volatile uint8_t *addr = base + off;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
  return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
  volatile uint8_t *addr = base + off;
  __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

bool MmRegion::open(uint64_t phys, uint32_t bytes)
{
  IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
  if (!mem) return false;
  map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
  mem->release();
  if (!map) return false;
  va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
  size = bytes;
  return va != nullptr;
}

void MmRegion::close()
{
  OSSafeReleaseNULL(map);
  va = nullptr;
  size = 0;
}

bool TlmmPin::acquire(unsigned gpio)
{
  IODeviceMemory *mem = IODeviceMemory::withRange(sm8750dp::baldur::kTlmm + uint64_t(gpio) * sm8750dp::baldur::kTlmmStride, 4096);
  if (!mem) return false;
  map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
  mem->release();
  if (!map) return false;
  va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
  if (!va) {
    OSSafeReleaseNULL(map);
    return false;
  }
  original = mmioRd32(va, 0);
  output = mmioRd32(va, 4) & 2u;
  // Refuse if eGPIO is owned by another subsystem without AP enable.
  if ((original & (1u << 11)) && !(original & (1u << 12))) {
    OSSafeReleaseNULL(map);
    va = nullptr;
    return false;
  }
  released = (original & ~0x23fu) | 3u; // GPIO func 0, input, internal pull-up
  owned = true;
  return true;
}

void TlmmPin::mux()
{
  if (!owned) return;
  mmioWr32(va, 4, 0u);
  mmioWr32(va, 0, released);
}

void TlmmPin::restore()
{
  if (!owned) return;
  mmioWr32(va, 0, released);
  mmioWr32(va, 4, output);
  mmioWr32(va, 0, original);
}

void TlmmPin::drive(bool release) { mmioWr32(va, 0, release ? released : (released | (1u << 9))); }
bool TlmmPin::sample() const { return (mmioRd32(va, 4) & 1u) != 0; }

void TlmmPin::close()
{
  if (owned) {
    restore();
    owned = false;
  }
  OSSafeReleaseNULL(map);
  va = nullptr;
}

bool BaldurKernelHal::init()
{
  namespace b = sm8750dp::baldur;
  if (!gcc.open(b::kGcc, b::kGccBytes)) return false;
  if (!tcsr.open(b::kTcsr, b::kTcsrBytes)) return false;
  if (!dispcc.open(b::kDispCc, b::kDispCcBytes)) return false;
  if (!qmp.open(b::kQmp, b::kQmpBytes)) return false;
  // Contiguous 16 KiB window covering DP AHB (+0x0000), AUX (+0x0200), LINK (+0x1000), P0 (+0x2000).
  if (!dp.open(b::kDpAhb, 0x4000u)) return false;
  if (!mdss.open(b::kMdss, b::kMdssBytes)) return false;
  if (!vbif.open(b::kVbif, b::kVbifBytes)) return false;
  smmuReady = smmu.open(b::kAppsSmmu, b::kAppsSmmuBytes);

  if (sda.acquire(b::kFsa4480SdaGpio) && scl.acquire(b::kFsa4480SclGpio)) {
    i2c.configure({this,
                   [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->sda.drive(rel); },
                   [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->scl.drive(rel); },
                   [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->sda.sample(); },
                   [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->scl.sample(); },
                   bitI2cDelayUs},
                  5u, 2000u);
    i2cReady = true;
  }
  return true;
}

void BaldurKernelHal::close()
{
  i2cReady = false;
  smmuReady = false;
  sda.close();
  scl.close();
  smmu.close();
  vbif.close();
  mdss.close();
  dp.close();
  qmp.close();
  dispcc.close();
  tcsr.close();
  gcc.close();
}

bool BaldurKernelHal::readSmmu(uint32_t off, uint32_t &word) const
{
  if (!smmuReady || !smmu.va || off + 4u > smmu.size) return false;
  word = mmioRd32(smmu.va, off);
  return true;
}

bool BaldurKernelHal::readSmmuPte(uint64_t phys, uint64_t &desc) const
{
  if ((phys & 7u) || phys > UINT64_MAX - 8u) return false;
  IODeviceMemory *mem = IODeviceMemory::withRange(phys & ~4095ull, 4096u);
  if (!mem) return false;
  IOMemoryMap *m = mem->map();
  mem->release();
  if (!m) return false;
  const auto vaAddr = m->getVirtualAddress();
  if (!vaAddr) {
    m->release();
    return false;
  }
  const auto *va = reinterpret_cast<const volatile uint8_t *>(vaAddr);
  const uint32_t off = uint32_t(phys & 4095u);
  const uint32_t lo = mmioRd32(const_cast<volatile uint8_t *>(va), off);
  const uint32_t hi = mmioRd32(const_cast<volatile uint8_t *>(va), off + 4u);
  m->release();
  desc = uint64_t(lo) | (uint64_t(hi) << 32);
  return true;
}

bool BaldurKernelHal::displayAccessible() const
{
  using namespace sm8750dp::baldur;
  ClockGates g{};
  g.dispMdssGdsc = rdDispCc(kCcMdssGdsc);
  g.dispAhb = rdDispCc(kCcAhb);
  return g.canAccessMdss();
}

bool BaldurKernelHal::i2cReadReg(uint8_t addr, uint8_t reg, uint8_t &val)
{
  if (!i2cReady) return false;
  sda.mux();
  scl.mux();
  busyDelayUs(12);
  const I2c rc = i2c.writeRead(addr, &reg, 1u, &val, 1u);
  sda.restore();
  scl.restore();
  return rc == I2c::ok;
}

bool BaldurKernelHal::i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val)
{
  if (!i2cReady) return false;
  const uint8_t buf[2] = {reg, val};
  sda.mux();
  scl.mux();
  busyDelayUs(12);
  const I2c rc = i2c.write(addr, buf, 2u);
  sda.restore();
  scl.restore();
  return rc == I2c::ok;
}

void BaldurKernelHal::delayUs(unsigned us) { busyDelayUs(us); }

}  // namespace baldurdp_hal
