
#include "internal.hpp"
#include <algorithm>

namespace arkocr {
namespace {
using namespace std::chrono_literals;
constexpr std::uint64_t minimum_free_bytes = 1ull << 30;

bool same_window(const GameWindow& a, const GameWindow& b) {
    return a.hwnd == b.hwnd && a.pid == b.pid && a.title == b.title && a.class_name == b.class_name &&
           a.client_width == b.client_width && a.client_height == b.client_height &&
           a.window_width == b.window_width && a.window_height == b.window_height && a.dpi == b.dpi;
}

bool low_space(const fs::path& folder) {
    return fs::space(folder).available < minimum_free_bytes;
}

constexpr auto low_space_message = "磁盘剩余空间低于 1 GiB，已停止录制。 / Recording stopped. Less than 1 GiB free.";
}

Recorder::~Recorder() {
    request_stop();
    if (worker_.joinable()) worker_.join();
}

void Recorder::request_stop() {
    {
        std::lock_guard lock(mutex_);
        stop_requested_ = true;
        if (status_.state == RecorderState::WaitingForGame || status_.state == RecorderState::Recording) {
            status_.state = RecorderState::Packaging;
            status_.message.clear();
        }
    }
    wake_.notify_one();
}

RecorderStatus Recorder::snapshot() const {
    std::lock_guard lock(mutex_);
    return status_;
}

void Recorder::publish(const RecorderStatus& status) {
    std::lock_guard lock(mutex_);
    if (stop_requested_ &&
        (status.state == RecorderState::WaitingForGame || status.state == RecorderState::Recording)) return;
    status_ = status;
}

void Recorder::recover(const fs::path& output_dir) { launch(output_dir, std::nullopt); }
void Recorder::start(const fs::path& output_dir, std::chrono::seconds interval, PlayerSettings player_settings) {
    launch(output_dir, Session{interval, std::move(player_settings)});
}

void Recorder::launch(const fs::path& output_dir, std::optional<Session> session) {
    const auto state = snapshot().state;
    if (state == RecorderState::WaitingForGame || state == RecorderState::Recording ||
        state == RecorderState::Packaging) return;
    if (worker_.joinable()) worker_.join();

    {
        std::lock_guard lock(mutex_);
        stop_requested_ = false;
        status_ = {};
        status_.state = session ? RecorderState::WaitingForGame : RecorderState::Packaging;
        if (!session) status_.message = "正在检查未完成的数据包… / Checking for unfinished packages…";
    }
    try {
        worker_ = std::thread(&Recorder::run, this, output_dir, std::move(session));
    } catch (const std::exception& error) {
        RecorderStatus failed;
        failed.state = RecorderState::Failed;
        failed.message = std::string("无法启动后台任务。 / Cannot start background work. ") + error.what();
        publish(failed);
    }
}

void Recorder::run(const fs::path& output_dir, std::optional<Session> session) {
    RecorderStatus status;
    try {
        std::exception_ptr recovery_error;
        if (fs::exists(output_dir)) {
            status.state = RecorderState::Packaging;
            status.message = "正在恢复未完成的数据包… / Recovering unfinished packages…";
            for (const auto& entry : fs::directory_iterator(output_dir)) {
                if (!entry.is_regular_file() || !entry.path().filename().wstring().ends_with(L".zip.partial"))
                    continue;
                publish(status);
                try {
                    const auto recovered = recover_partial(entry.path());
                    if (!recovered.empty()) status.last_package = recovered;
                } catch (...) {
                    if (!recovery_error) recovery_error = std::current_exception();
                }
            }
        }
        if (recovery_error) std::rethrow_exception(recovery_error);
        status.message.clear();
        if (!session) {
            status.state = status.last_package.empty() ? RecorderState::Idle : RecorderState::Done;
            publish(status);
            return;
        }
        fs::create_directories(output_dir);
        if (low_space(output_dir)) {
            status.state = RecorderState::Failed;
            status.message = low_space_message;
            publish(status);
            return;
        }
        const auto interval = session->interval;
        auto package = PackageWriter::create(output_dir, interval, session->player_settings);
        std::unique_ptr<WgcStream> stream;
        std::optional<GameWindow> target;
        std::string stop_reason;
        const auto stopping = [this] {
            std::lock_guard lock(mutex_);
            return stop_requested_;
        };
        using Clock = std::chrono::steady_clock;
        auto next_capture = Clock::now();
        while (!stopping()) {
            const auto next_window_check = Clock::now() + 1s;
            if (low_space(output_dir)) {
                stop_reason = low_space_message;
                break;
            }

            auto found = find_game_window();
            const auto capture_time = Clock::now();
            const bool capture_due = capture_time >= next_capture && !stopping();
            if (found.kind != WindowSearch::One) {
                if (capture_due) {
                    package.note_gap(GapCause::WindowUnavailable);
                    next_capture = capture_time + interval;
                }
                stream.reset();
                target.reset();
                status.state = RecorderState::WaitingForGame;
                status.client_size.reset();
                status.message = found.kind == WindowSearch::Many
                    ? "检测到多个游戏窗口 / Multiple game windows detected"
                    : "等待游戏窗口 / Waiting for the game window";
            } else {
                const auto& game = *found.window;
                status.state = RecorderState::Recording;
                status.client_size = std::pair{game.client_width, game.client_height};
                status.message.clear();
                if (stream && (!same_window(*target, game) || stream->size_changed())) stream.reset();
                if (!stream) {
                    try {
                        stream = std::make_unique<WgcStream>(game);
                        package.note_stream_created();
                        target = game;
                        next_capture = std::max(next_capture, next_window_check);
                    } catch (const Error&) {
                        // A window can close or resize between enumeration and WGC setup.
                        const auto after = find_game_window();
                        if (after.window && same_window(game, *after.window)) throw;
                    }
                } else if (capture_due) {
                    next_capture = capture_time + interval;
                    auto read = stream->latest();
                    if (read.window_changed) {
                        package.note_gap(GapCause::WindowChanged);
                    } else if (!read.frame) {
                        package.note_gap(GapCause::NoNewFrame);
                    } else {
                        const auto after = find_game_window();
                        if (after.window && same_window(game, *after.window) && !stream->size_changed()) {
                            if (stopping()) break;
                            package.add_frame(*read.frame, *after.window);
                            status.duplicates = package.duplicates();
                            status.frames = package.frame_count();
                            status.bytes = package.bytes();
                        } else {
                            package.note_gap(GapCause::WindowChanged);
                            stream.reset();
                            status.state = RecorderState::WaitingForGame;
                            status.client_size.reset();
                            status.message = after.kind == WindowSearch::Many
                                ? "检测到多个游戏窗口 / Multiple game windows detected"
                                : "等待游戏窗口 / Waiting for the game window";
                        }
                    }
                }
            }
            publish(status);
            if (status.frames == 999999) {
                stop_reason = "已达到单包帧数上限。 / Package frame limit reached.";
                break;
            }
            const auto next_check = stream || found.kind != WindowSearch::One
                ? std::min(next_window_check, next_capture) : next_window_check;
            std::unique_lock lock(mutex_);
            if (wake_.wait_until(lock, next_check, [this] { return stop_requested_; })) break;
        }
        status.state = RecorderState::Packaging;
        status.message.clear();
        publish(status);
        stream.reset();
        status.last_package = package.finish();
        status.bytes = fs::file_size(status.last_package);
        status.state = RecorderState::Done;
        status.message = std::move(stop_reason);
    } catch (const Error& error) {
        status.state = RecorderState::Failed;
        status.message = error.what();
    } catch (const std::system_error& error) {
        // Filesystem exception text may contain a localized path in a non-UTF-8 code page.
        status.state = RecorderState::Failed;
        status.message = "系统错误 / System error " + std::to_string(error.code().value());
    } catch (const std::exception& error) {
        status.state = RecorderState::Failed;
        status.message = error.what();
    }
    publish(status);
}
}
