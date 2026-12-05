
#include "internal.hpp"
#include <dwmapi.h>
#include <exception>
#include <iterator>

namespace arkocr {
bool is_arknights_window(std::string_view title, std::string_view class_name) {
    return (title == "明日方舟" || title == "Arknights") && class_name == "UnityWndClass";
}

std::optional<ClientCrop> client_crop(HWND hwnd) {
    RECT client{}, bounds{};
    POINT origin{};
    if (!GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin) ||
        FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) {
        return std::nullopt;
    }
    ClientCrop crop{origin.x - bounds.left, origin.y - bounds.top,
                    client.right - client.left, client.bottom - client.top,
                    bounds.right - bounds.left, bounds.bottom - bounds.top};
    if (crop.left < 0 || crop.top < 0 || crop.width <= 0 || crop.height <= 0 ||
        crop.left > crop.frame_width - crop.width || crop.top > crop.frame_height - crop.height) {
        return std::nullopt;
    }
    return crop;
}

namespace {
std::optional<GameWindow> inspect(HWND hwnd) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return std::nullopt;
    wchar_t title[32]{}, class_name[32]{};
    GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
    GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name)));
    if ((std::wstring_view(title) != L"明日方舟" && std::wstring_view(title) != L"Arknights") ||
        !is_arknights_window(utf8(title), utf8(class_name))) return std::nullopt;
    DWORD cloaked{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return std::nullopt;
    RECT client{}, window{};
    if (!GetClientRect(hwnd, &client) || client.right <= 0 || client.bottom <= 0 ||
        !GetWindowRect(hwnd, &window)) return std::nullopt;

    DWORD pid{};
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return std::nullopt;
    std::string exe_name;
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (process.value) {
        std::wstring path(32768, L'\0');
        auto size = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(process.value, 0, path.data(), &size)) {
            path.resize(size);
            exe_name = utf8(fs::path(path).filename().wstring());
        }
    }
    DWORD current_pid{};
    GetWindowThreadProcessId(hwnd, &current_pid);
    if (pid != current_pid) return std::nullopt;
    return GameWindow{reinterpret_cast<std::uint64_t>(hwnd), pid, std::move(exe_name), utf8(title),
                      utf8(class_name), client.right, client.bottom,
                      window.right - window.left, window.bottom - window.top, GetDpiForWindow(hwnd)};
}

struct SearchContext {
    FindResult result{WindowSearch::None, std::nullopt};
    std::exception_ptr error;
};

BOOL CALLBACK enumerate(HWND hwnd, LPARAM param) {
    auto& context = *reinterpret_cast<SearchContext*>(param);
    try {
        if (auto window = inspect(hwnd)) {
            if (context.result.kind == WindowSearch::One) {
                context.result = {WindowSearch::Many, std::nullopt};
                return FALSE;
            }
            context.result = {WindowSearch::One, std::move(window)};
        }
        return TRUE;
    } catch (...) {
        context.error = std::current_exception();
        return FALSE;
    }
}
}

FindResult find_game_window() {
    SearchContext context;
    if (!EnumWindows(enumerate, reinterpret_cast<LPARAM>(&context))) {
        if (context.error) std::rethrow_exception(context.error);
        if (context.result.kind != WindowSearch::Many)
            throw Error("enum_windows", "Cannot enumerate game windows.");
    }
    return context.result;
}
}
