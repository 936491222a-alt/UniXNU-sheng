// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 6S Pro (sheng / SM8550) External USB-C DisplayPort IOMobileFramebufferLegacy Driver.
//
// Publishes a second genuine IOMobileFramebufferLegacy service under /arm-io/dispext0
// (isMainDisplay() == false) when booted with dp=3 on macOS 27.3 (26C5035r).
// Backed by SM8550 DPU 9.0 CTL_1 + DMA4/5 + LM_4/5 + PP_4/5 + MERGE_3D_2 + INTF_0,
// MDSS SMMU slots 4..7 (slots 4..6 zero-copy direct, slot 7 scratch/RGhA), and
// hardware INTF_0 VSync IRQ (MDP_SSPP_TOP0_INTR bit 25 via ShengDisplayStandby.cpp).
// Architecture adapted from breezeczz/UniXNU-caihong (PadExternalDisplay).

#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "NativeHalfCodes.h"
#include "ShengDp.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void flush_dcache64(addr64_t addr, unsigned count, int phys);
uint64_t mach_continuous_time(void);

// Existing IOMobileFramebufferLegacy bindings from LegacyDisplaySupport27.o / original-bindings.o
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint64_t native_legacy_surface_plane_stride(OSObject *, uint32_t) __attribute__((weak_import));
uint64_t native_legacy_surface_plane_offset(OSObject *, uint32_t) __attribute__((weak_import));
uint64_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);

void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_swap_info_dispatch(void *display, void *blob);
IOReturn native_legacy_relbufinfo_notify_dispatch(void *display, uint32_t swapID, uint64_t time1, uint64_t time2);
void native_legacy_hotplug_notify(void *display, uint64_t state);

OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                   uint32_t range, uint32_t eotf, uint32_t colorimetry,
                                   bool, const OSDictionary *, const OSDictionary *,
                                   const OSDictionary *, const OSSet *);

// Board DPU SMMU (ShengUfs), GPU fences (NativeAdreno), UBWC registry (ShengDpu9Backend), and INTF_0 VSync IRQ (ShengDisplayStandby)
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));
bool native_dpu_ubwc_ready(void) __attribute__((weak_import));
void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) __attribute__((weak_import));
bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
                                      uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
                                      uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) __attribute__((weak_import));
bool native_dpu_query_ubwc_surface(uint64_t anchor_pa, uint32_t *out_total_bytes,
                                   uint32_t *out_pixel_offset, uint32_t *out_pixel_pitch,
                                   uint32_t *out_flag_pitch) __attribute__((weak_import));
bool native_dpu_ubwc_companion_matches(uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc,
                                       bool cur_active) __attribute__((weak_import));
bool native_dpu_ubwc_companion_matches_layout(uint64_t anchor, const void *comp, bool active,
                                              uint32_t total, uint32_t offset, uint32_t pitch,
                                              uint32_t flag) __attribute__((weak_import));

typedef void (*ShengExtVblankCb)(uint64_t absTime, uint64_t contTime, void *ctx);
void sheng_ext_vblank_register(ShengExtVblankCb cb, void *ctx) __attribute__((weak_import));
void sheng_ext_vblank_unregister(void *ownerCtx) __attribute__((weak_import));
void sheng_ext_vblank_enable(bool on) __attribute__((weak_import));
bool sheng_display_standby_wait_awake(void) __attribute__((weak_import));
extern volatile uint32_t sheng_system_sleeping __attribute__((weak_import));
extern volatile uint32_t native_external_display_active;

bool sheng_ext_display_publish_dt(void) __attribute__((weak_import));
bool sheng_ext_display_unpublish_dt(IOService *disp) __attribute__((weak_import));
void sheng_ext_display_on_stop(IOService *disp, bool hwPinned) __attribute__((weak_import));
IOService *sheng_external_display_allocate(void);
bool sheng_ext_display_is_registered(IOService *disp);
bool sheng_ext_display_hw_owned(IOService *disp);
void sheng_ext_display_stats(uint32_t out[12]);
}

IOReturn shengExtSendAsyncResult(io_user_reference_t *reference, IOReturn result,
                                 io_user_reference_t *args, UInt32 count, IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

namespace {

constexpr unsigned kIOAVElementID    = 16;
constexpr unsigned kIOAVElementScore = 24;
constexpr uint64_t kExtColorID       = 200;
constexpr uint64_t kExtTimingBase    = 2000;

// Dedicated SM8550 DPU SMMU slots 4..7 (slots 0..3 remain exclusively for internal DSI).
// Each slot is 64 MiB (16384 x 4 KiB pages, matching ShengUfs SmmuTakeover.h kDpuSmmuSlotPages),
// fitting both linear 4K60 (33.18 MB) and 4K60 UBWC companions (33.87 MB) zero-copy.
constexpr unsigned kExtSmmuSlotBase = 4;
constexpr unsigned kExtDirectSlots  = 3;    // slots 4, 5, 6 for zero-copy compositor IOSurfaces
constexpr unsigned kExtScratchSlot  = 7;    // slot 7 for solid-black / RGhA conversion scratch
constexpr unsigned kExtMaxModes     = SHENG_DP_MAX_MODES;
constexpr unsigned kExtMaxPages     = 16384; // 64 MiB in 4 KiB pages (matches kDpuSmmuSlotPages)

// [0]=conn [1]=w [2]=h [3]=hz [4]=timingId [5]=valOk [6]=valRej [7]=rejReason
// [8]=flips [9]=retires [10]=vsync [11]=hotplugs
static uint32_t gExtStats[12];
static uint32_t gExtStatsSeq = 0;
static uint8_t *volatile gExtHalfLut = nullptr;

inline void publishExtModeStats(uint32_t conn, uint32_t w, uint32_t h, uint32_t hz, uint32_t tid) {
    __atomic_fetch_add(&gExtStatsSeq, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gExtStats[1], w, __ATOMIC_RELAXED);
    __atomic_store_n(&gExtStats[2], h, __ATOMIC_RELAXED);
    __atomic_store_n(&gExtStats[3], hz, __ATOMIC_RELAXED);
    __atomic_store_n(&gExtStats[4], tid, __ATOMIC_RELAXED);
    __atomic_store_n(&gExtStats[0], conn, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gExtStatsSeq, 1u, __ATOMIC_RELEASE);
}

inline void publishExtConnStat(uint32_t conn) {
    __atomic_fetch_add(&gExtStatsSeq, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gExtStats[0], conn, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gExtStatsSeq, 1u, __ATOMIC_RELEASE);
}

// Match NativeLegacyDisplay::nativeSurfaceStride. WindowServer can put
// the pitch of a one-plane &BGA surface on plane 0. Validate and present
// with the same pitch. A registered UBWC companion retains its own pitch.
inline uint64_t extSurfaceStride(OSObject *surface, uint32_t fmt, uint32_t planes) {
    if (fmt == 0x26424741u && planes == 1u && &native_legacy_surface_plane_stride) {
        const uint64_t pitch = native_legacy_surface_plane_stride(surface, 0u);
        if (pitch) return pitch;
    }
    return native_legacy_surface_stride(surface);
}

inline bool extSurfacePlaneOffsetValid(OSObject *surface, uint32_t fmt, uint32_t planes) {
    if (fmt == 0x26424741u && planes == 1u) {
        return &native_legacy_surface_plane_offset &&
               native_legacy_surface_plane_offset(surface, 0u) == 0u;
    }
    return true;
}

inline bool extIsBgra(uint32_t fmt, uint32_t planes) {
    return (fmt == 0x42475241u && planes == 0u) || (fmt == 0x26424741u && planes <= 1u);
}

inline bool extIsHalf(uint32_t fmt, uint32_t planes) {
    return (fmt == 0x52476841u && planes == 0u);
}

inline bool extValidateSurfaceLayout(OSObject *surface, uint32_t width, uint32_t height,
                                     uint64_t *outStride = nullptr) {
    if (!surface || !width || !height) return false;
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    const uint32_t fmt = native_legacy_surface_format(surface);
    const uint32_t planes = native_legacy_surface_planes(surface);
    if (!(extIsBgra(fmt, planes) || extIsHalf(fmt, planes))) return false;
    if (!extSurfacePlaneOffsetValid(surface, fmt, planes)) return false;
    const uint64_t stride = extSurfaceStride(surface, fmt, planes);
    const uint32_t bpp = extIsHalf(fmt, planes) ? 8u : 4u;
    if (native_legacy_surface_width(surface) < width ||
        native_legacy_surface_height(surface) < height ||
        stride > 0xffffu || (stride & 3u) != 0u ||
        !memory || !memory->metaCast("IOMemoryDescriptor") ||
        !native_legacy_surface_bounds_bpp(width, height, bpp, stride,
                                          native_legacy_surface_allocation(surface),
                                          memory->getLength())) {
        return false;
    }
    if (outStride) *outStride = stride;
    return true;
}

// Solid background-only swap: bit 31 updated & disabled, no active layer bits, no unknown bits
// (local helper to avoid depending on unmerged GopFramebuffer NativeLegacyRequest.h changes).
inline int extBackgroundOnlyState(uint32_t updated, uint32_t disabled, uint32_t background) {
    const uint32_t known = 0x8000000fU;
    if (((updated | disabled) & ~known) || (updated & ~disabled)) return 0;
    return (updated & 0x80000000U) != 0U && (disabled & 0x80000000U) != 0U && background != 0U;
}

// Explicit PoC D-cache clean for non-coherent SM8550 DPU SMMU DMA (XNU's clean_dcache64 is a barrier
// only under __ARM_COHERENT_IO__, see NativeLegacyDisplay.cpp cleanTopCache).
static void extCleanDcachePoC(uintptr_t base, uint64_t count) {
    if (!base || !count) return;
#if defined(__aarch64__)
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t step = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 0xfu);
    const uintptr_t start = base & ~(step - 1u);
    const uintptr_t end = base + static_cast<uintptr_t>(count);
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t a = start; a < end; a += step) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)base;
    (void)count;
#endif
}

static uint8_t *extHalfTable() {
    uint8_t *tbl = __atomic_load_n(&gExtHalfLut, __ATOMIC_ACQUIRE);
    if (tbl) return tbl;
    uint8_t *made = static_cast<uint8_t *>(IOMallocData(32768));
    if (!made) return nullptr;
    unsigned mode = 1;
    PE_parse_boot_argn("fb-half", &mode, sizeof(mode));
    const uint16_t *thresholds = (mode == 2u) ? native_half::kEncoded : native_half::kLinear;
    unsigned code = 0;
    for (unsigned bits = 0; bits < 32768u; ++bits) {
        while (code < 255u && bits >= thresholds[code]) ++code;
        made[bits] = (bits >= 0x7c00u) ? (bits == 0x7c00u ? 255u : 0u) : static_cast<uint8_t>(code);
    }
    uint8_t *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gExtHalfLut, &expected, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOFreeData(made, 32768);
        return expected;
    }
    return made;
}

static bool extConvertHalfToBgra(void *dst, uint64_t dstLen, uint64_t dstStride,
                                 const void *src, uint64_t srcLen, uint64_t srcStride,
                                 uint32_t w, uint32_t h) {
    const uint8_t *tbl = extHalfTable();
    if (!tbl || !w || !h) return false;
    if (dstStride < static_cast<uint64_t>(w) * 4u || srcStride < static_cast<uint64_t>(w) * 8u) return false;
    if (dstStride * (h - 1u) + static_cast<uint64_t>(w) * 4u > dstLen) return false;
    if (srcStride * (h - 1u) + static_cast<uint64_t>(w) * 8u > srcLen) return false;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *inRow = static_cast<const uint8_t *>(src) + srcStride * y;
        uint8_t *outRow = static_cast<uint8_t *>(dst) + dstStride * y;
        for (uint32_t x = 0; x < w; ++x) {
            uint64_t p = 0;
            memcpy(&p, inRow + static_cast<uint64_t>(x) * 8u, sizeof(p));
            const uint32_t r = static_cast<uint32_t>(p) & 0xffffu;
            const uint32_t g = static_cast<uint32_t>(p >> 16) & 0xffffu;
            const uint32_t b = static_cast<uint32_t>(p >> 32) & 0xffffu;
            const uint32_t rv = (r & 0x8000u) ? 0u : tbl[r];
            const uint32_t gv = (g & 0x8000u) ? 0u : tbl[g];
            const uint32_t bv = (b & 0x8000u) ? 0u : tbl[b];
            const uint32_t px = 0xff000000u | (rv << 16) | (gv << 8) | bv;
            memcpy(outRow + static_cast<uint64_t>(x) * 4u, &px, sizeof(px));
        }
    }
    return true;
}

__attribute__((noreturn, noinline, used))
void shengExtBackendGuard(unsigned slot, void *object, void *caller) {
    panic("ShengExternalDisplay: unimplemented IOMFB slot=%u obj=%p caller=%p conn=%u mode=%ux%u@%u",
          slot, object, caller,
          __atomic_load_n(&gExtStats[0], __ATOMIC_RELAXED),
          __atomic_load_n(&gExtStats[1], __ATOMIC_RELAXED),
          __atomic_load_n(&gExtStats[2], __ATOMIC_RELAXED),
          __atomic_load_n(&gExtStats[3], __ATOMIC_RELAXED));
}

} // namespace

class ShengExternalDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(ShengExternalDisplay)

    struct DirectSlot {
        OSObject *surface;
        IOMemoryDescriptor *memory;
        IOMemoryDescriptor *compMemory;
        uint32_t iova;
        uint64_t used;
        uint64_t anchorPhysical;
        ShengDpUbwc ubwc;
    };
    struct SwapInfo {
        uint32_t swapID;
        uint32_t pad;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");

    static constexpr uint8_t kRegDeferred = 0u;
    static constexpr uint8_t kRegPublishing = 1u;
    static constexpr uint8_t kRegDone = 2u;
    static constexpr uint8_t kSuperStopNone = 0u;
    static constexpr uint8_t kSuperStopping = 1u;
    static constexpr uint8_t kSuperStopDone = 2u;
    static constexpr uint8_t kMaxPlugRetryAttempts = 20u;

    bool logicalPM;
    bool connected;
    uint8_t regState_ = kRegDeferred;
    bool allowServiceRegister_ = false;
    bool stopping_ = false;
    volatile uint8_t superStopState_ = kSuperStopNone;
    bool hwOwned_ = false;
    bool pendingPlugRetry_ = false;
    bool pendingPlugAfterStop_ = false;
    bool pendingWake_ = false;
    uint8_t plugRetryAttempts_ = 0;
    uint8_t wakeRetryAttempts_ = 0;
    uint64_t pendingPlugToken_ = 0;
    uint64_t activePlugToken_ = 0;
    IOOptionBits deferredRegOptions_ = 0;
    bool pendingDpuStop;
    bool pendingScratch = false;
    bool transferred;
    bool kicking;
    bool rekick;
    bool displayChildAttached;
    IOPMPowerState pmStates[2];

    ShengDpTiming modes[kExtMaxModes];
    unsigned modeCount;
    unsigned activeModeIdx;
    ShengDpTiming activeMode;
    uint32_t activeTimingID;
    uint32_t activeWidth;
    uint32_t activeHeight;
    uint32_t vsyncHz;
    uint64_t vsyncInterval;
    uint32_t colorRemapMode;

    IOTimerEventSource *vblankTimer;
    IOTimerEventSource *vsyncFallbackTimer;
    IOTimerEventSource *fenceTimer;
    IOTimerEventSource *latchTimer;
    IOTimerEventSource *stopRetryTimer;
    IOTimerEventSource *plugRetryTimer;
    volatile uint64_t hwVblankAbs;
    volatile uint64_t hwVblankCont;
    volatile uint32_t hwVblankSeq;
    uint32_t lastHandledVblankSeq;
    uint64_t lastVsyncSent;

    DirectSlot directSlots[kExtDirectSlots];
    uint64_t *pageList;
    uint64_t directClock;
    int shownSlot;
    int pendingSlot;

    IOBufferMemoryDescriptor *scratchBuf;
    uint32_t scratchIova;
    uint32_t scratchBytes;
    uint32_t scratchStride;
    uint32_t scratchW;
    uint32_t scratchH;

    static constexpr unsigned kValidatedCap = 16;
    const OriginalLegacySwapRequest *volatile validated[kValidatedCap];
    const OriginalLegacySwapRequest *fenceFor;
    uint32_t fenceTarget;
    uint64_t fenceSince;
    bool fenceCaptured;

    const OriginalLegacySwapRequest *latchRequest;
    uint64_t latchStart;
    uint32_t latchFrameCount;

    static constexpr unsigned kSwapInfoRing = 6;
    SwapInfo swapInfo[kSwapInfoRing];
    unsigned swapInfoRead;
    unsigned swapInfoWrite;

    IOService *childDisplay;

    static bool putNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 32) {
        OSNumber *n = OSNumber::withNumber(value, bits);
        const bool ok = n && d->setObject(key, n);
        OSSafeReleaseNULL(n);
        return ok;
    }
    static bool putString(OSDictionary *d, const char *key, const char *value) {
        OSString *s = OSString::withCString(value);
        const bool ok = s && d->setObject(key, s);
        OSSafeReleaseNULL(s);
        return ok;
    }
    static OSDictionary *makePoint(uint32_t x, uint32_t y) {
        OSDictionary *d = OSDictionary::withCapacity(3);
        if (d && (!putNumber(d, "X", x) || !putNumber(d, "Y", y))) OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d, const char *key, uint32_t x, uint32_t y) {
        OSDictionary *v = makePoint(x, y);
        const bool ok = v && d->setObject(key, v);
        OSSafeReleaseNULL(v);
        return ok;
    }

    static void makeExternalUuid(uint8_t uuid[16]) {
        uint64_t seed = 0;
        if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
            OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
            if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
            chosen->release();
        }
        static const char label[] __attribute__((section("__DATA_CONST,__const"))) = "sheng-external-dp-0";
        uint64_t h = 0xcbf29ce484222325ull;
        for (unsigned i = 0; i < 8u; ++i) h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
        for (unsigned half = 0; half < 2u; ++half) {
            for (const char *c = label; *c; ++c) h = (h ^ static_cast<uint8_t>(*c)) * 0x100000001b3ull;
            h = (h ^ half) * 0x100000001b3ull;
            for (unsigned i = 0; i < 8u; ++i) uuid[half * 8u + i] = static_cast<uint8_t>(h >> (8u * i));
        }
        uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0fu) | 0x50u);
        uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3fu) | 0x80u);
    }

    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if (!request) return false;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            if (__atomic_load_n(&validated[i], __ATOMIC_ACQUIRE) == request) return true;
        }
        return false;
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if (!request || isValidated(request)) return;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            const OriginalLegacySwapRequest *expected = nullptr;
            if (__atomic_compare_exchange_n(&validated[i], &expected, request, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                return;
            }
        }
        __atomic_store_n(&validated[0], request, __ATOMIC_RELEASE);
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {
        if (!request) return;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            const OriginalLegacySwapRequest *expected = request;
            (void)__atomic_compare_exchange_n(&validated[i], &expected, nullptr, false,
                                              __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    void clearValidated() {
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            __atomic_store_n(&validated[i], nullptr, __ATOMIC_RELEASE);
        }
    }

    bool vsyncWanted() const {
        const void *head = nullptr;
        memcpy(&head, reinterpret_cast<const unsigned char *>(this) + kLegacyVsyncClients, sizeof(head));
        return head != nullptr;
    }

    bool ensureScratch(uint32_t w, uint32_t h) {
        if (!w || !h) return false;
        if (!&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state >> 31)) return false;
        const uint32_t stride = (w * 4u + 63u) & ~63u;
        const uint32_t align  = (PAGE_SIZE > 16384u) ? static_cast<uint32_t>(PAGE_SIZE) : 16384u;
        const uint64_t bytes64 = (static_cast<uint64_t>(stride) * h + (align - 1u)) &
                                 ~static_cast<uint64_t>(align - 1u);
        if (!bytes64 || bytes64 > static_cast<uint64_t>(kExtMaxPages) * 4096u) return false;
        const uint32_t bytes = static_cast<uint32_t>(bytes64);

        if (scratchBuf && scratchIova && scratchBytes >= bytes && scratchW == w && scratchH == h) {
            return true;
        }
        if (scratchIova) {
            // Never unmap/replace scratch slot 7 while DPU hardware may still be fetching from it.
            if (pendingDpuStop || sheng_dp_dpu_is_active()) return false;
            native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            scratchIova = 0;
        }
        OSSafeReleaseNULL(scratchBuf);

        scratchBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, align);
        if (!scratchBuf) return false;
        void *va = scratchBuf->getBytesNoCopy();
        if (!va) {
            OSSafeReleaseNULL(scratchBuf);
            return false;
        }
        bzero(va, bytes);
        extCleanDcachePoC(reinterpret_cast<uintptr_t>(va), bytes);

        const unsigned pageCount = bytes / 4096u;
        if (!pageList || pageCount > kExtMaxPages) {
            OSSafeReleaseNULL(scratchBuf);
            return false;
        }
        for (unsigned i = 0; i < pageCount; ++i) {
            IOByteCount segLen = 0;
            const uint64_t pa = scratchBuf->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u,
                                                               &segLen, kIOMemoryMapperNone);
            if (!pa || segLen < 4096u || (pa & 4095u) || pa >= (1ULL << 36)) {
                OSSafeReleaseNULL(scratchBuf);
                return false;
            }
            pageList[i] = pa;
        }
        const uint32_t iova = native_ufs_dpu_map(kExtScratchSlot, pageList, pageCount);
        if (!iova) {
            OSSafeReleaseNULL(scratchBuf);
            return false;
        }
        scratchIova   = iova;
        scratchBytes  = bytes;
        scratchStride = stride;
        scratchW      = w;
        scratchH      = h;
        return true;
    }

    static void releaseDirectSlotArray(DirectSlot slots[kExtDirectSlots]) {
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            DirectSlot &s = slots[k];
            if (s.surface) {
                if (&native_dpu_set_scanout_slot) native_dpu_set_scanout_slot(kExtSmmuSlotBase + k, 0u);
                if (&native_ufs_dpu_map) native_ufs_dpu_map(kExtSmmuSlotBase + k, nullptr, 0);
                if (s.compMemory) {
                    s.compMemory->complete();
                    s.compMemory->release();
                }
                if (s.memory) {
                    s.memory->complete();
                    s.memory->release();
                }
                s.surface->release();
                s = {};
            }
        }
    }

    struct PinnedHwReaperState {
        IOLock *volatile lock;
        bool workerRunning;
        bool armed;
        DirectSlot directSlots[kExtDirectSlots];
        IOBufferMemoryDescriptor *scratchBuf;
        uint32_t scratchIova;
        IOService *ownerToken;
    };

    static PinnedHwReaperState sPinnedReaper;

    static bool ensurePinnedHwReaperReady() {
        PinnedHwReaperState &r = sPinnedReaper;
        IOLock *lock = __atomic_load_n(&r.lock, __ATOMIC_ACQUIRE);
        if (!lock) {
            IOLock *cand = IOLockAlloc();
            if (!cand) return false;
            IOLock *expected = nullptr;
            if (!__atomic_compare_exchange_n(&r.lock, &expected, cand, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                IOLockFree(cand);
                lock = expected;
            } else {
                lock = cand;
            }
        }
        IOLockLock(lock);
        if (!r.workerRunning) {
            thread_t th = nullptr;
            if (kernel_thread_start(&ShengExternalDisplay::pinnedHwReaperThread, nullptr, &th) != KERN_SUCCESS) {
                IOLockUnlock(lock);
                return false;
            }
            if (th) thread_deallocate(th);
            r.workerRunning = true;
        }
        IOLockUnlock(lock);
        return true;
    }

    static void pinnedHwReaperThread(void *, wait_result_t) {
        PinnedHwReaperState &r = sPinnedReaper;
        IOLock *lock = __atomic_load_n(&r.lock, __ATOMIC_ACQUIRE);
        for (;;) {
            IOLockLock(lock);
            while (!r.armed) {
                IOLockSleep(lock, &r.armed, THREAD_UNINT);
            }
            DirectSlot slots[kExtDirectSlots];
            for (unsigned k = 0; k < kExtDirectSlots; ++k) {
                slots[k] = r.directSlots[k];
                r.directSlots[k] = {};
            }
            IOBufferMemoryDescriptor *sbuf = r.scratchBuf;
            const uint32_t siova = r.scratchIova;
            IOService *owner = r.ownerToken;
            r.scratchBuf = nullptr;
            r.scratchIova = 0;
            r.ownerToken = nullptr;
            r.armed = false;
            IOLockUnlock(lock);

            for (;;) {
                if (sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active()) break;
                IOSleep(50);
            }
            releaseDirectSlotArray(slots);
            if (siova && &native_ufs_dpu_map) {
                native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            }
            OSSafeReleaseNULL(sbuf);
            if (&sheng_ext_display_on_stop) sheng_ext_display_on_stop(owner, false);
            IOLog("sheng ext: deferred pinned hw reaper completed\n");
        }
    }

    void releaseDirectSlots() {
        releaseDirectSlotArray(directSlots);
        shownSlot = -1;
        pendingSlot = -1;
    }

    bool tryStopDpuAndReleaseSlots() {
        if (sheng_dp_dpu_stop()) {
            pendingDpuStop = false;
            if (stopRetryTimer) stopRetryTimer->cancelTimeout();
            releaseDirectSlots();
            return true;
        }
        pendingDpuStop = true;
        if (stopRetryTimer) stopRetryTimer->setTimeoutMS(100);
        return false;
    }

    static void stopRetryFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<ShengExternalDisplay *>(owner);
        if (!self || !self->pendingDpuStop) return;
        if (self->tryStopDpuAndReleaseSlots()) {
            IOLog("sheng ext: deferred dpu stop completed\n");
            if ((self->pendingPlugAfterStop_ || self->pendingPlugRetry_) &&
                !__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) && !self->connected) {
                const uint64_t tok = self->pendingPlugToken_;
                self->pendingPlugAfterStop_ = false;
                if (sheng_dp_is_ready() && (tok == 0u || sheng_dp_hotplug_current(self, true, tok))) {
                    self->handleHotplugOnGate(true, tok);
                } else {
                    self->cancelPlugRetry();
                }
            }
        }
    }

    void cancelPlugRetry() {
        pendingPlugRetry_ = false;
        pendingPlugAfterStop_ = false;
        pendingWake_ = false;
        plugRetryAttempts_ = 0;
        wakeRetryAttempts_ = 0;
        pendingPlugToken_ = 0;
        if (plugRetryTimer) plugRetryTimer->cancelTimeout();
    }

    void deferPlugUntilDpuStop(uint64_t token) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        if (token != 0u && token != pendingPlugToken_) {
            plugRetryAttempts_ = 0;
        }
        pendingPlugAfterStop_ = true;
        pendingPlugRetry_ = false;
        pendingPlugToken_ = token;
        if (plugRetryTimer) plugRetryTimer->cancelTimeout();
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
        if (plugRetryTimer) plugRetryTimer->setTimeoutMS(150);
    }

    static void plugRetryFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<ShengExternalDisplay *>(owner);
        if (!self || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) return;
        if (self->pendingWake_) {
            if (!self->connected) {
                self->pendingWake_ = false;
                self->wakeRetryAttempts_ = 0;
            } else if (dispClockReady() && sheng_dp_set_sink_power(true)) {
                self->pendingWake_ = false;
                self->wakeRetryAttempts_ = 0;
                self->armFallbackVsync();
                return;
            } else if (self->wakeRetryAttempts_ < kMaxPlugRetryAttempts) {
                ++self->wakeRetryAttempts_;
                if (self->plugRetryTimer) self->plugRetryTimer->setTimeoutMS(150);
                return;
            } else {
                self->pendingWake_ = false;
                return;
            }
        }
        if (!self->pendingPlugRetry_ || self->connected) return;
        const uint64_t tok = self->pendingPlugToken_;
        if (!sheng_dp_is_ready() || (tok != 0u && !sheng_dp_hotplug_current(self, true, tok))) {
            self->cancelPlugRetry();
            return;
        }
        self->handleHotplugOnGate(true, tok);
    }

    bool directSlotMatchesUbwc(const DirectSlot &s) const {
        if (&native_dpu_ubwc_companion_matches_layout) {
            return native_dpu_ubwc_companion_matches_layout(
                s.anchorPhysical, s.compMemory, s.ubwc.active != 0u,
                s.ubwc.total_bytes, s.ubwc.pixel_offset, s.ubwc.pixel_pitch, s.ubwc.flag_pitch);
        }
        if (&native_dpu_ubwc_companion_matches &&
            !native_dpu_ubwc_companion_matches(s.anchorPhysical, s.compMemory, s.ubwc.active != 0u)) {
            return false;
        }
        if (s.ubwc.active != 0u) {
            if (!&native_dpu_query_ubwc_surface) return false;
            uint32_t uTotal = 0u, uOff = 0u, uPitch = 0u, uFlag = 0u;
            if (!native_dpu_query_ubwc_surface(s.anchorPhysical, &uTotal, &uOff, &uPitch, &uFlag) ||
                uTotal != s.ubwc.total_bytes || uOff != s.ubwc.pixel_offset ||
                uPitch != s.ubwc.pixel_pitch || uFlag != s.ubwc.flag_pitch) {
                return false;
            }
        } else if (&native_dpu_ubwc_ready && native_dpu_ubwc_ready()) {
            if (!&native_dpu_query_ubwc_surface ||
                native_dpu_query_ubwc_surface(s.anchorPhysical, nullptr, nullptr, nullptr, nullptr)) {
                return false;
            }
        }
        return true;
    }

    int mapDirectSlot(OSObject *surface, IOMemoryDescriptor *memory) {
        if (!pageList || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state >> 31)) {
            return -1;
        }
        ++directClock;
        int pick = -1;
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            if (directSlots[k].surface == surface && directSlots[k].memory == memory) {
                if (directSlotMatchesUbwc(directSlots[k])) {
                    directSlots[k].used = directClock;
                    return static_cast<int>(k);
                }
                if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot) {
                    // Keep the live/pending stale slot pinned for retirement; skip it and map
                    // current backing into another free/LRU slot.
                    continue;
                }
                if (pick < 0) pick = static_cast<int>(k);
            }
        }
        if (pick < 0) {
            for (unsigned k = 0; k < kExtDirectSlots; ++k) {
                if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot) continue;
                if (pick < 0 || !directSlots[k].surface ||
                    (directSlots[pick].surface && directSlots[k].used < directSlots[pick].used)) {
                    pick = static_cast<int>(k);
                }
            }
        }
        if (pick < 0) return -1;

        const unsigned smmuSlot = kExtSmmuSlotBase + static_cast<unsigned>(pick);
        DirectSlot &slot = directSlots[pick];
        if (slot.surface) {
            if (!native_ufs_dpu_map(smmuSlot, nullptr, 0)) return -1;
            if (&native_dpu_set_scanout_slot) native_dpu_set_scanout_slot(smmuSlot, 0u);
            if (slot.compMemory) {
                slot.compMemory->complete();
                OSSafeReleaseNULL(slot.compMemory);
            }
            slot.memory->complete();
            OSSafeReleaseNULL(slot.memory);
            OSSafeReleaseNULL(slot.surface);
            slot = {};
        }

        const IOByteCount memLen = memory->getLength();
        if (!memLen || memLen > static_cast<IOByteCount>(kExtMaxPages) * 4096u) return -1;
        const bool ubwcReady = (&native_dpu_ubwc_ready && native_dpu_ubwc_ready());
        if (memory->prepare() != kIOReturnSuccess) return ubwcReady ? -2 : -1;

        IOByteCount seg0Len = 0;
        const addr64_t anchorPa = memory->getPhysicalSegment(0, &seg0Len, kIOMemoryMapperNone);
        IOMemoryDescriptor *compMem = nullptr;
        ShengDpUbwc ubwc = {};
        if (ubwcReady) {
            if (!anchorPa || (anchorPa & 0xfffu)) {
                memory->complete();
                return -2;
            }
            if (&native_dpu_retain_ubwc_companion) {
                uint32_t uTotal = 0u, uOff = 0u, uPitch = 0u, uFlag = 0u;
                if (native_dpu_retain_ubwc_companion(anchorPa, &compMem, &uTotal, &uOff, &uPitch, &uFlag)) {
                    IOMemoryDescriptor *checkMem = compMem ? compMem : memory;
                    if (sheng_dp_ubwc_covers(uTotal, uOff, uPitch, uFlag, activeWidth, activeHeight) &&
                        checkMem->getLength() >= uTotal &&
                        checkMem->getLength() <= static_cast<IOByteCount>(kExtMaxPages) * 4096u) {
                        ubwc = {static_cast<uint8_t>(1u), uOff, uPitch, uFlag, uTotal};
                    } else {
                        // Registered UBWC companion cannot fit or cover the active mode:
                        // never scan the compressed surface out as linear BGRA.
                        if (compMem) {
                            compMem->complete();
                            compMem->release();
                            compMem = nullptr;
                        }
                        memory->complete();
                        return -2;
                    }
                } else if (!&native_dpu_query_ubwc_surface ||
                           native_dpu_query_ubwc_surface(anchorPa, nullptr, nullptr, nullptr, nullptr)) {
                    // Registered UBWC companion failed retain/prepare, or layout cannot be verified: forbid linear scanout.
                    memory->complete();
                    return -2;
                }
            } else if (!&native_dpu_query_ubwc_surface ||
                       native_dpu_query_ubwc_surface(anchorPa, nullptr, nullptr, nullptr, nullptr)) {
                // UBWC retain hook is absent and linear layout cannot be positively verified: forbid linear scanout.
                memory->complete();
                return -2;
            }
        }

        IOMemoryDescriptor *mapMem = compMem ? compMem : memory;
        const IOByteCount mapLen = mapMem->getLength();
        unsigned count = 0;
        bool ok = (mapLen > 0 && mapLen <= static_cast<IOByteCount>(kExtMaxPages) * 4096u);
        for (IOByteCount off = 0; off < mapLen && ok; ) {
            IOByteCount segLen = 0;
            const addr64_t pa = mapMem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfffu) || !segLen || pa >= (1ULL << 36) ||
                (segLen < mapLen - off && (segLen & 0xfffu))) {
                ok = false;
                break;
            }
            for (IOByteCount at = 0; at < segLen && off + at < mapLen; at += 4096u) {
                if (count >= kExtMaxPages || at >= (1ULL << 36) - pa) { ok = false; break; }
                pageList[count++] = pa + at;
            }
            off += segLen;
        }
        const uint32_t iova = ok ? native_ufs_dpu_map(smmuSlot, pageList, count) : 0u;
        if (!iova) {
            if (compMem) {
                compMem->complete();
                compMem->release();
            }
            memory->complete();
            return ubwc.active ? -2 : -1;
        }
        surface->retain();
        memory->retain();
        slot.surface        = surface;
        slot.memory         = memory;
        slot.compMemory     = compMem;
        slot.iova           = iova;
        slot.used           = directClock;
        slot.anchorPhysical = anchorPa;
        slot.ubwc           = ubwc;
        if (&native_dpu_set_scanout_slot) native_dpu_set_scanout_slot(smmuSlot, anchorPa);
        return pick;
    }

    bool publishEdidProperties() {
        ShengDpTiming raw[kExtMaxModes];
        const unsigned rawCount = sheng_dp_get_modes(raw, kExtMaxModes);
        const uint32_t maxPclk = sheng_dp_max_pclk_khz();

        modeCount = 0;
        for (unsigned i = 0; i < rawCount && modeCount < kExtMaxModes; ++i) {
            const auto &m = raw[i];
            if (m.h_active < 320u || m.v_active < 240u || (m.h_active & 1u) ||
                m.h_active > 3840u || m.v_active > 2160u) {
                continue;
            }
            const uint64_t stride = (static_cast<uint64_t>(m.h_active) * 4u + 63u) & ~63ull;
            if (stride * m.v_active > static_cast<uint64_t>(kExtMaxPages) * 4096u) continue;
            if (maxPclk && m.pixel_clock_khz > maxPclk) continue;
            modes[modeCount++] = m;
        }
        if (modeCount == 0u) {
            ShengDpTiming cur = {};
            if (sheng_dp_get_active_mode(&cur) && cur.h_active && cur.v_active) {
                modes[modeCount++] = cur;
            } else {
                modes[modeCount++] = ShengDpTiming{148500u, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 1};
            }
        }

        activeModeIdx = 0;
        for (unsigned i = 0; i < modeCount; ++i) {
            if (modes[i].preferred) { activeModeIdx = i; break; }
        }
        ShengDpTiming resume = {};
        if (sheng_dp_get_resume_mode(&resume)) {
            const int at = sheng_dp_find_mode(modes, modeCount, &resume);
            if (at >= 0) activeModeIdx = static_cast<unsigned>(at);
        }
        activeMode     = modes[activeModeIdx];
        activeTimingID = static_cast<uint32_t>(kExtTimingBase + activeModeIdx);
        activeWidth    = activeMode.h_active;
        activeHeight   = activeMode.v_active;
        vsyncHz        = activeMode.refresh_hz ? activeMode.refresh_hz : 60u;
        nanoseconds_to_absolutetime(1000000000ull / vsyncHz, &vsyncInterval);

        char mfg[4] = {};
        char name[16] = {};
        uint16_t prodId = 0;
        uint8_t wCm = 0, hCm = 0;
        sheng_dp_get_identity(mfg, &prodId, &wCm, &hCm, name);
        if (!mfg[0]) { mfg[0] = 'D'; mfg[1] = 'P'; mfg[2] = 'X'; mfg[3] = 0; }
        if (!name[0]) strlcpy(name, "External DP", sizeof(name));

        // Use IOAV colorimetry 1 (standard 8-bit sRGB) rather than 16 (NativeRGB): on external
        // displays (isMainDisplay() == false), macOS 27.3 QuartzCore maps Colorimetry=16 to
        // RGBCalibrated_8bit (enum 13), setting supportsExtendedColors=1 and allocating 2-plane
        // 10-bit 'b3a8' (MTLPixelFormatRGB10A8_2P_XR10 = 550), which NativeMetal does not map
        // and causes WindowServer to abort. Colorimetry=1 selects RGB_8bit -> 32-bit 'BGRA' (80).
        OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
        OSArray *colors = OSArray::withCapacity(1);
        OSArray *timingColors = OSArray::withCapacity(1);
        OSArray *timings = OSArray::withCapacity(modeCount);
        OSDictionary *attributes = OSDictionary::withCapacity(16);
        OSDictionary *product = OSDictionary::withCapacity(8);
        OSDictionary *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white = makePoint(20493, 21561);
        OSDictionary *transport = OSDictionary::withCapacity(2);
        OSDictionary *source = OSDictionary::withCapacity(6);
        OSDictionary *scaling = OSDictionary::withCapacity(2);

        bool done = false;
        do {
            if (!color || !colors || !timingColors || !timings || !attributes ||
                !product || !chromaticity || !white || !transport || !source || !scaling) break;

            auto setElemId = [](OSObject *elem, uint64_t id, uint32_t score) {
                uint8_t *base = reinterpret_cast<uint8_t *>(elem);
                memcpy(base + kIOAVElementID, &id, 8);
                memcpy(base + kIOAVElementScore, &score, 4);
            };
            setElemId(color, kExtColorID, static_cast<uint32_t>(kExtColorID));
            if (!colors->setObject(color) || !timingColors->setObject(color)) break;

            bool timingsOk = true;
            for (unsigned i = 0; i < modeCount; ++i) {
                const auto &m = modes[i];
                uint8_t td[80] = {};
                auto putW = [&](unsigned off, uint32_t val) { memcpy(td + off, &val, 4); };
                const uint32_t hTotal = static_cast<uint32_t>(m.h_active) + m.h_blank;
                const uint32_t vTotal = static_cast<uint32_t>(m.v_active) + m.v_blank;
                const uint32_t hBp = (m.h_blank > m.h_front_porch + m.h_sync_width)
                    ? static_cast<uint32_t>(m.h_blank - m.h_front_porch - m.h_sync_width) : 16u;
                const uint32_t vBp = (m.v_blank > m.v_front_porch + m.v_sync_width)
                    ? static_cast<uint32_t>(m.v_blank - m.v_front_porch - m.v_sync_width) : 4u;
                const uint32_t hz = m.refresh_hz ? m.refresh_hz : 60u;

                putW(4,  hTotal);
                putW(8,  m.h_active);
                putW(12, m.h_sync_width);
                putW(16, hBp);
                putW(20, m.h_front_porch);
                putW(28, m.h_sync_neg ? 0u : 1u);
                putW(36, vTotal);
                putW(40, m.v_active);
                putW(44, m.v_sync_width);
                putW(48, vBp);
                putW(52, m.v_front_porch);
                putW(56, hz << 16);
                putW(68, m.pixel_clock_khz * 1000u);

                OSObject *te = native_legacy_ioav_timing(td, 2, 4);
                if (!te) { timingsOk = false; break; }
                const uint64_t tid = kExtTimingBase + i;
                const uint32_t score = (i == activeModeIdx) ? 200000u : (100000u - i);
                setElemId(te, tid, score);
                native_legacy_ioav_timing_colors(te, timingColors);
                if (!timings->setObject(te)) { te->release(); timingsOk = false; break; }
                te->release();
            }
            if (!timingsOk) break;

            if (!putString(product, "ManufacturerID", mfg) ||
                !putNumber(product, "ProductID", prodId) ||
                !putNumber(product, "SerialNumber", 0) ||
                !putString(product, "ProductName", name)) break;

            if (!putPoint(chromaticity, "Red", 41943, 21627) ||
                !putPoint(chromaticity, "Green", 19661, 39322) ||
                !putPoint(chromaticity, "Blue", 9830, 3932) ||
                !putNumber(white, "Gamma", 144179)) break;

            if (!attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) ||
                !attributes->setObject("ProductAttributes", product) ||
                !attributes->setObject("Chromaticity", chromaticity) ||
                !attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue) ||
                !attributes->setObject("DefaultWhitePoint", white) ||
                !attributes->setObject("SupportsStandby", kOSBooleanTrue) ||
                !putNumber(attributes, "ContinuousFrequencySupport", 3) ||
                !putNumber(attributes, "NativeFormatHorizontalPixels", activeWidth) ||
                !putNumber(attributes, "NativeFormatVerticalPixels", activeHeight) ||
                !putNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(activeWidth) << 16) / activeHeight)) break;

            if (wCm && hCm) {
                putNumber(attributes, "MaxHorizontalImageSize", wCm);
                putNumber(attributes, "MaxVerticalImageSize", hCm);
            }
            if (!putString(transport, "Upstream", "DisplayPort") ||
                !putString(transport, "Downstream", "DisplayPort")) break;
            if (!putNumber(source, "MaxSrcBufferWidth", 16384) ||
                !putNumber(source, "MaxSrcBufferHeight", 16384) ||
                !putNumber(source, "MaxSrcRectWidth", 8192) ||
                !putNumber(source, "MaxSrcRectTotal", 0) ||
                !putNumber(source, "IOMFBMaxCompressedSizeInBytes", 0)) break;
            if (!putNumber(scaling, "RGBLayer_MinScaleFraction", 1) ||
                !putNumber(scaling, "RGBLayer_MaxScale", 1)) break;

            done = setProperty("DisplayAttributes", attributes) &&
                   setProperty("Transport", transport) &&
                   setProperty("ColorElements", colors) &&
                   setProperty("TimingElements", timings) &&
                   setProperty("IOMFBMaxSrcPixels", source) &&
                   setProperty("IOMFBScalingLimits", scaling);
        } while (false);

        OSSafeReleaseNULL(attributes);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(chromaticity);
        OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling);
        OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);
        OSSafeReleaseNULL(timingColors);
        OSSafeReleaseNULL(color);

        uint8_t edid[512] = {};
        const unsigned edidLen = sheng_dp_get_edid(edid, sizeof(edid));
        if (edidLen >= 128u) {
            OSData *edidData = OSData::withBytes(edid, edidLen);
            if (edidData) {
                setProperty("NativeDisplayEDID", edidData);
                if (childDisplay) {
                    childDisplay->setProperty("IODisplayEDID", edidData);
                    childDisplay->setProperty("DisplayVendorID", static_cast<unsigned long long>((edid[8] << 8) | edid[9]), 32);
                    childDisplay->setProperty("DisplayProductID", static_cast<unsigned long long>(edid[10] | (edid[11] << 8)), 32);
                } else if (!displayChildAttached) {
                    displayChildAttached = true;
                    retain();
                    thread_t th = nullptr;
                    if (kernel_thread_start(attachChildDisplayThread, this, &th) == KERN_SUCCESS && th) {
                        thread_deallocate(th);
                    } else {
                        displayChildAttached = false;
                        release();
                    }
                }
                edidData->release();
            }
        }
        return done;
    }

    static void attachChildDisplayThread(void *ctx, wait_result_t) {
        auto *self = static_cast<ShengExternalDisplay *>(ctx);
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *obj = (loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError)
                            ? OSMetaClass::allocClassWithName("IODisplay")
                            : nullptr;
        IOService *disp = OSDynamicCast(IOService, obj);
        bool attached = false;
        if (disp && disp->init()) {
            disp->setName("ExternalDisplay");
            if (IOWorkLoop *loop = self->getWorkLoop()) {
                loop->runAction([](OSObject *owner, void *a0, void *a1, void *, void *) -> IOReturn {
                    auto *s = static_cast<ShengExternalDisplay *>(owner);
                    auto *d = static_cast<IOService *>(a0);
                    auto *outAttached = static_cast<bool *>(a1);
                    if (!__atomic_load_n(&s->stopping_, __ATOMIC_ACQUIRE) && !s->childDisplay) {
                        OSObject *edidObj = s->copyProperty("NativeDisplayEDID");
                        OSData *edid = OSDynamicCast(OSData, edidObj);
                        if (edid && edid->getLength() >= 128u) {
                            const uint8_t *b = static_cast<const uint8_t *>(edid->getBytesNoCopy());
                            d->setProperty("IODisplayEDID", edid);
                            d->setProperty("DisplayVendorID", static_cast<unsigned long long>((b[8] << 8) | b[9]), 32);
                            d->setProperty("DisplayProductID", static_cast<unsigned long long>(b[10] | (b[11] << 8)), 32);
                            if (d->attach(s)) {
                                d->retain();
                                s->childDisplay = d;
                                *outAttached = true;
                                OSSafeReleaseNULL(edidObj);
                                return kIOReturnSuccess;
                            }
                        }
                        OSSafeReleaseNULL(edidObj);
                    }
                    if (!s->childDisplay) s->displayChildAttached = false;
                    return kIOReturnSuccess;
                }, self, disp, &attached);
            }
        } else if (IOWorkLoop *loop = self->getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *s = static_cast<ShengExternalDisplay *>(owner);
                if (!s->childDisplay) s->displayChildAttached = false;
                return kIOReturnSuccess;
            }, self);
        }
        IOLog("sheng ext: IODisplay %u (kext %d)\n", attached ? 1u : 0u, (int)loaded);
        OSSafeReleaseNULL(obj);
        self->release();
        thread_terminate(current_thread());
    }

    static void extVblankIsr(uint64_t absTime, uint64_t contTime, void *ctx) {
        auto *self = static_cast<ShengExternalDisplay *>(ctx);
        if (!self || !self->vblankTimer) return;
        self->hwVblankAbs = absTime;
        self->hwVblankCont = contTime;
        __atomic_fetch_add(&self->hwVblankSeq, 1u, __ATOMIC_RELEASE);
        self->vblankTimer->setTimeoutUS(1);
    }

    static void vblankTimerFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<ShengExternalDisplay *>(owner)->handleVblankOnGate();
    }

    void handleVblankOnGate() {
        const uint32_t seq = __atomic_load_n(&hwVblankSeq, __ATOMIC_ACQUIRE);
        if (seq == lastHandledVblankSeq) return;
        lastHandledVblankSeq = seq;

        const uint64_t absT = hwVblankAbs ? hwVblankAbs : mach_absolute_time();
        const uint64_t contT = hwVblankCont ? hwVblankCont : mach_continuous_time();

        if (connected && vsyncWanted()) {
            lastVsyncSent = absT;
            native_legacy_vsync_notify(this, absT, contT, vsyncInterval);
            __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        }
        checkLatchComplete();
    }

    static void fallbackVsyncFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<ShengExternalDisplay *>(owner)->fallbackVsyncTick();
    }

    void fallbackVsyncTick() {
        if (!connected || !vsyncWanted()) return;
        const uint64_t now = mach_absolute_time();
        if (!lastVsyncSent || now - lastVsyncSent >= 2 * vsyncInterval) {
            lastVsyncSent = now;
            native_legacy_vsync_notify(this, now, mach_continuous_time(), vsyncInterval);
            __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        }
        if (vsyncFallbackTimer) vsyncFallbackTimer->setTimeoutUS(static_cast<UInt32>(2000000u / (vsyncHz ? vsyncHz : 60u)));
    }

    void armFallbackVsync() {
        if (vsyncFallbackTimer && connected && vsyncWanted()) {
            vsyncFallbackTimer->setTimeoutUS(static_cast<UInt32>(2000000u / (vsyncHz ? vsyncHz : 60u)));
        }
    }

    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        if (fenceFor != request) {
            fenceFor = request;
            fenceTarget = 0;
            fenceSince = 0;
            fenceCaptured = false;
        }
        if (!&native_adreno_fences) {
            fenceFor = nullptr;
            return true;
        }
        uint32_t submitted = 0, retired = 0;
        const bool known = native_adreno_fences(&submitted, &retired);
        if (known && !fenceCaptured) {
            fenceTarget = submitted;
            fenceCaptured = true;
        }
        if (known && static_cast<int32_t>(retired - fenceTarget) >= 0) {
            fenceFor = nullptr;
            return true;
        }
        if (!fenceSince) fenceSince = mach_absolute_time();
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fenceSince, &ns);
        if (fenceTimer) fenceTimer->setTimeoutUS(ns >= 250000000ull ? 8000 : 200);
        return false;
    }

    static void fenceTimerFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<ShengExternalDisplay *>(owner);
        self->transferred = false;
        self->kickSwapQueue();
    }

    static void latchTimerFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<ShengExternalDisplay *>(owner)->checkLatchComplete();
    }

    void checkLatchComplete() {
        if (!latchRequest) return;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - latchStart, &ns);
        const bool pending = sheng_dp_dpu_flush_pending();
        const uint32_t curFc = sheng_dp_dpu_frame_count();
        if (connected && (pending || curFc == latchFrameCount)) {
            if (latchTimer) latchTimer->setTimeoutUS(ns >= 50000000ull ? 8000 : 1000);
            return;
        }
        if (latchTimer) latchTimer->cancelTimeout();
        if (pendingSlot >= 0) {
            shownSlot = pendingSlot;
            pendingSlot = -1;
            pendingScratch = false;
        } else if (pendingScratch) {
            shownSlot = -1;
            pendingScratch = false;
        }
        const OriginalLegacySwapRequest *req = latchRequest;
        latchRequest = nullptr;
        finishTransfer(req);
    }

    void finishTransfer(const OriginalLegacySwapRequest *request) {
        if (activateOnlyPendingSwap(request)) {
            removeValidated(request);
            IOMobileFramebufferLegacy::completeCurrentSwap();
            __atomic_fetch_add(&gExtStats[9], 1u, __ATOMIC_RELAXED);
        }
        transferred = false;
        kickSwapQueue();
    }

    static bool dispClockReady() {
        if (&sheng_system_sleeping && __atomic_load_n(&sheng_system_sleeping, __ATOMIC_ACQUIRE) != 0u) {
            return false;
        }
        if (&sheng_display_standby_wait_awake) {
            return sheng_display_standby_wait_awake();
        }
        return true;
    }

    void kickOnce() {
        if (!logicalPM || !connected || pendingDpuStop || transferred) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!request || !isValidated(request)) return;
        if (!dispClockReady()) {
            finishTransfer(request);
            return;
        }

        auto bytes = reinterpret_cast<const unsigned char *>(request);
        OSObject *surface = nullptr;
        memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));

        if (!surface) {
            uint32_t masks[3] = {};
            memcpy(masks, bytes + kRequestMasks, sizeof(masks));
            if (native_legacy_blank_state(masks[0], masks[1], masks[2]) &&
                ensureScratch(activeWidth, activeHeight)) {
                const uint32_t fcBefore = sheng_dp_dpu_frame_count();
                if (sheng_dp_dpu_flip(scratchIova, scratchStride, activeWidth, activeHeight, true)) {
                    transferred = true;
                    pendingSlot = -1;
                    pendingScratch = true;
                    latchRequest = request;
                    latchStart = mach_absolute_time();
                    latchFrameCount = fcBefore;
                    __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
                    if (latchTimer) latchTimer->setTimeoutUS(2000);
                    return;
                }
            }
            transferred = true;
            finishTransfer(request);
            return;
        }

        if (!gpuWrote(request)) {
            transferred = true;
            return;
        }

        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        if (!memory) { finishTransfer(request); return; }

        const uint32_t fmt = native_legacy_surface_format(surface);
        const uint32_t planes = native_legacy_surface_planes(surface);
        uint64_t srcStride = 0;
        if (!extValidateSurfaceLayout(surface, activeWidth, activeHeight, &srcStride)) {
            finishTransfer(request);
            return;
        }
        const uint64_t allocBytes = native_legacy_surface_allocation(surface);
        const bool isHalf = extIsHalf(fmt, planes);

        if (extIsBgra(fmt, planes)) {
            const int slotIdx = mapDirectSlot(surface, memory);
            if (slotIdx == -2) {
                // Registered UBWC surface could not be mapped; forbid linear CPU scratch fallback.
                finishTransfer(request);
                return;
            }
            if (slotIdx >= 0) {
                const DirectSlot &ds = directSlots[slotIdx];
                const ShengDpUbwc *u = ds.ubwc.active ? &ds.ubwc : nullptr;
                const uint32_t effStride = u ? u->pixel_pitch : static_cast<uint32_t>(srcStride);
                const uint32_t fcBefore = sheng_dp_dpu_frame_count();
                if (sheng_dp_dpu_flip_ubwc(ds.iova, effStride, activeWidth, activeHeight, false, u)) {
                    transferred = true;
                    pendingSlot = slotIdx;
                    pendingScratch = false;
                    latchRequest = request;
                    latchStart = mach_absolute_time();
                    latchFrameCount = fcBefore;
                    __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
                    if (latchTimer) latchTimer->setTimeoutUS(2000);
                    return;
                }
                if (u != nullptr) {
                    // Never fall back to linear CPU scratch copy for a compressed UBWC surface.
                    finishTransfer(request);
                    return;
                }
            } else if (&native_dpu_ubwc_ready && native_dpu_ubwc_ready()) {
                // UBWC is active: forbid CPU scratch fallback unless we positively prove this
                // surface has no registered UBWC companion.
                bool confirmedLinear = false;
                if (&native_dpu_query_ubwc_surface && memory->prepare() == kIOReturnSuccess) {
                    IOByteCount seg0Len = 0;
                    const addr64_t anchorPa = memory->getPhysicalSegment(0, &seg0Len, kIOMemoryMapperNone);
                    memory->complete();
                    if (anchorPa && !(anchorPa & 0xfffu) &&
                        !native_dpu_query_ubwc_surface(anchorPa, nullptr, nullptr, nullptr, nullptr)) {
                        confirmedLinear = true;
                    }
                }
                if (!confirmedLinear) {
                    finishTransfer(request);
                    return;
                }
            }
        }

        // Scratch slot 7 fallback (RGhA half-float conversion or direct slot unavailable)
        if (ensureScratch(activeWidth, activeHeight)) {
            IOMemoryMap *view = memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
            if (view && view->getVirtualAddress() && view->getLength() >= allocBytes) {
                flush_dcache64(static_cast<addr64_t>(view->getVirtualAddress()),
                               static_cast<unsigned>(view->getLength()), 0);
                void *dst = scratchBuf->getBytesNoCopy();
                bool ok = false;
                if (isHalf) {
                    ok = extConvertHalfToBgra(dst, scratchBytes, scratchStride,
                                              reinterpret_cast<const void *>(view->getVirtualAddress()),
                                              view->getLength(), srcStride, activeWidth, activeHeight);
                } else {
                    const uint32_t rowBytes = activeWidth * 4u;
                    if (srcStride >= rowBytes && scratchStride >= rowBytes &&
                        srcStride * (activeHeight - 1u) + rowBytes <= view->getLength() &&
                        static_cast<uint64_t>(scratchStride) * (activeHeight - 1u) + rowBytes <= scratchBytes) {
                        for (uint32_t y = 0; y < activeHeight; ++y) {
                            memcpy(static_cast<uint8_t *>(dst) + static_cast<uint64_t>(y) * scratchStride,
                                   reinterpret_cast<const uint8_t *>(view->getVirtualAddress()) + static_cast<uint64_t>(y) * srcStride,
                                   rowBytes);
                        }
                        ok = true;
                    }
                }
                if (ok) {
                    extCleanDcachePoC(reinterpret_cast<uintptr_t>(dst), scratchBytes);
                    const uint32_t fcBefore = sheng_dp_dpu_frame_count();
                    if (sheng_dp_dpu_flip(scratchIova, scratchStride, activeWidth, activeHeight, false)) {
                        transferred = true;
                        pendingSlot = -1;
                        pendingScratch = true;
                        latchRequest = request;
                        latchStart = mach_absolute_time();
                        latchFrameCount = fcBefore;
                        __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
                        OSSafeReleaseNULL(view);
                        if (latchTimer) latchTimer->setTimeoutUS(2000);
                        return;
                    }
                }
            }
            OSSafeReleaseNULL(view);
        }
        finishTransfer(request);
    }

    static void dpHotplugRetain(void *ctx) {
        if (auto *self = static_cast<ShengExternalDisplay *>(ctx)) self->retain();
    }

    static void dpHotplugRelease(void *ctx) {
        if (auto *self = static_cast<ShengExternalDisplay *>(ctx)) self->release();
    }

    static void dpHotplugCallback(bool plug, void *ctx) {
        auto *self = static_cast<ShengExternalDisplay *>(ctx);
        if (!self) return;
        const uint64_t token = sheng_dp_hotplug_token(ctx, plug);
        if (!token) return;
        IOWorkLoop *loop = self->getWorkLoop();
        if (!loop) return;
        loop->runAction([](OSObject *owner, void *a0, void *a1, void *, void *) -> IOReturn {
            const bool wantPlug = (a0 != nullptr);
            const uint64_t tok = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a1));
            if (!sheng_dp_hotplug_current(owner, wantPlug, tok)) return kIOReturnSuccess;
            static_cast<ShengExternalDisplay *>(owner)->handleHotplugOnGate(wantPlug, tok);
            return kIOReturnSuccess;
        }, self,
        reinterpret_cast<void *>(static_cast<uintptr_t>(plug ? 1u : 0u)),
        reinterpret_cast<void *>(static_cast<uintptr_t>(token)));
    }

    void announcePowered(bool on = true) {
        const uint32_t v = on ? 1u : 0u;
        OriginalLegacyStateRequest req = {0, v, 0, v, 1, {}};
        applyStateRequest(&req, false);
    }

    void teardownConnectionOnGate(bool notifyUnplug) {
        connected = false;
        activePlugToken_ = 0;
        pendingScratch = false;
        __atomic_store_n(&native_external_display_active, 0u, __ATOMIC_RELEASE);
        publishExtConnStat(0u);
        if (vsyncFallbackTimer) vsyncFallbackTimer->cancelTimeout();
        if (fenceTimer) fenceTimer->cancelTimeout();
        if (latchTimer) latchTimer->cancelTimeout();
        fenceFor = nullptr;
        fenceCaptured = false;
        if (latchRequest) {
            const OriginalLegacySwapRequest *req = latchRequest;
            latchRequest = nullptr;
            if (activateOnlyPendingSwap(req)) {
                removeValidated(req);
                IOMobileFramebufferLegacy::completeCurrentSwap();
            }
        }
        for (unsigned n = 0; n < 16u; ++n) {
            const OriginalLegacySwapRequest *req = pendingSwapRequest();
            if (!req) break;
            if (!activateOnlyPendingSwap(req)) break;
            removeValidated(req);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        clearValidated();
        transferred = false;
        if (!tryStopDpuAndReleaseSlots()) {
            IOLog("sheng ext: dpu stop deferred on unplug (slots kept pinned)\n");
        }
        if (notifyUnplug) {
            IOLog("sheng ext: unplug\n");
            announcePowered(false);
            native_legacy_hotplug_notify(this, 0);
        }
    }

    void handleHotplugOnGate(bool plug, uint64_t token = 0) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return;
        __atomic_fetch_add(&gExtStats[11], 1u, __ATOMIC_RELAXED);
        if (plug) {
            if (token != 0u && !sheng_dp_hotplug_current(this, true, token)) {
                cancelPlugRetry();
                return;
            }
            if (connected) {
                if (token == 0u || token == activePlugToken_) {
                    cancelPlugRetry();
                    return;
                }
                // New plug generation superseded a previous connection whose unplug was missed.
                teardownConnectionOnGate(true);
            }
            if (pendingDpuStop && !tryStopDpuAndReleaseSlots()) {
                IOLog("sheng ext: defer plug while previous dpu stop pending\n");
                deferPlugUntilDpuStop(token);
                return;
            }
            if (!dispClockReady()) {
                IOLog("sheng ext: skip plug while display clocks sleeping\n");
                schedulePlugRetry(token);
                return;
            }
            if (!publishEdidProperties()) {
                IOLog("sheng ext: EDID properties failed\n");
                schedulePlugRetry(token);
                return;
            }
            if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
                (token != 0u && !sheng_dp_hotplug_current(this, true, token))) {
                cancelPlugRetry();
                return;
            }
            installBootDimensions(activeWidth, activeHeight);
            setProperty("DisplayWidth", activeWidth, 32);
            setProperty("DisplayHeight", activeHeight, 32);
            setProperty("DPTimingModeId", activeTimingID, 32);
            native_legacy_set_refresh_properties(this);

            bool dpuOk = false;
            if (ensureScratch(activeWidth, activeHeight)) {
                dpuOk = sheng_dp_dpu_start(&activeMode, scratchIova, scratchStride, true);
            } else {
                dpuOk = sheng_dp_dpu_start(&activeMode, 0u, activeWidth * 4u, true);
            }
            if (!dpuOk) {
                IOLog("sheng ext: DPU start failed %ux%u@%u\n", activeWidth, activeHeight, vsyncHz);
                schedulePlugRetry(token);
                return;
            }
            if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
                (token != 0u && !sheng_dp_hotplug_current(this, true, token))) {
                (void)tryStopDpuAndReleaseSlots();
                cancelPlugRetry();
                return;
            }
            if (!ensureServiceRegistered(__atomic_load_n(&deferredRegOptions_, __ATOMIC_ACQUIRE), token)) {
                IOLog("sheng ext: DT publish failed; deferring plug notification\n");
                (void)tryStopDpuAndReleaseSlots();
                if (token == 0u || sheng_dp_hotplug_current(this, true, token)) {
                    schedulePlugRetry(token);
                } else {
                    cancelPlugRetry();
                }
                return;
            }
            if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
                (token != 0u && !sheng_dp_hotplug_current(this, true, token))) {
                (void)tryStopDpuAndReleaseSlots();
                cancelPlugRetry();
                return;
            }
            connected = true;
            activePlugToken_ = token;
            __atomic_store_n(&allowServiceRegister_, true, __ATOMIC_RELEASE);
            __atomic_store_n(&native_external_display_active, 1u, __ATOMIC_RELEASE);
            publishExtModeStats(1u, activeWidth, activeHeight, vsyncHz, activeTimingID);

            IOLog("sheng ext: plug %ux%u@%u modes=%u tid=%u\n",
                  activeWidth, activeHeight, vsyncHz, modeCount, activeTimingID);
            announcePowered(true);
            cancelPlugRetry();
            native_legacy_hotplug_notify(this, 1);
            armFallbackVsync();
        } else {
            cancelPlugRetry();
            teardownConnectionOnGate(true);
        }
    }

    void publishBaselineLimits() {
        OSDictionary *layers = OSDictionary::withCapacity(1);
        if (layers && putNumber(layers, "MaxNumLayers", 1)) setProperty("IOMFBNumLayers", layers);
        OSSafeReleaseNULL(layers);

        OSDictionary *transport = OSDictionary::withCapacity(2);
        OSDictionary *source = OSDictionary::withCapacity(6);
        OSDictionary *scaling = OSDictionary::withCapacity(2);
        if (transport && putString(transport, "Upstream", "DisplayPort") && putString(transport, "Downstream", "DisplayPort")) {
            setProperty("Transport", transport);
        }
        if (source &&
            putNumber(source, "MaxSrcBufferWidth", 16384) &&
            putNumber(source, "MaxSrcBufferHeight", 16384) &&
            putNumber(source, "MaxSrcRectWidth", 8192) &&
            putNumber(source, "MaxSrcRectTotal", 0) &&
            putNumber(source, "IOMFBMaxCompressedSizeInBytes", 0)) {
            setProperty("IOMFBMaxSrcPixels", source);
        }
        if (scaling && putNumber(scaling, "RGBLayer_MinScaleFraction", 1) && putNumber(scaling, "RGBLayer_MaxScale", 1)) {
            setProperty("IOMFBScalingLimits", scaling);
        }
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling);
    }

public:
    void free() override {
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        if (&sheng_ext_vblank_unregister) sheng_ext_vblank_unregister(this);
        sheng_dp_clear_hotplug_cb(this);
        if (__atomic_load_n(&hwOwned_, __ATOMIC_ACQUIRE)) {
            bool dpuStopped = !pendingDpuStop && !sheng_dp_dpu_is_active();
            if (!dpuStopped) {
                dpuStopped = sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active();
            }
            if (dpuStopped) {
                pendingDpuStop = false;
                releaseDirectSlots();
                if (scratchIova && &native_ufs_dpu_map) {
                    native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
                    scratchIova = 0;
                }
                OSSafeReleaseNULL(scratchBuf);
                __atomic_store_n(&hwOwned_, false, __ATOMIC_RELEASE);
                if (&sheng_ext_display_on_stop) sheng_ext_display_on_stop(this, false);
            } else {
                // Hardware still owns DMA4/5 fetch addresses; infallibly hand off retained
                // backing & pin ownership to the pre-started persistent reaper worker.
                PinnedHwReaperState &r = sPinnedReaper;
                IOLock *lock = __atomic_load_n(&r.lock, __ATOMIC_ACQUIRE);
                if (lock) {
                    IOLockLock(lock);
                    for (unsigned k = 0; k < kExtDirectSlots; ++k) {
                        r.directSlots[k] = directSlots[k];
                    }
                    r.scratchBuf = scratchBuf;
                    r.scratchIova = scratchIova;
                    r.ownerToken = this;
                    r.armed = true;
                    IOLockWakeup(lock, &r.armed, false);
                    IOLockUnlock(lock);
                    IOLog("sheng ext: free with dpu stop pending (handed off to pre-started reaper)\n");
                }
                scratchIova = 0;
                scratchBuf = nullptr;
                for (unsigned k = 0; k < kExtDirectSlots; ++k) directSlots[k] = {};
                shownSlot = -1;
                pendingSlot = -1;
            }
        }
        if (pageList) {
            IOFreeData(pageList, kExtMaxPages * sizeof(uint64_t));
            pageList = nullptr;
        }
        OSSafeReleaseNULL(childDisplay);
        if (logicalPM) { PMstop(); logicalPM = false; }
        IOMobileFramebufferLegacy::free();
    }

    bool isServiceRegistered() const {
        return __atomic_load_n(&regState_, __ATOMIC_ACQUIRE) != kRegDeferred;
    }

    bool isHardwareOwned() const {
        return __atomic_load_n(&hwOwned_, __ATOMIC_ACQUIRE);
    }

    void removeAllTimersLocked(IOWorkLoop *wl) {
        IOTimerEventSource **timers[6] = {
            &vblankTimer, &vsyncFallbackTimer, &fenceTimer,
            &latchTimer, &stopRetryTimer, &plugRetryTimer
        };
        for (IOTimerEventSource **tp : timers) {
            if (*tp) {
                (*tp)->cancelTimeout();
                if (wl) wl->removeEventSource(*tp);
                OSSafeReleaseNULL(*tp);
            }
        }
    }

    void ensureSuperStopped(IOService *provider) {
        uint8_t expected = kSuperStopNone;
        if (__atomic_compare_exchange_n(&superStopState_, &expected, kSuperStopping, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (logicalPM) { PMstop(); logicalPM = false; }
            IOMobileFramebufferLegacy::stop(provider);
            __atomic_store_n(&superStopState_, kSuperStopDone, __ATOMIC_RELEASE);
            return;
        }
        while (__atomic_load_n(&superStopState_, __ATOMIC_ACQUIRE) != kSuperStopDone) {
            IOSleep(1);
        }
    }

    bool stopHardwareLocked() {
        if (!__atomic_load_n(&hwOwned_, __ATOMIC_ACQUIRE)) return true;
        sheng_dp_clear_hotplug_cb(this);
        bool stopped = false;
        for (unsigned attempt = 0u; attempt < 3u; ++attempt) {
            if (sheng_dp_dpu_stop() && !sheng_dp_dpu_is_active()) { stopped = true; break; }
        }
        if (stopped) {
            pendingDpuStop = false;
            releaseDirectSlots();
            if (scratchIova && &native_ufs_dpu_map) {
                native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
                scratchIova = 0;
            }
            OSSafeReleaseNULL(scratchBuf);
            __atomic_store_n(&hwOwned_, false, __ATOMIC_RELEASE);
        } else {
            pendingDpuStop = true;
            IOLog("sheng ext: dpu stop failed during stop (keeping slots pinned)\n");
        }
        return stopped;
    }

    void stop(IOService *provider) override {
        // Retain self and provider across teardown so concurrent start() rollback or
        // on_stop() releasing global ownership cannot destroy either mid-stop.
        retain();
        if (provider) provider->retain();
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        bool stopped = true;
        if (IOWorkLoop *loop = getWorkLoop()) {
            // Phase 1 (on gate): serialize with start()'s gate block so no new VBlank ISR
            // callback can be registered after this point, and stop new timer arming.
            loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<ShengExternalDisplay *>(owner);
                const bool ownsGlobal = __atomic_load_n(&self->hwOwned_, __ATOMIC_ACQUIRE) &&
                                        __atomic_load_n(&self->superStopState_, __ATOMIC_ACQUIRE) == kSuperStopNone;
                self->cancelPlugRetry();
                self->connected = false;
                self->activePlugToken_ = 0;
                self->pendingScratch = false;
                if (ownsGlobal) {
                    __atomic_store_n(&native_external_display_active, 0u, __ATOMIC_RELEASE);
                    publishExtConnStat(0u);
                }
                return kIOReturnSuccess;
            }, this);
            // Phase 2 (outside gate): mask and drain any in-flight VBlank ISR for this
            // instance only without holding the workloop gate (prevents ISR/gate lock-order
            // inversion and avoids clobbering a newer instance's VBlank registration).
            if (&sheng_ext_vblank_unregister) sheng_ext_vblank_unregister(this);
            // Phase 3 (on gate): safely tear down all timers and stop DPU hardware.
            loop->runAction([](OSObject *owner, void *a0, void *a1, void *, void *) -> IOReturn {
                auto *self = static_cast<ShengExternalDisplay *>(owner);
                auto *wl = static_cast<IOWorkLoop *>(a0);
                auto *outStopped = static_cast<bool *>(a1);
                self->removeAllTimersLocked(wl);
                *outStopped = self->stopHardwareLocked();
                return kIOReturnSuccess;
            }, this, loop, &stopped);
        } else {
            const bool ownsGlobal = __atomic_load_n(&hwOwned_, __ATOMIC_ACQUIRE) &&
                                    __atomic_load_n(&superStopState_, __ATOMIC_ACQUIRE) == kSuperStopNone;
            cancelPlugRetry();
            connected = false;
            activePlugToken_ = 0;
            pendingScratch = false;
            if (ownsGlobal) {
                __atomic_store_n(&native_external_display_active, 0u, __ATOMIC_RELEASE);
                publishExtConnStat(0u);
            }
            if (&sheng_ext_vblank_unregister) sheng_ext_vblank_unregister(this);
            removeAllTimersLocked(nullptr);
            stopped = stopHardwareLocked();
        }
        ensureSuperStopped(provider);
        if (&sheng_ext_display_on_stop) sheng_ext_display_on_stop(this, !stopped);
        if (provider) provider->release();
        release();
    }

    bool startHardware() override {
        // Real Apple Silicon Macs report 0 (no color remap) so mirroring uses Metal GPU cloning.
        colorRemapMode = 0;
        activeWidth = 1920;
        activeHeight = 1080;
        vsyncHz = 60;
        activeTimingID = static_cast<uint32_t>(kExtTimingBase);
        nanoseconds_to_absolutetime(1000000000ull / 60u, &vsyncInterval);
        shownSlot = -1;
        pendingSlot = -1;
        pendingScratch = false;
        activePlugToken_ = 0;

        installBootDimensions(activeWidth, activeHeight);
        if (!installDefaultSurface(activeWidth, activeHeight)) {
            IOLog("sheng ext: default surface failed\n");
            return false;
        }

        uint8_t u[16];
        makeExternalUuid(u);
        char uuidStr[37];
        snprintf(uuidStr, sizeof(uuidStr),
                 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                 u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        setProperty("IOMFBUUID", uuidStr);
        setProperty("external", kOSBooleanTrue);
        publishBaselineLimits();

        // Start unplugged until DP link training completes and triggers hotplug_notify(1).
        native_legacy_hotplug_notify(this, 0);
        return true;
    }

    bool ensureServiceRegistered(IOOptionBits options = 0, uint64_t token = 0) {
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) return false;
        if (token != 0u && !sheng_dp_hotplug_current(this, true, token)) return false;
        uint8_t expected = kRegDeferred;
        if (!__atomic_compare_exchange_n(&regState_, &expected, kRegPublishing, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return expected == kRegDone;
        }
        const bool dtOk = (&sheng_ext_display_publish_dt) ? sheng_ext_display_publish_dt() : true;
        if (!dtOk) {
            __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
            return false;
        }
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) ||
            (token != 0u && !sheng_dp_hotplug_current(this, true, token))) {
            if (&sheng_ext_display_unpublish_dt) sheng_ext_display_unpublish_dt(this);
            __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
            return false;
        }
        IOService::registerService(options);
        __atomic_store_n(&regState_, kRegDone, __ATOMIC_RELEASE);
        IOLog("sheng ext: registered service (connected=%u)\n", connected ? 1u : 0u);
        return true;
    }

    bool start(IOService *provider) override {
        __atomic_store_n(&stopping_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&superStopState_, kSuperStopNone, __ATOMIC_RELEASE);
        __atomic_store_n(&allowServiceRegister_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&regState_, kRegDeferred, __ATOMIC_RELEASE);
        __atomic_store_n(&hwOwned_, false, __ATOMIC_RELEASE);

        // Allocate fallible buffers and pre-start the persistent pinned-HW reaper BEFORE
        // IOMobileFramebufferLegacy::start() so failed init never publishes a service or
        // acquires hwOwned_ without an infallible teardown handoff target.
        if (!ensurePinnedHwReaperReady()) {
            return false;
        }
        pageList = static_cast<uint64_t *>(IOMallocData(kExtMaxPages * sizeof(uint64_t)));
        if (!pageList) {
            return false;
        }
        if (!IOMobileFramebufferLegacy::start(provider)) {
            IOFreeData(pageList, kExtMaxPages * sizeof(uint64_t));
            pageList = nullptr;
            return false;
        }

        announcePowered(true);

        bzero(pmStates, sizeof(pmStates));
        pmStates[0].version = pmStates[1].version = 1;
        pmStates[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = initialized;
        if (logicalPM) {
            provider->joinPMtree(this);
            if (registerPowerDriver(this, pmStates, 2) == kIOReturnSuccess) {
                changePowerStateToPriv(1);
            }
        }

        IOWorkLoop *loop = getWorkLoop();
        if (!loop) {
            ensureSuperStopped(provider);
            return false;
        }

        bool startOk = false;
        loop->runAction([](OSObject *owner, void *a0, void *a1, void *, void *) -> IOReturn {
            auto *self = static_cast<ShengExternalDisplay *>(owner);
            auto *wl = static_cast<IOWorkLoop *>(a0);
            auto *outOk = static_cast<bool *>(a1);
            if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) {
                *outOk = false;
                return kIOReturnSuccess;
            }
            auto addTimer = [&](IOTimerEventSource *&slot, IOTimerEventSource::Action action) -> bool {
                slot = IOTimerEventSource::timerEventSource(self, action);
                if (!slot) return false;
                if (wl->addEventSource(slot) != kIOReturnSuccess) {
                    OSSafeReleaseNULL(slot);
                    return false;
                }
                return true;
            };
            if (!addTimer(self->vblankTimer, &ShengExternalDisplay::vblankTimerFired) ||
                !addTimer(self->vsyncFallbackTimer, &ShengExternalDisplay::fallbackVsyncFired) ||
                !addTimer(self->fenceTimer, &ShengExternalDisplay::fenceTimerFired) ||
                !addTimer(self->latchTimer, &ShengExternalDisplay::latchTimerFired) ||
                !addTimer(self->stopRetryTimer, &ShengExternalDisplay::stopRetryFired) ||
                !addTimer(self->plugRetryTimer, &ShengExternalDisplay::plugRetryFired)) {
                self->removeAllTimersLocked(wl);
                *outOk = false;
                return kIOReturnSuccess;
            }
            __atomic_store_n(&self->hwOwned_, true, __ATOMIC_RELEASE);
            uint32_t alwaysReg = 0;
            if (PE_parse_boot_argn("dp-always-reg", &alwaysReg, sizeof(alwaysReg)) && alwaysReg != 0) {
                if (self->ensureServiceRegistered(__atomic_load_n(&self->deferredRegOptions_, __ATOMIC_ACQUIRE))) {
                    __atomic_store_n(&self->allowServiceRegister_, true, __ATOMIC_RELEASE);
                }
            }
            if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) {
                self->removeAllTimersLocked(wl);
                (void)self->stopHardwareLocked();
                *outOk = false;
                return kIOReturnSuccess;
            }
            // Register VBlank ISR only after passing the final stopping_ check so aborted
            // start() never has to drain an in-flight ISR while holding the workloop gate.
            if (&sheng_ext_vblank_register) {
                sheng_ext_vblank_register(&ShengExternalDisplay::extVblankIsr, self);
            }
            sheng_dp_set_hotplug_cb_ex(&ShengExternalDisplay::dpHotplugCallback, self,
                                       &ShengExternalDisplay::dpHotplugRetain,
                                       &ShengExternalDisplay::dpHotplugRelease);
            *outOk = true;
            return kIOReturnSuccess;
        }, this, loop, &startOk);
        if (!startOk) {
            ensureSuperStopped(provider);
            return false;
        }
        IOLog("sheng ext: started pm=%u\n", logicalPM ? 1u : 0u);
        return true;
    }

    void registerService(IOOptionBits options = 0) override {
        __atomic_store_n(&deferredRegOptions_, options, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&allowServiceRegister_, __ATOMIC_ACQUIRE)) {
            return;
        }
        (void)ensureServiceRegistered(options);
    }

    bool isMainDisplay() override { return false; }

#if defined(NATIVE_LEGACY_PROTECTION_BITS) && NATIVE_LEGACY_PROTECTION_BITS
    // Match GopFramebuffer#18: advertise no hardware DCP content protection on external DP.
    uint64_t protectionBits() override { return 0; }
#endif

    bool getRefreshAttributes(uint64_t *words, bool fixed) override {
        if (!IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed) || !words) return false;
        const uint32_t hz = vsyncHz ? vsyncHz : 60u;
        const uint64_t interval = (1ull << 32) / hz;
        uint64_t machTime = 0;
        nanoseconds_to_absolutetime((interval * 1000000000ull) >> 32, &machTime);
        words[0] = interval;
        words[1] = machTime;
        if (fixed) {
            words[2] = interval;
            words[3] = machTime;
        }
        return true;
    }

    void handlePowerStateOnGate(unsigned long ordinal) {
        if (ordinal == 0) {
            pendingWake_ = false;
            wakeRetryAttempts_ = 0;
            cancelPlugRetry();
            if (connected && dispClockReady()) {
                if (scratchIova) {
                    (void)sheng_dp_dpu_flip(scratchIova, scratchStride, activeWidth, activeHeight, true);
                }
                (void)sheng_dp_set_sink_power(false);
            }
            return;
        }
        if (connected) {
            if (dispClockReady() && sheng_dp_set_sink_power(true)) {
                pendingWake_ = false;
                wakeRetryAttempts_ = 0;
                armFallbackVsync();
            } else if (!__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
                pendingWake_ = true;
                wakeRetryAttempts_ = 0;
                if (plugRetryTimer) plugRetryTimer->setTimeoutMS(150);
            }
        } else if (!__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) && sheng_dp_is_ready()) {
            const uint64_t tok = sheng_dp_hotplug_token(this, true);
            if (tok && sheng_dp_hotplug_current(this, true, tok)) {
                handleHotplugOnGate(true, tok);
            }
        }
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        if (!logicalPM) return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
        if (ordinal > 1) return kIOReturnUnsupported;
        if (IOWorkLoop *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *a0, void *, void *, void *) -> IOReturn {
                static_cast<ShengExternalDisplay *>(owner)->handlePowerStateOnGate(
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(a0)));
                return kIOReturnSuccess;
            }, this, reinterpret_cast<void *>(static_cast<uintptr_t>(ordinal)));
        } else {
            handlePowerStateOnGate(ordinal);
        }
        return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
    }

    IOReturn setDigitalOutMode(uint32_t colorID, uint32_t timingID) override {
        if (colorID != kExtColorID) return kIOReturnBadArgument;
        if (timingID < kExtTimingBase || timingID >= kExtTimingBase + modeCount) return kIOReturnBadArgument;
        const unsigned idx = timingID - static_cast<uint32_t>(kExtTimingBase);
        const ShengDpTiming &m = modes[idx];
        const bool timingChanged = (idx != activeModeIdx) || (m.h_active != activeWidth) ||
                                   (m.v_active != activeHeight) || (m.refresh_hz != vsyncHz) ||
                                   (m.pixel_clock_khz != activeMode.pixel_clock_khz);
        const uint32_t newHz = m.refresh_hz ? m.refresh_hz : 60u;

        if (connected && (timingChanged || pendingDpuStop) && dispClockReady()) {
            if (fenceTimer) fenceTimer->cancelTimeout();
            if (latchTimer) latchTimer->cancelTimeout();
            fenceFor = nullptr;
            fenceCaptured = false;
            if (latchRequest) {
                const OriginalLegacySwapRequest *req = latchRequest;
                latchRequest = nullptr;
                if (activateOnlyPendingSwap(req)) {
                    removeValidated(req);
                    IOMobileFramebufferLegacy::completeCurrentSwap();
                }
            }
            for (unsigned n = 0; n < 16u; ++n) {
                const OriginalLegacySwapRequest *req = pendingSwapRequest();
                if (!req) break;
                if (!activateOnlyPendingSwap(req)) break;
                removeValidated(req);
                IOMobileFramebufferLegacy::completeCurrentSwap();
            }
            clearValidated();
            transferred = false;
            pendingSlot = -1;
            pendingScratch = false;
            if (!tryStopDpuAndReleaseSlots()) {
                IOLog("sheng ext: mode %ux%u@%u failed (dpu stop pending, slots kept pinned)\n",
                      m.h_active, m.v_active, newHz);
                return kIOReturnNotReady;
            }
            const bool started = ensureScratch(m.h_active, m.v_active)
                ? sheng_dp_dpu_start(&m, scratchIova, scratchStride, true)
                : sheng_dp_dpu_start(&m, 0u, m.h_active * 4u, true);
            if (!started) {
                IOLog("sheng ext: mode %ux%u@%u failed (dpu start failed)\n",
                      m.h_active, m.v_active, newHz);
                return kIOReturnIOError;
            }
        }

        activeModeIdx  = idx;
        activeMode     = m;
        activeTimingID = timingID;
        activeWidth    = m.h_active;
        activeHeight   = m.v_active;
        vsyncHz        = newHz;
        nanoseconds_to_absolutetime(1000000000ull / vsyncHz, &vsyncInterval);

        installBootDimensions(activeWidth, activeHeight);
        setProperty("DisplayWidth", activeWidth, 32);
        setProperty("DisplayHeight", activeHeight, 32);
        setProperty("DPTimingModeId", activeTimingID, 32);
        native_legacy_set_refresh_properties(this);

        publishExtModeStats(connected ? 1u : 0u, activeWidth, activeHeight, vsyncHz, activeTimingID);

        if (connected && (timingChanged || pendingDpuStop) && dispClockReady()) {
            announcePowered(true);
            armFallbackVsync();
            IOLog("sheng ext: mode %ux%u@%u tid=%u\n", activeWidth, activeHeight, vsyncHz, activeTimingID);
        }
        return kIOReturnSuccess;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        auto bytes = reinterpret_cast<const unsigned char *>(request);
        auto word = [&](unsigned off) {
            uint32_t v = 0;
            memcpy(&v, bytes + off, 4);
            return v;
        };
        unsigned reason = 1;
        bool accepted = false;

        if (logicalPM && connected && request) {
            reason = 2;
            OSObject *surfaces[4] = {};
            memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
            OSObject *surface = surfaces[0];
            uint32_t width = 0, height = 0;
            getDisplayDimensions(&width, &height);

            if (surface && surface->metaCast("IOSurface") &&
                !surfaces[1] && !surfaces[2] && !surfaces[3] &&
                native_legacy_single_layer_state(word(kRequestMasks), word(kRequestMasks + 4), word(kRequestMasks + 8))) {
                reason = 3;
                bool rectsOk = true;
                const unsigned rectOffsets[2] = {kRequestRect0, kRequestRect1};
                for (unsigned off : rectOffsets) {
                    uint32_t rect[4] = {};
                    memcpy(rect, bytes + off, sizeof(rect));
                    rectsOk = rectsOk && rect[0] == 0 && rect[1] == 0 && rect[2] == width && rect[3] == height;
                }
                bool optsOk = true;
                for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) {
                    optsOk = optsOk && word(off) == 0;
                }
                if (width && height && rectsOk && optsOk &&
                    word(kRequestDims) == width && word(kRequestDims + 4) == height) {
                    reason = 4;
                    if (extValidateSurfaceLayout(surface, width, height)) {
                        reason = 0;
                        accepted = true;
                    }
                }
            } else if (!surface) {
                bool optsOk = true;
                for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) {
                    optsOk = optsOk && word(off) == 0;
                }
                const uint32_t bm0 = word(kRequestMasks);
                const uint32_t bm1 = word(kRequestMasks + 4);
                const uint32_t bm2 = word(kRequestMasks + 8);
                if (!surfaces[1] && !surfaces[2] && !surfaces[3] && width && height && optsOk &&
                    word(kRequestDims) == width && word(kRequestDims + 4) == height &&
                    (native_legacy_blank_state(bm0, bm1, bm2) ||
                     extBackgroundOnlyState(bm0, bm1, bm2))) {
                    reason = 0;
                    accepted = true;
                }
            }
        }

        if (accepted) {
            addValidated(request);
            __atomic_fetch_add(&gExtStats[5], 1u, __ATOMIC_RELAXED);
        } else {
            removeValidated(request);
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gExtStats[7], reason, __ATOMIC_RELAXED);
        }
        return accepted;
    }

    void kickSwapQueue() override {
        armFallbackVsync();
        if (kicking) { rekick = true; return; }
        kicking = true;
        do {
            rekick = false;
            kickOnce();
        } while (rekick && !transferred);
        kicking = false;
    }

    bool cancelSwapsAfterTimeout() override {
        if (fenceTimer) fenceTimer->cancelTimeout();
        if (latchTimer) latchTimer->cancelTimeout();
        fenceFor = nullptr;
        fenceTarget = 0;
        fenceSince = 0;
        fenceCaptured = false;
        latchRequest = nullptr;
        pendingSlot = -1;
        pendingScratch = false;
        clearValidated();
        transferred = false;
        // On macOS 27.3 slot 470 is are_timings_enabled: returning false matches
        // NativeLegacyDisplay/PadExternalDisplay so disp_has_no_clients_gated does not
        // reprogram an unplugged external display with a dummy swap.
        return false;
    }

    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *, uint32_t) override {
        auto self = reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap = nullptr;
        memcpy(&swap, self + kLegacyCurrentSwap, sizeof(swap));
        uint32_t dropped = 0;
        if (swap) memcpy(&dropped, swap + kRequestDropReasons, 4);
        if (!swap || dropped) return kIOReturnUnsupported;
        const uint64_t nowTs = mach_absolute_time();
        const uint64_t shownTs = (hwVblankAbs && hwVblankAbs <= nowTs && nowTs - hwVblankAbs < vsyncInterval * 2ULL)
                                     ? hwVblankAbs : nowTs;
        memcpy(self + kLegacySwapInfoTime, &shownTs, sizeof(shownTs));
        if (swapID) {
            (void)native_legacy_relbufinfo_notify_dispatch(this, swapID, shownTs, shownTs);
        }
        SwapInfo &info = swapInfo[swapInfoWrite];
        info = {};
        info.swapID = swapID;
        memcpy(&info.words[0], self + kLegacySwapInfoTime, 8);
        memcpy(&info.words[2], swap + kRequestSwapInfoA, 8);
        uint32_t second = 0;
        memcpy(&second, swap + kRequestSwapInfoB, 4);
        info.words[3] = second;
        uint16_t held = 0;
        memcpy(&held, self + kLegacySwapInfoHeld, 2);
        if (held) {
            const unsigned next = (swapInfoWrite + 1u) % kSwapInfoRing;
            if (next == swapInfoRead) swapInfoRead = (swapInfoRead + 1u) % kSwapInfoRing;
            swapInfoWrite = next;
            return kIOReturnSuccess;
        }
        for (; swapInfoRead != swapInfoWrite; swapInfoRead = (swapInfoRead + 1) % kSwapInfoRing) {
            native_legacy_swap_info_dispatch(this, &swapInfo[swapInfoRead]);
        }
        native_legacy_swap_info_dispatch(this, &info);
        return kIOReturnSuccess;
    }

    IOReturn doSwapInfoNotify(void *request, const void *blob) override {
        auto r = static_cast<unsigned char *>(request);
        auto info = static_cast<const SwapInfo *>(blob);
        uint32_t mask = 0;
        memcpy(&mask, r + kNotifyMask, 4);
        uint64_t last = 0;
        memcpy(&last, r + kNotifyLastTime, 8);
        io_user_reference_t args[12] = {mask, info->swapID};
        unsigned count = 2;
        for (unsigned word = 0; word < 5u; ++word) {
            if (!((mask >> word) & 1u)) continue;
            const uint64_t value = (word == 1u)
                ? ((last && info->words[0] >= last) ? (info->words[0] - last) : 0ull)
                : info->words[word];
            const unsigned need = (mask >> 31) ? 2u : 1u;
            if (count + need > 12u) continue;
            if (need == 2u) {
                args[count++] = static_cast<uint32_t>(value);
                args[count++] = value >> 32;
            } else {
                args[count++] = value;
            }
        }
        if (info->words[0]) memcpy(r + kNotifyLastTime, &info->words[0], 8);
        return shengExtSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r + kNotifyAsyncReference),
                                       kIOReturnSuccess, args, count, kIOUserNotifyOptionCanDrop);
    }

    IOReturn setNotifyTagMaskGated(uint32_t type, void *request, uint32_t mask) override {
        if (type != 3u) return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request) + kNotifyMask, &mask, 4);
        return kIOReturnSuccess;
    }

    IOReturn getDotPitch(uint32_t *pitch) override {
        if (!pitch) return kIOReturnBadArgument;
        uint8_t wCm = 0, hCm = 0;
        sheng_dp_get_identity(nullptr, nullptr, &wCm, &hCm, nullptr);
        if (wCm && activeWidth) {
            *pitch = static_cast<uint32_t>((static_cast<uint64_t>(activeWidth) * 254ull + (wCm * 50ull)) / (wCm * 100ull));
            return kIOReturnSuccess;
        }
        *pitch = 96;
        return kIOReturnSuccess;
    }

    IOReturn supportedFrameInfo(uint32_t, uint32_t *count, char *key, uint32_t *mask) override {
        if (!count || !key || !mask) return kIOReturnBadArgument;
        *count = 0;
        *mask = 0;
        bzero(key, 64);
        return kIOReturnUnsupported;
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override {
        return IOMobileFramebufferLegacy::newUserClient(task, security, type, client);
    }

    bool finfoSupportIOSharedQueue() override { return false; }
    IOReturn factoryPortal(void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn executeFactoryConfigurations() override { return kIOReturnUnsupported; }
    IOReturn setFrameInfoNotificationState(void *request, bool enable) override {
        if (!enable && request) {
            auto *r = static_cast<unsigned char *>(request);
            const uint32_t zeroMask = 0;
            const uint64_t zeroTime = 0;
            memcpy(r + kNotifyMask, &zeroMask, 4);
            memcpy(r + kNotifyLastTime, &zeroTime, 8);
        }
        return kIOReturnSuccess;
    }
    IOReturn notifyCrcReady(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setDisplayDevice(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(void *) override { return kIOReturnSuccess; }
    IOReturn setColorRemapMode(uint32_t mode) override { colorRemapMode = mode; return kIOReturnSuccess; }
    IOReturn getColorRemapMode(uint32_t *mode) override {
        if (!mode) return kIOReturnBadArgument;
        *mode = colorRemapMode;
        return kIOReturnSuccess;
    }
    IOReturn swapSetColorMatrix(void *, uint32_t, uint32_t) override { return kIOReturnSuccess; }

#define LEAF(n) __attribute__((noreturn, noinline)) void opaque##n() override { shengExtBackendGuard(n, this, __builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};

OSDefineMetaClassAndStructors(ShengExternalDisplay, IOMobileFramebufferLegacy)
ShengExternalDisplay::PinnedHwReaperState ShengExternalDisplay::sPinnedReaper;

extern "C" {
IOService *sheng_external_display_allocate(void) {
    return new ShengExternalDisplay;
}
bool sheng_ext_display_is_registered(IOService *disp) {
    if (!disp) return false;
    auto *ext = static_cast<ShengExternalDisplay *>(disp->metaCast("ShengExternalDisplay"));
    return ext && ext->isServiceRegistered();
}
bool sheng_ext_display_hw_owned(IOService *disp) {
    if (!disp) return false;
    auto *ext = static_cast<ShengExternalDisplay *>(disp->metaCast("ShengExternalDisplay"));
    return ext && ext->isHardwareOwned();
}
void sheng_ext_display_stats(uint32_t out[12]) {
    if (!out) return;
    for (unsigned attempt = 0u; attempt < 8u; ++attempt) {
        const uint32_t s1 = __atomic_load_n(&gExtStatsSeq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        for (unsigned i = 0; i < 12u; ++i) {
            out[i] = __atomic_load_n(&gExtStats[i], __ATOMIC_RELAXED);
        }
        const uint32_t s2 = __atomic_load_n(&gExtStatsSeq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return;
    }
    for (unsigned i = 0; i < 12u; ++i) {
        out[i] = __atomic_load_n(&gExtStats[i], __ATOMIC_RELAXED);
    }
}
}
