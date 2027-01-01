#include "clipboard_bridge.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-client.h>

namespace clover_wayland {
namespace {

    constexpr X11Atom kX11XaAtom  = 4UL; // XA_ATOM in <X11/Xatom.h>
    constexpr int kReadTimeoutMs  = 3000;
    constexpr int kWriteTimeoutMs = 30000;

    void BlockAllThreadSignals() noexcept {
        sigset_t all{};
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, nullptr);
    }

    int MsLeft(const std::chrono::steady_clock::time_point end) {
        const auto diff =
                std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        return diff > 0 ? static_cast<int>(diff) : 0;
    }

} // namespace

ClipboardBridge::~ClipboardBridge() {
    stop();
}

void ClipboardBridge::setLogger(LogCallback logger) {
    mLogger = std::move(logger);
    mX11.setLogger(mLogger);
    mWayland.setLogger(mLogger);
}

void ClipboardBridge::setDebug(const bool debug) noexcept {
    mDebug.store(debug, std::memory_order_release);
    mX11.setDebug(debug);
}

void ClipboardBridge::markInitialized(const bool ok, std::string protocol, std::string error) noexcept {
    {
        std::lock_guard lock(mStatusMutex);
        mInitDone     = true;
        mInitFailed   = !ok;
        mProtocolName = std::move(protocol);
        mLastError    = std::move(error);
    }
    mInitCv.notify_all();
}

void ClipboardBridge::waitUntilInitialized(const int timeoutMs) noexcept {
    std::unique_lock lock(mStatusMutex);
    mInitCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this]() { return mInitDone; });
}

BridgeSnapshot ClipboardBridge::snapshot() const {
    BridgeSnapshot snap;
    snap.running      = mRunning.load(std::memory_order_acquire);
    snap.nativeActive = mNativeActive.load(std::memory_order_acquire);
    snap.copyCount    = mCopyCount.load(std::memory_order_relaxed);
    snap.pasteCount   = mPasteCount.load(std::memory_order_relaxed);
    std::lock_guard lock(mStatusMutex);
    snap.initFailed    = mInitFailed;
    snap.protocol      = mProtocolName;
    snap.lastError     = mLastError;
    snap.lastCopyMimes = mLastCopyMimes;
    return snap;
}

void ClipboardBridge::log(const LogSeverity sev, const std::string_view msg) const {
    if (mLogger) {
        mLogger(sev, msg);
    }
}

bool ClipboardBridge::start() {
    if (mRunning.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }

    mStopRequested.store(false, std::memory_order_release);
    mNativeActive.store(false, std::memory_order_release);
    mForeign.store(false, std::memory_order_release);
    mClipboardAtom.store(kX11AtomNone, std::memory_order_release);
    mProxyWindow.store(kX11None, std::memory_order_release);
    mBridgeDisplay.store(nullptr, std::memory_order_release);
    {
        std::lock_guard lock(mStatusMutex);
        mInitDone     = false;
        mInitFailed   = false;
        mProtocolName = "none";
        mLastError.clear();
    }

    if (::pipe2(mWakePipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        log(LogSeverity::Error, "Failed to create wake pipe for clipboard bridge");
        mRunning.store(false, std::memory_order_release);
        return false;
    }

    mStopEventFd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (mStopEventFd < 0) {
        log(LogSeverity::Error, "Failed to create stop eventfd for clipboard bridge");
        ::close(mWakePipe[0]);
        ::close(mWakePipe[1]);
        mWakePipe[0] = mWakePipe[1] = -1;
        mRunning.store(false, std::memory_order_release);
        return false;
    }

    mX11.setIsQqDisplayFn([this](X11Display* dpy) { return isQqDisplay(dpy); });
    mWayland.setCallbacks({
            .onSelection = [this](WaylandOffer* offer) { handleWaylandSelection(offer); },
            .onSend      = [this](std::string_view mime, int fd) { handleWaylandSend(mime, fd); },
            .onCancelled = [this]() { handleWaylandCancelled(); },
            .onFinished  = [this]() { handleWaylandFinished(); },
    });

    try {
        mWorkerThread = std::thread([this]() { workerMain(); });
    } catch (...) {
        log(LogSeverity::Error, "Failed to spawn clipboard bridge worker thread");
        ::close(mStopEventFd);
        ::close(mWakePipe[0]);
        ::close(mWakePipe[1]);
        mStopEventFd = -1;
        mWakePipe[0] = mWakePipe[1] = -1;
        mRunning.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void ClipboardBridge::stop() noexcept {
    if (!mRunning.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    mNativeActive.store(false, std::memory_order_release);
    mStopRequested.store(true, std::memory_order_release);

    if (mStopEventFd >= 0) {
        const std::uint64_t one = 1;
        (void) ::write(mStopEventFd, &one, sizeof(one));
    }
    wake();

    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }

    waitAllIoThreads();

    {
        std::lock_guard lock(mDoneMutex);
        for (ReadJob* j: mDoneReads) {
            delete j;
        }
        mDoneReads.clear();
    }
    {
        std::lock_guard lock(mReqMutex);
        mRequests.clear();
    }

    if (mStopEventFd >= 0) {
        ::close(mStopEventFd);
        mStopEventFd = -1;
    }
    if (mWakePipe[0] >= 0) {
        ::close(mWakePipe[0]);
        mWakePipe[0] = -1;
    }
    if (mWakePipe[1] >= 0) {
        ::close(mWakePipe[1]);
        mWakePipe[1] = -1;
    }

    {
        std::lock_guard lock(mStatusMutex);
        mInitDone     = false;
        mProtocolName = "none";
    }
}

void ClipboardBridge::wake() noexcept {
    if (mWakePipe[1] >= 0) {
        const char c = 1;
        (void) ::write(mWakePipe[1], &c, 1);
    }
}

void ClipboardBridge::rememberQqDisplay(X11Display* dpy) noexcept {
    for (auto& slot: mQqDisplays) {
        X11Display* cur = slot.load(std::memory_order_acquire);
        if (cur == dpy) {
            return;
        }
        X11Display* expected = nullptr;
        if (cur == nullptr && slot.compare_exchange_strong(expected, dpy, std::memory_order_acq_rel)) {
            return;
        }
        if (expected == dpy) {
            return;
        }
    }
}

bool ClipboardBridge::isQqDisplay(X11Display* dpy) const noexcept {
    if (dpy == nullptr) {
        return false;
    }
    for (const auto& slot: mQqDisplays) {
        if (slot.load(std::memory_order_acquire) == dpy) {
            return true;
        }
    }
    return false;
}

bool ClipboardBridge::shouldIntercept(X11Display* dpy, const X11Atom selection) noexcept {
    if (!mNativeActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (dpy == nullptr || dpy == mBridgeDisplay.load(std::memory_order_acquire)) {
        return false;
    }
    if (selection != mClipboardAtom.load(std::memory_order_acquire)) {
        return false;
    }
    rememberQqDisplay(dpy);
    return true;
}

void ClipboardBridge::onXSetSelectionOwner(const X11Window owner) noexcept {
    {
        std::lock_guard lock(mOwnerMutex);
        mQqOwner = owner;
        if (owner != kX11None) {
            ++mCopyGeneration;
        }
    }
    if (owner != kX11None) {
        wake();
    }
}

X11Window ClipboardBridge::onXGetSelectionOwner() noexcept {
    X11Window w = qqOwner();
    if (w == kX11None && mForeign.load(std::memory_order_acquire)) {
        w = mProxyWindow.load(std::memory_order_acquire);
    }
    return w;
}

bool ClipboardBridge::onXConvertSelection(const PasteRequest& req) noexcept {
    bool queued = false;
    {
        std::lock_guard lock(mReqMutex);
        if (mRequests.size() < kMaxPendingRequests) {
            mRequests.push_back(req);
            queued = true;
        }
    }
    if (queued) {
        mPasteCount.fetch_add(1, std::memory_order_relaxed);
        wake();
    }
    return queued;
}

bool ClipboardBridge::popRequest(PasteRequest& out) noexcept {
    std::lock_guard lock(mReqMutex);
    if (mRequests.empty()) {
        return false;
    }
    out = mRequests.front();
    mRequests.pop_front();
    return true;
}

void ClipboardBridge::refusePendingRequests() {
    PasteRequest req{};
    while (popRequest(req)) {
        mX11.refuse(req);
    }

    std::vector<ReadJob*> done;
    {
        std::lock_guard lock(mDoneMutex);
        done.swap(mDoneReads);
    }
    for (ReadJob* j: done) {
        mX11.refuse(j->req);
        delete j;
    }
}

std::uint32_t ClipboardBridge::copyGeneration() const noexcept {
    std::lock_guard lock(mOwnerMutex);
    return mCopyGeneration;
}

X11Window ClipboardBridge::qqOwner() const noexcept {
    std::lock_guard lock(mOwnerMutex);
    return mQqOwner;
}

X11Window ClipboardBridge::clearQqOwnerIfGeneration(const std::uint32_t generation) noexcept {
    std::lock_guard lock(mOwnerMutex);
    if (mCopyGeneration == generation) {
        const X11Window prev = mQqOwner;
        mQqOwner             = kX11None;
        return prev;
    }
    return kX11None;
}

void ClipboardBridge::ioThreadEnter() noexcept {
    std::lock_guard lock(mIoMutex);
    ++mActiveIoThreads;
}

void ClipboardBridge::ioThreadLeave() noexcept {
    std::lock_guard lock(mIoMutex);
    if (mActiveIoThreads > 0) {
        --mActiveIoThreads;
    }
    if (mActiveIoThreads == 0) {
        mIoCv.notify_all();
    }
}

void ClipboardBridge::waitAllIoThreads() noexcept {
    std::unique_lock lock(mIoMutex);
    mIoCv.wait(lock, [this]() { return mActiveIoThreads == 0; });
}

void ClipboardBridge::runReaderThread(ReadJob* job) {
    BlockAllThreadSignals();
    const int  fd  = job->fd;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kReadTimeoutMs);

    std::vector<std::uint8_t> buf;
    buf.reserve(65536);
    std::uint8_t chunk[65536];
    bool         complete = false;

    while (!mStopRequested.load(std::memory_order_acquire)) {
        const int left = MsLeft(end);
        if (left <= 0) {
            break;
        }
        pollfd pfds[2] = {
                {.fd = fd, .events = POLLIN, .revents = 0},
                {.fd = mStopEventFd, .events = POLLIN, .revents = 0},
        };
        const nfds_t nfds = mStopEventFd >= 0 ? 2 : 1;
        const int    pr   = ::poll(pfds, nfds, left);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr <= 0 || (nfds == 2 && (pfds[1].revents & POLLIN))) {
            break;
        }
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            break;
        }
        if (n == 0) {
            complete = true;
            break;
        }
        if (buf.size() + static_cast<std::size_t>(n) > kCacheLimit) {
            break;
        }
        buf.insert(buf.end(), chunk, chunk + n);
    }

    job->data     = std::move(buf);
    job->complete = complete;

    {
        std::lock_guard lock(mDoneMutex);
        mDoneReads.push_back(job);
    }
    wake();

    // Drain remaining bytes before closing on normal timeout so the remote Wayland
    // source does not hit SIGPIPE, unless plugin shutdown was requested.
    if (!complete && !mStopRequested.load(std::memory_order_acquire)) {
        const auto drainEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (!mStopRequested.load(std::memory_order_acquire)) {
            const int left = MsLeft(drainEnd);
            if (left <= 0) {
                break;
            }
            pollfd pfds[2] = {
                    {.fd = fd, .events = POLLIN, .revents = 0},
                    {.fd = mStopEventFd, .events = POLLIN, .revents = 0},
            };
            const nfds_t nfds = mStopEventFd >= 0 ? 2 : 1;
            const int    pr   = ::poll(pfds, nfds, left);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0 || (nfds == 2 && (pfds[1].revents & POLLIN))) {
                break;
            }
            const ssize_t n = ::read(fd, chunk, sizeof(chunk));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
        }
    }

    ::close(fd);
    ioThreadLeave();
}

void ClipboardBridge::runWriterThread(WriteJob* job) {
    BlockAllThreadSignals();
    const int flags = ::fcntl(job->fd, F_GETFL, 0);
    if (flags >= 0) {
        (void) ::fcntl(job->fd, F_SETFL, flags | O_NONBLOCK);
    }

    const auto  end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWriteTimeoutMs);
    std::size_t off = 0;

    while (off < job->data.size() && !mStopRequested.load(std::memory_order_acquire)) {
        const ssize_t w = ::write(job->fd, job->data.data() + off, job->data.size() - off);
        if (w > 0) {
            off += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            break;
        }
        const int left = MsLeft(end);
        if (left <= 0) {
            break;
        }
        pollfd pfds[2] = {
                {.fd = job->fd, .events = POLLOUT, .revents = 0},
                {.fd = mStopEventFd, .events = POLLIN, .revents = 0},
        };
        const nfds_t nfds = mStopEventFd >= 0 ? 2 : 1;
        const int    pr   = ::poll(pfds, nfds, left);
        if (pr <= 0 || (nfds == 2 && (pfds[1].revents & POLLIN)) || (pfds[0].revents & (POLLERR | POLLHUP))) {
            break;
        }
    }

    ::close(job->fd);
    delete job;
    ioThreadLeave();
}

void ClipboardBridge::cacheClear() noexcept {
    mCache.clear();
    mCachedTargets.clear();
}

int ClipboardBridge::cacheFind(const std::string_view target) const noexcept {
    for (std::size_t i = 0; i < mCache.size(); ++i) {
        if (mCache[i].target == target) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool ClipboardBridge::fetchQqData(const std::string_view target, std::vector<std::uint8_t>& out) {
    if (const int idx = cacheFind(target); idx >= 0) {
        out = mCache[static_cast<std::size_t>(idx)].data;
        return true;
    }
    if (mSourceOwner == kX11None) {
        return false;
    }
    auto res = mX11.fetch(mSourceOwner, mX11.internAtom(target), mStopEventFd);
    if (res.status != X11FetchStatus::Ok) {
        return false;
    }
    out = std::move(res.data);
    return true;
}

void ClipboardBridge::cacheFill(const X11Window owner, const MimeList& targets, MimeList& missing) {
    std::size_t total = 0;
    for (const auto& t: targets.items) {
        if (mCache.size() >= kMaxMimes || mStopRequested.load(std::memory_order_acquire)) {
            break;
        }
        if (!isContentName(t)) {
            continue;
        }
        auto res = mX11.fetch(owner, mX11.internAtom(t), mStopEventFd);
        if (res.status == X11FetchStatus::NoAnswer) {
            log(LogSeverity::Warn, "QQ did not provide " + t + ", skipping remaining target cache");
            break;
        }
        if (res.status == X11FetchStatus::Refused) {
            log(LogSeverity::Warn, "QQ has no data for " + t + " (possibly too large for one X11 property), omitting");
            missing.add(t);
            continue;
        }
        if (total + res.data.size() > kCacheLimit) {
            continue;
        }
        total += res.data.size();
        mCache.push_back(CachedItem{.target = t, .data = std::move(res.data)});
    }
}

bool ClipboardBridge::filesExist() {
    std::vector<std::uint8_t> raw;
    if (!fetchQqData("x-special/gnome-copied-files", raw) && !fetchQqData("text/uri-list", raw)) {
        return false;
    }
    const auto paths = extractFilePaths(raw.data(), raw.size());
    if (paths.empty()) {
        return false;
    }
    bool ok = true;
    for (const auto& path: paths) {
        if (::access(path.c_str(), R_OK) != 0) {
            if (mDebug.load(std::memory_order_relaxed)) {
                log(LogSeverity::Debug, "Copied file missing on disk, skipping file URI offer: " + path);
            }
            ok = false;
        }
    }
    return ok;
}

void ClipboardBridge::onQqCopy(const std::uint32_t generation) {
    const X11Window owner = qqOwner();
    if (owner == kX11None) {
        return;
    }

    const auto t0  = std::chrono::steady_clock::now();
    auto       res = mX11.fetch(owner, mX11.targetsAtom(), mStopEventFd);
    if (res.status != X11FetchStatus::Ok || res.data.size() < sizeof(X11Atom)) {
        log(LogSeverity::Warn, "QQ set CLIPBOARD owner but did not answer TARGETS");
        return;
    }

    cacheClear();
    mSourceOwner      = owner;
    mSourceGeneration = generation;

    MimeList          targets;
    MimeList          missing;
    MimeList          offer;
    const std::size_t atomCount = res.data.size() / sizeof(X11Atom);
    for (std::size_t i = 0; i < atomCount; ++i) {
        X11Atom a = kX11AtomNone;
        std::memcpy(&a, res.data.data() + i * sizeof(X11Atom), sizeof(X11Atom));
        const std::string name = mX11.atomName(a);
        if (!name.empty()) {
            targets.add(name);
        }
        if (mCachedTargets.size() < kMaxMimes) {
            mCachedTargets.push_back(a);
        }
    }

    cacheFill(owner, targets, missing);
    if (!missing.empty()) {
        MimeList kept;
        for (const auto& t: targets.items) {
            if (!missing.has(t)) {
                kept.add(t);
            }
        }
        targets = std::move(kept);
    }

    const bool hasFiles = targets.has("x-special/gnome-copied-files") || targets.has("text/uri-list");
    offersFromQQ(targets, !hasFiles || filesExist(), offer);
    if (offer.empty()) {
        log(LogSeverity::Warn, "QQ copied to CLIPBOARD but exposed no transferable MIME formats");
        return;
    }

    if (mWayland.setSource(offer) == 0) {
        const auto elapsedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const std::string joined = offer.join();
        mCopyCount.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lock(mStatusMutex);
            mLastCopyMimes = joined;
        }
        char prefix[128];
        std::snprintf(prefix,
                      sizeof(prefix),
                      "QQ copied -> Wayland (%zu formats cached in %lld ms): ",
                      mCache.size(),
                      static_cast<long long>(elapsedMs));
        log(LogSeverity::Info, std::string(prefix) + joined);
    }
}

void ClipboardBridge::handleWaylandSend(const std::string_view mime, const int fd) {
    if (fd < 0) {
        return;
    }
    std::vector<std::uint8_t> data;
    bool                      ok = false;

    if (isTextName(mime)) {
        ok = fetchQqData("UTF8_STRING", data);
    } else if (mime == "text/uri-list" || mime == "x-special/gnome-copied-files") {
        std::vector<std::uint8_t> raw;
        if (fetchQqData("x-special/gnome-copied-files", raw) || fetchQqData("text/uri-list", raw)) {
            const bool  isUriList = (mime == "text/uri-list");
            std::string uris      = pathsToUris(raw.data(), raw.size(), isUriList ? "\r\n" : "\n");
            if (isUriList) {
                data.assign(uris.begin(), uris.end());
            } else {
                std::string gnome = "copy\n";
                if (!uris.empty()) {
                    gnome.append(uris.data(), uris.size() - 1);
                }
                data.assign(gnome.begin(), gnome.end());
            }
            ok = true;
        }
    } else {
        ok = fetchQqData(mime, data);
    }

    if (!ok) {
        log(LogSeverity::Warn, "Wayland paste request " + std::string(mime) + ": QQ did not provide data");
        ::close(fd);
        return;
    }

    auto* job = new WriteJob{.fd = fd, .data = std::move(data)};
    ioThreadEnter();
    try {
        std::thread([this, job]() { runWriterThread(job); }).detach();
    } catch (...) {
        ioThreadLeave();
        ::close(job->fd);
        delete job;
    }
}

void ClipboardBridge::handleWaylandCancelled() {
    cacheClear();
    mSourceOwner = kX11None;
    const X11Window prev = clearQqOwnerIfGeneration(mSourceGeneration);
    if (prev != kX11None) {
        mX11.clearOwner(prev);
    }
}

void ClipboardBridge::handleWaylandSelection(WaylandOffer* offer) {
    mWayland.destroyOffer(mCurrentOffer);
    mCurrentOffer = offer;
    mForeign.store(mCurrentOffer != nullptr, std::memory_order_release);
}

void ClipboardBridge::handleWaylandFinished() {
    mNativeActive.store(false, std::memory_order_release);
}

bool ClipboardBridge::serveCached(const PasteRequest& req) {
    if (req.target == mX11.targetsAtom()) {
        if (mCachedTargets.empty()) {
            return false;
        }
        mX11.reply(req, kX11XaAtom, 32, mCachedTargets.data(), static_cast<long>(mCachedTargets.size()));
        return true;
    }
    const std::string targetName = mX11.atomName(req.target);
    const int         idx        = targetName.empty() ? -1 : cacheFind(targetName);
    if (idx < 0) {
        return false;
    }
    const auto& bytes = mCache[static_cast<std::size_t>(idx)].data;
    mX11.reply(req, req.target, 8, bytes.data(), static_cast<long>(bytes.size()));
    return true;
}

void ClipboardBridge::handlePasteRequest(const PasteRequest& req) {
    const X11Window owner = qqOwner();
    if (owner != kX11None) {
        const bool fresh = (owner == mSourceOwner && copyGeneration() == mSourceGeneration);
        if (!fresh || !serveCached(req)) {
            mX11.forward(owner, req);
        }
        return;
    }

    if (mCurrentOffer == nullptr) {
        mX11.refuse(req);
        return;
    }

    if (req.target == mX11.targetsAtom()) {
        const auto atoms = targetsForQQ(
                mCurrentOffer->mimes,
                mX11.targetsAtom(),
                mX11.utf8Atom(),
                mX11.gnomeFilesAtom(),
                [this](std::string_view name) { return mX11.internAtom(name); },
                kMaxMimes + 8);
        mX11.reply(req, kX11XaAtom, 32, atoms.data(), static_cast<long>(atoms.size()));
        return;
    }

    const std::string targetName = mX11.atomName(req.target);
    bool              toGnome    = false;
    const std::string mime = targetName.empty() ? std::string{} : mimeForTarget(mCurrentOffer->mimes, targetName, toGnome);
    const int         fd   = mime.empty() ? -1 : mWayland.receive(mCurrentOffer, mime);
    if (fd < 0) {
        if (mDebug.load(std::memory_order_relaxed)) {
            log(LogSeverity::Debug, "QQ paste " + (targetName.empty() ? "?" : targetName) + ": unavailable on Wayland");
        }
        mX11.refuse(req);
        return;
    }

    auto* job = new ReadJob{
            .req      = req,
            .target   = targetName,
            .mime     = mime,
            .fd       = fd,
            .toGnome  = toGnome,
            .complete = false,
            .data     = {},
    };
    ioThreadEnter();
    try {
        std::thread([this, job]() { runReaderThread(job); }).detach();
    } catch (...) {
        ioThreadLeave();
        ::close(fd);
        mX11.refuse(req);
        delete job;
    }
}

void ClipboardBridge::finishReads() {
    std::vector<ReadJob*> done;
    {
        std::lock_guard lock(mDoneMutex);
        done.swap(mDoneReads);
    }

    for (ReadJob* j: done) {
        if (!j->complete) {
            char buf[256];
            std::snprintf(buf,
                          sizeof(buf),
                          "QQ paste %s: %s did not arrive within %d ms",
                          j->target.c_str(),
                          j->mime.c_str(),
                          kReadTimeoutMs);
            log(LogSeverity::Warn, buf);
            mX11.refuse(j->req);
        } else if (j->toGnome) {
            const std::string gnome = urisToGnome(j->data.data(), j->data.size());
            mX11.reply(j->req, j->req.target, 8, gnome.data(), static_cast<long>(gnome.size()));
            if (mDebug.load(std::memory_order_relaxed)) {
                char buf[256];
                std::snprintf(buf,
                              sizeof(buf),
                              "QQ paste %s <- %s (converted): %zu bytes",
                              j->target.c_str(),
                              j->mime.c_str(),
                              gnome.size());
                log(LogSeverity::Debug, buf);
            }
        } else {
            mX11.reply(j->req, j->req.target, 8, j->data.data(), static_cast<long>(j->data.size()));
            if (mDebug.load(std::memory_order_relaxed)) {
                char buf[256];
                std::snprintf(buf,
                              sizeof(buf),
                              "QQ paste %s <- %s: %zu bytes",
                              j->target.c_str(),
                              j->mime.c_str(),
                              j->data.size());
                log(LogSeverity::Debug, buf);
            }
        }
        delete j;
    }
}

void ClipboardBridge::workerMain() {
    BlockAllThreadSignals();

    const int xfd = mX11.open();
    if (xfd < 0) {
        log(LogSeverity::Warn, "Cannot connect to X11; Wayland clipboard bridge inactive");
        markInitialized(false, "none", "Failed to connect to XWayland (DISPLAY)");
        return;
    }
    mBridgeDisplay.store(mX11.display(), std::memory_order_release);

    const int wfd = mWayland.open();
    if (wfd < 0) {
        mBridgeDisplay.store(nullptr, std::memory_order_release);
        mX11.close();
        markInitialized(false, "none", "Compositor does not expose ext-data-control-v1 or wlr-data-control-unstable-v1");
        return;
    }

    mProxyWindow.store(mX11.proxyWindow(), std::memory_order_release);
    mClipboardAtom.store(mX11.clipboardAtom(), std::memory_order_release);
    mNativeActive.store(true, std::memory_order_release);
    markInitialized(true, mWayland.protocolName(), {});

    {
        char buf[160];
        std::snprintf(buf,
                      sizeof(buf),
                      "Clipboard bridge ready (pid=%d, protocol=%s)",
                      static_cast<int>(::getpid()),
                      mWayland.protocolName());
        log(LogSeverity::Info, buf);
    }

    std::uint32_t seenGen = copyGeneration();
    while (!mStopRequested.load(std::memory_order_acquire)) {
        wl_display* wdpy = mWayland.display();
        while (wl_display_prepare_read(wdpy) != 0) {
            wl_display_dispatch_pending(wdpy);
        }
        wl_display_flush(wdpy);

        pollfd pfds[4] = {
                {.fd = wfd, .events = POLLIN, .revents = 0},
                {.fd = mWakePipe[0], .events = POLLIN, .revents = 0},
                {.fd = xfd, .events = POLLIN, .revents = 0},
                {.fd = mStopEventFd, .events = POLLIN, .revents = 0},
        };
        const int timeout = mX11.hasPending() ? 0 : -1;
        const int pr      = ::poll(pfds, 4, timeout);

        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            wl_display_read_events(wdpy);
        } else {
            wl_display_cancel_read(wdpy);
        }

        if (mStopRequested.load(std::memory_order_acquire) || (pr > 0 && (pfds[3].revents & POLLIN))) {
            break;
        }

        if (wl_display_dispatch_pending(wdpy) < 0 || (pfds[0].revents & (POLLERR | POLLHUP)) || !mWayland.hasDevice()) {
            log(LogSeverity::Warn, "Wayland data-control connection lost; falling back to X11 clipboard");
            mNativeActive.store(false, std::memory_order_release);
            markInitialized(false, "none", "Wayland data-control connection lost");
            break;
        }

        if (pfds[1].revents & POLLIN) {
            char drainBuf[64];
            while (::read(mWakePipe[0], drainBuf, sizeof(drainBuf)) > 0) {}
        }

        mX11.drain();

        const std::uint32_t gen = copyGeneration();
        if (gen != seenGen) {
            seenGen = gen;
            onQqCopy(gen);
        }

        finishReads();

        PasteRequest req{};
        while (popRequest(req)) {
            handlePasteRequest(req);
        }
    }

    mNativeActive.store(false, std::memory_order_release);
    refusePendingRequests();
    cacheClear();
    mWayland.destroyOffer(mCurrentOffer);
    mCurrentOffer = nullptr;
    mForeign.store(false, std::memory_order_release);
    mWayland.close();
    mBridgeDisplay.store(nullptr, std::memory_order_release);
    mX11.close();
}

} // namespace clover_wayland
