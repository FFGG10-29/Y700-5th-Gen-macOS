// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <BaldurDisplaySmmu.h>
#include "DpuSurvey.h"
#include "DpuAhbVote.h"
#include "DpuColdLink.h"
#include "DpuFlipKernel.h"
#include "DpuPanel.h"
#include "Sm8750DpuFlipClient.h"

extern "C" {
// Sm8750Gpu's lock word of the GCC clock registers (0 free, else the holder's tag); Sm8750Gpu links first and is a library of
// Sm8750Dpu.json. Taken only by sm8750-dpu-ahb-vote.
extern volatile uint32_t sm8750_gcc_vote_owner;
}

namespace dpu_internal {

struct Refresh {
  uint64_t milliHz[2] = {0, 0}, dtNs = 0;
  sm8750dpu::Counters a, b;
};

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t load64(uint64_t pa);

void reportClocks(const sm8750dpu::ClockGate &g);
void reportVote(const sm8750dpu::AhbVote &v);
void reportTop(const sm8750dpu::Survey &s);
void reportPipes(const sm8750dpu::Survey &s);
void reportCtls(const sm8750dpu::Survey &s);
void reportLms(const sm8750dpu::Survey &s);
void reportDspps(const sm8750dpu::Survey &s);
void reportDsc(const sm8750dpu::Survey &s);
void reportIntfs(const sm8750dpu::Survey &s);
void reportDsi(const sm8750dpu::Survey &s);
void reportColdImage(const sm8750dpu::Survey &s);
void reportColdWords(const sm8750dpu::Survey &s);
void reportSmmu(const sm8750dpu::SmmuSurvey &m);
void reportWalk(const sm8750dpu::SmmuSurvey &m);
void reportRefresh(const sm8750dpu::Survey &s, const Refresh &r);
void reportPath(const sm8750dpu::Survey &s, const sm8750dpu::SmmuSurvey &m, const Refresh &r, char *summary, size_t size);

}  // namespace dpu_internal
