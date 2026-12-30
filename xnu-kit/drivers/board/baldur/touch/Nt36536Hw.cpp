// SPDX-License-Identifier: BSD-2-Clause-Patent
// NT36536 firmware image loading, cascade SRAM download, health check, and SPI touch/pen frame decoding.
#include "Nt36536Internal.h"

using namespace baldur;
using namespace baldurtouch;
using namespace baldurtouch_int;

namespace baldurtouch_int {

IOBufferMemoryDescriptor *loadImage() {
    auto ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    if (vnode_lookup(firmwarePath, 0, &file, ctx)) return nullptr;
    auto *buf = IOBufferMemoryDescriptor::withCapacity(imageSize, kIODirectionNone);
    bool ok = false;
    if (buf && vnode_isreg(file)) {
        int residual = imageSize;
        auto *data = static_cast<char *>(buf->getBytesNoCopy());
        int err = vn_rdwr(UIO_READ, file, data, imageSize, 0, UIO_SYSSPACE, 0,
                          vfs_context_ucred(ctx), &residual, kernproc);
        if (!err && !residual) {
            SHA256_CTX sha;
            uint8_t hash[32];
            SHA256_Init(&sha);
            SHA256_Update(&sha, data, imageSize);
            SHA256_Final(hash, &sha);
            ok = memcmp(hash, digest, sizeof(hash)) == 0;
        }
    }
    vnode_put(file);
    if (!ok) OSSafeReleaseNULL(buf);
    return buf;
}

}  // namespace baldurtouch_int

bool BaldurTouchHID::download(const uint8_t *image) {
    // The active GOP panel owns the rails and the shared reset GPIO (nt36536.c msleep(500)).
    IOSleep(500);
    const uint64_t dlStartMs = nowMs();
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || shouldSleep()) return false;
    word(0x1fb43e, 0x69); IOSleep(5);
    const uint8_t zeros[6]{}, expected[] = {0x15, 0x0e, 0x00, 0x23, 0x65, 0x03};
    uint8_t id[6];
    write(0x1fb104, zeros, sizeof(zeros));
    // Linux leaves the trim page selected between the dummy write and read.
    sampleBus(8);
    begin();
    uint8_t addressRx = byte<true>(0x04);
    uint8_t dummyRx = byte(0);
    for (auto &v : id) v = byte(0);
    end();
    IOLog("BaldurTouch: trim %02x %02x %02x %02x %02x %02x\n", id[0], id[1], id[2], id[3], id[4], id[5]);
    // Byte two is unmasked in the silicon trim table.
    if (id[0] != expected[0] || id[1] != expected[1] || memcmp(id + 3, expected + 3, 3)) {
        IOLog("BaldurTouch: trim prefix RX %02x %02x; GPIO48..51 high mask=%x low mask=%x output mismatch=%x\n",
              addressRx, dummyRx, seenHigh, seenLow, mismatched);
        return false;
    }
    uint8_t cascadeMode;
    read(0x1fb12c, &cascadeMode, 1);
    if (cascadeMode & 1) return readFailed("cascade", &cascadeMode, 1);
    word(0x1fb43e, 0x69); IOSleep(5);
    struct Part { uint32_t addr, offset, size, crc; };
    auto le32 = [](const uint8_t *p) -> uint32_t {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    // Parse ILM, DLM, and cascade header sections directly from the Novatek bin header
    // (mirrors Linux drivers/input/touchscreen/nt36536/nt36xxx_fw_update.c nvt_bin_header_parser).
    const uint32_t hdrEnd = le32(image);
    uint32_t sec1Off = 0xf0u;
    for (uint32_t pos = 0x30u; pos + 0x10u <= hdrEnd && pos + 0x10u <= imageSize; pos += 0x10u) {
        if (le32(image + pos + 4) != 0u && le32(image + pos + 8) == 0u) {
            sec1Off = pos;
            break;
        }
    }
    const uint32_t sec2Off = (sec1Off + 0x10u) * 2u - 0x10u;
    const Part parts[] = {
        {le32(image + 0x04u), le32(image + 0x00u), le32(image + 0x08u) + 1u, le32(image + 0x18u)},
        {le32(image + 0x10u), le32(image + 0x0cu), le32(image + 0x14u) + 1u, le32(image + 0x1cu)},
        {le32(image + sec1Off), le32(image + sec1Off + 8u), le32(image + sec1Off + 4u) + 1u, 0u},
        {le32(image + sec2Off), le32(image + sec2Off + 8u), le32(image + sec2Off + 4u) + 1u, 0u},
    };
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t reg = 0x1fcc30 + 16 * i;
        word(reg, parts[i].addr, 3); word(reg + 4, parts[i].size - 1, 3); word(reg + 8, parts[i].crc, 4);
    }
    word(0x1fc825, 0x56);
    for (const auto &part : parts) {
        if (!part.size || part.offset + part.size > imageSize) return readFailed("part bounds", nullptr, 0);
        for (unsigned n = 0; n < part.size; n += 1024)
            write(part.addr + n, image + part.offset + n, MIN(1024u, part.size - n));
    }
    uint8_t state = 0xff;
    for (unsigned n = 0; n < 200 && state; ++n) { read(0x1fc825, &state, 1); if (state) IOSleep(1); }
    if (state) return readFailed("SRAM copy", &state, 1);
    word(0x130960, 0); word(0x130950, 0xae); word(0x1fb50d, 1);
    // TB-323FU needs RESET_STATE_REK (0xa1..0xaf) after download so the IC starts reporting
    // (tb323fu-linux 0027-input-nt36536-fixes-for-tb323fu.patch).
    for (unsigned n = 0; n < 50; ++n) {
        IOSleep(10); read(0x130960, &state, 1);
        if (state >= 0xa1 && state <= 0xaf) break;
    }
    if (state < 0xa0 || state > 0xaf) return readFailed("boot state", &state, 1);
    uint8_t info[38];
    read(0x130978, info, sizeof(info));
    if (unsigned(info[0]) + info[1] != 255) return readFailed("firmware info", info, sizeof(info));
    bootFwVer = info[0];
    wakeState.expectedFwVer = info[0];
    wide = info[12] == 0xf1;
    IOLog("BaldurTouch: firmware %02x, %u-bit coordinates (%llu ms)\n",
          info[0], wide ? 16 : 12, (unsigned long long)(nowMs() - dlStartMs));
    IOSleep(35);
    word(0x130950, 0x017b, 2);
    for (unsigned n = 0; n < 10; ++n) { IOSleep(10); read(0x130950, &state, 1); if (!state) { penKnown = false; applyPenScan(); return true; } }
    return readFailed("pen mailbox", &state, 1);
}

bool BaldurTouchHID::report() {
    uint8_t frame[120];
    // Touch contacts + checksum occupy bytes 0..64; read the 120-byte tail only while pen scan is active.
    const bool penActive = __atomic_load_n(&penApplied, __ATOMIC_RELAXED) != 0;
    const unsigned frameBytes = penActive ? sizeof(frame) : 65u;
    const uint64_t t0 = mach_absolute_time();
    read(0x130900, frame, frameBytes);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    const uint32_t readUs = uint32_t(ns / 1000);
    ++spiReadCount;
    spiReadTotalUs += readUs;
    if (readUs > spiReadMaxUs) spiReadMaxUs = readUs;
    if (spiReadCount == 1 || (spiReadCount & 63u) == 0) {
        setProperty("TouchSpiReadMeanUs", uint64_t(spiReadTotalUs / spiReadCount), 32);
        setProperty("TouchSpiReadMaxUs", uint64_t(spiReadMaxUs), 32);
    }
    // Linux nt36536.c nvt_fw_recovery: six 0x77 bytes request firmware recovery.
    if (baldurtouch::isRecoveryFrame(frame, frameBytes)) {
        recoveryPending = true;
        releasePen();
        cancelAllTouches();
        return false;
    }
    // Validate the 65-byte touch half before parsing fingers or pen (yzddmr6/linux-sm8750@e87020348141
    // drivers/input/touchscreen/nt36536/nt36536.c:892-898, 1006).
    uint8_t sum = 0;
    for (unsigned i = 0; i < 65; ++i) sum += frame[i];
    if (sum) {
        ++badChecksums;
        return true;
    }
    if (penActive) {
        const uint8_t penId = frame[65];
        baldurtouch::stylus::PenSample sample;
        const auto kind = penCodec.decodeFrame(frame, sizeof(frame), sample);
        if (kind == baldurtouch::stylus::PenDecode::Sample) {
            if (!penReport[1]) penAngle = __atomic_load_n(&rotation.requested, __ATOMIC_RELAXED);
            __atomic_add_fetch(&penFrames, 1u, __ATOMIC_RELAXED);
            sample = baldurtouch::stylus::mapSensorPen(sample, penAngle);
            baldurtouch::stylus::packPenReport(sample, 0, penReport, sizeof(penReport));
            sendPen();
        } else if (kind == baldurtouch::stylus::PenDecode::Release) {
            if (releasePen()) __atomic_add_fetch(&penReleases, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0xf0) {
            __atomic_add_fetch(&penIdFrames, 1u, __ATOMIC_RELAXED);
        } else if (penId == 0x01) {
            __atomic_add_fetch(&penBadChecksums, 1u, __ATOMIC_RELAXED);
        }
    }
    InjectPoint pts[10];
    unsigned count = 0, mask = 0;
    for (unsigned slot = 0; slot < 10; ++slot) {
        const auto *p = frame + 6 * slot;
        unsigned id = p[0] >> 3, status = p[0] & 7;
        if (!id || id > 10 || (status != 1 && status != 2) || (mask & (1u << (id - 1)))) continue;
        int x = wide ? ((p[1] << 8) | p[2]) / 10 : (p[1] << 4) | (p[3] >> 4);
        int y = wide ? ((p[3] << 8) | p[4]) / 10 : (p[2] << 4) | (p[3] & 15);
        if (x >= width || y >= height) continue;
        mask |= 1u << (id - 1);
        pts[count++] = InjectPoint{uint8_t(id), false, x, y};
    }
    static uint32_t loggedTouches = 0;
    if (count && loggedTouches < 8) {
        ++loggedTouches;
        IOLog("BaldurTouch: touch #%u count=%u id=%u (%d,%d) edges=%llu badcsum=%u\n",
              loggedTouches, count, pts[0].id, pts[0].px, pts[0].py,
              (unsigned long long)edges, badChecksums);
    }
    processContacts(pts, count);
    return true;
}

bool BaldurTouchHID::checkFirmwareAlive() {
    uint8_t resetState = 0;
    read(0x130960, &resetState, 1);
    uint8_t fwPair[2]{};
    read(0x130978, fwPair, sizeof(fwPair));
    return baldurtouch::bootSignatureOk(resetState, fwPair[0], fwPair[1], nullptr, bootFwVer);
}

bool BaldurTouchHID::reloadCascadeFirmware() {
    IOBufferMemoryDescriptor *owned = nullptr;
    IOBufferMemoryDescriptor *img = firmware;
    if (!img) img = owned = loadImage();
    const bool ok = img && download(static_cast<const uint8_t *>(img->getBytesNoCopy()));
    OSSafeReleaseNULL(owned);
    if (ok && irqPin.ok) irqPin.clear();
    recoveryPending = !ok;
    setProperty("TouchRecoveryFailed", !ok);
    IOLog("BaldurTouch: cascade firmware reload %s\n", ok ? "succeeded" : "failed");
    return ok;
}
