// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Core software cryptography, keybag derivation, shadow-hash verification,
// I/O argument transfer, and DER encoding helpers for KeyStoreStandIn.
#include "KeyStoreStandInInternal.h"

namespace baldur_aks {

void wipe(void *buf, size_t n)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(buf);
    for (size_t i = 0; i < n; ++i)
        p[i] = 0;
}

bool ctEqual(const uint8_t *a, const uint8_t *b, size_t n)
{
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i)
        diff = static_cast<uint8_t>(diff | static_cast<uint8_t>(a[i] ^ b[i]));
    return diff == 0;
}

void putLe32(uint8_t out[4], uint32_t v)
{
    out[0] = static_cast<uint8_t>(v);
    out[1] = static_cast<uint8_t>(v >> 8);
    out[2] = static_cast<uint8_t>(v >> 16);
    out[3] = static_cast<uint8_t>(v >> 24);
}

void putLe64(uint8_t out[8], uint64_t v)
{
    putLe32(out, static_cast<uint32_t>(v));
    putLe32(out + 4, static_cast<uint32_t>(v >> 32));
}

uint32_t getLe32(const uint8_t in[4])
{
    return static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) | (static_cast<uint32_t>(in[3]) << 24);
}

bool normHandle(uint64_t raw, int32_t &out)
{
    uint64_t hi = raw >> 32;
    if (hi != 0 && hi != 0xffffffffULL)
        return false;
    out = static_cast<int32_t>(static_cast<uint32_t>(raw));
    return !(hi == 0xffffffffULL && out >= 0);
}

bool isSystemBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) && (h == 0 || h == -3);
}

size_t readUniqueChipId(uint8_t *out, size_t capacity)
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t len = data ? data->getLength() : 0;
    const uint8_t *bytes = len ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
    uint8_t nonZero = 0;
    if (bytes && len >= kMinChipIdBytes && len <= capacity) {
        for (size_t i = 0; i < len; ++i) {
            out[i] = bytes[i];
            nonZero |= bytes[i];
        }
    } else {
        len = 0;
    }
    if (chosen)
        chosen->release();
    return nonZero ? len : 0;
}

bool deviceKey(uint8_t key[SHA256_DIGEST_LENGTH])
{
    uint8_t id[32];
    size_t n = readUniqueChipId(id, sizeof(id));
    if (!n)
        return false;
    static const char kDomain[] = "UniXNU AppleKeyStore v1";
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, kDomain, sizeof(kDomain) - 1);
    SHA256_Update(&ctx, id, n);
    SHA256_Final(key, &ctx);
    wipe(id, sizeof(id));
    return true;
}

bool userBagUuid(uint32_t uid, uint8_t uuid[16])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], digest[SHA256_DIGEST_LENGTH], ule[4];
    if (!deviceKey(dev))
        return false;
    const uint8_t label = 'V';
    putLe32(ule, uid);
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, ule, sizeof(ule));
    SHA256_Final(digest, &ctx);
    memcpy(uuid, digest, 16);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    return true;
}

bool userClassKey(uint32_t uid, uint32_t keyclass, uint8_t key[SHA256_DIGEST_LENGTH])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], uuid[16], ule[4], cle[4];
    if (!deviceKey(dev) || !userBagUuid(uid, uuid)) {
        wipe(dev, sizeof(dev));
        return false;
    }
    const uint8_t label = 'K';
    putLe32(ule, uid);
    putLe32(cle, keyclass);
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, ule, sizeof(ule));
    SHA256_Update(&ctx, uuid, sizeof(uuid));
    SHA256_Update(&ctx, cle, sizeof(cle));
    SHA256_Final(key, &ctx);
    wipe(dev, sizeof(dev));
    wipe(uuid, sizeof(uuid));
    return true;
}

bool encodeUserBlob(uint32_t uid, uint8_t blob[kUserBlobBytes])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], digest[SHA256_DIGEST_LENGTH];
    if (!deviceKey(dev))
        return false;
    memcpy(blob, "UKB2", 4);
    putLe32(blob + 4, 1);
    putLe32(blob + 8, uid);
    putLe32(blob + 12, 0);
    const uint8_t label = 'B';
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, blob, 16);
    SHA256_Final(digest, &ctx);
    memcpy(blob + 16, digest, kTagBytes);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    return true;
}

bool decodeUserBlob(const uint8_t *blob, size_t len, uint32_t &uidOut)
{
    if (!blob || len != kUserBlobBytes || memcmp(blob, "UKB2", 4) != 0 ||
        getLe32(blob + 4) != 1 || getLe32(blob + 12) != 0)
        return false;
    uint32_t uid = getLe32(blob + 8);
    if (uid != 0 && uid < kMinUserUid)
        return false;
    uint8_t expected[kUserBlobBytes];
    if (!encodeUserBlob(uid, expected))
        return false;
    uint8_t diff = 0;
    for (size_t i = 16; i < kUserBlobBytes; ++i)
        diff |= static_cast<uint8_t>(expected[i] ^ blob[i]);
    wipe(expected, sizeof(expected));
    if (diff)
        return false;
    uidOut = uid;
    return true;
}

bool recordUid(const PropertyList &record, uint32_t &uid)
{
    uint64_t array = 0, element = 0;
    const uint8_t *chars = nullptr;
    size_t len = 0;
    if (!record.lookup(record.top(), "uid", array) || !record.only(array, element) ||
        !record.ascii(element, chars, len) || !len || len > 10)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < len; ++i) {
        if (chars[i] < '0' || chars[i] > '9')
            return false;
        value = value * 10 + (chars[i] - '0');
    }
    if (value > 0x7fffffff)
        return false;
    uid = static_cast<uint32_t>(value);
    return true;
}

bool recordShadowHash(const PropertyList &record, ShadowHash &hash)
{
    uint64_t array = 0, element = 0, entry = 0, field = 0;
    const uint8_t *bytes = nullptr;
    size_t len = 0;
    PropertyList shadow;
    if (!record.lookup(record.top(), "ShadowHashData", array) || !record.only(array, element) ||
        !record.data(element, bytes, len) || len > kMaxShadowBytes || !shadow.open(bytes, len) ||
        !shadow.lookup(shadow.top(), "SALTED-SHA512-PBKDF2", entry))
        return false;
    if (!shadow.lookup(entry, "entropy", field) || !shadow.data(field, bytes, len) || len != kEntropyBytes)
        return false;
    memcpy(hash.entropy, bytes, kEntropyBytes);
    if (!shadow.lookup(entry, "salt", field) || !shadow.data(field, bytes, len) || len != kSaltBytes)
        return false;
    memcpy(hash.salt, bytes, kSaltBytes);
    return shadow.lookup(entry, "iterations", field) && shadow.integer(field, hash.iterations) &&
           hash.iterations >= kMinIterations && hash.iterations <= kMaxIterations;
}

bool rootFileSize(vnode_t vp, uint32_t denied, uint64_t &size, vfs_context_t ctx)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
        !VATTR_IS_SUPPORTED(&va, va_data_size) || !vnode_isreg(vp) || va.va_uid != 0 || (va.va_mode & denied))
        return false;
    size = va.va_data_size;
    return true;
}

bool transferFile(enum uio_rw direction, vnode_t vp, uint8_t *bytes, size_t len, vfs_context_t ctx)
{
    int resid = 0;
    return !vn_rdwr(direction, vp, reinterpret_cast<caddr_t>(bytes), static_cast<int>(len), 0, UIO_SYSSPACE, IO_NOAUTH,
                    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) && !resid;
}

uint8_t *readRootFile(const char *path, size_t cap, size_t &len)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (vnode_open(path, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx))
        return nullptr;
    uint64_t size = 0;
    uint8_t *buffer = nullptr;
    if (rootFileSize(vp, 022, size, ctx) && size > 0 && size <= cap) {
        len = static_cast<size_t>(size);
        buffer = static_cast<uint8_t *>(IOMallocData(len));
        if (buffer && !transferFile(UIO_READ, vp, buffer, len, ctx)) {
            wipe(buffer, len);
            IOFreeData(buffer, len);
            buffer = nullptr;
        }
    }
    vnode_close(vp, FREAD, ctx);
    return buffer;
}

bool readShadowHash(uint32_t uid, ShadowHash &hash)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t dir = NULLVP;
    if (vnode_open(kUsersDirectory, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &dir, ctx))
        return false;
    char *entries = static_cast<char *>(IOMallocData(kDirectoryChunk));
    bool ok = entries && vnode_isdir(dir);
    unsigned matches = 0;
    off_t offset = 0;
    for (int eof = 0; ok && !eof;) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        int count = 0;
        ok = uio && !uio_addiov(uio, CAST_USER_ADDR_T(entries), kDirectoryChunk) &&
             !VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
        const size_t got = ok ? kDirectoryChunk - static_cast<size_t>(uio_resid(uio)) : 0;
        ok = ok && (got || eof) && (eof || uio_offset(uio) != offset);
        offset = uio ? uio_offset(uio) : offset;
        if (uio)
            uio_free(uio);
        constexpr size_t kNameAt = offsetof(struct dirent, d_name);
        for (size_t at = 0; ok && at < got;) {
            const auto *entry = reinterpret_cast<const struct dirent *>(entries + at);
            ok = got - at > kNameAt && entry->d_reclen > kNameAt && entry->d_reclen <= got - at;
            if (!ok)
                break;
            const size_t reclen = entry->d_reclen, nameLen = strnlen(entry->d_name, reclen - kNameAt);
            ok = nameLen < reclen - kNameAt && nameLen <= 255;
            if (ok && nameLen > 6 && entry->d_name[0] != '_' && entry->d_name[0] != '.' &&
                memcmp(entry->d_name + nameLen - 6, ".plist", 6) == 0) {
                char path[sizeof(kUsersDirectory) + 1 + 256];
                memcpy(path, kUsersDirectory, sizeof(kUsersDirectory) - 1);
                path[sizeof(kUsersDirectory) - 1] = '/';
                memcpy(path + sizeof(kUsersDirectory), entry->d_name, nameLen + 1);
                size_t len = 0;
                uint8_t *bytes = readRootFile(path, kMaxRecordBytes, len);
                PropertyList record;
                uint32_t recordUidValue = 0;
                if (bytes && record.open(bytes, len) && recordUid(record, recordUidValue) && recordUidValue == uid) {
                    ++matches;
                    ok = recordShadowHash(record, hash);
                }
                if (bytes) {
                    wipe(bytes, len);
                    IOFreeData(bytes, len);
                }
            }
            at += reclen;
        }
    }
    if (entries)
        IOFreeData(entries, kDirectoryChunk);
    vnode_close(dir, FREAD, ctx);
    return ok && matches == 1;
}

void hmacBlock(const SHA512_CTX &inner, const SHA512_CTX &outer, uint8_t block[SHA512_DIGEST_LENGTH])
{
    SHA512_CTX ctx = inner;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    ctx = outer;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    wipe(&ctx, sizeof(ctx));
}

void pbkdf2Sha512(const uint8_t *password, size_t len, const uint8_t *salt, size_t saltLen, int64_t iterations,
                  uint8_t *out, size_t outLen)
{
    uint8_t key[SHA512_BLOCK_LENGTH] = {}, pad[SHA512_BLOCK_LENGTH], u[SHA512_DIGEST_LENGTH];
    uint8_t t[SHA512_DIGEST_LENGTH];
    SHA512_CTX inner, outer, ctx;
    if (len > SHA512_BLOCK_LENGTH) {
        SHA512_Init(&ctx);
        SHA512_Update(&ctx, password, len);
        SHA512_Final(key, &ctx);
    } else if (len) {
        memcpy(key, password, len);
    }
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = key[i] ^ 0x36;
    SHA512_Init(&inner);
    SHA512_Update(&inner, pad, sizeof(pad));
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = key[i] ^ 0x5c;
    SHA512_Init(&outer);
    SHA512_Update(&outer, pad, sizeof(pad));
    uint32_t block = 1;
    for (size_t off = 0; off < outLen; off += SHA512_DIGEST_LENGTH, ++block) {
        const uint8_t index[4] = {
            static_cast<uint8_t>(block >> 24), static_cast<uint8_t>(block >> 16),
            static_cast<uint8_t>(block >> 8), static_cast<uint8_t>(block),
        };
        ctx = inner;
        if (saltLen)
            SHA512_Update(&ctx, salt, saltLen);
        SHA512_Update(&ctx, index, sizeof(index));
        SHA512_Final(u, &ctx);
        ctx = outer;
        SHA512_Update(&ctx, u, sizeof(u));
        SHA512_Final(u, &ctx);
        memcpy(t, u, sizeof(t));
        for (int64_t round = 1; round < iterations; ++round) {
            hmacBlock(inner, outer, u);
            for (size_t i = 0; i < sizeof(t); ++i)
                t[i] ^= u[i];
        }
        const size_t take = outLen - off < SHA512_DIGEST_LENGTH ? outLen - off : SHA512_DIGEST_LENGTH;
        memcpy(out + off, t, take);
    }
    wipe(key, sizeof(key));
    wipe(pad, sizeof(pad));
    wipe(u, sizeof(u));
    wipe(t, sizeof(t));
    wipe(&inner, sizeof(inner));
    wipe(&outer, sizeof(outer));
    wipe(&ctx, sizeof(ctx));
}

bool passwordMatches(const uint8_t *password, size_t len, const ShadowHash &hash)
{
    uint8_t derived[kEntropyBytes];
    pbkdf2Sha512(password, len, hash.salt, kSaltBytes, hash.iterations, derived, sizeof(derived));
    const bool ok = ctEqual(derived, hash.entropy, sizeof(derived));
    wipe(derived, sizeof(derived));
    return ok;
}

void hmacSha256(const uint8_t *key, size_t keyLen, const ByteSpan *chunks, size_t count,
                uint8_t out[SHA256_DIGEST_LENGTH])
{
    uint8_t k[kSha256BlockBytes] = {}, pad[kSha256BlockBytes], inner[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    if (keyLen > sizeof(k)) {
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, key, keyLen);
        SHA256_Final(k, &ctx);
    } else if (keyLen) {
        memcpy(k, key, keyLen);
    }
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = k[i] ^ 0x36;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, sizeof(pad));
    for (size_t i = 0; i < count; ++i) {
        if (chunks[i].len)
            SHA256_Update(&ctx, chunks[i].data, chunks[i].len);
    }
    SHA256_Final(inner, &ctx);
    for (size_t i = 0; i < sizeof(pad); ++i)
        pad[i] = k[i] ^ 0x5c;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, sizeof(pad));
    SHA256_Update(&ctx, inner, sizeof(inner));
    SHA256_Final(out, &ctx);
    wipe(k, sizeof(k));
    wipe(pad, sizeof(pad));
    wipe(inner, sizeof(inner));
    wipe(&ctx, sizeof(ctx));
}

void wrapTag(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes])
{
    uint8_t digest[SHA256_DIGEST_LENGTH];
    const uint8_t label = 'T';
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, plain, n);
    SHA256_Final(digest, &ctx);
    memcpy(tag, digest, kTagBytes);
    wipe(digest, sizeof(digest));
}

void wrapStream(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t tag[kTagBytes],
                const uint8_t *in, uint8_t *out, size_t n)
{
    const uint8_t label = 'S';
    uint8_t digest[SHA256_DIGEST_LENGTH];
    for (size_t at = 0; at < n; at += SHA256_DIGEST_LENGTH) {
        uint8_t counter[4] = {
            static_cast<uint8_t>(at >> 5), static_cast<uint8_t>(at >> 13),
            static_cast<uint8_t>(at >> 21), static_cast<uint8_t>(at >> 29),
        };
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
        SHA256_Update(&ctx, &label, 1);
        SHA256_Update(&ctx, tag, kTagBytes);
        SHA256_Update(&ctx, counter, sizeof(counter));
        SHA256_Final(digest, &ctx);
        for (size_t i = 0; i < SHA256_DIGEST_LENGTH && at + i < n; ++i)
            out[at + i] = in[at + i] ^ digest[i];
    }
    wipe(digest, sizeof(digest));
}

IOReturn readInput(IOExternalMethodArguments *args, uint8_t *buf, size_t cap, size_t &outLen)
{
    if (args->structureInputDescriptor) {
        size_t n = args->structureInputDescriptor->getLength();
        if (!n || n > cap)
            return kIOReturnBadArgument;
        IOReturn rc = args->structureInputDescriptor->prepare();
        if (rc != kIOReturnSuccess)
            return rc;
        IOByteCount got = args->structureInputDescriptor->readBytes(0, buf, n);
        args->structureInputDescriptor->complete();
        if (got != n)
            return kIOReturnVMError;
        outLen = n;
        return kIOReturnSuccess;
    }
    size_t n = args->structureInputSize;
    if (!args->structureInput || !n || n > cap)
        return kIOReturnBadArgument;
    memcpy(buf, args->structureInput, n);
    outLen = n;
    return kIOReturnSuccess;
}

IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n)
{
    if (args->structureOutputDescriptor) {
        if (n > args->structureOutputDescriptor->getLength())
            return kIOReturnNoSpace;
        if (n) {
            IOReturn rc = args->structureOutputDescriptor->prepare();
            if (rc != kIOReturnSuccess)
                return rc;
            IOByteCount written = args->structureOutputDescriptor->writeBytes(0, data, n);
            args->structureOutputDescriptor->complete();
            if (written != n)
                return kIOReturnVMError;
        }
        args->structureOutputDescriptorSize = static_cast<uint32_t>(n);
        return kIOReturnSuccess;
    }
    if (n && (!args->structureOutput || n > args->structureOutputSize))
        return kIOReturnNoSpace;
    if (n)
        memcpy(args->structureOutput, data, n);
    args->structureOutputSize = static_cast<uint32_t>(n);
    return kIOReturnSuccess;
}

size_t derIntegerContent(int64_t v, uint8_t out[9])
{
    uint64_t u = static_cast<uint64_t>(v);
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i)
        raw[i] = static_cast<uint8_t>(u >> (56 - 8 * i));
    size_t start = 0;
    if (v >= 0) {
        while (start < 7 && raw[start] == 0)
            ++start;
        size_t n = 0;
        if (raw[start] & 0x80)
            out[n++] = 0;
        while (start < 8)
            out[n++] = raw[start++];
        return n;
    }
    while (start < 7 && raw[start] == 0xff && (raw[start + 1] & 0x80))
        ++start;
    size_t n = 0;
    while (start < 8)
        out[n++] = raw[start++];
    return n;
}

size_t encodeDeviceState(uint8_t *out, size_t capacity, int64_t ss, int64_t sls, int64_t bh)
{
    const DerEntry entries[] = {{"ss", ss}, {"sls", sls}, {"sb", 0}, {"sfa", 0}, {"sgs", 0},
                                {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", bh}};
    return encodeDerDict(entries, out, capacity);
}

bool derHeader(const uint8_t *p, size_t end, size_t &at, uint8_t &tag, size_t &len)
{
    if (end - at < 2)
        return false;
    tag = p[at++];
    const uint8_t first = p[at++];
    if (first < 0x80) {
        len = first;
    } else if (first == 0x81 && end - at >= 1) {
        len = p[at++];
        if (len < 0x80)
            return false;
    } else if (first == 0x82 && end - at >= 2) {
        len = (static_cast<size_t>(p[at]) << 8) | p[at + 1];
        at += 2;
        if (len < 0x100)
            return false;
    } else {
        return false;
    }
    return len <= end - at;
}

bool derKeyIs(const uint8_t *key, size_t len, const char *name)
{
    return len == strlen(name) && memcmp(key, name, len) == 0;
}

bool parseConfigChange(const uint8_t *p, size_t n, ConfigChange &change)
{
    size_t at = 0, len = 0;
    uint8_t tag = 0;
    if (!derHeader(p, n, at, tag, len) || tag != 0x31 || at + len != n)
        return false;
    while (at < n) {
        if (!derHeader(p, n, at, tag, len) || tag != 0x30)
            return false;
        const size_t end = at + len;
        size_t keyLen = 0, valueLen = 0;
        uint8_t valueTag = 0;
        if (!derHeader(p, end, at, tag, keyLen) || tag != 0x0c)
            return false;
        const uint8_t *key = p + at;
        at += keyLen;
        if (!derHeader(p, end, at, valueTag, valueLen) || at + valueLen != end)
            return false;
        const uint8_t *value = p + at;
        at = end;
        if (derKeyIs(key, keyLen, "gp")) {
            if (valueTag != 0x02 || valueLen == 0 || valueLen > 8)
                return false;
            uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(value[0])));
            for (size_t i = 1; i < valueLen; ++i)
                v = (v << 8) | value[i];
            change.gracePeriod = static_cast<int64_t>(v);
            change.hasGracePeriod = true;
        } else if (derKeyIs(key, keyLen, "p") || derKeyIs(key, keyLen, "acmh")) {
            if (valueTag == 0x04 && valueLen != 0)
                change.hasCredential = true;
            if (derKeyIs(key, keyLen, "p") && valueLen != 0) {
                if (change.passcode)
                    return false;
                change.passcode = value;
                change.passcodeLen = valueLen;
            }
        } else {
            change.hasOther = true;
        }
    }
    return true;
}

bool hasEntitlement(task_t task, const char *name)
{
    if (!task)
        return false;
    OSObject *value = IOUserClient::copyClientEntitlement(task, name);
    const bool ok = value == kOSBooleanTrue;
    if (value)
        value->release();
    return ok;
}

}  // namespace baldur_aks
