// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Internal shared declarations for KeyStoreStandIn split translation units.
#pragma once

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/copyio.h>
#include <libkern/crypto/sha2.h>
#include <mach/mach_time.h>
#include <string.h>
#include <sys/codesign.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern "C" {
struct ccec_cp;
struct ccrng_state;
using ccec_const_cp_t = const struct ccec_cp *;
using ccec_full_ctx_t = void *;
using ccec_pub_ctx_t = void *;
#ifndef BALDUR_HOST_TEST
struct cckem_info;
struct cckem_full_ctx {
    const struct cckem_info *info;
};
struct cckem_pub_ctx {
    const struct cckem_info *info;
};
using cckem_full_ctx_t = struct cckem_full_ctx *;
using cckem_pub_ctx_t = struct cckem_pub_ctx *;
#endif

ccec_const_cp_t ccec_cp_256(void);
ccec_const_cp_t ccec_cp_384(void);
struct ccrng_state *ccrng(int *error);
int ccec_compact_generate_key(ccec_const_cp_t cp, struct ccrng_state *rng, ccec_full_ctx_t key);
void ccec_x963_export(int fullkey, uint8_t *out, ccec_full_ctx_t key);
int ccec_x963_import_priv(ccec_const_cp_t cp, size_t in_len, const uint8_t *in, ccec_full_ctx_t key);
int ccec_x963_import_pub(ccec_const_cp_t cp, size_t in_len, const uint8_t *in, ccec_pub_ctx_t key);
int ccec_compact_import_pub(ccec_const_cp_t cp, size_t in_len, const uint8_t *in, ccec_pub_ctx_t key);
int ccec_sign(ccec_full_ctx_t key, size_t digest_len, const uint8_t *digest,
              size_t *sig_len, uint8_t *sig, struct ccrng_state *rng);
int ccecdh_compute_shared_secret(ccec_full_ctx_t priv, ccec_pub_ctx_t pub,
                                 size_t *out_len, uint8_t *out, struct ccrng_state *rng);
#ifndef BALDUR_HOST_TEST
const struct cckem_info *cckem_kyber768(void);
const struct cckem_info *cckem_kyber1024(void);
const struct cckem_info *cckem_mlkem768(void);
const struct cckem_info *cckem_mlkem1024(void);
size_t cckem_sizeof_full_ctx(const struct cckem_info *info);
size_t cckem_sizeof_pub_ctx(const struct cckem_info *info);
void cckem_full_ctx_init(cckem_full_ctx_t ctx, const struct cckem_info *info);
void cckem_pub_ctx_init(cckem_pub_ctx_t ctx, const struct cckem_info *info);
cckem_pub_ctx_t cckem_public_ctx(cckem_full_ctx_t ctx);
int cckem_generate_key(cckem_full_ctx_t ctx, struct ccrng_state *rng);
int cckem_encapsulate(const cckem_pub_ctx_t ctx, size_t ek_nbytes, uint8_t *ek, size_t sk_nbytes,
                      uint8_t *sk, struct ccrng_state *rng);
int cckem_decapsulate(const cckem_full_ctx_t ctx, size_t ek_nbytes, const uint8_t *ek, size_t sk_nbytes,
                      uint8_t *sk);
int cckem_export_pubkey(const cckem_pub_ctx_t ctx, size_t *pubkey_nbytes, uint8_t *pubkey);
int cckem_export_privkey(const cckem_full_ctx_t ctx, size_t *privkey_nbytes, uint8_t *privkey);
int cckem_import_privkey(const struct cckem_info *info, size_t privkey_nbytes, const uint8_t *privkey,
                         cckem_full_ctx_t ctx);
int cckem_import_pubkey(const struct cckem_info *info, size_t pubkey_nbytes, const uint8_t *pubkey,
                        cckem_pub_ctx_t ctx);
size_t cckem_encapsulated_key_nbytes_info(const struct cckem_info *info);
size_t cckem_shared_key_nbytes_info(const struct cckem_info *info);
size_t cckem_pubkey_nbytes_info(const struct cckem_info *info);
size_t cckem_privkey_nbytes_info(const struct cckem_info *info);
#endif
}

namespace baldur_aks {
constexpr uint32_t kSelCreateBag = 2, kSelSaveBag = 3, kSelUnloadBag = 4, kSelSetSystem = 5, kSelLoadBag = 6;
constexpr uint32_t kSelLockState = 7, kSelWrapKey = 10, kSelUnwrapKey = 11, kSelUnlockBag = 12, kSelLockBag = 13;
constexpr uint32_t kSelGetSystem = 14, kSelDeviceState = 17, kSelBagUuid = 23, kSelExtendedDeviceState = 35;
constexpr uint32_t kSelSetConfig = 30, kSelGetConfig = 31, kSelGeneration = 40, kSelCacheFlow = 160;
constexpr uint32_t kSelInternalState = 142;
constexpr uint32_t kSelSystemCapability = 150;
constexpr uint32_t kSelRefKey = 43;
constexpr uint32_t kSelLockDevice = 8, kSelUnlockDevice = 9, kSelChangeSecret = 15, kSelLockDeviceNow = 32;
constexpr uint32_t kSelFvNewVek = 74, kSelFvVerify = 75, kSelFvNewKek = 76;
constexpr uint32_t kSelFvRewrap = 77, kSelFvGetSize = 78, kSelFvSetProtection = 84, kSelFvGetBlobState = 85;

constexpr size_t kMinChipIdBytes = 8, kTagBytes = 8, kMaxKeyBytes = 256, kUserBlobBytes = 24;
constexpr size_t kMaxConfigBytes = 1024;
constexpr size_t kMaxSecretBytes = 1024;
constexpr int64_t kMaxGracePeriod = 0x7fffffff;
constexpr uint64_t kSystemHandle = 0, kLockedState = 1, kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4, kUnlockedState = 0, kMinUserUid = 500;
constexpr int64_t kLockingState = 2;
constexpr int32_t kStagingHandle = 1, kSessionHandle = -2, kDeviceHandle = -3, kAnyCallerDeviceHandle = -6;
constexpr IOReturn kAksError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kAksAuthError = static_cast<IOReturn>(0xe00002ce);
constexpr IOReturn kAksUnsupported = static_cast<IOReturn>(0xe00002e6);
constexpr IOReturn kAksNotFound = static_cast<IOReturn>(0xe00002f0);

constexpr uint32_t kCapState = 1u << 0;
constexpr uint32_t kCapKeys = 1u << 1;
constexpr uint32_t kCapBags = 1u << 2;
constexpr uint32_t kCapDevice = 1u << 3;
constexpr uint32_t kCapConfig = 1u << 4;
constexpr uint32_t kCapFileVault = 1u << 5;
constexpr uint32_t kCapDomainSelect = 1u << 6;
constexpr uint32_t kCapInfo = 1u << 8;
constexpr uint32_t kCapBagUuid = 1u << 9;
constexpr uint32_t kCapRefKey = 1u << 7;

constexpr char kUsersDirectory[] = "/private/var/db/dslocal/nodes/Default/users";
constexpr size_t kMaxRecordBytes = 1u << 20;
constexpr size_t kMaxShadowBytes = 4096;
constexpr size_t kEntropyBytes = 128, kSaltBytes = 32;
constexpr int64_t kMinIterations = 1, kMaxIterations = 10000000;
constexpr size_t kDirectoryChunk = 8192;
constexpr char kInstallationSecretPath[] = "/private/var/db/sm8750-keystore-secret";
constexpr size_t kInstallationSecretBytes = 32;
constexpr size_t kSha256BlockBytes = 64;

constexpr uint32_t kLockStateChangedMessage = 0xe3ffd00d;
constexpr uint32_t kFirstUnlockMessage = 0xe3ffd00f;
constexpr char kGracePeriodVariable[] = "sm8750-keystore-grace-period";
constexpr int64_t kConfigFlagGracePeriodSet = 1;
constexpr size_t kMaxGracePeriodDigits = 10;

// FileVault constants
constexpr uint32_t kFvTypeAccessToken = 1, kFvTypeVerifier = 2;
constexpr uint32_t kFvOpBindAccessToken = 3, kFvOpGrantOwnership = 16, kFvOpOwnersExist = 17;
constexpr uint32_t kFvFlagUnbound = 1u << 27;
constexpr uint32_t kFvStateOwner = 1u << 12;
constexpr uint32_t kFvVerifyOptConsoleDomain = 1u << 1;
constexpr uint32_t kFvBlobVersion = 1;
constexpr size_t kFvUuidBytes = 16, kFvSaltBytes = 16, kFvSrBytes = 8, kFvKeyBytes = 32, kFvMacBytes = 16;
constexpr size_t kFvIdOff = 16, kFvKidOff = 32, kFvSaltOff = 48, kFvWrappedOff = 64;
constexpr size_t kFvInnerTagOff = 96, kFvDevTagOff = 112, kFvBlobBytes = 128;
constexpr size_t kFvParamsBytes = 24;
constexpr size_t kMaxFvDerBytes = 4096;
constexpr int64_t kFvPbkdf2Iterations = 100000;
constexpr size_t kAcmHandleBytes = 16;
constexpr uint32_t kAcmMagicDrcs = 0x53435244u;
constexpr uint8_t kAcmCmdAddCredential = 5;
constexpr uint8_t kAcmProtoVersion = 2;
constexpr uint32_t kAcmCredTypePassphrase = 1;
constexpr uint32_t kAcmCredTypeFileVault = 10;
constexpr uint32_t kAcmCredVersion = 1;
constexpr uint32_t kAcmCredDefaultTag = 0xffffffffu;
constexpr uint32_t kAcmPasscodeDataBytes = 28;
constexpr uint32_t kAcmPasscodeFlagValidated = 1u << 1;
constexpr size_t kAcmPasscodeUuidOff = 12;
constexpr uint32_t kAcmFvDataBytes = 52;
constexpr size_t kAcmFvUserUuidOff = 4, kAcmFvTokenUuidOff = 20, kAcmFvKekGroupUuidOff = 36;
constexpr uint32_t kAcmFvFlags = (1u << 4) | (1u << 3);
constexpr uint32_t kAcmScopeContext = 1;
constexpr int32_t kAcmPrivilegedKernelPid = -2;
constexpr size_t kAcmCredFrameBytes = 60;

// Ref-key constants
constexpr size_t kMaxRefKeyDerBytes = 16384;
constexpr size_t kMaxRefKeyEdBytes = 4096;
constexpr size_t kMaxRefKeyDigestBytes = 128;
constexpr size_t kMaxEcFullBytes = 145;
constexpr size_t kMaxRefKeyPubBytes = 1568;
constexpr size_t kMaxRefKeyFullBytes = 4736;
constexpr size_t kMaxEcSigBytes = 128;
constexpr size_t kCcecCtxBytes = 256;
constexpr size_t kRefKeyNonceBytes = 16;
constexpr size_t kRefKeyMacBytes = SHA256_DIGEST_LENGTH;
constexpr size_t kRefKeyUuidBytes = 16;
constexpr int64_t kRefKeyVersion = 1;
constexpr int64_t kRefKeyTypeEc256 = 4, kRefKeyTypeEc256Compact = 5;
constexpr int64_t kRefKeyTypeEc384 = 7, kRefKeyTypeEc384Compact = 8;
constexpr int64_t kRefKeyTypeKyber768 = 9, kRefKeyTypeKyber1024 = 10;
constexpr int64_t kRefKeyTypeMlKem768 = 13, kRefKeyTypeMlKem1024 = 14;
constexpr int64_t kRefKeyOptAnonAttest = 0x40;
constexpr uint32_t kRefKeyClassMask = 0x1fu;
constexpr uint32_t kRefKeyClassWku = 20u;

// --- Core crypto / encoding helpers (KeyStoreCrypto.cpp) ---
void wipe(void *buf, size_t n);
bool ctEqual(const uint8_t *a, const uint8_t *b, size_t n);
void putLe32(uint8_t out[4], uint32_t v);
void putLe64(uint8_t out[8], uint64_t v);
uint32_t getLe32(const uint8_t in[4]);
bool normHandle(uint64_t raw, int32_t &out);
bool isSystemBag(uint64_t raw);
size_t readUniqueChipId(uint8_t *out, size_t capacity);
bool deviceKey(uint8_t key[SHA256_DIGEST_LENGTH]);
bool userBagUuid(uint32_t uid, uint8_t uuid[16]);
bool userClassKey(uint32_t uid, uint32_t keyclass, uint8_t key[SHA256_DIGEST_LENGTH]);
bool encodeUserBlob(uint32_t uid, uint8_t blob[kUserBlobBytes]);
bool decodeUserBlob(const uint8_t *blob, size_t len, uint32_t &uidOut);

struct ShadowHash {
    uint8_t entropy[kEntropyBytes], salt[kSaltBytes];
    int64_t iterations;
};

struct ByteSpan {
    const uint8_t *data;
    size_t len;
};

class PropertyList {
    const uint8_t *fBytes = nullptr;
    size_t fTable = 0;
    uint64_t fCount = 0, fTop = 0;
    uint8_t fOffsetSize = 0, fRefSize = 0;

    static uint64_t bigEndian(const uint8_t *p, size_t n)
    {
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i)
            v = (v << 8) | p[i];
        return v;
    }

    static bool validWidth(uint8_t width) { return width == 1 || width == 2 || width == 4 || width == 8; }
    uint64_t refAt(size_t at) const { return bigEndian(fBytes + at, fRefSize); }

    bool object(uint64_t ref, uint8_t &type, uint64_t &count, size_t &body) const
    {
        if (ref >= fCount)
            return false;
        const uint64_t at = bigEndian(fBytes + fTable + ref * fOffsetSize, fOffsetSize);
        if (at < 8 || at >= fTable)
            return false;
        type = fBytes[at] >> 4;
        count = fBytes[at] & 0xf;
        body = static_cast<size_t>(at) + 1;
        if (type == 0x1) {
            if (count > 3 || (size_t(1) << count) > fTable - body)
                return false;
            count = size_t(1) << count;
            return true;
        }
        if (count == 0xf) {
            if (body >= fTable || (fBytes[body] >> 4) != 0x1 || (fBytes[body] & 0xf) > 3)
                return false;
            const size_t width = size_t(1) << (fBytes[body] & 0xf);
            if (width > fTable - body - 1)
                return false;
            count = bigEndian(fBytes + body + 1, width);
            body += 1 + width;
        }
        return true;
    }

    bool fits(size_t body, uint64_t count, size_t unit) const { return count <= (fTable - body) / unit; }

    bool typed(uint64_t ref, uint8_t want, size_t unit, uint64_t &count, size_t &body) const
    {
        uint8_t type = 0;
        return object(ref, type, count, body) && type == want && fits(body, count, unit);
    }

public:
    bool open(const uint8_t *bytes, size_t n)
    {
        if (n < 8 + 1 + 32 || memcmp(bytes, "bplist00", 8) != 0)
            return false;
        const uint8_t *trailer = bytes + n - 32;
        const uint64_t table = bigEndian(trailer + 24, 8);
        fOffsetSize = trailer[6];
        fRefSize = trailer[7];
        fCount = bigEndian(trailer + 8, 8);
        fTop = bigEndian(trailer + 16, 8);
        if (!validWidth(fOffsetSize) || !validWidth(fRefSize) || !fCount || fTop >= fCount || table < 9 ||
            table > n - 32 || fCount > (n - 32 - table) / fOffsetSize)
            return false;
        fBytes = bytes;
        fTable = static_cast<size_t>(table);
        return true;
    }

    uint64_t top() const { return fTop; }

    bool lookup(uint64_t dict, const char *key, uint64_t &value) const
    {
        uint64_t count = 0;
        size_t body = 0, found = 0;
        if (!typed(dict, 0xd, 2u * fRefSize, count, body))
            return false;
        const size_t keyLen = strlen(key);
        for (uint64_t i = 0; i < count; ++i) {
            uint8_t type = 0;
            uint64_t chars = 0;
            size_t at = 0;
            if (!object(refAt(body + i * fRefSize), type, chars, at) || (type != 0x5 && type != 0x6) ||
                !fits(at, chars, type == 0x5 ? 1 : 2))
                return false;
            if (type == 0x5 && chars == keyLen && memcmp(fBytes + at, key, keyLen) == 0) {
                value = refAt(body + (count + i) * fRefSize);
                ++found;
            }
        }
        return found == 1;
    }

    bool only(uint64_t array, uint64_t &element) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(array, 0xa, fRefSize, count, body) || count != 1)
            return false;
        element = refAt(body);
        return true;
    }

    bool data(uint64_t ref, const uint8_t *&bytes, size_t &len) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x4, 1, count, body))
            return false;
        bytes = fBytes + body;
        len = static_cast<size_t>(count);
        return true;
    }

    bool ascii(uint64_t ref, const uint8_t *&chars, size_t &len) const
    {
        uint64_t count = 0;
        size_t body = 0;
        if (!typed(ref, 0x5, 1, count, body))
            return false;
        chars = fBytes + body;
        len = static_cast<size_t>(count);
        return true;
    }

    bool integer(uint64_t ref, int64_t &value) const
    {
        uint64_t width = 0;
        size_t body = 0;
        if (!typed(ref, 0x1, 1, width, body))
            return false;
        value = static_cast<int64_t>(bigEndian(fBytes + body, static_cast<size_t>(width)));
        return true;
    }
};

bool recordUid(const PropertyList &record, uint32_t &uid);
bool recordShadowHash(const PropertyList &record, ShadowHash &hash);
bool rootFileSize(vnode_t vp, uint32_t denied, uint64_t &size, vfs_context_t ctx);
bool transferFile(enum uio_rw direction, vnode_t vp, uint8_t *bytes, size_t len, vfs_context_t ctx);
uint8_t *readRootFile(const char *path, size_t cap, size_t &len);
bool readShadowHash(uint32_t uid, ShadowHash &hash);
void hmacBlock(const SHA512_CTX &inner, const SHA512_CTX &outer, uint8_t block[SHA512_DIGEST_LENGTH]);
void pbkdf2Sha512(const uint8_t *password, size_t len, const uint8_t *salt, size_t saltLen, int64_t iterations,
                  uint8_t *out, size_t outLen);
bool passwordMatches(const uint8_t *password, size_t len, const ShadowHash &hash);
void hmacSha256(const uint8_t *key, size_t keyLen, const ByteSpan *chunks, size_t count,
                uint8_t out[SHA256_DIGEST_LENGTH]);
void wrapTag(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes]);
void wrapStream(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t tag[kTagBytes],
                const uint8_t *in, uint8_t *out, size_t n);
IOReturn readInput(IOExternalMethodArguments *args, uint8_t *buf, size_t cap, size_t &outLen);
IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n);

struct DerWriter {
    uint8_t *p;
    size_t cap, n = 0;
    bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void putBytes(const uint8_t *s, size_t l) { for (size_t i = 0; i < l; ++i) put(s[i]); }
    static size_t lenWidth(size_t l) { return l < 0x80 ? 1 : l < 0x100 ? 2 : 3; }
    void len(size_t l)
    {
        if (l < 0x80) {
            put(static_cast<uint8_t>(l));
        } else if (l < 0x100) {
            put(0x81);
            put(static_cast<uint8_t>(l));
        } else if (l < 0x10000) {
            put(0x82);
            put(static_cast<uint8_t>(l >> 8));
            put(static_cast<uint8_t>(l));
        } else {
            ok = false;
        }
    }
};

size_t derIntegerContent(int64_t v, uint8_t out[9]);

struct DerEntry {
    const char *key;
    int64_t value = 0;
    const uint8_t *bytes = nullptr;
    size_t len = 0;
};

template <size_t N>
size_t encodeDerDict(const DerEntry (&entries)[N], uint8_t *out, size_t capacity)
{
    size_t total = 0;
    for (const DerEntry &e : entries) {
        uint8_t c[9];
        const size_t kl = strlen(e.key);
        const size_t vl = e.bytes ? e.len : derIntegerContent(e.value, c);
        const size_t body = (1 + DerWriter::lenWidth(kl) + kl) + (1 + DerWriter::lenWidth(vl) + vl);
        total += 1 + DerWriter::lenWidth(body) + body;
    }
    DerWriter w{out, capacity};
    w.put(0x31);
    w.len(total);
    for (const DerEntry &e : entries) {
        uint8_t c[9];
        const size_t kl = strlen(e.key);
        const size_t vl = e.bytes ? e.len : derIntegerContent(e.value, c);
        const size_t body = (1 + DerWriter::lenWidth(kl) + kl) + (1 + DerWriter::lenWidth(vl) + vl);
        w.put(0x30);
        w.len(body);
        w.put(0x0c);
        w.len(kl);
        w.putBytes(reinterpret_cast<const uint8_t *>(e.key), kl);
        w.put(e.bytes ? 0x04 : 0x02);
        w.len(vl);
        w.putBytes(e.bytes ? e.bytes : c, vl);
    }
    return w.ok ? w.n : 0;
}

size_t encodeDeviceState(uint8_t *out, size_t capacity, int64_t ss, int64_t sls, int64_t bh);
bool derHeader(const uint8_t *p, size_t end, size_t &at, uint8_t &tag, size_t &len);
bool derKeyIs(const uint8_t *key, size_t len, const char *name);

struct ConfigChange {
    bool hasGracePeriod = false, hasCredential = false, hasOther = false;
    int64_t gracePeriod = 0;
    const uint8_t *passcode = nullptr;
    size_t passcodeLen = 0;
};

bool parseConfigChange(const uint8_t *p, size_t n, ConfigChange &change);

struct DerSlice {
    const uint8_t *data = nullptr;
    size_t len = 0;
};

struct FvDerBuf {
    uint8_t *data = nullptr;
    size_t len = 0;

    FvDerBuf() = default;
    FvDerBuf(const FvDerBuf &) = delete;
    FvDerBuf &operator=(const FvDerBuf &) = delete;
    ~FvDerBuf()
    {
        if (data) {
            wipe(data, len);
            IOFreeData(data, len);
        }
    }

    IOReturn copyinFrom(uint64_t addr, uint64_t ulen)
    {
        if (!ulen || ulen > kMaxFvDerBytes)
            return kIOReturnBadArgument;
        data = static_cast<uint8_t *>(IOMallocData(static_cast<size_t>(ulen)));
        if (!data)
            return kIOReturnNoMemory;
        len = static_cast<size_t>(ulen);
        if (copyin(static_cast<user_addr_t>(addr), data, len) != 0)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn alloc(size_t n)
    {
        if (!n)
            return kIOReturnBadArgument;
        if (data) {
            wipe(data, len);
            IOFreeData(data, len);
            data = nullptr;
            len = 0;
        }
        data = static_cast<uint8_t *>(IOMallocData(n));
        if (!data)
            return kIOReturnNoMemory;
        len = n;
        return kIOReturnSuccess;
    }

    IOReturn readFromArgs(IOExternalMethodArguments *args, size_t maxBytes = kMaxFvDerBytes)
    {
        const size_t n = args->structureInputDescriptor ? args->structureInputDescriptor->getLength()
                                                        : args->structureInputSize;
        if (!n || n > maxBytes)
            return kIOReturnBadArgument;
        const IOReturn arc = alloc(n);
        if (arc != kIOReturnSuccess)
            return arc;
        size_t got = 0;
        const IOReturn rc = readInput(args, data, len, got);
        if (rc != kIOReturnSuccess || got != len)
            return rc != kIOReturnSuccess ? rc : kIOReturnBadArgument;
        return kIOReturnSuccess;
    }
};

class InstallationSecret {
    IOLock *fLock = nullptr;
    bool fLoaded = false;
    uint8_t fBytes[kInstallationSecretBytes]{};

    bool loadLocked()
    {
        constexpr int kMode = FREAD | FWRITE;
        vfs_context_t ctx = vfs_context_kernel();
        vnode_t vp = NULLVP;
        if (const int error = vnode_open(kInstallationSecretPath, kMode | O_CREAT, 0600, VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) {
            IOLog("AppleKeyStore: installation secret not opened: %d\n", error);
            return false;
        }
        uint64_t size = 0;
        bool ok = rootFileSize(vp, 077, size, ctx);
        if (ok && size == 0) {
            read_random(fBytes, static_cast<unsigned int>(sizeof(fBytes)));
            ok = transferFile(UIO_WRITE, vp, fBytes, sizeof(fBytes), ctx) && !VNOP_FSYNC(vp, MNT_WAIT, ctx);
        } else if (ok) {
            ok = size == sizeof(fBytes) && transferFile(UIO_READ, vp, fBytes, sizeof(fBytes), ctx);
        }
        if (!ok)
            IOLog("AppleKeyStore: installation secret unusable, %llu bytes on disk\n", size);
        vnode_close(vp, kMode, ctx);
        return ok;
    }

public:
    bool init()
    {
        fLock = IOLockAlloc();
        return fLock != nullptr;
    }

    void destroy()
    {
        if (fLock)
            IOLockFree(fLock);
        fLock = nullptr;
        wipe(fBytes, sizeof(fBytes));
    }

    bool copy(uint8_t bytes[kInstallationSecretBytes])
    {
        IOLockLock(fLock);
        fLoaded = fLoaded || loadLocked();
        const bool ok = fLoaded;
        if (ok)
            memcpy(bytes, fBytes, sizeof(fBytes));
        IOLockUnlock(fLock);
        return ok;
    }
};

class UserBagStore {
    struct Node {
        uint32_t uid;
        bool registered;
        bool unlocked;
        Node *next;
    };
    struct Staging {
        bool active;
        bool unlocked;
        uint32_t uid;
    };
    IOLock *fLock = nullptr;
    Node *fHead = nullptr;
    Staging fStaging{false, false, 0};

    Node *findLocked(uint32_t uid) const
    {
        for (Node *n = fHead; n; n = n->next) {
            if (n->uid == uid)
                return n;
        }
        return nullptr;
    }

    Node *ensureLocked(uint32_t uid, bool defaultUnlocked)
    {
        if (Node *n = findLocked(uid))
            return n;
        Node *n = static_cast<Node *>(IOMallocZero(sizeof(Node)));
        if (!n)
            return nullptr;
        n->uid = uid;
        n->registered = false;
        n->unlocked = defaultUnlocked;
        n->next = fHead;
        fHead = n;
        return n;
    }

public:
    bool init()
    {
        fLock = IOLockAlloc();
        return fLock != nullptr;
    }

    void destroy()
    {
        if (!fLock)
            return;
        IOLockLock(fLock);
        Node *n = fHead;
        fHead = nullptr;
        fStaging = Staging{false, false, 0};
        IOLockUnlock(fLock);
        while (n) {
            Node *next = n->next;
            IOFree(n, sizeof(Node));
            n = next;
        }
        IOLockFree(fLock);
        fLock = nullptr;
    }

    IOReturn createBag(int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        uint8_t dev[SHA256_DIGEST_LENGTH];
        if (!deviceKey(dev))
            return kAksError;
        wipe(dev, sizeof(dev));
        IOLockLock(fLock);
        fStaging = Staging{true, true, 0};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn loadBag(const uint8_t *blob, size_t len, int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        uint32_t uid = 0;
        if (!decodeUserBlob(blob, len, uid))
            return kAksError;
        IOLockLock(fLock);
        fStaging = Staging{true, false, uid};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn saveBag(uint64_t rawHandle, uint8_t blob[kUserBlobBytes])
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        uint32_t uid = 0;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            uid = fStaging.uid;
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = findLocked(static_cast<uint32_t>(neg));
                if (n && n->registered) {
                    ok = true;
                    uid = n->uid;
                }
            }
        }
        IOLockUnlock(fLock);
        if (!ok)
            return kAksError;
        return encodeUserBlob(uid, blob) ? kIOReturnSuccess : kAksError;
    }

    IOReturn setSystem(uint64_t rawHandle, uint64_t rawTarget, uint32_t callerUid)
    {
        int32_t h = 0, t = 0;
        if (!fLock || !normHandle(rawHandle, h) || !normHandle(rawTarget, t) || h != kStagingHandle)
            return kAksError;
        uint32_t uid = 0;
        if (t == 0)
            uid = 0;
        else if (t == -3)
            uid = callerUid;
        else if (t >= static_cast<int32_t>(kMinUserUid))
            uid = static_cast<uint32_t>(t);
        else
            return kAksError;
        IOLockLock(fLock);
        if (!fStaging.active || (uid != 0 && fStaging.uid != 0 && fStaging.uid != uid)) {
            IOLockUnlock(fLock);
            return kAksError;
        }
        IOReturn rc = kIOReturnSuccess;
        if (uid >= kMinUserUid) {
            Node *n = ensureLocked(uid, fStaging.unlocked);
            if (!n) {
                rc = kIOReturnNoMemory;
            } else {
                n->registered = true;
                n->unlocked = fStaging.unlocked;
                fStaging.uid = uid;
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    IOReturn unloadBag(uint64_t rawHandle)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            fStaging = Staging{false, false, 0};
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                if (Node *n = findLocked(static_cast<uint32_t>(neg)); n && n->registered) {
                    n->registered = false;
                    n->unlocked = false;
                    ok = true;
                }
            }
        }
        IOLockUnlock(fLock);
        return ok ? kIOReturnSuccess : kAksError;
    }

    IOReturn setUnlocked(uint64_t rawHandle, bool unlocked)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        IOReturn rc = kAksError;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            if (fStaging.active) {
                fStaging.unlocked = unlocked;
                if (fStaging.uid >= kMinUserUid) {
                    if (Node *n = ensureLocked(fStaging.uid, unlocked))
                        n->unlocked = unlocked;
                }
                rc = kIOReturnSuccess;
            }
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = ensureLocked(static_cast<uint32_t>(neg), unlocked);
                if (!n) {
                    rc = kIOReturnNoMemory;
                } else {
                    n->unlocked = unlocked;
                    rc = kIOReturnSuccess;
                }
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    bool queryStaging(uint32_t &uidOut, bool &unlockedOut) const
    {
        if (!fLock)
            return false;
        IOLockLock(fLock);
        const bool ok = fStaging.active;
        if (ok) {
            uidOut = fStaging.uid;
            unlockedOut = fStaging.unlocked;
        }
        IOLockUnlock(fLock);
        return ok;
    }

    bool queryUser(uint32_t uid, bool requireRegistered, bool &unlockedOut) const
    {
        if (!fLock || uid < kMinUserUid)
            return false;
        IOLockLock(fLock);
        const Node *n = findLocked(uid);
        bool ok = false;
        if (requireRegistered) {
            if (n && n->registered) {
                unlockedOut = n->unlocked;
                ok = true;
            }
        } else {
            unlockedOut = n ? n->unlocked : true;
            ok = true;
        }
        IOLockUnlock(fLock);
        return ok;
    }
};

class DeviceLock {
    IOService *fService = nullptr;
    IOLock *fLock = nullptr;
    thread_call_t fExpiry = nullptr;
    bool fLocked = true, fBeenUnlocked = false;
    uint64_t fDeadline = 0;

    bool settle(uint64_t now)
    {
        if (!fDeadline || now < fDeadline)
            return false;
        fLocked = true;
        fDeadline = 0;
        return true;
    }

    uint8_t visible() const { return fLocked ? 1 : fDeadline ? 2 : 0; }

    void announce(uint32_t message)
    {
        int32_t handle = kDeviceHandle;
        fService->messageClients(message, &handle, sizeof(handle));
    }

    static void expire(thread_call_param_t owner, thread_call_param_t)
    {
        static_cast<DeviceLock *>(owner)->state();
    }

public:
    struct State {
        bool locked, locking, beenUnlocked;
    };

    bool init(IOService *service)
    {
        fService = service;
        fLock = IOLockAlloc();
        fExpiry = fLock ? thread_call_allocate(expire, this) : nullptr;
        return fExpiry != nullptr;
    }

    void destroy()
    {
        if (fExpiry) {
            thread_call_cancel(fExpiry);
            thread_call_free(fExpiry);
            fExpiry = nullptr;
        }
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
    }

    State state()
    {
        IOLockLock(fLock);
        const bool expired = settle(mach_continuous_time());
        const State s{fLocked, fDeadline != 0, fBeenUnlocked};
        IOLockUnlock(fLock);
        if (expired)
            announce(kLockStateChangedMessage);
        return s;
    }

    void lock(bool now, int64_t gracePeriod)
    {
        uint64_t interval = 0;
        IOLockLock(fLock);
        const uint64_t at = mach_continuous_time();
        const bool expired = settle(at);
        const uint8_t before = visible();
        if (now || gracePeriod == 0) {
            fLocked = true;
            fDeadline = 0;
        } else if (!fLocked && !fDeadline && gracePeriod < kMaxGracePeriod) {
            nanoseconds_to_absolutetime(static_cast<uint64_t>(gracePeriod) * NSEC_PER_SEC, &interval);
            fDeadline = at + interval;
        }
        const bool changed = expired || visible() != before;
        IOLockUnlock(fLock);
        if (interval)
            thread_call_enter1_delayed(fExpiry, nullptr, mach_absolute_time() + interval);
        if (changed)
            announce(kLockStateChangedMessage);
    }

    IOReturn unlock(bool withPassword)
    {
        IOReturn rc = kIOReturnSuccess;
        bool first = false;
        IOLockLock(fLock);
        const bool expired = settle(mach_continuous_time());
        const uint8_t before = visible();
        if (withPassword) {
            first = !fBeenUnlocked;
            fLocked = false;
            fBeenUnlocked = true;
        } else if (fLocked) {
            rc = kIOReturnNotPermitted;
        }
        if (rc == kIOReturnSuccess)
            fDeadline = 0;
        const uint8_t after = visible();
        IOLockUnlock(fLock);
        if (expired)
            announce(kLockStateChangedMessage);
        if (after != before)
            announce(kLockStateChangedMessage);
        if (first)
            announce(kFirstUnlockMessage);
        return rc;
    }
};

class GracePeriodStore {
    IOLock *fLock = nullptr;
    thread_call_t fCall = nullptr;
    bool fBusy = false, fDone = false, fWrite = false, fOk = false;
    int64_t fValue = 0;

    static bool parse(const OSData *data, int64_t &value)
    {
        const size_t n = data ? data->getLength() : 0;
        const uint8_t *text = n ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
        value = 0;
        if (!text || n > kMaxGracePeriodDigits)
            return false;
        int64_t parsed = 0;
        for (size_t i = 0; i < n; ++i) {
            if (text[i] < '0' || text[i] > '9')
                return false;
            parsed = parsed * 10 + (text[i] - '0');
        }
        if (parsed > kMaxGracePeriod)
            return false;
        value = parsed;
        return true;
    }

    static void run(thread_call_param_t owner, thread_call_param_t)
    {
        auto *self = static_cast<GracePeriodStore *>(owner);
        IOLockLock(self->fLock);
        const bool write = self->fWrite;
        int64_t value = self->fValue;
        IOLockUnlock(self->fLock);
        bool ok = false;
        IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (options && write) {
            char text[kMaxGracePeriodDigits];
            size_t n = 0;
            for (int64_t v = value; n == 0 || v; v /= 10)
                text[n++] = static_cast<char>('0' + v % 10);
            for (size_t i = 0; i < n / 2; ++i) {
                const char c = text[i];
                text[i] = text[n - 1 - i];
                text[n - 1 - i] = c;
            }
            OSData *data = OSData::withBytes(text, static_cast<unsigned>(n));
            ok = data && options->setProperty(kGracePeriodVariable, data);
            if (data)
                data->release();
        } else if (options) {
            OSObject *object = options->copyProperty(kGracePeriodVariable);
            ok = parse(OSDynamicCast(OSData, object), value);
            if (object)
                object->release();
        }
        if (options)
            options->release();
        IOLockLock(self->fLock);
        self->fValue = value;
        self->fOk = ok;
        self->fDone = true;
        IOLockWakeup(self->fLock, &self->fDone, false);
        IOLockUnlock(self->fLock);
    }

    bool access(bool write, int64_t &value)
    {
        IOLockLock(fLock);
        while (fBusy)
            IOLockSleep(fLock, &fBusy, THREAD_UNINT);
        fBusy = true;
        fDone = false;
        fWrite = write;
        fValue = value;
        IOLockUnlock(fLock);
        thread_call_enter(fCall);
        IOLockLock(fLock);
        while (!fDone)
            IOLockSleep(fLock, &fDone, THREAD_UNINT);
        value = fValue;
        const bool ok = fOk;
        fBusy = false;
        IOLockWakeup(fLock, &fBusy, false);
        IOLockUnlock(fLock);
        return ok;
    }

public:
    bool init()
    {
        fLock = IOLockAlloc();
        fCall = fLock ? thread_call_allocate(run, this) : nullptr;
        return fCall != nullptr;
    }

    void destroy()
    {
        if (fCall) {
            thread_call_free(fCall);
            fCall = nullptr;
        }
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
    }

    int64_t read()
    {
        int64_t value = 0;
        access(false, value);
        return value;
    }

    bool write(int64_t value) { return access(true, value); }
};

// --- FileVault / ACM helpers (KeyStoreFileVault.cpp) ---
struct __attribute__((packed)) AcmCommandContextV3 {
    int32_t callerPid;
    uint64_t task;
    uint8_t cmdId;
    uint8_t reserved[19];
};
static_assert(sizeof(AcmCommandContextV3) == 32, "AcmCommandContextV3 size");

uint8_t *acmCredentialFrame(uint8_t *cmd, const uint8_t handle[kAcmHandleBytes], uint32_t type, uint32_t dataBytes);
IOReturn acmSendAddCredential(IOService *acm, uint8_t *cmd, size_t cmdLen);
IOReturn acmAddVerifiedCredentials(const uint8_t handle[kAcmHandleBytes], const uint8_t userUuid[kFvUuidBytes],
                                   const uint8_t tokenUuid[kFvUuidBytes], const uint8_t *volumeUuid,
                                   size_t volumeUuidLen);
bool parseDerOctetSeq(const uint8_t *p, size_t n, DerSlice *items, size_t count);
bool validFvParams(const DerSlice &params);
size_t encodeDerOctetSeq1(const uint8_t *item, size_t itemLen, uint8_t *out, size_t cap);
void fvXorKey(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t salt[kFvSaltBytes],
              const uint8_t in[kFvKeyBytes], uint8_t out[kFvKeyBytes]);
void fvDeviceMac(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t blob[kFvDevTagOff],
                 uint8_t tagOut[kFvMacBytes]);
void fvDerivePasswordKey(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t salt[kFvSaltBytes], const uint8_t *passcode, size_t pwLen,
                         uint8_t outKey[SHA256_DIGEST_LENGTH]);
void fvDeriveTokenKey(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *kek,
                      const uint8_t uuid[kFvUuidBytes], const uint8_t kid[kFvUuidBytes],
                      uint8_t outKey[SHA256_DIGEST_LENGTH]);
void fvInnerMac(const uint8_t key[SHA256_DIGEST_LENGTH], const char *domain, const uint8_t blob[kFvInnerTagOff],
                uint8_t tagOut[kFvMacBytes]);
bool fvValidateBlob(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len, uint32_t expectedType);
void fvEncodeVerifier(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                      const uint8_t kid[kFvUuidBytes], const uint8_t *passcode, size_t pwLen,
                      const uint8_t kek[kFvKeyBytes], uint8_t out[kFvBlobBytes]);
IOReturn fvUnwrapVerifier(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len,
                          const uint8_t *passcode, size_t pwLen, uint8_t kekOut[kFvKeyBytes]);
void fvEncodeAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t kid[kFvUuidBytes], const uint8_t *kek, const uint8_t vek[kFvKeyBytes],
                         uint8_t out[kFvBlobBytes]);
IOReturn fvUnwrapAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len,
                             const uint8_t *kek, uint8_t *vekOut);
IOReturn fvBindAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *unboundBlob, size_t len,
                           const uint8_t kek[kFvKeyBytes], uint8_t boundOut[kFvBlobBytes]);
size_t encodeFvBlobState(const uint8_t blob[kFvBlobBytes], uint8_t *out, size_t cap);

// --- Ref-key helpers (KeyStoreRefKey.cpp) ---
struct DerDictItem {
    DerSlice key;
    uint8_t tag;
    DerSlice body, tlv;
};

struct DerDictField {
    const char *key;
    uint8_t tag;
    int64_t intVal;
    const uint8_t *bytes;
    size_t len;
};

struct RefKeyScope {
    uint32_t uid;
    InstallationSecret *installation;
};

struct RefKeyMeta {
    int64_t keyType;
    int64_t bagClass;
    bool hasRko;
    int64_t rko;
    uint8_t kid[kRefKeyUuidBytes];
    uint8_t pub[kMaxRefKeyPubBytes];
    size_t pubLen;
    DerSlice edTlv;
};

IOReturn validateRefKeyClass(int64_t bc);
bool decodeDerInt64(const uint8_t *p, size_t n, int64_t &out);
bool derDictNext(const DerSlice &dict, size_t &at, DerDictItem &entry);
bool derDictLookup(const uint8_t *p, size_t n, const char *wantKey,
                   bool &found, uint8_t &valTag, DerSlice &valBody, DerSlice &valTlv);
bool refKeyUseIsUnconstrained(const DerSlice &external);
size_t encodeSortedDerDict(const DerDictField *fields, size_t count, uint8_t *out, size_t cap,
                           uint8_t *scratch, size_t scratchCap);
bool refKeyCurve(int64_t kt, ccec_const_cp_t &cp, size_t &primeSize);
bool refKeyKem(int64_t kt, const struct cckem_info *&info, size_t &pubLen, size_t &privLen,
               size_t &encLen, size_t &sharedLen);
bool refKeyBaseKey(const RefKeyScope &scope, int64_t bagClass, uint8_t key[SHA256_DIGEST_LENGTH]);
void refKeyStreamXor(const uint8_t encKey[SHA256_DIGEST_LENGTH], const uint8_t nonce[kRefKeyNonceBytes],
                     const uint8_t *in, uint8_t *out, size_t n);
void refKeyDeriveKeys(const uint8_t baseKey[SHA256_DIGEST_LENGTH], uint32_t scopeUid, int64_t bagClass,
                      const uint8_t nonce[kRefKeyNonceBytes],
                      uint8_t encKey[SHA256_DIGEST_LENGTH], uint8_t macKey[SHA256_DIGEST_LENGTH]);
void refKeyMac(const uint8_t macKey[SHA256_DIGEST_LENGTH], uint32_t scopeUid, const RefKeyMeta &m,
               const uint8_t *ct, size_t ctLen, uint8_t tagOut[kRefKeyMacBytes]);
bool refKeyWrap(const RefKeyScope &scope, const RefKeyMeta &m, const uint8_t *rawFull, size_t fullLen,
                uint8_t *pdOut, size_t &pdLenOut);
IOReturn refKeyEncodeBlob(const RefKeyMeta &m, const uint8_t *pd, size_t pdLen, FvDerBuf &outBuf, size_t &outLen);
IOReturn refKeyParseAndUnwrap(const RefKeyScope &scope, const DerSlice &rkOuterTlv, RefKeyMeta &m,
                              uint8_t rawFull[kMaxRefKeyFullBytes], size_t &fullLenOut);
size_t encodeDerOctetString(const uint8_t *bytes, size_t n, uint8_t *out, size_t cap);
bool hasEntitlement(task_t task, const char *name);
}  // namespace baldur_aks

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    baldur_aks::UserBagStore *fStore = nullptr;
    baldur_aks::DeviceLock *fDevice = nullptr;
    baldur_aks::GracePeriodStore *fGrace = nullptr;
    baldur_aks::InstallationSecret *fSecret = nullptr;
    uint32_t fCaps = 0;
    uint32_t fUid = 0;

    bool hasCap(uint32_t cap) const { return (fCaps & cap) != 0; }
    bool readsDeviceLock(uint64_t raw) const;
    static bool isDeviceBag(uint64_t raw);
    static bool deviceBagUser(uint64_t raw, uint32_t &uid);
    static bool sessionUser(uint32_t &uid);
    static IOReturn checkSessionPassword(const uint8_t *password, size_t len, const char *what);
    static bool callerIsPlatformBinary();

    IOReturn lockDevice(IOExternalMethodArguments *args, bool now) const;
    IOReturn unlockDevice(IOExternalMethodArguments *args) const;
    IOReturn changeDeviceSecret(IOExternalMethodArguments *args) const;
    IOReturn resolveUser(uint64_t raw, bool forCrypto, uint32_t &uidOut, int32_t &canonOut, bool &unlockedOut) const;
    bool resolveCryptoKey(uint64_t handle, uint64_t keyclass, uint8_t key[SHA256_DIGEST_LENGTH]) const;
    IOReturn wrapKey(IOExternalMethodArguments *args) const;
    IOReturn unwrapKey(IOExternalMethodArguments *args) const;
    IOReturn bagUuid(IOExternalMethodArguments *args) const;
    IOReturn configBag(uint64_t handle) const;
    IOReturn setConfiguration(IOExternalMethodArguments *args) const;
    IOReturn getConfiguration(IOExternalMethodArguments *args) const;

    // FileVault methods (KeyStoreFileVault.cpp)
    static IOReturn writeFvBlobOut(IOExternalMethodArguments *args, const uint8_t blob[baldur_aks::kFvBlobBytes]);
    IOReturn fvGetSize(IOExternalMethodArguments *args) const;
    IOReturn fvNewKek(IOExternalMethodArguments *args) const;
    IOReturn fvNewVek(IOExternalMethodArguments *args) const;
    IOReturn fvRewrap(IOExternalMethodArguments *args) const;
    IOReturn fvVerify(IOExternalMethodArguments *args) const;
    IOReturn fvSetProtection(IOExternalMethodArguments *args) const;
    IOReturn fvGetBlobState(IOExternalMethodArguments *args) const;

    // Ref-key methods (KeyStoreRefKey.cpp)
    IOReturn resolveRefKeyScope(uint64_t rawHandle, uint32_t &scopeUidOut) const;
    static bool reqInt(const baldur_aks::FvDerBuf &inDer, const char *k, bool &present, int64_t &val);
    static bool reqOct(const baldur_aks::FvDerBuf &inDer, const char *k, baldur_aks::DerSlice &out);
    __attribute__((noinline)) static IOReturn refKeyCreateKem(IOExternalMethodArguments *args,
                                                               const baldur_aks::RefKeyScope &scope,
                                                               baldur_aks::RefKeyMeta &meta,
                                                               const struct cckem_info *info,
                                                               size_t pubLen, size_t privLen);
    __attribute__((noinline)) static IOReturn refKeyCreate(IOExternalMethodArguments *args,
                                                           const baldur_aks::RefKeyScope &scope,
                                                           const baldur_aks::FvDerBuf &inDer);
    __attribute__((noinline)) static IOReturn refKeyCreateEc(IOExternalMethodArguments *args,
                                                             const baldur_aks::RefKeyScope &scope,
                                                             baldur_aks::RefKeyMeta &meta,
                                                             ccec_const_cp_t cp, size_t primeSize);
    __attribute__((noinline)) static IOReturn refKeySetClass(IOExternalMethodArguments *args,
                                                             const baldur_aks::RefKeyScope &scope,
                                                             const baldur_aks::FvDerBuf &inDer,
                                                             baldur_aks::RefKeyMeta &meta,
                                                             const uint8_t *rawFull, size_t fullLen);
    __attribute__((noinline)) static IOReturn refKeySign(IOExternalMethodArguments *args,
                                                         const baldur_aks::FvDerBuf &inDer,
                                                         int64_t keyType, const uint8_t *rawFull, size_t fullLen);
    __attribute__((noinline)) static IOReturn refKeyDecapsulate(IOExternalMethodArguments *args,
                                                                const baldur_aks::FvDerBuf &inDer,
                                                                int64_t keyType, const uint8_t *rawFull, size_t fullLen);
    __attribute__((noinline)) static IOReturn refKeyEncapsulate(IOExternalMethodArguments *args,
                                                                const baldur_aks::FvDerBuf &inDer,
                                                                int64_t keyType);
    __attribute__((noinline)) static IOReturn refKeyComputeKey(IOExternalMethodArguments *args,
                                                               const baldur_aks::FvDerBuf &inDer,
                                                               int64_t keyType, const uint8_t *rawFull, size_t fullLen);
    IOReturn refKeyOp(IOExternalMethodArguments *args) const;

public:
    void configure(baldur_aks::UserBagStore *store, baldur_aks::DeviceLock *device,
                   baldur_aks::GracePeriodStore *grace, baldur_aks::InstallationSecret *secret,
                   uint32_t caps, uint32_t uid)
    {
        fStore = store;
        fDevice = device;
        fGrace = grace;
        fSecret = secret;
        fCaps = caps;
        fUid = uid;
    }

    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override;
};
