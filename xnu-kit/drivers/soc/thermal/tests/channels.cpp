// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host check of the board's PMIC ADC channel descriptions and their conversion (PmicAdc.h) against the Linux driver:
//   python3 drivers/soc/thermal/board-header.py boards/baldur/board.toml OUT/BaldurThermalConnectors.h
//   c++ -std=c++17 -Wall -Wextra -Werror -I drivers/soc/thermal -I OUT -I NATIVE/package/include drivers/soc/thermal/tests/channels.cpp -o OUT/channels
//   OUT/channels
// NATIVE is the pinned native source (pins/kernel.lock.toml, origin "native"), for Sm8750Spmi.h.
// The command bytes are those of adc5_gen3_configure() and the temperatures those of
// qcom_adc5_gen4_scale_hw_calib_therm() and qcom_vadc_map_voltage_temp() (linux-sm8750
// 923afcd8b90b809a1a2925408b03434fe92df3ce, drivers/iio/adc/qcom-spmi-adc5-gen3.c, qcom-vadc-common.c).
#include <cstdio>
#include <cstring>
#include "PmicAdc.h"
#include "BaldurThermalConnectors.h"

using namespace sm8750thermal;
using namespace sm8750thermal::adc;

namespace {
int failures = 0;
void check(bool ok, const char *what)
{
  if (!ok) {
    std::printf("FAIL %s\n", what);
    ++failures;
  }
}

// Linux: R = code * 100k / (0xffff - code), then the descending adcmap7_100k table (-40.96 C, 1.024 C a row) with
// fixp_linear_interpolate's truncating division.
int linuxGen4MilliC(uint16_t code)
{
  const int64_t r = int64_t(code) * 100000 / (0xffff - code);
  const unsigned n = sizeof ntc::resistance / sizeof *ntc::resistance;
  unsigned i = 0;
  while (i < n && ntc::resistance[i] > r) ++i;
  auto y = [](unsigned k) { return -40960 + 1024 * int(k); };
  if (i == 0) return y(0);
  if (i == n) return y(n - 1);
  const int64_t x0 = ntc::resistance[i - 1], x1 = ntc::resistance[i];
  if (r == x0) return y(i - 1);
  if (r == x1) return y(i);
  return int(y(i - 1) + (int64_t(y(i)) - y(i - 1)) * (r - x0) / (x1 - x0));
}
}  // namespace

int main()
{
  // DIG_PARAM's other bits are kept as found (0xc3 here); ratiometric calibration, decimation index, one sample.
  const uint8_t found[kConfigBytes] = {0, 0, 0, 0xc3, 0, 0, 0};
  struct { const ChannelDesc &c; uint8_t bytes[kConfigBytes]; } expect[] = {
    {xo, {0x00, 0x80, 0x01, 0xdb, 0x80, 0x44, 0x02}},             // PMK8550 xo-therm, decimation 1360, settle 200 us
    {skin, {0x01, 0x80, 0x01, 0xdb, 0x80, 0x44, 0x02}},           // PM8550 (SID 1) skin-therm, as xo-therm
    {connectors[0], {0x07, 0x80, 0x01, 0xd7, 0x80, 0x47, 0x02}},  // PMIH0108 (SID 7) channel 0x47, decimation 340
    {connectors[1], {0x07, 0x80, 0x01, 0xd7, 0x80, 0x4c, 0x02}},  // PMIH0108 (SID 7) channel 0x4c, decimation 340
  };
  for (const auto &e : expect) {
    uint8_t out[kConfigBytes];
    commandBytes(e.c, found, out);
    char what[64];
    std::snprintf(what, sizeof what, "%s command bytes", e.c.name);
    check(!std::memcmp(out, e.bytes, sizeof out), what);
  }
  check(std::strcmp(connectors[0].label, "usb_con_therm_adc") == 0 && connectors[0].reg == 0x747, "usb connector channel");
  check(std::strcmp(connectors[1].label, "batt_con_therm_adc") == 0 && connectors[1].reg == 0x74c, "battery connector channel");
  for (const ChannelDesc &c : connectors) {
    check(c.gen == Gen::gen4 && c.fullScale() == 0xffff, "connector full scale");
    // Every in-range Gen4 code converts as Linux does, 0x8000 (Gen3's no-data marker) included.
    unsigned mismatches = 0;
    for (uint32_t code = 1; code < 0xffff; ++code) {
      Reading r;
      r.code = uint16_t(code);
      if (scale(c, r) != Err::none || r.milliC != linuxGen4MilliC(uint16_t(code))) ++mismatches;
    }
    check(mismatches == 0, "connector conversion");
    Reading open, shorted;
    open.code = 0xffff;
    check(scale(c, open) == Err::open, "connector open input");
    check(scale(c, shorted) == Err::shorted, "connector shorted input");
  }
  // 100 kOhm (mid scale) is 25.6 C in the table's units.
  Reading mid;
  mid.code = 0x8000;
  check(scale(connectors[0], mid) == Err::none && mid.milliC == 25599, "connector mid scale");

  // SM8850 (baldur) PMK8850 ADC5-Gen4 channels from boards/baldur/live-fdt.dtb.
  struct { const ChannelDesc &c; uint8_t bytes[kConfigBytes]; } expect8850[] = {
    {sm8850::kXo,       {0x00, 0x80, 0x01, 0xd7, 0x80, 0x44, 0x02}},  // bus 0 SID 0 ch 0x44, dec 340
    {sm8850::kSkin,     {0x01, 0x80, 0x01, 0xd7, 0x80, 0x44, 0x02}},  // bus 0 SID 1 ch 0x44, dec 340
    {sm8850::kQuiet,    {0x01, 0x80, 0x01, 0xd7, 0x80, 0x4c, 0x02}},  // bus 0 SID 1 ch 0x4c, dec 340
    {sm8850::kUsbConn,  {0x27, 0x80, 0x01, 0xd7, 0x80, 0x47, 0x02}},  // bus 1 SID 7 ch 0x47, dec 340
    {sm8850::kBattConn, {0x27, 0x80, 0x01, 0xd7, 0x80, 0x4c, 0x02}},  // bus 1 SID 7 ch 0x4c, dec 340
  };
  for (const auto &e : expect8850) {
    uint8_t out[kConfigBytes];
    commandBytes(e.c, found, out);
    char what[64];
    std::snprintf(what, sizeof what, "sm8850 %s command bytes", e.c.name);
    check(!std::memcmp(out, e.bytes, sizeof out), what);
    check(e.c.gen == Gen::gen4 && e.c.fullScale() == 0xffff, "sm8850 gen4 full scale");
  }

  // SM8850 SPMI v8 arbiter detection, Win::map 13-bit APID lookup (ppid = map & 0x1fff), EE=0 preference,
  // directObsv single-APID reads for APID >= 1024, and Win::chnl TYPE/SUBTYPE XPU verification gate.
  struct MockV8 {
    uint32_t ver = 0x80000001u;
    uint32_t feat = 2048u;
    uint32_t bus1 = 1024u;
    uint32_t obsLastCmdOff = 0xffffffffu;
    uint32_t obsLastCmdVal = 0;
    uint32_t obsRdata0 = 0x12345678u;
    uint32_t chnlRdata0 = 0x00005678u;
    uint32_t chnlReads = 0;
    static uint32_t rd(void *p, Win w, uint32_t off)
    {
      auto *m = static_cast<MockV8 *>(p);
      if (w == Win::core) return off == 0 ? m->ver : (off == 4 ? m->feat : (off == 8 ? m->bus1 : 0u));
      if (w == Win::map) {
        if (off == 4u * 80u) return 0x00001090u;    // 13-bit PPID 0x1090 (bit 12 set) — must NOT match 0x090!
        if (off == 4u * 120u) return 0x00010090u;   // PPID 0x090 owned by EE 4
        if (off == 4u * 1500u) return 0x00000090u;  // PPID 0x090 owned by EE 0 (APPS)
        return 0u;
      }
      if (w == Win::cnfg) {
        if (off == 4u * 80u) return 0u;
        if (off == 4u * 120u) return 4u;
        if (off == 4u * 1500u) return 0u;
        return 7u;
      }
      if (w == Win::obsv) {
        if (off == kChStatus) return kChDone;
        if (off == kChRdata0) return m->obsRdata0;
      }
      if (w == Win::chnl) {
        if (off == kChStatus) return kChDone;
        if (off == kChRdata0) return m->chnlRdata0;
      }
      return 0u;
    }
    static void wr(void *p, Win w, uint32_t off, uint32_t v)
    {
      auto *m = static_cast<MockV8 *>(p);
      if (w == Win::obsv && off == kChCmd) {
        m->obsLastCmdOff = off;
        m->obsLastCmdVal = v;
      }
      if (w == Win::chnl && off == kChCmd) {
        ++m->chnlReads;
      }
    }
    static void delay(void *, uint32_t) {}
    static uint64_t now(void *) { return 0; }
  } v8;
  Io v8Io{&v8, MockV8::rd, MockV8::wr, MockV8::delay, MockV8::now};
  Adc v8Adc;
  check(v8Adc.find(v8Io) == Err::none, "spmi v8 adc find");
  check(v8Adc.arbiter.v8 && !v8Adc.arbiter.v7 && v8Adc.arbiter.count == 2048u, "spmi v8 arbiter detect");
  check(v8Adc.where.apid == 1500 && v8Adc.where.owner == 0 && v8Adc.where.entries == 2u, "spmi v8 13-bit ppid & ee0 preference");
  check(v8Adc.bus.directObsv && v8Adc.bus.apid == 1500, "spmi v8 directObsv enabled");
  uint8_t buf[2]{};
  check(v8Adc.bus.read(kRegType, buf, 2) == Err::none, "spmi v8 directObsv read apid>=1024");
  check(v8.obsLastCmdOff == kChCmd && buf[0] == 0x78 && buf[1] == 0x56, "spmi v8 directObsv offset 0 & payload");

  // Writes must remain blocked on SPMI v8 until Win::chnl ExtReadL TYPE/SUBTYPE matches Win::obsv.
  v8Adc.enableWrites();
  check(!v8Adc.bus.writes, "spmi v8 writes blocked before chnl TYPE/SUBTYPE verify");
  check(v8Adc.verifyWriteChannel(0x78, 0x56) == Err::none && v8.chnlReads == 1u, "spmi v8 chnl verify match");
  v8Adc.enableWrites();
  check(v8Adc.bus.writes, "spmi v8 writes enabled after chnl verify");

  // Mismatched Win::chnl TYPE/SUBTYPE must fail closed and refuse writes.
  MockV8 v8Bad;
  v8Bad.chnlRdata0 = 0x00009978u;
  Io v8BadIo{&v8Bad, MockV8::rd, MockV8::wr, MockV8::delay, MockV8::now};
  Adc v8BadAdc;
  check(v8BadAdc.find(v8BadIo) == Err::none, "spmi v8 bad-chnl find");
  check(v8BadAdc.verifyWriteChannel(0x78, 0x56) == Err::configMismatch, "spmi v8 chnl mismatch rejected");
  v8BadAdc.enableWrites();
  check(!v8BadAdc.bus.writes, "spmi v8 writes stay disabled after chnl mismatch");

  // bus0 + bus1 > 8192 must be rejected.
  MockV8 v8Overflow;
  v8Overflow.feat = 5000u;
  v8Overflow.bus1 = 4000u;
  Io v8OverflowIo{&v8Overflow, MockV8::rd, MockV8::wr, MockV8::delay, MockV8::now};
  Adc v8OverflowAdc;
  check(v8OverflowAdc.find(v8OverflowIo) == Err::notArbiterV7, "spmi v8 bus0+bus1 > 8192 rejected");

  if (!failures) std::printf("channels: ok\n");
  return failures != 0;
}
