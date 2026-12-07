
#pragma once
#include "recorder.hpp"

#include <windows.h>
#include <stdexcept>

namespace arkocr {
struct Error : std::runtime_error {
    std::string code;
    Error(std::string code, std::string message)
        : std::runtime_error(std::move(message)), code(std::move(code)) {}
};

struct Handle {
    explicit Handle(HANDLE value = nullptr) : value(value) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE value;
};

std::string utf8(const std::wstring&);
std::wstring wide(const std::string&);
std::string quote_json(const std::string&);
std::string utc_now();
std::string os_version();
std::size_t pixel_bytes(std::int32_t width, std::int32_t height);
Frame frame_from_bgra_rows(std::int32_t width, std::int32_t height, std::span<const std::uint8_t> pixels,
                           std::uint32_t row_pitch, std::int32_t crop_x, std::int32_t crop_y);
std::vector<std::uint8_t> encode_jpeg(const Frame&);

struct ClientCrop {
    LONG left, top, width, height, frame_width, frame_height;
    bool operator==(const ClientCrop&) const = default;
};

std::optional<ClientCrop> client_crop(HWND hwnd);

struct GapCounters {
    std::uint64_t duplicate{}, no_new_frame{}, window_unavailable{}, window_changed{}, stream_restarts{};
    bool operator==(const GapCounters&) const = default;
};

class GapTracker {
public:
    void note(GapCause);
    void note_duplicate() { ++since_previous_.duplicate; }
    void note_stream_created();
    void kept_frame();
    const GapCounters& since_previous() const { return since_previous_; }
    GapCounters totals() const;

private:
    GapCounters saved_, since_previous_;
    bool stream_created_ = false;
};
}
