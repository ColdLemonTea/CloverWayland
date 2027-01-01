#include "bridge_internal.hpp"
#include "clipboard_bridge.hpp"
#include "x11_client.hpp"
#include "x11_hooks.hpp"

#include <CloverNT/API/Bridge.hpp>
#include <CloverNT/API/Events/EventBus.hpp>
#include <CloverNT/API/Events/Nt/LoginEvents.hpp>
#include <CloverNT/API/Events/PlatformEvents.hpp>
#include <CloverNT/API/HostEnv.hpp>
#include <CloverNT/API/Logger.hpp>
#include <CloverNT/API/Memory/Memory.hpp>
#include <CloverNT/API/Plugin/PluginBase.hpp>
#include <CloverNT/API/Plugin/PluginManager.hpp>
#include <CloverNT/API/Plugin/RegisterHelper.hpp>
#include <CloverNT/API/Reflect/BridgeValue.hpp>
#include <CloverNT/API/Storage/PluginConfig.hpp>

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
using CloverNT::Reflect::BridgeValue;

bool EnvTruthy(const char* name) noexcept {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
}

std::string EnvString(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

bool IsWrapperModuleName(const std::string_view baseName, const std::string_view fullPath) noexcept {
    return baseName == "wrapper.node" || fullPath == "wrapper.node" || fullPath.ends_with("/wrapper.node");
}

struct SessionEnvironment {
    bool        envDisabled{false};
    bool        envClipboardDisabled{false};
    bool        envForceOnKde{false};
    bool        envDebugLog{false};
    bool        isSubprocess{false};
    bool        isWaylandMain{false};
    bool        isKde{false};
    std::string subprocessType;
    std::string ozonePlatform;
    std::string waylandDisplay;
    std::string x11Display;
    std::string desktop;
};

SessionEnvironment DetectSessionEnvironment() {
    SessionEnvironment env;
    env.envDisabled          = EnvTruthy("CLOVER_WAYLAND_DISABLE");
    env.envClipboardDisabled = EnvTruthy("CLOVER_WAYLAND_CLIPBOARD_DISABLE") || EnvTruthy("QQ_CLIPBOARD_FIX_DISABLE");
    env.envForceOnKde        = EnvTruthy("CLOVER_WAYLAND_FORCE") || EnvTruthy("QQ_CLIPBOARD_FIX_FORCE");
    env.envDebugLog          = EnvTruthy("CLOVER_WAYLAND_DEBUG") || EnvTruthy("QQ_CLIPBOARD_DEBUG");
    env.waylandDisplay       = EnvString("WAYLAND_DISPLAY");
    env.x11Display           = EnvString("DISPLAY");
    env.desktop              = EnvString("XDG_CURRENT_DESKTOP");

    const std::string kdeSession = EnvString("KDE_FULL_SESSION");
    env.isKde                    = (env.desktop.find("KDE") != std::string::npos) || !kdeSession.empty();
    if (env.desktop.empty() && env.isKde) {
        env.desktop = "KDE";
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
                    env.isSubprocess   = true;
                    env.subprocessType = a + 7;
                    break;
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
            env.ozonePlatform = plat;
        }
    }

    const bool ozoneWayland = (env.ozonePlatform.empty() || env.ozonePlatform == "wayland" || env.ozonePlatform == "auto");
    env.isWaylandMain       = !env.isSubprocess && !env.waylandDisplay.empty() && ozoneWayland;
    return env;
}

struct PluginSettings {
    bool clipboardEnabled{true};
    bool forceOnKde{false};
    bool debugLog{false};
};

BridgeValue MakeDefaultsBridgeValue() {
    BridgeValue::Object obj;
    obj.emplace_back("clipboardEnabled", BridgeValue{true});
    obj.emplace_back("forceOnKde", BridgeValue{false});
    obj.emplace_back("debugLog", BridgeValue{false});
    return BridgeValue{std::move(obj)};
}

bool ReadBoolField(const BridgeValue& root, const std::string_view key, const bool fallback) noexcept {
    if (const auto* field = root.findField(key); field != nullptr) {
        if (const auto* b = std::get_if<bool>(&field->data); b != nullptr) {
            return *b;
        }
    }
    return fallback;
}

class CloverWaylandPlugin final : public CloverNT::Plugin::PluginBase {
public:
    bool load() {
        mSession = DetectSessionEnvironment();

        setupLogFile();
        loadStoredConfig();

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
        mBridge.setLogger(logCb);
        mHooks.setLogger(logCb);

        if (mSession.isWaylandMain && !mSession.x11Display.empty()) {
            if (!X11BridgeClient::initThreads()) {
                logger().warn("XInitThreads() returned 0; continuing with isolated bridge X11 display");
            }
        }

        registerRpcHandlers();

        if (!mSession.isWaylandMain) {
            logger().info("CloverWayland inactive: not running in QQ native Wayland main process (ozone='{}')",
                          mSession.ozonePlatform);
            return true;
        }

        if (auto sub = events().on<CloverNT::Event::Events::DllLoad>(
                    [this](const CloverNT::Event::DllLoadInfo& info) {
                        if (IsWrapperModuleName(info.baseName, info.fullPath)) {
                            std::lock_guard lock(mStateMutex);
                            if (shouldClipboardRunLocked()) {
                                logger().info("Detected wrapper.node load via DllLoad: {}", info.fullPath);
                                tryInstallWrapperHooksLocked(
                                        info.baseName, info.fullPath, info.baseAddress, info.imageSize);
                            }
                        }
                    },
                    CloverNT::Event::EventPriority::High)) {
            mDllLoadSub = std::move(*sub);
        } else {
            logger().warn("Failed to subscribe to clovernt:dll-load: {}", sub.error().message);
        }

        if (auto sub = events().on<CloverNT::Event::Events::Ready>(
                    [this](const CloverNT::Event::ReadyEvent&) {
                        std::lock_guard lock(mStateMutex);
                        if (shouldClipboardRunLocked() && !mHooks.isInstalled()) {
                            logger().info("clovernt:ready fired; probing wrapper.node for X11 import hooks");
                            probeAndInstallExistingWrapperLocked();
                        }
                    },
                    CloverNT::Event::EventPriority::Normal)) {
            mReadySub = std::move(*sub);
        } else {
            logger().warn("Failed to subscribe to clovernt:ready: {}", sub.error().message);
        }

        {
            std::lock_guard lock(mStateMutex);
            applyRuntimeConfigLocked(/*waitForReady=*/false);
        }
        return true;
    }

    bool unload() {
        logger().info("Unloading CloverWayland");
        mGetStatusRpc.reset();
        mUpdateConfigRpc.reset();
        mDllLoadSub.unsubscribe();
        mReadySub.unsubscribe();
        {
            std::lock_guard lock(mStateMutex);
            mHooks.uninstall();
            mBridge.stop();
        }
        mRawConfig.reset();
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
            mLogFilePath       = logFile.string();
            if (auto res = logger().setLogFile(mLogFilePath); !res) {
                logger().warn("Could not attach plugin log file {}: {}", mLogFilePath, res.error().message);
            }
        } catch (...) {}
    }

    void loadStoredConfig() {
        try {
            mRawConfig = CloverNT::Storage::RawPluginConfig::forPlugin(name());
            if (!mRawConfig) {
                return;
            }
            const BridgeValue defaults = MakeDefaultsBridgeValue();
            (void) mRawConfig->ensureDefaults(defaults);
            (void) mRawConfig->reload();
            const BridgeValue all        = mRawConfig->getAll(&defaults);
            mSettings.clipboardEnabled   = ReadBoolField(all, "clipboardEnabled", true);
            mSettings.forceOnKde         = ReadBoolField(all, "forceOnKde", false);
            mSettings.debugLog           = ReadBoolField(all, "debugLog", false);
            mConfigFilePath              = mRawConfig->filePath().string();
        } catch (...) {
            logger().warn("Failed to load plugin config; using built-in defaults");
        }
    }

    void registerRpcHandlers() {
        const CloverNT::Bridge::HandleOptions opts{
                .visibility = CloverNT::Bridge::Visibility::Private,
                .exposure   = CloverNT::Bridge::Exposure::Renderer,
                .execution  = CloverNT::Bridge::ExecutionPolicy::Inline,
                .overwrite  = true,
        };

        if (auto h = bridge().handle(
                    "getStatus",
                    [this]() -> BridgeValue {
                        std::lock_guard lock(mStateMutex);
                        return buildStatusLocked();
                    },
                    opts)) {
            mGetStatusRpc = std::move(*h);
        } else {
            logger().warn("Failed to register Bridge RPC 'getStatus': {}", h.error().message);
        }

        if (auto h = bridge().handle(
                    "updateConfig",
                    [this](BridgeValue partial) -> BridgeValue {
                        std::lock_guard lock(mStateMutex);
                        if (partial.isObject()) {
                            bool                changed = false;
                            BridgeValue::Object patchObj;

                            if (const auto* f = partial.findField("clipboardEnabled");
                                f != nullptr && std::holds_alternative<bool>(f->data)) {
                                const bool val = std::get<bool>(f->data);
                                if (val != mSettings.clipboardEnabled) {
                                    mSettings.clipboardEnabled = val;
                                    changed                    = true;
                                }
                                patchObj.emplace_back("clipboardEnabled", BridgeValue{val});
                            }
                            if (const auto* f = partial.findField("forceOnKde");
                                f != nullptr && std::holds_alternative<bool>(f->data)) {
                                const bool val = std::get<bool>(f->data);
                                if (val != mSettings.forceOnKde) {
                                    mSettings.forceOnKde = val;
                                    changed              = true;
                                }
                                patchObj.emplace_back("forceOnKde", BridgeValue{val});
                            }
                            if (const auto* f = partial.findField("debugLog");
                                f != nullptr && std::holds_alternative<bool>(f->data)) {
                                const bool val = std::get<bool>(f->data);
                                if (val != mSettings.debugLog) {
                                    mSettings.debugLog = val;
                                    changed            = true;
                                }
                                patchObj.emplace_back("debugLog", BridgeValue{val});
                            }

                            if (!patchObj.empty() && mRawConfig) {
                                if (auto res = mRawConfig->patch(BridgeValue{std::move(patchObj)}); !res) {
                                    logger().warn("Failed to save plugin config: {}", res.error().message);
                                }
                            }
                            if (changed) {
                                applyRuntimeConfigLocked(/*waitForReady=*/true);
                            }
                        }
                        return buildStatusLocked();
                    },
                    opts)) {
            mUpdateConfigRpc = std::move(*h);
        } else {
            logger().warn("Failed to register Bridge RPC 'updateConfig': {}", h.error().message);
        }
    }

    [[nodiscard]] bool effectiveDebugLocked() const noexcept {
        return mSession.envDebugLog || mSettings.debugLog;
    }

    [[nodiscard]] bool effectiveForceOnKdeLocked() const noexcept {
        return mSession.envForceOnKde || mSettings.forceOnKde;
    }

    [[nodiscard]] bool shouldClipboardRunLocked() const noexcept {
        if (mSession.envDisabled || mSession.envClipboardDisabled || !mSession.isWaylandMain ||
            mSession.x11Display.empty()) {
            return false;
        }
        if (!mSettings.clipboardEnabled) {
            return false;
        }
        if (mSession.isKde && !effectiveForceOnKdeLocked()) {
            return false;
        }
        return true;
    }

    void applyRuntimeConfigLocked(const bool waitForReady) {
        const bool dbg = effectiveDebugLocked();
        logger().setMinLevel(dbg ? CloverNT::LogLevel::Debug : CloverNT::LogLevel::Info);
        mBridge.setDebug(dbg);
        mHooks.setDebug(dbg);

        if (shouldClipboardRunLocked()) {
            const bool started = mBridge.start();
            if (!started) {
                logger().error("Failed to start clipboard bridge worker");
                return;
            }
            if (waitForReady) {
                mBridge.waitUntilInitialized(300);
            }
            if (!mHooks.isInstalled() && !probeAndInstallExistingWrapperLocked()) {
                logger().info("wrapper.node not yet loaded; waiting for DllLoad/Ready event");
            }
        } else {
            if (mBridge.snapshot().running) {
                logger().info("Stopping Wayland clipboard bridge (disabled by config or session policy)");
                mBridge.stop();
            } else if (mSession.isKde && mSettings.clipboardEnabled && !effectiveForceOnKdeLocked()) {
                logger().info("Clipboard bridge skipped on KDE Plasma (KWin/Klipper syncs XWayland natively)");
            } else if (mSession.envDisabled || mSession.envClipboardDisabled) {
                logger().info("Clipboard bridge disabled by environment variable");
            } else if (!mSettings.clipboardEnabled) {
                logger().info("Clipboard bridge disabled in plugin settings");
            } else if (mSession.x11Display.empty()) {
                logger().info("Clipboard bridge unavailable: DISPLAY is unset");
            }
        }
    }

    [[nodiscard]] BridgeValue buildStatusLocked() const {
        const BridgeSnapshot snap        = mBridge.snapshot();
        const bool           shouldRun   = shouldClipboardRunLocked();
        const bool           forceKde    = effectiveForceOnKdeLocked();
        std::string          bridgeState = "disabled";

        if (mSession.envDisabled || mSession.envClipboardDisabled) {
            bridgeState = "disabled_env";
        } else if (!mSession.isWaylandMain || mSession.x11Display.empty()) {
            bridgeState = "unavailable";
        } else if (!mSettings.clipboardEnabled) {
            bridgeState = "disabled";
        } else if (mSession.isKde && !forceKde) {
            bridgeState = "skipped_kde";
        } else if (snap.nativeActive) {
            bridgeState = "active";
        } else if (snap.initFailed) {
            bridgeState = "error";
        } else if (shouldRun && snap.running) {
            bridgeState = "starting";
        }

        BridgeValue::Object obj;
        obj.emplace_back("clipboardEnabled", BridgeValue{mSettings.clipboardEnabled});
        obj.emplace_back("forceOnKde", BridgeValue{mSettings.forceOnKde});
        obj.emplace_back("debugLog", BridgeValue{mSettings.debugLog});

        obj.emplace_back("envDisabled", BridgeValue{mSession.envDisabled});
        obj.emplace_back("envClipboardDisabled", BridgeValue{mSession.envClipboardDisabled});
        obj.emplace_back("envForceOnKde", BridgeValue{mSession.envForceOnKde});
        obj.emplace_back("envDebugLog", BridgeValue{mSession.envDebugLog});

        obj.emplace_back("isWaylandMain", BridgeValue{mSession.isWaylandMain});
        obj.emplace_back("isKde", BridgeValue{mSession.isKde});
        obj.emplace_back("desktop", BridgeValue{mSession.desktop});
        obj.emplace_back("ozonePlatform", BridgeValue{mSession.ozonePlatform});
        obj.emplace_back("waylandDisplay", BridgeValue{mSession.waylandDisplay});
        obj.emplace_back("x11Display", BridgeValue{mSession.x11Display});
        obj.emplace_back("logFilePath", BridgeValue{mLogFilePath});
        obj.emplace_back("configFilePath", BridgeValue{mConfigFilePath});

        obj.emplace_back("bridgeState", BridgeValue{bridgeState});
        obj.emplace_back("waylandProtocol", BridgeValue{snap.protocol});
        obj.emplace_back("lastError", BridgeValue{snap.lastError});
        obj.emplace_back("hooksInstalled", BridgeValue{mHooks.isInstalled()});
        obj.emplace_back("copyCount", BridgeValue{snap.copyCount});
        obj.emplace_back("pasteCount", BridgeValue{snap.pasteCount});
        obj.emplace_back("lastCopyMimes", BridgeValue{snap.lastCopyMimes});
        return BridgeValue{std::move(obj)};
    }

    bool probeAndInstallExistingWrapperLocked() {
        auto mod = CloverNT::Memory::FindModule("wrapper.node");
        if (!mod) {
            return false;
        }
        return tryInstallWrapperHooksLocked("wrapper.node", mod->name(), mod->base(), mod->size());
    }

    bool tryInstallWrapperHooksLocked(const std::string_view baseName,
                                      const std::string_view fullPath,
                                      const std::uint64_t    baseAddress,
                                      const std::uint64_t    imageSize) {
        if (mHooks.isInstalled()) {
            return true;
        }
        return mHooks.installForWrapper(&mBridge, mOwnerPlugin, baseName, fullPath, baseAddress, imageSize);
    }

    mutable std::mutex                               mStateMutex;
    SessionEnvironment                               mSession;
    PluginSettings                                   mSettings;
    std::string                                      mLogFilePath;
    std::string                                      mConfigFilePath;
    std::shared_ptr<CloverNT::Storage::RawPluginConfig> mRawConfig;
    std::weak_ptr<CloverNT::Plugin::Plugin>          mOwnerPlugin;
    CloverNT::Bridge::ScopedHandle                   mGetStatusRpc;
    CloverNT::Bridge::ScopedHandle                   mUpdateConfigRpc;
    CloverNT::Event::ScopedSubscription              mDllLoadSub;
    CloverNT::Event::ScopedSubscription              mReadySub;
    ClipboardBridge                                  mBridge;
    X11SelectionHooks                                mHooks;
};

} // namespace

CloverNT_REGISTER_PLUGIN(CloverWaylandPlugin)
