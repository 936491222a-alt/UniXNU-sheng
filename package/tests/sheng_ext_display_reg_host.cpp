// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for deferred ShengExternalDisplay registration and /arm-io/dispext0 gIODTPlane publication.
// Verifies Ref_FB == Act_FB across unplugged boot, DP hotplug cycles, already-plugged boot (with
// deterministic concurrent hotplug barrier), dp-always-reg=1 rollback on alloc/start failure,
// publish_dt failure + retry recovery, lock allocation failure, and stop() lifecycle teardown.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static std::atomic<int> gChecks{0};
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
    gChecks.fetch_add(1, std::memory_order_relaxed); \
} while (0)

namespace mock_iokit {

using IOOptionBits = uint32_t;
using SInt32 = int32_t;

struct IORegistryPlane {};
static IORegistryPlane gDTPlaneObj;
static const IORegistryPlane *const gIODTPlane = &gDTPlaneObj;

struct IOLock {
    std::mutex mu;
};
static std::mutex gLockTrackMu;
static std::vector<IOLock *> gAllLocks;
static std::atomic<bool> gFailLockAlloc{false};
static IOLock *IOLockAlloc() {
    if (gFailLockAlloc.load(std::memory_order_acquire)) return nullptr;
    auto *l = new IOLock;
    std::lock_guard<std::mutex> g(gLockTrackMu);
    gAllLocks.push_back(l);
    return l;
}
static void IOLockFree(IOLock *l) {
    if (!l) return;
    {
        std::lock_guard<std::mutex> g(gLockTrackMu);
        auto it = std::find(gAllLocks.begin(), gAllLocks.end(), l);
        if (it != gAllLocks.end()) gAllLocks.erase(it);
    }
    delete l;
}
static void IOLockLock(IOLock *l) { l->mu.lock(); }
static void IOLockUnlock(IOLock *l) { l->mu.unlock(); }

static std::mutex gBootArgMu;
static std::map<std::string, uint32_t> gBootArgs;
static bool PE_parse_boot_argn(const char *name, void *val, size_t size) {
    std::lock_guard<std::mutex> g(gBootArgMu);
    auto it = gBootArgs.find(name ? name : "");
    if (it == gBootArgs.end() || !val || !size) return false;
    std::memset(val, 0, size);
    std::memcpy(val, &it->second, std::min(size, sizeof(uint32_t)));
    return true;
}

static std::atomic<unsigned> gLiveObjects{0};

class OSObject {
    std::atomic<int> refs_{1};
public:
    virtual ~OSObject() { --gLiveObjects; }
    OSObject() { ++gLiveObjects; }
    void retain() { refs_.fetch_add(1, std::memory_order_relaxed); }
    virtual void free() { delete this; }
    virtual OSObject *metaCast(const char *) { return nullptr; }
    void release() {
        if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            free();
        }
    }
};

#define OSSafeReleaseNULL(p) do { if ((p) != nullptr) { (p)->release(); (p) = nullptr; } } while (0)

class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *data, size_t len) {
        auto *d = new OSData;
        const auto *p = static_cast<const uint8_t *>(data);
        d->bytes.assign(p, p + len);
        return d;
    }
};

static OSObject gTrueObj;
static OSObject *const kOSBooleanTrue = &gTrueObj;

static std::mutex gDtMu;
class IORegistryEntry;
static IORegistryEntry *gArmIoDtNode = nullptr;
static std::atomic<bool> gFailDtPublish{false};

class IORegistryEntry : public OSObject {
public:
    std::string serviceName;
    std::string dtName;
    std::map<std::string, std::vector<uint8_t>> dataProps;
    std::map<std::string, bool> boolProps;
    std::vector<IORegistryEntry *> dtChildren;
    unsigned dtAttachCalls = 0;
    unsigned dtDetachCalls = 0;

    void setName(const char *n, const IORegistryPlane *plane = nullptr) {
        std::lock_guard<std::mutex> g(gDtMu);
        if (plane == gIODTPlane) dtName = n ? n : "";
        else serviceName = n ? n : "";
    }

    bool setProperty(const char *k, OSObject *obj) {
        std::lock_guard<std::mutex> g(gDtMu);
        if (obj == kOSBooleanTrue) {
            boolProps[k] = true;
            return true;
        }
        auto *d = dynamic_cast<OSData *>(obj);
        if (!d) return false;
        dataProps[k] = d->bytes;
        return true;
    }

    bool attachToParent(IORegistryEntry *parent, const IORegistryPlane *plane) {
        if (!parent || plane != gIODTPlane) return false;
        if (gFailDtPublish.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> g(gDtMu);
        if (std::find(parent->dtChildren.begin(), parent->dtChildren.end(), this) == parent->dtChildren.end()) {
            parent->dtChildren.push_back(this);
        }
        ++dtAttachCalls;
        return true;
    }

    void detachFromParent(IORegistryEntry *parent, const IORegistryPlane *plane) {
        if (!parent || plane != gIODTPlane) return;
        std::lock_guard<std::mutex> g(gDtMu);
        auto it = std::find(parent->dtChildren.begin(), parent->dtChildren.end(), this);
        if (it != parent->dtChildren.end()) {
            parent->dtChildren.erase(it);
        }
        ++dtDetachCalls;
    }

    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *plane) {
        std::lock_guard<std::mutex> g(gDtMu);
        if (plane == gIODTPlane && path && std::strcmp(path, "/arm-io") == 0 && gArmIoDtNode) {
            gArmIoDtNode->retain();
            return gArmIoDtNode;
        }
        return nullptr;
    }
};

static unsigned countRefFb() {
    std::lock_guard<std::mutex> g(gDtMu);
    if (!gArmIoDtNode) return 0;
    unsigned count = 0;
    for (IORegistryEntry *child : gArmIoDtNode->dtChildren) {
        auto it = child->dataProps.find("device_type");
        if (it == child->dataProps.end()) continue;
        const char *s = reinterpret_cast<const char *>(it->second.data());
        if (std::strcmp(s, "display-subsystem") == 0 || std::strcmp(s, "ext-display-subsystem") == 0) {
            ++count;
        }
    }
    return count;
}

static bool hasDispext0InDt() {
    std::lock_guard<std::mutex> g(gDtMu);
    if (!gArmIoDtNode) return false;
    for (IORegistryEntry *child : gArmIoDtNode->dtChildren) {
        if (child->dtName == "dispext0") return true;
    }
    return false;
}

static std::atomic<unsigned> gRegisteredFbServices{0};

class IOService : public IORegistryEntry {
public:
    bool attached = false;
    bool started = false;
    std::atomic<unsigned> regCalls{0};
    std::atomic<IOOptionBits> lastRegOptions{0};

    virtual bool init() { return true; }
    virtual IOService *probe(IOService *, SInt32 *) { return this; }
    virtual bool attach(IOService *) { attached = true; return true; }
    virtual void detach(IOService *) { attached = false; }
    virtual bool start(IOService *) { started = true; return true; }
    virtual void stop(IOService *) { started = false; }
    virtual void registerService(IOOptionBits options = 0) {
        CHECK(hasDispext0InDt());
        regCalls.fetch_add(1, std::memory_order_acq_rel);
        lastRegOptions.store(options, std::memory_order_release);
        gRegisteredFbServices.fetch_add(1, std::memory_order_acq_rel);
    }

    static IOService *gResourceService;
    static IOService *getResourceService() { return gResourceService; }
};
IOService *IOService::gResourceService = nullptr;

static bool gFailSuperStart = false;
static bool gFailPageListAlloc = false;
static bool gStopDuringStart = false;
static bool gDpStopPending = false;
static bool gDpIsReadyNow = true;
static bool gClocksReadyNow = true;
static bool gSinkPowerSucceeds = true;
static std::atomic<bool> gGlobalDpuRunning{false};
static std::atomic<bool> gGlobalVblankRegistered{false};
static uint64_t gCurrentHotplugToken = 1u;
static IOOptionBits gSuperRegOptions = 0x5au;
static std::atomic<bool> gDpReadyAtBoot{false};
static std::atomic<void *> gHotplugCbCtx{nullptr};
static std::atomic<unsigned> gHotplugNotifies{0};

static bool sheng_dp_is_ready() { return gDpIsReadyNow; }
static bool sheng_dp_dpu_is_active() { return gGlobalDpuRunning.load(std::memory_order_acquire); }
static bool sheng_dp_dpu_stop() {
    if (gDpStopPending) return false;
    gGlobalDpuRunning.store(false, std::memory_order_release);
    return true;
}
static bool sheng_dp_set_sink_power(bool on) { return !on || gSinkPowerSucceeds; }
static uint64_t sheng_dp_hotplug_token(void *, bool plug) { return plug ? gCurrentHotplugToken : (gCurrentHotplugToken + 1u); }
static bool sheng_dp_hotplug_current(void *, bool plug, uint64_t tok) {
    return plug && tok != 0u && tok == gCurrentHotplugToken;
}

class IOMobileFramebufferLegacy : public IOService {
public:
    bool start(IOService *provider) override {
        if (gFailSuperStart) return false;
        if (!IOService::start(provider)) return false;
        this->registerService(gSuperRegOptions);
        return true;
    }
    void stop(IOService *provider) override {
        IOService::stop(provider);
    }
};

// --- Production registration, DT lock, retry & lifecycle logic under test ---

static IOService *activeExternalDisplay = nullptr;
static IOService *activeExternalStartingDisplay = nullptr;
static IOService *activeExternalNub = nullptr;
static IOService *activeExternalParent = nullptr;
static bool activeExternalDtAttached = false;
static bool activeExternalAttachInProgress = false;
static bool activeExternalStopRequested = false;
static bool activeExternalHwPinned = false;
static IOLock *volatile activeExternalDtLock = nullptr;

bool sheng_ext_display_is_registered(IOService *disp);
bool sheng_ext_display_publish_dt(void);
bool sheng_ext_display_unpublish_dt(IOService *disp);
void sheng_ext_display_on_stop(IOService *disp, bool hwPinned);

class ShengExternalDisplay : public IOMobileFramebufferLegacy {
    static constexpr uint8_t kRegDeferred = 0u;
    static constexpr uint8_t kRegPublishing = 1u;
    static constexpr uint8_t kRegDone = 2u;
    static constexpr uint8_t kMaxPlugRetryAttempts = 20u;

    std::mutex workloopMu_;
    bool connected = false;
    uint8_t regState_ = kRegDeferred;
    bool allowServiceRegister_ = false;
    bool stopping_ = false;
    bool hwOwned_ = false;
    bool pendingPlugRetry_ = false;
    bool pendingPlugAfterStop_ = false;
    bool pendingWake_ = false;
    uint8_t plugRetryAttempts_ = 0;
    uint8_t wakeRetryAttempts_ = 0;
    uint64_t pendingPlugToken_ = 0;
    uint64_t activePlugToken_ = 0;
    IOOptionBits deferredRegOptions_ = 0;
    uint64_t *pageList = nullptr;

public:
    OSObject *metaCast(const char *cls) override {
        if (cls && std::strcmp(cls, "ShengExternalDisplay") == 0) return this;
        return nullptr;
    }

    void free() override {
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        if (hwOwned_) {
            gGlobalVblankRegistered.store(false, std::memory_order_release);
            if (sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active()) {
                hwOwned_ = false;
                sheng_ext_display_on_stop(this, false);
            }
        }
        delete[] pageList;
        pageList = nullptr;
        IOMobileFramebufferLegacy::free();
    }

    bool isServiceRegistered() const {
        return __atomic_load_n(&regState_, __ATOMIC_ACQUIRE) != kRegDeferred;
    }

    bool isPendingPlugRetry() {
        std::lock_guard<std::mutex> g(workloopMu_);
        return pendingPlugRetry_;
    }

    bool isPendingPlugAfterStop() {
        std::lock_guard<std::mutex> g(workloopMu_);
        return pendingPlugAfterStop_;
    }

    bool isPendingWake() {
        std::lock_guard<std::mutex> g(workloopMu_);
        return pendingWake_;
    }

    uint8_t plugRetryCount() {
        std::lock_guard<std::mutex> g(workloopMu_);
        return plugRetryAttempts_;
    }

    bool isConnected() {
        std::lock_guard<std::mutex> g(workloopMu_);
        return connected;
    }

    void cancelPlugRetry() {
        pendingPlugRetry_ = false;
        pendingPlugAfterStop_ = false;
        pendingWake_ = false;
        plugRetryAttempts_ = 0;
        wakeRetryAttempts_ = 0;
        pendingPlugToken_ = 0;
    }

    void deferPlugUntilDpuStop(uint64_t token) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        if (token != 0u && token != pendingPlugToken_) {
            plugRetryAttempts_ = 0;
        }
        pendingPlugAfterStop_ = true;
        pendingPlugRetry_ = false;
        pendingPlugToken_ = token;
    }

    void schedulePlugRetry(uint64_t token) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        if (token != 0u && token != pendingPlugToken_) {
            plugRetryAttempts_ = 0;
        }
        if (plugRetryAttempts_ >= kMaxPlugRetryAttempts) {
            pendingPlugRetry_ = false;
            pendingPlugToken_ = 0;
            return;
        }
        pendingPlugRetry_ = true;
        pendingPlugToken_ = token;
        ++plugRetryAttempts_;
    }

    void stop(IOService *provider) override {
        retain();
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        {
            std::lock_guard<std::mutex> g(workloopMu_);
            gGlobalVblankRegistered.store(false, std::memory_order_release);
            gHotplugCbCtx.store(nullptr, std::memory_order_release);
            cancelPlugRetry();
            connected = false;
            activePlugToken_ = 0;
        }
        bool stopped = true;
        if (hwOwned_) {
            stopped = sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active();
            if (stopped) hwOwned_ = false;
        }
        IOMobileFramebufferLegacy::stop(provider);
        sheng_ext_display_on_stop(this, !stopped);
        release();
    }

    bool ensureServiceRegistered(IOOptionBits options = 0, uint64_t token = 0) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return false;
        if (token != 0u && !sheng_dp_hotplug_current(this, true, token)) return false;
        uint8_t expected = kRegDeferred;
        if (!__atomic_compare_exchange_n(&regState_, &expected, kRegPublishing, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return expected == kRegDone;
        }
        if (!sheng_ext_display_publish_dt()) {
            __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
            return false;
        }
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
            (token != 0u && !sheng_dp_hotplug_current(this, true, token))) {
            sheng_ext_display_unpublish_dt(this);
            __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
            return false;
        }
        IOService::registerService(options);
        __atomic_store_n(&regState_, kRegDone, __ATOMIC_RELEASE);
        return true;
    }

    void stopRetryFired() {
        std::lock_guard<std::mutex> g(workloopMu_);
        if (!sheng_dp_dpu_stop() || sheng_dp_dpu_is_active()) return;
        if ((pendingPlugRetry_ || pendingPlugAfterStop_) &&
            !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) && !connected) {
            const uint64_t tok = pendingPlugToken_;
            pendingPlugAfterStop_ = false;
            if (sheng_dp_is_ready() && (tok == 0u || sheng_dp_hotplug_current(this, true, tok))) {
                handleHotplugOnGateLocked(true, tok);
            } else {
                cancelPlugRetry();
            }
        }
    }

    void plugRetryFired() {
        std::lock_guard<std::mutex> g(workloopMu_);
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        if (pendingWake_) {
            if (!connected) {
                pendingWake_ = false;
                wakeRetryAttempts_ = 0;
            } else if (gClocksReadyNow && sheng_dp_set_sink_power(true)) {
                pendingWake_ = false;
                wakeRetryAttempts_ = 0;
                return;
            } else if (wakeRetryAttempts_ < kMaxPlugRetryAttempts) {
                ++wakeRetryAttempts_;
                return;
            } else {
                pendingWake_ = false;
                return;
            }
        }
        if (!pendingPlugRetry_ || connected) return;
        const uint64_t tok = pendingPlugToken_;
        if (!sheng_dp_is_ready() || (tok != 0u && !sheng_dp_hotplug_current(this, true, tok))) {
            cancelPlugRetry();
            return;
        }
        handleHotplugOnGateLocked(true, tok);
    }

    void setPowerStateMock(unsigned long ordinal) {
        std::lock_guard<std::mutex> g(workloopMu_);
        if (ordinal == 0) {
            pendingWake_ = false;
            wakeRetryAttempts_ = 0;
            cancelPlugRetry();
        } else if (connected) {
            if (gClocksReadyNow && sheng_dp_set_sink_power(true)) {
                pendingWake_ = false;
                wakeRetryAttempts_ = 0;
            } else if (!__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
                pendingWake_ = true;
                wakeRetryAttempts_ = 0;
            }
        } else if (!__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) && sheng_dp_is_ready()) {
            const uint64_t tok = sheng_dp_hotplug_token(this, true);
            if (tok && sheng_dp_hotplug_current(this, true, tok)) {
                handleHotplugOnGateLocked(true, tok);
            }
        }
    }

    void handleHotplugOnGate(bool plug, uint64_t token = 0) {
        std::lock_guard<std::mutex> g(workloopMu_);
        handleHotplugOnGateLocked(plug, token);
    }

    void handleHotplugOnGateLocked(bool plug, uint64_t token = 0) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        if (plug) {
            if (connected) {
                if (token == 0u || token == activePlugToken_) {
                    cancelPlugRetry();
                    return;
                }
                connected = false;
                activePlugToken_ = 0;
            }
            if (gDpStopPending) {
                deferPlugUntilDpuStop(token);
                return;
            }
            if (token != 0u && !sheng_dp_hotplug_current(this, true, token)) {
                cancelPlugRetry();
                return;
            }
            gGlobalDpuRunning.store(true, std::memory_order_release);
            if (!ensureServiceRegistered(__atomic_load_n(&deferredRegOptions_, __ATOMIC_ACQUIRE), token)) {
                (void)sheng_dp_dpu_stop();
                if (token == 0u || sheng_dp_hotplug_current(this, true, token)) {
                    schedulePlugRetry(token);
                } else {
                    cancelPlugRetry();
                }
                return;
            }
            __atomic_store_n(&allowServiceRegister_, true, __ATOMIC_RELEASE);
            connected = true;
            activePlugToken_ = token;
            cancelPlugRetry();
            gHotplugNotifies.fetch_add(1, std::memory_order_acq_rel);
        } else {
            cancelPlugRetry();
            connected = false;
            activePlugToken_ = 0;
            (void)sheng_dp_dpu_stop();
        }
    }

    bool start(IOService *provider) override {
        __atomic_store_n(&stopping_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&allowServiceRegister_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
        hwOwned_ = true;

        pageList = gFailPageListAlloc ? nullptr : new uint64_t[16];
        if (!pageList) { hwOwned_ = false; return false; }
        if (!IOMobileFramebufferLegacy::start(provider)) {
            delete[] pageList;
            pageList = nullptr;
            hwOwned_ = false;
            return false;
        }
        bool stoppedMidStart = false;
        {
            std::lock_guard<std::mutex> g(workloopMu_);
            if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
                stoppedMidStart = true;
            } else {
                gGlobalVblankRegistered.store(true, std::memory_order_release);
                uint32_t alwaysReg = 0;
                if (PE_parse_boot_argn("dp-always-reg", &alwaysReg, sizeof(alwaysReg)) && alwaysReg != 0) {
                    if (ensureServiceRegistered(__atomic_load_n(&deferredRegOptions_, __ATOMIC_ACQUIRE))) {
                        __atomic_store_n(&allowServiceRegister_, true, __ATOMIC_RELEASE);
                    }
                }
                if (gStopDuringStart) {
                    __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
                }
                if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
                    gGlobalVblankRegistered.store(false, std::memory_order_release);
                    stoppedMidStart = true;
                } else {
                    gHotplugCbCtx.store(this, std::memory_order_release);
                }
            }
        }
        if (stoppedMidStart) {
            if (hwOwned_ && sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active()) {
                hwOwned_ = false;
            }
            IOMobileFramebufferLegacy::stop(provider);
            delete[] pageList;
            pageList = nullptr;
            return false;
        }
        if (gDpReadyAtBoot.load(std::memory_order_acquire)) {
            handleHotplugOnGate(true, gCurrentHotplugToken);
        }
        return true;
    }

    void registerService(IOOptionBits options = 0) override {
        __atomic_store_n(&deferredRegOptions_, options, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&allowServiceRegister_, __ATOMIC_ACQUIRE)) {
            return;
        }
        (void)ensureServiceRegistered(options);
    }
};

IOService *sheng_external_display_allocate(void) {
    return new ShengExternalDisplay;
}

bool sheng_ext_display_is_registered(IOService *disp) {
    if (!disp) return false;
    auto *ext = static_cast<ShengExternalDisplay *>(disp->metaCast("ShengExternalDisplay"));
    return ext && ext->isServiceRegistered();
}

bool sheng_ext_display_publish_dt(void) {
    IOLock *dtLock = __atomic_load_n(&activeExternalDtLock, __ATOMIC_ACQUIRE);
    if (!dtLock) return false;
    IOLockLock(dtLock);
    bool attached = activeExternalDtAttached;
    if (!attached && activeExternalNub) {
        IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        if (dtParent) {
            activeExternalNub->setName("dispext0", gIODTPlane);
            attached = activeExternalNub->attachToParent(dtParent, gIODTPlane);
            activeExternalDtAttached = attached;
            OSSafeReleaseNULL(dtParent);
        }
    }
    IOLockUnlock(dtLock);
    return attached;
}

bool sheng_ext_display_unpublish_dt(IOService *disp) {
    IOLock *dtLock = __atomic_load_n(&activeExternalDtLock, __ATOMIC_ACQUIRE);
    if (!dtLock || !disp) return false;
    IOLockLock(dtLock);
    const bool match = (activeExternalDisplay == disp || activeExternalStartingDisplay == disp);
    const bool wasAttached = match && activeExternalDtAttached && activeExternalNub != nullptr;
    IOService *nub = wasAttached ? activeExternalNub : nullptr;
    if (nub) nub->retain();
    if (wasAttached) activeExternalDtAttached = false;
    IOLockUnlock(dtLock);
    if (nub) {
        IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        if (dtParent) {
            nub->detachFromParent(dtParent, gIODTPlane);
            OSSafeReleaseNULL(dtParent);
        }
        nub->release();
    }
    return true;
}

void sheng_ext_display_on_stop(IOService *disp, bool hwPinned) {
    IOLock *dtLock = __atomic_load_n(&activeExternalDtLock, __ATOMIC_ACQUIRE);
    if (!dtLock || !disp) return;
    IOService *oldDisp = nullptr;
    IOService *oldNub = nullptr;
    IOService *oldParent = nullptr;
    bool dtWasAttached = false;
    IOLockLock(dtLock);
    if (activeExternalStartingDisplay == disp) {
        activeExternalStopRequested = true;
        activeExternalStartingDisplay = nullptr;
        dtWasAttached = activeExternalDtAttached;
        oldNub = activeExternalNub;
        if (dtWasAttached && oldNub) oldNub->retain();
        activeExternalDtAttached = false;
        if (hwPinned) activeExternalHwPinned = true;
    } else if (activeExternalDisplay == disp) {
        oldDisp = activeExternalDisplay;
        oldNub = activeExternalNub;
        oldParent = activeExternalParent;
        dtWasAttached = activeExternalDtAttached;
        activeExternalDisplay = nullptr;
        activeExternalNub = nullptr;
        activeExternalParent = nullptr;
        activeExternalDtAttached = false;
        activeExternalHwPinned = hwPinned;
    } else if (!hwPinned && activeExternalDisplay == nullptr && activeExternalStartingDisplay == nullptr) {
        activeExternalHwPinned = false;
    }
    IOLockUnlock(dtLock);
    if (dtWasAttached && oldNub) {
        IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
        if (dtParent) {
            oldNub->detachFromParent(dtParent, gIODTPlane);
            OSSafeReleaseNULL(dtParent);
        }
    }
    if (oldDisp) {
        if (oldNub) {
            oldDisp->detach(oldNub);
            oldNub->stop(oldParent);
            if (oldParent) oldNub->detach(oldParent);
        }
        OSSafeReleaseNULL(oldDisp);
        OSSafeReleaseNULL(oldNub);
    } else if (dtWasAttached && oldNub) {
        oldNub->release();
    }
}

int sheng_ext_display_attach(void) {
    IOLock *dtLock = __atomic_load_n(&activeExternalDtLock, __ATOMIC_ACQUIRE);
    if (!dtLock) {
        IOLock *cand = IOLockAlloc();
        if (!cand) return -7;
        IOLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&activeExternalDtLock, &expected, cand, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockFree(cand);
            dtLock = expected;
        } else {
            dtLock = cand;
        }
    }
    IOLockLock(dtLock);
    if (activeExternalHwPinned) {
        IOLockUnlock(dtLock);
        return -8;
    }
    const bool skipAttach = (activeExternalDisplay != nullptr) || activeExternalAttachInProgress;
    if (!skipAttach) activeExternalAttachInProgress = true;
    IOLockUnlock(dtLock);
    if (skipAttach) return 0;

    IOService *parent = IOService::getResourceService();
    IORegistryEntry *dtParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!parent || !dtParent) {
        IOLockLock(dtLock);
        activeExternalAttachInProgress = false;
        IOLockUnlock(dtLock);
        OSSafeReleaseNULL(dtParent);
        return -2;
    }
    IOService *extDisp = sheng_external_display_allocate();
    IOService *extNub = new IOService;
    int rc = -3;
    if (extDisp && extNub && extDisp->init() && extNub->init()) {
        extNub->setName("ShengExternalFramebuffer");
        const char extType[] = "ext-display-subsystem";
        OSData *extTypeData = OSData::withBytes(extType, sizeof(extType));
        if (extNub->attach(parent) && extNub->start(parent)) {
            bool extDt = false;
            if (extTypeData && extNub->setProperty("device_type", extTypeData)) {
                extNub->setProperty("external", kOSBooleanTrue);
                extNub->setName("dispext0", gIODTPlane);
                extDt = extNub->attachToParent(dtParent, gIODTPlane);
            }
            SInt32 extScore = 0;
            bool extAttached = false, extStarted = false;
            if (extDt && extDisp->probe(extNub, &extScore) == extDisp) {
                extAttached = extDisp->attach(extNub);
                if (extAttached) {
                    IOLockLock(dtLock);
                    activeExternalStartingDisplay = extDisp;
                    activeExternalNub = extNub;
                    activeExternalParent = parent;
                    activeExternalDtAttached = extDt;
                    activeExternalStopRequested = false;
                    IOLockUnlock(dtLock);
                    extStarted = extDisp->start(extNub);
                }
            }
            bool commitOk = false;
            if (extStarted) {
                IOLockLock(dtLock);
                if (activeExternalStartingDisplay == extDisp && !activeExternalStopRequested) {
                    activeExternalStartingDisplay = nullptr;
                    activeExternalDisplay = extDisp;
                    activeExternalNub = extNub;
                    activeExternalParent = parent;
                    if (activeExternalDtAttached && !sheng_ext_display_is_registered(activeExternalDisplay)) {
                        activeExternalNub->detachFromParent(dtParent, gIODTPlane);
                        activeExternalDtAttached = false;
                    }
                    commitOk = true;
                } else {
                    activeExternalStartingDisplay = nullptr;
                    activeExternalNub = nullptr;
                    activeExternalParent = nullptr;
                    activeExternalDtAttached = false;
                    activeExternalStopRequested = false;
                }
                IOLockUnlock(dtLock);
            }
            if (commitOk) {
                extDisp = nullptr;
                extNub = nullptr;
                rc = 0;
            } else {
                IOLockLock(dtLock);
                if (activeExternalStartingDisplay == extDisp) activeExternalStartingDisplay = nullptr;
                if (activeExternalNub == extNub) {
                    activeExternalNub = nullptr;
                    activeExternalParent = nullptr;
                    activeExternalDtAttached = false;
                }
                activeExternalStopRequested = false;
                IOLockUnlock(dtLock);
                if (extAttached) extDisp->detach(extNub);
                if (extDt) extNub->detachFromParent(dtParent, gIODTPlane);
                extNub->stop(parent);
                extNub->detach(parent);
                rc = extDt ? (extAttached ? -6 : -5) : -4;
            }
        }
        OSSafeReleaseNULL(extTypeData);
    }
    OSSafeReleaseNULL(extDisp);
    OSSafeReleaseNULL(extNub);
    OSSafeReleaseNULL(dtParent);
    IOLockLock(dtLock);
    activeExternalAttachInProgress = false;
    IOLockUnlock(dtLock);
    return rc;
}

struct HarnessFixture {
    IOService *resources = nullptr;
    IORegistryEntry *armIo = nullptr;
    IOService *builtinNub = nullptr;
    IOService *ownedDisp = nullptr;
    IOService *ownedNub = nullptr;

    HarnessFixture() {
        gBootArgs.clear();
        gFailSuperStart = false;
        gFailPageListAlloc = false;
        gStopDuringStart = false;
        gDpStopPending = false;
        gDpIsReadyNow = true;
        gClocksReadyNow = true;
        gSinkPowerSucceeds = true;
        gGlobalDpuRunning.store(false, std::memory_order_release);
        gGlobalVblankRegistered.store(false, std::memory_order_release);
        gCurrentHotplugToken = 1u;
        gFailDtPublish.store(false, std::memory_order_release);
        gFailLockAlloc.store(false, std::memory_order_release);
        gSuperRegOptions = 0x5au;
        gDpReadyAtBoot.store(false, std::memory_order_release);
        gHotplugCbCtx.store(nullptr, std::memory_order_release);
        gHotplugNotifies.store(0u, std::memory_order_release);
        gRegisteredFbServices.store(1u, std::memory_order_release);

        resources = new IOService;
        IOService::gResourceService = resources;
        armIo = new IORegistryEntry;
        gArmIoDtNode = armIo;

        builtinNub = new IOService;
        const char mainType[] = "display-subsystem";
        OSData *d = OSData::withBytes(mainType, sizeof(mainType));
        builtinNub->setProperty("device_type", d);
        d->release();
        builtinNub->setName("gop-display", gIODTPlane);
        builtinNub->attachToParent(armIo, gIODTPlane);
        CHECK(countRefFb() == 1u);
    }

    ~HarnessFixture() {
        IOService *disp = activeExternalDisplay ? activeExternalDisplay : ownedDisp;
        IOService *nub = activeExternalNub ? activeExternalNub : ownedNub;
        if (disp) {
            disp->stop(nub);
        }
        activeExternalDisplay = nullptr;
        activeExternalStartingDisplay = nullptr;
        activeExternalNub = nullptr;
        activeExternalParent = nullptr;
        activeExternalDtAttached = false;
        activeExternalAttachInProgress = false;
        activeExternalStopRequested = false;
        activeExternalHwPinned = false;
        builtinNub->detachFromParent(armIo, gIODTPlane);
        OSSafeReleaseNULL(builtinNub);
        gArmIoDtNode = nullptr;
        OSSafeReleaseNULL(armIo);
        IOService::gResourceService = nullptr;
        OSSafeReleaseNULL(resources);
    }
};

static void testUnpluggedBootAndHotplugCycles() {
    HarnessFixture fx;

    CHECK(sheng_ext_display_attach() == 0);
    CHECK(activeExternalDisplay != nullptr && activeExternalNub != nullptr);
    CHECK(!sheng_ext_display_is_registered(activeExternalDisplay));
    CHECK(!hasDispext0InDt());
    CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    CHECK(activeExternalDisplay->regCalls.load() == 0u);
    CHECK(activeExternalNub->dtAttachCalls == 1u && activeExternalNub->dtDetachCalls == 1u);

    CHECK(sheng_ext_display_attach() == 0);
    CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);

    auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
    ext->handleHotplugOnGate(true);
    CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
    CHECK(hasDispext0InDt());
    CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
    CHECK(ext->regCalls.load() == 1u && ext->lastRegOptions.load() == 0x5au);
    CHECK(gHotplugNotifies.load() == 1u);
    CHECK(activeExternalNub->dtAttachCalls == 2u && activeExternalNub->dtDetachCalls == 1u);

    CHECK(sheng_ext_display_publish_dt());
    ext->handleHotplugOnGate(false);
    ext->handleHotplugOnGate(true);
    ext->handleHotplugOnGate(false);
    ext->handleHotplugOnGate(true);
    CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
    CHECK(hasDispext0InDt());
    CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
    CHECK(ext->regCalls.load() == 1u);
    CHECK(activeExternalNub->dtAttachCalls == 2u && activeExternalNub->dtDetachCalls == 1u);
}

static void testDpAlwaysRegOverrideAndRollback() {
    {
        HarnessFixture fx;
        gBootArgs["dp-always-reg"] = 1u;
        gSuperRegOptions = 0x33u;

        CHECK(sheng_ext_display_attach() == 0);
        CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
        CHECK(hasDispext0InDt());
        CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
        CHECK(activeExternalDisplay->regCalls.load() == 1u && activeExternalDisplay->lastRegOptions.load() == 0x33u);
        CHECK(activeExternalNub->dtAttachCalls == 1u && activeExternalNub->dtDetachCalls == 0u);

        auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        ext->handleHotplugOnGate(true);
        CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
        CHECK(ext->regCalls.load() == 1u && activeExternalNub->dtAttachCalls == 1u);
    }
    // dp-always-reg=1 + pageList alloc failure must NEVER call IOService::registerService()!
    {
        HarnessFixture fx;
        gBootArgs["dp-always-reg"] = 1u;
        gFailPageListAlloc = true;
        CHECK(sheng_ext_display_attach() == -6);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!hasDispext0InDt());
        CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    }
    // dp-always-reg=1 + super::start() failure must clean up pageList and never register!
    {
        HarnessFixture fx;
        gBootArgs["dp-always-reg"] = 1u;
        gFailSuperStart = true;
        CHECK(sheng_ext_display_attach() == -6);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!hasDispext0InDt());
        CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    }
}

static void testDtPublishFailureAndRecovery() {
    HarnessFixture fx;
    CHECK(sheng_ext_display_attach() == 0);
    CHECK(!hasDispext0InDt());
    auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);

    // Inject DT attach failure on first hotplug: must NOT register service or fire hotplug notify!
    gFailDtPublish.store(true, std::memory_order_release);
    ext->handleHotplugOnGate(true);
    CHECK(!sheng_ext_display_is_registered(activeExternalDisplay));
    CHECK(!hasDispext0InDt());
    CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    CHECK(ext->regCalls.load() == 0u && gHotplugNotifies.load() == 0u);
    CHECK(ext->isPendingPlugRetry());

    // Clear fault and retry: must publish DT, register once, and notify once!
    gFailDtPublish.store(false, std::memory_order_release);
    ext->handleHotplugOnGate(true);
    CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
    CHECK(hasDispext0InDt());
    CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
    CHECK(ext->regCalls.load() == 1u && gHotplugNotifies.load() == 1u);
    CHECK(!ext->isPendingPlugRetry());
}

static void testAlreadyPluggedBootAndDeterministicConcurrentHotplug() {
    {
        HarnessFixture fx;
        gDpReadyAtBoot.store(true, std::memory_order_release);
        CHECK(sheng_ext_display_attach() == 0);
        CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
        CHECK(hasDispext0InDt());
        CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
        CHECK(activeExternalDisplay->regCalls.load() == 1u);
        CHECK(activeExternalNub->dtAttachCalls == 1u && activeExternalNub->dtDetachCalls == 0u);
    }

    // Deterministic worker-thread hotplug with bounded wait (A15).
    for (unsigned iter = 0; iter < 64u; ++iter) {
        HarnessFixture fx;
        std::atomic<bool> workerRan{false};
        std::thread worker([&]() {
            ShengExternalDisplay *inst = nullptr;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!inst && std::chrono::steady_clock::now() < deadline) {
                inst = static_cast<ShengExternalDisplay *>(gHotplugCbCtx.load(std::memory_order_acquire));
                std::this_thread::yield();
            }
            CHECK(inst != nullptr);
            inst->handleHotplugOnGate(true, gCurrentHotplugToken);
            workerRan.store(true, std::memory_order_release);
        });
        CHECK(sheng_ext_display_attach() == 0);
        worker.join();
        CHECK(workerRan.load(std::memory_order_acquire));
        CHECK(sheng_ext_display_is_registered(activeExternalDisplay));
        CHECK(hasDispext0InDt());
        CHECK(countRefFb() == 2u && gRegisteredFbServices.load() == 2u);
        CHECK(activeExternalDisplay->regCalls.load() == 1u);
        CHECK(gHotplugNotifies.load() == 1u);
    }
}

static void testStopLifecycleAndLockFailure() {
    // 1. Lock alloc failure aborts attach cleanly without lockless fallback.
    {
        HarnessFixture fx;
        IOLock *savedLock = __atomic_exchange_n(&activeExternalDtLock, nullptr, __ATOMIC_ACQ_REL);
        gFailLockAlloc.store(true, std::memory_order_release);
        CHECK(sheng_ext_display_attach() == -7);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!sheng_ext_display_publish_dt());
        gFailLockAlloc.store(false, std::memory_order_release);
        __atomic_store_n(&activeExternalDtLock, savedLock, __ATOMIC_RELEASE);
    }

    // 2. Real stop() balances all owned refs without harness assistance, detaches dispext0, clears globals.
    {
        HarnessFixture fx;
        const unsigned baseLiveInFx = gLiveObjects.load();
        CHECK(sheng_ext_display_attach() == 0);
        auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        IOService *nub = activeExternalNub;
        ext->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(hasDispext0InDt() && countRefFb() == 2u);

        // Hold one caller retain only so we can probe late hotplug after stop() returns.
        ext->retain();
        ext->stop(nub);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!hasDispext0InDt() && countRefFb() == 1u);

        const unsigned notifiesBefore = gHotplugNotifies.load();
        ext->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(gHotplugNotifies.load() == notifiesBefore);
        CHECK(!hasDispext0InDt() && countRefFb() == 1u);
        ext->release();
        CHECK(gLiveObjects.load() == baseLiveInFx);
    }

    // 3. 100 consecutive attach/stop cycles leak zero objects (A10/A15).
    {
        HarnessFixture fx;
        const unsigned baseLiveInFx = gLiveObjects.load();
        for (unsigned c = 0; c < 100u; ++c) {
            CHECK(sheng_ext_display_attach() == 0);
            auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
            ext->handleHotplugOnGate(true, gCurrentHotplugToken);
            CHECK(hasDispext0InDt());
            ext->stop(activeExternalNub);
            CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
            CHECK(!hasDispext0InDt());
        }
        CHECK(gLiveObjects.load() == baseLiveInFx);
    }

    // 4. Stop triggered mid-start() never installs hotplug/vblank callbacks and rolls back cleanly (A10-R/A11).
    {
        HarnessFixture fx;
        const unsigned baseLiveInFx = gLiveObjects.load();
        gBootArgs["dp-always-reg"] = 1u;
        gStopDuringStart = true;
        CHECK(sheng_ext_display_attach() == -6);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!gHotplugCbCtx.load() && !gGlobalVblankRegistered.load());
        CHECK(!hasDispext0InDt() && countRefFb() == 1u);
        CHECK(gLiveObjects.load() == baseLiveInFx);
    }

    // 5. Delayed DPU stop >20 ticks recovers without resetting ordinary retry budget (A06-R).
    {
        HarnessFixture fx;
        CHECK(sheng_ext_display_attach() == 0);
        auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        gDpStopPending = true;
        ext->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(ext->isPendingPlugAfterStop() && !ext->isConnected());
        for (unsigned i = 0; i < 35u; ++i) {
            ext->stopRetryFired();
        }
        CHECK(ext->isPendingPlugAfterStop() && !ext->isConnected() && ext->plugRetryCount() == 0u);
        gDpStopPending = false;
        ext->stopRetryFired();
        CHECK(ext->isConnected() && !ext->isPendingPlugAfterStop());

        // Stale token is rejected (A08).
        ext->handleHotplugOnGate(false, gCurrentHotplugToken + 1u);
        const uint64_t staleTok = gCurrentHotplugToken;
        gCurrentHotplugToken += 2u;
        ext->handleHotplugOnGate(true, staleTok);
        CHECK(!ext->isConnected());
    }

    // 5b. Sleep/wake on a fresh deferred instance recovers on wake (A14-R).
    {
        HarnessFixture fx;
        CHECK(sheng_ext_display_attach() == 0);
        auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);

        gFailDtPublish.store(true, std::memory_order_release);
        ext->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(!ext->isConnected() && ext->isPendingPlugRetry());

        ext->setPowerStateMock(0);
        CHECK(!ext->isPendingPlugRetry());

        gFailDtPublish.store(false, std::memory_order_release);
        ext->setPowerStateMock(1);
        CHECK(ext->isConnected());
    }

    // 5c. Connected wake while clocks not ready arms pendingWake_ and recovers on retry (A07-R).
    {
        HarnessFixture fx;
        CHECK(sheng_ext_display_attach() == 0);
        auto *ext = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        ext->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(ext->isConnected());

        ext->setPowerStateMock(0);
        gClocksReadyNow = false;
        ext->setPowerStateMock(1);
        CHECK(ext->isPendingWake());
        gClocksReadyNow = true;
        ext->plugRetryFired();
        CHECK(!ext->isPendingWake());
    }

    // 5d. Delayed free() of stopped instance A cannot stop new instance B's DPU/vblank (A18).
    {
        HarnessFixture fx;
        const unsigned baseLiveInFx = gLiveObjects.load();
        CHECK(sheng_ext_display_attach() == 0);
        auto *extA = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        IOService *nubA = activeExternalNub;
        extA->handleHotplugOnGate(true, gCurrentHotplugToken);
        extA->retain();
        extA->stop(nubA);
        CHECK(!gGlobalDpuRunning.load() && !gGlobalVblankRegistered.load());

        // Attach and start instance B while A is still retained.
        ++gCurrentHotplugToken;
        CHECK(sheng_ext_display_attach() == 0);
        auto *extB = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        extB->handleHotplugOnGate(true, gCurrentHotplugToken);
        CHECK(gGlobalDpuRunning.load() && gGlobalVblankRegistered.load());

        // Now release A's last ref so extA->free() executes: B must stay live!
        extA->release();
        CHECK(gGlobalDpuRunning.load() && gGlobalVblankRegistered.load());
        extB->stop(activeExternalNub);
        CHECK(gLiveObjects.load() == baseLiveInFx);
    }

    // 5e. stop() with pinned DPU blocks new attach until free() stops DPU (A18).
    {
        HarnessFixture fx;
        CHECK(sheng_ext_display_attach() == 0);
        auto *extA = static_cast<ShengExternalDisplay *>(activeExternalDisplay);
        extA->handleHotplugOnGate(true, gCurrentHotplugToken);
        extA->retain();
        gDpStopPending = true;
        extA->stop(activeExternalNub);
        CHECK(sheng_ext_display_attach() == -8);
        gDpStopPending = false;
        extA->release();
        CHECK(sheng_ext_display_attach() == 0);
    }
}

static void testStartFailuresRollbackCleanly() {
    {
        HarnessFixture fx;
        gFailSuperStart = true;
        CHECK(sheng_ext_display_attach() == -6);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!hasDispext0InDt());
        CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    }
    {
        HarnessFixture fx;
        gFailPageListAlloc = true;
        CHECK(sheng_ext_display_attach() == -6);
        CHECK(activeExternalDisplay == nullptr && activeExternalNub == nullptr);
        CHECK(!hasDispext0InDt());
        CHECK(countRefFb() == 1u && gRegisteredFbServices.load() == 1u);
    }
}

} // namespace mock_iokit

int main() {
    const unsigned baseLive = mock_iokit::gLiveObjects.load();
    mock_iokit::testUnpluggedBootAndHotplugCycles();
    mock_iokit::testDpAlwaysRegOverrideAndRollback();
    mock_iokit::testDtPublishFailureAndRecovery();
    mock_iokit::testAlreadyPluggedBootAndDeterministicConcurrentHotplug();
    mock_iokit::testStopLifecycleAndLockFailure();
    mock_iokit::testStartFailuresRollbackCleanly();
    CHECK(mock_iokit::gLiveObjects.load() == baseLive);
    for (mock_iokit::IOLock *l : mock_iokit::gAllLocks) delete l;
    mock_iokit::gAllLocks.clear();
    __atomic_store_n(&mock_iokit::activeExternalDtLock, nullptr, __ATOMIC_RELEASE);
    std::printf("PASS sheng_ext_display_reg_host (%d checks)\n", gChecks.load());
    return 0;
}
