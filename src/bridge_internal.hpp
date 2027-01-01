#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

struct _XDisplay;

namespace clover_wayland {

using X11Display = _XDisplay;
using X11Window  = unsigned long;
using X11Atom    = unsigned long;
using X11Time    = unsigned long;

inline constexpr X11Window kX11None       = 0UL;
inline constexpr X11Atom   kX11AtomNone   = 0UL;
inline constexpr std::size_t kMaxMimes    = 64;
inline constexpr std::size_t kCacheLimit  = 64ULL << 20; // 64 MiB

enum class LogSeverity : std::uint8_t {
    Debug = 0,
    Info,
    Warn,
    Error,
};

using LogCallback = std::function<void(LogSeverity, std::string_view)>;

struct PasteRequest {
    X11Window requestor{kX11None};
    X11Atom   target{kX11AtomNone};
    X11Atom   property{kX11AtomNone};
    X11Time   time{0};
};

} // namespace clover_wayland
