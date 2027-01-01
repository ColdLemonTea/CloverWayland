#include "x11_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <string>

#include <X11/Xatom.h>
#include <X11/Xlib.h>

namespace clover_wayland {
namespace {

    constexpr int kFetchTimeoutMs = 1000;
    constexpr int kNudgeMs        = 25;

    std::mutex                    gErrorHandlerMutex;
    std::atomic<X11BridgeClient*> gActiveClient{nullptr};
    std::atomic<XErrorHandler>    gPrevErrorHandler{nullptr};

    int OnXError(Display* dpy, XErrorEvent* ev) {
        if (ev != nullptr) {
            if (auto* client = gActiveClient.load(std::memory_order_acquire); client != nullptr) {
                if (client->handleXError(dpy, ev->error_code, ev->request_code)) {
                    return 0;
                }
            }
        }
        if (auto prev = gPrevErrorHandler.load(std::memory_order_acquire); prev != nullptr && prev != &OnXError) {
            return prev(dpy, ev);
        }
        return 0;
    }

    int MsLeft(const std::chrono::steady_clock::time_point end) {
        const auto diff =
                std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        return diff > 0 ? static_cast<int>(diff) : 0;
    }

} // namespace

static_assert(std::is_same_v<X11Display, Display>);
static_assert(std::is_same_v<X11Window, Window>);
static_assert(std::is_same_v<X11Atom, Atom>);
static_assert(std::is_same_v<X11Time, Time>);

X11BridgeClient::~X11BridgeClient() {
    close();
}

void X11BridgeClient::setLogger(LogCallback logger) {
    mLogger = std::move(logger);
}

void X11BridgeClient::setIsQqDisplayFn(IsQqDisplayFn fn) {
    mIsQqDisplay = std::move(fn);
}

void X11BridgeClient::log(const LogSeverity sev, const std::string_view msg) const {
    if (mLogger) {
        mLogger(sev, msg);
    }
}

bool X11BridgeClient::initThreads() noexcept {
    return XInitThreads() != 0;
}

bool X11BridgeClient::handleXError(X11Display* dpy, const int errorCode, const int requestCode) {
    if (dpy == mDisplay) {
        char buf[160];
        std::snprintf(buf,
                      sizeof(buf),
                      "X error %d (request %d) on bridge X11 connection, ignored",
                      errorCode,
                      requestCode);
        log(LogSeverity::Warn, buf);
        return true;
    }
    if (mIsQqDisplay && mIsQqDisplay(dpy)) {
        char buf[160];
        std::snprintf(buf,
                      sizeof(buf),
                      "X error %d (request %d) on QQ clipboard X11 connection, ignored",
                      errorCode,
                      requestCode);
        log(LogSeverity::Warn, buf);
        return true;
    }
    return false;
}

int X11BridgeClient::open() {
    close();
    mDisplay = XOpenDisplay(nullptr);
    if (mDisplay == nullptr) {
        log(LogSeverity::Warn, "Failed to open X11 display for clipboard bridge");
        return -1;
    }

    {
        std::lock_guard lock(gErrorHandlerMutex);
        gActiveClient.store(this, std::memory_order_release);
        XErrorHandler prev = XSetErrorHandler(&OnXError);
        if (prev != &OnXError) {
            gPrevErrorHandler.store(prev, std::memory_order_release);
        }
    }

    const Window root = DefaultRootWindow(mDisplay);
    mBridgeWin        = XCreateSimpleWindow(mDisplay, root, 0, 0, 1, 1, 0, 0, 0);
    mWakeWin          = XCreateSimpleWindow(mDisplay, root, 0, 0, 1, 1, 0, 0, 0);

    mAtomClipboard  = XInternAtom(mDisplay, "CLIPBOARD", False);
    mAtomTargets    = XInternAtom(mDisplay, "TARGETS", False);
    mAtomUtf8       = XInternAtom(mDisplay, "UTF8_STRING", False);
    mAtomGnomeFiles = XInternAtom(mDisplay, "x-special/gnome-copied-files", False);
    mAtomUriList    = XInternAtom(mDisplay, "text/uri-list", False);
    mAtomProp       = XInternAtom(mDisplay, "CLOVER_WAYLAND_CLIP", False);
    mAtomWake       = XInternAtom(mDisplay, "CLOVER_WAYLAND_CLIP_WAKE", False);

    XFlush(mDisplay);
    return ConnectionNumber(mDisplay);
}

void X11BridgeClient::close() noexcept {
    if (mDisplay != nullptr) {
        if (mBridgeWin != None) {
            XDestroyWindow(mDisplay, mBridgeWin);
            mBridgeWin = None;
        }
        if (mWakeWin != None) {
            XDestroyWindow(mDisplay, mWakeWin);
            mWakeWin = None;
        }
        XFlush(mDisplay);
        XCloseDisplay(mDisplay);
        mDisplay = nullptr;
    }

    std::lock_guard lock(gErrorHandlerMutex);
    X11BridgeClient* expected = this;
    if (gActiveClient.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
        XErrorHandler prev = gPrevErrorHandler.exchange(nullptr, std::memory_order_acq_rel);
        XErrorHandler cur  = XSetErrorHandler(prev);
        if (cur != &OnXError) {
            (void) XSetErrorHandler(cur);
        }
    }
}

int X11BridgeClient::fd() const noexcept {
    return mDisplay != nullptr ? ConnectionNumber(mDisplay) : -1;
}

bool X11BridgeClient::hasPending() const noexcept {
    return mDisplay != nullptr && XPending(mDisplay) > 0;
}

void X11BridgeClient::nudge(const X11Window owner) {
    XSelectionRequestEvent rq{};
    rq.type       = SelectionRequest;
    rq.send_event = True;
    rq.display    = mDisplay;
    rq.owner      = owner;
    rq.requestor  = mWakeWin;
    rq.selection  = mAtomClipboard;
    rq.target     = mAtomTargets;
    rq.property   = mAtomWake;
    rq.time       = CurrentTime;
    XSendEvent(mDisplay, owner, False, NoEventMask, reinterpret_cast<XEvent*>(&rq));
    XFlush(mDisplay);
}

auto X11BridgeClient::fetch(const X11Window owner, const X11Atom target, const int stopFd) -> X11FetchResult {
    X11FetchResult result;
    if (mDisplay == nullptr || owner == None || target == None) {
        return result;
    }

    XDeleteProperty(mDisplay, mBridgeWin, mAtomProp);
    XSelectionRequestEvent rq{};
    rq.type       = SelectionRequest;
    rq.send_event = True;
    rq.display    = mDisplay;
    rq.owner      = owner;
    rq.requestor  = mBridgeWin;
    rq.selection  = mAtomClipboard;
    rq.target     = target;
    rq.property   = mAtomProp;
    rq.time       = CurrentTime;
    XSendEvent(mDisplay, owner, False, NoEventMask, reinterpret_cast<XEvent*>(&rq));
    XFlush(mDisplay);

    const auto t0  = std::chrono::steady_clock::now();
    const auto end = t0 + std::chrono::milliseconds(kFetchTimeoutMs);
    int        nudges = 0;
    XEvent     ev{};
    bool       answered = false;

    for (;;) {
        while (XCheckTypedWindowEvent(mDisplay, mBridgeWin, SelectionNotify, &ev)) {
            if (ev.xselection.target == target) {
                answered = true;
                break;
            }
        }
        if (answered) {
            break;
        }
        const int left = MsLeft(end);
        if (left <= 0) {
            break;
        }
        pollfd pfds[2] = {
                {.fd = ConnectionNumber(mDisplay), .events = POLLIN, .revents = 0},
                {.fd = stopFd, .events = POLLIN, .revents = 0},
        };
        const nfds_t nfds = stopFd >= 0 ? 2 : 1;
        const int    wait = left < kNudgeMs ? left : kNudgeMs;
        const int    pr   = ::poll(pfds, nfds, wait);
        if (pr > 0 && stopFd >= 0 && (pfds[1].revents & POLLIN)) {
            break;
        }
        if (pr == 0) {
            nudge(owner);
            ++nudges;
        }
    }

    if (mDebug.load(std::memory_order_relaxed)) {
        const auto elapsedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const std::string name = atomName(target);
        char              buf[256];
        std::snprintf(buf,
                      sizeof(buf),
                      "fetch %s from 0x%lx: %s after %lld ms, %d nudge(s)",
                      name.empty() ? "?" : name.c_str(),
                      owner,
                      !answered ? "no answer" : (ev.xselection.property == None ? "refused" : "ok"),
                      static_cast<long long>(elapsedMs),
                      nudges);
        log(LogSeverity::Debug, buf);
    }

    if (!answered) {
        result.status = X11FetchStatus::NoAnswer;
        return result;
    }
    if (ev.xselection.property == None) {
        result.status = X11FetchStatus::Refused;
        return result;
    }

    Atom           type   = None;
    int            format = 0;
    unsigned long  nitems = 0;
    unsigned long  after  = 0;
    unsigned char* data   = nullptr;
    const int      rc     = XGetWindowProperty(mDisplay,
                                               mBridgeWin,
                                               mAtomProp,
                                               0,
                                               0x7fffffffL,
                                               True,
                                               AnyPropertyType,
                                               &type,
                                               &format,
                                               &nitems,
                                               &after,
                                               &data);
    if (rc != Success || data == nullptr || type == None) {
        if (data != nullptr) {
            XFree(data);
        }
        result.status = X11FetchStatus::Refused;
        return result;
    }

    const std::size_t elemSize = (format == 32) ? sizeof(long) : static_cast<std::size_t>(format / 8);
    const std::size_t byteLen  = static_cast<std::size_t>(nitems) * elemSize;
    result.data.resize(byteLen);
    if (byteLen > 0) {
        std::memcpy(result.data.data(), data, byteLen);
    }
    XFree(data);
    result.status = X11FetchStatus::Ok;
    return result;
}

void X11BridgeClient::forward(const X11Window owner, const PasteRequest& req) {
    if (mDisplay == nullptr || owner == None) {
        return;
    }
    XSelectionRequestEvent rq{};
    rq.type       = SelectionRequest;
    rq.send_event = True;
    rq.display    = mDisplay;
    rq.owner      = owner;
    rq.requestor  = req.requestor;
    rq.selection  = mAtomClipboard;
    rq.target     = req.target;
    rq.property   = req.property;
    rq.time       = req.time;
    XSendEvent(mDisplay, owner, False, NoEventMask, reinterpret_cast<XEvent*>(&rq));
    XFlush(mDisplay);
}

void X11BridgeClient::notify(const PasteRequest& req, const X11Atom property) {
    if (mDisplay == nullptr || req.requestor == None) {
        return;
    }
    XSelectionEvent ev{};
    ev.type       = SelectionNotify;
    ev.send_event = True;
    ev.display    = mDisplay;
    ev.requestor  = req.requestor;
    ev.selection  = mAtomClipboard;
    ev.target     = req.target;
    ev.property   = property;
    ev.time       = req.time;
    XSendEvent(mDisplay, req.requestor, False, NoEventMask, reinterpret_cast<XEvent*>(&ev));
    XFlush(mDisplay);
}

void X11BridgeClient::reply(
        const PasteRequest& req, const X11Atom type, const int format, const void* data, const long nitems) {
    if (mDisplay == nullptr) {
        return;
    }
    long maxReq = XExtendedMaxRequestSize(mDisplay);
    if (maxReq <= 0) {
        maxReq = XMaxRequestSize(mDisplay);
    }
    const long wireBytes = nitems * (format / 8);
    if (wireBytes > maxReq * 4 - 1024) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "QQ paste: %ld bytes exceed single X11 property limit, refused", wireBytes);
        log(LogSeverity::Warn, buf);
        notify(req, None);
        return;
    }
    XChangeProperty(mDisplay,
                    req.requestor,
                    req.property,
                    type,
                    format,
                    PropModeReplace,
                    static_cast<const unsigned char*>(data),
                    static_cast<int>(nitems));
    notify(req, req.property);
}

void X11BridgeClient::refuse(const PasteRequest& req) {
    notify(req, None);
}

void X11BridgeClient::clearOwner(const X11Window owner) {
    if (mDisplay == nullptr || owner == None) {
        return;
    }
    XSelectionClearEvent ev{};
    ev.type       = SelectionClear;
    ev.send_event = True;
    ev.display    = mDisplay;
    ev.window     = owner;
    ev.selection  = mAtomClipboard;
    ev.time       = CurrentTime;
    XSendEvent(mDisplay, owner, False, NoEventMask, reinterpret_cast<XEvent*>(&ev));
    XFlush(mDisplay);
}

void X11BridgeClient::drain() {
    if (mDisplay == nullptr) {
        return;
    }
    XEvent ev{};
    while (XPending(mDisplay) > 0) {
        XNextEvent(mDisplay, &ev);
    }
}

auto X11BridgeClient::atomName(const X11Atom atom) -> std::string {
    if (mDisplay == nullptr || atom == None) {
        return {};
    }
    char* name = XGetAtomName(mDisplay, atom);
    if (name == nullptr) {
        return {};
    }
    std::string out(name);
    XFree(name);
    return out;
}

auto X11BridgeClient::internAtom(const std::string_view name) -> X11Atom {
    if (mDisplay == nullptr || name.empty()) {
        return None;
    }
    std::string copy(name);
    return XInternAtom(mDisplay, copy.c_str(), False);
}

} // namespace clover_wayland
