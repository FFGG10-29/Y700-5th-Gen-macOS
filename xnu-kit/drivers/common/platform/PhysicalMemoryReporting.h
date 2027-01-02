// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reconcile macOS hw.memsize (max_mem_actual), host_basic_info (machine_info.max_mem),
// and arm64 _COMM_PAGE_MEMORY_SIZE with installed physical DRAM reported by ABL/UEFI in
// /chosen/dram-size across all SM8850 baldur RAM SKUs (12 GB, 16 GB, 24 GB, etc.), while
// leaving hw.memsize_usable (max_mem) and VM allocator bounds (sane_size, gPhysSize)
// strictly at actual usable RAM.
//
// Compatibility & atomicity contract:
//   - Compatible with xnu-12377.121.6 (macOS 27.3 26C5035r) without an out-of-tree XNU rebuild.
//   - Fails closed on unknown XNU kernel trains, mismatched machine_info/commpage
//     ABI fingerprints, or developer boot-args (maxmem=, memory-outside=0).
//   - Validates every target BEFORE writing any byte so partial updates cannot occur;
//     latches `reconciled` only after all targets commit cleanly.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace baldur::platform {

constexpr uint64_t kPhysicalMemMiB = 1ULL << 20;
constexpr uint64_t kPhysicalMemGiB = 1ULL << 30;
// SM8850 firmware (TrustZone, Gunyah, ADSP/CDSP, XBL/AOP, PIL, ext DP scanout, UEFI DXE)
// carves out ~2.41 GiB from physical DRAM on baldur (~634 MiB low-2G outside adopted + ~13 GiB/9 GiB high).
// Retain a 4 GiB cap as secondary defense alongside the explicit memory-outside=0 boot-arg check.
constexpr uint64_t kMaxFirmwareCarveoutBytes = 4ULL * kPhysicalMemGiB;

// Pinned XNU ABI constants matching osfmk/arm/cpu_capabilities.h on xnu-12377.121.6.
constexpr const char kSupportedXnuVersionToken[] = "xnu-12377.";
constexpr size_t kArmCommPageVersionOffset = 0x01E;
constexpr size_t kArmCommPagePhysicalCpusOffset = 0x035;
constexpr size_t kArmCommPageLogicalCpusOffset = 0x036;
constexpr size_t kArmCommPageMemorySizeOffset = 0x038;
constexpr uint16_t kArmCommPageExpectedVersion = 3;
constexpr int32_t kMaxSaneCpuCount = 256;

// Layout mirror of XNU osfmk/mach/machine.h (MACH_KERNEL_PRIVATE struct machine_info).
struct XnuMachineInfo {
    int32_t  major_version;
    int32_t  minor_version;
    int32_t  max_cpus;
    uint32_t memory_size;
    uint64_t max_mem;
    uint32_t physical_cpu;
    int32_t  physical_cpu_max;
    uint32_t logical_cpu;
    int32_t  logical_cpu_max;
};
static_assert(offsetof(XnuMachineInfo, major_version) == 0, "unexpected machine_info.major_version offset");
static_assert(offsetof(XnuMachineInfo, max_mem) == 16, "unexpected machine_info.max_mem offset");
static_assert(offsetof(XnuMachineInfo, physical_cpu_max) == 28, "unexpected machine_info.physical_cpu_max offset");
static_assert(offsetof(XnuMachineInfo, logical_cpu_max) == 36, "unexpected machine_info.logical_cpu_max offset");

enum class ReconcileStatus : uint32_t {
    kUpdated = 0,
    kAlreadyReconciled,
    kUnsupportedKernelVersion,
    kMaxMemBootArg,
    kMemoryOutsideDisabled,
    kInvalidRange,
    kMissingTargets,
    kMachineInfoMismatch,
    kCommPageUnavailable,
    kCommPageMismatch,
};

inline const char *reconcileStatusName(ReconcileStatus status)
{
    switch (status) {
    case ReconcileStatus::kUpdated: return "updated";
    case ReconcileStatus::kAlreadyReconciled: return "already-reconciled";
    case ReconcileStatus::kUnsupportedKernelVersion: return "unsupported-kernel-version";
    case ReconcileStatus::kMaxMemBootArg: return "maxmem-boot-arg";
    case ReconcileStatus::kMemoryOutsideDisabled: return "memory-outside-disabled";
    case ReconcileStatus::kInvalidRange: return "invalid-range";
    case ReconcileStatus::kMissingTargets: return "missing-targets";
    case ReconcileStatus::kMachineInfoMismatch: return "machine-info-mismatch";
    case ReconcileStatus::kCommPageUnavailable: return "commpage-unavailable";
    case ReconcileStatus::kCommPageMismatch: return "commpage-mismatch";
    }
    return "unknown";
}

struct PhysicalMemoryReconcileResult {
    uint64_t reported_bytes;
    uint64_t carveout_bytes;
    bool updated;
    ReconcileStatus status;
};

// Free-standing substring check (no libc/std::string dependency so header works identically
// in XNU kexts and host ASan/UBSan tests).
inline bool isSupportedXnuKernelVersion(const char *kernel_version)
{
    if (!kernel_version)
        return false;
    const char *needle = kSupportedXnuVersionToken;
    for (size_t i = 0; kernel_version[i] != '\0'; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && kernel_version[i + j] == needle[j])
            ++j;
        if (needle[j] == '\0')
            return true;
    }
    return false;
}

inline PhysicalMemoryReconcileResult reconcilePhysicalMemorySize(
    uint64_t dram_size_bytes,
    uint64_t usable_bytes,
    uint64_t current_reported_bytes,
    bool maxmem_boot_arg_set,
    bool memory_outside_disabled = false)
{
    if (maxmem_boot_arg_set) {
        return {current_reported_bytes, 0, false, ReconcileStatus::kMaxMemBootArg};
    }
    if (memory_outside_disabled) {
        return {current_reported_bytes, 0, false, ReconcileStatus::kMemoryOutsideDisabled};
    }
    if (dram_size_bytes == 0 || usable_bytes == 0) {
        return {current_reported_bytes, 0, false, ReconcileStatus::kInvalidRange};
    }
    if ((dram_size_bytes & (kPhysicalMemMiB - 1)) != 0 ||
        dram_size_bytes <= current_reported_bytes ||
        dram_size_bytes < usable_bytes) {
        return {current_reported_bytes, 0, false, ReconcileStatus::kInvalidRange};
    }
    const uint64_t carveout = dram_size_bytes - usable_bytes;
    if (carveout == 0 || carveout > kMaxFirmwareCarveoutBytes) {
        return {current_reported_bytes, 0, false, ReconcileStatus::kInvalidRange};
    }
    return {dram_size_bytes, carveout, true, ReconcileStatus::kUpdated};
}

struct PhysicalMemoryTargets {
    uint64_t *max_mem_actual;
    XnuMachineInfo *machine_info;
    uint8_t *commpage_rw_base;
    bool *reconciled;
};

struct PhysicalMemoryContext {
    const char *kernel_version;
    int32_t expected_version_major;
    int32_t expected_version_minor;
    uint64_t dram_size_bytes;
    uint64_t usable_bytes;
    bool maxmem_boot_arg_set;
    bool memory_outside_disabled;
};

// All-or-nothing transaction: verifies kernel version, boot-args, range math,
// machine_info ABI layout/prior value, and commpage ABI fingerprint/prior value
// BEFORE mutating any target. On any failure, leaves all targets untouched and
// does not latch `*targets.reconciled`.
inline PhysicalMemoryReconcileResult applyPhysicalMemoryReconcile(
    PhysicalMemoryTargets &targets,
    const PhysicalMemoryContext &ctx)
{
    if (!targets.max_mem_actual || !targets.reconciled) {
        return {0, 0, false, ReconcileStatus::kMissingTargets};
    }
    const uint64_t prev_reported = *targets.max_mem_actual;
    if (*targets.reconciled) {
        return {prev_reported, 0, false, ReconcileStatus::kAlreadyReconciled};
    }
    if (!isSupportedXnuKernelVersion(ctx.kernel_version)) {
        return {prev_reported, 0, false, ReconcileStatus::kUnsupportedKernelVersion};
    }
    const auto math = reconcilePhysicalMemorySize(
        ctx.dram_size_bytes,
        ctx.usable_bytes,
        prev_reported,
        ctx.maxmem_boot_arg_set,
        ctx.memory_outside_disabled);
    if (!math.updated) {
        return math;
    }

    // Verify machine_info ABI layout (fields before and after max_mem) and prior value.
    if (!targets.machine_info) {
        return {prev_reported, 0, false, ReconcileStatus::kMachineInfoMismatch};
    }
    const XnuMachineInfo &mi = *targets.machine_info;
    const bool mi_layout_ok =
        mi.major_version == ctx.expected_version_major &&
        mi.minor_version == ctx.expected_version_minor &&
        mi.max_cpus > 0 && mi.max_cpus <= kMaxSaneCpuCount &&
        mi.physical_cpu_max > 0 && mi.physical_cpu_max <= mi.max_cpus &&
        mi.logical_cpu_max >= mi.physical_cpu_max && mi.logical_cpu_max <= mi.max_cpus;
    const bool mi_value_ok = (mi.max_mem == prev_reported || mi.max_mem == ctx.usable_bytes);
    if (!mi_layout_ok || !mi_value_ok) {
        return {prev_reported, 0, false, ReconcileStatus::kMachineInfoMismatch};
    }

    // Verify commpage RW mapping, ABI version, adjacent CPU counts, and prior memory size.
    if (!targets.commpage_rw_base) {
        return {prev_reported, 0, false, ReconcileStatus::kCommPageUnavailable};
    }
    const uint16_t comm_ver = *reinterpret_cast<const volatile uint16_t *>(
        targets.commpage_rw_base + kArmCommPageVersionOffset);
    const uint8_t comm_phys_cpus = *reinterpret_cast<const volatile uint8_t *>(
        targets.commpage_rw_base + kArmCommPagePhysicalCpusOffset);
    const uint8_t comm_log_cpus = *reinterpret_cast<const volatile uint8_t *>(
        targets.commpage_rw_base + kArmCommPageLogicalCpusOffset);
    volatile uint64_t *comm_mem_slot = reinterpret_cast<volatile uint64_t *>(
        targets.commpage_rw_base + kArmCommPageMemorySizeOffset);
    const uint64_t comm_cur = *comm_mem_slot;
    const bool comm_layout_ok =
        comm_ver == kArmCommPageExpectedVersion &&
        comm_phys_cpus == static_cast<uint8_t>(mi.physical_cpu_max) &&
        comm_log_cpus == static_cast<uint8_t>(mi.logical_cpu_max);
    const bool comm_value_ok =
        (comm_cur == mi.max_mem || comm_cur == prev_reported || comm_cur == ctx.usable_bytes);
    if (!comm_layout_ok || !comm_value_ok) {
        return {prev_reported, 0, false, ReconcileStatus::kCommPageMismatch};
    }

    // Phase 2: All checks passed; commit all three reporting targets atomically.
    *targets.max_mem_actual = math.reported_bytes;
    targets.machine_info->max_mem = math.reported_bytes;
    *comm_mem_slot = math.reported_bytes;
    *targets.reconciled = true;
    return math;
}

} // namespace baldur::platform
