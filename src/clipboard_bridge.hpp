#pragma once

#include "bridge_internal.hpp"
#include "formats.hpp"
#include "wayland_data_control.hpp"
#include "x11_client.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace clover_wayland {

struct BridgeSnapshot {
    bool          running{false};
    bool          nativeActive{false};
    bool          initFailed{false};
    std::string   protocol;
    std::string   lastError;
    std::uint64_t copyCount{0};
    std::uint64_t pasteCount{0};
    std::string   lastCopyMimes;
};

class ClipboardBridge final {
public:
    ClipboardBridge() = default;
    ~ClipboardBridge();

    ClipboardBridge(const ClipboardBridge&)            = delete;
    ClipboardBridge& operator=(const ClipboardBridge&) = delete;

    void setLogger(LogCallback logger);
    void setDebug(bool debug) noexcept;

    [[nodiscard]] bool start();
    void               waitUntilInitialized(int timeoutMs) noexcept;
    void               stop() noexcept;

    // Called from QQ threads via X11 selection hooks (must be lock-light and safe).
    [[nodiscard]] bool      shouldIntercept(X11Display* dpy, X11Atom selection) noexcept;
    void                    onXSetSelectionOwner(X11Window owner) noexcept;
    [[nodiscard]] X11Window onXGetSelectionOwner() noexcept;
    [[nodiscard]] bool      onXConvertSelection(const PasteRequest& req) noexcept;

    [[nodiscard]] bool           isQqDisplay(X11Display* dpy) const noexcept;
    [[nodiscard]] bool           isNativeActive() const noexcept { return mNativeActive.load(std::memory_order_acquire); }
    [[nodiscard]] BridgeSnapshot snapshot() const;

private:
    struct CachedItem {
        std::string               target;
        std::vector<std::uint8_t> data;
    };

    struct ReadJob {
        PasteRequest          req;
        std::string               target;
        std::string               mime;
        int                       fd{-1};
        bool                      toGnome{false};
        bool                      complete{false};
        std::vector<std::uint8_t> data;
    };

    struct WriteJob {
        int                       fd{-1};
        std::vector<std::uint8_t> data;
    };

    void workerMain();
    void wake() noexcept;

    void onQqCopy(std::uint32_t generation);
    void cacheClear() noexcept;
    int  cacheFind(std::string_view target) const noexcept;
    bool fetchQqData(std::string_view target, std::vector<std::uint8_t>& out);
    void cacheFill(X11Window owner, const MimeList& targets, MimeList& missing);
    bool filesExist();
    bool serveCached(const PasteRequest& req);
    void handlePasteRequest(const PasteRequest& req);
    void finishReads();

    void handleWaylandSelection(WaylandOffer* offer);
    void handleWaylandSend(std::string_view mime, int fd);
    void handleWaylandCancelled();
    void handleWaylandFinished();

    void runReaderThread(ReadJob* job);
    void runWriterThread(WriteJob* job);
    void ioThreadEnter() noexcept;
    void ioThreadLeave() noexcept;
    void waitAllIoThreads() noexcept;

    bool popRequest(PasteRequest& out) noexcept;
    void refusePendingRequests();

    std::uint32_t copyGeneration() const noexcept;
    X11Window     qqOwner() const noexcept;
    X11Window     clearQqOwnerIfGeneration(std::uint32_t generation) noexcept;
    void          rememberQqDisplay(X11Display* dpy) noexcept;

    void log(LogSeverity sev, std::string_view msg) const;
    void markInitialized(bool ok, std::string protocol, std::string error) noexcept;

    LogCallback       mLogger;
    std::atomic<bool> mDebug{false};

    int mWakePipe[2] = {-1, -1};
    int mStopEventFd{-1};

    std::atomic<bool>         mRunning{false};
    std::atomic<bool>         mStopRequested{false};
    std::atomic<bool>         mNativeActive{false};
    std::atomic<bool>         mForeign{false};
    std::atomic<X11Atom>      mClipboardAtom{kX11AtomNone};
    std::atomic<X11Window>    mProxyWindow{kX11None};
    std::atomic<X11Display*>  mBridgeDisplay{nullptr};

    mutable std::mutex      mStatusMutex;
    std::condition_variable mInitCv;
    bool                    mInitDone{false};
    bool                    mInitFailed{false};
    std::string             mProtocolName{"none"};
    std::string             mLastError;
    std::string             mLastCopyMimes;
    std::atomic<std::uint64_t> mCopyCount{0};
    std::atomic<std::uint64_t> mPasteCount{0};

    static constexpr std::size_t kMaxQqDisplays = 8;
    std::array<std::atomic<X11Display*>, kMaxQqDisplays> mQqDisplays{};

    mutable std::mutex mOwnerMutex;
    X11Window          mQqOwner{kX11None};
    std::uint32_t      mCopyGeneration{0};

    static constexpr std::size_t kMaxPendingRequests = 64;
    std::mutex                   mReqMutex;
    std::deque<PasteRequest> mRequests;

    std::mutex              mDoneMutex;
    std::vector<ReadJob*>   mDoneReads;

    std::mutex              mIoMutex;
    std::condition_variable mIoCv;
    std::size_t             mActiveIoThreads{0};

    // Worker-thread-only state.
    X11BridgeClient         mX11;
    WaylandDataControl      mWayland;
    WaylandOffer*           mCurrentOffer{nullptr};
    X11Window               mSourceOwner{kX11None};
    std::uint32_t           mSourceGeneration{0};
    std::vector<CachedItem> mCache;
    std::vector<X11Atom>    mCachedTargets;

    std::thread mWorkerThread;
};

} // namespace clover_wayland
