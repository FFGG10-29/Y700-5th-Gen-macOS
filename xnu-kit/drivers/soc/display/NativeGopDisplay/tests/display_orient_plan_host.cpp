// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for NativeGopDisplay/DisplayOrientPlan.h (baldur 1904x3040 / 3040x1904 mirror & HiDPI guard logic).
#include "../DisplayOrientPlan.h"
#include <cstdio>

using namespace gopdisplay::orient;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

void testRotationNormalizationAndHiDpiGuard()
{
    CHECK(normalizeRotationDeg(0) == 0u);
    CHECK(normalizeRotationDeg(-90) == 270u);
    CHECK(normalizeRotationDeg(450) == 90u);
    CHECK(normalizeRotationDeg(180) == 180u);
    CHECK(normalizeRotationDeg(-180) == 180u);

    CHECK(shouldPreserveBuiltinHiDpiScale(1u, 1u));
    CHECK(!shouldPreserveBuiltinHiDpiScale(2u, 1u));
    CHECK(!shouldPreserveBuiltinHiDpiScale(0u, 1u));
    CHECK(!shouldPreserveBuiltinHiDpiScale(0u, 0u));
}

void testBuiltinMirrorMaster()
{
    // 1. Fresh AirPlay mirror connect on baldur (1904x3040): external (id=3) defaults as Mirror Master -> promote builtin (id=1).
    const OnlineDisplayInfo connect[2] = {
        {1u, true, false, true, 3u, 270u, 1904u, 3040u},
        {3u, false, true, true, 0u, 0u, 3840u, 2160u},
    };
    const BuiltinMirrorMasterPlan p1 = planBuiltinMirrorMaster(connect, 2u, 3u, 0u);
    CHECK(p1.shouldPromote && p1.builtinDisplayId == 1u && p1.prevMasterDisplayId == 3u &&
          p1.slaveCount == 1u && p1.slaveDisplayIds[0] == 3u && p1.nextLastPromotedMasterId == 3u);

    // 2. Steady state after promotion: builtin (id=1) is Master -> no-op, preserves token.
    const OnlineDisplayInfo steady[2] = {
        {1u, true, true, true, 0u, 270u, 1904u, 3040u},
        {3u, false, false, true, 1u, 0u, 3040u, 1904u},
    };
    const BuiltinMirrorMasterPlan p2 = planBuiltinMirrorMaster(steady, 2u, 1u, p1.nextLastPromotedMasterId);
    CHECK(!p2.shouldPromote && p2.nextLastPromotedMasterId == 3u);

    // 3. Explicit user override ("Optimize for external display") within same mirror session -> do not fight user.
    const BuiltinMirrorMasterPlan p3 = planBuiltinMirrorMaster(connect, 2u, 3u, p2.nextLastPromotedMasterId);
    CHECK(!p3.shouldPromote && p3.nextLastPromotedMasterId == 3u);

    // 4. Extended mode clears session token and leaves display config untouched.
    const OnlineDisplayInfo extended[2] = {
        {1u, true, true, false, 0u, 270u, 1904u, 3040u},
        {3u, false, false, false, 0u, 0u, 1920u, 1080u},
    };
    const BuiltinMirrorMasterPlan p4 = planBuiltinMirrorMaster(extended, 2u, 1u, p3.nextLastPromotedMasterId);
    CHECK(!p4.shouldPromote && p4.nextLastPromotedMasterId == 0u);

    // 5. Disconnect clears token so reconnect auto-promotes again.
    const OnlineDisplayInfo standalone[1] = {{1u, true, true, false, 0u, 270u, 1904u, 3040u}};
    const BuiltinMirrorMasterPlan p5 = planBuiltinMirrorMaster(standalone, 1u, 1u, p2.nextLastPromotedMasterId);
    CHECK(!p5.shouldPromote && p5.nextLastPromotedMasterId == 0u);
    const BuiltinMirrorMasterPlan p6 = planBuiltinMirrorMaster(connect, 2u, 3u, p5.nextLastPromotedMasterId);
    CHECK(p6.shouldPromote && p6.builtinDisplayId == 1u && p6.slaveCount == 1u);

    // 6. Multi-external mirror set moves all mirrored externals under builtin.
    const OnlineDisplayInfo multi[3] = {
        {1u, true, false, true, 3u, 0u, 1904u, 3040u},
        {3u, false, true, true, 0u, 0u, 3840u, 2160u},
        {4u, false, false, true, 3u, 0u, 1920u, 1080u},
    };
    const BuiltinMirrorMasterPlan p7 = planBuiltinMirrorMaster(multi, 3u, 3u, 0u);
    CHECK(p7.shouldPromote && p7.builtinDisplayId == 1u && p7.slaveCount == 2u &&
          p7.slaveDisplayIds[0] == 3u && p7.slaveDisplayIds[1] == 4u);
}

void testMirroredExternalStreamUpgrade()
{
    const OnlineDisplayInfo portrait0[2] = {
        {1u, true, true, true, 0u, 0u, 1904u, 3040u},
        {3u, false, false, true, 1u, 0u, 1904u, 3040u},
    };
    const OnlineDisplayInfo portrait180[2] = {
        {1u, true, true, true, 0u, 180u, 1904u, 3040u},
        {3u, false, false, true, 1u, 0u, 1904u, 3040u},
    };
    const OnlineDisplayInfo landscape90[2] = {
        {1u, true, true, true, 0u, 90u, 1904u, 3040u},
        {3u, false, false, true, 1u, 0u, 3040u, 1904u},
    };
    const OnlineDisplayInfo landscape270[2] = {
        {1u, true, true, true, 0u, 270u, 1904u, 3040u},
        {3u, false, false, true, 1u, 0u, 3040u, 1904u},
    };
    const OnlineDisplayInfo extMode[2] = {
        {1u, true, true, false, 0u, 90u, 1904u, 3040u},
        {3u, false, false, false, 0u, 0u, 1920u, 1080u},
    };

    const MirrorRefreshPlan r0 = planMirroredExternalRefreshIfNeeded(portrait0, 2u, 1u, -1);
    CHECK(!r0.shouldRefresh && r0.nextMirroredOrient == 0);

    const MirrorRefreshPlan r1 = planMirroredExternalRefreshIfNeeded(portrait180, 2u, 1u, r0.nextMirroredOrient);
    CHECK(!r1.shouldRefresh && r1.nextMirroredOrient == 0);

    // One-time upgrade on portrait -> landscape.
    const MirrorRefreshPlan r2 = planMirroredExternalRefreshForTarget(portrait0, 2u, 1u, r1.nextMirroredOrient, 90);
    CHECK(r2.shouldRefresh && r2.nextMirroredOrient == 1 && r2.builtinDisplayId == 1u &&
          r2.slaveCount == 1u && r2.slaveDisplayIds[0] == 3u);

    // Landscape 90 -> 270: no refresh.
    const MirrorRefreshPlan r3 = planMirroredExternalRefreshIfNeeded(landscape270, 2u, 1u, r2.nextMirroredOrient);
    CHECK(!r3.shouldRefresh && r3.nextMirroredOrient == 1);

    // Landscape -> Portrait keeps landscape stream without refresh.
    const MirrorRefreshPlan r4 = planMirroredExternalRefreshIfNeeded(portrait0, 2u, 1u, r3.nextMirroredOrient);
    CHECK(!r4.shouldRefresh && r4.nextMirroredOrient == 1);

    // Portrait -> Landscape after upgrade: no refresh.
    const MirrorRefreshPlan r4b = planMirroredExternalRefreshForTarget(portrait0, 2u, 1u, r4.nextMirroredOrient, 270);
    CHECK(!r4b.shouldRefresh && r4b.nextMirroredOrient == 1);

    // Extended mode resets stream state to -1.
    const MirrorRefreshPlan r5 = planMirroredExternalRefreshIfNeeded(extMode, 2u, 1u, r4b.nextMirroredOrient);
    CHECK(!r5.shouldRefresh && r5.nextMirroredOrient == -1);

    // Re-entering mirror in landscape seeds 1 directly with no refresh.
    const MirrorRefreshPlan r6 = planMirroredExternalRefreshIfNeeded(landscape90, 2u, 1u, r5.nextMirroredOrient);
    CHECK(!r6.shouldRefresh && r6.nextMirroredOrient == 1);
}

}  // namespace

int main()
{
    testRotationNormalizationAndHiDpiGuard();
    testBuiltinMirrorMaster();
    testMirroredExternalStreamUpgrade();
    if (failures) {
        std::printf("display_orient_plan_host: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("display_orient_plan_host: ok\n");
    return 0;
}
