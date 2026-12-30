// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Software reference keys (selector 43: EC P-256/P-384 and Kyber/ML-KEM)
// for KeyStoreStandIn.
#include "KeyStoreStandInInternal.h"

namespace baldur_aks {

IOReturn validateRefKeyClass(int64_t bc)
{
    const uint32_t cls = static_cast<uint32_t>(bc) & kRefKeyClassMask;
    if (cls == 0)
        return kIOReturnBadArgument;
    if (cls == kRefKeyClassWku)
        return kIOReturnNotPermitted;
    return kIOReturnSuccess;
}

bool decodeDerInt64(const uint8_t *p, size_t n, int64_t &out)
{
    if (!p || !n || n > 8)
        return false;
    if (n > 1 && ((p[0] == 0x00 && (p[1] & 0x80) == 0) || (p[0] == 0xff && (p[1] & 0x80) != 0)))
        return false;
    uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(p[0])));
    for (size_t i = 1; i < n; ++i)
        v = (v << 8) | p[i];
    out = static_cast<int64_t>(v);
    return true;
}

bool derDictNext(const DerSlice &dict, size_t &at, DerDictItem &entry)
{
    uint8_t tag = 0;
    size_t len = 0;
    if (at == 0 && (!dict.data || !derHeader(dict.data, dict.len, at, tag, len) || tag != 0x31 || at + len != dict.len)) {
        at = 0;
        return false;
    }
    if (at == dict.len)
        return false;
    size_t p = at, keyLen = 0, valueLen = 0;
    if (!derHeader(dict.data, dict.len, p, tag, len) || tag != 0x30)
        return false;
    const size_t end = p + len;
    if (!derHeader(dict.data, end, p, tag, keyLen) || tag != 0x0c || !keyLen)
        return false;
    entry.key = DerSlice{dict.data + p, keyLen};
    p += keyLen;
    const size_t value = p;
    if (!derHeader(dict.data, end, p, entry.tag, valueLen) || p + valueLen != end)
        return false;
    entry.body = DerSlice{dict.data + p, valueLen};
    entry.tlv = DerSlice{dict.data + value, end - value};
    at = end;
    return true;
}

bool derDictLookup(const uint8_t *p, size_t n, const char *wantKey,
                   bool &found, uint8_t &valTag, DerSlice &valBody, DerSlice &valTlv)
{
    found = false;
    valTag = 0;
    valBody = {};
    valTlv = {};
    const DerSlice dict{p, n};
    DerDictItem e{};
    size_t at = 0;
    while (derDictNext(dict, at, e)) {
        if (!derKeyIs(e.key.data, e.key.len, wantKey))
            continue;
        if (found)
            return false;
        found = true;
        valTag = e.tag;
        valBody = e.body;
        valTlv = e.tlv;
    }
    return at && at == n;
}

bool refKeyUseIsUnconstrained(const DerSlice &external)
{
    bool found = false;
    uint8_t tag = 0;
    DerSlice body{}, acl{};
    if (!derDictLookup(external.data, external.len, "acl", found, tag, body, acl))
        return false;
    if (!found)
        return true;
    DerDictItem e{};
    size_t at = 0;
    while (derDictNext(acl, at, e)) {
        const bool operation = e.key.data[0] == 'o' || derKeyIs(e.key.data, e.key.len, "dacl");
        if (!operation || e.tag != 0x01 || e.body.len != 1 || !e.body.data[0])
            return false;
    }
    return at && at == acl.len;
}

size_t encodeSortedDerDict(const DerDictField *fields, size_t count, uint8_t *out, size_t cap,
                           uint8_t *scratch, size_t scratchCap)
{
    if (count > 8)
        return 0;
    struct Slice {
        size_t off, len;
    } slices[8];
    DerWriter sw{scratch, scratchCap};
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        uint8_t intBuf[9];
        const size_t kl = strlen(fields[i].key);
        const size_t keyPart = 1 + DerWriter::lenWidth(kl) + kl;
        const size_t valLen = fields[i].tag == 0x02 ? derIntegerContent(fields[i].intVal, intBuf) : fields[i].len;
        const size_t valPart = fields[i].tag == 0 ? valLen : (1 + DerWriter::lenWidth(valLen) + valLen);
        const size_t body = keyPart + valPart;
        const size_t start = sw.n;
        sw.put(0x30);
        sw.len(body);
        sw.put(0x0c);
        sw.len(kl);
        sw.putBytes(reinterpret_cast<const uint8_t *>(fields[i].key), kl);
        if (fields[i].tag == 0) {
            sw.putBytes(fields[i].bytes, valLen);
        } else {
            sw.put(fields[i].tag);
            sw.len(valLen);
            sw.putBytes(fields[i].tag == 0x02 ? intBuf : fields[i].bytes, valLen);
        }
        if (!sw.ok)
            return 0;
        slices[i] = Slice{start, sw.n - start};
        total += slices[i].len;
    }
    for (size_t i = 1; i < count; ++i) {
        const Slice cur = slices[i];
        size_t j = i;
        while (j > 0) {
            const Slice prev = slices[j - 1];
            const size_t cmpLen = prev.len < cur.len ? prev.len : cur.len;
            const int cmp = memcmp(scratch + prev.off, scratch + cur.off, cmpLen);
            if (cmp < 0 || (cmp == 0 && prev.len <= cur.len))
                break;
            slices[j] = prev;
            --j;
        }
        slices[j] = cur;
    }
    DerWriter w{out, cap};
    w.put(0x31);
    w.len(total);
    for (size_t i = 0; i < count; ++i)
        w.putBytes(scratch + slices[i].off, slices[i].len);
    return w.ok ? w.n : 0;
}

bool refKeyCurve(int64_t kt, ccec_const_cp_t &cp, size_t &primeSize)
{
    if (kt == kRefKeyTypeEc256 || kt == kRefKeyTypeEc256Compact) {
        cp = ccec_cp_256();
        primeSize = 32;
        return cp != nullptr;
    }
    if (kt == kRefKeyTypeEc384 || kt == kRefKeyTypeEc384Compact) {
        cp = ccec_cp_384();
        primeSize = 48;
        return cp != nullptr;
    }
    return false;
}

bool refKeyKem(int64_t kt, const struct cckem_info *&info, size_t &pubLen, size_t &privLen,
               size_t &encLen, size_t &sharedLen)
{
    if (kt == kRefKeyTypeKyber768)
        info = cckem_kyber768();
    else if (kt == kRefKeyTypeKyber1024)
        info = cckem_kyber1024();
    else if (kt == kRefKeyTypeMlKem768)
        info = cckem_mlkem768();
    else if (kt == kRefKeyTypeMlKem1024)
        info = cckem_mlkem1024();
    else
        return false;
    if (!info)
        return false;
    pubLen = cckem_pubkey_nbytes_info(info);
    privLen = cckem_privkey_nbytes_info(info);
    encLen = cckem_encapsulated_key_nbytes_info(info);
    sharedLen = cckem_shared_key_nbytes_info(info);
    return pubLen > 0 && privLen > 0 && encLen > 0 && sharedLen > 0 &&
           pubLen <= kMaxRefKeyPubBytes && pubLen + privLen <= kMaxRefKeyFullBytes &&
           encLen <= kMaxRefKeyDerBytes && sharedLen <= 64;
}

bool refKeyBaseKey(const RefKeyScope &scope, int64_t bagClass, uint8_t key[SHA256_DIGEST_LENGTH])
{
    uint8_t secret[kInstallationSecretBytes], bag[SHA256_DIGEST_LENGTH];
    const bool ok = scope.installation->copy(secret) &&
                    (scope.uid == 0 ? deviceKey(bag)
                                    : userClassKey(scope.uid, static_cast<uint32_t>(bagClass & 0x1f), bag));
    if (ok) {
        const ByteSpan chunk{bag, sizeof(bag)};
        hmacSha256(secret, sizeof(secret), &chunk, 1, key);
    }
    wipe(secret, sizeof(secret));
    wipe(bag, sizeof(bag));
    return ok;
}

void refKeyStreamXor(const uint8_t encKey[SHA256_DIGEST_LENGTH], const uint8_t nonce[kRefKeyNonceBytes],
                     const uint8_t *in, uint8_t *out, size_t n)
{
    uint8_t block[SHA256_DIGEST_LENGTH], ctr[4];
    SHA256_CTX ctx;
    for (size_t at = 0; at < n; at += SHA256_DIGEST_LENGTH) {
        putLe32(ctr, static_cast<uint32_t>(at / SHA256_DIGEST_LENGTH));
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, encKey, SHA256_DIGEST_LENGTH);
        SHA256_Update(&ctx, nonce, kRefKeyNonceBytes);
        SHA256_Update(&ctx, ctr, sizeof(ctr));
        SHA256_Final(block, &ctx);
        for (size_t i = 0; i < SHA256_DIGEST_LENGTH && at + i < n; ++i)
            out[at + i] = in[at + i] ^ block[i];
    }
    wipe(&ctx, sizeof(ctx));
    wipe(block, sizeof(block));
}

void refKeyDeriveKeys(const uint8_t baseKey[SHA256_DIGEST_LENGTH], uint32_t scopeUid, int64_t bagClass,
                      const uint8_t nonce[kRefKeyNonceBytes],
                      uint8_t encKey[SHA256_DIGEST_LENGTH], uint8_t macKey[SHA256_DIGEST_LENGTH])
{
    uint8_t scopeLe[4], bcLe[8];
    putLe32(scopeLe, scopeUid);
    putLe64(bcLe, static_cast<uint64_t>(bagClass));
    static const uint8_t kEncDom[] = "AKS-RK-ENC-v1";
    static const uint8_t kMacDom[] = "AKS-RK-MAC-v1";
    const ByteSpan encChunks[] = {{kEncDom, sizeof(kEncDom) - 1}, {scopeLe, 4}, {bcLe, 8}, {nonce, kRefKeyNonceBytes}};
    const ByteSpan macChunks[] = {{kMacDom, sizeof(kMacDom) - 1}, {scopeLe, 4}, {bcLe, 8}, {nonce, kRefKeyNonceBytes}};
    hmacSha256(baseKey, SHA256_DIGEST_LENGTH, encChunks, 4, encKey);
    hmacSha256(baseKey, SHA256_DIGEST_LENGTH, macChunks, 4, macKey);
}

void refKeyMac(const uint8_t macKey[SHA256_DIGEST_LENGTH], uint32_t scopeUid, const RefKeyMeta &m,
               const uint8_t *ct, size_t ctLen, uint8_t tagOut[kRefKeyMacBytes])
{
    uint8_t hdr[29], pubLenLe[4], edLenLe[4];
    memcpy(hdr, "RK1", 4);
    putLe32(hdr + 4, scopeUid);
    putLe64(hdr + 8, static_cast<uint64_t>(m.bagClass));
    putLe32(hdr + 16, static_cast<uint32_t>(m.keyType));
    hdr[20] = m.hasRko ? 1 : 0;
    putLe64(hdr + 21, static_cast<uint64_t>(m.rko));
    putLe32(pubLenLe, static_cast<uint32_t>(m.pubLen));
    putLe32(edLenLe, static_cast<uint32_t>(m.edTlv.len));
    const ByteSpan chunks[] = {
        {hdr, sizeof(hdr)}, {m.kid, kRefKeyUuidBytes}, {pubLenLe, 4}, {m.pub, m.pubLen},
        {edLenLe, 4}, {m.edTlv.data, m.edTlv.len}, {ct, ctLen},
    };
    hmacSha256(macKey, SHA256_DIGEST_LENGTH, chunks, 7, tagOut);
}

bool refKeyWrap(const RefKeyScope &scope, const RefKeyMeta &m, const uint8_t *rawFull, size_t fullLen,
                uint8_t *pdOut, size_t &pdLenOut)
{
    uint8_t baseKey[SHA256_DIGEST_LENGTH], encKey[SHA256_DIGEST_LENGTH], macKey[SHA256_DIGEST_LENGTH];
    if (!refKeyBaseKey(scope, m.bagClass, baseKey))
        return false;
    read_random(pdOut, static_cast<unsigned int>(kRefKeyNonceBytes));
    refKeyDeriveKeys(baseKey, scope.uid, m.bagClass, pdOut, encKey, macKey);
    refKeyStreamXor(encKey, pdOut, rawFull, pdOut + kRefKeyNonceBytes, fullLen);
    refKeyMac(macKey, scope.uid, m, pdOut + kRefKeyNonceBytes, fullLen, pdOut + kRefKeyNonceBytes + fullLen);
    pdLenOut = kRefKeyNonceBytes + fullLen + kRefKeyMacBytes;
    wipe(baseKey, sizeof(baseKey));
    wipe(encKey, sizeof(encKey));
    wipe(macKey, sizeof(macKey));
    return true;
}

IOReturn refKeyEncodeBlob(const RefKeyMeta &m, const uint8_t *pd, size_t pdLen, FvDerBuf &outBuf, size_t &outLen)
{
    FvDerBuf innerWork;
    IOReturn rc = innerWork.alloc(2 * kMaxRefKeyDerBytes);
    if (rc != kIOReturnSuccess)
        return rc;
    uint8_t *inner = innerWork.data;
    uint8_t *innerScratch = innerWork.data + kMaxRefKeyDerBytes;
    DerDictField rkFields[7];
    size_t nRk = 0;
    rkFields[nRk++] = {"bc", 0x02, m.bagClass, nullptr, 0};
    rkFields[nRk++] = {"kid", 0x04, 0, m.kid, kRefKeyUuidBytes};
    rkFields[nRk++] = {"kt", 0x02, m.keyType, nullptr, 0};
    rkFields[nRk++] = {"kv", 0x02, kRefKeyVersion, nullptr, 0};
    rkFields[nRk++] = {"pd", 0x04, 0, pd, pdLen};
    rkFields[nRk++] = {"pub", 0x04, 0, m.pub, m.pubLen};
    if (m.hasRko)
        rkFields[nRk++] = {"rko", 0x02, m.rko, nullptr, 0};
    const size_t innerLen = encodeSortedDerDict(rkFields, nRk, inner, kMaxRefKeyDerBytes,
                                                innerScratch, kMaxRefKeyDerBytes);
    if (!innerLen)
        return kAksError;
    const size_t need = innerLen + m.edTlv.len + 64;
    FvDerBuf scratch;
    rc = outBuf.alloc(need);
    if (rc == kIOReturnSuccess)
        rc = scratch.alloc(need);
    if (rc != kIOReturnSuccess)
        return rc;
    DerDictField top[2];
    size_t nTop = 0;
    top[nTop++] = {"rk", 0, 0, inner, innerLen};
    if (m.edTlv.len)
        top[nTop++] = {"ed", 0, 0, m.edTlv.data, m.edTlv.len};
    outLen = encodeSortedDerDict(top, nTop, outBuf.data, outBuf.len, scratch.data, scratch.len);
    return outLen ? kIOReturnSuccess : kAksError;
}

IOReturn refKeyParseAndUnwrap(const RefKeyScope &scope, const DerSlice &rkOuterTlv, RefKeyMeta &m,
                              uint8_t rawFull[kMaxRefKeyFullBytes], size_t &fullLenOut)
{
    DerSlice rkDict{};
    DerDictItem e{};
    size_t at = 0;
    while (derDictNext(rkOuterTlv, at, e)) {
        if (derKeyIs(e.key.data, e.key.len, "rk") && !rkDict.data && e.tag == 0x31)
            rkDict = e.tlv;
        else if (derKeyIs(e.key.data, e.key.len, "ed") && !m.edTlv.data && e.tlv.len <= kMaxRefKeyEdBytes)
            m.edTlv = e.tlv;
        else
            return kIOReturnBadArgument;
    }
    if (at != rkOuterTlv.len || !rkDict.data)
        return kIOReturnBadArgument;

    int64_t kv = 0;
    DerSlice kid{}, pub{}, pd{};
    const struct {
        const char *key;
        DerSlice *octets;
        int64_t *integer;
    } fields[] = {{"bc", nullptr, &m.bagClass}, {"kid", &kid, nullptr}, {"kt", nullptr, &m.keyType},
                  {"kv", nullptr, &kv},         {"pd", &pd, nullptr},   {"pub", &pub, nullptr},
                  {"rko", nullptr, &m.rko}};
    uint32_t seen = 0;
    at = 0;
    while (derDictNext(rkDict, at, e)) {
        uint32_t i = 0;
        while (i < 7 && !derKeyIs(e.key.data, e.key.len, fields[i].key))
            ++i;
        if (i == 7 || (seen & 1u << i))
            return kAksError;
        seen |= 1u << i;
        if (fields[i].octets) {
            if (e.tag != 0x04)
                return kAksError;
            *fields[i].octets = e.body;
        } else if (e.tag != 0x02 || !decodeDerInt64(e.body.data, e.body.len, *fields[i].integer)) {
            return kAksError;
        }
    }
    if (at != rkDict.len || (seen & 0x3fu) != 0x3fu || kv != kRefKeyVersion)
        return kAksError;
    m.hasRko = (seen & 0x40u) != 0;
    ccec_const_cp_t cp = nullptr;
    size_t primeSize = 0, kemPubLen = 0, kemPrivLen = 0, kemEncLen = 0, kemSharedLen = 0;
    const struct cckem_info *kem = nullptr;
    const bool isEc = refKeyCurve(m.keyType, cp, primeSize);
    const bool isKem = refKeyKem(m.keyType, kem, kemPubLen, kemPrivLen, kemEncLen, kemSharedLen);
    if ((!isEc && !isKem) || (m.hasRko && (m.rko & kRefKeyOptAnonAttest)))
        return kAksUnsupported;
    if (validateRefKeyClass(m.bagClass) != kIOReturnSuccess)
        return kAksError;
    const size_t pubLen = isEc ? 1 + 2 * primeSize : kemPubLen;
    const size_t fullLen = isEc ? pubLen + primeSize : kemPrivLen + kemPubLen;
    if (kid.len != kRefKeyUuidBytes || pub.len != pubLen ||
        pd.len != kRefKeyNonceBytes + fullLen + kRefKeyMacBytes)
        return kAksError;
    memcpy(m.kid, kid.data, kRefKeyUuidBytes);
    memcpy(m.pub, pub.data, pubLen);
    m.pubLen = pubLen;

    uint8_t baseKey[SHA256_DIGEST_LENGTH], encKey[SHA256_DIGEST_LENGTH], macKey[SHA256_DIGEST_LENGTH];
    uint8_t expectedTag[kRefKeyMacBytes];
    if (!refKeyBaseKey(scope, m.bagClass, baseKey))
        return kAksError;
    refKeyDeriveKeys(baseKey, scope.uid, m.bagClass, pd.data, encKey, macKey);
    refKeyMac(macKey, scope.uid, m, pd.data + kRefKeyNonceBytes, fullLen, expectedTag);
    const bool macOk = ctEqual(expectedTag, pd.data + kRefKeyNonceBytes + fullLen, kRefKeyMacBytes);
    if (macOk)
        refKeyStreamXor(encKey, pd.data, pd.data + kRefKeyNonceBytes, rawFull, fullLen);
    wipe(baseKey, sizeof(baseKey));
    wipe(encKey, sizeof(encKey));
    wipe(macKey, sizeof(macKey));
    wipe(expectedTag, sizeof(expectedTag));
    if (!macOk || memcmp(rawFull, m.pub, pubLen) != 0) {
        wipe(rawFull, kMaxRefKeyFullBytes);
        return kAksError;
    }
    fullLenOut = fullLen;
    return kIOReturnSuccess;
}

size_t encodeDerOctetString(const uint8_t *bytes, size_t n, uint8_t *out, size_t cap)
{
    DerWriter w{out, cap};
    w.put(0x04);
    w.len(n);
    w.putBytes(bytes, n);
    return w.ok ? w.n : 0;
}

}  // namespace baldur_aks

using namespace baldur_aks;

IOReturn AppleKeyStoreUserClient::resolveRefKeyScope(uint64_t rawHandle, uint32_t &scopeUidOut) const
{
    int32_t h = 0;
    if (!normHandle(rawHandle, h))
        return kAksError;
    if (h == kAnyCallerDeviceHandle) {
        if (!hasCap(kCapKeys))
            return kIOReturnNotPermitted;
        scopeUidOut = 0;
        return kIOReturnSuccess;
    }
    uint32_t targetUid = 0;
    if (h == 0 || h == kDeviceHandle) {
        if (fUid < kMinUserUid) {
            scopeUidOut = 0;
            return kIOReturnSuccess;
        }
        targetUid = fUid;
    } else if (h == kSessionHandle) {
        if (fUid < kMinUserUid)
            return kAksError;
        targetUid = fUid;
    } else if (h < -3) {
        const int64_t neg = -static_cast<int64_t>(h);
        if (neg < kMinUserUid || neg > 0x7fffffffLL || fUid < kMinUserUid || static_cast<uint32_t>(neg) != fUid)
            return kAksError;
        targetUid = static_cast<uint32_t>(neg);
    } else {
        return kAksError;
    }
    bool unlocked = false;
    const bool queried = fStore && fStore->queryUser(targetUid, false, unlocked);
    if (!queried || !unlocked)
        return kAksError;
    scopeUidOut = targetUid;
    return kIOReturnSuccess;
}

bool AppleKeyStoreUserClient::reqInt(const FvDerBuf &inDer, const char *k, bool &present, int64_t &val)
{
    uint8_t t = 0;
    DerSlice b{}, tlv{};
    if (!derDictLookup(inDer.data, inDer.len, k, present, t, b, tlv))
        return false;
    return !present || (t == 0x02 && decodeDerInt64(b.data, b.len, val));
}

bool AppleKeyStoreUserClient::reqOct(const FvDerBuf &inDer, const char *k, DerSlice &out)
{
    bool present = false;
    uint8_t t = 0;
    DerSlice tlv{};
    return derDictLookup(inDer.data, inDer.len, k, present, t, out, tlv) && present && t == 0x04;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyCreateKem(IOExternalMethodArguments *args,
                                                                            const RefKeyScope &scope,
                                                                            RefKeyMeta &meta,
                                                                            const struct cckem_info *info,
                                                                            size_t pubLen, size_t privLen)
{
    int rngErr = 0;
    struct ccrng_state *rng = ccrng(&rngErr);
    if (!rng || rngErr != 0)
        return kAksError;
    FvDerBuf ctxBuf, pubBuf, privBuf, rawBuf, pdBuf;
    if (ctxBuf.alloc(cckem_sizeof_full_ctx(info)) != kIOReturnSuccess ||
        pubBuf.alloc(pubLen) != kIOReturnSuccess || privBuf.alloc(privLen) != kIOReturnSuccess ||
        rawBuf.alloc(privLen + pubLen) != kIOReturnSuccess ||
        pdBuf.alloc(kRefKeyNonceBytes + privLen + pubLen + kRefKeyMacBytes) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    memset(ctxBuf.data, 0, ctxBuf.len);
    cckem_full_ctx_t ctx = reinterpret_cast<cckem_full_ctx_t>(ctxBuf.data);
    cckem_full_ctx_init(ctx, info);
    size_t gotPub = pubLen, gotPriv = privLen, pdLen = 0, outLen = 0;
    read_random(meta.kid, static_cast<unsigned int>(kRefKeyUuidBytes));
    IOReturn rc = kAksError;
    if (cckem_generate_key(ctx, rng) == 0 && cckem_export_pubkey(cckem_public_ctx(ctx), &gotPub, pubBuf.data) == 0 &&
        cckem_export_privkey(ctx, &gotPriv, privBuf.data) == 0 && gotPub == pubLen && gotPriv == privLen) {
        memcpy(meta.pub, pubBuf.data, pubLen);
        meta.pubLen = pubLen;
        memcpy(rawBuf.data, pubBuf.data, pubLen);
        memcpy(rawBuf.data + pubLen, privBuf.data, privLen);
        if (refKeyWrap(scope, meta, rawBuf.data, rawBuf.len, pdBuf.data, pdLen)) {
            FvDerBuf outBuf;
            rc = refKeyEncodeBlob(meta, pdBuf.data, pdLen, outBuf, outLen);
            if (rc == kIOReturnSuccess)
                rc = writeOutput(args, outBuf.data, outLen);
        }
    }
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyCreate(IOExternalMethodArguments *args,
                                                                         const RefKeyScope &scope,
                                                                         const FvDerBuf &inDer)
{
    FvDerBuf metaBuf;
    if (metaBuf.alloc(sizeof(RefKeyMeta)) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    memset(metaBuf.data, 0, sizeof(RefKeyMeta));
    RefKeyMeta &meta = *reinterpret_cast<RefKeyMeta *>(metaBuf.data);
    bool hasKt = false, hasBc = false, hasEd = false;
    uint8_t edTag = 0;
    DerSlice edBody{};
    if (!reqInt(inDer, "kt", hasKt, meta.keyType) || !hasKt || !reqInt(inDer, "bc", hasBc, meta.bagClass) ||
        !hasBc || !reqInt(inDer, "rko", meta.hasRko, meta.rko) ||
        !derDictLookup(inDer.data, inDer.len, "ed", hasEd, edTag, edBody, meta.edTlv))
        return kIOReturnBadArgument;
    if (hasEd && (edTag != 0x31 || meta.edTlv.len > kMaxRefKeyEdBytes))
        return kIOReturnBadArgument;
    if (hasEd && !refKeyUseIsUnconstrained(meta.edTlv))
        return kAksUnsupported;
    ccec_const_cp_t cp = nullptr;
    size_t primeSize = 0, kemPubLen = 0, kemPrivLen = 0, kemEncLen = 0, kemSharedLen = 0;
    const struct cckem_info *kem = nullptr;
    const bool isEc = refKeyCurve(meta.keyType, cp, primeSize);
    const bool isKem = refKeyKem(meta.keyType, kem, kemPubLen, kemPrivLen, kemEncLen, kemSharedLen);
    if ((!isEc && !isKem) || (meta.hasRko && (meta.rko & kRefKeyOptAnonAttest))) {
        return kAksUnsupported;
    }
    const IOReturn bcRc = validateRefKeyClass(meta.bagClass);
    if (bcRc != kIOReturnSuccess) {
        return bcRc;
    }
    if (isKem)
        return refKeyCreateKem(args, scope, meta, kem, kemPubLen, kemPrivLen);
    return refKeyCreateEc(args, scope, meta, cp, primeSize);
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyCreateEc(IOExternalMethodArguments *args,
                                                                           const RefKeyScope &scope,
                                                                           RefKeyMeta &meta, ccec_const_cp_t cp,
                                                                           size_t primeSize)
{
    int rngErr = 0;
    struct ccrng_state *rng = ccrng(&rngErr);
    if (!rng || rngErr != 0)
        return kAksError;
    alignas(16) uint8_t fullCtx[kCcecCtxBytes]{};
    uint8_t rawFull[kMaxEcFullBytes]{}, pd[kRefKeyNonceBytes + kMaxEcFullBytes + kRefKeyMacBytes]{};
    size_t pdLen = 0, outLen = 0;
    FvDerBuf outBuf;
    const size_t pubLen = 1 + 2 * primeSize;
    const size_t fullLen = pubLen + primeSize;
    meta.pubLen = pubLen;
    read_random(meta.kid, static_cast<unsigned int>(kRefKeyUuidBytes));
    IOReturn rc = kAksError;
    if (ccec_compact_generate_key(cp, rng, fullCtx) == 0) {
        ccec_x963_export(1, rawFull, fullCtx);
        if (rawFull[0] == 0x04) {
            memcpy(meta.pub, rawFull, pubLen);
            const bool wrapped = refKeyWrap(scope, meta, rawFull, fullLen, pd, pdLen);
            rc = wrapped ? refKeyEncodeBlob(meta, pd, pdLen, outBuf, outLen) : kAksError;
            if (rc == kIOReturnSuccess)
                rc = writeOutput(args, outBuf.data, outLen);
        }
    }
    wipe(fullCtx, sizeof(fullCtx));
    wipe(rawFull, sizeof(rawFull));
    wipe(pd, sizeof(pd));
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeySetClass(IOExternalMethodArguments *args,
                                                                           const RefKeyScope &scope,
                                                                           const FvDerBuf &inDer, RefKeyMeta &meta,
                                                                           const uint8_t *rawFull, size_t fullLen)
{
    bool hasNewBc = false;
    int64_t newBc = 0;
    if (!reqInt(inDer, "bc", hasNewBc, newBc) || !hasNewBc)
        return kIOReturnBadArgument;
    const IOReturn bcRc = validateRefKeyClass(newBc);
    if (bcRc != kIOReturnSuccess)
        return bcRc;
    meta.bagClass = newBc;
    FvDerBuf pdBuf, outBuf;
    if (pdBuf.alloc(kRefKeyNonceBytes + fullLen + kRefKeyMacBytes) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    size_t pdLen = 0, outLen = 0;
    IOReturn rc = refKeyWrap(scope, meta, rawFull, fullLen, pdBuf.data, pdLen)
                      ? refKeyEncodeBlob(meta, pdBuf.data, pdLen, outBuf, outLen)
                      : kAksError;
    if (rc == kIOReturnSuccess)
        rc = writeOutput(args, outBuf.data, outLen);
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeySign(IOExternalMethodArguments *args,
                                                                       const FvDerBuf &inDer, int64_t keyType,
                                                                       const uint8_t *rawFull, size_t fullLen)
{
    DerSlice digest{};
    if (!reqOct(inDer, "d", digest) || !digest.len || digest.len > kMaxRefKeyDigestBytes)
        return kIOReturnBadArgument;
    ccec_const_cp_t cp = nullptr;
    size_t primeSize = 0;
    int rngErr = 0;
    struct ccrng_state *rng = ccrng(&rngErr);
    alignas(16) uint8_t fullCtx[kCcecCtxBytes]{};
    uint8_t sig[kMaxEcSigBytes]{}, outDer[kMaxEcSigBytes + 8]{};
    size_t sigLen = sizeof(sig);
    IOReturn rc = kAksError;
    if (refKeyCurve(keyType, cp, primeSize) && rng && rngErr == 0 &&
        ccec_x963_import_priv(cp, fullLen, rawFull, fullCtx) == 0 &&
        ccec_sign(fullCtx, digest.len, digest.data, &sigLen, sig, rng) == 0 && sigLen && sigLen <= sizeof(sig)) {
        const size_t n = encodeDerOctetString(sig, sigLen, outDer, sizeof(outDer));
        rc = n ? writeOutput(args, outDer, n) : kAksError;
    }
    wipe(fullCtx, sizeof(fullCtx));
    wipe(sig, sizeof(sig));
    wipe(outDer, sizeof(outDer));
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyDecapsulate(IOExternalMethodArguments *args,
                                                                              const FvDerBuf &inDer, int64_t keyType,
                                                                              const uint8_t *rawFull, size_t fullLen)
{
    const struct cckem_info *kem = nullptr;
    size_t kemPubLen = 0, kemPrivLen = 0, kemEncLen = 0, kemSharedLen = 0;
    if (!refKeyKem(keyType, kem, kemPubLen, kemPrivLen, kemEncLen, kemSharedLen))
        return kAksError;
    DerSlice encapsulated{};
    if (!reqOct(inDer, "d", encapsulated))
        return kIOReturnBadArgument;
    if (encapsulated.len != kemEncLen || fullLen != kemPubLen + kemPrivLen)
        return kIOReturnBadArgument;
    FvDerBuf ctxBuf;
    if (ctxBuf.alloc(cckem_sizeof_full_ctx(kem)) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    memset(ctxBuf.data, 0, ctxBuf.len);
    cckem_full_ctx_t ctx = reinterpret_cast<cckem_full_ctx_t>(ctxBuf.data);
    cckem_full_ctx_init(ctx, kem);
    uint8_t secret[64]{};
    IOReturn rc = kAksError;
    if (cckem_import_privkey(kem, kemPrivLen, rawFull + kemPubLen, ctx) == 0 &&
        cckem_decapsulate(ctx, encapsulated.len, encapsulated.data, kemSharedLen, secret) == 0) {
        rc = writeOutput(args, secret, kemSharedLen);
    }
    wipe(secret, sizeof(secret));
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyEncapsulate(IOExternalMethodArguments *args,
                                                                              const FvDerBuf &inDer, int64_t keyType)
{
    const struct cckem_info *kem = nullptr;
    size_t kemPubLen = 0, kemPrivLen = 0, kemEncLen = 0, kemSharedLen = 0;
    if (!refKeyKem(keyType, kem, kemPubLen, kemPrivLen, kemEncLen, kemSharedLen))
        return kAksError;
    DerSlice peerPub{};
    if (!reqOct(inDer, "pub", peerPub) || peerPub.len != kemPubLen)
        return kIOReturnBadArgument;
    int rngErr = 0;
    struct ccrng_state *rng = ccrng(&rngErr);
    if (!rng || rngErr != 0)
        return kAksError;
    const size_t outCap = kemEncLen + kemSharedLen + 128;
    FvDerBuf ctxBuf, ekBuf, outBuf, scratchBuf;
    if (ctxBuf.alloc(cckem_sizeof_pub_ctx(kem)) != kIOReturnSuccess ||
        ekBuf.alloc(kemEncLen) != kIOReturnSuccess || outBuf.alloc(outCap) != kIOReturnSuccess ||
        scratchBuf.alloc(outCap) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    memset(ctxBuf.data, 0, ctxBuf.len);
    cckem_pub_ctx_t pctx = reinterpret_cast<cckem_pub_ctx_t>(ctxBuf.data);
    cckem_pub_ctx_init(pctx, kem);
    uint8_t secret[64]{};
    IOReturn rc = kAksError;
    if (cckem_import_pubkey(kem, peerPub.len, peerPub.data, pctx) == 0 &&
        cckem_encapsulate(pctx, kemEncLen, ekBuf.data, kemSharedLen, secret, rng) == 0) {
        const DerDictField fields[2] = {
            {"d", 0x04, 0, ekBuf.data, kemEncLen},
            {"ock", 0x04, 0, secret, kemSharedLen},
        };
        const size_t outLen =
            encodeSortedDerDict(fields, 2, outBuf.data, outBuf.len, scratchBuf.data, scratchBuf.len);
        rc = outLen ? writeOutput(args, outBuf.data, outLen) : kAksError;
    }
    wipe(secret, sizeof(secret));
    return rc;
}

__attribute__((noinline)) IOReturn AppleKeyStoreUserClient::refKeyComputeKey(IOExternalMethodArguments *args,
                                                                             const FvDerBuf &inDer, int64_t keyType,
                                                                             const uint8_t *rawFull, size_t fullLen)
{
    DerSlice peerPub{};
    if (!reqOct(inDer, "pub", peerPub))
        return kIOReturnBadArgument;
    ccec_const_cp_t cp = nullptr;
    size_t primeSize = 0;
    if (!refKeyCurve(keyType, cp, primeSize))
        return kAksError;
    if (peerPub.len != primeSize && peerPub.len != 1 + 2 * primeSize && peerPub.len != 1 + primeSize)
        return kIOReturnBadArgument;
    int rngErr = 0;
    struct ccrng_state *rng = ccrng(&rngErr);
    if (!rng || rngErr != 0)
        return kAksError;
    FvDerBuf ctxBuf;
    IOReturn rc = ctxBuf.alloc(2 * kCcecCtxBytes);
    if (rc != kIOReturnSuccess)
        return rc;
    memset(ctxBuf.data, 0, ctxBuf.len);
    uint8_t *fullCtx = ctxBuf.data;
    uint8_t *peerCtx = ctxBuf.data + kCcecCtxBytes;
    uint8_t secret[64]{}, outDer[72]{};
    size_t secLen = primeSize;
    const int imp = peerPub.len == primeSize
                        ? ccec_compact_import_pub(cp, peerPub.len, peerPub.data, peerCtx)
                        : ccec_x963_import_pub(cp, peerPub.len, peerPub.data, peerCtx);
    if (ccec_x963_import_priv(cp, fullLen, rawFull, fullCtx) != 0 || imp != 0 ||
        ccecdh_compute_shared_secret(fullCtx, peerCtx, &secLen, secret, rng) != 0 || secLen != primeSize) {
        rc = kAksError;
    } else {
        const size_t n = encodeDerOctetString(secret, secLen, outDer, sizeof(outDer));
        rc = n ? writeOutput(args, outDer, n) : kAksError;
    }
    wipe(secret, sizeof(secret));
    wipe(outDer, sizeof(outDer));
    return rc;
}

IOReturn AppleKeyStoreUserClient::refKeyOp(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapRefKey)) {
        return kIOReturnNotPermitted;
    }
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    RefKeyScope scope{0, fSecret};
    IOReturn rc = resolveRefKeyScope(args->scalarInput[0], scope.uid);
    if (rc != kIOReturnSuccess) {
        return rc;
    }
    FvDerBuf inDer;
    rc = inDer.readFromArgs(args, kMaxRefKeyDerBytes);
    if (rc != kIOReturnSuccess)
        return rc;

    bool found = false;
    uint8_t opTag = 0;
    DerSlice opBody{}, opTlv{};
    if (!derDictLookup(inDer.data, inDer.len, "o", found, opTag, opBody, opTlv) || !found || opTag != 0x0c)
        return kIOReturnBadArgument;
    if (derKeyIs(opBody.data, opBody.len, "oc"))
        return refKeyCreate(args, scope, inDer);

    const bool isSign = derKeyIs(opBody.data, opBody.len, "osgn");
    const bool isEcdh = derKeyIs(opBody.data, opBody.len, "ock");
    const bool isDecap = derKeyIs(opBody.data, opBody.len, "okd");
    const bool isEncap = derKeyIs(opBody.data, opBody.len, "oke");
    const bool isDel = derKeyIs(opBody.data, opBody.len, "odel");
    const bool isVal = derKeyIs(opBody.data, opBody.len, "ovk");
    const bool isSetClass = derKeyIs(opBody.data, opBody.len, "oskc");
    if (!isSign && !isEcdh && !isDecap && !isEncap && !isDel && !isVal && !isSetClass)
        return kAksUnsupported;

    bool hasRk = false;
    uint8_t rkTag = 0;
    DerSlice rkBody{}, rkTlv{};
    if (!derDictLookup(inDer.data, inDer.len, "rk", hasRk, rkTag, rkBody, rkTlv) || !hasRk || rkTag != 0x31)
        return kIOReturnBadArgument;

    FvDerBuf metaBuf, rawBuf;
    if (metaBuf.alloc(sizeof(RefKeyMeta)) != kIOReturnSuccess ||
        rawBuf.alloc(kMaxRefKeyFullBytes) != kIOReturnSuccess)
        return kIOReturnNoMemory;
    memset(metaBuf.data, 0, sizeof(RefKeyMeta));
    memset(rawBuf.data, 0, kMaxRefKeyFullBytes);
    RefKeyMeta &meta = *reinterpret_cast<RefKeyMeta *>(metaBuf.data);
    size_t fullLen = 0;
    rc = refKeyParseAndUnwrap(scope, rkTlv, meta, rawBuf.data, fullLen);
    if (rc == kIOReturnSuccess) {
        if (isDel || isVal)
            rc = writeOutput(args, nullptr, 0);
        else if (isSetClass)
            rc = refKeySetClass(args, scope, inDer, meta, rawBuf.data, fullLen);
        else if (isSign)
            rc = refKeySign(args, inDer, meta.keyType, rawBuf.data, fullLen);
        else if (isDecap)
            rc = refKeyDecapsulate(args, inDer, meta.keyType, rawBuf.data, fullLen);
        else if (isEncap)
            rc = refKeyEncapsulate(args, inDer, meta.keyType);
        else
            rc = refKeyComputeKey(args, inDer, meta.keyType, rawBuf.data, fullLen);
    }
    return rc;
}
