#pragma once

#include "bridge_internal.hpp"
#include "formats.hpp"

#include <functional>
#include <string>
#include <unordered_set>

struct wl_display;
struct wl_registry;
struct wl_seat;
struct ext_data_control_manager_v1;
struct zwlr_data_control_manager_v1;
struct ext_data_control_device_v1;
struct ext_data_control_source_v1;
struct ext_data_control_offer_v1;

namespace clover_wayland {

struct WaylandOffer {
    ext_data_control_offer_v1* obj{nullptr};
    MimeList                   mimes;
};

struct WaylandCallbacks {
    std::function<void(WaylandOffer*)>            onSelection;
    std::function<void(std::string_view, int)>    onSend;
    std::function<void()>                         onCancelled;
    std::function<void()>                         onFinished;
};

class WaylandDataControl final {
public:
    WaylandDataControl() = default;
    ~WaylandDataControl();

    WaylandDataControl(const WaylandDataControl&)            = delete;
    WaylandDataControl& operator=(const WaylandDataControl&) = delete;

    void setLogger(LogCallback logger);
    void setCallbacks(WaylandCallbacks callbacks);

    [[nodiscard]] int         open();
    void                      close() noexcept;
    [[nodiscard]] wl_display* display() const noexcept { return mDisplay; }
    [[nodiscard]] int         fd() const noexcept;
    [[nodiscard]] const char* protocolName() const noexcept;
    [[nodiscard]] bool        hasDevice() const noexcept { return mDevice != nullptr; }

    [[nodiscard]] int  setSource(const MimeList& mimes);
    [[nodiscard]] int  receive(WaylandOffer* offer, std::string_view mime);
    void               destroyOffer(WaylandOffer* offer) noexcept;

    // Internal protocol callbacks (called by C listener trampolines)
    void handleRegistryGlobal(wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t version);
    void handleDataOffer(ext_data_control_offer_v1* obj);
    void handleSelection(ext_data_control_offer_v1* obj);
    void handlePrimarySelection(ext_data_control_offer_v1* obj);
    void handleFinished(ext_data_control_device_v1* dev);
    void handleSourceSend(const char* mime, std::int32_t fd);
    void handleSourceCancelled(ext_data_control_source_v1* src);

private:
    void log(LogSeverity sev, std::string_view msg) const;

    LogCallback                      mLogger;
    WaylandCallbacks                 mCallbacks;
    wl_display*                      mDisplay{nullptr};
    wl_registry*                     mRegistry{nullptr};
    wl_seat*                         mSeat{nullptr};
    ext_data_control_manager_v1*     mExtManager{nullptr};
    zwlr_data_control_manager_v1*    mWlrManager{nullptr};
    ext_data_control_device_v1*      mDevice{nullptr};
    ext_data_control_source_v1*      mSource{nullptr};
    std::unordered_set<WaylandOffer*> mPendingOffers;
};

} // namespace clover_wayland
