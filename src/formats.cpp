#include "formats.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace clover_wayland {
namespace {

    constexpr std::string_view kMarkerPrefix = "application/x-qq-clipbridge";

    [[nodiscard]] bool isUnreservedUriPathChar(const unsigned char ch) noexcept {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            return true;
        }
        return std::strchr("/-_.~!$&'()*+,;=:@", static_cast<int>(ch)) != nullptr;
    }

    [[nodiscard]] int hexValue(const char c) noexcept {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return 10 + (c - 'a');
        }
        if (c >= 'A' && c <= 'F') {
            return 10 + (c - 'A');
        }
        return -1;
    }

} // namespace

void MimeList::add(const std::string_view mime) {
    if (mime.empty() || items.size() >= kMaxMimes || has(mime)) {
        return;
    }
    items.emplace_back(mime);
}

void MimeList::clear() noexcept {
    items.clear();
}

bool MimeList::has(const std::string_view mime) const noexcept {
    return std::ranges::any_of(items, [mime](const std::string& s) { return s == mime; });
}

auto MimeList::join() const -> std::string {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            out.push_back(' ');
        }
        out += items[i];
    }
    return out;
}

bool isTextName(const std::string_view name) noexcept {
    return name == "UTF8_STRING" || name == "STRING" || name == "TEXT" || name.starts_with("text/plain");
}

bool isContentName(const std::string_view name) noexcept {
    static constexpr std::array<std::string_view, 8> kProtocolAtoms = {
            "TARGETS",
            "MULTIPLE",
            "TIMESTAMP",
            "SAVE_TARGETS",
            "DELETE",
            "INCR",
            "INSERT_SELECTION",
            "INSERT_PROPERTY",
    };
    if (name.empty() || name.starts_with(kMarkerPrefix)) {
        return false;
    }
    return std::ranges::none_of(kProtocolAtoms, [name](const std::string_view p) { return p == name; });
}

void offersFromQQ(const MimeList& targets, const bool filesOk, MimeList& out) {
    out.clear();
    const bool hasFiles = targets.has("x-special/gnome-copied-files") || targets.has("text/uri-list");
    const bool imageOnly = hasFiles && !filesOk && targets.has("image/png");

    if (hasFiles && !imageOnly) {
        out.add("text/uri-list");
        out.add("x-special/gnome-copied-files");
    }

    for (const auto& t: targets.items) {
        if (!isContentName(t) || t == "text/uri-list" || t == "x-special/gnome-copied-files") {
            continue;
        }
        if (imageOnly && t != "image/png" && !std::string_view(t).starts_with("QQ_")) {
            continue;
        }
        if (isTextName(t)) {
            out.add("text/plain;charset=utf-8");
            out.add("text/plain");
            out.add("UTF8_STRING");
            out.add("STRING");
            out.add("TEXT");
        } else if (!(hasFiles && t == "text/html")) {
            out.add(t);
        }
    }
}

auto targetsForQQ(const MimeList&     offer,
                  const X11Atom       targetsAtom,
                  const X11Atom       utf8Atom,
                  const X11Atom       gnomeFilesAtom,
                  const AtomInternFn& internAtom,
                  const std::size_t   maxAtoms) -> std::vector<X11Atom> {
    std::vector<X11Atom> out;
    if (maxAtoms == 0) {
        return out;
    }
    out.reserve(std::min(maxAtoms, offer.size() + 8));
    out.push_back(targetsAtom);

    bool hasText = false;
    for (const auto& m: offer.items) {
        if (out.size() + 6 >= maxAtoms) {
            break;
        }
        if (isTextName(m)) {
            hasText = true;
        } else if (isContentName(m)) {
            const X11Atom a = internAtom(m);
            if (a != kX11AtomNone) {
                out.push_back(a);
            }
        }
    }

    if (hasText && out.size() + 5 <= maxAtoms) {
        out.push_back(utf8Atom);
        out.push_back(internAtom("STRING"));
        out.push_back(internAtom("TEXT"));
        out.push_back(internAtom("text/plain;charset=utf-8"));
        out.push_back(internAtom("text/plain"));
    }

    if (offer.has("text/uri-list") && !offer.has("x-special/gnome-copied-files") && out.size() < maxAtoms) {
        out.push_back(gnomeFilesAtom);
    }

    return out;
}

auto mimeForTarget(const MimeList& offer, const std::string_view target, bool& toGnome) -> std::string {
    toGnome = false;
    if (isTextName(target)) {
        static constexpr std::array<std::string_view, 5> kPreferredText = {
                "text/plain;charset=utf-8",
                "UTF8_STRING",
                "text/plain",
                "STRING",
                "TEXT",
        };
        for (const auto pref: kPreferredText) {
            if (offer.has(pref)) {
                return std::string(pref);
            }
        }
        return {};
    }

    if (target == "x-special/gnome-copied-files" && !offer.has(target) && offer.has("text/uri-list")) {
        toGnome = true;
        return "text/uri-list";
    }

    for (const auto& m: offer.items) {
        if (m == target) {
            return m;
        }
    }
    return {};
}

auto pathsToUris(const std::uint8_t* const data, const std::size_t len, const std::string_view sep) -> std::string {
    std::string out;
    if (data == nullptr || len == 0) {
        return out;
    }

    const auto* p   = reinterpret_cast<const char*>(data);
    const auto* end = p + len;
    while (p < end) {
        const auto* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<std::size_t>(end - p)));
        if (nl == nullptr) {
            nl = end;
        }
        const auto* q = nl;
        while (q > p && (q[-1] == '\r' || q[-1] == ' ')) {
            --q;
        }
        const std::string_view line(p, static_cast<std::size_t>(q - p));
        if (!line.empty() && line != "copy" && line != "cut") {
            if (line.front() == '/') {
                out += "file://";
                for (const char c: line) {
                    const auto ch = static_cast<unsigned char>(c);
                    if (isUnreservedUriPathChar(ch)) {
                        out.push_back(c);
                    } else {
                        char hex[4];
                        std::snprintf(hex, sizeof(hex), "%%%02X", static_cast<unsigned>(ch));
                        out += hex;
                    }
                }
            } else {
                out.append(line.data(), line.size());
            }
            out.append(sep.data(), sep.size());
        }
        p = nl < end ? nl + 1 : end;
    }
    return out;
}

auto urisToGnome(const std::uint8_t* const data, const std::size_t len) -> std::string {
    std::string out = "copy";
    if (data == nullptr || len == 0) {
        return out;
    }

    const auto* p   = reinterpret_cast<const char*>(data);
    const auto* end = p + len;
    while (p < end) {
        const auto* e = p;
        while (e < end && *e != '\r' && *e != '\n') {
            ++e;
        }
        if (e > p && *p != '#') {
            out.push_back('\n');
            out.append(p, static_cast<std::size_t>(e - p));
        }
        p = e < end ? e + 1 : end;
    }
    return out;
}

auto extractFilePaths(const std::uint8_t* const data, const std::size_t len) -> std::vector<std::string> {
    std::vector<std::string> paths;
    if (data == nullptr || len == 0) {
        return paths;
    }

    const auto* p   = reinterpret_cast<const char*>(data);
    const auto* end = p + len;
    while (p < end) {
        const auto* e = p;
        while (e < end && *e != '\r' && *e != '\n') {
            ++e;
        }
        const std::string_view line(p, static_cast<std::size_t>(e - p));
        if (!line.empty() && line != "copy" && line != "cut" && line.front() != '#') {
            std::string_view body = line.starts_with("file://") ? line.substr(7) : line;
            std::string      decoded;
            decoded.reserve(body.size());
            for (std::size_t i = 0; i < body.size(); ++i) {
                if (body[i] == '%' && i + 2 < body.size()) {
                    const int hi = hexValue(body[i + 1]);
                    const int lo = hexValue(body[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                decoded.push_back(body[i]);
            }
            if (!decoded.empty()) {
                paths.push_back(std::move(decoded));
            }
        }
        p = e < end ? e + 1 : end;
    }
    return paths;
}

} // namespace clover_wayland
