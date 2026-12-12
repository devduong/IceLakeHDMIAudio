#pragma once

#include <mach/mach_types.h>
#include <mach/vm_types.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSTypes.h>
#include <stddef.h>
#include <stdint.h>

enum KernelVersion {
    KernelVersion_Catalina = 19,
    KernelVersion_MaxAny   = 99
};

class MachInfo {
public:
    static kern_return_t setKernelWriting(bool enable, IOSimpleLock *lock);
};

class KernelPatcher {
public:
    static constexpr size_t KernelID = 0;

    enum Error {
        NoError = 0
    };

    static IOSimpleLock *kernelWriteLock;

    struct KextInfo {
        static constexpr size_t Unloaded = 0;

        enum SysFlags : size_t {
            Loaded = 0,
            Reloadable,
            Disabled,
            FSOnly,
            FSFallback,
            Reserved,
            SysFlagNum
        };

        const char *id;
        const char **paths;
        size_t pathNum;
        bool sys[SysFlagNum];
        bool user[2];
        size_t loadIndex;
    };

    struct RouteRequest {
        const char *symbol;
        mach_vm_address_t from;
        mach_vm_address_t to;
        mach_vm_address_t *org;
    };

    Error getError();
    void clearError();
    mach_vm_address_t solveSymbol(size_t id, const char *symbol);
    mach_vm_address_t routeFunction(mach_vm_address_t from,
                                    mach_vm_address_t to,
                                    bool buildWrapper = true,
                                    bool kernelRoute = true,
                                    bool revertible = true);
    mach_vm_address_t routeFunctionShort(mach_vm_address_t from,
                                         mach_vm_address_t to,
                                         bool buildWrapper = true,
                                         bool kernelRoute = true,
                                         bool revertible = true);
    bool routeMultiple(size_t id,
                       RouteRequest *requests,
                       size_t num,
                       mach_vm_address_t start = 0,
                       size_t size = 0,
                       bool buildWrapper = true,
                       bool force = false);
};

static_assert(sizeof(KernelPatcher::KextInfo) == 0x28, "KernelPatcher::KextInfo size mismatch with Lilu 1.7.2");
static_assert(sizeof(KernelPatcher::RouteRequest) == 0x20, "KernelPatcher::RouteRequest size mismatch with Lilu 1.7.2");

class LiluAPI {
public:
    enum Error {
        NoError = 0
    };

    enum : uint32_t {
        AllowNormal            = 1,
        AllowInstallerRecovery = 2,
        AllowSafeMode          = 4
    };

    using t_patcherLoaded = void (*)(void *user, KernelPatcher &patcher);

    using t_kextLoaded = void (*)(void *user,
                                  KernelPatcher &patcher,
                                  size_t index,
                                  mach_vm_address_t address,
                                  size_t size);

    Error requestAccess(size_t version = 0x78, bool check = false);
    Error releaseAccess();
    Error shouldLoad(const char *product,
                     size_t version,
                     uint32_t runmode,
                     const char **disableArg,
                     size_t disableArgNum,
                     const char **debugArg,
                     size_t debugArgNum,
                     const char **betaArg,
                     size_t betaArgNum,
                     KernelVersion min,
                     KernelVersion max,
                     bool &printDebug);
    Error onPatcherLoad(t_patcherLoaded callback, void *user = nullptr);
    Error onKextLoad(KernelPatcher::KextInfo *infos,
                     size_t num,
                     t_kextLoaded callback,
                     void *user = nullptr);
};

extern LiluAPI lilu;

extern "C" void lilu_os_log(const char *format, ...);
