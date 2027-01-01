#include "bridge_internal.hpp"
#include "clipboard_bridge.hpp"
#include "x11_client.hpp"
#include "x11_hooks.hpp"

#include <CloverNT/API/Events/EventBus.hpp>
#include <CloverNT/API/Events/Nt/LoginEvents.hpp>
#include <CloverNT/API/Events/PlatformEvents.hpp>
#include <CloverNT/API/HostEnv.hpp>
#include <CloverNT/API/Logger.hpp>
#include <CloverNT/API/Memory/Memory.hpp>
#include <CloverNT/API/Plugin/PluginBase.hpp>
#include <CloverNT/API/Plugin/PluginManager.hpp>
#include <CloverNT/API/Plugin/RegisterHelper.hpp>

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

using namespace clover_wayland;

bool EnvTruthy(const char* name) noexcept {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
}

bool IsWrapperModuleName(const std::string_view baseName, const std::string_view fullPath) noexcept {
    return baseName == "wrapper.node" || fullPath == "wrapper.node" || fullPath.ends_with("/wrapper.node");
}

bool CheckWaylandMainProcess(std::string& detail) {
    if (EnvTruthy("CLOVER_WAYLAND_DISABLE")) {
        detail = "disabled by CLOVER_WAYLAND_DISABLE";
        return false;
    }

    const char* waylandDisplay = std::getenv("WAYLAND_DISPLAY");
    if (waylandDisplay == nullptr || *waylandDisplay == '\0') {
        detail = "WAYLAND_DISPLAY is unset";
        return false;
    }

    const int fd = ::open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char          args[65536];
        const ssize_t n = ::read(fd, args, sizeof(args) - 1);
        ::close(fd);
        if (n > 0) {
            args[n]          = '\0';
            const char* plat = nullptr;
            const char* hint = std::getenv("ELECTRON_OZONE_PLATFORM_HINT");
            for (ssize_t pos = 0; pos < n; pos += static_cast<ssize_t>(std::strlen(args + pos)) + 1) {
                const char* a = args + pos;
                if (std::strncmp(a, "--type=", 7) == 0) {
                    detail = std::string("helper subprocess (") + a + ")";
                    return false;
                }
                if (std::strncmp(a, "--ozone-platform=", 17) == 0) {
                    plat = a + 17;
                } else if (std::strncmp(a, "--ozone-platform-hint=", 22) == 0) {
                    hint = a + 22;
                }
            }
            if (plat == nullptr) {
                plat = (hint != nullptr && *hint != '\0') ? hint : "auto";
            }
            if (std::strcmp(plat, "wayland") != 0 && std::strcmp(plat, "auto") != 0) {
                detail = std::string("QQ is running with ozone platform '") + plat + "'";
                return false;
            }
        }
    }

    return true;
}

bool CheckClipboardBridgeEligibility(std::string& detail) {
    if (EnvTruthy("CLOVER_WAYLAND_CLIPBOARD_DISABLE") || EnvTruthy("QQ_CLIPBOARD_FIX_DISABLE")) {
        detail = "disabled by environment variable";
        return false;
    }

    const char* x11Display = std::getenv("DISPLAY");
    if (x11Display == nullptr || *x11Display == '\0') {
        detail = "DISPLAY is unset (XWayland unavailable for wrapper.node)";
        return false;
    }

    if (!EnvTruthy("CLOVER_WAYLAND_FORCE") && !EnvTruthy("QQ_CLIPBOARD_FIX_FORCE")) {
        const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
        const char* kde     = std::getenv("KDE_FULL_SESSION");
        if ((desktop != nullptr && std::strstr(desktop, "KDE") != nullptr) || (kde != nullptr && *kde != '\0')) {
            detail = "KDE session detected (KWin syncs XWayland clipboard natively)";
            return false;
        }
    }

    return true;
}

class CloverWaylandPlugin final : public CloverNT::Plugin::PluginBase {
public:
    bool load() {
        mDebug = EnvTruthy("CLOVER_WAYLAND_DEBUG") || EnvTruthy("QQ_CLIPBOARD_DEBUG");
        if (mDebug) {
            logger().setMinLevel(CloverNT::LogLevel::Debug);
        }

        setupLogFile();

        std::string reason;
        if (!CheckWaylandMainProcess(reason)) {
            logger().info("CloverWayland inactive: {}", reason);
            return true;
        }

        auto logCb = [this](const LogSeverity sev, const std::string_view msg) {
            switch (sev) {
            case LogSeverity::Debug:
                logger().debug(msg);
                break;
            case LogSeverity::Info:
                logger().info(msg);
                break;
            case LogSeverity::Warn:
                logger().warn(msg);
                break;
            case LogSeverity::Error:
                logger().error(msg);
                break;
            }
        };

        mOwnerPlugin = CloverNT::Plugin::PluginManager::currentPlugin();

        std::string clipReason;
        if (!CheckClipboardBridgeEligibility(clipReason)) {
            logger().info("Clipboard bridge inactive: {}", clipReason);
            return true;
        }

        if (!X11BridgeClient::initThreads()) {
            logger().warn("XInitThreads() returned 0; continuing with isolated bridge X11 display");
        }

        mBridge.setLogger(logCb);
        mBridge.setDebug(mDebug);
        mHooks.setLogger(logCb);
        mHooks.setDebug(mDebug);

        if (!mBridge.start()) {
            logger().error("Failed to start clipboard bridge worker");
            return false;
        }

        if (auto sub = events().on<CloverNT::Event::Events::DllLoad>(
                    [this](const CloverNT::Event::DllLoadInfo& info) {
                        if (IsWrapperModuleName(info.baseName, info.fullPath)) {
                            logger().info("Detected wrapper.node load via DllLoad: {}", info.fullPath);
                            tryInstallWrapperHooks(info.baseName, info.fullPath, info.baseAddress, info.imageSize);
                        }
                    },
                    CloverNT::Event::EventPriority::High)) {
            mDllLoadSub = std::move(*sub);
        } else {
            logger().warn("Failed to subscribe to clovernt:dll-load: {}", sub.error().message);
        }

        if (auto sub = events().on<CloverNT::Event::Events::Ready>(
                    [this](const CloverNT::Event::ReadyEvent&) {
                        if (!mHooks.isInstalled()) {
                            logger().info("clovernt:ready fired; probing wrapper.node for X11 import hooks");
                            probeAndInstallExistingWrapper();
                        }
                    },
                    CloverNT::Event::EventPriority::Normal)) {
            mReadySub = std::move(*sub);
        } else {
            logger().warn("Failed to subscribe to clovernt:ready: {}", sub.error().message);
        }

        if (!probeAndInstallExistingWrapper()) {
            logger().info("wrapper.node not yet loaded; waiting for DllLoad/Ready event");
        }

        return true;
    }

    bool unload() {
        logger().info("Unloading CloverWayland");
        mDllLoadSub.unsubscribe();
        mReadySub.unsubscribe();
        mHooks.uninstall();
        mBridge.stop();
        mOwnerPlugin.reset();
        logger().flush();
        return true;
    }

private:
    void setupLogFile() {
        try {
            const auto      logsDir = CloverNT::Host::GetLogsDirectory();
            std::error_code ec;
            std::filesystem::create_directories(logsDir, ec);
            const auto logFile = logsDir / "CloverWayland.log";
            if (auto res = logger().setLogFile(logFile.string()); !res) {
                logger().warn("Could not attach plugin log file {}: {}", logFile.string(), res.error().message);
            }
        } catch (...) {}
    }

    bool probeAndInstallExistingWrapper() {
        auto mod = CloverNT::Memory::FindModule("wrapper.node");
        if (!mod) {
            return false;
        }
        return tryInstallWrapperHooks("wrapper.node", mod->name(), mod->base(), mod->size());
    }

    bool tryInstallWrapperHooks(const std::string_view baseName,
                                const std::string_view fullPath,
                                const std::uint64_t    baseAddress,
                                const std::uint64_t    imageSize) {
        std::lock_guard lock(mInstallMutex);
        if (mHooks.isInstalled()) {
            return true;
        }
        return mHooks.installForWrapper(&mBridge, mOwnerPlugin, baseName, fullPath, baseAddress, imageSize);
    }

    std::mutex                              mInstallMutex;
    bool                                    mDebug{false};
    std::weak_ptr<CloverNT::Plugin::Plugin> mOwnerPlugin;
    CloverNT::Event::ScopedSubscription     mDllLoadSub;
    CloverNT::Event::ScopedSubscription     mReadySub;
    ClipboardBridge                         mBridge;
    X11SelectionHooks                       mHooks;
};

} // namespace

CloverNT_REGISTER_PLUGIN(CloverWaylandPlugin)
