#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>

#define LOG(fmt, ...) IOLog("TBForce: " fmt "\n", ##__VA_ARGS__)

static bool disabled() {
    uint32_t v;
    return PE_parse_boot_argn("-tbforceoff", &v, sizeof(v));
}

/* ---- 1. Force power the controller through the firmware's Intel WMI method ---- */

class TBForcePower : public IOService {
    OSDeclareDefaultStructors(TBForcePower)
public:
    bool start(IOService *provider) override;
private:
    bool findMethod(IOACPIPlatformDevice *acpi, char *method);
    void rescanRootPorts();
};
OSDefineMetaClassAndStructors(TBForcePower, IOService)

bool TBForcePower::findMethod(IOACPIPlatformDevice *acpi, char *method) {
    // 86CCFD48-205E-4A77-9C48-2021CBEDE341 (same GUID Linux intel-wmi-thunderbolt uses)
    static const uint8_t guid[16] = {0x48,0xFD,0xCC,0x86,0x5E,0x20,0x77,0x4A,
                                     0x9C,0x48,0x20,0x21,0xCB,0xED,0xE3,0x41};
    OSObject *obj = nullptr;
    if (acpi->evaluateObject("_WDG", &obj) != kIOReturnSuccess || !obj)
        return false;
    bool found = false;
    OSData *wdg = OSDynamicCast(OSData, obj);
    if (wdg) {
        const uint8_t *p = static_cast<const uint8_t *>(wdg->getBytesNoCopy());
        // 20 byte entries: guid[16], object_id[2], instances, flags
        for (unsigned int i = 0; p && i + 20 <= wdg->getLength(); i += 20) {
            if (!memcmp(p + i, guid, 16) && (p[i + 19] & 0x02)) {
                method[0] = 'W'; method[1] = 'M';
                method[2] = p[i + 16]; method[3] = p[i + 17];
                method[4] = 0;
                found = true;
                break;
            }
        }
    }
    obj->release();
    return found;
}

bool TBForcePower::start(IOService *provider) {
    if (disabled() || !IOService::start(provider))
        return false;
    IOACPIPlatformDevice *acpi = OSDynamicCast(IOACPIPlatformDevice, provider);
    char method[5];
    if (!acpi || !findMethod(acpi, method))
        return false;   // not the Thunderbolt WMI device

    uint8_t on = 1;
    OSObject *args[3] = {
        OSNumber::withNumber(0ULL, 32),     // instance
        OSNumber::withNumber(1ULL, 32),     // method id
        OSData::withBytes(&on, sizeof(on))  // 1 = force power on
    };
    IOReturn ret = kIOReturnNoMemory;
    if (args[0] && args[1] && args[2])
        ret = acpi->evaluateObject(method, nullptr, args, 3);
    for (int i = 0; i < 3; i++)
        if (args[i]) args[i]->release();

    LOG("%s force power returned 0x%08x", method, ret);
    setProperty("TBForceResult", ret, 32);
    if (ret == kIOReturnSuccess) {
        IOSleep(3000);
        rescanRootPorts();
    }
    registerService();
    return true;
}

void TBForcePower::rescanRootPorts() {
    OSDictionary *match = serviceMatching("IOPCIDevice");
    if (!match) return;
    OSIterator *it = getMatchingServices(match);
    match->release();
    if (!it) return;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
        if (!dev || dev->configRead16(kIOPCIConfigVendorID) != 0x8086 ||
            (dev->configRead32(kIOPCIConfigRevisionID) >> 16) != 0x0604)
            continue;
        IOService *bridge = dev->getProvider();
        if (bridge && OSDynamicCast(IOPCIDevice, bridge->getProvider()))
            continue;   // only root ports
        LOG("rescanning %s", dev->getName());
        dev->requestProbe(kIOPCIProbeOptionNeedsScan | kIOPCIProbeOptionDone);
    }
    it->release();
}

/* ---- 2. Tag the NHI (matched by device id) before AppleThunderboltNHI starts ---- */

class TBForceTag : public IOService {
    OSDeclareDefaultStructors(TBForceTag)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
};
OSDefineMetaClassAndStructors(TBForceTag, IOService)

static void setData(IORegistryEntry *e, const char *key, const void *bytes, unsigned int len) {
    OSData *d = OSData::withBytes(bytes, len);
    if (d) {
        e->setProperty(key, d);
        d->release();
    }
}

IOService *TBForceTag::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *nhi = OSDynamicCast(IOPCIDevice, provider);
    if (!nhi || disabled())
        return nullptr;

    // ThunderboltConfig and linkDetails as used by the Alpine Ridge (JHL6340) SSDT
    static const uint8_t config[32] = {
        0x00,0x02,0x1C,0x00,0x02,0x00,0x05,0x03, 0x01,0x00,0x04,0x00,0x05,0x03,0x02,0x00,
        0x03,0x00,0x05,0x03,0x01,0x00,0x00,0x00, 0x03,0x03,0x02,0x00,0x01,0x00,0x02,0x00};
    static const uint8_t link[8] = {0x08,0,0,0,0x03,0,0,0};
    static const uint8_t builtin = 0;
    static const char type[]  = "Thunderbolt 3 Controller";
    static const char model[] = "Alpine Ridge Thunderbolt 3 NHI";

    setData(nhi, "ThunderboltConfig", config, sizeof(config));
    setData(nhi, "linkDetails", link, sizeof(link));
    setData(nhi, "built-in", &builtin, sizeof(builtin));
    setData(nhi, "device_type", type, sizeof(type));
    setData(nhi, "model", model, sizeof(model));
    nhi->setProperty("power-save", 1ULL, 32);

    for (IORegistryEntry *e = nhi->getParentEntry(gIOServicePlane); e;
         e = e->getParentEntry(gIOServicePlane))
        if (OSDynamicCast(IOPCIDevice, e))
            e->setProperty("PCIHotplugCapable", kOSBooleanTrue);

    LOG("tagged NHI device id 0x%04x", nhi->configRead16(kIOPCIConfigDeviceID));
    return nullptr;     // never claim the device, Apple's driver takes it
}
