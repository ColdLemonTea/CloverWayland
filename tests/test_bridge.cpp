#include "clipboard_bridge.hpp"
#include "formats.hpp"
#include "wayland_data_control.hpp"
#include "x11_client.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <thread>
#include <unordered_map>

#include <X11/Xatom.h>
#include <X11/Xlib.h>

using namespace clover_wayland;

namespace {

void TestMimeNames() {
    assert(isTextName("UTF8_STRING"));
    assert(isTextName("STRING"));
    assert(isTextName("TEXT"));
    assert(isTextName("text/plain"));
    assert(isTextName("text/plain;charset=utf-8"));
    assert(!isTextName("image/png"));
    assert(!isTextName("QQ_Unicode_RichEdit_Format"));

    assert(!isContentName("TARGETS"));
    assert(!isContentName("TIMESTAMP"));
    assert(!isContentName("INCR"));
    assert(!isContentName("application/x-qq-clipbridge-marker"));
    assert(isContentName("image/png"));
    assert(isContentName("QQ_Unicode_RichEdit_Format"));
    assert(isContentName("QQ_MultiMsg_RichEdit_Format"));
}

void TestOffersFromQQ() {
    // 1. Plain text expansion.
    {
        MimeList in;
        in.add("TARGETS");
        in.add("UTF8_STRING");
        in.add("QQ_Unicode_RichEdit_Format");
        MimeList out;
        offersFromQQ(in, true, out);
        assert(out.has("text/plain;charset=utf-8"));
        assert(out.has("text/plain"));
        assert(out.has("UTF8_STRING"));
        assert(out.has("QQ_Unicode_RichEdit_Format"));
        assert(!out.has("TARGETS"));
    }

    // 2. Image with existing backing file: URI list first, HTML stripped, image/png & QQ private kept.
    {
        MimeList in;
        in.add("image/png");
        in.add("text/html");
        in.add("x-special/gnome-copied-files");
        in.add("QQ_Unicode_RichEdit_Format");
        MimeList out;
        offersFromQQ(in, true, out);
        assert(out.size() >= 4);
        assert(out.items[0] == "text/uri-list");
        assert(out.items[1] == "x-special/gnome-copied-files");
        assert(out.has("image/png"));
        assert(out.has("QQ_Unicode_RichEdit_Format"));
        assert(!out.has("text/html"));
    }

    // 3. Image with missing backing file: offer image/png and QQ_* only.
    {
        MimeList in;
        in.add("image/png");
        in.add("text/html");
        in.add("x-special/gnome-copied-files");
        in.add("QQ_Unicode_RichEdit_Format");
        MimeList out;
        offersFromQQ(in, false, out);
        assert(!out.has("text/uri-list"));
        assert(!out.has("x-special/gnome-copied-files"));
        assert(!out.has("text/html"));
        assert(out.has("image/png"));
        assert(out.has("QQ_Unicode_RichEdit_Format"));
    }
}

void TestTargetsAndMimeSelection() {
    MimeList offer;
    offer.add("text/plain;charset=utf-8");
    offer.add("text/uri-list");
    offer.add("image/png");
    offer.add("QQ_Unicode_RichEdit_Format");
    offer.add("TARGETS");

    std::unordered_map<std::string, X11Atom> table;
    X11Atom                                  nextAtom = 100;
    auto intern = [&](std::string_view name) -> X11Atom {
        std::string key(name);
        auto        it = table.find(key);
        if (it != table.end()) {
            return it->second;
        }
        return table[key] = nextAtom++;
    };

    const X11Atom aTargets = 1;
    const X11Atom aUtf8    = 2;
    const X11Atom aGnome   = 3;

    const auto atoms = targetsForQQ(offer, aTargets, aUtf8, aGnome, intern, 64);
    assert(!atoms.empty());
    assert(atoms[0] == aTargets);
    bool sawUtf8  = false;
    bool sawGnome = false;
    bool sawPng   = false;
    bool sawQq    = false;
    for (X11Atom a: atoms) {
        if (a == aUtf8) sawUtf8 = true;
        if (a == aGnome) sawGnome = true;
        if (a == table["image/png"]) sawPng = true;
        if (a == table["QQ_Unicode_RichEdit_Format"]) sawQq = true;
    }
    assert(sawUtf8 && sawGnome && sawPng && sawQq);

    bool toGnome = false;
    assert(mimeForTarget(offer, "UTF8_STRING", toGnome) == "text/plain;charset=utf-8");
    assert(!toGnome);
    assert(mimeForTarget(offer, "x-special/gnome-copied-files", toGnome) == "text/uri-list");
    assert(toGnome);
    assert(mimeForTarget(offer, "QQ_Unicode_RichEdit_Format", toGnome) == "QQ_Unicode_RichEdit_Format");
    assert(!toGnome);
}

void TestFileUriConversions() {
    const std::string rawGnome = "copy\n/tmp/a b/测试.png\nfile:///tmp/already.jpg\n";
    const std::string uris =
            pathsToUris(reinterpret_cast<const std::uint8_t*>(rawGnome.data()), rawGnome.size(), "\r\n");
    assert(uris == "file:///tmp/a%20b/%E6%B5%8B%E8%AF%95.png\r\nfile:///tmp/already.jpg\r\n");

    const std::string uriList = "# comment\r\nfile:///tmp/one.png\r\nfile:///tmp/two%20pic.png\r\n";
    const std::string gnome =
            urisToGnome(reinterpret_cast<const std::uint8_t*>(uriList.data()), uriList.size());
    assert(gnome == "copy\nfile:///tmp/one.png\nfile:///tmp/two%20pic.png");

    const auto paths = extractFilePaths(reinterpret_cast<const std::uint8_t*>(gnome.data()), gnome.size());
    assert(paths.size() == 2);
    assert(paths[0] == "/tmp/one.png");
    assert(paths[1] == "/tmp/two pic.png");
}

void TestLiveWaylandAndBridgeLifecycle() {
    if (std::getenv("WAYLAND_DISPLAY") == nullptr || std::getenv("DISPLAY") == nullptr) {
        std::printf("[SKIP] live Wayland/X11 lifecycle test (missing WAYLAND_DISPLAY or DISPLAY)\n");
        return;
    }

    assert(X11BridgeClient::initThreads());

    // Read-only Wayland data-control bind check (never modifies system clipboard).
    {
        WaylandDataControl wl;
        const int          wfd = wl.open();
        assert(wfd >= 0);
        const std::string proto = wl.protocolName();
        std::printf("[PASS] Wayland data-control connected: %s\n", proto.c_str());
        assert(proto == "ext-data-control-v1" || proto == "wlr-data-control-unstable-v1");
        wl.close();
    }

    // Full ClipboardBridge start -> ready -> clean stop check (never modifies system clipboard).
    {
        ClipboardBridge bridge;
        bridge.setLogger([](LogSeverity, std::string_view msg) {
            std::printf("  [bridge] %.*s\n", static_cast<int>(msg.size()), msg.data());
        });
        assert(bridge.start());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!bridge.isNativeActive() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(bridge.isNativeActive());
        const auto t0 = std::chrono::steady_clock::now();
        bridge.stop();
        const auto stopMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("[PASS] ClipboardBridge start/stop lifecycle completed cleanly in %lld ms\n",
                    static_cast<long long>(stopMs));
        assert(!bridge.isNativeActive());
        assert(stopMs < 1000);
    }

    // Point-to-point X11 fetch & reply test against a synthetic QQ owner/requestor window
    // on the real XWayland server without touching the X11 CLIPBOARD selection.
    {
        Display* fakeQq = XOpenDisplay(nullptr);
        assert(fakeQq != nullptr);
        Window fakeOwner = XCreateSimpleWindow(fakeQq, DefaultRootWindow(fakeQq), 0, 0, 1, 1, 0, 0, 0);
        Window fakeReq   = XCreateSimpleWindow(fakeQq, DefaultRootWindow(fakeQq), 0, 0, 1, 1, 0, 0, 0);
        Atom   aTargets  = XInternAtom(fakeQq, "TARGETS", False);
        Atom   aPng      = XInternAtom(fakeQq, "image/png", False);
        Atom   aQqRich   = XInternAtom(fakeQq, "QQ_Unicode_RichEdit_Format", False);
        Atom   aOutProp  = XInternAtom(fakeQq, "TEST_PASTE_PROP", False);
        XFlush(fakeQq);

        const std::string pngPayload = "\x89PNG\r\n\x1a\nFAKE_PNG_DATA";
        const std::string qqPayload  = "<QQRichEditFormat><Info version=\"1001\"/></QQRichEditFormat>";

        std::atomic<bool> stopResponder{false};
        std::thread       responder([&]() {
            while (!stopResponder.load(std::memory_order_acquire)) {
                while (XPending(fakeQq) > 0) {
                    XEvent ev{};
                    XNextEvent(fakeQq, &ev);
                    if (ev.type == SelectionRequest && ev.xselectionrequest.owner == fakeOwner) {
                        const auto& rq   = ev.xselectionrequest;
                        Atom        prop = rq.property != None ? rq.property : rq.target;
                        if (rq.target == aTargets) {
                            Atom list[3] = {aTargets, aPng, aQqRich};
                            XChangeProperty(fakeQq,
                                            rq.requestor,
                                            prop,
                                            XA_ATOM,
                                            32,
                                            PropModeReplace,
                                            reinterpret_cast<const unsigned char*>(list),
                                            3);
                        } else if (rq.target == aPng) {
                            XChangeProperty(fakeQq,
                                            rq.requestor,
                                            prop,
                                            aPng,
                                            8,
                                            PropModeReplace,
                                            reinterpret_cast<const unsigned char*>(pngPayload.data()),
                                            static_cast<int>(pngPayload.size()));
                        } else if (rq.target == aQqRich) {
                            XChangeProperty(fakeQq,
                                            rq.requestor,
                                            prop,
                                            aQqRich,
                                            8,
                                            PropModeReplace,
                                            reinterpret_cast<const unsigned char*>(qqPayload.data()),
                                            static_cast<int>(qqPayload.size()));
                        } else {
                            prop = None;
                        }
                        XSelectionEvent reply{};
                        reply.type       = SelectionNotify;
                        reply.send_event = True;
                        reply.display    = fakeQq;
                        reply.requestor  = rq.requestor;
                        reply.selection  = rq.selection;
                        reply.target     = rq.target;
                        reply.property   = prop;
                        reply.time       = rq.time;
                        XSendEvent(fakeQq, rq.requestor, False, NoEventMask, reinterpret_cast<XEvent*>(&reply));
                        XFlush(fakeQq);
                    }
                }
                pollfd p = {.fd = ConnectionNumber(fakeQq), .events = POLLIN, .revents = 0};
                (void) ::poll(&p, 1, 10);
            }
        });

        X11BridgeClient x11;
        assert(x11.open() >= 0);

        auto tRes = x11.fetch(fakeOwner, x11.targetsAtom());
        assert(tRes.status == X11FetchStatus::Ok);
        assert(tRes.data.size() == 3 * sizeof(Atom));

        auto pRes = x11.fetch(fakeOwner, x11.internAtom("image/png"));
        assert(pRes.status == X11FetchStatus::Ok);
        assert(std::string(pRes.data.begin(), pRes.data.end()) == pngPayload);

        auto qRes = x11.fetch(fakeOwner, x11.internAtom("QQ_Unicode_RichEdit_Format"));
        assert(qRes.status == X11FetchStatus::Ok);
        assert(std::string(qRes.data.begin(), qRes.data.end()) == qqPayload);

        stopResponder.store(true, std::memory_order_release);
        responder.join();

        // Test bridge reply -> fakeReq window SelectionNotify delivery.
        const std::string replyData = "hello-from-wayland";
        const PasteRequest pasteReq{
                .requestor = fakeReq,
                .target    = x11.utf8Atom(),
                .property  = aOutProp,
                .time      = CurrentTime,
        };
        x11.reply(pasteReq, x11.utf8Atom(), 8, replyData.data(), static_cast<long>(replyData.size()));

        XEvent notifyEv{};
        bool   gotNotify = false;
        const auto waitEnd = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!gotNotify && std::chrono::steady_clock::now() < waitEnd) {
            if (XCheckTypedWindowEvent(fakeQq, fakeReq, SelectionNotify, &notifyEv)) {
                gotNotify = true;
                break;
            }
            pollfd p = {.fd = ConnectionNumber(fakeQq), .events = POLLIN, .revents = 0};
            (void) ::poll(&p, 1, 20);
        }
        assert(gotNotify);
        assert(notifyEv.xselection.property == aOutProp);

        Atom           actualType   = None;
        int            actualFormat = 0;
        unsigned long  nitems       = 0;
        unsigned long  after        = 0;
        unsigned char* propData     = nullptr;
        assert(XGetWindowProperty(fakeQq,
                                  fakeReq,
                                  aOutProp,
                                  0,
                                  0x7fffffffL,
                                  True,
                                  AnyPropertyType,
                                  &actualType,
                                  &actualFormat,
                                  &nitems,
                                  &after,
                                  &propData) == Success);
        assert(propData != nullptr);
        assert(actualFormat == 8);
        assert(std::string(reinterpret_cast<const char*>(propData), nitems) == replyData);
        XFree(propData);

        x11.close();
        XDestroyWindow(fakeQq, fakeOwner);
        XDestroyWindow(fakeQq, fakeReq);
        XCloseDisplay(fakeQq);
        std::printf("[PASS] X11 point-to-point fetch & reply roundtrip verified on live XWayland\n");
    }
}

} // namespace

int main() {
    TestMimeNames();
    TestOffersFromQQ();
    TestTargetsAndMimeSelection();
    TestFileUriConversions();
    TestLiveWaylandAndBridgeLifecycle();
    std::printf("All tests PASSED\n");
    return 0;
}
