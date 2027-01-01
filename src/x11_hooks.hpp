#pragma once

#include "bridge_internal.hpp"
#include "clipboard_bridge.hpp"

#include <CloverNT/API/Memory/Hook.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace clover_wayland {

class X11SelectionHooks final {
public:
    using SetSelectionOwnerSig = int(X11Display*, X11Atom, X11Window, X11Time);
    using GetSelectionOwnerSig = X11Window(X11Display*, X11Atom);
    using ConvertSelectionSig  = int(X11Display*, X11Atom, X11Atom, X11Atom, X11Window, X11Time);

    X11SelectionHooks() = default;
    ~X11SelectionHooks();

    X11SelectionHooks(const X11SelectionHooks&)            = delete;
    X11SelectionHooks& operator=(const X11SelectionHooks&) = delete;

    void setLogger(LogCallback logger);
    void setDebug(bool debug) noexcept { mDebug = debug; }

    [[nodiscard]] bool isInstalled() const noexcept;

    // Install import hooks strictly on QQ's wrapper.node module.
    [[nodiscard]] bool installForWrapper(ClipboardBridge*                           bridge,
                                         std::weak_ptr<CloverNT::Plugin::Plugin>    owner,
                                         std::string_view                           baseName,
                                         std::string_view                           fullPath,
                                         std::uint64_t                              baseAddress,
                                         std::uint64_t                              imageSize);

    void uninstall() noexcept;

private:
    void log(LogSeverity sev, std::string_view msg) const;

    mutable std::mutex mMutex;
    LogCallback        mLogger;
    bool               mDebug{false};
    bool               mInstalled{false};

    CloverNT::Memory::Hook::DirectHandle<SetSelectionOwnerSig> mSetOwnerHook;
    CloverNT::Memory::Hook::DirectHandle<GetSelectionOwnerSig> mGetOwnerHook;
    CloverNT::Memory::Hook::DirectHandle<ConvertSelectionSig>  mConvertHook;
};

} // namespace clover_wayland
