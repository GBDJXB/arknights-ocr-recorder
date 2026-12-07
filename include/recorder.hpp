
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace arkocr {
namespace fs = std::filesystem;

struct GameWindow {
    std::uint64_t hwnd{};
    std::uint32_t pid{};
    std::string exe_name, title, class_name;
    std::int32_t client_width{}, client_height{}, window_width{}, window_height{};
    std::uint32_t dpi{};
};

bool is_arknights_window(std::string_view title, std::string_view class_name);
enum class WindowSearch { None, One, Many };
struct FindResult { WindowSearch kind; std::optional<GameWindow> window; };
FindResult find_game_window();

inline constexpr auto min_capture_interval = std::chrono::seconds{1};
inline constexpr auto max_capture_interval = std::chrono::seconds{10};
inline constexpr auto default_capture_interval = std::chrono::seconds{3};

std::uint64_t estimate_bytes_per_minute(std::int32_t width, std::int32_t height,
                                      std::chrono::seconds interval, double bytes_per_pixel);
std::string format_bytes(std::uint64_t bytes);
bool is_onedrive_path(const fs::path& folder, std::span<const fs::path> onedrive_roots);

struct Frame {
    std::int32_t width{}, height{};
    std::vector<std::uint8_t> rgb;
    std::int64_t source_time_100ns{};
    std::string captured_at_utc;
};

enum class GapCause { NoNewFrame, WindowUnavailable, WindowChanged };

// Without a frame, miss says why; with a frame it is unused.
struct CaptureRead {
    std::optional<Frame> frame;
    GapCause miss = GapCause::NoNewFrame;
};

class WgcStream {
public:
    explicit WgcStream(const GameWindow&);
    ~WgcStream();
    CaptureRead latest();
    bool size_changed() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

std::string new_package_id(std::chrono::system_clock::time_point, std::span<const std::uint8_t, 6> random);
std::string new_package_id();

enum class HudSkin { Default, Other };
inline constexpr int min_ui_scale = 1;
inline constexpr int max_ui_scale = 200;
inline constexpr int default_ui_scale = 100;

struct PlayerSettings {
    int ui_scale = default_ui_scale;
    HudSkin hud_skin = HudSkin::Default;
    std::string confirmed_at_utc;
};

class PackageWriter {
public:
    static PackageWriter create(const fs::path& output_dir, std::chrono::seconds interval, const PlayerSettings&);
    ~PackageWriter();
    PackageWriter(PackageWriter&&) noexcept;
    void add_frame(const Frame&, const GameWindow&);
    void note_gap(GapCause);
    void note_stream_created();
    std::uint32_t frame_count() const;
    std::uint64_t duplicates() const;
    std::uint64_t bytes() const;
    fs::path finish();

private:
    struct Impl;
    explicit PackageWriter(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

fs::path recover_partial(const fs::path& partial);

enum class RecorderState { Idle, WaitingForGame, Recording, Packaging, Done, Failed };
struct RecorderStatus {
    RecorderState state = RecorderState::Idle;
    std::uint32_t frames{};
    std::uint64_t duplicates{}, bytes{};
    std::optional<std::pair<int, int>> client_size;
    std::string message;
    fs::path last_package;
};

class Recorder {
public:
    ~Recorder();
    void recover(const fs::path& output_dir);
    void start(const fs::path& output_dir, std::chrono::seconds interval, PlayerSettings);
    void request_stop();
    RecorderStatus snapshot() const;

private:
    struct Session {
        std::chrono::seconds interval;
        PlayerSettings player_settings;
    };

    void run(const fs::path& output_dir, std::optional<Session> session);
    void publish(const RecorderStatus&);
    void launch(const fs::path&, std::optional<Session> session);

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    RecorderStatus status_;
    bool stop_requested_ = false;
    std::thread worker_;
};
}
