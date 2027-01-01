#pragma once

#include "bridge_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace clover_wayland {

enum class X11FetchStatus : std::uint8_t {
    Ok = 0,
    Refused,
    NoAnswer,
};

struct X11FetchResult {
    X11FetchStatus            status{X11FetchStatus::NoAnswer};
    std::vector<std::uint8_t> data;
};

class X11BridgeClient final {
public:
    using IsQqDisplayFn = std::function<bool(X11Display*)>;

    X11BridgeClient() = default;
    ~X11BridgeClient();

    X11BridgeClient(const X11BridgeClient&)            = delete;
    X11BridgeClient& operator=(const X11BridgeClient&) = delete;

    void setLogger(LogCallback logger);
    void setDebug(bool debug) noexcept { mDebug.store(debug, std::memory_order_release); }
    void setIsQqDisplayFn(IsQqDisplayFn fn);

    [[nodiscard]] int open();
    void              close() noexcept;

    [[nodiscard]] X11Display* display() const noexcept { return mDisplay; }
    [[nodiscard]] int         fd() const noexcept;
    [[nodiscard]] bool        hasPending() const noexcept;

    [[nodiscard]] X11Window proxyWindow() const noexcept { return mBridgeWin; }
    [[nodiscard]] X11Atom   clipboardAtom() const noexcept { return mAtomClipboard; }
    [[nodiscard]] X11Atom   targetsAtom() const noexcept { return mAtomTargets; }
    [[nodiscard]] X11Atom   utf8Atom() const noexcept { return mAtomUtf8; }
    [[nodiscard]] X11Atom   gnomeFilesAtom() const noexcept { return mAtomGnomeFiles; }
    [[nodiscard]] X11Atom   uriListAtom() const noexcept { return mAtomUriList; }

    [[nodiscard]] auto fetch(X11Window owner, X11Atom target, int stopFd = -1) -> X11FetchResult;
    void               forward(X11Window owner, const PasteRequest& req);
    void               reply(const PasteRequest& req, X11Atom type, int format, const void* data, long nitems);
    void               refuse(const PasteRequest& req);
    void               clearOwner(X11Window owner);
    void               drain();

    [[nodiscard]] auto atomName(X11Atom atom) -> std::string;
    [[nodiscard]] auto internAtom(std::string_view name) -> X11Atom;

    [[nodiscard]] static bool initThreads() noexcept;

    // Invoked from static XErrorHandler trampoline.
    [[nodiscard]] bool handleXError(X11Display* dpy, int errorCode, int requestCode);

private:
    void nudge(X11Window owner);
    void notify(const PasteRequest& req, X11Atom property);
    void log(LogSeverity sev, std::string_view msg) const;

    LogCallback       mLogger;
    IsQqDisplayFn     mIsQqDisplay;
    std::atomic<bool> mDebug{false};

    X11Display* mDisplay{nullptr};
    X11Window   mBridgeWin{kX11None};
    X11Window   mWakeWin{kX11None};

    X11Atom mAtomClipboard{kX11AtomNone};
    X11Atom mAtomTargets{kX11AtomNone};
    X11Atom mAtomUtf8{kX11AtomNone};
    X11Atom mAtomGnomeFiles{kX11AtomNone};
    X11Atom mAtomUriList{kX11AtomNone};
    X11Atom mAtomProp{kX11AtomNone};
    X11Atom mAtomWake{kX11AtomNone};
};

} // namespace clover_wayland
