// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <BaldurDisplaySmmu.h>
#include "../display/Sm8750Dpu/BaldurDpuSmmuSurvey.h"

namespace sm8750dp::baldur {

struct DpMappingRoutes {
  uint32_t scr0 = 0, idr0 = 0, idr1 = 0, idr2 = 0, pages = 0;
  sm8750dpu::SmmuEntry streams[2];   // SID 0x800, SID 0x802
  uint32_t otherStreams[4] = {};

  uint32_t cbOffset(unsigned index) const { return (pages + (streams[index].s2cr & 0xffu)) * 4096u; }
  bool exclusiveDisplayBank(unsigned bank) const
  {
    return bank < 128 && !(otherStreams[bank / 32] & (1u << (bank % 32)));
  }
};

template <class Hal>
bool readDpMappingRoutes(Hal &hal, DpMappingRoutes &out)
{
  using namespace sm8750dpu;
  out = {};
  const auto survey = surveySmmuChecked(2, [&](uint32_t off, uint32_t &word) { return hal.readSmmu(off, word); });
  const auto *primary = uniqueSmmuRoute(survey, kStreamDpu);
  const auto *secondary = uniqueSmmuRoute(survey, kStreamDpu | kStreamDpuMask);
  constexpr uint32_t kStreamMatching = 1u << 27;   // IDR0.SMS
  if (!(survey.idr0 & kStreamMatching) || !primary || !secondary) return false;
  out.scr0 = survey.scr0;
  out.idr0 = survey.idr0;
  out.idr1 = survey.idr1;
  out.idr2 = survey.idr2;
  out.pages = survey.pages;
  out.streams[0] = *primary;
  out.streams[1] = *secondary;
  for (unsigned i = 0; i < 4; ++i) out.otherStreams[i] = survey.otherStreams[i];
  return true;
}

inline bool sameDpMappingRoutes(const DpMappingRoutes &a, const DpMappingRoutes &b)
{
  if (a.scr0 != b.scr0 || a.idr0 != b.idr0 || a.idr1 != b.idr1 || a.idr2 != b.idr2) return false;
  for (unsigned i = 0; i < 4; ++i)
    if (a.otherStreams[i] != b.otherStreams[i]) return false;
  return sm8750dpu::sameSmmuEntry(a.streams[0], b.streams[0]) &&
         sm8750dpu::sameSmmuEntry(a.streams[1], b.streams[1]);
}

struct DpMappingProof {
  bool valid = false;
  uint64_t generation = 0, begin = 0, end = 0;
  DpMappingRoutes routes;
};

namespace dp_mapping {

struct Walk {
  uint64_t root = 0;
  unsigned level = 0, paBits = 0;
  bool stage2 = false, privileged = false;
};

// AArch64 4 KiB long descriptors, using a single TTBR0 root without concatenation.
// TCR, TCR2, IDR2 and S2CR.PRIVCFG follow Linux arm-smmu.h and io-pgtable-arm.c.
inline bool readWalk(const DpMappingRoutes &routes, const sm8750dpu::SmmuEntry &entry, uint64_t end, Walk &walk)
{
  constexpr unsigned paBits[] = {32, 36, 40, 42, 44, 48};
  constexpr uint32_t kStage1 = 1u << 30, kStage2 = 1u << 29, kGranule4k = 1u << 12;
  constexpr uint32_t kBigEndian = 1u << 4, kEpd0 = 1u << 7, kEpd1 = 1u << 23;
  const auto &b = entry.bank;
  walk.stage2 = ((b.cbar >> 16) & 3u) == 0;
  if (!(b.cba2r & 1u) || (b.sctlr & kBigEndian) || ((b.tcr >> 14) & 3u) ||
      !(routes.idr0 & (walk.stage2 ? kStage2 : kStage1)) || !(routes.idr2 & kGranule4k))
    return false;
  const unsigned output = walk.stage2 ? (b.tcr >> 16) & 7u : b.tcr2 & 7u;
  const unsigned input = routes.idr2 & 0xfu, maximumOutput = (routes.idr2 >> 4) & 0xfu;
  if (output > 5 || input > 5 || maximumOutput > 5 || output > maximumOutput) return false;
  walk.paBits = paBits[output];
  const unsigned vaBits = 64 - (b.tcr & 0x3fu);
  if (vaBits > paBits[input] || vaBits < 25 || ((end - 1) >> vaBits) || ((end - 1) >> walk.paBits)) return false;
  walk.level = vaBits > 39 ? 0 : vaBits > 30 ? 1 : 2;
  if (walk.stage2) {
    const unsigned startLevel = (b.tcr >> 6) & 3u;
    if (startLevel > 2 || walk.level != 2 - startLevel || (b.ttbr0hi >> 16)) return false;
  } else {
    // The display supplies the high bits of the IOVA at SEP=7.
    if ((b.tcr & kEpd0) || !(b.tcr & kEpd1) || ((b.tcr2 >> 15) & 7u) != 7) return false;
    walk.privileged = ((entry.s2cr >> 24) & 3u) == 3;
  }
  walk.root = uint64_t(b.ttbr0hi & 0xffffu) << 32 | b.ttbr0lo;
  return walk.root && !(walk.root & 0xfffu) && !(walk.root >> walk.paBits);
}

template <class Hal>
uint64_t identityLeafEnd(Hal &hal, const Walk &walk, uint64_t address)
{
  constexpr uint64_t kOutput = 0x0000fffffffff000ull, kUnsupportedOutput = 0x000f000000000000ull;
  constexpr uint64_t kAccessed = 1ull << 10, kContiguous = 1ull << 52, kApRead = 1ull << 6, kNoUnprivileged = 1ull << 61;
  uint64_t table = walk.root;
  bool unprivileged = true;
  for (unsigned level = walk.level; level <= 3; ++level) {
    const unsigned shift = 39 - 9 * level;
    const uint64_t pte = table + 8 * ((address >> shift) & 0x1ffu);
    uint64_t desc = 0, again = 0;
    if (!hal.readSmmuPte(pte, desc) || !hal.readSmmuPte(pte, again) || desc != again ||
        !(desc & 1u) || (desc & kUnsupportedOutput))
      return 0;
    const uint64_t output = desc & kOutput;
    if (output >> walk.paBits) return 0;
    if (level < 3 && (desc & 2u)) {
      if (!output) return 0;
      if (!walk.stage2 && (desc & kNoUnprivileged)) unprivileged = false;
      table = output;
      continue;
    }
    if (!level || (level == 3 && !(desc & 2u)) || !(desc & kAccessed) || (desc & kContiguous)) return 0;
    // Stage 2 uses S2AP[0] for reads. Stage 1 uses AP[1] and APTable[0] for unprivileged reads.
    const bool readable = (desc & kApRead) && (walk.stage2 || unprivileged);
    if (!readable && (walk.stage2 || !walk.privileged)) return 0;
    const uint64_t span = 1ull << shift;
    if (output & (span - 1) || output != (address & ~(span - 1))) return 0;
    return output + span;
  }
  return 0;
}

template <class Hal>
bool identityStream(Hal &hal, const DpMappingRoutes &routes, const sm8750dpu::SmmuEntry &entry,
                    uint64_t begin, uint64_t end, const char **why = nullptr)
{
  const auto fail = [&](const char *reason) {
    if (why) *why = reason;
    return false;
  };
  const unsigned route = (entry.s2cr >> 16) & 3u, type = (entry.bank.cbar >> 16) & 3u;
  if (route == 1) return true;
  if (route != 0 || type > 1 || !entry.bank.read) return fail("smmu-bank-state");
  if (!routes.exclusiveDisplayBank(entry.s2cr & 0xffu)) return fail("smmu-shared-bank");
  if (!(entry.bank.sctlr & 1u)) return true;
  Walk walk;
  if (!readWalk(routes, entry, end, walk)) return fail("smmu-walk-cfg");
  for (uint64_t address = begin; address < end;) {
    const uint64_t leafEnd = identityLeafEnd(hal, walk, address);
    if (leafEnd <= address) return fail("smmu-pte-walk");
    address = leafEnd;
  }
  return true;
}

}  // namespace dp_mapping

template <class Hal>
bool proveDpMapping(Hal &hal, const baldur_display_smmu::Permit &permit, uint64_t begin, uint64_t end,
                    DpMappingProof &out, const char **why = nullptr)
{
  using namespace baldur_display_smmu;
  const auto fail = [&](const char *reason) {
    if (why) *why = reason;
    return false;
  };
  out = {};
  if (begin < 0x80000000ull || begin >= end || end > (1ull << 32)) return fail("smmu-range");
  if (permit.context == Context::unknown || !current(permit)) return fail("smmu-permit");
  DpMappingRoutes first, last;
  if (!readDpMappingRoutes(hal, first)) return fail("smmu-routes");
  for (const auto &stream : first.streams)
    if (!dp_mapping::identityStream(hal, first, stream, begin, end, why)) return false;
  if (!readDpMappingRoutes(hal, last) || !sameDpMappingRoutes(first, last) || !current(permit))
    return fail("smmu-unstable");
  out = {true, permit.generation, begin, end, last};
  return true;
}

}  // namespace sm8750dp::baldur
