// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable built-in vs external/AirPlay mirror master, stream orientation, and HiDPI guard planners
// (adapted from OPPO #447 / #450 for Y700 5th Gen / baldur 1904x3040).
//
// No macOS framework or kernel dependencies; host-tested in tests/display_orient_plan_host.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gopdisplay {
namespace orient {

struct OnlineDisplayInfo {
    uint32_t displayId = 0;
    bool isBuiltin = false;
    bool isMain = false;
    bool isInMirrorSet = false;
    uint32_t mirrorsDisplayId = 0;
    uint32_t rotationDeg = 0;
    uint32_t pixelsWidth = 0;
    uint32_t pixelsHeight = 0;
};

// Normalize arbitrary signed rotation degrees (e.g. -90, 450, 180) to canonical {0, 90, 180, 270}.
inline uint32_t normalizeRotationDeg(int32_t deg)
{
    int32_t m = deg % 360;
    if (m < 0) m += 360;
    if (m >= 315 || m < 45) return 0u;
    if (m < 135) return 90u;
    if (m < 225) return 180u;
    return 270u;
}

inline uint32_t selectBuiltinDisplayId(const OnlineDisplayInfo *displays, size_t count, uint32_t fallbackMainId)
{
    if (!displays || count == 0u) return 0u;
    for (size_t i = 0u; i < count; ++i) {
        if (displays[i].isBuiltin && displays[i].displayId != 0u) return displays[i].displayId;
    }
    if (fallbackMainId != 0u) {
        for (size_t i = 0u; i < count; ++i) {
            if (displays[i].displayId == fallbackMainId) return fallbackMainId;
        }
    }
    return displays[0].displayId;
}

inline bool isExternalOnlineDisplay(const OnlineDisplayInfo &d, uint32_t builtinDisplayId)
{
    return !d.isBuiltin && d.displayId != 0u && d.displayId != builtinDisplayId;
}

// Guard built-in panel HiDPI scale math (e.g. integer 2x Retina backing on baldur 1904x3040)
// so it is never applied to an external monitor or AirPlay target.
inline bool shouldPreserveBuiltinHiDpiScale(uint32_t targetDisplayId, uint32_t builtinDisplayId)
{
    return targetDisplayId != 0u && targetDisplayId == builtinDisplayId;
}

struct BuiltinMirrorMasterPlan {
    bool shouldPromote = false;
    uint32_t builtinDisplayId = 0;
    uint32_t prevMasterDisplayId = 0;
    uint32_t nextLastPromotedMasterId = 0;
    uint32_t slaveCount = 0;
    uint32_t slaveDisplayIds[8] = {};
};

// When an external/AirPlay display enters a mirror set with the built-in panel, macOS may default
// to making the external 16:9 display Mirror Master, letterboxing the tablet. Promote the built-in
// panel to Mirror Master once per mirror session (tracked via `lastPromotedMasterId` so an explicit
// user choice to optimize for the external display in the same session is respected, and Extended mode
// is left untouched).
inline BuiltinMirrorMasterPlan planBuiltinMirrorMaster(const OnlineDisplayInfo *displays, size_t count,
                                                       uint32_t fallbackMainId, uint32_t lastPromotedMasterId)
{
    BuiltinMirrorMasterPlan plan{};
    uint32_t effectiveLast = 0u;
    if (displays && lastPromotedMasterId != 0u) {
        for (size_t i = 0u; i < count; ++i) {
            if (displays[i].displayId == lastPromotedMasterId && displays[i].isInMirrorSet) {
                effectiveLast = lastPromotedMasterId;
                break;
            }
        }
    }
    plan.nextLastPromotedMasterId = effectiveLast;
    if (!displays || count < 2u) return plan;

    const uint32_t builtinId = selectBuiltinDisplayId(displays, count, fallbackMainId);
    if (builtinId == 0u) return plan;

    const OnlineDisplayInfo *builtin = nullptr;
    for (size_t i = 0u; i < count; ++i) {
        if (displays[i].displayId == builtinId) {
            builtin = &displays[i];
            break;
        }
    }
    if (!builtin || !builtin->isInMirrorSet) return plan;

    const uint32_t curMaster = builtin->mirrorsDisplayId;
    if (curMaster == 0u || curMaster == builtinId) return plan;
    if (curMaster == effectiveLast) return plan;

    plan.builtinDisplayId = builtinId;
    plan.prevMasterDisplayId = curMaster;
    for (size_t i = 0u; i < count && plan.slaveCount < 8u; ++i) {
        const OnlineDisplayInfo &d = displays[i];
        if (!isExternalOnlineDisplay(d, builtinId)) continue;
        if (d.displayId == curMaster || d.mirrorsDisplayId == curMaster) {
            plan.slaveDisplayIds[plan.slaveCount++] = d.displayId;
        }
    }
    if (plan.slaveCount > 0u) {
        plan.shouldPromote = true;
        plan.nextLastPromotedMasterId = curMaster;
    }
    return plan;
}

struct MirrorRefreshPlan {
    bool shouldRefresh = false;
    uint32_t builtinDisplayId = 0;
    int32_t nextMirroredOrient = -1; // -1 = none mirrored, 0 = portrait stream, 1 = landscape stream
    uint32_t slaveCount = 0;
    uint32_t slaveDisplayIds[8] = {};
};

// Asymmetric one-time upgrade (0 -> 1) for mirrored external/AirPlay VirtualDisplay streams:
//   - A landscape stream renders both landscape and upright portrait cleanly without windowboxing.
//   - A portrait stream (started while tablet is portrait) windowboxes subsequent landscape rotation
//     unless refreshed once (`shouldRefresh = true` on 0 -> 1 transition).
//   - Already on landscape (`lastStreamOrient == 1`): stays `1` across all rotations (zero flicker).
inline MirrorRefreshPlan planMirroredExternalRefreshForTarget(const OnlineDisplayInfo *displays, size_t count,
                                                              uint32_t fallbackMainId, int32_t lastStreamOrient,
                                                              int32_t targetBuiltinRotDeg)
{
    MirrorRefreshPlan plan{};
    plan.nextMirroredOrient = -1;
    if (!displays || count < 2u) return plan;

    const uint32_t builtinId = selectBuiltinDisplayId(displays, count, fallbackMainId);
    if (builtinId == 0u) return plan;

    plan.builtinDisplayId = builtinId;
    for (size_t i = 0u; i < count && plan.slaveCount < 8u; ++i) {
        const OnlineDisplayInfo &d = displays[i];
        if (!isExternalOnlineDisplay(d, builtinId)) continue;
        if (d.isInMirrorSet && d.mirrorsDisplayId == builtinId) {
            plan.slaveDisplayIds[plan.slaveCount++] = d.displayId;
        }
    }
    if (plan.slaveCount == 0u) return plan;

    const uint32_t norm = normalizeRotationDeg(targetBuiltinRotDeg);
    const int32_t targetOrient = (norm == 90u || norm == 270u) ? 1 : 0;
    if (lastStreamOrient < 0) {
        plan.nextMirroredOrient = targetOrient;
        return plan;
    }
    if (lastStreamOrient == 1) {
        plan.nextMirroredOrient = 1;
        return plan;
    }
    if (targetOrient == 1) {
        plan.shouldRefresh = true;
        plan.nextMirroredOrient = 1;
    } else {
        plan.nextMirroredOrient = 0;
    }
    return plan;
}

inline MirrorRefreshPlan planMirroredExternalRefreshIfNeeded(const OnlineDisplayInfo *displays, size_t count,
                                                           uint32_t fallbackMainId, int32_t lastStreamOrient)
{
    MirrorRefreshPlan plan{};
    plan.nextMirroredOrient = -1;
    if (!displays || count < 2u) return plan;

    const uint32_t builtinId = selectBuiltinDisplayId(displays, count, fallbackMainId);
    if (builtinId == 0u) return plan;

    const OnlineDisplayInfo *builtin = nullptr;
    for (size_t i = 0u; i < count; ++i) {
        if (displays[i].displayId == builtinId) {
            builtin = &displays[i];
            break;
        }
    }
    if (!builtin) return plan;

    return planMirroredExternalRefreshForTarget(displays, count, fallbackMainId, lastStreamOrient,
                                                static_cast<int32_t>(builtin->rotationDeg));
}

}  // namespace orient
}  // namespace gopdisplay
