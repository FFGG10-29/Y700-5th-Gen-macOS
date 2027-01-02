// SPDX-License-Identifier: BSD-2-Clause-Patent
// SMC temperature keys are backed only by the thermal and power drivers.
// No writes or charge-control keys are implemented.
#include "SmcTempProtocol.h"

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/task.h>

namespace {

struct Registry {
    IOService *service;

    bool telemetryValid() const {
        OSObject *flag = service->copyProperty("TelemetryValid");
        const bool valid = flag == kOSBooleanTrue;
        OSSafeReleaseNULL(flag);
        return valid;
    }

    bool number(const char *key, int32_t &value) const {
        OSObject *property = service->copyProperty(key);
        OSNumber *number = OSDynamicCast(OSNumber, property);
        const bool found = number != nullptr;
        // Both producers originate signed 32-bit samples. BaldurPower sign-extends to 64 bits.
        if (number) value = int32_t(number->unsigned32BitValue());
        OSSafeReleaseNULL(property);
        return found;
    }
};

bool readTemperature(const baldursmc::SmcSensor &sensor, int32_t &raw) {
    OSDictionary *matching = IOService::serviceMatching(sensor.battery ? "BaldurPower" : "Sm8750Thermal");
    IOService *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!service) return false;
    Registry registry{service};
    const bool valid = !service->isInactive() && baldursmc::readSensor(registry, sensor, raw);
    service->release();
    return valid;
}

}  // namespace

class BaldurAppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(BaldurAppleSMCClient)
public:
    IOReturn clientClose() override {
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
};
OSDefineMetaClassAndStructors(BaldurAppleSMCClient, IOUserClient)

IOReturn BaldurAppleSMCClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args) return kIOReturnBadArgument;

    baldursmc::SmcEndpointArgs request;
    request.active = !isInactive();
    request.selector = selector;
    request.input = args->structureInput;
    request.inputSize = args->structureInputSize;
    request.output = args->structureOutput;
    request.outputSize = args->structureOutputSize;
    request.scalarInputCount = args->scalarInputCount;
    request.scalarOutputCount = args->scalarOutputCount;
    request.hasInputDescriptor = args->structureInputDescriptor != nullptr;
    request.hasOutputDescriptor = args->structureOutputDescriptor != nullptr;

    const baldursmc::SmcEndpointResult result =
        baldursmc::smcTempEndpointCall(request, readTemperature);
    if (result.status == baldursmc::SmcEndpointStatus::BadArgument) return kIOReturnBadArgument;
    if (result.status == baldursmc::SmcEndpointStatus::Unsupported) return kIOReturnUnsupported;
    args->structureOutputSize = result.outputSize;
    return kIOReturnSuccess;
}

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
public:
    bool start(IOService *provider) override;
    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(AppleSMC, IOService)

bool AppleSMC::start(IOService *provider) {
    // The personality matches the registered SM8850 thermal provider only.
    if (!IOService::start(provider)) return false;
    registerService();
    return true;
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (isInactive()) return kIOReturnNotReady;
    // Type 0 is the libSMC/SMCReader open; type 1 is powerd's client. Reads are
    // unprivileged; all writes and non-whitelisted keys are rejected.
    if (type != 0 && type != 1) return kIOReturnUnsupported;

    BaldurAppleSMCClient *client = OSTypeAlloc(BaldurAppleSMCClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties) ||
        !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}
