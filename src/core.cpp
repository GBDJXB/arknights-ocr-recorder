#include "internal.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <limits>

namespace arkocr {
std::uint64_t estimate_bytes_per_minute(std::int32_t width, std::int32_t height,
                                      std::chrono::seconds interval, double bytes_per_pixel) {
    if (width <= 0 || height <= 0 || interval.count() <= 0 || !(bytes_per_pixel > 0.0)) return 0;
    const auto bytes = std::round(static_cast<double>(width) * height * bytes_per_pixel * 60.0 /
                                  static_cast<double>(interval.count()));
    constexpr auto max_bytes = std::numeric_limits<std::uint64_t>::max();
    if (bytes >= static_cast<double>(max_bytes)) return max_bytes;
    return static_cast<std::uint64_t>(bytes);
}

std::string format_bytes(std::uint64_t bytes) {
    if (bytes == 0) return "0 B";
    constexpr std::array units{"B", "KB", "MB", "GB"};
    auto value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < units.size()) {
        value /= 1024.0;
        ++unit;
    }
    return std::format("{:.1f} {}", value, units[unit]);
}

bool is_onedrive_path(const fs::path& folder, std::span<const fs::path> onedrive_roots) {
    if (!folder.is_absolute()) return false;
    const auto normalized = folder.lexically_normal();
    return std::any_of(onedrive_roots.begin(), onedrive_roots.end(), [&](const fs::path& root) {
        if (!root.is_absolute()) return false;
        auto prefix = root.lexically_normal();
        if (!prefix.has_filename() && prefix != prefix.root_path()) prefix = prefix.parent_path();
        return std::mismatch(prefix.begin(), prefix.end(), normalized.begin(), normalized.end(),
            [](const fs::path& a, const fs::path& b) {
                return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
            }).first == prefix.end();
    });
}

std::size_t pixel_bytes(std::int32_t width, std::int32_t height) {
    // Bound allocations before multiplication or conversion to Windows UINT.
    constexpr std::size_t max_bytes = std::numeric_limits<UINT>::max();
    if (width <= 0 || height <= 0 || static_cast<std::uint64_t>(width) *
            static_cast<std::uint64_t>(height) > max_bytes / 3) {
        throw Error("capture_invalid", "Invalid image dimensions for an RGB8 frame.");
    }
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3;
}

Frame frame_from_bgra_rows(std::int32_t width, std::int32_t height, std::span<const std::uint8_t> pixels,
                          std::uint32_t row_pitch, std::int32_t crop_x, std::int32_t crop_y) {
    const auto bytes = pixel_bytes(width, height);
    if (crop_x < 0 || crop_y < 0 ||
        (static_cast<std::uint64_t>(crop_x) + width) * 4 > row_pitch ||
        (static_cast<std::uint64_t>(crop_y) + height - 1) * row_pitch +
            (static_cast<std::uint64_t>(crop_x) + width) * 4 > pixels.size())
        throw Error("capture_invalid", "BGRA row pitch or crop exceeds the mapped pixel data.");
    Frame frame{width, height, std::vector<std::uint8_t>(bytes), 0, {}};
    for (std::int32_t y = 0; y < height; ++y) {
        const auto* source = pixels.data() + (static_cast<std::size_t>(crop_y) + y) * row_pitch + static_cast<std::size_t>(crop_x) * 4;
        auto* dest = frame.rgb.data() + static_cast<std::size_t>(y) * width * 3;
        for (std::int32_t x = 0; x < width; ++x) {
            dest[x * 3] = source[x * 4 + 2]; dest[x * 3 + 1] = source[x * 4 + 1]; dest[x * 3 + 2] = source[x * 4];
        }
    }
    return frame;
}

std::string utf8(const std::wstring& text) {
    if(text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if(n <= 0) throw Error("utf8", "Invalid UTF-16 text");
    std::string out(static_cast<std::size_t>(n), '\0');
    if(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr) != n)
        throw Error("utf8", "UTF-16 to UTF-8 conversion failed");
    return out;
}
std::wstring wide(const std::string& text) {
    if(text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if(n <= 0) throw Error("utf8", "Invalid UTF-8 text");
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    if(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(), n) != n)
        throw Error("utf8", "UTF-8 to UTF-16 conversion failed");
    return out;
}
std::string quote_json(const std::string& text) {
    // Validate UTF-8 while preserving its original byte encoding.
    (void)wide(text);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out; out.reserve(text.size()+2); out.push_back('"');
    for(unsigned char c : text) {
        switch(c) {
        case '"': out += "\\\""; break; case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break; case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break; case '\r': out += "\\r"; break; case '\t': out += "\\t"; break;
        default: if(c < 0x20) { out += "\\u00"; out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); } else out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"'); return out;
}
std::string utc_now() {
    SYSTEMTIME t{}; GetSystemTime(&t);
    char buf[32]{};
    const int n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds);
    if(n <= 0 || static_cast<std::size_t>(n) >= sizeof(buf)) throw Error("clock", "Cannot format UTC timestamp");
    return buf;
}

std::string os_version() {
    // RtlGetVersion reports the OS build independently of compatibility-manifest settings.
    using GetVersion = LONG (WINAPI*)(OSVERSIONINFOW*);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto get_version = reinterpret_cast<GetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (!get_version || get_version(&version) != 0) return "unknown";
    return std::to_string(version.dwMajorVersion) + "." + std::to_string(version.dwMinorVersion)
        + "." + std::to_string(version.dwBuildNumber);
}
}
