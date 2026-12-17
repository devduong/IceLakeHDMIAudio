#include "LiluMinimal.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/audio/IOAudioTypes.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint32_t kIntelIceLakeHdmiCodecId = 0x8086280fU;
constexpr uint32_t kIntelLegacyHdmiCodecId  = 0x8086280bU;
constexpr uint32_t kIntelLegacyBaseCodecId  = 0x80862807U;
constexpr uint32_t kAppleHdaGfxMsgFamilyMask = 0xffff0000U;
constexpr uint32_t kAppleHdaGfxMsgFamily     = 0xe03f0000U;

using PeGetKcSlideFn          = uint64_t (*)(uint32_t kcKind);
using WithPrelinkedInfoDictFn = void *(*)(OSDictionary *infoDict, bool doCoalesedSlides, uint32_t kcKind);

KernelPatcher *gPatcher            = nullptr;
PeGetKcSlideFn gPeGetKcSlide       = nullptr;
mach_vm_address_t gOrgWithPrelinkedInfoDict = 0;
uint8_t *gPendingControllerSlot    = nullptr;

bool     gDebugEnabled             = false;
bool     gKextStarted              = false;
bool     gPatcherReady             = false;
bool     gPrelinkHookRouted        = false;
bool     gControllerFound          = false;
bool     gControllerPatched        = false;
bool     gHDAShieldRouted          = false;
bool     gAppleHDARouted           = false;
bool     gCodec280FActive          = false;
uint32_t gHDAShieldCount           = 0;
uint32_t gVendorVerb0xF81          = 0;
uint32_t gPathMapCount             = 0;
uint32_t gValidPathsMask           = 0;
uint32_t gInitPinsMask             = 0;
uint32_t gInitConvsMask            = 0;
uint32_t gUnmutedPinsMask          = 0;
uint32_t gBlockedNullEvents        = 0;
bool              gMuteControlActive        = false;
bool              gVolumeMuteFeatureEnabled = true;
bool              gVolumeMuteHookRouted     = false;
bool              gWakeHookRouted           = false;
bool              gVolumeControlActive      = false;
volatile bool     gUserMuted                = false;
volatile uint8_t  gUserVolumeRaw            = 254U;
uint32_t          gActiveOutPinsMask        = 0;
uint32_t          gVolumeChangeCount        = 0;
uint32_t          gMuteChangeCount          = 0;
uint32_t          gWakeRestoreCount         = 0;

void *volatile gActive280FFunctionGroup = nullptr;
void *volatile gActive280FCodec         = nullptr;

// Batch 1 (Crash-Shield) original function pointers populated by routeFnAuto
mach_vm_address_t gOrgHdmiMessage           = 0;
mach_vm_address_t gOrgHandleValidEDID       = 0;
mach_vm_address_t gOrgHandleInvalidEDID     = 0;
mach_vm_address_t gOrgHandleVideoFmtChange  = 0;

// Batch 2 (Ice Lake 0x8086280f) original/base function pointers
mach_vm_address_t gOrgCreateFunctionGroup   = 0;
mach_vm_address_t gOrgCreateWidget          = 0;
mach_vm_address_t gOrgApplyHardwareInit     = 0;
mach_vm_address_t gOrgConstructPathMap      = 0;
mach_vm_address_t gOrgPerformWidgetInit     = 0;
mach_vm_address_t gOrgPinSetControl         = 0;
mach_vm_address_t gBaseWidgetPinSetControl  = 0;

// Batch 3 (Native Master Volume & Mute Controls on AppleHDAEngineOutputDP + AppleHDAEngine)
mach_vm_address_t gOrgDpEngineInitHardware   = 0;
mach_vm_address_t gOrgInitialiseMCCSControls = 0;
mach_vm_address_t gOrgChangeMuteHandler      = 0;
mach_vm_address_t gOrgChangeVolumeHandler    = 0;
mach_vm_address_t gOrgBroadcastMute          = 0;
mach_vm_address_t gOrgBroadcastVolume        = 0;
mach_vm_address_t gOrgClipOutputSamples      = 0;

// Batch 4 (S3 Sleep/Wake Auto-Recovery on AppleHDAFunctionGroup_80862807 + AppleHDAEngine)
mach_vm_address_t gOrgFgPerformPowerRailRestore = 0;
mach_vm_address_t gOrgPerformAudioEngineStart   = 0;

template <typename Fn>
static inline Fn vtableFn(const void *obj, size_t byteOffset) {
    auto *vt = *reinterpret_cast<uintptr_t *const *>(obj);
    return reinterpret_cast<Fn>(vt[byteOffset / sizeof(uintptr_t)]);
}

static inline bool isOur280FFunctionGroup(const void *fg) {
    return fg != nullptr && fg == gActive280FFunctionGroup;
}

static inline bool isOur280FWidget(const void *widget) {
    if (!widget || gActive280FFunctionGroup == nullptr) {
        return false;
    }
    // Verified in AppleHDA 600.2 (0x3668b): AppleHDAWidget::mFunctionGroup is at +0x78.
    const void *fg = *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(widget) + 0x78);
    return fg == gActive280FFunctionGroup;
}

static inline bool isOur280FEngine(const void *engine) {
    if (!engine || gActive280FFunctionGroup == nullptr) {
        return false;
    }
    // Verified in AppleHDA 600.2 AppleHDAEngine::init (0x1c38f..0x1c3ab):
    // +0x120 = mCodec, +0x128 = mFunctionGroup.
    const void *fg = *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(engine) + 0x128);
    return fg == gActive280FFunctionGroup;
}

static inline bool isHdmiDriverReady(const void *thisPtr) {
    if (!thisPtr) {
        return false;
    }
    const auto *bytes = static_cast<const uint8_t *>(thisPtr);
    // Verified in AppleHDA 600.2: +0x88 = mWorkLoop, +0x158 = mCodec, +0x160 = mFunctionGroup.
    return *reinterpret_cast<void *const *>(bytes + 0x88) != nullptr &&
           *reinterpret_cast<void *const *>(bytes + 0x158) != nullptr &&
           *reinterpret_cast<void *const *>(bytes + 0x160) != nullptr;
}

static void publishStatusTo(IORegistryEntry *entry) {
    if (!entry) {
        return;
    }
    entry->setProperty("IceLakeHDMIAudio-Version", "1.0.8");
    entry->setProperty("IceLakeHDMIAudio-KextStarted", gKextStarted);
    entry->setProperty("IceLakeHDMIAudio-PatcherReady", gPatcherReady);
    entry->setProperty("IceLakeHDMIAudio-PrelinkHookRouted", gPrelinkHookRouted);
    entry->setProperty("IceLakeHDMIAudio-ControllerFound", gControllerFound);
    entry->setProperty("IceLakeHDMIAudio-ControllerPatched", gControllerPatched);
    entry->setProperty("IceLakeHDMIAudio-HDAShieldCount", static_cast<unsigned long long>(gHDAShieldCount), 32);
    entry->setProperty("IceLakeHDMIAudio-HDAShieldRouted", gHDAShieldRouted);
    entry->setProperty("IceLakeHDMIAudio-HDARouted", gAppleHDARouted);
    entry->setProperty("IceLakeHDMIAudio-Codec280FActive", gCodec280FActive);
    entry->setProperty("IceLakeHDMIAudio-CodecCaptured", gActive280FCodec != nullptr);
    entry->setProperty("IceLakeHDMIAudio-VendorVerb0xF81", static_cast<unsigned long long>(gVendorVerb0xF81), 32);
    entry->setProperty("IceLakeHDMIAudio-PathMapCount", static_cast<unsigned long long>(gPathMapCount), 32);
    entry->setProperty("IceLakeHDMIAudio-ValidPathsMask", static_cast<unsigned long long>(gValidPathsMask), 32);
    entry->setProperty("IceLakeHDMIAudio-InitializedPinsMask", static_cast<unsigned long long>(gInitPinsMask), 32);
    entry->setProperty("IceLakeHDMIAudio-InitializedConvsMask", static_cast<unsigned long long>(gInitConvsMask), 32);
    entry->setProperty("IceLakeHDMIAudio-UnmutedPinsMask", static_cast<unsigned long long>(gUnmutedPinsMask), 32);
    entry->setProperty("IceLakeHDMIAudio-ActiveOutPinsMask", static_cast<unsigned long long>(gActiveOutPinsMask), 32);
    entry->setProperty("IceLakeHDMIAudio-VolumeMuteHookRouted", gVolumeMuteHookRouted);
    entry->setProperty("IceLakeHDMIAudio-WakeHookRouted", gWakeHookRouted);
    entry->setProperty("IceLakeHDMIAudio-VolumeControlActive", gVolumeControlActive);
    entry->setProperty("IceLakeHDMIAudio-MuteControlActive", gMuteControlActive);
    entry->setProperty("IceLakeHDMIAudio-UserVolumeRaw", static_cast<unsigned long long>(gUserVolumeRaw), 32);
    entry->setProperty("IceLakeHDMIAudio-UserMuted", gUserMuted);
    entry->setProperty("IceLakeHDMIAudio-VolumeChangeCount", static_cast<unsigned long long>(gVolumeChangeCount), 32);
    entry->setProperty("IceLakeHDMIAudio-MuteChangeCount", static_cast<unsigned long long>(gMuteChangeCount), 32);
    entry->setProperty("IceLakeHDMIAudio-WakeRestoreCount", static_cast<unsigned long long>(gWakeRestoreCount), 32);
    entry->setProperty("IceLakeHDMIAudio-BlockedNullEvents", static_cast<unsigned long long>(gBlockedNullEvents), 32);
}

static void publishStatus() {
    publishStatusTo(IORegistryEntry::getRegistryRoot());
    publishStatusTo(IOService::getResourceService());
}

#define ICL_LOG(fmt, ...) lilu_os_log("IceLakeHDMIAudio: " fmt "\n", ##__VA_ARGS__)
#define ICL_DBG(fmt, ...) do { if (gDebugEnabled) lilu_os_log("IceLakeHDMIAudio [DBG]: " fmt "\n", ##__VA_ARGS__); } while (0)

static bool routeFnAuto(KernelPatcher &patcher,
                        mach_vm_address_t from,
                        mach_vm_address_t to,
                        mach_vm_address_t *outOrg) {
    if (from == 0 || to == 0 || outOrg == nullptr) {
        return false;
    }
    patcher.clearError();
    mach_vm_address_t tramp = patcher.routeFunction(from, to, true, true, false);
    if (patcher.getError() != KernelPatcher::NoError || tramp <= 0x1000ULL) {
        patcher.clearError();
        *outOrg = 0;
        return false;
    }
    *outOrg = tramp;
    return true;
}

static bool routeFnShort(KernelPatcher &patcher,
                         mach_vm_address_t from,
                         mach_vm_address_t to,
                         mach_vm_address_t *outOrg) {
    if (from == 0 || to == 0 || outOrg == nullptr) {
        return false;
    }
    patcher.clearError();
    mach_vm_address_t tramp = patcher.routeFunctionShort(from, to, true, true, false);
    if (patcher.getError() != KernelPatcher::NoError || tramp <= 0x1000ULL) {
        patcher.clearError();
        *outOrg = 0;
        return false;
    }
    *outOrg = tramp;
    return true;
}

static IOReturn recordBlockedNullEvent(const char *caller, uint32_t extra = 0) {
    ++gBlockedNullEvents;
    if (gBlockedNullEvents <= 4U || gDebugEnabled) {
        ICL_LOG("%s blocked unsafe HDMI callback (mCodec/mFunctionGroup/arg null, extra=0x%x, count=%u)",
                caller, extra, gBlockedNullEvents);
    }
    publishStatus();
    return kIOReturnNotReady;
}

static void ensureIceLakeCodecWakeState(bool preparePinsForWake);
static void syncHardwarePinMuteState(const void *engine, bool muted);

// ---------------------------------------------------------------------------
// 0. AppleHDAHDMI_DPDriver crash-shield hooks
//    Prevents null-pointer dereferences on mCodec (+0x158) or mFunctionGroup
//    (+0x160) during WindowServer EDID/hotplug events if init failed or raced.
// ---------------------------------------------------------------------------

using HdmiMessageFn      = IOReturn (*)(void *thisPtr, uint32_t type, IOService *provider, void *argument);
using HandleEdidActionFn = IOReturn (*)(void *thisPtr, void *headAssoc);
using HandleVideoFmtFn   = IOReturn (*)(void *thisPtr, uint32_t fmt, void *headAssoc);

static IOReturn wrapHdmiMessage(void *thisPtr, uint32_t type, IOService *provider, void *argument) {
    if ((type & kAppleHdaGfxMsgFamilyMask) == kAppleHdaGfxMsgFamily &&
        (!isHdmiDriverReady(thisPtr) || argument == nullptr)) {
        return recordBlockedNullEvent("AppleHDAHDMI_DPDriver::message", type);
    }
    auto org = reinterpret_cast<HdmiMessageFn>(gOrgHdmiMessage);
    return org ? org(thisPtr, type, provider, argument) : kIOReturnNotReady;
}

static inline bool isOurHdmiDriver(const void *thisPtr) {
    if (!thisPtr || gActive280FFunctionGroup == nullptr) {
        return false;
    }
    return *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(thisPtr) + 0x160) == gActive280FFunctionGroup;
}

static IOReturn wrapHandleValidEDIDAction(void *thisPtr, void *headAssoc) {
    if (!isHdmiDriverReady(thisPtr) || headAssoc == nullptr) {
        return recordBlockedNullEvent("AppleHDAHDMI_DPDriver::handleValidEDIDAction");
    }
    const bool ours = isOurHdmiDriver(thisPtr);
    if (ours) {
        ensureIceLakeCodecWakeState(true);
    }
    auto org = reinterpret_cast<HandleEdidActionFn>(gOrgHandleValidEDID);
    IOReturn ret = org ? org(thisPtr, headAssoc) : kIOReturnNotReady;
    if (ours) {
        if (!gUserMuted) {
            syncHardwarePinMuteState(nullptr, false);
        }
        publishStatus();
    }
    return ret;
}

static IOReturn wrapHandleInvalidEDIDAction(void *thisPtr, void *headAssoc) {
    if (!isHdmiDriverReady(thisPtr) || headAssoc == nullptr) {
        return recordBlockedNullEvent("AppleHDAHDMI_DPDriver::handleInvalidEDIDAction");
    }
    auto org = reinterpret_cast<HandleEdidActionFn>(gOrgHandleInvalidEDID);
    return org ? org(thisPtr, headAssoc) : kIOReturnNotReady;
}

static IOReturn wrapHandleVideoFormatChangeAction(void *thisPtr, uint32_t fmt, void *headAssoc) {
    if (!isHdmiDriverReady(thisPtr) || headAssoc == nullptr) {
        return recordBlockedNullEvent("AppleHDAHDMI_DPDriver::handleVideoFormatChangeAction", fmt);
    }
    const bool ours = isOurHdmiDriver(thisPtr);
    if (ours) {
        ensureIceLakeCodecWakeState(true);
    }
    auto org = reinterpret_cast<HandleVideoFmtFn>(gOrgHandleVideoFmtChange);
    IOReturn ret = org ? org(thisPtr, fmt, headAssoc) : kIOReturnNotReady;
    if (ours) {
        if (!gUserMuted) {
            syncHardwarePinMuteState(nullptr, false);
        }
        publishStatus();
    }
    return ret;
}

// ---------------------------------------------------------------------------
// 1. AppleHDAFactory hooks: route 0x8086280f -> 80862807 subclasses
// ---------------------------------------------------------------------------

using CreateFromDevIdFn = void *(*)(void *devId);

static void *wrapCreateFunctionGroup(void *devId) {
    auto org = reinterpret_cast<CreateFromDevIdFn>(gOrgCreateFunctionGroup);
    if (!org) {
        return nullptr;
    }
    if (gAppleHDARouted && devId &&
        *reinterpret_cast<const uint32_t *>(devId) == kIntelIceLakeHdmiCodecId) {
        uint32_t fakeDevId[10] = {};
        fakeDevId[0] = kIntelLegacyHdmiCodecId;
        void *fg = org(fakeDevId);
        gActive280FFunctionGroup = fg;
        gCodec280FActive = (fg != nullptr);
        ICL_DBG("createAppleHDAFunctionGroup(0x%08x) -> %p", kIntelIceLakeHdmiCodecId, fg);
        publishStatus();
        return fg;
    }
    return org(devId);
}

static void *wrapCreateWidget(void *devId) {
    auto org = reinterpret_cast<CreateFromDevIdFn>(gOrgCreateWidget);
    if (!org) {
        return nullptr;
    }
    if (gAppleHDARouted && devId &&
        *reinterpret_cast<const uint32_t *>(devId) == kIntelIceLakeHdmiCodecId) {
        uint32_t fakeDevId[10] = {};
        fakeDevId[0] = kIntelLegacyHdmiCodecId;
        return org(fakeDevId);
    }
    return org(devId);
}

// ---------------------------------------------------------------------------
// 2. AppleHDAFunctionGroup_80862807::applyCodecSpecificHardwareInitialization
//    Ice Lake (0x8086280f) uses Vendor Root NID = 2 (legacy used NID = 8).
// ---------------------------------------------------------------------------

using ApplyHardwareInitFn = IOReturn (*)(void *thisPtr);
using CodecExecVerbFn     = IOReturn (*)(void *codec, uint32_t nid, uint32_t verb, uint32_t param, uint32_t *resp, uint32_t wait);

static IOReturn wrapApplyHardwareInit(void *thisPtr) {
    if (!isOur280FFunctionGroup(thisPtr)) {
        auto org = reinterpret_cast<ApplyHardwareInitFn>(gOrgApplyHardwareInit);
        return org ? org(thisPtr) : kIOReturnError;
    }

    // Verified in AppleHDA 600.2 (0x7e817): mCodec is at +0x10, executeVerb at vtable +0x868.
    void *codec = *reinterpret_cast<void **>(static_cast<uint8_t *>(thisPtr) + 0x10);
    if (!codec) {
        ICL_LOG("applyCodecSpecificHardwareInitialization: null mCodec");
        return kIOReturnError;
    }
    gActive280FCodec = codec;

    auto execVerb = vtableFn<CodecExecVerbFn>(codec, 0x868);
    uint32_t resp = 0;
    IOReturn retWrite = execVerb(codec, 2U, 0x781U, 0x3U, &resp, 1U);
    uint32_t readBack = 0;
    IOReturn retRead = execVerb(codec, 2U, 0xf81U, 0x0U, &readBack, 1U);
    if (retRead == kIOReturnSuccess) {
        gVendorVerb0xF81 = readBack;
    } else {
        ICL_LOG("applyCodecSpecificHardwareInitialization(NID=2): write=0x%x read=0x%x (continuing)",
                retWrite, retRead);
    }
    ICL_DBG("applyCodecSpecificHardwareInitialization(NID=2 verb=0x781 param=3) write=0x%x read=0x%x f81=0x%x",
            retWrite, retRead, gVendorVerb0xF81);
    publishStatus();
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// 3. AppleHDAFunctionGroup_80862807::constructPathMapByDiscovery(OSArray **)
//    Ice Lake has up to 5 paths: [4->3], [6->5], [8->7], [10->9], [11->3],
//    filtered dynamically against actual widgets via getWidgetWithNodeID.
// ---------------------------------------------------------------------------

using ConstructPathMapFn = IOReturn (*)(void *thisPtr, OSArray **outArray);
using GetWidgetFn        = void *(*)(void *thisPtr, uint16_t nid);
using CanDiscoverFn      = bool (*)(void *thisPtr);
using RegisterPathMapFn  = void (*)(void *thisPtr, OSArray *pathMap);

static bool addNodeEntry(OSArray *endpoints, uint32_t nodeId) {
    OSDictionary *dict = OSDictionary::withCapacity(1);
    if (!dict) {
        return false;
    }
    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(nodeId), 32);
    if (!num) {
        dict->release();
        return false;
    }

    bool ok = dict->setObject("NodeID", num);
    num->release();

    if (ok) {
        ok = endpoints->setObject(dict);
    }
    dict->release();
    return ok;
}

static IOReturn wrapConstructPathMap(void *thisPtr, OSArray **outArray) {
    if (!isOur280FFunctionGroup(thisPtr)) {
        auto org = reinterpret_cast<ConstructPathMapFn>(gOrgConstructPathMap);
        return org ? org(thisPtr, outArray) : kIOReturnError;
    }
    if (!thisPtr || !outArray) {
        return kIOReturnBadArgument;
    }

    auto canDiscover = vtableFn<CanDiscoverFn>(thisPtr, 0x230);
    if (!canDiscover(thisPtr)) {
        return kIOReturnBadArgument;
    }

    struct PinConvPair {
        uint8_t pinNid;
        uint8_t convNid;
    };
    static constexpr PinConvPair kPaths[5] = {
        {  4U, 3U },
        {  6U, 5U },
        {  8U, 7U },
        { 10U, 9U },
        { 11U, 3U },
    };

    OSArray *root = OSArray::withCapacity(5);
    *outArray = root;
    if (!root) {
        return kIOReturnNoMemory;
    }

    // Verified in AppleHDA 600.2 (0x7ec83, 0x7ed2b): getWidgetWithNodeID at vtable +0x218.
    auto getWidget = vtableFn<GetWidgetFn>(thisPtr, 0x218);
    uint32_t validMask  = 0;
    uint32_t validCount = 0;

    for (size_t i = 0; i < 5; ++i) {
        if (getWidget(thisPtr, kPaths[i].pinNid) == nullptr ||
            getWidget(thisPtr, kPaths[i].convNid) == nullptr) {
            ICL_DBG("constructPathMapByDiscovery: skipping missing widget pair [%u->%u]",
                    kPaths[i].pinNid, kPaths[i].convNid);
            continue;
        }

        OSArray *level1    = OSArray::withCapacity(1);
        OSArray *level2    = OSArray::withCapacity(1);
        OSArray *endpoints = OSArray::withCapacity(2);
        bool ok = (level1 != nullptr && level2 != nullptr && endpoints != nullptr);

        if (ok) {
            ok = addNodeEntry(endpoints, kPaths[i].pinNid) &&
                 addNodeEntry(endpoints, kPaths[i].convNid) &&
                 level2->setObject(endpoints) &&
                 level1->setObject(level2) &&
                 root->setObject(level1);
        }

        if (endpoints) endpoints->release();
        if (level2) level2->release();
        if (level1) level1->release();

        if (!ok) {
            root->release();
            *outArray = nullptr;
            ICL_LOG("constructPathMapByDiscovery: OOM at path %zu", i);
            return kIOReturnNoMemory;
        }

        validMask |= (1U << i);
        ++validCount;
    }

    if (validCount == 0U) {
        root->release();
        *outArray = nullptr;
        gPathMapCount   = 0;
        gValidPathsMask = 0;
        ICL_LOG("constructPathMapByDiscovery: no valid Ice Lake pin/converter widget pairs found");
        publishStatus();
        return kIOReturnError;
    }

    auto registerPathMap = vtableFn<RegisterPathMapFn>(thisPtr, 0x240);
    registerPathMap(thisPtr, root);

    gValidPathsMask = validMask;
    gPathMapCount   = validCount;
    ICL_DBG("constructPathMapByDiscovery: installed %u Ice Lake HDMI/DP paths (mask=0x%x)",
            validCount, validMask);
    publishStatus();
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// 4. AppleHDAWidget_80862807::performWidgetInitialization(uint8_t nid)
//    Matches AppleGFXHDAWidget_8086280F::performWidgetInitialization (Tahoe):
//    sends 0x70d/0x73e/0x73f to converters {3, 5, 7, 9} ignoring errors,
//    unconditionally installs {3, 5, 7, 9} connection list + distinct per-pin
//    config defaults on pins {4, 6, 8, 10, 11}, and always returns success.
// ---------------------------------------------------------------------------

using PerformWidgetInitFn = IOReturn (*)(void *thisPtr, uint8_t nid);
using NodeRunVerbFn       = IOReturn (*)(void *thisPtr, uint16_t verb, uint16_t param, uint32_t *resp);
using SetDefConvFn        = IOReturn (*)(void *thisPtr, uint16_t convNid);
using SetPinCfgFn         = IOReturn (*)(void *thisPtr, uint32_t pinConfig);

static bool lookupPinDefaults(uint8_t nid, uint16_t &outDefConv, uint32_t &outPinCfg) {
    switch (nid) {
        case 4U:  outDefConv = 3U; outPinCfg = 0x18560010U; return true;
        case 6U:  outDefConv = 5U; outPinCfg = 0x18560020U; return true;
        case 8U:  outDefConv = 7U; outPinCfg = 0x18560030U; return true;
        case 10U: outDefConv = 9U; outPinCfg = 0x18560040U; return true;
        case 11U: outDefConv = 3U; outPinCfg = 0x18560050U; return true;
        default:  return false;
    }
}

static void configureIceLakePinWidget(void *thisPtr, uint8_t nid) {
    uint16_t defaultConv = 0;
    uint32_t pinConfig   = 0;
    if (!lookupPinDefaults(nid, defaultConv, pinConfig)) {
        return;
    }

    auto *bytes = static_cast<uint8_t *>(thisPtr);
    auto **connListSlot = reinterpret_cast<OSArray **>(bytes + 0xf0);

    // Unconditionally replace mConnectionList (+0xf0): unplugged Ice Lake pins report
    // conn_len=4 with conn_list0=0x00000000, leaving a bogus {0,0,0,0} array from initForNodeID.
    OSArray *connList = OSArray::withCapacity(4);
    if (connList) {
        static constexpr uint8_t kConvNids[4] = { 3U, 5U, 7U, 9U };
        void *fg = *reinterpret_cast<void *const *>(bytes + 0x78);
        auto getWidget = fg ? vtableFn<GetWidgetFn>(fg, 0x218) : nullptr;
        bool ok = true;
        for (uint8_t conv : kConvNids) {
            if (getWidget && getWidget(fg, conv) == nullptr) {
                continue;
            }
            OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(conv), 32);
            if (!num) {
                ok = false;
                break;
            }
            bool added = connList->setObject(num);
            num->release();
            if (!added) {
                ok = false;
                break;
            }
        }
        if (ok && connList->getCount() > 0U) {
            if (*connListSlot != nullptr) {
                (*connListSlot)->release();
            }
            *connListSlot = connList;
        } else {
            connList->release();
        }
    }

    // Assign distinct per-pin default converter & pinConfig (hardware returns identical 0x18560010 on all 5 pins).
    (void)vtableFn<SetDefConvFn>(thisPtr, 0x478)(thisPtr, defaultConv);
    (void)vtableFn<SetPinCfgFn>(thisPtr, 0x318)(thisPtr, pinConfig);

    // Verified flags cleared in AppleHDAWidget_80862807 (0x7f3fd..0x7f404) & AppleGFXHDAWidget_8086280F
    *(bytes + 0xe8) &= static_cast<uint8_t>(~0x04U);
    *(bytes + 0x37) &= 0x7fU;
}

static IOReturn wrapPerformWidgetInit(void *thisPtr, uint8_t nid) {
    if (!isOur280FWidget(thisPtr)) {
        auto org = reinterpret_cast<PerformWidgetInitFn>(gOrgPerformWidgetInit);
        return org ? org(thisPtr, nid) : kIOReturnError;
    }

    const auto *bytes = static_cast<const uint8_t *>(thisPtr);
    if (gActive280FCodec == nullptr) {
        const auto *fg = *reinterpret_cast<const uint8_t *const *>(bytes + 0x78);
        if (fg) {
            void *codec = *reinterpret_cast<void *const *>(fg + 0x10);
            if (codec) {
                gActive280FCodec = codec;
            }
        }
    }

    if (nid <= 11U && ((0x02a8U >> nid) & 1U) != 0U) {
        gInitConvsMask |= (1U << nid);
        auto runVerb = vtableFn<NodeRunVerbFn>(thisPtr, 0x120);
        uint32_t resp = 0;
        (void)runVerb(thisPtr, 0x70dU, 0U, &resp);
        (void)runVerb(thisPtr, 0x73eU, 0U, &resp);
        (void)runVerb(thisPtr, 0x73fU, 0U, &resp);
        ICL_DBG("performWidgetInitialization converter NID=%u ok", nid);
    } else if (nid <= 11U && ((0x0d50U >> nid) & 1U) != 0U) {
        gInitPinsMask |= (1U << nid);
        configureIceLakePinWidget(thisPtr, nid);
        ICL_DBG("performWidgetInitialization pin NID=%u ok", nid);
    } else {
        ICL_DBG("performWidgetInitialization other NID=%u (ok)", nid);
    }

    publishStatus();
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// 5. AppleHDAWidget_80862807::pinSetControl(uint8_t controlVal)
//    Matches AppleGFXHDAWidget_8086280F::pinSetControl (Tahoe 0x13cdc206):
//    calls base AppleHDAWidget::pinSetControl, then unmutes (0xb000) when
//    controlVal == 0x40 (PIN_OUT) or mutes (0xb080) otherwise via verb 0x3
//    on Ice Lake Pin Widgets {4, 6, 8, 10, 11} (mask 0x0d50).
// ---------------------------------------------------------------------------

using PinSetControlFn = IOReturn (*)(void *thisPtr, uint8_t controlVal);

static IOReturn wrapPinSetControl(void *thisPtr, uint8_t controlVal) {
    if (isOur280FWidget(thisPtr) && gBaseWidgetPinSetControl != 0) {
        if (controlVal == 0x40U) {
            ensureIceLakeCodecWakeState(true);
        }
        auto baseFn = reinterpret_cast<PinSetControlFn>(gBaseWidgetPinSetControl);
        IOReturn ret = baseFn(thisPtr, controlVal);
        if (ret == kIOReturnSuccess || ret == static_cast<IOReturn>(0xe00002d7U)) {
            const uint16_t nid = *reinterpret_cast<const uint16_t *>(
                static_cast<const uint8_t *>(thisPtr) + 0x0c);
            if (nid <= 11U && ((0x0d50U >> nid) & 1U) != 0U) {
                const uint32_t bit = (1U << nid);
                if (controlVal == 0x40U) {
                    gActiveOutPinsMask |= bit;
                } else {
                    gActiveOutPinsMask &= ~bit;
                }
                const bool shouldUnmute = (controlVal == 0x40U) && !gUserMuted;
                const uint16_t ampParam = shouldUnmute ? 0xb000U : 0xb080U;
                uint32_t resp = 0;
                IOReturn ampRet = vtableFn<NodeRunVerbFn>(thisPtr, 0x120)(
                    thisPtr, 0x3U, ampParam, &resp);
                if (ampRet == kIOReturnSuccess) {
                    if (shouldUnmute) {
                        gUnmutedPinsMask |= bit;
                    } else {
                        gUnmutedPinsMask &= ~bit;
                    }
                } else {
                    ICL_LOG("pinSetControl(NID=%u, ctl=0x%x): amp verb 0x3(0x%x) returned 0x%x",
                            nid, controlVal, ampParam, ampRet);
                }
                ICL_DBG("pinSetControl(NID=%u, ctl=0x%x, userMuted=%d) -> ampParam=0x%x ampRet=0x%x",
                        nid, controlVal, gUserMuted ? 1 : 0, ampParam, ampRet);
                publishStatus();
            }
        }
        return ret;
    }
    auto org = reinterpret_cast<PinSetControlFn>(gOrgPinSetControl);
    return org ? org(thisPtr, controlVal) : kIOReturnError;
}

// ---------------------------------------------------------------------------
// 5b. Native Master Volume & Mute Controls on AppleHDAEngineOutputDP + PCM Scaling
//     Enables built-in Master Volume (+0x450 = 1, 1..254 = -64.0..0.0 dB) and
//     Master Mute (+0x453 = 1) controls on AppleHDAEngineOutputDP, syncs Pin
//     Output Amplifier verb 0x3, and applies Q16 integer PCM attenuation inside
//     AppleHDAEngine::clipOutputSamples with crash-proof passthrough fallback.
// ---------------------------------------------------------------------------

// Logarithmic Q16 gain lookup table for raw volume 0..255 (-64.0 dB .. 0.0 dB).
// 0..1 -> silence (0), 254..255 -> unity passthrough (65535).
static constexpr uint16_t kVolumeGainQ16[256] = {
        0U,     0U,    43U,    44U,    45U,    46U,    48U,    49U,    51U,    52U,    54U,    55U,
       57U,    59U,    60U,    62U,    64U,    66U,    68U,    70U,    72U,    74U,    76U,    78U,
       81U,    83U,    86U,    88U,    91U,    93U,    96U,    99U,   102U,   105U,   108U,   111U,
      115U,   118U,   121U,   125U,   129U,   133U,   136U,   141U,   145U,   149U,   153U,   158U,
      163U,   167U,   172U,   177U,   183U,   188U,   194U,   199U,   205U,   211U,   217U,   224U,
      231U,   237U,   244U,   252U,   259U,   267U,   275U,   283U,   291U,   300U,   308U,   318U,
      327U,   337U,   347U,   357U,   367U,   378U,   389U,   401U,   413U,   425U,   438U,   450U,
      464U,   477U,   492U,   506U,   521U,   536U,   552U,   569U,   585U,   603U,   621U,   639U,
      658U,   677U,   697U,   718U,   739U,   761U,   783U,   806U,   830U,   855U,   880U,   906U,
      933U,   960U,   989U,  1018U,  1048U,  1079U,  1111U,  1144U,  1178U,  1212U,  1248U,  1285U,
     1323U,  1362U,  1403U,  1444U,  1487U,  1531U,  1576U,  1622U,  1670U,  1720U,  1771U,  1823U,
     1877U,  1932U,  1989U,  2048U,  2109U,  2171U,  2235U,  2301U,  2369U,  2439U,  2511U,  2585U,
     2662U,  2740U,  2821U,  2905U,  2991U,  3079U,  3170U,  3264U,  3360U,  3459U,  3562U,  3667U,
     3775U,  3887U,  4002U,  4120U,  4242U,  4367U,  4496U,  4629U,  4766U,  4907U,  5052U,  5201U,
     5355U,  5513U,  5676U,  5844U,  6016U,  6194U,  6377U,  6566U,  6760U,  6959U,  7165U,  7377U,
     7595U,  7819U,  8050U,  8288U,  8533U,  8785U,  9045U,  9312U,  9587U,  9871U, 10162U, 10463U,
    10772U, 11090U, 11418U, 11755U, 12103U, 12460U, 12829U, 13208U, 13598U, 14000U, 14414U, 14840U,
    15278U, 15730U, 16194U, 16673U, 17166U, 17673U, 18195U, 18733U, 19287U, 19857U, 20443U, 21047U,
    21669U, 22310U, 22969U, 23648U, 24347U, 25066U, 25807U, 26570U, 27355U, 28163U, 28995U, 29852U,
    30735U, 31643U, 32578U, 33541U, 34532U, 35552U, 36603U, 37685U, 38798U, 39945U, 41125U, 42341U,
    43592U, 44880U, 46206U, 47572U, 48978U, 50425U, 51915U, 53449U, 55029U, 56655U, 58329U, 60053U,
    61828U, 63655U, 65535U, 65535U
};

using DpInitHardwareFn      = bool (*)(void *thisPtr, IOService *provider);
using DpInitMccsControlsFn  = IOReturn (*)(void *thisPtr);
using DpControlChangeFn     = IOReturn (*)(OSObject *target, void *control, int oldValue, int newValue);
using DpBroadcastMuteFn     = IOReturn (*)(void *thisPtr, void *pathSet, uint32_t binding, uint32_t muteVal);
using DpBroadcastVolumeFn   = IOReturn (*)(void *thisPtr, void *pathSet, uint32_t binding, uint32_t volVal, bool force);
using ClipOutputSamplesFn   = IOReturn (*)(void *thisPtr,
                                           const void *mixBuf,
                                           void *sampleBuf,
                                           uint32_t firstSampleFrame,
                                           uint32_t numSampleFrames,
                                           const IOAudioStreamFormat *streamFormat,
                                           void *audioStream);
using GetNumFramesPerBufFn  = uint32_t (*)(void *thisPtr);

static void ensureIceLakeCodecWakeState(bool preparePinsForWake) {
    void *fg = gActive280FFunctionGroup;
    void *codec = gActive280FCodec;
    if (!codec && fg) {
        codec = *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(fg) + 0x10);
        if (codec) {
            gActive280FCodec = codec;
        }
    }
    if (!codec) {
        return;
    }

    auto execVerb = vtableFn<CodecExecVerbFn>(codec, 0x868);
    uint32_t resp = 0;
    uint32_t f81 = 0;
    IOReturn rF81 = execVerb(codec, 2U, 0xF81U, 0U, &f81, 1U);
    if (rF81 == kIOReturnSuccess) {
        gVendorVerb0xF81 = f81;
    }

    if (rF81 != kIOReturnSuccess || (f81 & 0x3U) != 0x3U) {
        (void)execVerb(codec, 1U, 0x705U, 0U, &resp, 1U);
        (void)execVerb(codec, 2U, 0x781U, 0x3U, &resp, 1U);
        if (execVerb(codec, 2U, 0xF81U, 0U, &f81, 1U) == kIOReturnSuccess) {
            gVendorVerb0xF81 = f81;
        }
        ++gWakeRestoreCount;
        ICL_LOG("Post-wake restored Ice Lake NID=2 0x781=0x3 (f81=0x%x, count=%u)",
                gVendorVerb0xF81, gWakeRestoreCount);

        static constexpr uint8_t kConvNids[4] = { 3U, 5U, 7U, 9U };
        for (uint8_t conv : kConvNids) {
            (void)execVerb(codec, conv, 0x70dU, 0U, &resp, 1U);
            (void)execVerb(codec, conv, 0x73eU, 0U, &resp, 1U);
            (void)execVerb(codec, conv, 0x73fU, 0U, &resp, 1U);
        }
    }

    if (!preparePinsForWake) {
        return;
    }

    uint32_t afgPwr = 0;
    if (execVerb(codec, 1U, 0xF05U, 0U, &afgPwr, 1U) == kIOReturnSuccess &&
        (afgPwr & 0x33U) != 0U) {
        (void)execVerb(codec, 1U, 0x705U, 0U, &resp, 1U);
    }

    auto getWidget = fg ? vtableFn<GetWidgetFn>(fg, 0x218) : nullptr;
    static constexpr uint8_t kPinNids[5] = { 4U, 6U, 8U, 10U, 11U };
    for (uint8_t pin : kPinNids) {
        void *widget = getWidget ? getWidget(fg, pin) : nullptr;
        uint32_t pinPwr = 0;
        if (execVerb(codec, pin, 0xF05U, 0U, &pinPwr, 1U) == kIOReturnSuccess &&
            (pinPwr & 0x33U) != 0U) {
            (void)execVerb(codec, pin, 0x705U, 0U, &resp, 1U);
            if (widget != nullptr) {
                // Verified in AppleHDAWidget::setPowerState (0x3a6bb, 0x3a8eb): +0x48 caches power state.
                *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(widget) + 0x48) = 0U;
            }
        }
        if (widget != nullptr) {
            // Verified in AppleHDAWidget::setConnectionSelect (0x3b444): +0xf8 caches selected conn index.
            const uint32_t cachedConn =
                *reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(widget) + 0xf8);
            if (cachedConn < 4U) {
                uint32_t hwConn = 0;
                if (execVerb(codec, pin, 0xF01U, 0U, &hwConn, 1U) == kIOReturnSuccess &&
                    (hwConn & 0xffU) != cachedConn) {
                    (void)execVerb(codec, pin, 0x701U, cachedConn, &resp, 1U);
                }
            }
        }
    }
}

static void ensureActivePinsDipTransmit() {
    void *codec = gActive280FCodec;
    if (!codec) {
        return;
    }

    auto execVerb = vtableFn<CodecExecVerbFn>(codec, 0x868);
    static constexpr uint8_t kPinNids[5] = { 4U, 6U, 8U, 10U, 11U };
    static constexpr uint16_t kAspSlots[8] = {
        0x00U, 0x11U, 0xf2U, 0xf3U, 0xf4U, 0xf5U, 0xf6U, 0xf7U
    };

    for (uint8_t pin : kPinNids) {
        uint32_t pinCtl = 0;
        uint32_t pinSense = 0;
        if (execVerb(codec, pin, 0xF07U, 0U, &pinCtl, 1U) != kIOReturnSuccess ||
            (pinCtl & 0x40U) == 0U) {
            continue;
        }
        if (execVerb(codec, pin, 0xF09U, 0U, &pinSense, 1U) != kIOReturnSuccess ||
            (pinSense & 0x80000000U) == 0U) {
            continue;
        }

        uint32_t dipXmit = 0;
        if (execVerb(codec, pin, 0xF32U, 0U, &dipXmit, 1U) == kIOReturnSuccess &&
            (dipXmit & 0xc0U) != 0U) {
            continue;
        }

        uint32_t resp = 0;
        uint32_t hb0 = 0;
        (void)execVerb(codec, pin, 0x730U, 0U, &resp, 1U);
        IOReturn rHb = execVerb(codec, pin, 0xF31U, 0U, &hb0, 1U);
        if (rHb != kIOReturnSuccess || (hb0 & 0xffU) != 0x84U) {
            for (uint16_t slot : kAspSlots) {
                (void)execVerb(codec, pin, 0x734U, slot, &resp, 1U);
            }
            uint32_t dipSizeRaw = 0;
            uint32_t dipBytes = 32U;
            if (execVerb(codec, pin, 0xF2EU, 0U, &dipSizeRaw, 1U) == kIOReturnSuccess) {
                const uint32_t hwBytes = dipSizeRaw & 0xffU;
                if (hwBytes > 0U && hwBytes <= 32U) {
                    dipBytes = hwBytes;
                }
            }
            (void)execVerb(codec, pin, 0x732U, 0U, &resp, 1U);
            (void)execVerb(codec, pin, 0x730U, 0U, &resp, 1U);
            static constexpr uint8_t kDpAudioInfoHdr[4] = { 0x84U, 0x1bU, 0x44U, 0x01U };
            for (uint32_t i = 0; i < dipBytes; ++i) {
                const uint32_t val = (i < 4U) ? kDpAudioInfoHdr[i] : 0U;
                (void)execVerb(codec, pin, 0x731U, val, &resp, 1U);
            }
        }
        (void)execVerb(codec, pin, 0x732U, 0xc0U, &resp, 1U);
    }
}

using PerformPowerRailRestoreFn = IOReturn (*)(void *thisPtr);
using PerformAudioEngineStartFn = IOReturn (*)(void *thisPtr);

static IOReturn wrapFgPerformPowerRailRestore(void *thisPtr) {
    auto org = reinterpret_cast<PerformPowerRailRestoreFn>(gOrgFgPerformPowerRailRestore);
    IOReturn ret = org ? org(thisPtr) : kIOReturnError;
    if (isOur280FFunctionGroup(thisPtr)) {
        ensureIceLakeCodecWakeState(true);
        publishStatus();
    }
    return ret;
}

static IOReturn wrapPerformAudioEngineStart(void *thisPtr) {
    auto org = reinterpret_cast<PerformAudioEngineStartFn>(gOrgPerformAudioEngineStart);
    IOReturn ret = org ? org(thisPtr) : kIOReturnError;
    if (ret == kIOReturnSuccess && isOur280FEngine(thisPtr)) {
        ensureIceLakeCodecWakeState(true);
        ensureActivePinsDipTransmit();
        syncHardwarePinMuteState(thisPtr, gUserMuted);
        publishStatus();
    }
    return ret;
}

static void syncHardwarePinMuteState(const void *engine, bool muted) {
    void *codec = engine ? *reinterpret_cast<void *const *>(static_cast<const uint8_t *>(engine) + 0x120) : nullptr;
    if (!codec) {
        codec = gActive280FCodec;
    }
    if (!codec) {
        return;
    }
    auto execVerb = vtableFn<CodecExecVerbFn>(codec, 0x868);
    static constexpr uint8_t kPinNids[5] = { 4U, 6U, 8U, 10U, 11U };
    if (!muted && gActiveOutPinsMask == 0U) {
        for (uint8_t pin : kPinNids) {
            uint32_t pinCtl = 0;
            if (execVerb(codec, pin, 0xF07U, 0U, &pinCtl, 1U) == kIOReturnSuccess &&
                (pinCtl & 0x40U) != 0U) {
                gActiveOutPinsMask |= (1U << pin);
            }
        }
    }
    for (uint8_t pin : kPinNids) {
        const uint32_t bit = (1U << pin);
        if (muted) {
            if (((gActiveOutPinsMask | gUnmutedPinsMask) & bit) != 0U) {
                uint32_t resp = 0;
                if (execVerb(codec, pin, 0x3U, 0xb080U, &resp, 1U) == kIOReturnSuccess) {
                    gUnmutedPinsMask &= ~bit;
                }
            }
        } else if ((gActiveOutPinsMask & bit) != 0U) {
            uint32_t pinPwr = 0;
            uint32_t resp = 0;
            if (execVerb(codec, pin, 0xF05U, 0U, &pinPwr, 1U) == kIOReturnSuccess &&
                (pinPwr & 0x33U) != 0U) {
                (void)execVerb(codec, pin, 0x705U, 0U, &resp, 1U);
            }
            if (execVerb(codec, pin, 0x3U, 0xb000U, &resp, 1U) == kIOReturnSuccess) {
                uint32_t ampL = 0x80U;
                uint32_t ampR = 0x80U;
                const bool rOk = (execVerb(codec, pin, 0x00BU, 0x8000U, &ampL, 1U) == kIOReturnSuccess) &&
                                 (execVerb(codec, pin, 0x00BU, 0xA000U, &ampR, 1U) == kIOReturnSuccess);
                if (rOk && ((ampL | ampR) & 0x80U) != 0U) {
                    (void)execVerb(codec, pin, 0x3U, 0xb000U, &resp, 1U);
                    (void)execVerb(codec, pin, 0x00BU, 0x8000U, &ampL, 1U);
                    (void)execVerb(codec, pin, 0x00BU, 0xA000U, &ampR, 1U);
                }
                if (!rOk || ((ampL | ampR) & 0x80U) == 0U) {
                    gUnmutedPinsMask |= bit;
                }
            }
        }
    }
}

static IOReturn wrapInitialiseMCCSControls(void *thisPtr) {
    auto org = reinterpret_cast<DpInitMccsControlsFn>(gOrgInitialiseMCCSControls);
    if (!org) {
        return kIOReturnNotReady;
    }
    const bool ours = gVolumeMuteHookRouted && isOur280FEngine(thisPtr);
    if (ours) {
        auto *bytes = static_cast<uint8_t *>(thisPtr);
        *(bytes + 0x450) = 1U;
        *(bytes + 0x451) = 0U;
        *(bytes + 0x452) = 0U;
        *(bytes + 0x453) = 1U;
        *(bytes + 0x454) = gUserVolumeRaw;
        *(bytes + 0x455) = gUserMuted ? 1U : 0U;
    }
    IOReturn ret = org(thisPtr);
    if (ours) {
        const auto *bytes = static_cast<const uint8_t *>(thisPtr);
        auto *volArr  = *reinterpret_cast<OSArray *const *>(bytes + 0x1b0);
        auto *muteArr = *reinterpret_cast<OSArray *const *>(bytes + 0x1b8);
        gVolumeControlActive = (ret == kIOReturnSuccess && volArr != nullptr && volArr->getCount() > 0U);
        gMuteControlActive   = (ret == kIOReturnSuccess && muteArr != nullptr && muteArr->getCount() > 0U);
        if (!gVolumeControlActive) {
            gUserVolumeRaw = 254U;
        }
        ICL_DBG("intialiseMCCSControls -> ret=0x%x volActive=%d muteActive=%d",
                ret, gVolumeControlActive ? 1 : 0, gMuteControlActive ? 1 : 0);
        publishStatus();
    }
    return ret;
}

static IOReturn runInitVolumeMuteAction(OSObject *target, void *, void *, void *, void *) {
    return wrapInitialiseMCCSControls(target);
}

static bool wrapDpEngineInitHardware(void *thisPtr, IOService *provider) {
    auto org = reinterpret_cast<DpInitHardwareFn>(gOrgDpEngineInitHardware);
    if (!org) {
        return false;
    }
    bool ok = org(thisPtr, provider);
    if (ok && gVolumeMuteHookRouted && isOur280FEngine(thisPtr)) {
        const auto *bytes = static_cast<const uint8_t *>(thisPtr);
        if (*(bytes + 0x450) != 1U || *(bytes + 0x453) != 1U ||
            !gVolumeControlActive || !gMuteControlActive) {
            auto *svc = reinterpret_cast<IOService *>(thisPtr);
            IOWorkLoop *wl = svc->getWorkLoop();
            if (wl) {
                (void)wl->runAction(&runInitVolumeMuteAction, reinterpret_cast<OSObject *>(thisPtr));
            } else {
                (void)wrapInitialiseMCCSControls(thisPtr);
            }
        }
    }
    return ok;
}

static IOReturn wrapChangeMuteHandler(OSObject *target, void *control, int oldValue, int newValue) {
    auto org = reinterpret_cast<DpControlChangeFn>(gOrgChangeMuteHandler);
    if (!gVolumeMuteHookRouted || !isOur280FEngine(target)) {
        return org ? org(target, control, oldValue, newValue) : kIOReturnError;
    }

    const bool muted = (newValue != 0);
    gUserMuted = muted;
    ++gMuteChangeCount;
    *(static_cast<uint8_t *>(static_cast<void *>(target)) + 0x455) = muted ? 1U : 0U;
    syncHardwarePinMuteState(target, muted);
    if (org) {
        (void)org(target, control, oldValue, newValue);
    }
    ICL_DBG("changeMuteHandler(old=%d, new=%d) -> userMuted=%d unmutedMask=0x%x",
            oldValue, newValue, gUserMuted ? 1 : 0, gUnmutedPinsMask);
    publishStatus();
    return kIOReturnSuccess;
}

static IOReturn wrapChangeVolumeHandler(OSObject *target, void *control, int oldValue, int newValue) {
    auto org = reinterpret_cast<DpControlChangeFn>(gOrgChangeVolumeHandler);
    if (!gVolumeMuteHookRouted || !isOur280FEngine(target)) {
        return org ? org(target, control, oldValue, newValue) : kIOReturnError;
    }

    const uint8_t raw = (newValue <= 1) ? 1U : ((newValue >= 254) ? 254U : static_cast<uint8_t>(newValue));
    gUserVolumeRaw = raw;
    ++gVolumeChangeCount;
    *(static_cast<uint8_t *>(static_cast<void *>(target)) + 0x454) = raw;
    if (org) {
        (void)org(target, control, oldValue, newValue);
    }
    ICL_DBG("changeVolumeHandler(old=%d, new=%d) -> raw=%u q16=%u",
            oldValue, newValue, raw, kVolumeGainQ16[raw]);
    publishStatus();
    return kIOReturnSuccess;
}

static IOReturn wrapBroadcastMute(void *thisPtr, void *pathSet, uint32_t binding, uint32_t muteVal) {
    if (!gVolumeMuteHookRouted || !isOur280FEngine(thisPtr)) {
        auto org = reinterpret_cast<DpBroadcastMuteFn>(gOrgBroadcastMute);
        return org ? org(thisPtr, pathSet, binding, muteVal) : kIOReturnError;
    }

    const bool muted = (muteVal != 0U);
    gUserMuted = muted;
    syncHardwarePinMuteState(thisPtr, muted);
    ICL_DBG("broadcastMute(binding=%u, mute=%u) -> userMuted=%d unmutedMask=0x%x",
            binding, muteVal, gUserMuted ? 1 : 0, gUnmutedPinsMask);
    publishStatus();
    return kIOReturnSuccess;
}

static IOReturn wrapBroadcastVolume(void *thisPtr, void *pathSet, uint32_t binding, uint32_t volVal, bool force) {
    if (!gVolumeMuteHookRouted || !isOur280FEngine(thisPtr)) {
        auto org = reinterpret_cast<DpBroadcastVolumeFn>(gOrgBroadcastVolume);
        return org ? org(thisPtr, pathSet, binding, volVal, force) : kIOReturnError;
    }

    const uint8_t raw = (volVal <= 1U) ? 1U : ((volVal >= 254U) ? 254U : static_cast<uint8_t>(volVal));
    gUserVolumeRaw = raw;
    ICL_DBG("broadcastVolume(binding=%u, vol=%u, force=%d) -> raw=%u",
            binding, volVal, force ? 1 : 0, raw);
    publishStatus();
    return kIOReturnSuccess;
}

static IOReturn wrapClipOutputSamples(void *thisPtr,
                                      const void *mixBuf,
                                      void *sampleBuf,
                                      uint32_t firstSampleFrame,
                                      uint32_t numSampleFrames,
                                      const IOAudioStreamFormat *streamFormat,
                                      void *audioStream) {
    auto org = reinterpret_cast<ClipOutputSamplesFn>(gOrgClipOutputSamples);
    if (!org) {
        return kIOReturnError;
    }

    IOReturn ret = org(thisPtr, mixBuf, sampleBuf, firstSampleFrame, numSampleFrames, streamFormat, audioStream);
    if (ret != kIOReturnSuccess || !gVolumeMuteHookRouted || !isOur280FEngine(thisPtr)) {
        return ret;
    }

    const bool muted = gUserMuted;
    const uint8_t volRaw = gUserVolumeRaw;
    if (!muted && volRaw >= 254U) {
        return ret;
    }

    if (sampleBuf == nullptr || streamFormat == nullptr || numSampleFrames == 0U) {
        return ret;
    }

    const uint32_t channels = streamFormat->fNumChannels;
    if (channels == 0U || channels > 8U ||
        streamFormat->fSampleFormat != kIOAudioStreamSampleFormatLinearPCM ||
        streamFormat->fNumericRepresentation != kIOAudioStreamNumericRepresentationSignedInt ||
        streamFormat->fByteOrder != kIOAudioStreamByteOrderLittleEndian ||
        (streamFormat->fBitWidth != 32U && streamFormat->fBitWidth != 16U)) {
        return ret;
    }

    const uint32_t maxFrames = vtableFn<GetNumFramesPerBufFn>(thisPtr, 0xb48)(thisPtr);
    if (numSampleFrames > maxFrames || firstSampleFrame > maxFrames - numSampleFrames) {
        return ret;
    }

    const uint64_t totalSamples = static_cast<uint64_t>(numSampleFrames) * channels;
    const uint64_t sampleOffset = static_cast<uint64_t>(firstSampleFrame) * channels;

    if (muted || volRaw <= 1U) {
        const size_t bytesPerSample = static_cast<size_t>(streamFormat->fBitWidth / 8U);
        bzero(static_cast<uint8_t *>(sampleBuf) + (sampleOffset * bytesPerSample),
              static_cast<size_t>(totalSamples * bytesPerSample));
        return ret;
    }

    const int64_t gainQ16 = static_cast<int64_t>(kVolumeGainQ16[volRaw]);
    if (streamFormat->fBitWidth == 32U) {
        auto *dst = static_cast<int32_t *>(sampleBuf) + sampleOffset;
#pragma clang loop vectorize(disable) interleave(disable)
        for (uint64_t i = 0; i < totalSamples; ++i) {
            dst[i] = static_cast<int32_t>((static_cast<int64_t>(dst[i]) * gainQ16) >> 16);
        }
    } else {
        auto *dst = static_cast<int16_t *>(sampleBuf) + sampleOffset;
#pragma clang loop vectorize(disable) interleave(disable)
        for (uint64_t i = 0; i < totalSamples; ++i) {
            dst[i] = static_cast<int16_t>((static_cast<int64_t>(dst[i]) * gainQ16) >> 16);
        }
    }
    return ret;
}

// ---------------------------------------------------------------------------
// 6. Two-phase atomic staging & commit + prelinked Mach-O symbol resolution
// ---------------------------------------------------------------------------

struct SymLookup {
    const char *name;
    mach_vm_address_t *outAddr;
};

struct AppleHDASymbols {
    mach_vm_address_t hdmiMessage;
    mach_vm_address_t handleValidEDID;
    mach_vm_address_t handleInvalidEDID;
    mach_vm_address_t handleVideoFmtChange;
    mach_vm_address_t basePinSetControl;
    mach_vm_address_t createFunctionGroup;
    mach_vm_address_t createWidget;
    mach_vm_address_t applyHardwareInit;
    mach_vm_address_t constructPathMap;
    mach_vm_address_t performWidgetInit;
    mach_vm_address_t pinSetControl;
    mach_vm_address_t dpEngineInitHardware;
    mach_vm_address_t dpInitMccsControls;
    mach_vm_address_t dpChangeMuteHandler;
    mach_vm_address_t dpChangeVolumeHandler;
    mach_vm_address_t dpBroadcastMute;
    mach_vm_address_t dpBroadcastVolume;
    mach_vm_address_t engineClipOutputSamples;
    mach_vm_address_t fgPerformPowerRailRestore;
    mach_vm_address_t enginePerformAudioEngineStart;
};

static size_t resolvePrelinkedSymbols(mach_vm_address_t imageBase,
                                      size_t execSize,
                                      SymLookup *items,
                                      size_t itemCount) {
    if (imageBase < 0xffffff7f00000000ULL ||
        execSize < sizeof(mach_header_64) ||
        execSize > 0x2000000U ||
        items == nullptr ||
        itemCount == 0U) {
        return 0;
    }

    for (size_t j = 0; j < itemCount; ++j) {
        if (items[j].outAddr != nullptr) {
            *items[j].outAddr = 0;
        }
    }

    const auto *hdr = reinterpret_cast<const mach_header_64 *>(imageBase);
    if (hdr->magic != MH_MAGIC_64 ||
        hdr->ncmds > 64U ||
        static_cast<size_t>(hdr->sizeofcmds) > execSize - sizeof(mach_header_64)) {
        ICL_LOG("Invalid Mach-O header at %p (magic=0x%x, ncmds=%u, execSize=0x%zx)",
                reinterpret_cast<const void *>(imageBase), hdr->magic, hdr->ncmds, execSize);
        return 0;
    }

    uint64_t textVm = 0;
    bool hasText = false;
    const symtab_command *symCmd = nullptr;

    size_t pos = sizeof(mach_header_64);
    const size_t cmdsEnd = sizeof(mach_header_64) + static_cast<size_t>(hdr->sizeofcmds);
    for (uint32_t i = 0; i < hdr->ncmds; ++i) {
        if (pos + sizeof(load_command) > cmdsEnd) {
            break;
        }
        const auto *lc = reinterpret_cast<const load_command *>(imageBase + pos);
        if (lc->cmdsize < sizeof(load_command) || pos + lc->cmdsize > cmdsEnd) {
            break;
        }
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(segment_command_64)) {
            const auto *seg = reinterpret_cast<const segment_command_64 *>(lc);
            if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                textVm = seg->vmaddr;
                hasText = true;
            }
        } else if (lc->cmd == LC_SYMTAB && lc->cmdsize >= sizeof(symtab_command)) {
            symCmd = reinterpret_cast<const symtab_command *>(lc);
        }
        pos += lc->cmdsize;
    }

    if (!hasText || symCmd == nullptr) {
        ICL_LOG("Missing __TEXT or LC_SYMTAB at %p", reinterpret_cast<const void *>(imageBase));
        return 0;
    }

    const uint64_t symOff  = symCmd->symoff;
    const uint64_t symBytes = static_cast<uint64_t>(symCmd->nsyms) * sizeof(nlist_64);
    const uint64_t strOff  = symCmd->stroff;
    const uint64_t strSize = symCmd->strsize;
    if (symOff < sizeof(mach_header_64) ||
        strOff < sizeof(mach_header_64) ||
        symBytes > execSize ||
        symOff > execSize - symBytes ||
        strSize > execSize ||
        strOff > execSize - strSize) {
        ICL_LOG("Out-of-bounds LC_SYMTAB at %p (symoff=0x%llx, nsyms=%u, stroff=0x%llx, strsize=0x%llx, execSize=0x%zx)",
                reinterpret_cast<const void *>(imageBase), symOff, symCmd->nsyms, strOff, strSize, execSize);
        return 0;
    }

    const auto *syms = reinterpret_cast<const nlist_64 *>(imageBase + symOff);
    const char *strs = reinterpret_cast<const char *>(imageBase + strOff);
    size_t resolvedCount = 0;

    for (uint32_t i = 0; i < symCmd->nsyms && resolvedCount < itemCount; ++i) {
        const nlist_64 &nl = syms[i];
        if ((nl.n_type & N_STAB) != 0 ||
            (nl.n_type & N_TYPE) != N_SECT ||
            nl.n_un.n_strx >= symCmd->strsize ||
            nl.n_value < textVm) {
            continue;
        }
        const uint64_t rel = nl.n_value - textVm;
        if (rel >= execSize) {
            continue;
        }
        const char *symName = strs + nl.n_un.n_strx;
        const size_t maxLen = static_cast<size_t>(symCmd->strsize - nl.n_un.n_strx);

        for (size_t j = 0; j < itemCount; ++j) {
            if (items[j].name == nullptr || items[j].outAddr == nullptr || *items[j].outAddr != 0) {
                continue;
            }
            const size_t targetLen = strlen(items[j].name);
            if (targetLen < maxLen && memcmp(symName, items[j].name, targetLen + 1U) == 0) {
                *items[j].outAddr = imageBase + rel;
                ++resolvedCount;
                break;
            }
        }
    }

    return resolvedCount;
}

static bool commitPendingControllerPatch() {
    if (gControllerPatched) {
        return true;
    }
    if (!gAppleHDARouted || gPendingControllerSlot == nullptr) {
        return false;
    }
    if (*reinterpret_cast<const uint32_t *>(gPendingControllerSlot) != kIntelLegacyBaseCodecId) {
        ICL_LOG("Unexpected value in staged gCodecDescriptions[0]: 0x%08x",
                *reinterpret_cast<const uint32_t *>(gPendingControllerSlot));
        return false;
    }

    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
        ICL_LOG("setKernelWriting(true) failed during atomic AppleHDAController commit");
        return false;
    }
    *reinterpret_cast<volatile uint32_t *>(gPendingControllerSlot) = kIntelIceLakeHdmiCodecId;
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);

    gControllerPatched = true;
    ICL_LOG("Atomically committed AppleHDAController gCodecDescriptions[0]: 0x%08x -> 0x%08x",
            kIntelLegacyBaseCodecId, kIntelIceLakeHdmiCodecId);
    publishStatus();
    return true;
}

static bool stageAppleHDAController(mach_vm_address_t preSolvedSym, mach_vm_address_t address, size_t size) {
    if (gControllerFound || gControllerPatched) {
        return true;
    }

    uint8_t *target = nullptr;
    if (preSolvedSym != 0 && *reinterpret_cast<const uint32_t *>(preSolvedSym) == kIntelLegacyBaseCodecId) {
        target = reinterpret_cast<uint8_t *>(preSolvedSym);
        ICL_DBG("Located gCodecDescriptions directly at %p", target);
    } else if (address != 0 && size > 0x60U) {
        // Relocation-safe pattern scan: match 4 codec IDs at stride 0x18 (6 uint32_t words)
        const uint8_t *base = reinterpret_cast<const uint8_t *>(address);
        const size_t limit = size - 0x60U;
        for (size_t off = 0; off <= limit; off += 4U) {
            const uint32_t *w = reinterpret_cast<const uint32_t *>(base + off);
            if (w[0] == kIntelLegacyBaseCodecId && w[1] == 1U && w[4] == 4U &&
                w[6] == 0x80862808U && w[7] == 1U &&
                w[12] == 0x80862809U && w[13] == 1U &&
                w[18] == kIntelLegacyHdmiCodecId && w[19] == 1U) {
                target = reinterpret_cast<uint8_t *>(address + off);
                ICL_DBG("Matched gCodecDescriptions via scan at %p (offset 0x%zx)", target, off);
                break;
            }
        }
    }

    if (!target) {
        ICL_LOG("Failed to locate gCodecDescriptions in AppleHDAController");
        publishStatus();
        return false;
    }

    gPendingControllerSlot = target;
    gControllerFound = true;
    ICL_DBG("Staged AppleHDAController gCodecDescriptions[0] at %p (waiting for AppleHDA hooks)", target);
    publishStatus();
    (void)commitPendingControllerPatch();
    return true;
}

static bool applyAppleHDAPatches(KernelPatcher &patcher, const AppleHDASymbols &syms) {
    if (gAppleHDARouted) {
        return true;
    }

    // Phase A: Unconditionally install 4 AppleHDAHDMI_DPDriver crash-shield hooks first.
    uint32_t shieldCount = 0;
    if (routeFnAuto(patcher, syms.hdmiMessage,
                    reinterpret_cast<mach_vm_address_t>(wrapHdmiMessage), &gOrgHdmiMessage)) {
        ++shieldCount;
    }
    if (routeFnAuto(patcher, syms.handleValidEDID,
                    reinterpret_cast<mach_vm_address_t>(wrapHandleValidEDIDAction), &gOrgHandleValidEDID)) {
        ++shieldCount;
    }
    if (routeFnAuto(patcher, syms.handleInvalidEDID,
                    reinterpret_cast<mach_vm_address_t>(wrapHandleInvalidEDIDAction), &gOrgHandleInvalidEDID)) {
        ++shieldCount;
    }
    if (routeFnAuto(patcher, syms.handleVideoFmtChange,
                    reinterpret_cast<mach_vm_address_t>(wrapHandleVideoFormatChangeAction), &gOrgHandleVideoFmtChange)) {
        ++shieldCount;
    }

    gHDAShieldCount = shieldCount;
    gHDAShieldRouted = (shieldCount == 4U);
    if (!gHDAShieldRouted) {
        ICL_LOG("Warning: only %u/4 AppleHDAHDMI_DPDriver crash-shield hooks routed", shieldCount);
        publishStatus();
        return false;
    }

    // Phase B: Verify basePinSetControl and all 6 Ice Lake target symbols, then route strictly 5-byte jumps.
    if (syms.basePinSetControl == 0 ||
        syms.createFunctionGroup == 0 ||
        syms.createWidget == 0 ||
        syms.applyHardwareInit == 0 ||
        syms.constructPathMap == 0 ||
        syms.performWidgetInit == 0 ||
        syms.pinSetControl == 0) {
        ICL_LOG("Missing Ice Lake AppleHDA symbols (leaving controller unpatched for safety)");
        publishStatus();
        return false;
    }

    gBaseWidgetPinSetControl = syms.basePinSetControl;

    bool iclOk = true;
    iclOk &= routeFnShort(patcher, syms.createFunctionGroup,
                          reinterpret_cast<mach_vm_address_t>(wrapCreateFunctionGroup), &gOrgCreateFunctionGroup);
    iclOk &= routeFnShort(patcher, syms.createWidget,
                          reinterpret_cast<mach_vm_address_t>(wrapCreateWidget), &gOrgCreateWidget);
    iclOk &= routeFnShort(patcher, syms.applyHardwareInit,
                          reinterpret_cast<mach_vm_address_t>(wrapApplyHardwareInit), &gOrgApplyHardwareInit);
    iclOk &= routeFnShort(patcher, syms.constructPathMap,
                          reinterpret_cast<mach_vm_address_t>(wrapConstructPathMap), &gOrgConstructPathMap);
    iclOk &= routeFnShort(patcher, syms.performWidgetInit,
                          reinterpret_cast<mach_vm_address_t>(wrapPerformWidgetInit), &gOrgPerformWidgetInit);
    iclOk &= routeFnShort(patcher, syms.pinSetControl,
                          reinterpret_cast<mach_vm_address_t>(wrapPinSetControl), &gOrgPinSetControl);

    if (!iclOk) {
        ICL_LOG("routeFunctionShort failed for Ice Lake AppleHDA targets (shield remains active; controller unpatched)");
        publishStatus();
        return false;
    }

    // Phase B2 (optional, non-fatal): enable native Master Volume & Mute controls on AppleHDAEngineOutputDP.
    if (gVolumeMuteFeatureEnabled &&
        syms.dpEngineInitHardware != 0 &&
        syms.dpInitMccsControls != 0 &&
        syms.dpChangeMuteHandler != 0 &&
        syms.dpChangeVolumeHandler != 0 &&
        syms.dpBroadcastMute != 0 &&
        syms.dpBroadcastVolume != 0 &&
        syms.engineClipOutputSamples != 0) {
        bool vmOk = true;
        vmOk &= routeFnShort(patcher, syms.dpEngineInitHardware,
                             reinterpret_cast<mach_vm_address_t>(wrapDpEngineInitHardware), &gOrgDpEngineInitHardware);
        vmOk &= routeFnShort(patcher, syms.dpInitMccsControls,
                             reinterpret_cast<mach_vm_address_t>(wrapInitialiseMCCSControls), &gOrgInitialiseMCCSControls);
        vmOk &= routeFnShort(patcher, syms.dpChangeMuteHandler,
                             reinterpret_cast<mach_vm_address_t>(wrapChangeMuteHandler), &gOrgChangeMuteHandler);
        vmOk &= routeFnShort(patcher, syms.dpChangeVolumeHandler,
                             reinterpret_cast<mach_vm_address_t>(wrapChangeVolumeHandler), &gOrgChangeVolumeHandler);
        vmOk &= routeFnShort(patcher, syms.dpBroadcastMute,
                             reinterpret_cast<mach_vm_address_t>(wrapBroadcastMute), &gOrgBroadcastMute);
        vmOk &= routeFnShort(patcher, syms.dpBroadcastVolume,
                             reinterpret_cast<mach_vm_address_t>(wrapBroadcastVolume), &gOrgBroadcastVolume);
        vmOk &= routeFnShort(patcher, syms.engineClipOutputSamples,
                             reinterpret_cast<mach_vm_address_t>(wrapClipOutputSamples), &gOrgClipOutputSamples);
        gVolumeMuteHookRouted = vmOk;
        if (!vmOk) {
            ICL_LOG("Warning: failed to route native HDMI/DP Volume/Mute hooks (falling back to fixed volume passthrough)");
        }
    } else if (!gVolumeMuteFeatureEnabled) {
        ICL_LOG("Native HDMI/DP Volume & Mute disabled via boot-arg");
    }

    // Phase B3 (optional, non-fatal): auto-restore NID 2 (0x781=3), Pin D0, conn_sel, DIP & amp on S3 wake / stream start.
    if (syms.fgPerformPowerRailRestore != 0 &&
        syms.enginePerformAudioEngineStart != 0) {
        bool wakeOk = true;
        wakeOk &= routeFnShort(patcher, syms.fgPerformPowerRailRestore,
                               reinterpret_cast<mach_vm_address_t>(wrapFgPerformPowerRailRestore),
                               &gOrgFgPerformPowerRailRestore);
        wakeOk &= routeFnShort(patcher, syms.enginePerformAudioEngineStart,
                               reinterpret_cast<mach_vm_address_t>(wrapPerformAudioEngineStart),
                               &gOrgPerformAudioEngineStart);
        gWakeHookRouted = wakeOk;
        if (!wakeOk) {
            ICL_LOG("Warning: failed to route Phase B3 S3 wake-recovery hooks (EDID/pinSetControl recovery remains active)");
        }
    } else {
        ICL_LOG("Warning: missing Phase B3 S3 wake-recovery symbols (EDID/pinSetControl recovery remains active)");
    }

    // Phase C: Activate Ice Lake translation and atomically commit controller gCodecDescriptions[0].
    gAppleHDARouted = true;
    ICL_LOG("Routed 4 AppleHDA crash shields + 6 Ice Lake 0x8086280f targets via routeFunctionShort");
    publishStatus();
    (void)commitPendingControllerPatch();
    return true;
}

static bool solveAppleHDASymbolsViaPatcher(KernelPatcher &patcher, size_t index, AppleHDASymbols &syms) {
    struct PatcherLookup {
        const char *name;
        mach_vm_address_t *out;
    };
    PatcherLookup table[20] = {
        { "__ZN21AppleHDAHDMI_DPDriver7messageEjP9IOServicePv", &syms.hdmiMessage },
        { "__ZN21AppleHDAHDMI_DPDriver21handleValidEDIDActionEP27HDAGFXHeadAssociationStruct", &syms.handleValidEDID },
        { "__ZN21AppleHDAHDMI_DPDriver23handleInvalidEDIDActionEP27HDAGFXHeadAssociationStruct", &syms.handleInvalidEDID },
        { "__ZN21AppleHDAHDMI_DPDriver29handleVideoFormatChangeActionEjP27HDAGFXHeadAssociationStruct", &syms.handleVideoFmtChange },
        { "__ZN14AppleHDAWidget13pinSetControlEh", &syms.basePinSetControl },
        { "__ZN28AppleHDAFunctionGroupFactory27createAppleHDAFunctionGroupEP11DevIdStruct", &syms.createFunctionGroup },
        { "__ZN21AppleHDAWidgetFactory20createAppleHDAWidgetEP11DevIdStruct", &syms.createWidget },
        { "__ZN30AppleHDAFunctionGroup_8086280740applyCodecSpecificHardwareInitializationEv", &syms.applyHardwareInit },
        { "__ZN30AppleHDAFunctionGroup_8086280727constructPathMapByDiscoveryEPP7OSArray", &syms.constructPathMap },
        { "__ZN23AppleHDAWidget_8086280727performWidgetInitializationEh", &syms.performWidgetInit },
        { "__ZN23AppleHDAWidget_8086280713pinSetControlEh", &syms.pinSetControl },
        { "__ZN22AppleHDAEngineOutputDP12initHardwareEP9IOService", &syms.dpEngineInitHardware },
        { "__ZN22AppleHDAEngineOutputDP21intialiseMCCSControlsEv", &syms.dpInitMccsControls },
        { "__ZN22AppleHDAEngineOutputDP17changeMuteHandlerEP8OSObjectP14IOAudioControlii", &syms.dpChangeMuteHandler },
        { "__ZN22AppleHDAEngineOutputDP19changeVolumeHandlerEP8OSObjectP14IOAudioControlii", &syms.dpChangeVolumeHandler },
        { "__ZN22AppleHDAEngineOutputDP34broadcastMuteToControlsWithBindingEP15AppleHDAPathSetjj", &syms.dpBroadcastMute },
        { "__ZN22AppleHDAEngineOutputDP36broadcastVolumeToControlsWithBindingEP15AppleHDAPathSetjjb", &syms.dpBroadcastVolume },
        { "__ZN14AppleHDAEngine17clipOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream", &syms.engineClipOutputSamples },
        { "__ZN30AppleHDAFunctionGroup_8086280723performPowerRailRestoreEv", &syms.fgPerformPowerRailRestore },
        { "__ZN14AppleHDAEngine23performAudioEngineStartEv", &syms.enginePerformAudioEngineStart }
    };

    for (auto &entry : table) {
        *entry.out = patcher.solveSymbol(index, entry.name);
        patcher.clearError();
    }
    return true;
}

// ---------------------------------------------------------------------------
// 7. Tahoe SimpleHDA interception: OSKext::withPrelinkedInfoDict hook
// ---------------------------------------------------------------------------

static void *wrapWithPrelinkedInfoDict(OSDictionary *infoDict, bool doCoalesedSlides, uint32_t kcKind) {
    auto org = reinterpret_cast<WithPrelinkedInfoDictFn>(gOrgWithPrelinkedInfoDict);
    if (!org) {
        return nullptr;
    }
    if (!infoDict || !gPatcher || !gPeGetKcSlide) {
        return org(infoDict, doCoalesedSlides, kcKind);
    }

    auto *bundleId = OSDynamicCast(OSString, infoDict->getObject("CFBundleIdentifier"));
    if (!bundleId) {
        return org(infoDict, doCoalesedSlides, kcKind);
    }

    const bool isController = bundleId->isEqualTo("com.apple.driver.AppleHDAController");
    const bool isAppleHDA   = !isController && bundleId->isEqualTo("com.apple.driver.AppleHDA");
    if (!isController && !isAppleHDA) {
        return org(infoDict, doCoalesedSlides, kcKind);
    }

    // Must read _Prelink* and parse in-memory LC_SYMTAB BEFORE XNU initWithPrelinkedInfoDict removes keys / slides cmds.
    auto *loadNum = OSDynamicCast(OSNumber, infoDict->getObject("_PrelinkExecutableLoadAddr"));
    auto *sizeNum = OSDynamicCast(OSNumber, infoDict->getObject("_PrelinkExecutableSize"));
    if (!loadNum || !sizeNum) {
        ICL_LOG("Missing _Prelink metadata for %s", bundleId->getCStringNoCopy());
        return org(infoDict, doCoalesedSlides, kcKind);
    }

    const uint64_t unslidAddr = loadNum->unsigned64BitValue();
    const size_t execSize     = static_cast<size_t>(sizeNum->unsigned64BitValue());
    const mach_vm_address_t imageBase = static_cast<mach_vm_address_t>(unslidAddr + gPeGetKcSlide(0));

    mach_vm_address_t ctrlCodecDescSym = 0;
    AppleHDASymbols hdaSyms = {};

    if (isController) {
        SymLookup ctrlLookups[1] = {
            { "__ZL18gCodecDescriptions", &ctrlCodecDescSym }
        };
        (void)resolvePrelinkedSymbols(imageBase, execSize, ctrlLookups, 1U);
    } else {
        SymLookup hdaLookups[20] = {
            { "__ZN21AppleHDAHDMI_DPDriver7messageEjP9IOServicePv", &hdaSyms.hdmiMessage },
            { "__ZN21AppleHDAHDMI_DPDriver21handleValidEDIDActionEP27HDAGFXHeadAssociationStruct", &hdaSyms.handleValidEDID },
            { "__ZN21AppleHDAHDMI_DPDriver23handleInvalidEDIDActionEP27HDAGFXHeadAssociationStruct", &hdaSyms.handleInvalidEDID },
            { "__ZN21AppleHDAHDMI_DPDriver29handleVideoFormatChangeActionEjP27HDAGFXHeadAssociationStruct", &hdaSyms.handleVideoFmtChange },
            { "__ZN14AppleHDAWidget13pinSetControlEh", &hdaSyms.basePinSetControl },
            { "__ZN28AppleHDAFunctionGroupFactory27createAppleHDAFunctionGroupEP11DevIdStruct", &hdaSyms.createFunctionGroup },
            { "__ZN21AppleHDAWidgetFactory20createAppleHDAWidgetEP11DevIdStruct", &hdaSyms.createWidget },
            { "__ZN30AppleHDAFunctionGroup_8086280740applyCodecSpecificHardwareInitializationEv", &hdaSyms.applyHardwareInit },
            { "__ZN30AppleHDAFunctionGroup_8086280727constructPathMapByDiscoveryEPP7OSArray", &hdaSyms.constructPathMap },
            { "__ZN23AppleHDAWidget_8086280727performWidgetInitializationEh", &hdaSyms.performWidgetInit },
            { "__ZN23AppleHDAWidget_8086280713pinSetControlEh", &hdaSyms.pinSetControl },
            { "__ZN22AppleHDAEngineOutputDP12initHardwareEP9IOService", &hdaSyms.dpEngineInitHardware },
            { "__ZN22AppleHDAEngineOutputDP21intialiseMCCSControlsEv", &hdaSyms.dpInitMccsControls },
            { "__ZN22AppleHDAEngineOutputDP17changeMuteHandlerEP8OSObjectP14IOAudioControlii", &hdaSyms.dpChangeMuteHandler },
            { "__ZN22AppleHDAEngineOutputDP19changeVolumeHandlerEP8OSObjectP14IOAudioControlii", &hdaSyms.dpChangeVolumeHandler },
            { "__ZN22AppleHDAEngineOutputDP34broadcastMuteToControlsWithBindingEP15AppleHDAPathSetjj", &hdaSyms.dpBroadcastMute },
            { "__ZN22AppleHDAEngineOutputDP36broadcastVolumeToControlsWithBindingEP15AppleHDAPathSetjjb", &hdaSyms.dpBroadcastVolume },
            { "__ZN14AppleHDAEngine17clipOutputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream", &hdaSyms.engineClipOutputSamples },
            { "__ZN30AppleHDAFunctionGroup_8086280723performPowerRailRestoreEv", &hdaSyms.fgPerformPowerRailRestore },
            { "__ZN14AppleHDAEngine23performAudioEngineStartEv", &hdaSyms.enginePerformAudioEngineStart }
        };
        const size_t found = resolvePrelinkedSymbols(imageBase, execSize, hdaLookups, 20U);
        ICL_DBG("Prelinked AppleHDA resolved %zu/20 symbols at %p (size=0x%zx)",
                found, reinterpret_cast<const void *>(imageBase), execSize);
    }

    void *kext = org(infoDict, doCoalesedSlides, kcKind);
    if (!kext) {
        ICL_LOG("OSKext::withPrelinkedInfoDict returned null for %s", bundleId->getCStringNoCopy());
        return nullptr;
    }

    if (isController) {
        (void)stageAppleHDAController(ctrlCodecDescSym, imageBase, execSize);
    } else {
        (void)applyAppleHDAPatches(*gPatcher, hdaSyms);
    }

    return kext;
}

static void onPatcherLoadCallback(void * /*user*/, KernelPatcher &patcher) {
    gPatcher = &patcher;
    gPatcherReady = true;

    mach_vm_address_t slideSym = patcher.solveSymbol(KernelPatcher::KernelID, "_PE_get_kc_slide");
    patcher.clearError();
    mach_vm_address_t prelinkSym = patcher.solveSymbol(
        KernelPatcher::KernelID,
        "__ZN6OSKext21withPrelinkedInfoDictEP12OSDictionaryb7kc_kind");
    patcher.clearError();

    if (slideSym == 0 || prelinkSym == 0) {
        ICL_LOG("Failed to solve kernel prelink symbols (slide=0x%llx, prelink=0x%llx)",
                slideSym, prelinkSym);
        publishStatus();
        return;
    }

    gPeGetKcSlide = reinterpret_cast<PeGetKcSlideFn>(slideSym);
    if (routeFnAuto(patcher,
                    prelinkSym,
                    reinterpret_cast<mach_vm_address_t>(wrapWithPrelinkedInfoDict),
                    &gOrgWithPrelinkedInfoDict)) {
        gPrelinkHookRouted = true;
        ICL_LOG("Routed OSKext::withPrelinkedInfoDict via onPatcherLoad (Tahoe SimpleHDA ready)");
    } else {
        ICL_LOG("Failed to route OSKext::withPrelinkedInfoDict");
    }
    publishStatus();
}

// ---------------------------------------------------------------------------
// Fallback onKextLoad path (non-Tahoe kernels where AppleHDA is in BootKC/S/L/E)
// ---------------------------------------------------------------------------

const char *kControllerPaths[] = {
    "/System/Library/Extensions/AppleHDA.kext/Contents/PlugIns/AppleHDAController.kext/Contents/MacOS/AppleHDAController"
};

const char *kAppleHDAPaths[] = {
    "/System/Library/Extensions/AppleHDA.kext/Contents/MacOS/AppleHDA"
};

KernelPatcher::KextInfo gKextList[] = {
    {
        "com.apple.driver.AppleHDAController",
        kControllerPaths,
        1,
        { false, false, false, false, false, false },
        { false, false },
        KernelPatcher::KextInfo::Unloaded
    },
    {
        "com.apple.driver.AppleHDA",
        kAppleHDAPaths,
        1,
        { false, true, false, false, false, false },
        { false, false },
        KernelPatcher::KextInfo::Unloaded
    }
};

static void onKextLoadCallback(void * /*user*/,
                               KernelPatcher &patcher,
                               size_t index,
                               mach_vm_address_t address,
                               size_t size) {
    if (gKextList[0].loadIndex != 0 && index == gKextList[0].loadIndex) {
        if (!gControllerFound && !gControllerPatched) {
            mach_vm_address_t sym = patcher.solveSymbol(index, "__ZL18gCodecDescriptions");
            patcher.clearError();
            (void)stageAppleHDAController(sym, address, size);
        }
    } else if (gKextList[1].loadIndex != 0 && index == gKextList[1].loadIndex) {
        if (!gAppleHDARouted) {
            AppleHDASymbols syms = {};
            (void)solveAppleHDASymbolsViaPatcher(patcher, index, syms);
            (void)applyAppleHDAPatches(patcher, syms);
        }
    }
}

const char *kDisableArgs[] = { "-iclhdmioff" };
const char *kDebugArgs[]   = { "-iclhdmidbg" };
const char *kBetaArgs[]    = { "-iclhdmibeta" };

bool gStartSuccess = false;

struct VerbBatch {
    void *codec;
    OSArray *req;
    OSArray *res;
};

static IOReturn runVerbBatchAction(OSObject *, void *arg0, void *, void *, void *) {
    auto *b = static_cast<VerbBatch *>(arg0);
    auto execVerb = vtableFn<CodecExecVerbFn>(b->codec, 0x868);
    for (unsigned i = 0; i < b->req->getCount(); ++i) {
        OSNumber *n = OSDynamicCast(OSNumber, b->req->getObject(i));
        uint64_t out = static_cast<uint64_t>(static_cast<uint32_t>(kIOReturnBadArgument)) << 32;
        if (n) {
            uint64_t v     = n->unsigned64BitValue();
            uint32_t nid   = static_cast<uint32_t>((v >> 32) & 0xffU);
            uint32_t verb  = static_cast<uint32_t>((v >> 16) & 0xffffU);
            uint32_t param = static_cast<uint32_t>(v & 0xffffU);
            if (nid <= 0x0bU) {
                uint32_t resp = 0;
                IOReturn r = execVerb(b->codec, nid, verb, param, &resp, 1U);
                out = (static_cast<uint64_t>(static_cast<uint32_t>(r)) << 32) | resp;
            }
        }
        OSNumber *o = OSNumber::withNumber(static_cast<unsigned long long>(out), 64);
        if (o) {
            b->res->setObject(o);
            o->release();
        }
    }
    return kIOReturnSuccess;
}

} // namespace

class __attribute__((visibility("default"))) IceLakeHDMIAudio : public IOService {
    OSDeclareDefaultStructors(IceLakeHDMIAudio)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(IceLakeHDMIAudio, IOService)

IOService *IceLakeHDMIAudio::probe(IOService *provider, SInt32 *score) {
    return IOService::probe(provider, score) ? (gStartSuccess ? this : nullptr) : nullptr;
}

bool IceLakeHDMIAudio::start(IOService *provider) {
    if (!IOService::start(provider)) {
        return false;
    }
    publishStatus();
    registerService();
    return gStartSuccess;
}

void IceLakeHDMIAudio::stop(IOService *provider) {
    IOService::stop(provider);
}

IOReturn IceLakeHDMIAudio::setProperties(OSObject *properties) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d) {
        return kIOReturnBadArgument;
    }
    OSArray *req = OSDynamicCast(OSArray, d->getObject("ICLVerbs"));
    if (!req) {
        return kIOReturnUnsupported;
    }
    if (req->getCount() == 0 || req->getCount() > 256) {
        return kIOReturnBadArgument;
    }
    void *codec = gActive280FCodec;
    IOService *codecSvc = codec ? OSDynamicCast(IOService, reinterpret_cast<OSObject *>(codec)) : nullptr;
    if (!codecSvc) {
        return kIOReturnNotReady;
    }
    OSArray *res = OSArray::withCapacity(req->getCount());
    if (!res) {
        return kIOReturnNoMemory;
    }
    VerbBatch b { codec, req, res };
    IOWorkLoop *wl = codecSvc->getWorkLoop();
    IOReturn rc = wl ? wl->runAction(&runVerbBatchAction, this, &b)
                     : runVerbBatchAction(this, &b, nullptr, nullptr, nullptr);
    setProperty("ICLVerbResults", res);
    res->release();
    return rc;
}

extern "C" {

kern_return_t IceLakeHDMIAudio_kern_start(kmod_info_t * /*ki*/, void * /*d*/) {
    gKextStarted = true;

    char argBuf[64] = {};
    if (PE_parse_boot_argn("-iclhdmidbg", argBuf, sizeof(argBuf)) ||
        PE_parse_boot_argn("-liludbgall", argBuf, sizeof(argBuf))) {
        gDebugEnabled = true;
    }
    if (PE_parse_boot_argn("-iclhdmivoloff", argBuf, sizeof(argBuf)) ||
        PE_parse_boot_argn("-iclhdmimuteoff", argBuf, sizeof(argBuf))) {
        gVolumeMuteFeatureEnabled = false;
    }

    if (lilu.requestAccess(0x78, false) != LiluAPI::NoError) {
        ICL_LOG("lilu.requestAccess failed");
        publishStatus();
        return KERN_SUCCESS;
    }

    bool liluDebug = false;
    LiluAPI::Error err = lilu.shouldLoad(
        "IceLakeHDMIAudio",
        108,
        LiluAPI::AllowNormal | LiluAPI::AllowSafeMode,
        kDisableArgs, 1,
        kDebugArgs, 1,
        kBetaArgs, 1,
        KernelVersion_Catalina,
        KernelVersion_MaxAny,
        liluDebug
    );
    if (liluDebug) {
        gDebugEnabled = true;
    }

    if (err == LiluAPI::NoError) {
        gStartSuccess = true;
        LiluAPI::Error errPatcher = lilu.onPatcherLoad(onPatcherLoadCallback, nullptr);
        LiluAPI::Error errKext    = lilu.onKextLoad(gKextList, 2, onKextLoadCallback, nullptr);
        if (errPatcher != LiluAPI::NoError) {
            ICL_LOG("onPatcherLoad registration error: %d", static_cast<int>(errPatcher));
        }
        if (errKext != LiluAPI::NoError) {
            ICL_LOG("onKextLoad registration error: %d", static_cast<int>(errKext));
        }
        if (errPatcher == LiluAPI::NoError) {
            ICL_LOG("Registered Lilu v1.0.8 listeners (onPatcherLoad + onKextLoad)");
        }
    } else {
        ICL_LOG("Skipped loading via Lilu::shouldLoad (%d)", static_cast<int>(err));
    }

    publishStatus();
    lilu.releaseAccess();
    return KERN_SUCCESS;
}

kern_return_t IceLakeHDMIAudio_kern_stop(kmod_info_t * /*ki*/, void * /*d*/) {
    return gStartSuccess ? KERN_FAILURE : KERN_SUCCESS;
}

} // extern "C"

extern "C" kern_return_t _start(kmod_info_t *ki, void *data);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *data);

KMOD_EXPLICIT_DECL(com.devduong.IceLakeHDMIAudio, "1.0.8", _start, _stop)
__attribute__((visibility("default"))) kmod_start_func_t *_realmain = IceLakeHDMIAudio_kern_start;
__attribute__((visibility("default"))) kmod_stop_func_t  *_antimain = IceLakeHDMIAudio_kern_stop;
__attribute__((visibility("default"))) int _kext_apple_cc = __APPLE_CC__;
