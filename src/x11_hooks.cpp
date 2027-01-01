#include "x11_hooks.hpp"

#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <link.h>
#include <sched.h>
#include <string>
#include <vector>

#include <X11/Xlib.h>

namespace clover_wayland {
namespace {

    using SetOwnerFn = int (*)(Display*, Atom, Window, Time);
    using GetOwnerFn = Window (*)(Display*, Atom);
    using ConvertFn  = int (*)(Display*, Atom, Atom, Atom, Window, Time);

    std::atomic<ClipboardBridge*> gBridge{nullptr};
    std::atomic<bool>             gDebug{false};
    std::atomic<std::uintptr_t>   gWrapperBase{0};
    std::atomic<std::uintptr_t>   gWrapperEnd{0};

    std::atomic<SetOwnerFn> gOrigSetOwner{nullptr};
    std::atomic<GetOwnerFn> gOrigGetOwner{nullptr};
    std::atomic<ConvertFn>  gOrigConvert{nullptr};

    std::atomic<SetOwnerFn> gRealSetOwner{nullptr};
    std::atomic<GetOwnerFn> gRealGetOwner{nullptr};
    std::atomic<ConvertFn>  gRealConvert{nullptr};

    std::atomic<std::uint64_t> gSetOwnerCalls{0};
    std::atomic<std::uint64_t> gGetOwnerCalls{0};
    std::atomic<std::uint64_t> gConvertCalls{0};
    std::atomic<int>           gInFlightDetours{0};

    struct ScopedInFlight final {
        ScopedInFlight() noexcept { gInFlightDetours.fetch_add(1, std::memory_order_acq_rel); }
        ~ScopedInFlight() noexcept { gInFlightDetours.fetch_sub(1, std::memory_order_acq_rel); }
    };

    LogCallback gHookLogger;
    std::mutex  gHookLoggerMutex;

    void HookLog(const LogSeverity sev, const std::string_view msg) {
        std::lock_guard lock(gHookLoggerMutex);
        if (gHookLogger) {
            gHookLogger(sev, msg);
        }
    }

    template <typename Fn>
    [[nodiscard]] Fn SelectCallableOriginal(const std::atomic<Fn>& origSlot, const std::atomic<Fn>& realSlot) noexcept {
        Fn orig = origSlot.load(std::memory_order_acquire);
        const auto addr = reinterpret_cast<std::uintptr_t>(orig);
        const auto base = gWrapperBase.load(std::memory_order_acquire);
        const auto end  = gWrapperEnd.load(std::memory_order_acquire);
        // On Linux ELF modules without BIND_NOW, an unresolved PLT/GOT entry points into
        // the module's own .plt stub. Calling that stub would invoke _dl_runtime_resolve
        // and overwrite our patched GOT slot with the real libX11 address.
        if (orig == nullptr || (base != 0 && addr >= base && addr < end)) {
            return realSlot.load(std::memory_order_acquire);
        }
        return orig;
    }

    bool ResolveRealX11Functions() {
        void* handle = ::dlopen("libX11.so.6", RTLD_NOLOAD | RTLD_NOW);
        if (handle == nullptr) {
            handle = ::dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
        }
        SetOwnerFn setFn = nullptr;
        GetOwnerFn getFn = nullptr;
        ConvertFn  cvtFn = nullptr;
        if (handle != nullptr) {
            setFn = reinterpret_cast<SetOwnerFn>(::dlsym(handle, "XSetSelectionOwner"));
            getFn = reinterpret_cast<GetOwnerFn>(::dlsym(handle, "XGetSelectionOwner"));
            cvtFn = reinterpret_cast<ConvertFn>(::dlsym(handle, "XConvertSelection"));
            ::dlclose(handle);
        }
        if (setFn == nullptr) {
            setFn = &::XSetSelectionOwner;
        }
        if (getFn == nullptr) {
            getFn = &::XGetSelectionOwner;
        }
        if (cvtFn == nullptr) {
            cvtFn = &::XConvertSelection;
        }
        gRealSetOwner.store(setFn, std::memory_order_release);
        gRealGetOwner.store(getFn, std::memory_order_release);
        gRealConvert.store(cvtFn, std::memory_order_release);
        return setFn != nullptr && getFn != nullptr && cvtFn != nullptr;
    }

    auto FindWrapperFullPathViaPhdr() -> std::string {
        struct SearchCtx {
            std::string found;
        } ctx;

        ::dl_iterate_phdr(
                [](dl_phdr_info* info, std::size_t, void* data) -> int {
                    if (info == nullptr || info->dlpi_name == nullptr) {
                        return 0;
                    }
                    const std::string_view name(info->dlpi_name);
                    if (name == "wrapper.node" || name.ends_with("/wrapper.node")) {
                        static_cast<SearchCtx*>(data)->found = std::string(name);
                        return 1;
                    }
                    return 0;
                },
                &ctx);
        return ctx.found;
    }

    int DetourXSetSelectionOwner(Display* dpy, Atom selection, Window owner, Time time) {
        const ScopedInFlight inFlight;
        const auto count = gSetOwnerCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        auto*      bridge = gBridge.load(std::memory_order_acquire);
        const bool hit    = bridge != nullptr && bridge->shouldIntercept(dpy, selection);
        if (count == 1 || gDebug.load(std::memory_order_relaxed)) {
            char buf[200];
            std::snprintf(buf,
                          sizeof(buf),
                          "XSetSelectionOwner #%llu (dpy=%p, sel=%lu, owner=0x%lx, intercept=%d)",
                          static_cast<unsigned long long>(count),
                          static_cast<void*>(dpy),
                          selection,
                          owner,
                          hit ? 1 : 0);
            HookLog(count == 1 ? LogSeverity::Info : LogSeverity::Debug, buf);
        }
        if (hit) {
            bridge->onXSetSelectionOwner(owner);
            return 1;
        }
        if (auto orig = SelectCallableOriginal(gOrigSetOwner, gRealSetOwner); orig != nullptr) {
            return orig(dpy, selection, owner, time);
        }
        return 0;
    }

    Window DetourXGetSelectionOwner(Display* dpy, Atom selection) {
        const ScopedInFlight inFlight;
        const auto count  = gGetOwnerCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        auto*      bridge = gBridge.load(std::memory_order_acquire);
        const bool hit    = bridge != nullptr && bridge->shouldIntercept(dpy, selection);
        if (hit) {
            const Window owner = bridge->onXGetSelectionOwner();
            if (gDebug.load(std::memory_order_relaxed)) {
                char buf[192];
                std::snprintf(buf,
                              sizeof(buf),
                              "XGetSelectionOwner #%llu (dpy=%p, sel=%lu) -> 0x%lx",
                              static_cast<unsigned long long>(count),
                              static_cast<void*>(dpy),
                              selection,
                              owner);
                HookLog(LogSeverity::Debug, buf);
            }
            return owner;
        }
        if (auto orig = SelectCallableOriginal(gOrigGetOwner, gRealGetOwner); orig != nullptr) {
            return orig(dpy, selection);
        }
        return None;
    }

    int DetourXConvertSelection(
            Display* dpy, Atom selection, Atom target, Atom property, Window requestor, Time time) {
        const ScopedInFlight inFlight;
        const auto count  = gConvertCalls.fetch_add(1, std::memory_order_relaxed) + 1;
        auto*      bridge = gBridge.load(std::memory_order_acquire);
        const bool hit    = bridge != nullptr && bridge->shouldIntercept(dpy, selection);
        if (count == 1 || gDebug.load(std::memory_order_relaxed)) {
            char buf[224];
            std::snprintf(buf,
                          sizeof(buf),
                          "XConvertSelection #%llu (dpy=%p, sel=%lu, target=%lu, prop=%lu, req=0x%lx, intercept=%d)",
                          static_cast<unsigned long long>(count),
                          static_cast<void*>(dpy),
                          selection,
                          target,
                          property,
                          requestor,
                          hit ? 1 : 0);
            HookLog(count == 1 ? LogSeverity::Info : LogSeverity::Debug, buf);
        }
        if (hit) {
            const PasteRequest req{
                    .requestor = requestor,
                    .target    = target,
                    .property  = property != None ? property : target,
                    .time      = time,
            };
            if (bridge->onXConvertSelection(req)) {
                return 1;
            }
            HookLog(LogSeverity::Warn, "Pending XConvertSelection queue full, falling back to X11");
        }
        if (auto orig = SelectCallableOriginal(gOrigConvert, gRealConvert); orig != nullptr) {
            return orig(dpy, selection, target, property, requestor, time);
        }
        return 0;
    }

} // namespace

X11SelectionHooks::~X11SelectionHooks() {
    uninstall();
}

void X11SelectionHooks::setLogger(LogCallback logger) {
    {
        std::lock_guard lock(mMutex);
        mLogger = logger;
    }
    std::lock_guard lock(gHookLoggerMutex);
    gHookLogger = std::move(logger);
}

void X11SelectionHooks::setDebug(const bool debug) noexcept {
    {
        std::lock_guard lock(mMutex);
        mDebug = debug;
    }
    gDebug.store(debug, std::memory_order_release);
}

bool X11SelectionHooks::isInstalled() const noexcept {
    std::lock_guard lock(mMutex);
    return mInstalled;
}

void X11SelectionHooks::log(const LogSeverity sev, const std::string_view msg) const {
    if (mLogger) {
        mLogger(sev, msg);
    }
}

bool X11SelectionHooks::installForWrapper(ClipboardBridge*                        bridge,
                                          std::weak_ptr<CloverNT::Plugin::Plugin> owner,
                                          const std::string_view                  baseName,
                                          const std::string_view                  fullPath,
                                          const std::uint64_t                     baseAddress,
                                          const std::uint64_t                     imageSize) {
    std::lock_guard lock(mMutex);
    if (mInstalled) {
        return true;
    }
    if (bridge == nullptr) {
        return false;
    }

    if (!ResolveRealX11Functions()) {
        log(LogSeverity::Error, "Failed to resolve real libX11 selection symbols");
        return false;
    }

    gBridge.store(bridge, std::memory_order_release);
    gDebug.store(mDebug, std::memory_order_release);
    gWrapperBase.store(static_cast<std::uintptr_t>(baseAddress), std::memory_order_release);
    gWrapperEnd.store(static_cast<std::uintptr_t>(baseAddress + imageSize), std::memory_order_release);

    std::vector<std::string> moduleCandidates;
    auto                     addCandidate = [&](std::string_view s) {
        if (s.empty()) {
            return;
        }
        for (const auto& existing: moduleCandidates) {
            if (existing == s) {
                return;
            }
        }
        moduleCandidates.emplace_back(s);
    };

    addCandidate(baseName);
    addCandidate("wrapper.node");
    addCandidate(fullPath);
    addCandidate(FindWrapperFullPathViaPhdr());

    const CloverNT::Memory::Hook::Options opts{.owner = std::move(owner), .priority = 0};
    std::string                           lastError;

    for (const auto& modName: moduleCandidates) {
        gOrigSetOwner.store(nullptr, std::memory_order_release);
        gOrigGetOwner.store(nullptr, std::memory_order_release);
        gOrigConvert.store(nullptr, std::memory_order_release);

        auto hSet = CloverNT::Memory::Hook::Import::CreateDirect<SetSelectionOwnerSig>(
                modName, "libX11.so.6", "XSetSelectionOwner", &DetourXSetSelectionOwner, gOrigSetOwner, opts);
        if (!hSet) {
            lastError = "XSetSelectionOwner(" + modName + "): " + hSet.error().message;
            continue;
        }

        auto hGet = CloverNT::Memory::Hook::Import::CreateDirect<GetSelectionOwnerSig>(
                modName, "libX11.so.6", "XGetSelectionOwner", &DetourXGetSelectionOwner, gOrigGetOwner, opts);
        if (!hGet) {
            lastError = "XGetSelectionOwner(" + modName + "): " + hGet.error().message;
            (void) hSet->remove();
            continue;
        }

        auto hCvt = CloverNT::Memory::Hook::Import::CreateDirect<ConvertSelectionSig>(
                modName, "libX11.so.6", "XConvertSelection", &DetourXConvertSelection, gOrigConvert, opts);
        if (!hCvt) {
            lastError = "XConvertSelection(" + modName + "): " + hCvt.error().message;
            (void) hGet->remove();
            (void) hSet->remove();
            continue;
        }

        mSetOwnerHook = std::move(*hSet);
        mGetOwnerHook = std::move(*hGet);
        mConvertHook  = std::move(*hCvt);
        mInstalled    = true;

        auto isLazyStub = [&](auto fn) {
            const auto addr = reinterpret_cast<std::uintptr_t>(fn);
            return baseAddress != 0 && addr >= baseAddress && addr < (baseAddress + imageSize);
        };
        char buf[320];
        std::snprintf(buf,
                      sizeof(buf),
                      "Installed wrapper.node X11 import hooks (module='%s', base=0x%llx, size=0x%llx, "
                      "origSet=%p[lazy=%d], origGet=%p[lazy=%d], origCvt=%p[lazy=%d])",
                      modName.c_str(),
                      static_cast<unsigned long long>(baseAddress),
                      static_cast<unsigned long long>(imageSize),
                      reinterpret_cast<void*>(gOrigSetOwner.load(std::memory_order_acquire)),
                      isLazyStub(gOrigSetOwner.load(std::memory_order_acquire)) ? 1 : 0,
                      reinterpret_cast<void*>(gOrigGetOwner.load(std::memory_order_acquire)),
                      isLazyStub(gOrigGetOwner.load(std::memory_order_acquire)) ? 1 : 0,
                      reinterpret_cast<void*>(gOrigConvert.load(std::memory_order_acquire)),
                      isLazyStub(gOrigConvert.load(std::memory_order_acquire)) ? 1 : 0);
        log(LogSeverity::Info, buf);
        return true;
    }

    gBridge.store(nullptr, std::memory_order_release);
    log(LogSeverity::Error, "Failed to install wrapper.node X11 import hooks: " + lastError);
    return false;
}

void X11SelectionHooks::uninstall() noexcept {
    std::lock_guard lock(mMutex);
    if (mConvertHook) {
        (void) mConvertHook.remove();
        mConvertHook = {};
    }
    if (mGetOwnerHook) {
        (void) mGetOwnerHook.remove();
        mGetOwnerHook = {};
    }
    if (mSetOwnerHook) {
        (void) mSetOwnerHook.remove();
        mSetOwnerHook = {};
    }
    mInstalled = false;
    gBridge.store(nullptr, std::memory_order_release);
    for (int i = 0; i < 200 && gInFlightDetours.load(std::memory_order_acquire) > 0; ++i) {
        ::sched_yield();
    }
    gOrigSetOwner.store(nullptr, std::memory_order_release);
    gOrigGetOwner.store(nullptr, std::memory_order_release);
    gOrigConvert.store(nullptr, std::memory_order_release);
    gWrapperBase.store(0, std::memory_order_release);
    gWrapperEnd.store(0, std::memory_order_release);
}

} // namespace clover_wayland
