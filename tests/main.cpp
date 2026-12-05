
#include "recorder.hpp"
#include <array>
#include <chrono>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <unordered_set>

using namespace arkocr;

namespace {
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

Frame frame(int width, int height, std::array<std::uint8_t, 3> color, std::int64_t time) {
    Frame result{width, height, {}, time, "2026-12-04T10:15:00.000Z"};
    for (int i = 0; i < width * height; ++i) result.rgb.insert(result.rgb.end(), color.begin(), color.end());
    return result;
}

GameWindow window(const Frame& image) {
    return {0, 0, "Arknights.exe", "明日方舟", "UnityWndClass", image.width, image.height,
            image.width + 16, image.height + 39, 144};
}

void test_packages(const fs::path& root) {
    auto red = frame(3, 2, {255, 0, 0}, 5001);
    const auto blue = frame(3, 2, {0, 0, 255}, 5002);
    const auto black = frame(4, 2, {0, 0, 0}, 5003);
    auto normal = PackageWriter::create(root / L"normal");
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 1, "First frame should be retained");
    const auto first_size = normal.bytes();
    red.source_time_100ns = 5011;
    red.captured_at_utc = "2026-12-04T10:15:01.000Z";
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 1, "Identical RGB pixels with new timestamps should be dropped");
    require(normal.bytes() == first_size, "Duplicate should write no bytes");
    normal.add_frame(blue, window(blue));
    require(normal.frame_count() == 2, "Different RGB pixels should be retained");
    normal.add_frame(red, window(red));
    require(normal.frame_count() == 3, "Previously seen pixels should be retained after a different frame");
    normal.add_frame(black, window(black));
    require(normal.frame_count() == 4, "Black frame and resize should be retained");
    require(fs::exists(normal.finish()), "Normal ZIP was not published");
    std::cout << "PASS synthetic package and exact duplicate handling\n";

    const auto directory = root / L"recovered";
    {
        auto interrupted = PackageWriter::create(directory);
        interrupted.add_frame(red, window(red));
        interrupted.add_frame(blue, window(blue));
        interrupted.add_frame(black, window(black));
    }
    const auto partial = fs::directory_iterator(directory)->path();
    fs::resize_file(partial, fs::file_size(partial) - 12);
    const auto recovered = recover_partial(partial);
    require(!recovered.empty() && fs::exists(recovered) && !fs::exists(partial),
            "Recovery did not publish the ZIP");
    const auto recovered_size = fs::file_size(recovered);
    require(recover_partial(partial) == recovered && fs::file_size(recovered) == recovered_size,
            "Recovery must be idempotent after publication");
    std::cout << "PASS recovery of complete pairs after truncating a part-written JSON entry\n";

    const auto empty_dir = root / L"empty";
    { auto empty = PackageWriter::create(empty_dir); }
    require(fs::exists(recover_partial(fs::directory_iterator(empty_dir)->path())), "Empty partial should recover");
    std::cout << "PASS empty partial recovery\n";
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 2, "Usage: ArknightsOcrRecorderTests <fixture directory>");
        test_window_filter();
        test_package_ids();
        test_packages(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
