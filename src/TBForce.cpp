#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>

#define LOG(fmt, ...) IOLog("TBForce: " fmt "\n", ##__VA_ARGS__)

static bool disabled() {
    uint32_t v;
    return PE_parse_boot_argn("-tbforceoff", &v, sizeof(v));
}

/* Alpine Ridge / Titan Ridge NHI device ids (JHL6340 = 0x15d9). Keep in sync with Info.plist. */
static const uint16_t kNHIIds[] = {0x1575, 0x1577, 0x15bf, 0x15d2, 0x15d9, 0x15e8, 0x15eb};

static bool isNHI(uint16_t vid, uint16_t did) {
    if (vid != 0x8086)
        return false;
    for (unsigned int i = 0; i < sizeof(kNHIIds) / sizeof(kNHIIds[0]); i++)
        if (kNHIIds[i] == did)
            return true;
    return false;
}

/* Evaluate an ACPI object (optionally with one integer argument) and return it as a number. */
static bool evalNum(IOACPIPlatformDevice *acpi, const char *name, uint64_t &out, bool hasArg = false, uint64_t arg = 0) {
    OSObject *res = nullptr;
    IOReturn r;
    if (hasArg) {
        OSObject *params[1] = { OSNumber::withNumber(arg, 32) };
        if (!params[0])
            return false;
        r = acpi->evaluateObject(name, &res, params, 1);
        params[0]->release();
    } else {
        r = acpi->evaluateObject(name, &res);
    }
    OSNumber *n = OSDynamicCast(OSNumber, res);
    bool ok = (r == kIOReturnSuccess) && n;
    if (ok)
        out = n->unsigned64BitValue();
    if (res)
        res->release();
    return ok;
}

/* ---- 1. Force power the controller through the firmware's Intel WMI method ---- */

class TBForcePower : public IOService {
    OSDeclareDefaultStructors(TBForcePower)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
private:
    IOACPIPlatformDevice *fAcpi;
    thread_call_t         fCall;
    char                  fMethod[5];

    static void worker(thread_call_param_t p0, thread_call_param_t p1);
    void run();
    bool findMethod();
    void status(const char *s);
    void num(const char *key, uint64_t v);
    void dumpNVS(uint64_t &tbse);
    IOPCIDevice *findHostPort(uint64_t tbse);
    IOPCIDevice *findNHI();
    bool linkUp(IOPCIDevice *rp);
    void probe(IOPCIDevice *hostPort);
};
OSDefineMetaClassAndStructors(TBForcePower, IOService)

void TBForcePower::status(const char *s) {
    LOG("%s", s);
    OSString *str = OSString::withCString(s);
    if (str) {
        setProperty("TBForceStatus", str);
        str->release();
    }
}

void TBForcePower::num(const char *key, uint64_t v) {
    setProperty(key, v, 64);
}

bool TBForcePower::findMethod() {
    // 86CCFD48-205E-4A77-9C48-2021CBEDE341 (same GUID Linux intel-wmi-thunderbolt uses)
    static const uint8_t guid[16] = {0x48,0xFD,0xCC,0x86,0x5E,0x20,0x77,0x4A,
                                     0x9C,0x48,0x20,0x21,0xCB,0xED,0xE3,0x41};
    OSObject *obj = nullptr;
    if (fAcpi->evaluateObject("_WDG", &obj) != kIOReturnSuccess || !obj)
        return false;
    bool found = false;
    OSData *wdg = OSDynamicCast(OSData, obj);
    if (wdg) {
        const uint8_t *p = static_cast<const uint8_t *>(wdg->getBytesNoCopy());
        // 20 byte entries: guid[16], object_id[2], instances, flags
        for (unsigned int i = 0; p && i + 20 <= wdg->getLength(); i += 20) {
            if (!memcmp(p + i, guid, 16) && (p[i + 19] & 0x02)) {
                fMethod[0] = 'W'; fMethod[1] = 'M';
                fMethod[2] = p[i + 16]; fMethod[3] = p[i + 17];
                fMethod[4] = 0;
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

    fAcpi = OSDynamicCast(IOACPIPlatformDevice, provider);
    fCall = nullptr;
    if (!fAcpi || !findMethod()) {
        IOService::stop(provider);
        return false;   // not the Thunderbolt WMI device
    }

    setProperty("TBForceVersion", "1.0.1");
    setProperty("TBForceWMIMethod", fMethod);
    status("matched Thunderbolt WMI device, worker queued");
    registerService();

    // Do the slow part (power, link training, PCI rescan) off the matching thread.
    fCall = thread_call_allocate(&TBForcePower::worker, this);
    if (!fCall) {
        status("thread_call_allocate failed");
        return true;
    }
    retain();                       // released by worker, or by stop() if it never ran
    thread_call_enter(fCall);
    return true;
}

void TBForcePower::stop(IOService *provider) {
    if (fCall) {
        if (thread_call_cancel_wait(fCall))
            release();              // worker never ran, drop its reference
        thread_call_free(fCall);
        fCall = nullptr;
    }
    IOService::stop(provider);
}

void TBForcePower::worker(thread_call_param_t p0, thread_call_param_t) {
    TBForcePower *self = static_cast<TBForcePower *>(p0);
    self->run();
    self->release();
}

/* The firmware's WMTF -> TBFP -> CGWR(FPAT, FPEN, FPGN, FPLV) only drives the GPIO when FPAT == 1.
 * For any other value it silently does nothing and still returns success, so publish these. */
void TBForcePower::dumpNVS(uint64_t &tbse) {
    static const char *names[] = {"TBTS", "TBSE", "TBS1", "TBMP", "FPAT", "FPEN", "FPGN", "FPLV", "TARS"};
    tbse = 0;
    for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[8] = {'\\', names[i][0], names[i][1], names[i][2], names[i][3], 0};
        char key[16] = {'T','B','F','-', names[i][0], names[i][1], names[i][2], names[i][3], 0};
        uint64_t v = 0;
        if (evalNum(fAcpi, path, v)) {
            num(key, v);
            LOG("%s = 0x%llx", names[i], v);
            if (i == 1)
                tbse = v;
        } else {
            LOG("%s not readable", names[i]);
        }
    }
}

IOPCIDevice *TBForcePower::findHostPort(uint64_t tbse) {
    uint64_t dev = 0, fn = 0;
    if (!tbse ||
        !evalNum(fAcpi, "\\TBTD", dev, true, tbse) ||
        !evalNum(fAcpi, "\\TBTF", fn, true, tbse))
        return nullptr;
    num("TBForceHostDev", dev);
    num("TBForceHostFn", fn);

    OSDictionary *match = serviceMatching("IOPCIDevice");
    if (!match) return nullptr;
    OSIterator *it = getMatchingServices(match);
    match->release();
    if (!it) return nullptr;
    IOPCIDevice *found = nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
        if (d && d->getBusNumber() == 0 && d->getDeviceNumber() == dev && d->getFunctionNumber() == fn) {
            d->retain();
            found = d;
            break;
        }
    }
    it->release();
    return found;
}

IOPCIDevice *TBForcePower::findNHI() {
    OSDictionary *match = serviceMatching("IOPCIDevice");
    if (!match) return nullptr;
    OSIterator *it = getMatchingServices(match);
    match->release();
    if (!it) return nullptr;
    IOPCIDevice *found = nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
        if (d && isNHI(d->configRead16(kIOPCIConfigVendorID), d->configRead16(kIOPCIConfigDeviceID))) {
            d->retain();
            found = d;
            break;
        }
    }
    it->release();
    return found;
}

/* Data Link Layer Link Active (PCIe Link Status bit 13) on the root port. */
bool TBForcePower::linkUp(IOPCIDevice *rp) {
    UInt8 off = 0;
    if (!rp->findPCICapability(kIOPCIPCIExpressCapability, &off) || !off)
        return false;
    uint16_t ls = rp->configRead16((IOByteCount)(off + 0x12));
    return ls != 0xFFFF && (ls & (1u << 13));
}

/* Rescan the host port. If we could not identify it from ACPI, rescan every PCH root port. */
void TBForcePower::probe(IOPCIDevice *hostPort) {
    if (hostPort) {
        LOG("rescanning %s", hostPort->getName());
        IOReturn r = hostPort->requestProbe(kIOPCIProbeOptionNeedsScan);
        num("TBForceProbeResult", (uint32_t)r);
        return;
    }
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
        dev->setProperty("PCIHotplugCapable", kOSBooleanTrue);
        dev->requestProbe(kIOPCIProbeOptionNeedsScan);
    }
    it->release();
}

void TBForcePower::run() {
    uint64_t tbse = 0;
    dumpNVS(tbse);

    IOPCIDevice *host = findHostPort(tbse);
    if (host) {
        LOG("Thunderbolt host port is %s (00:%02x.%x)", host->getName(),
            host->getDeviceNumber(), host->getFunctionNumber());
        uint32_t buses = host->configRead32((IOByteCount)0x18);   // primary/secondary/subordinate bus
        num("TBForceHostBuses", buses);
        // Must be set BEFORE the rescan so IOPCIFamily reserves bus numbers and memory windows.
        host->setProperty("PCIHotplugCapable", kOSBooleanTrue);
        setProperty("TBForceHostPort", host->getName());
    } else {
        LOG("host port not identified from ACPI (TBSE=%llu), will rescan all root ports", tbse);
    }

    // Power the controller on.
    uint8_t on = 1;
    OSObject *args[3] = {
        OSNumber::withNumber(0ULL, 32),     // instance
        OSNumber::withNumber(1ULL, 32),     // method id
        OSData::withBytes(&on, sizeof(on))  // 1 = force power on
    };
    IOReturn ret = kIOReturnNoMemory;
    if (args[0] && args[1] && args[2])
        ret = fAcpi->evaluateObject(fMethod, nullptr, args, 3);
    for (int i = 0; i < 3; i++)
        if (args[i]) args[i]->release();
    LOG("%s force power returned 0x%08x", fMethod, ret);
    setProperty("TBForceResult", ret, 32);
    if (ret != kIOReturnSuccess) {
        status("WMI force power call failed");
        if (host) host->release();
        return;
    }

    // Wait for the PCIe link to train instead of sleeping a fixed time (up to 10 s).
    bool up = false;
    if (host) {
        for (int i = 0; i < 100 && !up; i++) {
            up = linkUp(host);
            if (!up) IOSleep(100);
        }
        setProperty("TBForceLinkUp", up);
        if (!up)
            status("force power ok but PCIe link never came up (GPIO not driven? see TBF-FPAT/FPGN/FPLV)");
    } else {
        IOSleep(3000);
    }

    // Rescan, then give enumeration up to 5 s to produce the NHI. Try the rescan twice.
    IOPCIDevice *nhi = nullptr;
    for (int attempt = 0; attempt < 2 && !nhi; attempt++) {
        probe(host);
        for (int i = 0; i < 50 && !nhi; i++) {
            nhi = findNHI();
            if (!nhi) IOSleep(100);
        }
    }

    if (host) {
        num("TBForceHostBusesAfter", host->configRead32((IOByteCount)0x18));
        host->release();
    }
    if (nhi) {
        setProperty("TBForceNHIFound", true);
        num("TBForceNHIDeviceID", nhi->configRead16(kIOPCIConfigDeviceID));
        status("NHI enumerated");
        nhi->release();
    } else {
        setProperty("TBForceNHIFound", false);
        if (up)
            status("link is up but macOS did not enumerate the NHI (compare TBForceHostBuses vs After)");
    }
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
