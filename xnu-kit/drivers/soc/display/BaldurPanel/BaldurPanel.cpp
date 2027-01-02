// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurPanel: puts baldur's glass to sleep while macOS's display is off (PanelSleep.h). NativeGopDisplay asks for it with the call it
// makes to Sm8750Dpu on piano, "Sm8750DpuPanel" (param1 = on), from its copy worker, after the backlight is dark and the touch
// controller's bus is parked. Off without sm8750-dpu-panel=1, the argument NativeGopDisplay reads as well.
//
// It writes the two DSI links' and the two engines' registers and the glass's reset line, no clock and no supply. The service is only
// registered when the panel is found as the boot loader leaves it and the reset line is the output it should be.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>
#include <Sm8850Spmi.h>
#include "PanelHealthWatch.h"
#include "PanelSleep.h"

namespace {

// Device tree of this tablet: mdss_mdp@9800000 (mdp_phys + 0x1000), mdss_dsi_ctrl0/1.
constexpr uint64_t kMdp = 0x09801000, kMdpBytes = 0x190000, kDsi[2] = {0x09ac0000, 0x09ac3000}, kPage = 0x1000;
// splash_region@fc800000, 0x2b00000 bytes: the picture takes the first 7616 * 3040. The last page is free, and the display reads it
// through the same 1 GiB identity block of the boot loader's tables as the picture.
constexpr uint64_t kCommands = 0xfc800000 + 0x2b00000 - kPage;
// platform-reset-gpio: pin 10 of pmh0110_f_e0, SID 5, peripheral 0x8800 + 0x100 * (10 - 1).
constexpr uint16_t kResetPin = 5u << 8 | 0x91;
constexpr uint8_t kPinMode = 0x40, kPinLevel = 0x44, kPinEnable = 0x46, kPinIsGpio = 0x10, kPinOutput = 1, kPinHigh = 0x80, kPinOn = 0x80;

class Memory {
public:
    bool open(uint64_t at, uint64_t bytes)
    {
        IODeviceMemory *memory = IODeviceMemory::withRange(at, bytes);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        return map != nullptr;
    }
    void close() { OSSafeReleaseNULL(map); }
    volatile uint32_t &word(uint64_t at) const { return *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + at); }
    uint32_t get(uint64_t at) const { return word(at); }
    void put(uint64_t at, uint32_t value) const
    {
        word(at) = value;
        __builtin_arm_dsb(0xf);
    }
private:
    IOMemoryMap *map = nullptr;
};

// The arbiter's pages for sm8850spmi, all mapped before the first transaction.
struct Arbiter {
    struct Window { uint64_t at, bytes; Memory memory; bool open; } windows[5] = {
        {sm8850spmi::kCore, kPage, {}, false},
        {sm8850spmi::kMap, sm8850spmi::kMaxPeripherals * sizeof(uint32_t), {}, false},
        {sm8850spmi::kBus0Owner, sm8850spmi::kMaxPeripherals * sizeof(uint32_t), {}, false},
        {0, kPage, {}, false}, {0, kPage, {}, false},   // the read and the write channel
    };
    Window *of(uint64_t at)
    {
        for (Window &one : windows) if (one.open && at >= one.at && at - one.at < one.bytes) return &one;
        return nullptr;
    }
    bool openTables()
    {
        for (unsigned i = 0; i < 3; ++i)
            if (!windows[i].memory.open(windows[i].at, windows[i].bytes)) return false;
            else windows[i].open = true;
        return true;
    }
    static bool map(void *self, uint64_t at)
    {
        auto *const all = static_cast<Arbiter *>(self);
        if (all->of(at)) return true;
        for (unsigned i = 3; i < 5; ++i) {
            Window &one = all->windows[i];
            if (one.open) continue;
            one.at = at & ~(kPage - 1);
            return one.open = one.memory.open(one.at, one.bytes);
        }
        return false;
    }
    static uint32_t read(void *self, uint64_t at)
    {
        const Window *const one = static_cast<Arbiter *>(self)->of(at);
        return one ? one->memory.get(at - one->at) : 0;
    }
    static void write(void *self, uint64_t at, uint32_t value)
    {
        if (const Window *const one = static_cast<Arbiter *>(self)->of(at)) one->memory.put(at - one->at, value);
    }
    static void delay(void *, unsigned us) { IODelay(us); }
    void close()
    {
        for (Window &one : windows) one.memory.close(), one.open = false;
    }
};

struct Hardware {   // for PanelSleep.h
    Memory controller, links[2], commands;
    Arbiter arbiter;
    sm8850spmi::Peripheral pin;

    uint32_t mdp(uint32_t at) { return controller.get(at); }
    void mdp(uint32_t at, uint32_t value) { controller.put(at, value); }
    uint32_t dsi(uint32_t link, uint32_t at) { return links[link].get(at); }
    void dsi(uint32_t link, uint32_t at, uint32_t value) { links[link].put(at, value); }
    void us(uint32_t n) { IODelay(n); }
    void ms(uint32_t n) { IOSleep(n); }
    uint32_t command(const uint8_t *bytes, uint32_t length)
    {
        for (uint32_t i = 0; i < length; i += sizeof(uint32_t)) {
            uint32_t word;
            memcpy(&word, bytes + i, sizeof(word));
            commands.put(i, word);
        }
        return uint32_t(kCommands);
    }
    bool line(bool high) { return pin.update(kPinLevel, kPinHigh, high ? kPinHigh : 0); }

    const char *open()
    {
        if (!controller.open(kMdp, kMdpBytes) || !links[0].open(kDsi[0], kPage) || !links[1].open(kDsi[1], kPage) ||
            !commands.open(kCommands, kPage) || !arbiter.openTables())
            return "registers do not map";
        const sm8850spmi::Io io = {&arbiter, Arbiter::map, Arbiter::read, Arbiter::write, Arbiter::delay};
        if (const char *why = pin.open(io, kResetPin)) return why;
        uint8_t mode = 0, level = 0, on = 0;
        if (!pin.read(kPinMode, &mode, 1) || !pin.read(kPinLevel, &level, 1) || !pin.read(kPinEnable, &on, 1)) return "the reset line does not read";
        if (pin.type != kPinIsGpio || mode != kPinOutput || !(level & kPinHigh) || !(on & kPinOn)) return "the reset line is not an output that is high";
        return pin.allowWrites();
    }
    void close()
    {
        controller.close(), links[0].close(), links[1].close(), commands.close(), arbiter.close();
    }
    // DSI0 BTA readback hook for PanelHealthWatch (SM8850 DSI0 at kDsi[0] = 0x09ac0000).
    // Intentionally unimplemented until DSI0 readback register offsets (DSI_RDBK_DATA_CTRL / DSI_RDBK_DATA0)
    // and video-mode BTA safety are verified on Y700 5th Gen (CSOT NT36523) hardware.
    bool readPanelPowerMode(uint32_t &word)
    {
        word = 0;
        return false;
    }
};

Hardware gHardware;   // one glass, one service
baldurpanel::PanelSleep<Hardware> gPanel(gHardware);

}  // namespace

class BaldurPanel : public IOService {
    OSDeclareDefaultStructors(BaldurPanel)
    IOLock *lock = nullptr;
    bool stopped = false;
    bool watchOptIn = false;
    baldurpanel::HealthWatch healthWatch{};
    void release();
    IOReturn power(bool on);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};
OSDefineMetaClassAndStructors(BaldurPanel, IOService)

bool BaldurPanel::start(IOService *provider)
{
    unsigned wanted = 0;
    if (!PE_parse_boot_argn("sm8750-dpu-panel", &wanted, sizeof(wanted)) || wanted != 1 || !IOService::start(provider)) return false;
    lock = IOLockAlloc();
    const char *why = lock ? gHardware.open() : "no memory";
    if (!why && !gPanel.recognize()) why = gPanel.failed;
    if (why) {
        IOLog("BaldurPanel: the glass stays awake while the display is off: %s\n", why);
        release();
        IOService::stop(provider);
        return false;
    }
    unsigned watchWanted = 0;
    watchOptIn = PE_parse_boot_argn("baldur-panel-watch", &watchWanted, sizeof(watchWanted)) && watchWanted == 1;
    setProperty("BaldurPanelWatchEnabled", watchOptIn);
    setProperty("BaldurPanelWatchHook", "dsi0-rdbk-unverified");
    if (watchOptIn) {
        // DSI0 BTA readback is not yet verified on SM8850/NT36523; keep health watch disarmed rather than probing unverified MMIO.
        IOLog("BaldurPanel: baldur-panel-watch=1 requested, but SM8850 DSI0 readback hook is unverified on-device; keeping watch disarmed\n");
    }
    IOLog("BaldurPanel: ready, the glass sleeps while the display is off\n");
    registerService();
    return true;
}

void BaldurPanel::release()
{
    if (lock) {
        IOLockLock(lock);
        stopped = true;
        gHardware.close();
        IOLockUnlock(lock);
    } else {
        stopped = true;
        gHardware.close();
    }
}

void BaldurPanel::stop(IOService *provider)
{
    (void)power(true);
    release();
    IOService::stop(provider);
}

void BaldurPanel::free()
{
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    IOService::free();
}

// kIOReturnIOError either way makes NativeGopDisplay ask for the wake once more or keep to the backlight.
IOReturn BaldurPanel::power(bool on)
{
    if (!lock) return kIOReturnOffline;
    IOLockLock(lock);
    if (stopped) {
        IOLockUnlock(lock);
        return kIOReturnOffline;
    }
    const uint32_t before = gPanel.failures;
    const bool done = on ? gPanel.up() : gPanel.down();
    const uint32_t steps = gPanel.failures - before;
    setProperty("BaldurPanelAsleep", gPanel.asleep);
    setProperty("BaldurPanelSleeps", uint64_t(gPanel.sleeps), 32);
    if (!done || steps)
        IOLog("BaldurPanel: %s%s, %u steps failed, last: %s\n", done ? "" : "NOT ", on ? "awake" : "asleep", steps, gPanel.failed);
    IOLockUnlock(lock);
    return done ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn BaldurPanel::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (name && name->isEqualTo("Sm8750DpuPanel")) return power(p1 != nullptr);
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}
