// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace baldurpower {

// Commit the gauge value only after the whole sample passed publish(). The
// temperature field is in hundredths of a degree (BatteryBattmgr.c:132-140).
template <class Registry>
void publishPackTemperature(Registry &registry, bool valid, int32_t centiC) {
    constexpr const char *key = "PackTemperatureCentiC";
    if (!valid || centiC < -4000 || centiC > 9000 ||
        !registry.setProperty(key, uint64_t(int64_t(centiC)), 64))
        registry.removeProperty(key);
}

}  // namespace baldurpower
