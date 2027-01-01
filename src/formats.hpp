#pragma once

#include "bridge_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace clover_wayland {

struct MimeList {
    std::vector<std::string> items;

    void               add(std::string_view mime);
    void               clear() noexcept;
    [[nodiscard]] bool has(std::string_view mime) const noexcept;
    [[nodiscard]] auto join() const -> std::string;
    [[nodiscard]] bool empty() const noexcept { return items.empty(); }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return items.size(); }
};

[[nodiscard]] bool isTextName(std::string_view name) noexcept;
[[nodiscard]] bool isContentName(std::string_view name) noexcept;

void offersFromQQ(const MimeList& targets, bool filesOk, MimeList& out);

using AtomInternFn = std::function<X11Atom(std::string_view)>;

[[nodiscard]] auto targetsForQQ(const MimeList& offer,
                                X11Atom         targetsAtom,
                                X11Atom         utf8Atom,
                                X11Atom         gnomeFilesAtom,
                                const AtomInternFn& internAtom,
                                std::size_t     maxAtoms) -> std::vector<X11Atom>;

[[nodiscard]] auto mimeForTarget(const MimeList& offer, std::string_view target, bool& toGnome) -> std::string;

[[nodiscard]] auto pathsToUris(const std::uint8_t* data, std::size_t len, std::string_view sep) -> std::string;
[[nodiscard]] auto urisToGnome(const std::uint8_t* data, std::size_t len) -> std::string;
[[nodiscard]] auto extractFilePaths(const std::uint8_t* data, std::size_t len) -> std::vector<std::string>;

} // namespace clover_wayland
