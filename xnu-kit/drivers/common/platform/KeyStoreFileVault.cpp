// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Software FileVault / SecureToken verifier, access-token, and ACM credential
// injection support for KeyStoreStandIn.
#include "KeyStoreStandInInternal.h"

namespace baldur_aks {

uint8_t *acmCredentialFrame(uint8_t *cmd, const uint8_t handle[kAcmHandleBytes], uint32_t type, uint32_t dataBytes)
{
    putLe32(cmd, kAcmMagicDrcs);
    cmd[4] = kAcmCmdAddCredential;
    cmd[7] = kAcmProtoVersion;
    memcpy(cmd + 8, handle, kAcmHandleBytes);
    putLe32(cmd + 24, type);
    putLe32(cmd + 28, kAcmCredVersion);
    putLe32(cmd + 36, kAcmCredDefaultTag);
    putLe32(cmd + 52, dataBytes);
    putLe32(cmd + 56 + dataBytes, kAcmScopeContext);
    return cmd + 56;
}

IOReturn acmSendAddCredential(IOService *acm, uint8_t *cmd, size_t cmdLen)
{
    IOMemoryDescriptor *inDesc = IOMemoryDescriptor::withAddress(cmd, cmdLen, kIODirectionOut);
    if (!inDesc)
        return kIOReturnNoMemory;
    uint32_t outLen = 0;
    AcmCommandContextV3 ctx{};
    ctx.callerPid = kAcmPrivilegedKernelPid;
    ctx.task = 0;
    ctx.cmdId = kAcmCmdAddCredential;
    const IOReturn rc = acm->callPlatformFunction("performCommandV3", true, inDesc, nullptr, &outLen, &ctx);
    inDesc->release();
    return rc == kIOReturnSuccess ? kIOReturnSuccess : kAksError;
}

IOReturn acmAddVerifiedCredentials(const uint8_t handle[kAcmHandleBytes], const uint8_t userUuid[kFvUuidBytes],
                                   const uint8_t tokenUuid[kFvUuidBytes], const uint8_t *volumeUuid,
                                   size_t volumeUuidLen)
{
    OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
    if (!matching)
        return kIOReturnNoMemory;
    OSIterator *it = IOService::getMatchingServices(matching);
    matching->release();
    if (!it)
        return kAksError;
    IOService *acm = OSDynamicCast(IOService, it->getNextObject());
    if (acm)
        acm->retain();
    it->release();
    if (!acm)
        return kAksError;

    uint8_t cmd[kAcmCredFrameBytes + kAcmFvDataBytes]{};
    uint8_t *data = acmCredentialFrame(cmd, handle, kAcmCredTypePassphrase, kAcmPasscodeDataBytes);
    putLe32(data, kAcmPasscodeFlagValidated);
    memcpy(data + kAcmPasscodeUuidOff, userUuid, kFvUuidBytes);
    IOReturn rc = acmSendAddCredential(acm, cmd, kAcmCredFrameBytes + kAcmPasscodeDataBytes);

    if (rc == kIOReturnSuccess) {
        wipe(cmd, sizeof(cmd));
        data = acmCredentialFrame(cmd, handle, kAcmCredTypeFileVault, kAcmFvDataBytes);
        putLe32(data, kAcmFvFlags);
        memcpy(data + kAcmFvUserUuidOff, userUuid, kFvUuidBytes);
        memcpy(data + kAcmFvTokenUuidOff, tokenUuid, kFvUuidBytes);
        if (volumeUuid && volumeUuidLen)
            memcpy(data + kAcmFvKekGroupUuidOff, volumeUuid, volumeUuidLen < kFvUuidBytes ? volumeUuidLen : kFvUuidBytes);
        rc = acmSendAddCredential(acm, cmd, kAcmCredFrameBytes + kAcmFvDataBytes);
    }

    acm->release();
    wipe(cmd, sizeof(cmd));
    return rc;
}

bool parseDerOctetSeq(const uint8_t *p, size_t n, DerSlice *items, size_t count)
{
    size_t at = 0, seqLen = 0;
    uint8_t tag = 0;
    if (!p || !derHeader(p, n, at, tag, seqLen) || tag != 0x30 || at + seqLen != n)
        return false;
    for (size_t i = 0; i < count; ++i) {
        size_t len = 0;
        if (!derHeader(p, n, at, tag, len) || tag != 0x04)
            return false;
        items[i] = DerSlice{p + at, len};
        at += len;
    }
    return at == n;
}

bool validFvParams(const DerSlice &params)
{
    return params.len <= kFvParamsBytes;
}

size_t encodeDerOctetSeq1(const uint8_t *item, size_t itemLen, uint8_t *out, size_t cap)
{
    const size_t inner = 1 + DerWriter::lenWidth(itemLen) + itemLen;
    DerWriter w{out, cap};
    w.put(0x30);
    w.len(inner);
    w.put(0x04);
    w.len(itemLen);
    w.putBytes(item, itemLen);
    return w.ok ? w.n : 0;
}

void fvXorKey(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t salt[kFvSaltBytes],
              const uint8_t in[kFvKeyBytes], uint8_t out[kFvKeyBytes])
{
    static const uint8_t kDomain[] = "FV-XOR";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {salt, kFvSaltBytes}};
    uint8_t mask[SHA256_DIGEST_LENGTH];
    hmacSha256(key, SHA256_DIGEST_LENGTH, chunks, 2, mask);
    for (size_t i = 0; i < kFvKeyBytes; ++i)
        out[i] = in[i] ^ mask[i];
    wipe(mask, sizeof(mask));
}

void fvDeviceMac(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t blob[kFvDevTagOff],
                 uint8_t tagOut[kFvMacBytes])
{
    static const uint8_t kDomain[] = "FV-DMAC";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {blob, kFvDevTagOff}};
    uint8_t digest[SHA256_DIGEST_LENGTH];
    hmacSha256(devKey, SHA256_DIGEST_LENGTH, chunks, 2, digest);
    memcpy(tagOut, digest, kFvMacBytes);
    wipe(digest, sizeof(digest));
}

void fvDerivePasswordKey(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t salt[kFvSaltBytes], const uint8_t *passcode, size_t pwLen,
                         uint8_t outKey[SHA256_DIGEST_LENGTH])
{
    static const uint8_t kDomain[] = "FV-SALT";
    const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {uuid, kFvUuidBytes}, {salt, kFvSaltBytes}};
    uint8_t salted[SHA256_DIGEST_LENGTH];
    hmacSha256(devKey, SHA256_DIGEST_LENGTH, chunks, 3, salted);
    pbkdf2Sha512(passcode, pwLen, salted, sizeof(salted), kFvPbkdf2Iterations, outKey, SHA256_DIGEST_LENGTH);
    wipe(salted, sizeof(salted));
}

void fvDeriveTokenKey(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *kek,
                      const uint8_t uuid[kFvUuidBytes], const uint8_t kid[kFvUuidBytes],
                      uint8_t outKey[SHA256_DIGEST_LENGTH])
{
    if (kek) {
        static const uint8_t kDomain[] = "FV-BIND";
        const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {kek, kFvKeyBytes},
                                   {uuid, kFvUuidBytes}, {kid, kFvUuidBytes}};
        hmacSha256(devKey, SHA256_DIGEST_LENGTH, chunks, 4, outKey);
    } else {
        static const uint8_t kDomain[] = "FV-UNBD";
        const ByteSpan chunks[] = {{kDomain, sizeof(kDomain) - 1}, {uuid, kFvUuidBytes}, {kid, kFvUuidBytes}};
        hmacSha256(devKey, SHA256_DIGEST_LENGTH, chunks, 3, outKey);
    }
}

void fvInnerMac(const uint8_t key[SHA256_DIGEST_LENGTH], const char *domain, const uint8_t blob[kFvInnerTagOff],
                uint8_t tagOut[kFvMacBytes])
{
    const ByteSpan chunks[] = {{reinterpret_cast<const uint8_t *>(domain), strlen(domain)}, {blob, kFvInnerTagOff}};
    uint8_t digest[SHA256_DIGEST_LENGTH];
    hmacSha256(key, SHA256_DIGEST_LENGTH, chunks, 2, digest);
    memcpy(tagOut, digest, kFvMacBytes);
    wipe(digest, sizeof(digest));
}

bool fvValidateBlob(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len, uint32_t expectedType)
{
    if (!blob || len != kFvBlobBytes)
        return false;
    const uint32_t type = getLe32(blob + 4);
    const uint32_t flags = getLe32(blob + 8);
    const uint32_t version = getLe32(blob + 12);
    if (version != kFvBlobVersion || (expectedType && type != expectedType))
        return false;
    if (type == kFvTypeVerifier) {
        if (memcmp(blob, "EFV1", 4) != 0 || flags != 0)
            return false;
    } else if (type == kFvTypeAccessToken) {
        if (memcmp(blob, "EFT1", 4) != 0 || (flags != 0 && flags != kFvFlagUnbound))
            return false;
    } else {
        return false;
    }
    uint8_t expected[kFvMacBytes];
    fvDeviceMac(devKey, blob, expected);
    const bool ok = ctEqual(expected, blob + kFvDevTagOff, kFvMacBytes);
    wipe(expected, sizeof(expected));
    return ok;
}

void fvEncodeVerifier(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                      const uint8_t kid[kFvUuidBytes], const uint8_t *passcode, size_t pwLen,
                      const uint8_t kek[kFvKeyBytes], uint8_t out[kFvBlobBytes])
{
    memcpy(out, "EFV1", 4);
    putLe32(out + 4, kFvTypeVerifier);
    putLe32(out + 8, 0);
    putLe32(out + 12, kFvBlobVersion);
    memcpy(out + kFvIdOff, uuid, kFvUuidBytes);
    memcpy(out + kFvKidOff, kid, kFvUuidBytes);
    read_random(out + kFvSaltOff, static_cast<unsigned int>(kFvSaltBytes));
    uint8_t pwKey[SHA256_DIGEST_LENGTH];
    fvDerivePasswordKey(devKey, uuid, out + kFvSaltOff, passcode, pwLen, pwKey);
    fvXorKey(pwKey, out + kFvSaltOff, kek, out + kFvWrappedOff);
    fvInnerMac(pwKey, "FV-VTAG", out, out + kFvInnerTagOff);
    wipe(pwKey, sizeof(pwKey));
    fvDeviceMac(devKey, out, out + kFvDevTagOff);
}

IOReturn fvUnwrapVerifier(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len,
                          const uint8_t *passcode, size_t pwLen, uint8_t kekOut[kFvKeyBytes])
{
    if (!fvValidateBlob(devKey, blob, len, kFvTypeVerifier))
        return kAksError;
    uint8_t pwKey[SHA256_DIGEST_LENGTH], tag[kFvMacBytes];
    fvDerivePasswordKey(devKey, blob + kFvIdOff, blob + kFvSaltOff, passcode, pwLen, pwKey);
    fvInnerMac(pwKey, "FV-VTAG", blob, tag);
    const bool ok = ctEqual(tag, blob + kFvInnerTagOff, kFvMacBytes);
    if (ok)
        fvXorKey(pwKey, blob + kFvSaltOff, blob + kFvWrappedOff, kekOut);
    wipe(pwKey, sizeof(pwKey));
    wipe(tag, sizeof(tag));
    return ok ? kIOReturnSuccess : kAksAuthError;
}

void fvEncodeAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t uuid[kFvUuidBytes],
                         const uint8_t kid[kFvUuidBytes], const uint8_t *kek, const uint8_t vek[kFvKeyBytes],
                         uint8_t out[kFvBlobBytes])
{
    memcpy(out, "EFT1", 4);
    putLe32(out + 4, kFvTypeAccessToken);
    putLe32(out + 8, kek ? 0 : kFvFlagUnbound);
    putLe32(out + 12, kFvBlobVersion);
    memcpy(out + kFvIdOff, uuid, kFvUuidBytes);
    memcpy(out + kFvKidOff, kid, kFvUuidBytes);
    read_random(out + kFvSaltOff, static_cast<unsigned int>(kFvSaltBytes));
    uint8_t bindKey[SHA256_DIGEST_LENGTH];
    fvDeriveTokenKey(devKey, kek, uuid, kid, bindKey);
    fvXorKey(bindKey, out + kFvSaltOff, vek, out + kFvWrappedOff);
    fvInnerMac(bindKey, kek ? "FV-BTAG" : "FV-UTAG", out, out + kFvInnerTagOff);
    wipe(bindKey, sizeof(bindKey));
    fvDeviceMac(devKey, out, out + kFvDevTagOff);
}

IOReturn fvUnwrapAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *blob, size_t len,
                             const uint8_t *kek, uint8_t *vekOut)
{
    if (!fvValidateBlob(devKey, blob, len, kFvTypeAccessToken))
        return kAksError;
    const uint32_t wantFlags = kek ? 0 : kFvFlagUnbound;
    const IOReturn mismatchErr = kek ? kAksAuthError : kAksError;
    if (getLe32(blob + 8) != wantFlags)
        return mismatchErr;
    uint8_t tokKey[SHA256_DIGEST_LENGTH], tag[kFvMacBytes];
    fvDeriveTokenKey(devKey, kek, blob + kFvIdOff, blob + kFvKidOff, tokKey);
    fvInnerMac(tokKey, kek ? "FV-BTAG" : "FV-UTAG", blob, tag);
    const bool ok = ctEqual(tag, blob + kFvInnerTagOff, kFvMacBytes);
    if (ok && vekOut)
        fvXorKey(tokKey, blob + kFvSaltOff, blob + kFvWrappedOff, vekOut);
    wipe(tokKey, sizeof(tokKey));
    wipe(tag, sizeof(tag));
    return ok ? kIOReturnSuccess : mismatchErr;
}

IOReturn fvBindAccessToken(const uint8_t devKey[SHA256_DIGEST_LENGTH], const uint8_t *unboundBlob, size_t len,
                           const uint8_t kek[kFvKeyBytes], uint8_t boundOut[kFvBlobBytes])
{
    uint8_t vek[kFvKeyBytes];
    const IOReturn rc = fvUnwrapAccessToken(devKey, unboundBlob, len, nullptr, vek);
    if (rc == kIOReturnSuccess)
        fvEncodeAccessToken(devKey, unboundBlob + kFvIdOff, unboundBlob + kFvKidOff, kek, vek, boundOut);
    wipe(vek, sizeof(vek));
    return rc;
}

size_t encodeFvBlobState(const uint8_t blob[kFvBlobBytes], uint8_t *out, size_t cap)
{
    const uint32_t type = getLe32(blob + 4);
    const uint32_t flags = getLe32(blob + 8) | (type == kFvTypeVerifier ? kFvStateOwner : 0);
    const DerEntry entries[] = {
        {"kt", static_cast<int64_t>(type)},
        {"kid", 0, blob + kFvKidOff, kFvUuidBytes},
        {"id", 0, blob + kFvIdOff, kFvUuidBytes},
        {"f", static_cast<int64_t>(flags)},
        {"kv", static_cast<int64_t>(getLe32(blob + 12))},
        {"sr", 0, blob + kFvSaltOff, kFvSrBytes},
        {"sfa", 0}, {"sfao", 0}, {"mua", 0}, {"sb", 0}, {"sbo", 0}, {"vgsg", 0},
    };
    return encodeDerDict(entries, out, cap);
}

}  // namespace baldur_aks

using namespace baldur_aks;

IOReturn AppleKeyStoreUserClient::writeFvBlobOut(IOExternalMethodArguments *args, const uint8_t blob[kFvBlobBytes])
{
    uint8_t der[kFvBlobBytes + 16];
    const size_t n = encodeDerOctetSeq1(blob, kFvBlobBytes, der, sizeof(der));
    const IOReturn rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
    wipe(der, sizeof(der));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvGetSize(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
        return kIOReturnBadArgument;
    uint8_t inBuf[64];
    size_t inLen = 0;
    IOReturn rc = readInput(args, inBuf, sizeof(inBuf), inLen);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[1];
    if (!parseDerOctetSeq(inBuf, inLen, items, 1) || !validFvParams(items[0]))
        return kIOReturnBadArgument;
    const uint64_t type = args->scalarInput[0];
    if (type != kFvTypeAccessToken && type != kFvTypeVerifier)
        return kIOReturnBadArgument;
    args->scalarOutput[0] = kFvBlobBytes;
    return kIOReturnSuccess;
}

IOReturn AppleKeyStoreUserClient::fvNewKek(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0 ||
        (args->scalarInput[0] >> 32) != 0)
        return kIOReturnBadArgument;
    FvDerBuf der;
    IOReturn rc = der.copyinFrom(args->scalarInput[1], args->scalarInput[2]);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[3];
    uint8_t dev[SHA256_DIGEST_LENGTH], kek[kFvKeyBytes], kid[kFvUuidBytes], blob[kFvBlobBytes];
    if (!parseDerOctetSeq(der.data, der.len, items, 3) || !validFvParams(items[0]) ||
        items[1].len > kMaxSecretBytes || items[2].len != kFvUuidBytes) {
        rc = kIOReturnBadArgument;
    } else if (!deviceKey(dev)) {
        rc = kAksError;
    } else {
        read_random(kek, static_cast<unsigned int>(sizeof(kek)));
        read_random(kid, static_cast<unsigned int>(sizeof(kid)));
        fvEncodeVerifier(dev, items[2].data, kid, items[1].data, items[1].len, kek, blob);
        rc = writeFvBlobOut(args, blob);
    }
    wipe(dev, sizeof(dev));
    wipe(kek, sizeof(kek));
    wipe(kid, sizeof(kid));
    wipe(blob, sizeof(blob));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvNewVek(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    FvDerBuf der;
    IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[4];
    uint8_t dev[SHA256_DIGEST_LENGTH], kek[kFvKeyBytes], vek[kFvKeyBytes], kid[kFvUuidBytes], blob[kFvBlobBytes];
    if (!parseDerOctetSeq(der.data, der.len, items, 4) || !validFvParams(items[0]) ||
        items[1].len > kMaxSecretBytes || items[3].len != kFvUuidBytes ||
        (items[2].len == 0 && items[1].len != 0)) {
        rc = kIOReturnBadArgument;
    } else if (!deviceKey(dev)) {
        rc = kAksError;
    } else {
        const uint8_t *bindKek = nullptr;
        rc = kIOReturnSuccess;
        if (items[2].len != 0) {
            rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
            bindKek = kek;
        }
        if (rc == kIOReturnSuccess) {
            read_random(vek, static_cast<unsigned int>(sizeof(vek)));
            read_random(kid, static_cast<unsigned int>(sizeof(kid)));
            fvEncodeAccessToken(dev, items[3].data, kid, bindKek, vek, blob);
            rc = writeFvBlobOut(args, blob);
        }
    }
    wipe(dev, sizeof(dev));
    wipe(kek, sizeof(kek));
    wipe(vek, sizeof(vek));
    wipe(kid, sizeof(kid));
    wipe(blob, sizeof(blob));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvRewrap(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    FvDerBuf der;
    IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[5];
    uint8_t dev[SHA256_DIGEST_LENGTH], kek[kFvKeyBytes], kid[kFvUuidBytes], blob[kFvBlobBytes];
    if (!parseDerOctetSeq(der.data, der.len, items, 5) || !validFvParams(items[0]) ||
        items[1].len > kMaxSecretBytes || items[3].len != kFvUuidBytes || items[4].len > kMaxSecretBytes) {
        rc = kIOReturnBadArgument;
    } else if (!deviceKey(dev)) {
        rc = kAksError;
    } else {
        rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
        if (rc == kIOReturnSuccess) {
            read_random(kid, static_cast<unsigned int>(sizeof(kid)));
            fvEncodeVerifier(dev, items[3].data, kid, items[4].data, items[4].len, kek, blob);
            rc = writeFvBlobOut(args, blob);
        }
    }
    wipe(dev, sizeof(dev));
    wipe(kek, sizeof(kek));
    wipe(kid, sizeof(kid));
    wipe(blob, sizeof(blob));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvVerify(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0 ||
        (args->scalarInput[2] >> 32) != 0)
        return kIOReturnBadArgument;
    if ((args->scalarInput[2] & kFvVerifyOptConsoleDomain) != 0 && !hasCap(kCapDomainSelect))
        return kIOReturnNotPermitted;
    FvDerBuf der;
    IOReturn rc = der.copyinFrom(args->scalarInput[0], args->scalarInput[1]);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[5];
    uint8_t dev[SHA256_DIGEST_LENGTH], kek[kFvKeyBytes];
    static const uint8_t kEmptySeq[2] = {0x30, 0x00};
    const size_t outCap = args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength()
                                                          : (args->structureOutput ? args->structureOutputSize : 0);
    if (!parseDerOctetSeq(der.data, der.len, items, 5) || !validFvParams(items[0]) ||
        items[1].len > kMaxSecretBytes || (items[4].len != 0 && items[4].len != kAcmHandleBytes)) {
        rc = kIOReturnBadArgument;
    } else if (outCap < sizeof(kEmptySeq)) {
        rc = kIOReturnNoSpace;
    } else if (!deviceKey(dev)) {
        rc = kAksError;
    } else {
        rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
        if (rc == kIOReturnSuccess)
            rc = fvUnwrapAccessToken(dev, items[3].data, items[3].len, kek, nullptr);
        if (rc == kIOReturnSuccess && items[4].len == kAcmHandleBytes) {
            rc = acmAddVerifiedCredentials(items[4].data, items[2].data + kFvIdOff, items[3].data + kFvIdOff,
                                           items[0].data, items[0].len);
        }
        if (rc == kIOReturnSuccess)
            rc = writeOutput(args, kEmptySeq, sizeof(kEmptySeq));
    }
    wipe(dev, sizeof(dev));
    wipe(kek, sizeof(kek));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvSetProtection(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 4 || !args->scalarInput || args->scalarOutputCount != 0 ||
        (args->scalarInput[0] >> 32) != 0 || (args->scalarInput[1] >> 32) != 0)
        return kIOReturnBadArgument;
    FvDerBuf der;
    IOReturn rc = der.copyinFrom(args->scalarInput[2], args->scalarInput[3]);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[4];
    uint8_t dev[SHA256_DIGEST_LENGTH], kek[kFvKeyBytes], bound[kFvBlobBytes];
    const uint64_t op = args->scalarInput[0], flags = args->scalarInput[1];
    if (!parseDerOctetSeq(der.data, der.len, items, 4) || !validFvParams(items[0])) {
        rc = kIOReturnBadArgument;
    } else if (op == kFvOpBindAccessToken) {
        if (flags != 0 || items[1].len > kMaxSecretBytes) {
            rc = kIOReturnBadArgument;
        } else if (!deviceKey(dev)) {
            rc = kAksError;
        } else {
            rc = fvUnwrapVerifier(dev, items[2].data, items[2].len, items[1].data, items[1].len, kek);
            if (rc == kIOReturnSuccess)
                rc = fvBindAccessToken(dev, items[3].data, items[3].len, kek, bound);
            if (rc == kIOReturnSuccess)
                rc = writeFvBlobOut(args, bound);
        }
    } else if (op == kFvOpGrantOwnership || op == kFvOpOwnersExist) {
        rc = kAksUnsupported;
    } else {
        rc = kAksError;
    }
    wipe(dev, sizeof(dev));
    wipe(kek, sizeof(kek));
    wipe(bound, sizeof(bound));
    return rc;
}

IOReturn AppleKeyStoreUserClient::fvGetBlobState(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapFileVault))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 0 || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    FvDerBuf inDer;
    IOReturn rc = inDer.readFromArgs(args);
    if (rc != kIOReturnSuccess)
        return rc;
    DerSlice items[2];
    uint8_t dev[SHA256_DIGEST_LENGTH], outDer[256];
    if (!parseDerOctetSeq(inDer.data, inDer.len, items, 2) || !validFvParams(items[0])) {
        rc = kIOReturnBadArgument;
    } else if (!deviceKey(dev) || !fvValidateBlob(dev, items[1].data, items[1].len, 0)) {
        rc = kAksError;
    } else {
        const size_t n = encodeFvBlobState(items[1].data, outDer, sizeof(outDer));
        rc = n ? writeOutput(args, outDer, n) : kIOReturnNoSpace;
    }
    wipe(dev, sizeof(dev));
    wipe(outDer, sizeof(outDer));
    return rc;
}
