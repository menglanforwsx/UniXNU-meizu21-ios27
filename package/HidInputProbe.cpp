// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) IOHIDFamily probe: publishes NativeHidInput (Goodix Berlin-D
// 10-point multitouch digitizer) and FuxiHidButtons (SPMI Power / Vol+ / Vol- keys) for
// iOS 27.0.1 (24A446) backboardd.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSUnserialize.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>
#include "ShengQrtr.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" void fuxi_hid_buttons_static_init(void) __asm__("__GLOBAL__sub_I_FuxiHidButtons.cpp");
extern "C" void fuxi_spu_client_static_init(void) __asm__("__GLOBAL__sub_I_FuxiSpuClient.cpp");
extern "C" void qcom_qsh_hid_static_init(void) __asm__("__GLOBAL__sub_I_QcomQshHidService.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" IOService *fuxi_hid_buttons_allocate(void);
extern "C" IOService *qcom_qsh_sensor_device_allocate(int kind);
extern "C" IOService *qcom_qsh_als_hid_allocate(void);
extern "C" void qcom_qsh_stamp_proximity_driver(IOService *proxDevice);
extern "C" uint32_t sns_hid_personalities(uint32_t mask, char *out, uint32_t capacity);
extern "C" void fuxi_sensors_start(void);
extern "C" void meizu_buttons_probe(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" volatile int32_t native_qrtr_stats[16];

// Pure-kernel QRTR bridge exported for drivers/QcomQshSensors/fuxi_sensors.c.
extern "C" {
typedef struct QcomQshQrtrPort QcomQshQrtrPort;
typedef void (*QcomQshQrtrReceive)(void *context, uint32_t node, uint32_t from_port, const uint8_t *data, uint32_t length);
typedef void (*QcomQshQrtrServerNotify)(void *context);

QcomQshQrtrPort *qcom_qsh_qrtr_open_client(QcomQshQrtrReceive receive, void *context) {
    return reinterpret_cast<QcomQshQrtrPort *>(sheng_qrtr_open_client(receive, context));
}
uint32_t qcom_qsh_qrtr_port_number(const QcomQshQrtrPort *port) {
    return sheng_qrtr_port_number(reinterpret_cast<const ShengQrtrPort *>(port));
}
int qcom_qsh_qrtr_send(QcomQshQrtrPort *port, uint32_t node, uint32_t dst_port, const void *data, uint32_t length) {
    return sheng_qrtr_send(reinterpret_cast<ShengQrtrPort *>(port), node, dst_port, data, length);
}
int qcom_qsh_qrtr_find_service(uint32_t service, uint32_t *node, uint32_t *port, uint32_t *instance, uint32_t *generation) {
    return sheng_qrtr_find_service(service, node, port, instance, generation);
}
int qcom_qsh_qrtr_watch(QcomQshQrtrServerNotify notify, void *context) {
    return sheng_qrtr_watch(notify, context);
}
}

static void qshSensorsStartThread(void *, wait_result_t) {
    for (unsigned i = 0; i < 600u && __atomic_load_n(&native_qrtr_stats[0], __ATOMIC_ACQUIRE) < 1; ++i) {
        IOSleep(100);
    }
    if (__atomic_load_n(&native_qrtr_stats[0], __ATOMIC_ACQUIRE) >= 1) {
        fuxi_sensors_start();
    } else {
        printf("meizu21-hid: QSH sensors skipped (QRTR link not ready)\n");
    }
    thread_terminate(current_thread());
}

extern "C" {
volatile uint32_t native_hid_stage, native_hid_resource_found;
volatile int native_hid_load_status = -1;
volatile int native_hid_matching_load_status = -1;
volatile uint32_t native_hid_class_sizes[5];
volatile int native_hid_input_meta_status = -1;
volatile uint64_t native_hid_input_object;
volatile uint32_t native_hid_input_events[8];
volatile int native_hid_input_results[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
volatile uint32_t native_hid_input_command;

bool native_hid_input_requested(void) {
    if (native_hid_input_command != 1u) return false;
    native_hid_input_command = 0;
    return true;
}

static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver")) { found = entry; found->retain(); break; }
        if ((found = findEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}

static bool hasDigitizerPair(IORegistryEntry *driver) {
    OSObject *pageValue = driver->copyProperty("PrimaryUsagePage");
    OSObject *usageValue = driver->copyProperty("PrimaryUsage");
    OSNumber *page = OSDynamicCast(OSNumber, pageValue);
    OSNumber *usage = OSDynamicCast(OSNumber, usageValue);
    bool paired = page && usage && page->unsigned32BitValue() == 0x0du && usage->unsigned32BitValue() == 4u;
    OSSafeReleaseNULL(usageValue);
    OSSafeReleaseNULL(pageValue);
    return paired;
}

static void publishDigitizer(IORegistryEntry *driver) {
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
    driver->setProperty("PrimaryUsage", (unsigned long long)4, 32);
    if (IORegistryEntry *iface = driver->copyParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
        iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        iface->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
        iface->setProperty("PrimaryUsage", (unsigned long long)4, 32);
        iface->release();
    }
}

static void digitizerPairGuard(void *context, wait_result_t) {
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned stopAt = 180000;
    for (unsigned ms = 0; ms < stopAt; ms += 2) {
        if (IORegistryEntry *driver = findEventDriver(device, 4)) {
            if (device->getProperty("Built-In") && !hasDigitizerPair(driver)) {
                publishDigitizer(driver);
                printf("meizu21-hid: digitizer (0x0d,4) published on %s at +%u ms\n",
                       driver->getMetaClass()->getClassName(), ms);
            }
            IOService *service = OSDynamicCast(IOService, driver);
            if (stopAt == 180000 && service && (service->getState() & kIOServiceRegisteredState) && ms + 10000 < stopAt) {
                stopAt = ms + 10000;
            }
            driver->release();
        }
        IOSleep(2);
    }
    device->release();
    thread_terminate(current_thread());
}

void native_hid_live_checkpoint(IOService *device) {
    if (IORegistryEntry *driver = findEventDriver(device, 4)) {
        static IORegistryEntry *publishedFor;
        if (device->getProperty("Built-In") && (publishedFor != driver || !hasDigitizerPair(driver))) {
            publishedFor = driver;
            publishDigitizer(driver);
        }
        driver->release();
    }
}

void native_hid_input_observed(unsigned event, int result) {
    if (event < 8u) {
        native_hid_input_events[event] = native_hid_input_events[event] + 1;
        native_hid_input_results[event] = result;
    }
}

void native_hid_input_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof(enabled)) || enabled != 1u) return;
    if (native_hid_stage) return;
    native_hid_stage = 1;
    meizu_buttons_probe();
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (!native_hid_load_status) {
        native_hid_matching_load_status = OSKext::loadKextWithIdentifier(
            "com.apple.iokit.IOHIDEventDriver", true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    }
    native_hid_stage = 2;
    const char *names[] = {"IOHIDUserDevice", "IOHIDEventDriver", "IOHIDEventService", "IOHIDResourceDeviceUserClient", "IOHIDDevice"};
    for (unsigned i = 0; i < 5u; ++i) {
        const OSSymbol *name = OSSymbol::withCString(names[i]);
        const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        if (meta) native_hid_class_sizes[i] = meta->getClassSize();
        OSSafeReleaseNULL(name);
    }
    bool started = false, btnStarted = false;
    int btnMetaStatus = -1;
    if (native_hid_load_status == 0) {
        if (native_hid_class_sizes[2] == 0xc8) {
            if (void *btnHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name)) {
                fuxi_hid_buttons_static_init();
                btnMetaStatus = OSMetaClass::postModLoad(btnHandle);
                if (!btnMetaStatus) {
                    IOService *platform = IOService::getPlatform();
                    IOService *buttons = fuxi_hid_buttons_allocate();
                    bool ok = buttons && buttons->metaCast("IOHIDEventService") && buttons->init() &&
                              platform && buttons->attach(platform);
                    btnStarted = ok && buttons->start(platform);
                    if (!btnStarted && buttons) {
                        if (ok) buttons->detach(platform);
                        OSSafeReleaseNULL(buttons);
                    }
                }
            }
        }
        OSDictionary *match = IOService::serviceMatching("IOHIDResource");
        IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
        native_hid_resource_found = resource != nullptr;
        unsigned sendHome = 0;
        PE_parse_boot_argn("offline-hid-home", &sendHome, sizeof(sendHome));
        if (resource && sendHome == 1u && native_hid_class_sizes[4] == 208u) {
            if (void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name)) {
                unsigned sensorsEn = 0, adsp = 0;
                if (!PE_parse_boot_argn("sensors", &sensorsEn, sizeof(sensorsEn))) {
                    PE_parse_boot_argn("adsp", &adsp, sizeof(adsp));
                    sensorsEn = (adsp == 2u) ? 1u : 0u;
                }
                const bool qshReady = (sensorsEn != 0u) && (native_hid_class_sizes[2] == 0xc8);
                native_hid_static_init();
                fuxi_spu_client_static_init();
                if (qshReady) qcom_qsh_hid_static_init();
                native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
                if (!native_hid_input_meta_status) {
                    IOService *device = native_hid_input_allocate();
                    native_hid_input_object = reinterpret_cast<uintptr_t>(device);
                    bool valid = device && device->metaCast("IOHIDDevice") && device->init();
                    native_hid_input_observed(0, valid ? 0 : kIOReturnError);
                    bool attached = valid && device->attach(resource);
                    native_hid_input_observed(1, attached ? 0 : kIOReturnError);
                    started = attached && device->start(resource);
                    if (!started) {
                        native_hid_input_observed(7, kIOReturnError);
                        if (attached) device->detach(resource);
                        OSSafeReleaseNULL(device);
                        native_hid_input_object = 0;
                    } else {
                        device->retain();
                        thread_t guard = nullptr;
                        if (kernel_thread_start(digitizerPairGuard, device, &guard) == KERN_SUCCESS) {
                            thread_deallocate(guard);
                        } else {
                            device->release();
                        }
                    }
                    if (qshReady) {
                        if (char *xml = static_cast<char *>(IOMallocData(16384))) {
                            OSString *err = nullptr;
                            OSObject *o = sns_hid_personalities(0xd7u, xml, 16384) ? OSUnserializeXML(xml, &err) : nullptr;
                            OSArray *a = OSDynamicCast(OSArray, o);
                            const bool added = a && gIOCatalogue->addDrivers(a, true);
                            printf("meizu21-hid: sensor personalities %u added %d\n",
                                   a ? a->getCount() : 0, added ? 1 : 0);
                            OSSafeReleaseNULL(o);
                            OSSafeReleaseNULL(err);
                            IOFreeData(xml, 16384);
                        }
                        IOService *proxNode = nullptr;
                        static const int kSensorKinds[] = {0, 1, 2, 4, 6, 7};
                        unsigned sensorsUp = 0;
                        for (int kind : kSensorKinds) {
                            IOService *s = qcom_qsh_sensor_device_allocate(kind);
                            bool ok = s && s->metaCast("IOHIDDevice") && s->init() && s->attach(resource) && s->start(resource);
                            if (ok) {
                                sensorsUp |= 1u << kind;
                                if (kind == 4) proxNode = s;
                            } else if (s) {
                                s->detach(resource);
                                OSSafeReleaseNULL(s);
                            }
                        }
                        IOService *platform = IOService::getPlatform();
                        IOService *als = qcom_qsh_als_hid_allocate();
                        bool alsOk = als && als->metaCast("IOHIDEventService") && als->init() &&
                                     platform && als->attach(platform) && als->start(platform);
                        if (alsOk) {
                            sensorsUp |= 1u << 3;
                        } else if (als) {
                            if (platform) als->detach(platform);
                            OSSafeReleaseNULL(als);
                        }
                        if (proxNode) qcom_qsh_stamp_proximity_driver(proxNode);
                        printf("meizu21-hid: QSH sensor services %#x (als=%u)\n", sensorsUp, alsOk ? 1u : 0u);
                        thread_t sth = nullptr;
                        if (kernel_thread_start(qshSensorsStartThread, nullptr, &sth) == KERN_SUCCESS) {
                            thread_deallocate(sth);
                        }
                    }
                }
            }
        }
        OSSafeReleaseNULL(resource);
        OSSafeReleaseNULL(match);
    }
    native_hid_stage = 3;
    printf("meizu21-hid: load=%d evt=%d res=%u devSize=%u evtSvcSize=%u meta=%d started=%u btnMeta=%d btnStarted=%u\n",
           native_hid_load_status, native_hid_matching_load_status, native_hid_resource_found,
           native_hid_class_sizes[4], native_hid_class_sizes[2], native_hid_input_meta_status,
           started ? 1u : 0u, btnMetaStatus, btnStarted ? 1u : 0u);
}

int fuxi_sensors_hid_node(const char *name) {
    if (!name || !name[0]) return -1;
    IORegistryEntry *product = IORegistryEntry::fromPath("/product", gIODTPlane);
    if (!product) return -1;
    if (IORegistryEntry *existing = product->childFromPath(name, gIODTPlane)) {
        existing->release();
        product->release();
        return 0;
    }
    IORegistryEntry *node = OSTypeAlloc(IORegistryEntry);
    if (!node) {
        product->release();
        return -1;
    }
    if (!node->init()) {
        node->release();
        product->release();
        return -1;
    }
    node->setName(name, gIODTPlane);
    node->setProperty("device_type", name);
    uint32_t usagePage = 0xff00u;
    node->setProperty("device-usage-page", &usagePage, (unsigned int)sizeof(usagePage));
    uint32_t usage = !strcmp(name, "accel") ? 3u : (!strcmp(name, "gyro") ? 9u : 0u);
    if (usage) node->setProperty("device-usage", &usage, (unsigned int)sizeof(usage));
    const bool ok = node->attachToParent(product, gIODTPlane);
    node->release();
    product->release();
    return ok ? 0 : -1;
}
}
