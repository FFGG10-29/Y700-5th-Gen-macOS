// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>

#include "PhysicalMemoryReporting.h"

using baldur::platform::PhysicalMemoryContext;
using baldur::platform::PhysicalMemoryTargets;
using baldur::platform::ReconcileStatus;
using baldur::platform::XnuMachineInfo;
using baldur::platform::applyPhysicalMemoryReconcile;
using baldur::platform::kArmCommPageExpectedVersion;
using baldur::platform::kArmCommPageLogicalCpusOffset;
using baldur::platform::kArmCommPageMemorySizeOffset;
using baldur::platform::kArmCommPagePhysicalCpusOffset;
using baldur::platform::kArmCommPageVersionOffset;
using baldur::platform::kPhysicalMemGiB;
using baldur::platform::kPhysicalMemMiB;
using baldur::platform::reconcilePhysicalMemorySize;

namespace {

constexpr const char kPinnedXnuVersion[] =
    "Darwin Kernel Version 25.5.0: Mon Dec 28 01:34:20 UTC 2026; "
    "baldur-macos-port/xnu-12377.121.6";

struct FakeKernelState {
    uint64_t max_mem_actual = 0;
    XnuMachineInfo machine_info {};
    alignas(16) uint8_t commpage[4096] {};
    bool reconciled = false;

    void init(uint64_t usable_bytes, int32_t maj = 25, int32_t min = 5, int32_t cpus = 8)
    {
        std::memset(commpage, 0, sizeof(commpage));
        max_mem_actual = usable_bytes;
        machine_info = {};
        machine_info.major_version = maj;
        machine_info.minor_version = min;
        machine_info.max_cpus = cpus;
        machine_info.memory_size = 0x80000000u;
        machine_info.max_mem = usable_bytes;
        machine_info.physical_cpu = static_cast<uint32_t>(cpus);
        machine_info.physical_cpu_max = cpus;
        machine_info.logical_cpu = static_cast<uint32_t>(cpus);
        machine_info.logical_cpu_max = cpus;
        *reinterpret_cast<uint16_t *>(commpage + kArmCommPageVersionOffset) = kArmCommPageExpectedVersion;
        commpage[kArmCommPagePhysicalCpusOffset] = static_cast<uint8_t>(cpus);
        commpage[kArmCommPageLogicalCpusOffset] = static_cast<uint8_t>(cpus);
        *reinterpret_cast<uint64_t *>(commpage + kArmCommPageMemorySizeOffset) = usable_bytes;
        reconciled = false;
    }

    uint64_t commpageMemSize() const
    {
        return *reinterpret_cast<const uint64_t *>(commpage + kArmCommPageMemorySizeOffset);
    }

    PhysicalMemoryTargets targets(bool with_commpage = true)
    {
        return {&max_mem_actual, &machine_info, with_commpage ? commpage : nullptr, &reconciled};
    }

    static PhysicalMemoryContext makeCtx(uint64_t dram, uint64_t usable,
                                         bool maxmem = false, bool outside_off = false,
                                         const char *ver = kPinnedXnuVersion)
    {
        return {ver, 25, 5, dram, usable, maxmem, outside_off};
    }
};

} // namespace

int main()
{
    // 1. 16 GB Y700 5th Gen (baldur) happy path: 0x33C000000 + 634 MiB outside = ~13.59 GiB usable.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 0x33C000000ULL + 634ULL * kPhysicalMemMiB;
        FakeKernelState k;
        k.init(usable16);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16));
        assert(r.updated && r.status == ReconcileStatus::kUpdated);
        assert(r.reported_bytes == dram16 && r.carveout_bytes == dram16 - usable16);
        assert(k.max_mem_actual == dram16);
        assert(k.machine_info.max_mem == dram16);
        assert(k.commpageMemSize() == dram16);
        assert(k.reconciled);
        // Second call is an idempotent no-op.
        const auto r2 = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16));
        assert(!r2.updated && r2.status == ReconcileStatus::kAlreadyReconciled);
        assert(k.max_mem_actual == dram16 && k.machine_info.max_mem == dram16 && k.commpageMemSize() == dram16);
    }

    // 2. 12 GB Y700 5th Gen (baldur) happy path: 0x23C000000 + 634 MiB outside = ~9.59 GiB usable.
    {
        const uint64_t dram12 = 12ULL * kPhysicalMemGiB;
        const uint64_t usable12 = 0x23C000000ULL + 634ULL * kPhysicalMemMiB;
        FakeKernelState k;
        k.init(usable12);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram12, usable12));
        assert(r.updated && r.status == ReconcileStatus::kUpdated);
        assert(k.max_mem_actual == dram12 && k.machine_info.max_mem == dram12 && k.commpageMemSize() == dram12);
        assert(k.reconciled);
    }

    // 3. 24 GB SM8850 SKU happy path.
    {
        const uint64_t dram24 = 24ULL * kPhysicalMemGiB;
        const uint64_t usable24 = 0x53C000000ULL + 634ULL * kPhysicalMemMiB;
        FakeKernelState k;
        k.init(usable24);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram24, usable24));
        assert(r.updated && r.status == ReconcileStatus::kUpdated);
        assert(k.max_mem_actual == dram24 && k.machine_info.max_mem == dram24 && k.commpageMemSize() == dram24);
    }

    // 4. Explicit memory-outside=0 boot-arg: MUST skip on 12 GB, 16 GB, and 24 GB alike,
    //    leaving ALL 3 targets untouched.
    for (uint64_t gb : {12ULL, 16ULL, 24ULL}) {
        const uint64_t dram = gb * kPhysicalMemGiB;
        const uint64_t usable = dram - 3ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram, usable, false, true));
        assert(!r.updated && r.status == ReconcileStatus::kMemoryOutsideDisabled);
        assert(k.max_mem_actual == usable && k.machine_info.max_mem == usable && k.commpageMemSize() == usable);
        assert(!k.reconciled);
    }

    // 5. Explicit maxmem= boot-arg: leaves ALL 3 targets untouched.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t clamped = 8ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(clamped);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, clamped, true, false));
        assert(!r.updated && r.status == ReconcileStatus::kMaxMemBootArg);
        assert(k.max_mem_actual == clamped && k.machine_info.max_mem == clamped && k.commpageMemSize() == clamped);
        assert(!k.reconciled);
    }

    // 6. machine_info prior value mismatch: ALL 3 targets (including max_mem_actual!) stay untouched.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        k.machine_info.max_mem = 13ULL * kPhysicalMemGiB; // unexpected mismatch
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16));
        assert(!r.updated && r.status == ReconcileStatus::kMachineInfoMismatch);
        assert(k.max_mem_actual == usable16);
        assert(k.machine_info.max_mem == 13ULL * kPhysicalMemGiB);
        assert(k.commpageMemSize() == usable16);
        assert(!k.reconciled);
    }

    // 7. machine_info ABI structural mismatch (version/CPU counts): fail closed, zero writes.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        k.machine_info.major_version = 99;
        auto t = k.targets();
        assert(applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kMachineInfoMismatch);
        assert(k.max_mem_actual == usable16 && k.commpageMemSize() == usable16 && !k.reconciled);

        k.init(usable16);
        k.machine_info.max_cpus = 0;
        assert(applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kMachineInfoMismatch);
        assert(k.max_mem_actual == usable16 && !k.reconciled);
    }

    // 8. Commpage unavailable (nullptr): ALL 3 targets stay untouched (no partial update).
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        auto t = k.targets(/*with_commpage=*/false);
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16));
        assert(!r.updated && r.status == ReconcileStatus::kCommPageUnavailable);
        assert(k.max_mem_actual == usable16 && k.machine_info.max_mem == usable16);
        assert(!k.reconciled);
    }

    // 9. Commpage prior value, version, or adjacent CPU count mismatch: zero partial updates.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        *reinterpret_cast<uint64_t *>(k.commpage + kArmCommPageMemorySizeOffset) = 13ULL * kPhysicalMemGiB;
        auto t = k.targets();
        assert(applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kCommPageMismatch);
        assert(k.max_mem_actual == usable16 && k.machine_info.max_mem == usable16 &&
               k.commpageMemSize() == 13ULL * kPhysicalMemGiB && !k.reconciled);

        k.init(usable16);
        *reinterpret_cast<uint16_t *>(k.commpage + kArmCommPageVersionOffset) = 4; // unknown commpage version
        assert(applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kCommPageMismatch);
        assert(k.max_mem_actual == usable16 && k.machine_info.max_mem == usable16 && !k.reconciled);

        k.init(usable16);
        k.commpage[kArmCommPageLogicalCpusOffset] = 4; // disagrees with machine_info.logical_cpu_max (8)
        assert(applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kCommPageMismatch);
        assert(k.max_mem_actual == usable16 && k.machine_info.max_mem == usable16 && !k.reconciled);
    }

    // 10. Unsupported / unknown XNU kernel version: fail closed, zero writes.
    for (const char *bad_ver : {
             static_cast<const char *>(nullptr),
             "",
             "Darwin Kernel Version 26.0.0: root:xnu-13000.1.0~1/RELEASE_ARM64_T8132",
         }) {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        auto t = k.targets();
        const auto r = applyPhysicalMemoryReconcile(t, FakeKernelState::makeCtx(dram16, usable16, false, false, bad_ver));
        assert(!r.updated && r.status == ReconcileStatus::kUnsupportedKernelVersion);
        assert(k.max_mem_actual == usable16 && k.machine_info.max_mem == usable16 &&
               k.commpageMemSize() == usable16 && !k.reconciled);
    }

    // 11. Failed attempt must NOT latch reconciled: a subsequent valid call succeeds cleanly.
    {
        const uint64_t dram16 = 16ULL * kPhysicalMemGiB;
        const uint64_t usable16 = 14ULL * kPhysicalMemGiB;
        FakeKernelState k;
        k.init(usable16);
        auto t_no_cp = k.targets(/*with_commpage=*/false);
        assert(applyPhysicalMemoryReconcile(t_no_cp, FakeKernelState::makeCtx(dram16, usable16)).status ==
               ReconcileStatus::kCommPageUnavailable);
        assert(!k.reconciled);
        auto t_ok = k.targets(/*with_commpage=*/true);
        const auto r = applyPhysicalMemoryReconcile(t_ok, FakeKernelState::makeCtx(dram16, usable16));
        assert(r.updated && r.status == ReconcileStatus::kUpdated && k.reconciled);
        assert(k.max_mem_actual == dram16 && k.machine_info.max_mem == dram16 && k.commpageMemSize() == dram16);
    }

    // 12. Pure range & secondary 4 GiB carveout boundary guards.
    {
        const uint64_t usable = 15ULL * kPhysicalMemGiB;
        assert(!reconcilePhysicalMemorySize(0, usable, usable, false).updated);
        assert(!reconcilePhysicalMemorySize(16ULL * kPhysicalMemGiB + 4096, usable, usable, false).updated);
        assert(!reconcilePhysicalMemorySize(12ULL * kPhysicalMemGiB, usable, usable, false).updated);
        assert(!reconcilePhysicalMemorySize(usable, usable, usable, false).updated);
        assert(!reconcilePhysicalMemorySize(16ULL * kPhysicalMemGiB, 0, usable, false).updated);
        const uint64_t dram12 = 12ULL * kPhysicalMemGiB;
        assert(reconcilePhysicalMemorySize(dram12, 8ULL * kPhysicalMemGiB, 8ULL * kPhysicalMemGiB, false).updated);
        assert(!reconcilePhysicalMemorySize(dram12, 8ULL * kPhysicalMemGiB - kPhysicalMemMiB,
                                            8ULL * kPhysicalMemGiB - kPhysicalMemMiB, false).updated);
    }

    std::printf("PASS physical_memory_host (12 suites: 12GB/16GB/24GB/atomic/version/layout/outside0/retry)\n");
    return 0;
}
