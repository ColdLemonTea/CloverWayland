#include "wayland_data_control.hpp"

#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <wayland-client.h>

extern "C" {
#include "ext-data-control-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
}

namespace clover_wayland {
namespace {

    void OnOfferMime(void* data, ext_data_control_offer_v1*, const char* mime) {
        if (data != nullptr && mime != nullptr) {
            static_cast<WaylandOffer*>(data)->mimes.add(mime);
        }
    }

    constexpr ext_data_control_offer_v1_listener kOfferListener = {
            .offer = OnOfferMime,
    };

    void OnDeviceDataOffer(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* obj) {
        static_cast<WaylandDataControl*>(data)->handleDataOffer(obj);
    }

    void OnDeviceSelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* obj) {
        static_cast<WaylandDataControl*>(data)->handleSelection(obj);
    }

    void OnDeviceFinished(void* data, ext_data_control_device_v1* dev) {
        static_cast<WaylandDataControl*>(data)->handleFinished(dev);
    }

    void OnDevicePrimarySelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* obj) {
        static_cast<WaylandDataControl*>(data)->handlePrimarySelection(obj);
    }

    constexpr ext_data_control_device_v1_listener kDeviceListener = {
            .data_offer        = OnDeviceDataOffer,
            .selection         = OnDeviceSelection,
            .finished          = OnDeviceFinished,
            .primary_selection = OnDevicePrimarySelection,
    };

    void OnSourceSend(void* data, ext_data_control_source_v1*, const char* mime, const std::int32_t fd) {
        static_cast<WaylandDataControl*>(data)->handleSourceSend(mime, fd);
    }

    void OnSourceCancelled(void* data, ext_data_control_source_v1* src) {
        static_cast<WaylandDataControl*>(data)->handleSourceCancelled(src);
    }

    constexpr ext_data_control_source_v1_listener kSourceListener = {
            .send      = OnSourceSend,
            .cancelled = OnSourceCancelled,
    };

    void OnRegistryGlobal(
            void* data, wl_registry* reg, const std::uint32_t name, const char* iface, const std::uint32_t version) {
        static_cast<WaylandDataControl*>(data)->handleRegistryGlobal(reg, name, iface, version);
    }

    void OnRegistryRemove(void*, wl_registry*, std::uint32_t) {}

    constexpr wl_registry_listener kRegistryListener = {
            .global        = OnRegistryGlobal,
            .global_remove = OnRegistryRemove,
    };

} // namespace

WaylandDataControl::~WaylandDataControl() {
    close();
}

void WaylandDataControl::setLogger(LogCallback logger) {
    mLogger = std::move(logger);
}

void WaylandDataControl::setCallbacks(WaylandCallbacks callbacks) {
    mCallbacks = std::move(callbacks);
}

void WaylandDataControl::log(const LogSeverity sev, const std::string_view msg) const {
    if (mLogger) {
        mLogger(sev, msg);
    }
}

int WaylandDataControl::fd() const noexcept {
    return mDisplay != nullptr ? wl_display_get_fd(mDisplay) : -1;
}

const char* WaylandDataControl::protocolName() const noexcept {
    if (mExtManager != nullptr) {
        return "ext-data-control-v1";
    }
    if (mWlrManager != nullptr) {
        return "wlr-data-control-unstable-v1";
    }
    return "none";
}

void WaylandDataControl::handleRegistryGlobal(
        wl_registry* reg, const std::uint32_t name, const char* iface, const std::uint32_t version) {
    if (iface == nullptr) {
        return;
    }
    if (std::strcmp(iface, wl_seat_interface.name) == 0 && mSeat == nullptr) {
        mSeat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, 1));
    } else if (std::strcmp(iface, ext_data_control_manager_v1_interface.name) == 0 && mExtManager == nullptr) {
        mExtManager = static_cast<ext_data_control_manager_v1*>(
                wl_registry_bind(reg, name, &ext_data_control_manager_v1_interface, 1));
    } else if (std::strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0 && mWlrManager == nullptr) {
        const std::uint32_t bindVer = version >= 2 ? 2 : 1;
        mWlrManager                 = static_cast<zwlr_data_control_manager_v1*>(
                wl_registry_bind(reg, name, &zwlr_data_control_manager_v1_interface, bindVer));
    }
}

void WaylandDataControl::handleDataOffer(ext_data_control_offer_v1* obj) {
    if (obj == nullptr) {
        return;
    }
    auto* offer = new WaylandOffer{.obj = obj, .mimes = {}};
    mPendingOffers.insert(offer);
    ext_data_control_offer_v1_add_listener(obj, &kOfferListener, offer);
}

void WaylandDataControl::handleSelection(ext_data_control_offer_v1* obj) {
    WaylandOffer* offer = nullptr;
    if (obj != nullptr) {
        offer = static_cast<WaylandOffer*>(ext_data_control_offer_v1_get_user_data(obj));
        mPendingOffers.erase(offer);
    }
    if (mCallbacks.onSelection) {
        mCallbacks.onSelection(offer);
    } else {
        destroyOffer(offer);
    }
}

void WaylandDataControl::handlePrimarySelection(ext_data_control_offer_v1* obj) {
    if (obj == nullptr) {
        return;
    }
    auto* offer = static_cast<WaylandOffer*>(ext_data_control_offer_v1_get_user_data(obj));
    mPendingOffers.erase(offer);
    destroyOffer(offer);
}

void WaylandDataControl::handleFinished(ext_data_control_device_v1* dev) {
    if (dev != nullptr) {
        ext_data_control_device_v1_destroy(dev);
    }
    if (dev == mDevice) {
        mDevice = nullptr;
    }
    log(LogSeverity::Warn, "Wayland data-control device finished by compositor");
    if (mCallbacks.onFinished) {
        mCallbacks.onFinished();
    }
}

void WaylandDataControl::handleSourceSend(const char* mime, const std::int32_t fd) {
    if (mCallbacks.onSend && mime != nullptr) {
        mCallbacks.onSend(mime, fd);
    } else if (fd >= 0) {
        ::close(fd);
    }
}

void WaylandDataControl::handleSourceCancelled(ext_data_control_source_v1* src) {
    if (src != nullptr) {
        ext_data_control_source_v1_destroy(src);
    }
    if (src == mSource) {
        mSource = nullptr;
        if (mCallbacks.onCancelled) {
            mCallbacks.onCancelled();
        }
    }
}

int WaylandDataControl::open() {
    close();
    mDisplay = wl_display_connect(nullptr);
    if (mDisplay == nullptr) {
        log(LogSeverity::Warn, "Failed to connect to Wayland display");
        return -1;
    }

    mRegistry = wl_display_get_registry(mDisplay);
    if (mRegistry == nullptr) {
        close();
        return -1;
    }
    wl_registry_add_listener(mRegistry, &kRegistryListener, this);
    if (wl_display_roundtrip(mDisplay) < 0) {
        log(LogSeverity::Warn, "Wayland initial roundtrip failed");
        close();
        return -1;
    }

    if (mSeat == nullptr || (mExtManager == nullptr && mWlrManager == nullptr)) {
        log(LogSeverity::Warn,
            "Compositor exposes neither ext-data-control-v1 nor wlr-data-control-unstable-v1; keeping X11 fallback");
        close();
        return -1;
    }

    if (mExtManager != nullptr) {
        mDevice = ext_data_control_manager_v1_get_data_device(mExtManager, mSeat);
    } else {
        mDevice = reinterpret_cast<ext_data_control_device_v1*>(
                zwlr_data_control_manager_v1_get_data_device(mWlrManager, mSeat));
    }

    if (mDevice == nullptr) {
        log(LogSeverity::Warn, "Failed to acquire Wayland data-control device");
        close();
        return -1;
    }

    ext_data_control_device_v1_add_listener(mDevice, &kDeviceListener, this);
    if (wl_display_roundtrip(mDisplay) < 0) {
        log(LogSeverity::Warn, "Wayland device roundtrip failed");
        close();
        return -1;
    }

    return wl_display_get_fd(mDisplay);
}

void WaylandDataControl::close() noexcept {
    for (WaylandOffer* offer: mPendingOffers) {
        if (offer != nullptr) {
            if (offer->obj != nullptr) {
                ext_data_control_offer_v1_destroy(offer->obj);
            }
            delete offer;
        }
    }
    mPendingOffers.clear();

    if (mSource != nullptr) {
        ext_data_control_source_v1_destroy(mSource);
        mSource = nullptr;
    }
    if (mDevice != nullptr) {
        ext_data_control_device_v1_destroy(mDevice);
        mDevice = nullptr;
    }
    if (mExtManager != nullptr) {
        ext_data_control_manager_v1_destroy(mExtManager);
        mExtManager = nullptr;
    }
    if (mWlrManager != nullptr) {
        zwlr_data_control_manager_v1_destroy(mWlrManager);
        mWlrManager = nullptr;
    }
    if (mSeat != nullptr) {
        wl_seat_destroy(mSeat);
        mSeat = nullptr;
    }
    if (mRegistry != nullptr) {
        wl_registry_destroy(mRegistry);
        mRegistry = nullptr;
    }
    if (mDisplay != nullptr) {
        wl_display_disconnect(mDisplay);
        mDisplay = nullptr;
    }
}

int WaylandDataControl::setSource(const MimeList& mimes) {
    if (mDevice == nullptr || mDisplay == nullptr) {
        return -1;
    }
    if (mSource != nullptr) {
        ext_data_control_source_v1_destroy(mSource);
        mSource = nullptr;
    }

    if (mExtManager != nullptr) {
        mSource = ext_data_control_manager_v1_create_data_source(mExtManager);
    } else if (mWlrManager != nullptr) {
        mSource = reinterpret_cast<ext_data_control_source_v1*>(
                zwlr_data_control_manager_v1_create_data_source(mWlrManager));
    }
    if (mSource == nullptr) {
        return -1;
    }

    ext_data_control_source_v1_add_listener(mSource, &kSourceListener, this);
    for (const auto& mime: mimes.items) {
        ext_data_control_source_v1_offer(mSource, mime.c_str());
    }
    ext_data_control_device_v1_set_selection(mDevice, mSource);
    wl_display_flush(mDisplay);
    return 0;
}

int WaylandDataControl::receive(WaylandOffer* offer, const std::string_view mime) {
    if (offer == nullptr || offer->obj == nullptr || mDisplay == nullptr) {
        return -1;
    }
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC) < 0) {
        return -1;
    }
    std::string mimeStr(mime);
    ext_data_control_offer_v1_receive(offer->obj, mimeStr.c_str(), fds[1]);
    ::close(fds[1]);
    wl_display_flush(mDisplay);
    return fds[0];
}

void WaylandDataControl::destroyOffer(WaylandOffer* offer) noexcept {
    if (offer == nullptr) {
        return;
    }
    mPendingOffers.erase(offer);
    if (offer->obj != nullptr) {
        ext_data_control_offer_v1_destroy(offer->obj);
        offer->obj = nullptr;
    }
    delete offer;
}

} // namespace clover_wayland
