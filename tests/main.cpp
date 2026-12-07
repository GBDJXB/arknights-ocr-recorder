
#include "../src/stored_zip.hpp"
#include <wincodec.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <unordered_set>

using namespace arkocr;

namespace {
using namespace std::chrono_literals;
using Microsoft::WRL::ComPtr;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void test_window_filter() {
    require(is_arknights_window("明日方舟", "UnityWndClass"), "Chinese title should match");
    require(is_arknights_window("Arknights", "UnityWndClass"), "English title should match");
    require(!is_arknights_window("明日方舟：终末地", "UnityWndClass"), "Endfield title should fail");
    require(!is_arknights_window("Arknights - Google Chrome", "UnityWndClass"), "Browser title should fail");
    require(!is_arknights_window("Arknights", "Chrome_WidgetWin_1"), "Wrong window class should fail");
    require(!is_arknights_window("", "UnityWndClass"), "Empty title should fail");
    require(!is_arknights_window("arknights", "UnityWndClass"), "Case changes should fail");
    require(!is_arknights_window("Arknights ", "UnityWndClass"), "Trailing spaces should fail");
    std::cout << "PASS window filter\n";
}

void test_package_ids() {
    using namespace std::chrono;
    const auto instant = sys_days{year{2026}/12/4} + hours(10) + minutes(15);
    const std::array<std::uint8_t, 6> reference{0x3f, 0x9a, 0x1c, 0x2e, 0x7b, 0x04};
    require(new_package_id(instant, reference) == "arkocr-20261204T101500Z-3f9a1c2e7b04",
            "Fixed package ID differs from design");
    std::unordered_set<std::string> ids;
    const std::regex format("arkocr-[0-9]{8}T[0-9]{6}Z-[0-9a-f]{12}");
    for (int n = 0; n < 10000; ++n) {
        auto random_id = new_package_id();
        require(std::regex_match(random_id, format), "Random package ID was malformed");
        // Keep the time prefix constant to test randomness even across a wall-clock tick.
        require(ids.insert(random_id.substr(random_id.size() - 12)).second, "Random package ID collision");
    }
    std::cout << "PASS package ID format and 10,000 BCrypt random IDs\n";
}

void test_estimate_and_paths() {
    require(estimate_bytes_per_minute(2560, 1440, 3s, 0.38) == 28016640, "Wrong estimate at 3 s");
    require(estimate_bytes_per_minute(2560, 1440, 10s, 0.38) == 8404992, "Wrong estimate at 10 s");
    require(estimate_bytes_per_minute(1, 1, 7s, 1.0) == 9, "Estimate should round fractional bytes");
    require(estimate_bytes_per_minute(0, 1440, 3s, 0.38) == 0 &&
            estimate_bytes_per_minute(2560, 1440, 0s, 0.38) == 0 &&
            estimate_bytes_per_minute(2560, 1440, 3s, -1.0) == 0, "Invalid estimate inputs");
    require(format_bytes(0) == "0 B" && format_bytes(1023) == "1023.0 B" &&
            format_bytes(1024) == "1.0 KB" && format_bytes(1536) == "1.5 KB" &&
            format_bytes(1ull << 20) == "1.0 MB" && format_bytes(1ull << 30) == "1.0 GB",
            "Byte formatting boundaries differ");

    const fs::path roots[] = {LR"(C:\Users\Player\OneDrive\)", LR"(D:\OneDrive - Work)", {}};
    require(is_onedrive_path(LR"(C:\Users\Player\OneDrive\Captures)", roots), "OneDrive descendant should match");
    require(is_onedrive_path(LR"(c:/users/PLAYER/onedrive)", roots), "OneDrive root should match case-insensitively");
    require(is_onedrive_path(LR"(d:\onedrive - work\Captures)", roots), "Commercial OneDrive should match");
    require(!is_onedrive_path(LR"(C:\Users\Player\Captures)", roots), "Outside folder should fail");
    require(!is_onedrive_path(LR"(C:\Users\Player\OneDrive2\Captures)", roots), "Sibling prefix should fail");
    require(!is_onedrive_path(LR"(C:\Users\Player\OneDrive\..\Captures)", roots), "Parent traversal should fail");
    std::cout << "PASS size estimate, byte formatting and OneDrive path detection\n";
}

class Imaging {
public:
    Imaging() {
        require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)), "Cannot initialize test COM");
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            CoUninitialize();
            throw std::runtime_error("Cannot create test WIC factory");
        }
    }
    ~Imaging() {
        factory.Reset();
        CoUninitialize();
    }

    Frame decode(IWICBitmapDecoder* decoder) const {
        ComPtr<IWICBitmapFrameDecode> image;
        require(SUCCEEDED(decoder->GetFrame(0, &image)), "Cannot load image frame");
        UINT width{}, height{};
        require(SUCCEEDED(image->GetSize(&width, &height)) && width <= INT32_MAX && height <= INT32_MAX,
                "Cannot get image dimensions");
        Frame result{};
        result.width = static_cast<int>(width);
        result.height = static_cast<int>(height);
        result.rgb.resize(pixel_bytes(result.width, result.height));
        ComPtr<IWICFormatConverter> converter;
        require(SUCCEEDED(factory->CreateFormatConverter(&converter)), "Cannot create pixel format converter");
        require(SUCCEEDED(converter->Initialize(image.Get(), GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone,
                                               nullptr, 0.0, WICBitmapPaletteTypeCustom)), "Cannot convert image to RGB8");
        require(SUCCEEDED(converter->CopyPixels(nullptr, width * 3, static_cast<UINT>(result.rgb.size()),
                                                result.rgb.data())), "Cannot decode image pixels");
        return result;
    }

    ComPtr<IWICImagingFactory> factory;
};

Frame frame(int width, int height, std::array<std::uint8_t, 3> color, std::int64_t time) {
    Frame result{width, height, {}, time, "2026-12-04T10:15:00.000Z"};
    for (int i = 0; i < width * height; ++i) result.rgb.insert(result.rgb.end(), color.begin(), color.end());
    return result;
}

void test_jpeg() {
    const auto source = frame(17, 19, {193, 77, 41}, 5001);
    auto jpeg = encode_jpeg(source);
    require(jpeg.size() >= 4 && jpeg[0] == 0xff && jpeg[1] == 0xd8, "Missing JPEG SOI");
    const auto big_endian = [&](std::size_t offset) { return jpeg[offset] * 256 + jpeg[offset + 1]; };
    bool baseline = false;
    for (std::size_t offset = 2; offset + 4 <= jpeg.size();) {
        require(jpeg[offset] == 0xff, "Missing JPEG marker prefix");
        const auto marker = jpeg[offset + 1];
        if (marker == 0xda || marker == 0xd9) break;
        const auto length = big_endian(offset + 2);
        require(length >= 2 && static_cast<std::size_t>(length) <= jpeg.size() - offset - 2,
                "Invalid JPEG segment length");
        if (marker == 0xc0) {
            require(length == 17 && jpeg[offset + 4] == 8 && jpeg[offset + 9] == 3,
                    "Expected 8-bit baseline JPEG with three components");
            require(big_endian(offset + 5) == source.height && big_endian(offset + 7) == source.width,
                    "Unexpected JPEG SOF dimensions");
            require(jpeg[offset + 11] == 0x11 && jpeg[offset + 14] == 0x11 && jpeg[offset + 17] == 0x11,
                    "JPEG must use 4:4:4 chroma sampling");
            baseline = true;
            break;
        }
        offset += 2 + length;
    }
    require(baseline, "Missing baseline JPEG SOF0 marker");

    const Imaging imaging;
    ComPtr<IWICStream> stream;
    require(SUCCEEDED(imaging.factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(jpeg.data(), static_cast<DWORD>(jpeg.size()))),
            "Cannot read JPEG from memory");
    ComPtr<IWICBitmapDecoder> decoder;
    require(SUCCEEDED(imaging.factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad,
                                                               &decoder)), "Cannot create JPEG decoder");
    const auto decoded = imaging.decode(decoder.Get());
    require(decoded.width == source.width && decoded.height == source.height, "Unexpected decoded JPEG dimensions");
    for (std::size_t i = 0; i < source.rgb.size(); ++i)
        require(std::abs(decoded.rgb[i] - source.rgb[i]) <= 8, "Decoded JPEG pixel differs by more than 8");
    std::cout << "PASS baseline JPEG SOF0, 4:4:4 sampling, dimensions and decoded RGB tolerance\n";
}

GameWindow window(const Frame& image) {
    return {0, 0, "Arknights.exe", "明日方舟", "UnityWndClass", image.width, image.height,
            image.width + 16, image.height + 39, 144};
}

constexpr auto legacy_frame_metadata = R"({"index":1,"captured_at_utc":"2026-12-04T10:15:00.000Z","source_time_100ns":"5001","client":{"width":3,"height":2},"window":{"width":19,"height":41},"dpi":144})";

void test_legacy_recovery(const fs::path& directory) {
    // A 3 x 2 RGB8 red image, with the v0.1.0 local ZIP recovery field and frame JSON.
    constexpr std::uint8_t red_png[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x12, 0x16, 0xf1, 0x4d, 0x00, 0x00, 0x00,
        0x10, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00,
        0x41, 0x0c, 0x70, 0x16, 0x00, 0x41, 0xd2, 0x05, 0xfb, 0x87, 0xf0, 0xb9,
        0x48, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60,
        0x82,
    };
    constexpr char recovery[] = "2026-12-04T10:15:00.000Z\0" "0.1.0\0" "10.0.26100\0"
                                "Arknights.exe\0" "明日方舟\0" "UnityWndClass\0";
    const auto id = new_package_id();
    fs::create_directories(directory);
    const auto partial = directory / wide(id + ".zip.partial");
    {
        StoredZipWriter zip(partial);
        zip.add(id + "/frames/000001.png", red_png, std::string_view(recovery, sizeof(recovery) - 1));
        zip.add(id + "/frames/000001.json", legacy_frame_metadata);
        zip.flush();
    }
    const auto recovered = recover_partial(partial);
    require(!recovered.empty() && fs::exists(recovered) && !fs::exists(partial), "Legacy PNG partial did not recover");
    std::cout << "PASS legacy PNG partial recovery\n";
}

void test_jpeg_recovery_without_settings(const fs::path& root) {
    const auto image = encode_jpeg(frame(3, 2, {255, 0, 0}, 5001));
    constexpr char v2[] = "2026-12-04T10:15:00.000Z\0" "0.2.1\0" "10.0.26100\0"
                          "Arknights.exe\0" "明日方舟\0" "UnityWndClass\0" "6";
    constexpr char v3[] = "2026-12-04T10:15:00.000Z\0" "0.3.0\0" "10.0.26100\0"
                          "Arknights.exe\0" "明日方舟\0" "UnityWndClass\0" "6\0" "3\0";
    auto v3_metadata = std::string(legacy_frame_metadata);
    v3_metadata.pop_back();
    v3_metadata += R"(,"since_previous":{"duplicate":0,"no_new_frame":0,"window_unavailable":2,"window_changed":0,"stream_restarts":0}})";
    const auto recover = [&](const wchar_t* name, std::string_view session, std::string_view metadata) {
        const auto directory = root / name;
        fs::create_directories(directory);
        const auto id = new_package_id();
        const auto partial = directory / wide(id + ".zip.partial");
        {
            StoredZipWriter zip(partial);
            zip.add(id + "/frames/000001.jpg", image, session);
            zip.add(id + "/frames/000001.json", metadata);
            zip.flush();
        }
        require(fs::exists(recover_partial(partial)) && !fs::exists(partial), "JPEG fixture did not recover");
    };
    recover(L"legacy-jpeg", std::string_view(v2, sizeof(v2) - 1), legacy_frame_metadata);
    recover(L"missing-settings", std::string_view(v3, sizeof(v3) - 1), v3_metadata);
    std::cout << "PASS v2 JPEG and v3 session without player settings recovery\n";
}

void test_gap_tracker() {
    GapTracker tracker;
    tracker.note(GapCause::WindowUnavailable);
    tracker.note_stream_created();
    tracker.note(GapCause::NoNewFrame);
    require(tracker.since_previous() == GapCounters{0, 1, 1, 0, 0}, "Unexpected first-frame gaps");
    tracker.kept_frame();
    require(tracker.since_previous() == GapCounters{}, "Kept frame should clear pending gaps");
    tracker.note_duplicate();
    tracker.note(GapCause::WindowChanged);
    tracker.note_stream_created();
    tracker.note_stream_created();
    require(tracker.since_previous() == GapCounters{1, 0, 0, 1, 2}, "Unexpected trailing gaps");
    require(tracker.totals() == GapCounters{1, 1, 1, 1, 2}, "Unexpected recording gap totals");
    std::cout << "PASS synthetic gap tracker\n";
}

void test_packages(const fs::path& root) {
    auto red = frame(3, 2, {255, 0, 0}, 5001);
    const auto blue = frame(3, 2, {0, 0, 255}, 5002);
    const auto black = frame(4, 2, {0, 0, 0}, 5003);
    const PlayerSettings defaults{100, HudSkin::Default, "2026-12-04T10:14:58.123Z"};
    const PlayerSettings other{90, HudSkin::Other, "2026-12-04T10:14:57.456Z"};
    auto normal = PackageWriter::create(root / L"normal", 4s, defaults);
    normal.note_gap(GapCause::WindowUnavailable);
    normal.note_gap(GapCause::WindowUnavailable);
    normal.note_stream_created();
    normal.note_gap(GapCause::NoNewFrame);
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 1, "First frame should be retained");
    const auto first_size = normal.bytes();
    red.source_time_100ns = 5011;
    red.captured_at_utc = "2026-12-04T10:15:01.000Z";
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 1, "Identical RGB pixels with new timestamps should be dropped");
    require(normal.bytes() == first_size, "Duplicate should write no bytes");
    require(normal.duplicates() == 1, "Duplicate should count before keeping another frame");
    normal.note_gap(GapCause::NoNewFrame);
    normal.note_gap(GapCause::NoNewFrame);
    normal.note_gap(GapCause::WindowChanged);
    normal.note_stream_created();
    normal.add_frame(blue, window(blue));
    require(normal.duplicates() == 1, "Duplicate count should survive a kept frame");
    require(normal.frame_count() == 2, "Different RGB pixels should be retained");
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 3, "Previously seen pixels should be retained after a different frame");
    normal.add_frame(black, window(black));
    require(normal.frame_count() == 4, "Black frame and resize should be retained");
    normal.add_frame(black, window(black));
    normal.note_gap(GapCause::WindowUnavailable);
    normal.note_stream_created();
    require(normal.duplicates() == 2, "Duplicate count should include the final gap");
    require(fs::exists(normal.finish()), "Normal ZIP was not published");
    std::cout << "PASS synthetic package and exact duplicate handling\n";

    const auto directory = root / L"recovered";
    {
        auto interrupted = PackageWriter::create(directory, 7s, other);
        interrupted.note_gap(GapCause::WindowUnavailable);
        interrupted.note_stream_created();
        interrupted.add_frame(red, window(red));
        interrupted.add_frame(red, window(red));
        interrupted.note_gap(GapCause::NoNewFrame);
        interrupted.note_gap(GapCause::WindowChanged);
        interrupted.note_stream_created();
        interrupted.add_frame(blue, window(blue));
        interrupted.note_gap(GapCause::WindowUnavailable);
        interrupted.add_frame(black, window(black));
        interrupted.note_gap(GapCause::NoNewFrame);
    }
    const auto partial = fs::directory_iterator(directory)->path();
    fs::resize_file(partial, fs::file_size(partial) - 12);
    const auto recovered = recover_partial(partial);
    require(!recovered.empty() && fs::exists(recovered) && !fs::exists(partial),
            "Recovery did not publish the ZIP");
    const auto recovered_size = fs::file_size(recovered);
    require(recover_partial(partial) == recovered && fs::file_size(recovered) == recovered_size,
            "Recovery must be idempotent after publication");
    std::cout << "PASS JPEG partial recovery after truncating a part-written JSON entry\n";

    const auto empty_dir = root / L"empty";
    { auto empty = PackageWriter::create(empty_dir, default_capture_interval, defaults); }
    require(fs::exists(recover_partial(fs::directory_iterator(empty_dir)->path())), "Empty partial should recover");
    std::cout << "PASS empty partial recovery\n";
    const auto empty_normal_dir = root / L"empty-normal";
    auto empty_normal = PackageWriter::create(empty_normal_dir, default_capture_interval, defaults);
    empty_normal.note_gap(GapCause::WindowUnavailable);
    require(fs::exists(empty_normal.finish()), "Zero-frame normal package should be published");

    test_legacy_recovery(root / L"legacy");
    test_jpeg_recovery_without_settings(root);
}

void calibrate(const fs::path& samples) {
    const Imaging imaging;
    std::uint64_t total_bytes{}, total_pixels{};
    unsigned count{};
    for (const auto& entry : fs::recursive_directory_iterator(samples)) {
        if (entry.path().filename() != L"raw.png" || !entry.is_regular_file()) continue;
        ComPtr<IWICBitmapDecoder> decoder;
        require(SUCCEEDED(imaging.factory->CreateDecoderFromFilename(entry.path().c_str(), nullptr, GENERIC_READ,
                                                                     WICDecodeMetadataCacheOnLoad, &decoder)),
                "Cannot open calibration PNG");
        const auto image = imaging.decode(decoder.Get());
        total_bytes += encode_jpeg(image).size();
        total_pixels += static_cast<std::uint64_t>(image.width) * image.height;
        if (++count == 40) break;
    }
    require(count > 0, "No raw.png files found for calibration");
    std::cout << "CALIBRATION " << count << " frames, " << std::fixed << std::setprecision(2)
              << static_cast<double>(total_bytes) / count << " mean bytes/frame, " << std::setprecision(6)
              << static_cast<double>(total_bytes) / static_cast<double>(total_pixels) << " bytes/pixel\n";
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        wchar_t* env{};
        require(_wdupenv_s(&env, nullptr, L"ARKOCR_SAMPLE_DIR") == 0, "Cannot read calibration environment");
        const std::unique_ptr<wchar_t, decltype(&std::free)> samples(env, std::free);
        require(argc == 2 || (argc == 1 && samples), "Usage: ArknightsOcrRecorderTests <fixture directory>");
        if (argc == 2) {
            test_window_filter();
            test_package_ids();
            test_estimate_and_paths();
            test_jpeg();
            test_gap_tracker();
            test_packages(argv[1]);
        }
        if (samples) calibrate(samples.get());
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
