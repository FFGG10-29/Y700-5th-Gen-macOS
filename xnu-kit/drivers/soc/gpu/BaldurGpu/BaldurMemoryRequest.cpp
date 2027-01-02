// SPDX-License-Identifier: BSD-2-Clause-Patent
// Follows the displays' power (NativeGopDisplay's "sm8750-display-power", messaged on each change) and swaps the request of BaldurMemoryRequest.h.
// Sm8750DisplayFollow.h follows the panel only; here a monitor counts as much. The messages only wake the thread, which reads every display itself.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>

#include "BaldurMemoryRequest.h"

extern "C" {
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
void baldur_memory_follow_displays(uint32_t memoryBus, uint32_t cacheBus);
int baldur_displays_all_off(void);
}

namespace {

using baldur_memory::Display;
constexpr unsigned kDisplays = 4;                                               // the panel, a monitor, and room
IOLock *gLock;                                                                  // the two below
IOService *gDisplays[kDisplays];
bool gNews;
uint32_t gBus[2];                                                               // cmd-db addresses of MC0 and SH0
volatile uint32_t gDisplaysAllOff = 0u;

void news()
{
    IOLockLock(gLock);
    gNews = true;
    IOLockWakeup(gLock, &gNews, true);
    IOLockUnlock(gLock);
}

IOReturn changed(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    if (type != kIOMessageServicePropertyChange && type != kIOMessageServiceIsTerminated) return kIOReturnUnsupported;
    news();
    return kIOReturnSuccess;
}

bool found(void *, void *, IOService *display, IONotifier *)
{
    IOLockLock(gLock);
    unsigned i = 0;
    while (i < kDisplays - 1 && gDisplays[i]) ++i;                              // more than there is room for: the last place stays taken by a lit one
    const bool ours = !gDisplays[i];
    if (ours) display->retain(), gDisplays[i] = display;
    IOLockUnlock(gLock);
    if (ours) (void)display->registerInterest(gIOGeneralInterest, changed, nullptr);
    news();
    return true;
}

Display stateOf(IOService *display)
{
    OSObject *o = display->copyProperty("sm8750-display-power");
    const OSBoolean *on = OSDynamicCast(OSBoolean, o);
    const Display state = !on ? Display::unknown : on->isTrue() ? Display::lit : Display::off;
    OSSafeReleaseNULL(o);
    return state;
}

// Under the lock. A display that went leaves its place.
bool allOff()
{
    Display states[kDisplays] = {};
    for (unsigned i = 0; i < kDisplays; ++i) {
        if (gDisplays[i] && gDisplays[i]->isInactive()) OSSafeReleaseNULL(gDisplays[i]);
        if (gDisplays[i]) states[i] = stateOf(gDisplays[i]);
    }
    return baldur_memory::allOff(states);
}

void work(void *, wait_result_t)
{
    bool dark = false;                                                          // what the request says now: the boot chain's stands
    for (;;) {
        IOLockLock(gLock);
        while (!gNews) IOLockSleep(gLock, &gNews, THREAD_UNINT);
        gNews = false;
        const bool wanted = allOff();
        __atomic_store_n(&gDisplaysAllOff, wanted ? 1u : 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gLock);
        if (wanted == dark) continue;
        const baldur_memory::Request &request = wanted ? baldur_memory::kDark : baldur_memory::kBoot;
        const sm8750_rpmh_cmd both[] = {{gBus[0], request.memory, 1u}, {gBus[1], request.cache, 1u}};
        const int kr = sm8750_rpmh_write_batch(0u, both, 2u);                   // takes turns with the other drivers, waits for the answer
        if (kr == KERN_SUCCESS) dark = wanted;                                  // else the next change sends it again
        else IOLog("BaldurMemory: the request for %s displays failed (%d)\n", wanted ? "dark" : "lit", kr);
    }
}

}  // namespace

int baldur_displays_all_off(void)
{
    return static_cast<int>(__atomic_load_n(&gDisplaysAllOff, __ATOMIC_ACQUIRE));
}

void baldur_memory_follow_displays(uint32_t memoryBus, uint32_t cacheBus)
{
    if (gLock || !memoryBus || !cacheBus || !(gLock = IOLockAlloc())) return;
    gBus[0] = memoryBus;
    gBus[1] = cacheBus;
    thread_t thread = nullptr;
    if (kernel_thread_start(work, nullptr, &thread) != KERN_SUCCESS) return;
    thread_deallocate(thread);
    if (OSDictionary *match = IOService::serviceMatching("NativeGopDisplay")) {
        (void)IOService::addMatchingNotification(gIOPublishNotification, match, found, nullptr, nullptr);
        match->release();
    }
}
