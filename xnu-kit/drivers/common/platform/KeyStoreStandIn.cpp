// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Software AppleKeyStore service adapted from UniXNU/AppleKeyStoreState (pins/keystore.lock.toml).
// Provides the device/system keybag (handles 0 and -3) for bluetoothd link keys and one deterministic
// software keybag per user UID (UID >= 500, handles -uid and session alias -2) for secd's Data Protection
// Keychain and applekeystored's user.kb load/unlock lifecycle.
#include "KeyStoreStandInInternal.h"

namespace baldur_aks {

struct ClientRule {
    const char *entitlement;
    const char *requiredAlso;
    bool requireAdmin;
    uint32_t caps;
};

constexpr ClientRule kClientPolicy[] = {
    {"com.apple.keystore.access-keychain-keys", nullptr, false, kCapState | kCapKeys | kCapRefKey},
    {"com.apple.keystore.sik.access", nullptr, false, kCapRefKey},
    {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid", true, kCapState | kCapBags},
    {"com.apple.BluetoothServices", nullptr, true, kCapState},
    {"com.apple.keystore.device", nullptr, false, kCapDevice},
    {"com.apple.keystore.config.set", nullptr, false, kCapConfig},
    {"com.apple.keystore.filevault", nullptr, false, kCapFileVault},
    {"com.apple.keystore.domain.select", nullptr, true, kCapDomainSelect},
    {"com.apple.keystore.info", nullptr, false, kCapInfo},
    {"com.apple.keystore.device.uuid", nullptr, false, kCapBagUuid},
};

}  // namespace baldur_aks

using namespace baldur_aks;

bool AppleKeyStoreUserClient::readsDeviceLock(uint64_t raw) const
{
    int32_t h = 0;
    return normHandle(raw, h) && ((h == kDeviceHandle && fUid >= kMinUserUid) || h == kAnyCallerDeviceHandle);
}

bool AppleKeyStoreUserClient::isDeviceBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) && (h == kDeviceHandle || -static_cast<int64_t>(h) >= kMinUserUid);
}

bool AppleKeyStoreUserClient::deviceBagUser(uint64_t raw, uint32_t &uid)
{
    int32_t h = 0;
    if (!normHandle(raw, h))
        return false;
    if (h == kDeviceHandle)
        return sessionUser(uid);
    uid = static_cast<uint32_t>(-static_cast<int64_t>(h));
    return uid >= kMinUserUid && uid <= 0x7fffffff;
}

bool AppleKeyStoreUserClient::sessionUser(uint32_t &uid)
{
    audit_token_t token;
    vfs_context_t ctx = vfs_context_create(nullptr);
    const bool ok = ctx && !vfs_context_copy_audit_token(ctx, &token);
    if (ctx)
        vfs_context_rele(ctx);
    if (!ok)
        return false;
    uid = token.val[0];
    return uid >= kMinUserUid && uid <= 0x7fffffff;
}

IOReturn AppleKeyStoreUserClient::checkSessionPassword(const uint8_t *password, size_t len, const char *what)
{
    uint32_t uid = 0;
    ShadowHash hash;
    const bool found = sessionUser(uid) && readShadowHash(uid, hash);
    const bool matched = found && passwordMatches(password, len, hash);
    wipe(&hash, sizeof(hash));
    if (!matched)
        IOLog("AppleKeyStore: %s for uid %u refused: %s\n", what, uid,
              found ? "the password does not match" : "no usable password record");
    return matched ? kIOReturnSuccess : kIOReturnNotPermitted;
}

bool AppleKeyStoreUserClient::callerIsPlatformBinary()
{
    proc_t process = current_proc();
    return process && csproc_get_platform_binary(process);
}

IOReturn AppleKeyStoreUserClient::lockDevice(IOExternalMethodArguments *args, bool now) const
{
    if (!hasCap(kCapDevice))
        return kIOReturnNotPermitted;
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    if (!isDeviceBag(args->scalarInput[0]))
        return kAksError;
    fDevice->lock(now, now ? 0 : fGrace->read());
    return kIOReturnSuccess;
}

IOReturn AppleKeyStoreUserClient::unlockDevice(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapDevice))
        return kIOReturnNotPermitted;
    if ((args->scalarInputCount != 3 && args->scalarInputCount != 4) || !args->scalarInput ||
        args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    if (!isDeviceBag(args->scalarInput[0]))
        return kAksError;
    if (args->scalarInputCount == 4 && args->scalarInput[3])
        return kIOReturnNotPermitted;
    const uint64_t len = args->scalarInput[2];
    if (len > kMaxSecretBytes)
        return kIOReturnBadArgument;
    uint8_t secret[kMaxSecretBytes];
    if (len && copyin(static_cast<user_addr_t>(args->scalarInput[1]), secret, static_cast<size_t>(len)) != 0)
        return kIOReturnBadArgument;
    uint32_t uid = 0;
    bool matched = false;
    if (len) {
        ShadowHash hash;
        const bool found = deviceBagUser(args->scalarInput[0], uid) && readShadowHash(uid, hash);
        matched = found && passwordMatches(secret, static_cast<size_t>(len), hash);
        wipe(&hash, sizeof(hash));
        wipe(secret, static_cast<size_t>(len));
        if (!matched) {
            IOLog("AppleKeyStore: device keybag unlock for uid %u refused: %s\n", uid,
                  found ? "the password does not match" : "no usable password record");
            return kIOReturnNotPermitted;
        }
        if (fStore)
            fStore->setUnlocked(static_cast<uint64_t>(-static_cast<int64_t>(uid)), true);
    }
    return fDevice->unlock(matched);
}

IOReturn AppleKeyStoreUserClient::changeDeviceSecret(IOExternalMethodArguments *args) const
{
    if (!hasCap(kCapDevice))
        return kIOReturnNotPermitted;
    if ((args->scalarInputCount != 11 && args->scalarInputCount != 12) || !args->scalarInput ||
        args->scalarOutputCount != 1 || !args->scalarOutput)
        return kIOReturnBadArgument;
    if (!isDeviceBag(args->scalarInput[0]))
        return kAksError;
    const uint64_t oldLen = args->scalarInput[4], newLen = args->scalarInput[6];
    if (!oldLen || !newLen || oldLen > kMaxSecretBytes || newLen > kMaxSecretBytes)
        return kIOReturnBadArgument;
    uint8_t oldSecret[kMaxSecretBytes], newSecret[kMaxSecretBytes];
    IOReturn rc = kIOReturnBadArgument;
    if (copyin(static_cast<user_addr_t>(args->scalarInput[3]), oldSecret, static_cast<size_t>(oldLen)) == 0 &&
        copyin(static_cast<user_addr_t>(args->scalarInput[5]), newSecret, static_cast<size_t>(newLen)) == 0) {
        uint32_t uid = 0;
        ShadowHash hash;
        const bool found = deviceBagUser(args->scalarInput[0], uid) && readShadowHash(uid, hash);
        rc = found && (passwordMatches(newSecret, static_cast<size_t>(newLen), hash) ||
                       passwordMatches(oldSecret, static_cast<size_t>(oldLen), hash))
                 ? kIOReturnSuccess
                 : kIOReturnNotPermitted;
        wipe(&hash, sizeof(hash));
        if (rc != kIOReturnSuccess)
            IOLog("AppleKeyStore: device keybag password change for uid %u refused: %s\n", uid,
                  found ? "neither password matches" : "no usable password record");
    }
    wipe(oldSecret, sizeof(oldSecret));
    wipe(newSecret, sizeof(newSecret));
    if (rc == kIOReturnSuccess)
        args->scalarOutput[0] = 0;
    return rc;
}

IOReturn AppleKeyStoreUserClient::resolveUser(uint64_t raw, bool forCrypto, uint32_t &uidOut, int32_t &canonOut,
                                              bool &unlockedOut) const
{
    int32_t h = 0;
    if (!fStore || !normHandle(raw, h))
        return kAksError;
    if (h == kStagingHandle) {
        if (!hasCap(kCapBags) || forCrypto)
            return kAksError;
        uint32_t uid = 0;
        bool unlocked = false;
        if (!fStore->queryStaging(uid, unlocked))
            return kAksError;
        uidOut = uid;
        canonOut = kStagingHandle;
        unlockedOut = unlocked;
        return kIOReturnSuccess;
    }
    if (h == kSessionHandle) {
        if (!hasCap(kCapKeys) || fUid < kMinUserUid)
            return kAksError;
        bool unlocked = false;
        if (!fStore->queryUser(fUid, false, unlocked))
            return kAksError;
        uidOut = fUid;
        canonOut = -static_cast<int32_t>(fUid);
        unlockedOut = unlocked;
        return kIOReturnSuccess;
    }
    if (h < -3) {
        int64_t neg = -static_cast<int64_t>(h);
        if (neg < kMinUserUid || neg > 0x7fffffffLL)
            return kAksNotFound;
        uint32_t uid = static_cast<uint32_t>(neg);
        if (hasCap(kCapBags) && !forCrypto) {
            bool unlocked = false;
            if (!fStore->queryUser(uid, true, unlocked))
                return kAksNotFound;
            uidOut = uid;
            canonOut = h;
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        if (hasCap(kCapKeys) && fUid >= kMinUserUid && uid == fUid) {
            bool unlocked = false;
            if (!fStore->queryUser(uid, false, unlocked))
                return kAksError;
            uidOut = uid;
            canonOut = h;
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        return kAksNotFound;
    }
    return kAksError;
}

bool AppleKeyStoreUserClient::resolveCryptoKey(uint64_t handle, uint64_t keyclass,
                                               uint8_t key[SHA256_DIGEST_LENGTH]) const
{
    int32_t h = 0;
    if (isSystemBag(handle) || (normHandle(handle, h) && h == kAnyCallerDeviceHandle))
        return deviceKey(key);
    uint32_t uid = 0;
    int32_t canon = 0;
    bool unlocked = false;
    return resolveUser(handle, true, uid, canon, unlocked) == kIOReturnSuccess && unlocked &&
           userClassKey(uid, static_cast<uint32_t>(keyclass), key);
}

IOReturn AppleKeyStoreUserClient::wrapKey(IOExternalMethodArguments *args) const
{
    if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
        return kIOReturnBadArgument;
    uint8_t plain[kMaxKeyBytes], key[SHA256_DIGEST_LENGTH], blob[kTagBytes + kMaxKeyBytes];
    size_t n = 0;
    IOReturn rc = readInput(args, plain, sizeof(plain), n);
    if (rc != kIOReturnSuccess)
        return rc;
    if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key)) {
        wipe(plain, sizeof(plain));
        return kAksError;
    }
    wrapTag(key, plain, n, blob);
    wrapStream(key, blob, plain, blob + kTagBytes, n);
    wipe(key, sizeof(key));
    wipe(plain, sizeof(plain));
    rc = writeOutput(args, blob, kTagBytes + n);
    wipe(blob, sizeof(blob));
    if (rc == kIOReturnSuccess)
        args->scalarOutput[0] = args->scalarInput[1];
    return rc;
}

IOReturn AppleKeyStoreUserClient::unwrapKey(IOExternalMethodArguments *args) const
{
    if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    uint8_t blob[kTagBytes + kMaxKeyBytes], plain[kMaxKeyBytes], key[SHA256_DIGEST_LENGTH], tag[kTagBytes];
    size_t n = 0;
    IOReturn rc = readInput(args, blob, sizeof(blob), n);
    if (rc != kIOReturnSuccess)
        return rc;
    if (n <= kTagBytes) {
        wipe(blob, sizeof(blob));
        return kIOReturnBadArgument;
    }
    if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key)) {
        wipe(blob, sizeof(blob));
        return kAksError;
    }
    n -= kTagBytes;
    wrapStream(key, blob, blob + kTagBytes, plain, n);
    wrapTag(key, plain, n, tag);
    uint8_t diff = 0;
    for (size_t i = 0; i < kTagBytes; ++i)
        diff |= static_cast<uint8_t>(tag[i] ^ blob[i]);
    rc = diff ? kAksError : writeOutput(args, plain, n);
    wipe(key, sizeof(key));
    wipe(plain, sizeof(plain));
    wipe(blob, sizeof(blob));
    return rc;
}

IOReturn AppleKeyStoreUserClient::bagUuid(IOExternalMethodArguments *args) const
{
    if (args->scalarInputCount != 1 || !args->scalarInput)
        return kIOReturnBadArgument;
    if (!isSystemBag(args->scalarInput[0])) {
        uint32_t uid = 0;
        int32_t canon = 0;
        bool unlocked = false;
        if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
            return kAksError;
        uint8_t uuid[16];
        if (!userBagUuid(uid, uuid))
            return kAksError;
        args->scalarOutputCount = 0;
        IOReturn rc = writeOutput(args, uuid, sizeof(uuid));
        wipe(uuid, sizeof(uuid));
        return rc;
    }
    uint8_t key[SHA256_DIGEST_LENGTH], digest[SHA256_DIGEST_LENGTH];
    if (!deviceKey(key))
        return kAksError;
    const uint8_t label = 'U';
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
    SHA256_Update(&ctx, &label, 1);
    SHA256_Final(digest, &ctx);
    wipe(key, sizeof(key));
    args->scalarOutputCount = 0;
    IOReturn rc = writeOutput(args, digest, 16);
    wipe(digest, sizeof(digest));
    return rc;
}

IOReturn AppleKeyStoreUserClient::configBag(uint64_t handle) const
{
    if (!fStore)
        return kAksError;
    if (isSystemBag(handle))
        return kIOReturnSuccess;
    uint32_t uid = 0;
    int32_t canon = 0;
    bool unlocked = false;
    return resolveUser(handle, false, uid, canon, unlocked);
}

IOReturn AppleKeyStoreUserClient::setConfiguration(IOExternalMethodArguments *args) const
{
    if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    IOReturn rc = configBag(args->scalarInput[0]);
    if (rc != kIOReturnSuccess)
        return rc;
    const uint64_t len = args->scalarInput[2];
    if (!len || len > kMaxConfigBytes)
        return kIOReturnBadArgument;
    uint8_t der[kMaxConfigBytes];
    if (copyin(static_cast<user_addr_t>(args->scalarInput[1]), der, static_cast<size_t>(len)) != 0)
        return kIOReturnBadArgument;
    ConfigChange change;
    const bool parsed = parseConfigChange(der, static_cast<size_t>(len), change);
    rc = kIOReturnSuccess;
    if (!parsed || !change.hasGracePeriod || change.gracePeriod < 0 || change.gracePeriod > kMaxGracePeriod)
        rc = kIOReturnBadArgument;
    else if (change.hasOther || (!change.hasCredential && !hasCap(kCapConfig)))
        rc = kIOReturnNotPermitted;
    else if (change.passcode)
        rc = checkSessionPassword(change.passcode, change.passcodeLen, "grace period change");
    else if (change.hasCredential && !hasCap(kCapConfig) && !callerIsPlatformBinary())
        rc = kIOReturnNotPermitted;
    wipe(der, sizeof(der));
    if (rc != kIOReturnSuccess)
        return rc;
    return fGrace->write(change.gracePeriod) ? kIOReturnSuccess : kAksError;
}

IOReturn AppleKeyStoreUserClient::getConfiguration(IOExternalMethodArguments *args) const
{
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    IOReturn rc = configBag(args->scalarInput[0]);
    if (rc != kIOReturnSuccess)
        return rc;
    const DerEntry entries[] = {{"cf", kConfigFlagGracePeriodSet}, {"gp", fGrace->read()}};
    uint8_t der[32];
    size_t n = encodeDerDict(entries, der, sizeof(der));
    return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
}

IOReturn AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                 IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args)
        return kAksError;
    switch (selector) {
    case 0: case 26: case 27: case 55: case 101: case 102:
        args->scalarOutputCount = 0;
        return kIOReturnSuccess;
    case kSelSystemCapability:
        if (args->scalarInputCount != 0 || args->structureInputSize != 0 || args->structureInputDescriptor)
            return kIOReturnBadArgument;
        args->scalarOutputCount = 0;
        args->structureOutputSize = 0;
        args->structureOutputDescriptorSize = 0;
        return kIOReturnSuccess;
    case kSelLockDevice:
        return lockDevice(args, false);
    case kSelLockDeviceNow:
        return lockDevice(args, true);
    case kSelUnlockDevice:
        return unlockDevice(args);
    case kSelChangeSecret:
        return changeDeviceSecret(args);
    case kSelCreateBag: {
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount > 7 || !args->scalarOutput || args->scalarOutputCount != 1)
            return kIOReturnBadArgument;
        int32_t handle = 0;
        IOReturn rc = fStore ? fStore->createBag(handle) : kAksError;
        if (rc == kIOReturnSuccess)
            args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
        return rc;
    }
    case kSelSaveBag: {
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        uint8_t blob[kUserBlobBytes];
        IOReturn rc = fStore ? fStore->saveBag(args->scalarInput[0], blob) : kAksError;
        if (rc == kIOReturnSuccess)
            rc = writeOutput(args, blob, sizeof(blob));
        wipe(blob, sizeof(blob));
        return rc;
    }
    case kSelUnloadBag:
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        return fStore ? fStore->unloadBag(args->scalarInput[0]) : kAksError;
    case kSelSetSystem:
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount < 2 || args->scalarInputCount > 5 || !args->scalarInput ||
            args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        return fStore ? fStore->setSystem(args->scalarInput[0], args->scalarInput[1], fUid) : kAksError;
    case kSelLoadBag: {
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 0 || !args->scalarOutput || args->scalarOutputCount != 1)
            return kIOReturnBadArgument;
        uint8_t blob[kUserBlobBytes];
        size_t n = 0;
        IOReturn rc = readInput(args, blob, sizeof(blob), n);
        if (rc != kIOReturnSuccess)
            return rc;
        int32_t handle = 0;
        rc = fStore ? fStore->loadBag(blob, n, handle) : kAksError;
        wipe(blob, sizeof(blob));
        if (rc == kIOReturnSuccess)
            args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
        return rc;
    }
    case kSelUnlockBag:
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount < 1 || args->scalarInputCount > 5 || !args->scalarInput ||
            args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        return fStore ? fStore->setUnlocked(args->scalarInput[0], true) : kAksError;
    case kSelLockBag:
        if (!hasCap(kCapBags))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        return fStore ? fStore->setUnlocked(args->scalarInput[0], false) : kAksError;
    case kSelCacheFlow: {
        if (!hasCap(kCapState))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount > 0) {
            if (!args->scalarInput)
                return kAksError;
            uint32_t uid = 0;
            int32_t canon = 0;
            bool unlocked = false;
            if (!isSystemBag(args->scalarInput[0]) &&
                resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                return kAksError;
        }
        args->scalarOutputCount = 0;
        return kIOReturnSuccess;
    }
    case kSelGetSystem: {
        if (!hasCap(kCapState))
            return kIOReturnNotPermitted;
        if (args->scalarOutputCount < 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        if (args->scalarInputCount == 0) {
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            return kIOReturnSuccess;
        }
        if (args->scalarInputCount != 1 || !args->scalarInput)
            return kIOReturnBadArgument;
        int32_t req = 0;
        if (!normHandle(args->scalarInput[0], req))
            return kAksError;
        if (req == 0 || (req == -3 && fUid == 0)) {
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            return kIOReturnSuccess;
        }
        uint32_t targetUid = 0;
        if (req == -3 && fUid >= kMinUserUid)
            targetUid = fUid;
        else if (req >= static_cast<int32_t>(kMinUserUid))
            targetUid = static_cast<uint32_t>(req);
        else
            return kAksError;
        bool unlocked = false;
        bool ok = false;
        if (hasCap(kCapBags))
            ok = fStore && fStore->queryUser(targetUid, true, unlocked);
        else if (hasCap(kCapKeys) && fUid >= kMinUserUid && targetUid == fUid)
            ok = fStore && fStore->queryUser(targetUid, false, unlocked);
        if (!ok)
            return kAksNotFound;
        args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(-static_cast<int32_t>(targetUid)));
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }
    case kSelLockState: {
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        if (readsDeviceLock(args->scalarInput[0])) {
            const DeviceLock::State s = fDevice->state();
            args->scalarOutput[0] = (s.locked ? kLockedState : 0) | (s.beenUnlocked ? kUnlockedSinceBoot : 0);
            return kIOReturnSuccess;
        }
        if (isSystemBag(args->scalarInput[0])) {
            args->scalarOutput[0] = kUnlockedSinceBoot;
            return kIOReturnSuccess;
        }
        uint32_t uid = 0;
        int32_t canon = 0;
        bool unlocked = false;
        if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
            return kAksError;
        args->scalarOutput[0] = unlocked ? kUnlockedSinceBoot : kLockedState;
        return kIOReturnSuccess;
    }
    case kSelDeviceState:
    case kSelExtendedDeviceState:
    case kSelInternalState: {
        if (selector == kSelInternalState) {
            if (!hasCap(kCapInfo))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
        } else if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) {
            return kIOReturnBadArgument;
        }
        int64_t ss = kStateFlags, sls = kUnlockedState, bh = 0;
        if (args->scalarInputCount == 1) {
            if (!args->scalarInput)
                return kAksError;
            if (readsDeviceLock(args->scalarInput[0])) {
                const DeviceLock::State s = fDevice->state();
                ss = s.beenUnlocked ? kStateFlags : 0;
                sls = s.locked ? kLockedState : s.locking ? kLockingState : kUnlockedState;
            } else if (!isSystemBag(args->scalarInput[0])) {
                uint32_t uid = 0;
                int32_t canon = 0;
                bool unlocked = false;
                IOReturn rc = resolveUser(args->scalarInput[0], false, uid, canon, unlocked);
                if (rc != kIOReturnSuccess)
                    return rc;
                sls = unlocked ? kUnlockedState : kLockedState;
                bh = canon;
            }
        }
        uint8_t der[160];
        size_t n = encodeDeviceState(der, sizeof(der), ss, sls, bh);
        return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
    }
    case kSelWrapKey:
        return hasCap(kCapKeys) ? wrapKey(args) : kIOReturnNotPermitted;
    case kSelUnwrapKey:
        return hasCap(kCapKeys) ? unwrapKey(args) : kIOReturnNotPermitted;
    case kSelBagUuid:
        return (hasCap(kCapState) || hasCap(kCapBagUuid)) ? bagUuid(args) : kIOReturnNotPermitted;
    case kSelSetConfig:
        return setConfiguration(args);
    case kSelGetConfig:
        return getConfiguration(args);
    case kSelFvNewVek:
        return fvNewVek(args);
    case kSelFvVerify:
        return fvVerify(args);
    case kSelFvNewKek:
        return fvNewKek(args);
    case kSelFvRewrap:
        return fvRewrap(args);
    case kSelFvGetSize:
        return fvGetSize(args);
    case kSelFvSetProtection:
        return fvSetProtection(args);
    case kSelFvGetBlobState:
        return fvGetBlobState(args);
    case kSelGeneration: {
        if (!hasCap(kCapState))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
            return kIOReturnBadArgument;
        if (!isSystemBag(args->scalarInput[0])) {
            uint32_t uid = 0;
            int32_t canon = 0;
            bool unlocked = false;
            if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                return kAksError;
        }
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    }
    case kSelRefKey:
        return refKeyOp(args);
    default:
        return kAksError;
    }
}

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    UserBagStore fStore;
    DeviceLock fDevice;
    GracePeriodStore fGrace;
    InstallationSecret fSecret;

    void destroy()
    {
        fStore.destroy();
        fDevice.destroy();
        fGrace.destroy();
        fSecret.destroy();
    }

    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
    {
        if (out)
            *out = nullptr;
        if (!out || !task)
            return kIOReturnNotReady;
        const bool isAdmin =
            IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        uint32_t caps = 0;
        for (const ClientRule &rule : kClientPolicy) {
            if (rule.requireAdmin && !isAdmin)
                continue;
            if (!hasEntitlement(task, rule.entitlement))
                continue;
            if (rule.requiredAlso && !hasEntitlement(task, rule.requiredAlso))
                continue;
            caps |= rule.caps;
        }
        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client)
            return kIOReturnNoMemory;
        client->configure(&fStore, &fDevice, &fGrace, &fSecret, caps, static_cast<uint32_t>(kauth_getuid()));
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *out = client;
        return kIOReturnSuccess;
    }

public:
    bool init(OSDictionary *dictionary = nullptr) override
    {
        if (!IOService::init(dictionary))
            return false;
        if (!fStore.init() || !fDevice.init(this) || !fGrace.init() || !fSecret.init()) {
            destroy();
            return false;
        }
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!IOService::start(provider))
            return false;
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) || !setProperty("KeyOperationsAvailable", true)) {
            IOService::stop(provider);
            return false;
        }
        registerService();
        return true;
    }

    void free() override
    {
        destroy();
        IOService::free();
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
    {
        return open(t, s, type, p, out);
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
    {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)

#ifdef BALDUR_HOST_TEST
#include "KeyStoreCrypto.cpp"
#include "KeyStoreFileVault.cpp"
#include "KeyStoreRefKey.cpp"
#endif
