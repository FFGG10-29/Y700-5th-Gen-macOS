// SPDX-License-Identifier: BSD-2-Clause-Patent
// Selector 2 layout and result codes follow legion-y700-macos@a4b00eb,
// drivers/soc/power/SmcChargeLimit.h:18-47 (macOS 27.3 libSMC and powerd).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace baldursmc {

constexpr uint32_t fourCC(char a, char b, char c, char d) {
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}

constexpr uint32_t kSmcKeyDataBytes = 0x50;
constexpr uint32_t kSmcKeyDataV2Bytes = 0xa8;
constexpr uint8_t kSmcCmdReadBytes = 5;
constexpr uint8_t kSmcCmdWriteBytes = 6;
constexpr uint8_t kSmcCmdGetKeyFromIndex = 8;
constexpr uint8_t kSmcCmdReadKeyInfo = 9;
constexpr uint8_t kSmcResultOk = 0;
constexpr uint8_t kSmcResultNotFound = 0x84;
constexpr uint8_t kSmcResultKeyIndexOutOfBounds = 0xb8;

struct SmcKeyData {
    uint32_t key;              // 0x00: FourCC as a host-order number
    uint8_t vers[6];           // 0x04
    uint8_t reserved0[2];      // 0x0a
    uint8_t pLimit[16];         // 0x0c
    uint32_t dataSize;         // 0x1c
    uint32_t dataType;         // 0x20
    uint8_t dataAttributes;    // 0x24
    uint8_t reserved1[3];      // 0x25
    uint8_t result;            // 0x28
    uint8_t status;            // 0x29
    uint8_t data8;             // 0x2a: command
    uint8_t reserved2;         // 0x2b
    uint32_t data32;           // 0x2c: enumeration index for command 8
    uint8_t bytes[32];         // 0x30
};
static_assert(sizeof(SmcKeyData) == kSmcKeyDataBytes, "AppleSMC SMCKeyData size");
static_assert(offsetof(SmcKeyData, key) == 0x00 && offsetof(SmcKeyData, dataSize) == 0x1c &&
              offsetof(SmcKeyData, dataType) == 0x20 && offsetof(SmcKeyData, result) == 0x28 &&
              offsetof(SmcKeyData, data8) == 0x2a && offsetof(SmcKeyData, data32) == 0x2c &&
              offsetof(SmcKeyData, bytes) == 0x30,
              "AppleSMC SMCKeyData layout");

constexpr uint32_t kTypeFlt = fourCC('f', 'l', 't', ' ');  // little-endian binary32
constexpr uint32_t kTypeUi32 = fourCC('u', 'i', '3', '2'); // big-endian counter (#KEY)

struct SmcSensor {
    const char *property;
    uint32_t perDegree;
    bool battery = false;
};

constexpr SmcSensor kCpuPerf{"cpu0-temp-deci-c", 10};
constexpr SmcSensor kCpuPrime{"cpu1-temp-deci-c", 10};
constexpr SmcSensor kCpuMax{"hottest-cpu-deci-c", 10};
constexpr SmcSensor kGpu{"gpu-temp-deci-c", 10};
constexpr SmcSensor kSkin{"skin-mC", 1000};
// Same gauge field as BaldurPowerHid.h, withdrawn by BaldurPower::reset.
constexpr SmcSensor kBattery{"PackTemperatureCentiC", 100, true};

struct SmcKeyDef {
    uint32_t key;
    uint32_t type;
    const SmcSensor *sensor;  // null for #KEY
};

// SMCReader averages all Tp keys. Keep both domains equally represented,
// including in the A18 Pro pair (Tp05/Tp0D). Stats uses TC0D/TG0D as diodes.
constexpr SmcKeyDef kSmcKeys[] = {
    {fourCC('#', 'K', 'E', 'Y'), kTypeUi32, nullptr},
    {fourCC('T', 'C', '0', 'D'), kTypeFlt, &kCpuMax},
    {fourCC('T', 'p', '0', '1'), kTypeFlt, &kCpuPerf},
    {fourCC('T', 'p', '0', '5'), kTypeFlt, &kCpuPrime},
    {fourCC('T', 'p', '0', 'D'), kTypeFlt, &kCpuPerf},
    {fourCC('T', 'p', '0', 'd'), kTypeFlt, &kCpuPrime},
    {fourCC('T', 'g', '0', '5'), kTypeFlt, &kGpu},
    {fourCC('T', 'g', '0', 'D'), kTypeFlt, &kGpu},
    {fourCC('T', 'g', '0', 'd'), kTypeFlt, &kGpu},
    {fourCC('T', 'G', '0', 'D'), kTypeFlt, &kGpu},
    {fourCC('T', 's', '0', '1'), kTypeFlt, &kSkin},
    {fourCC('T', 'B', '1', 'T'), kTypeFlt, &kBattery},
};
constexpr size_t kSmcKeyCount = sizeof(kSmcKeys) / sizeof(kSmcKeys[0]);
static_assert([] {
    for (const auto &key : kSmcKeys)
        if (key.sensor && !key.sensor->perDegree) return false;
    return true;
}(), "Temperature scales must be positive");

// The gauge can still have a numeric value when the power session is invalid.
template <class Registry>
bool readSensor(const Registry &registry, const SmcSensor &sensor, int32_t &raw) {
    if (sensor.battery && !registry.telemetryValid()) return false;
    if (!registry.number(sensor.property, raw)) return false;
    return !sensor.battery || registry.telemetryValid();
}

inline const SmcKeyDef *findSmcKey(uint32_t key) {
    for (size_t i = 0; i < kSmcKeyCount; ++i) {
        if (kSmcKeys[i].key == key) return &kSmcKeys[i];
    }
    return nullptr;
}

// IEEE 754 binary32, nearest even. The nonzero scale comes from the key table.
// Normalize either side so even the full signed gauge range fits in 64 bits.
inline uint32_t encodeRationalFlt(int32_t numerator, uint32_t perDegree) {
    if (!numerator) return 0;
    const uint32_t sign = numerator < 0 ? 0x80000000u : 0u;
    uint64_t n = numerator < 0 ? uint64_t(-int64_t(numerator)) : uint64_t(numerator);
    uint64_t d = perDegree;
    int exponent = 127;
    while (n < d) { n <<= 1; --exponent; }
    while (n >= 2 * d) { d <<= 1; ++exponent; }
    n <<= 23;
    uint32_t q = uint32_t(n / d);
    const uint64_t twiceRemainder = (n % d) * 2;
    if (twiceRemainder > d || (twiceRemainder == d && (q & 1u))) ++q;
    // Addition carries a rounded significand of 2.0 into the next exponent.
    return sign | ((uint32_t(exponent - 1) << 23) + q);
}

inline void putFltBytes(uint32_t bits, uint8_t out[4]) {
    out[0] = uint8_t(bits & 0xffu);
    out[1] = uint8_t((bits >> 8) & 0xffu);
    out[2] = uint8_t((bits >> 16) & 0xffu);
    out[3] = uint8_t((bits >> 24) & 0xffu);
}

template <class Read>
bool smcTempCall(const SmcKeyData &in, SmcKeyData &out, const Read &read) {
    out = {};
    out.data8 = in.data8;

    if (in.data8 == kSmcCmdGetKeyFromIndex) {
        if (in.data32 < kSmcKeyCount) {
            out.key = kSmcKeys[in.data32].key;
            out.result = kSmcResultOk;
        } else {
            out.result = kSmcResultKeyIndexOutOfBounds;
        }
        return true;
    }

    if (in.data8 != kSmcCmdReadKeyInfo && in.data8 != kSmcCmdReadBytes) return false;
    out.key = in.key;
    const SmcKeyDef *def = findSmcKey(in.key);
    if (def == nullptr) {
        out.result = kSmcResultNotFound;
        return true;
    }

    out.dataSize = sizeof(uint32_t);
    if (in.data8 == kSmcCmdReadKeyInfo) {
        out.dataType = def->type;
    } else if (!def->sensor) {
        const uint32_t count = uint32_t(kSmcKeyCount);
        for (unsigned i = 0; i < 4; ++i) out.bytes[i] = uint8_t(count >> (24 - 8 * i));
    } else {
        int32_t raw;
        if (!read(*def->sensor, raw)) {
            out.dataSize = 0;
            out.result = kSmcResultNotFound;
            return true;
        }
        putFltBytes(encodeRationalFlt(raw, def->sensor->perDegree), out.bytes);
    }
    out.result = kSmcResultOk;
    return true;
}

enum class SmcEndpointStatus : uint8_t { Ok, BadArgument, Unsupported };

struct SmcEndpointArgs {
    uint32_t selector = 0;
    const void *input = nullptr;
    uint32_t inputSize = 0;
    void *output = nullptr;
    uint32_t outputSize = 0;
    uint32_t scalarInputCount = 0;
    uint32_t scalarOutputCount = 0;
    bool hasInputDescriptor = false;
    bool hasOutputDescriptor = false;
    bool active = false;
};

struct SmcEndpointResult {
    SmcEndpointStatus status = SmcEndpointStatus::Ok;
    uint32_t outputSize = 0;
};

// Selector 0/1 are open/close no-ops; selector 2 carries a matching 0x50- or
// 0xa8-byte SmcKeyData. No scalar arguments, descriptors or mismatched sizes.
template <class Read>
SmcEndpointResult smcTempEndpointCall(const SmcEndpointArgs &args, const Read &read) {
    SmcEndpointResult result;
    if (!args.active || args.scalarInputCount || args.scalarOutputCount ||
        args.hasInputDescriptor || args.hasOutputDescriptor) {
        result.status = SmcEndpointStatus::BadArgument;
        return result;
    }
    if (args.selector == 0 || args.selector == 1) {
        if (args.inputSize || args.outputSize) result.status = SmcEndpointStatus::BadArgument;
        return result;
    }
    if (args.selector != 2) {
        result.status = SmcEndpointStatus::Unsupported;
        return result;
    }
    const bool validSize = args.input != nullptr && args.output != nullptr &&
                           args.inputSize == args.outputSize &&
                           (args.inputSize == kSmcKeyDataBytes ||
                            args.inputSize == kSmcKeyDataV2Bytes);
    if (!validSize) {
        result.status = SmcEndpointStatus::BadArgument;
        return result;
    }

    SmcKeyData in, out;
    memcpy(&in, args.input, sizeof(in));
    if (!smcTempCall(in, out, read)) {
        result.status = SmcEndpointStatus::Unsupported;
        return result;
    }
    memset(args.output, 0, args.outputSize);
    memcpy(args.output, &out, sizeof(out));
    result.outputSize = args.outputSize;
    return result;
}

}  // namespace baldursmc
