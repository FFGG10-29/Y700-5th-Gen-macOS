// SPDX-License-Identifier: BSD-2-Clause-Patent
// MobileGestalt in 26C5035r waits for this IOService class when it cannot
// read SysCfg. Its match callback reads AppleDiagnosticDataSysCfg and
// completes even when the client's sandbox denies that property.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>

#include "PhysicalMemoryReporting.h"

extern "C" {
extern uint64_t gDramSize;
extern vm_address_t commpage_rw_addr;
extern const char version[];
extern const int version_major;
extern const int version_minor;
extern baldur::platform::XnuMachineInfo machine_info;
}

namespace {

void reconcilePlatformPhysicalMemory()
{
    static bool sReconciled = false;
    if (sReconciled)
        return;

    uint64_t maxmem_arg = 0;
    const bool has_maxmem =
        PE_parse_boot_argn("maxmem", &maxmem_arg, sizeof(maxmem_arg)) && maxmem_arg != 0;
    uint32_t memory_outside_arg = 1;
    const bool memory_outside_disabled =
        PE_parse_boot_argn("memory-outside", &memory_outside_arg, sizeof(memory_outside_arg)) &&
        memory_outside_arg == 0;

    baldur::platform::PhysicalMemoryTargets targets {
        &max_mem_actual,
        &machine_info,
        reinterpret_cast<uint8_t *>(commpage_rw_addr),
        &sReconciled,
    };
    const baldur::platform::PhysicalMemoryContext ctx {
        version,
        static_cast<int32_t>(version_major),
        static_cast<int32_t>(version_minor),
        gDramSize,
        max_mem,
        has_maxmem,
        memory_outside_disabled,
    };

    const auto res = baldur::platform::applyPhysicalMemoryReconcile(targets, ctx);
    if (res.updated) {
        IOLog("ARMPlatformStandIn: hw.memsize reconciled to %llu MiB "
              "(usable %llu MiB, firmware carveout %llu MiB, atomic=1)\n",
              (unsigned long long)(res.reported_bytes >> 20),
              (unsigned long long)(max_mem >> 20),
              (unsigned long long)(res.carveout_bytes >> 20));
    } else if (res.status != baldur::platform::ReconcileStatus::kAlreadyReconciled) {
        IOLog("ARMPlatformStandIn: hw.memsize reconcile skipped (%s; dram=%llu MiB, usable=%llu MiB)\n",
              baldur::platform::reconcileStatusName(res.status),
              (unsigned long long)(gDramSize >> 20),
              (unsigned long long)(max_mem >> 20));
    }
}

} // namespace

class AppleDiagnosticDataAccessReadOnly : public IOService {
    OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, IOService)

bool AppleDiagnosticDataAccessReadOnly::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    // Runs after ml_adopt_outside_memory() and commpage_populate(), before launchd.
    reconcilePlatformPhysicalMemory();

    // Our provider is the /chosen nub. Publish only the board's SysCfg,
    // before notifying clients. There is no flash device or user client.
    OSObject *source = provider->copyProperty("syscfg-v2-data");
    OSData *data = OSDynamicCast(OSData, source);
    bool published = data && setProperty("AppleDiagnosticDataSysCfg", data);
    OSSafeReleaseNULL(source);
    if (!published)
        return false;

    registerService();
    return true;
}
