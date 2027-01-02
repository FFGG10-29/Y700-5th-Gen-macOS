// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "ThermalEnvelope.h"
#include "PmicAdc.h"

namespace sm8750thermal {

// The governor keeps the last known maximum. Consumers must see only this poll.
template <class Registry>
void publishTsens(Registry &registry, const int32_t (&current)[3]) {
    const auto publish = [&](const char *key, int32_t value) {
        if (!envelope::validTsensDeciC(value) || !registry.setProperty(key, uint64_t(uint32_t(value)), 32))
            registry.removeProperty(key);
    };
    publish("cpu0-temp-deci-c", current[0]);
    publish("cpu1-temp-deci-c", current[1]);
    publish("gpu-temp-deci-c", current[2]);
    // resolveTsensReads leaves an unavailable domain below any valid reading.
    publish("hottest-cpu-deci-c", current[0] > current[1] ? current[0] : current[1]);
}

template <class Registry>
void publishSkin(Registry &registry, bool valid, int32_t milliC) {
    if (!valid || milliC < adc::kMinMilliC || milliC > adc::kMaxMilliC ||
        !registry.setProperty("skin-mC", uint64_t(uint32_t(milliC)), 32))
        registry.removeProperty("skin-mC");
}

}  // namespace sm8750thermal
