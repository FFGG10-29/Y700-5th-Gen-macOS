// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the AppleSMC temperature bridge wire contract: key table,
// SMCKeyData commands 8/9/5, flt/#KEY encoding, invalid-sensor handling and
// selector/size validation.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <string>

#include "../../power/PackTemperature.h"
#include "../SmcTempProtocol.h"
#include "../ThermalReadings.h"

using namespace baldursmc;
using namespace sm8750thermal;

struct Registry {
    std::map<std::string, int32_t> values;
    mutable bool valid = false;
    bool invalidateOnRead = false, failSet = false;
    mutable unsigned lookups = 0;

    bool setProperty(const char *key, uint64_t value, unsigned bits) {
        assert(bits == (std::strcmp(key, "PackTemperatureCentiC") == 0 ? 64u : 32u));
        if (failSet) return false;
        values[key] = int32_t(value);
        return true;
    }

    void removeProperty(const char *key) { values.erase(key); }
    bool telemetryValid() const { return valid; }
    bool number(const char *key, int32_t &raw) const {
        if (invalidateOnRead) valid = false;
        const auto it = values.find(key);
        if (it == values.end()) return false;
        raw = it->second;
        return true;
    }

    bool operator()(const SmcSensor &sensor, int32_t &raw) const {
        ++lookups;
        return readSensor(*this, sensor, raw);
    }
};

static float leFloat(const uint8_t bytes[4]) {
    uint32_t bits = uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
                    (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static SmcKeyData keyCommand(uint32_t key, uint8_t command) {
    SmcKeyData in{};
    in.key = key;
    in.data8 = command;
    return in;
}

static uint8_t readResult(uint32_t key, const Registry &snap, SmcKeyData &out) {
    SmcKeyData in = keyCommand(key, kSmcCmdReadBytes);
    assert(smcTempCall(in, out, snap));
    return out.result;
}

static float readFloat(uint32_t key, const Registry &snap) {
    SmcKeyData out{};
    assert(readResult(key, snap, out) == kSmcResultOk);
    assert(out.dataSize == 4);
    return leFloat(out.bytes);
}

static void testKeyTable() {
    assert(kSmcKeyCount == 12);
    assert(kSmcKeys[0].key == fourCC('#', 'K', 'E', 'Y'));
    for (size_t i = 0; i < kSmcKeyCount; ++i) {
        if (i) assert(kSmcKeys[i].sensor && kSmcKeys[i].sensor->perDegree > 0);
        assert(kSmcKeys[i].type == kTypeFlt || kSmcKeys[i].type == kTypeUi32);
        for (size_t j = i + 1; j < kSmcKeyCount; ++j)
            assert(kSmcKeys[i].key != kSmcKeys[j].key);
    }
    assert(findSmcKey(fourCC('T', 'p', '0', '1')) != nullptr);
    assert(findSmcKey(fourCC('T', 'e', '0', '1')) == nullptr);  // no fake E-core key
}

static void testEnumerationAndInfo() {
    Registry snap;
    for (uint32_t i = 0; i < kSmcKeyCount; ++i) {
        SmcKeyData in = keyCommand(0, kSmcCmdGetKeyFromIndex);
        in.data32 = i;
        SmcKeyData out{};
        assert(smcTempCall(in, out, snap));
        assert(out.result == kSmcResultOk);
        assert(out.key == kSmcKeys[i].key);
    }
    SmcKeyData in = keyCommand(0, kSmcCmdGetKeyFromIndex);
    in.data32 = uint32_t(kSmcKeyCount);
    SmcKeyData out{};
    assert(smcTempCall(in, out, snap));
    assert(out.result == kSmcResultKeyIndexOutOfBounds);

    for (const SmcKeyDef &def : kSmcKeys) {
        SmcKeyData infoOut{};
        assert(smcTempCall(keyCommand(def.key, kSmcCmdReadKeyInfo), infoOut, snap));
        assert(infoOut.result == kSmcResultOk);
        assert(infoOut.dataSize == 4);
        assert(infoOut.dataType == def.type);
    }

    SmcKeyData missing{};
    assert(smcTempCall(keyCommand(fourCC('X', 'X', '0', '0'), kSmcCmdReadKeyInfo), missing, snap));
    assert(missing.result == kSmcResultNotFound);
}

static void testValidSnapshotValues() {
    Registry snap;
    publishTsens(snap, {532, 653, 424});
    publishSkin(snap, true, 38138);
    snap.valid = true;
    snap.values["PackTemperatureCentiC"] = 2650;

    assert(std::fabs(readFloat(fourCC('T', 'p', '0', '1'), snap) - 53.2f) < 0.01f);
    assert(std::fabs(readFloat(fourCC('T', 'p', '0', '5'), snap) - 65.3f) < 0.01f);
    assert(std::fabs(readFloat(fourCC('T', 'p', '0', 'D'), snap) - 53.2f) < 0.01f);
    // Mac Performance Monitor takes the mean of the enumerated Tp readings.
    for (bool primeHotter : {true, false}) {
        Registry sample = snap;
        publishTsens(sample, {primeHotter ? 532 : 653, primeHotter ? 653 : 532, 424});
        float total = 0;
        unsigned count = 0;
        for (const auto &def : kSmcKeys) {
            if ((def.key >> 16) != (fourCC('T', 'p', 0, 0) >> 16)) continue;
            total += readFloat(def.key, sample);
            ++count;
        }
        assert(count && std::fabs(total / count - 59.25f) < 0.01f);
        assert(std::fabs(readFloat(fourCC('T', 'C', '0', 'D'), sample) - 65.3f) < 0.01f);
    }
    for (uint32_t key : {fourCC('T', 'g', '0', '5'), fourCC('T', 'g', '0', 'D'),
                         fourCC('T', 'g', '0', 'd'), fourCC('T', 'G', '0', 'D')})
        assert(std::fabs(readFloat(key, snap) - 42.4f) < 0.01f);
    assert(std::fabs(readFloat(fourCC('T', 's', '0', '1'), snap) - 38.138f) < 0.001f);
    assert(std::fabs(readFloat(fourCC('T', 'B', '1', 'T'), snap) - 26.5f) < 0.01f);

    SmcKeyData countOut{};
    assert(readResult(fourCC('#', 'K', 'E', 'Y'), snap, countOut) == kSmcResultOk);
    assert(countOut.dataSize == 4);
    uint32_t count = uint32_t(countOut.bytes[0]) << 24 | uint32_t(countOut.bytes[1]) << 16 |
                     uint32_t(countOut.bytes[2]) << 8 | uint32_t(countOut.bytes[3]);
    assert(count == kSmcKeyCount);

    // Include both physical limits, negative samples and zero for each scale.
    for (int scale : {10, 100, 1000}) {
        for (int raw = -40 * scale; raw <= 150 * scale; ++raw) {
            uint8_t bytes[4];
            putFltBytes(encodeRationalFlt(raw, scale), bytes);
            assert(leFloat(bytes) == float(raw) / float(scale));
        }
    }
    // Integer encoder must match the host compiler's binary32 rounding.
    const int32_t rationals[][2] = {{532, 10}, {653, 10}, {424, 10}, {38138, 1000}, {2650, 100},
                                    {-1, 1000}, {-400, 10}, {0, 10}, {1500, 10}, {INT32_MIN, 100}};
    for (auto &r : rationals) {
        uint32_t bits = encodeRationalFlt(r[0], uint32_t(r[1]));
        float expected = float(r[0]) / float(r[1]);
        uint32_t expectedBits;
        std::memcpy(&expectedBits, &expected, 4);
        assert(bits == expectedBits);
    }
}

static void testInvalidAndPartialSnapshots() {
    Registry empty;
    for (uint32_t key : {fourCC('T', 'p', '0', '1'), fourCC('T', 'p', '0', '5'),
                         fourCC('T', 'C', '0', 'D'), fourCC('T', 'g', '0', 'D')}) {
        SmcKeyData out{};
        assert(readResult(key, empty, out) == kSmcResultNotFound);
    }
    // Metadata and enumeration stay available before the first valid sample.
    SmcKeyData info{};
    assert(smcTempCall(keyCommand(fourCC('T', 'p', '0', '1'), kSmcCmdReadKeyInfo), info, empty));
    assert(info.result == kSmcResultOk);

    Registry partial;
    publishSkin(partial, true, 34736);
    partial.valid = true;
    partial.values["PackTemperatureCentiC"] = 2650;
    assert(std::fabs(readFloat(fourCC('T', 's', '0', '1'), partial) - 34.736f) < 0.001f);
    assert(std::fabs(readFloat(fourCC('T', 'B', '1', 'T'), partial) - 26.5f) < 0.01f);
    SmcKeyData out{};
    assert(readResult(fourCC('T', 'p', '0', '1'), partial, out) == kSmcResultNotFound);

    Registry oneCluster;
    const int32_t missing = envelope::kTsensInvalidDeciC;
    publishTsens(oneCluster, {532, 653, 424});
    publishTsens(oneCluster, {532, missing, 424});
    assert(std::fabs(readFloat(fourCC('T', 'p', '0', '1'), oneCluster) - 53.2f) < 0.01f);
    assert(readResult(fourCC('T', 'p', '0', '5'), oneCluster, out) == kSmcResultNotFound);
    assert(readResult(fourCC('T', 'p', '0', 'd'), oneCluster, out) == kSmcResultNotFound);
    assert(std::fabs(readFloat(fourCC('T', 'p', '0', 'D'), oneCluster) - 53.2f) < 0.01f);
    assert(std::fabs(readFloat(fourCC('T', 'C', '0', 'D'), oneCluster) - 53.2f) < 0.01f);

    const auto cpu0 = fourCC('T', 'p', '0', '1');
    const auto cpu1 = fourCC('T', 'p', '0', '5');
    const auto peak = fourCC('T', 'C', '0', 'D');
    const auto gpu = fourCC('T', 'g', '0', 'D');
    assert(readFloat(gpu, oneCluster) == 42.4f);
    publishTsens(oneCluster, {missing, -12, missing});
    assert(readResult(cpu0, oneCluster, out) == kSmcResultNotFound);
    assert(readFloat(cpu1, oneCluster) == -1.2f);
    assert(readFloat(peak, oneCluster) == -1.2f);
    assert(readResult(gpu, oneCluster, out) == kSmcResultNotFound);
    publishTsens(oneCluster, {missing, missing, 1251});
    assert(readResult(peak, oneCluster, out) == kSmcResultNotFound);
    assert(readFloat(gpu, oneCluster) == 125.1f);
    // A missing unrelated channel must not gate a recovered domain.
    oneCluster.values["tsens-valid-sensors"] = 54;
    publishTsens(oneCluster, {-400, 1500, 0});
    assert(readFloat(cpu0, oneCluster) == -40.0f);
    assert(readFloat(peak, oneCluster) == 150.0f);
    assert(readFloat(gpu, oneCluster) == 0);
    oneCluster.failSet = true;
    publishTsens(oneCluster, {532, 653, 424});
    for (auto key : {cpu0, cpu1, peak, gpu})
        assert(readResult(key, oneCluster, out) == kSmcResultNotFound);
    oneCluster.failSet = false;
    publishTsens(oneCluster, {-401, 1501, 99999});
    for (auto key : {cpu0, cpu1, peak, gpu})
        assert(readResult(key, oneCluster, out) == kSmcResultNotFound);

    const auto skin = fourCC('T', 's', '0', '1');
    const auto battery = fourCC('T', 'B', '1', 'T');
    publishSkin(partial, false, 35000);
    assert(readResult(skin, partial, out) == kSmcResultNotFound);
    publishSkin(partial, true, 125001);
    assert(readResult(skin, partial, out) == kSmcResultNotFound);
    publishSkin(partial, true, -1000);
    assert(readFloat(skin, partial) == -1.0f);
    partial.failSet = true;
    publishSkin(partial, true, 1000);
    assert(readResult(skin, partial, out) == kSmcResultNotFound);

    partial.valid = false;
    assert(readResult(battery, partial, out) == kSmcResultNotFound);
    partial.valid = true;
    partial.invalidateOnRead = true;
    assert(readResult(battery, partial, out) == kSmcResultNotFound);
    partial.invalidateOnRead = false;
    partial.valid = true;
    partial.values.erase("PackTemperatureCentiC");
    assert(readResult(battery, partial, out) == kSmcResultNotFound);
    partial.values["PackTemperatureCentiC"] = 2630;
    assert(readFloat(battery, partial) == 26.3f);
}

static void testBatteryPublication() {
    using baldurpower::publishPackTemperature;
    const auto battery = fourCC('T', 'B', '1', 'T');
    Registry sample;
    sample.valid = true;
    SmcKeyData out{};
    publishPackTemperature(sample, true, 2650);
    assert(readFloat(battery, sample) == 26.5f);
    // The previous TelemetryValid is still true when the new sample fails.
    publishPackTemperature(sample, false, 3450);
    assert(readResult(battery, sample, out) == kSmcResultNotFound);
    for (int32_t bad : {-4001, 9001, INT32_MIN, INT32_MAX}) {
        publishPackTemperature(sample, true, bad);
        assert(readResult(battery, sample, out) == kSmcResultNotFound);
    }
    for (int32_t good : {-4000, -1, 0, 9000}) {
        publishPackTemperature(sample, true, good);
        assert(readFloat(battery, sample) == float(good) / 100.0f);
    }
    sample.failSet = true;
    publishPackTemperature(sample, true, 3310);
    assert(readResult(battery, sample, out) == kSmcResultNotFound);
}

static void testEndpointValidation() {
    Registry snap;
    publishTsens(snap, {532, 653, 424});

    alignas(8) uint8_t inBuf[kSmcKeyDataBytes] = {};
    alignas(8) uint8_t outBuf[kSmcKeyDataBytes] = {};
    SmcKeyData in = keyCommand(fourCC('T', 'g', '0', 'D'), kSmcCmdReadBytes);
    std::memcpy(inBuf, &in, sizeof(in));

    SmcEndpointArgs args;
    args.selector = 2;
    args.input = inBuf; args.inputSize = sizeof(inBuf);
    args.output = outBuf; args.outputSize = sizeof(outBuf);
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    assert(snap.lookups == 0);
    args.active = true;
    SmcEndpointResult result = smcTempEndpointCall(args, snap);
    assert(result.status == SmcEndpointStatus::Ok);
    assert(result.outputSize == kSmcKeyDataBytes);
    SmcKeyData out;
    std::memcpy(&out, outBuf, sizeof(out));
    assert(out.result == kSmcResultOk);
    assert(std::fabs(leFloat(out.bytes) - 42.4f) < 0.01f);

    // macOS powerd/libSMC also send the 0xa8-byte V2 structure.
    alignas(8) uint8_t inBig[kSmcKeyDataV2Bytes] = {};
    alignas(8) uint8_t outBig[kSmcKeyDataV2Bytes] = {};
    std::memset(outBig, 0xa5, sizeof(outBig));
    std::memcpy(inBig, &in, sizeof(in));
    args.input = inBig; args.inputSize = sizeof(inBig);
    args.output = outBig; args.outputSize = sizeof(outBig);
    result = smcTempEndpointCall(args, snap);
    assert(result.status == SmcEndpointStatus::Ok);
    assert(result.outputSize == kSmcKeyDataV2Bytes);
    assert(std::memcmp(outBuf, outBig, sizeof(outBuf)) == 0);
    for (size_t i = sizeof(outBuf); i < sizeof(outBig); ++i) assert(outBig[i] == 0);
    assert(snap.lookups == 2);
    args.outputSize = sizeof(outBuf);
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);

    args.input = inBuf; args.inputSize = 79;
    args.output = outBuf; args.outputSize = 79;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);

    args.input = inBuf; args.inputSize = 80;
    args.output = outBuf; args.outputSize = 80;
    args.scalarInputCount = 1;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    args.scalarInputCount = 0;
    args.hasOutputDescriptor = true;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    args.hasOutputDescriptor = false;
    args.hasInputDescriptor = true;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    args.hasInputDescriptor = false;
    args.scalarOutputCount = 1;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    args.scalarOutputCount = 0;

    args.selector = 3;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::Unsupported);
    args.selector = 0; args.input = nullptr; args.output = nullptr;
    args.inputSize = 0; args.outputSize = 0;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::Ok);
    args.selector = 1;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::Ok);
    args.inputSize = 80;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);

    args.selector = 2; args.input = inBuf; args.inputSize = 80;
    args.output = outBuf; args.outputSize = 80;
    for (uint32_t key : {in.key, fourCC('C', 'H', 'L', 'S')}) {
        for (uint8_t cmd : {kSmcCmdWriteBytes, uint8_t(0xff)}) {
            auto invalid = keyCommand(key, cmd);
            std::memcpy(inBuf, &invalid, sizeof(invalid));
            assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::Unsupported);
        }
    }
    for (auto query : {keyCommand(0, kSmcCmdGetKeyFromIndex), keyCommand(in.key, kSmcCmdReadKeyInfo),
                       keyCommand(fourCC('#', 'K', 'E', 'Y'), kSmcCmdReadBytes),
                       keyCommand(fourCC('C', 'H', 'L', 'S'), kSmcCmdReadBytes)}) {
        std::memcpy(inBuf, &query, sizeof(query));
        assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::Ok);
    }
    assert(snap.lookups == 2);
    std::memcpy(&out, outBuf, sizeof(out));
    assert(out.result == kSmcResultNotFound && out.dataSize == 0);
    args.input = nullptr;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
    args.input = inBuf;
    args.output = nullptr;
    assert(smcTempEndpointCall(args, snap).status == SmcEndpointStatus::BadArgument);
}

int main() {
    testKeyTable();
    testEnumerationAndInfo();
    testValidSnapshotValues();
    testInvalidAndPartialSnapshots();
    testBatteryPublication();
    testEndpointValidation();
    std::puts("PASS: smc-temp bridge protocol (keys, 8/9/5, flt encoding, validity, endpoint)");
    return 0;
}
