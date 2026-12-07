
#include "stored_zip.hpp"
#include "version.h"
#include <bcrypt.h>
#include <array>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <map>
#include <regex>

namespace arkocr {
namespace {
using Size = std::pair<int, int>;
constexpr std::uint32_t max_frames = 999999;

enum class Schema { V1 = 1, V2, V3 };

constexpr std::pair<std::string_view, std::uint64_t GapCounters::*> gap_fields[] = {
    {"duplicate", &GapCounters::duplicate},
    {"no_new_frame", &GapCounters::no_new_frame},
    {"window_unavailable", &GapCounters::window_unavailable},
    {"window_changed", &GapCounters::window_changed},
    {"stream_restarts", &GapCounters::stream_restarts},
};

GapCounters operator+(GapCounters left, const GapCounters& right) {
    for (const auto& [name, counter] : gap_fields) left.*counter += right.*counter;
    return left;
}

std::string gaps_json(const GapCounters& gaps) {
    std::string result = "{";
    for (const auto& [name, counter] : gap_fields) {
        if (result.size() > 1) result += ',';
        result += quote_json(std::string(name)) + ':' + std::to_string(gaps.*counter);
    }
    return result + '}';
}

std::string_view hud_skin_name(HudSkin skin) {
    switch (skin) {
    case HudSkin::Default: return "default";
    case HudSkin::Other: return "other";
    }
    return {};
}

bool valid_player_settings(const PlayerSettings& settings) {
    static const std::regex timestamp(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?Z)");
    return settings.ui_scale >= min_ui_scale && settings.ui_scale <= max_ui_scale &&
           !hud_skin_name(settings.hud_skin).empty() && std::regex_match(settings.confirmed_at_utc, timestamp);
}

std::string player_settings_json(const std::optional<PlayerSettings>& settings) {
    if (!settings) return "null";
    return "{\"ui_scale\":" + std::to_string(settings->ui_scale) +
           ",\"hud_skin\":" + quote_json(std::string(hud_skin_name(settings->hud_skin))) +
           ",\"confirmed_at_utc\":" + quote_json(settings->confirmed_at_utc) + '}';
}

std::string_view take_field(std::string_view& fields) {
    const auto end = fields.find('\0');
    const auto field = fields.substr(0, end);
    fields.remove_prefix(end == std::string_view::npos ? fields.size() : end + 1);
    return field;
}

int parse_int(std::string_view field) {
    if (field.empty()) return 0;
    int value{};
    const auto end = field.data() + field.size();
    const auto result = std::from_chars(field.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? value : 0;
}

std::string date_string(std::chrono::system_clock::time_point time, const char* format) {
    const auto seconds = std::chrono::system_clock::to_time_t(std::chrono::floor<std::chrono::seconds>(time));
    std::tm utc{};
    char text[32]{};
    if (gmtime_s(&utc, &seconds) || !std::strftime(text, sizeof(text), format, &utc))
        throw Error("clock", "Cannot format package timestamp.");
    return text;
}

std::string frame_name(std::string_view id, std::uint32_t index) {
    char number[7]{};
    std::snprintf(number, sizeof(number), "%06u", index);
    return std::string(id) + "/frames/" + number;
}

std::string size_json(int width, int height) {
    return "{\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) + "}";
}

std::string frame_json(std::uint32_t index, const Frame& frame, const GameWindow& game, const GapCounters& gaps) {
    return "{\"index\":" + std::to_string(index) +
        ",\"captured_at_utc\":" + quote_json(frame.captured_at_utc.empty() ? utc_now() : frame.captured_at_utc) +
        ",\"source_time_100ns\":" + quote_json(std::to_string(frame.source_time_100ns)) +
        ",\"client\":" + size_json(game.client_width, game.client_height) +
        ",\"window\":" + size_json(game.window_width, game.window_height) +
        ",\"dpi\":" + std::to_string(game.dpi) + ",\"since_previous\":" + gaps_json(gaps) + "}";
}

struct Manifest {
    std::string id, started, version = ARKOCR_VERSION, os = os_version(), exe, title, window_class;
    std::chrono::seconds interval = default_capture_interval;
    Schema schema = Schema::V2;
    std::optional<PlayerSettings> player_settings;
    GapCounters gap_totals;
    std::optional<GapCounters> after_last_frame;
    std::uint32_t count{};
    std::map<Size, std::uint32_t> sizes;

    void count_frame(Size size) {
        ++sizes[size];
        ++count;
    }

    std::string json(bool recovered) const {
        const auto schema_name = "arkocr-package/" + std::to_string(static_cast<int>(schema));
        const auto format = schema == Schema::V1 ? "PNG RGB8" : "jpeg_q95_444";
        const auto interval_ms = std::chrono::duration_cast<std::chrono::milliseconds>(interval);
        std::string result = "{\"schema\":" + quote_json(schema_name) + ",\"package_id\":" + quote_json(id) +
            ",\"recorder_version\":" + quote_json(version) + ",\"started_at_utc\":" + quote_json(started) +
            ",\"finished_at_utc\":" + quote_json(utc_now()) + ",\"recovered\":" + (recovered ? "true" : "false") +
            ",\"frame_count\":" + std::to_string(count) +
            ",\"capture\":{\"interval_ms\":" + std::to_string(interval_ms.count()) +
            ",\"dedupe\":\"exact\",\"format\":" + quote_json(format) + ",\"region\":\"client\",\"cursor\":false}" +
            ",\"player_settings\":" + player_settings_json(player_settings) +
            ",\"gap_totals\":" + gaps_json(gap_totals) +
            ",\"after_last_frame\":" + (after_last_frame ? gaps_json(*after_last_frame) : "null") +
            ",\"os_version\":" + quote_json(os) +
            ",\"game\":{\"exe_name\":" + quote_json(exe) + ",\"title\":" + quote_json(title) +
            ",\"class_name\":" + quote_json(window_class) + "},\"client_sizes\":[";
        bool first = true;
        for (const auto& [size, frames] : sizes) {
            if (!std::exchange(first, false)) result += ',';
            result += "{\"width\":" + std::to_string(size.first) + ",\"height\":" + std::to_string(size.second) +
                      ",\"frames\":" + std::to_string(frames) + "}";
        }
        return result + "]}";
    }

    // V3 appends a record version and settings to the NUL-separated local ZIP extra field.
    std::string recovery_fields() const {
        std::string fields;
        for (const auto* field : {&started, &version, &os, &exe, &title, &window_class}) {
            fields += *field;
            fields.push_back('\0');
        }
        fields += std::to_string(interval.count());
        fields.append("\0" "3" "\0", 3);
        fields += std::to_string(player_settings->ui_scale);
        fields.push_back('\0');
        fields += hud_skin_name(player_settings->hud_skin);
        fields.push_back('\0');
        return fields + player_settings->confirmed_at_utc;
    }

    void restore(std::string_view fields) {
        std::array<std::string, 6> values;
        for (auto& value : values) {
            const auto end = fields.find('\0');
            if (end == std::string_view::npos) return;
            value = fields.substr(0, end);
            fields.remove_prefix(end + 1);
            try { (void)wide(value); } catch (const Error&) { return; }
        }
        if (!is_arknights_window(values[4], values[5]) ||
            values[3].find_first_of("/\\:") != std::string::npos) return;
        if (schema != Schema::V1) {
            const auto recovered_interval = std::chrono::seconds{parse_int(take_field(fields))};
            if (recovered_interval >= min_capture_interval && recovered_interval <= max_capture_interval)
                interval = recovered_interval;
            if (take_field(fields) == "3") {
                schema = Schema::V3;
                const auto scale = parse_int(take_field(fields));
                const auto skin = take_field(fields);
                if (skin == hud_skin_name(HudSkin::Default) || skin == hud_skin_name(HudSkin::Other)) {
                    PlayerSettings settings{scale, skin == hud_skin_name(HudSkin::Default) ? HudSkin::Default :
                        HudSkin::Other, std::string(fields)};
                    if (valid_player_settings(settings)) player_settings = std::move(settings);
                }
            }
        }
        started = std::move(values[0]);
        version = std::move(values[1]);
        os = std::move(values[2]);
        exe = std::move(values[3]);
        title = std::move(values[4]);
        window_class = std::move(values[5]);
    }
};

bool read_number(std::string_view& text, std::string_view prefix, int& value) {
    if (!text.starts_with(prefix)) return false;
    text.remove_prefix(prefix.size());
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || value <= 0) return false;
    text.remove_prefix(result.ptr - text.data());
    return true;
}

// Reads the fields needed from frame JSON emitted by frame_json.
std::optional<Size> read_frame_size(std::string_view text, std::uint32_t expected) {
    int index{}, width{}, height{};
    if (!read_number(text, "{\"index\":", index) || static_cast<std::uint32_t>(index) != expected)
        return std::nullopt;
    const auto client = text.find(",\"client\":");
    if (client == std::string_view::npos) return std::nullopt;
    text.remove_prefix(client);
    if (!read_number(text, ",\"client\":{\"width\":", width) ||
        !read_number(text, ",\"height\":", height) || !text.starts_with("},\"window\":"))
        return std::nullopt;
    return Size{width, height};
}

std::optional<GapCounters> read_frame_gaps(std::string_view text) {
    constexpr std::string_view start = ",\"since_previous\":{";
    const auto offset = text.rfind(start);
    if (offset == std::string_view::npos) return std::nullopt;
    text.remove_prefix(offset + start.size());
    GapCounters gaps;
    for (const auto& [name, counter] : gap_fields) {
        const auto field = quote_json(std::string(name)) + ':';
        if (!text.starts_with(field)) return std::nullopt;
        text.remove_prefix(field.size());
        const auto result = std::from_chars(text.data(), text.data() + text.size(), gaps.*counter);
        if (result.ec != std::errc{}) return std::nullopt;
        text.remove_prefix(result.ptr - text.data());
        if (counter != &GapCounters::stream_restarts) {
            if (!text.starts_with(',')) return std::nullopt;
            text.remove_prefix(1);
        }
    }
    if (text != "}}") return std::nullopt;
    return gaps;
}

fs::path final_path(fs::path partial) {
    return partial.replace_extension();
}

fs::path publish_zip(const fs::path& partial) {
    const auto final = final_path(partial);
    if (!MoveFileExW(partial.c_str(), final.c_str(), MOVEFILE_WRITE_THROUGH))
        throw Error("zip_publish", "Cannot rename partial ZIP (Win32 " + std::to_string(GetLastError()) + ").");
    return final;
}

void finish_zip(StoredZipWriter& zip, const Manifest& manifest, bool recovered) {
    zip.add(manifest.id + "/manifest.json", manifest.json(recovered));
    zip.finish();
}

std::string time_in_id(std::string_view id) {
    const auto t = id.substr(7, 16);
    return std::string(t.substr(0, 4)) + "-" + std::string(t.substr(4, 2)) + "-" + std::string(t.substr(6, 5)) +
           ":" + std::string(t.substr(11, 2)) + ":" + std::string(t.substr(13));
}
}

void GapTracker::note(GapCause cause) {
    switch (cause) {
    case GapCause::NoNewFrame: ++since_previous_.no_new_frame; break;
    case GapCause::WindowUnavailable: ++since_previous_.window_unavailable; break;
    case GapCause::WindowChanged: ++since_previous_.window_changed; break;
    }
}

void GapTracker::note_stream_created() {
    if (std::exchange(stream_created_, true)) ++since_previous_.stream_restarts;
}

void GapTracker::kept_frame() {
    saved_ = saved_ + std::exchange(since_previous_, {});
}

GapCounters GapTracker::totals() const { return saved_ + since_previous_; }

std::string new_package_id(std::chrono::system_clock::time_point time, std::span<const std::uint8_t, 6> random) {
    auto id = "arkocr-" + date_string(time, "%Y%m%dT%H%M%SZ") + "-";
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : random) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    return id;
}

std::string new_package_id() {
    std::array<std::uint8_t, 6> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw Error("random", "BCryptGenRandom failed.");
    return new_package_id(std::chrono::system_clock::now(), random);
}

struct PackageWriter::Impl {
    Impl(fs::path path, std::string id, std::chrono::seconds interval, const PlayerSettings& settings)
        : partial(std::move(path)), zip(std::make_unique<StoredZipWriter>(partial)) {
        manifest.id = std::move(id);
        manifest.started = utc_now();
        manifest.interval = interval;
        manifest.schema = Schema::V3;
        manifest.player_settings = settings;
    }

    fs::path partial;
    std::unique_ptr<StoredZipWriter> zip;
    Manifest manifest;
    Frame previous;
    GapTracker gaps;
};

PackageWriter::PackageWriter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PackageWriter::~PackageWriter() = default;
PackageWriter::PackageWriter(PackageWriter&&) noexcept = default;

PackageWriter PackageWriter::create(const fs::path& output_dir, std::chrono::seconds interval,
                                    const PlayerSettings& settings) {
    if (interval < min_capture_interval || interval > max_capture_interval)
        throw Error("capture_interval", "Capture interval must be between 1 and 10 seconds.");
    if (!valid_player_settings(settings))
        throw Error("player_settings", "Invalid player-confirmed game settings.");
    fs::create_directories(output_dir);
    for (int attempt = 0; attempt < 10; ++attempt) {
        auto id = new_package_id();
        auto partial = output_dir / wide(id + ".zip.partial");
        if (fs::exists(final_path(partial))) continue;
        try {
            return PackageWriter(std::make_unique<Impl>(std::move(partial), std::move(id), interval, settings));
        } catch (const Error& error) {
            if (error.code != "zip_exists") throw;
        }
    }
    throw Error("zip_exists", "Cannot allocate a unique package name.");
}

void PackageWriter::add_frame(const Frame& frame, const GameWindow& game) {
    auto& package = *impl_;
    auto& manifest = package.manifest;
    if (frame.width != game.client_width || frame.height != game.client_height ||
        frame.rgb.size() != pixel_bytes(frame.width, frame.height)) {
        throw Error("frame_size", "Frame does not match the game client size.");
    }
    if (frame.width == package.previous.width && frame.height == package.previous.height &&
        frame.rgb == package.previous.rgb) {
        package.gaps.note_duplicate();
        return;
    }
    if (manifest.count >= max_frames) throw Error("frame_limit", "The package reached its frame limit.");

    const auto jpeg = encode_jpeg(frame);
    const auto index = manifest.count + 1;
    const auto base = frame_name(manifest.id, index);
    std::string recovery;
    if (index == 1) {
        manifest.exe = game.exe_name;
        manifest.title = game.title;
        manifest.window_class = game.class_name;
        recovery = manifest.recovery_fields();
    }
    const auto metadata = frame_json(index, frame, game, package.gaps.since_previous());
    package.zip->add(base + ".jpg", jpeg, recovery);
    package.zip->add(base + ".json", metadata);
    package.zip->flush();
    manifest.count_frame({frame.width, frame.height});
    package.gaps.kept_frame();
    package.previous = frame;
}

void PackageWriter::note_gap(GapCause cause) { impl_->gaps.note(cause); }

void PackageWriter::note_stream_created() { impl_->gaps.note_stream_created(); }

std::uint64_t PackageWriter::duplicates() const { return impl_->gaps.totals().duplicate; }

std::uint32_t PackageWriter::frame_count() const { return impl_->manifest.count; }

std::uint64_t PackageWriter::bytes() const { return impl_->zip->bytes(); }

fs::path PackageWriter::finish() {
    impl_->manifest.gap_totals = impl_->gaps.totals();
    impl_->manifest.after_last_frame = impl_->gaps.since_previous();
    finish_zip(*impl_->zip, impl_->manifest, false);
    impl_->zip.reset();
    return publish_zip(impl_->partial);
}

fs::path recover_partial(const fs::path& partial) {
    const auto name = utf8(partial.filename().wstring());
    static const std::regex valid_name(R"(arkocr-[0-9]{8}T[0-9]{6}Z-[a-f0-9]{12}\.zip\.partial)");
    if (!std::regex_match(name, valid_name)) return {};
    const auto final = final_path(partial);
    if (!fs::exists(partial)) return fs::exists(final) ? final : fs::path{};
    if (fs::exists(final)) throw Error("zip_exists", "The final ZIP already exists.");

    {
        StoredZipWriter zip(partial, OPEN_EXISTING);
        const auto file_size = zip.file_size();
        Manifest manifest;
        manifest.id = name.substr(0, name.size() - std::string_view(".zip.partial").size());
        manifest.started = time_in_id(manifest.id);
        std::uint64_t end{};
        std::vector<StoredEntry> entries;
        while (manifest.count < max_frames) {
            const auto index = manifest.count + 1;
            const auto base = frame_name(manifest.id, index);
            auto image = zip.read_local(end, file_size);
            if (!image) break;
            const bool png = image->entry.name == base + ".png";
            if (!png && image->entry.name != base + ".jpg") break;
            // The first image header records the session even if the frame JSON was interrupted.
            if (index == 1) {
                if (png) {
                    manifest.schema = Schema::V1;
                    manifest.interval = std::chrono::seconds{1};
                }
                manifest.restore(image->recovery);
            } else if (png != (manifest.schema == Schema::V1)) {
                break;
            }
            auto json = zip.read_local(image->end, file_size);
            if (!json || json->entry.name != base + ".json" ||
                !zip.valid_crc(*json) || !zip.valid_crc(*image)) break;
            const auto metadata = zip.read_text(*json);
            const auto size = read_frame_size(metadata, index);
            if (!size) break;
            if (!png) {
                const auto gaps = read_frame_gaps(metadata);
                if (!gaps && manifest.schema == Schema::V3) break;
                if (gaps) {
                    manifest.schema = Schema::V3;
                    manifest.gap_totals = manifest.gap_totals + *gaps;
                }
            }
            end = json->end;
            manifest.count_frame(*size);
            entries.push_back(std::move(image->entry));
            entries.push_back(std::move(json->entry));
        }
        zip.resume(std::move(entries), end);
        finish_zip(zip, manifest, true);
    }
    return publish_zip(partial);
}
}
