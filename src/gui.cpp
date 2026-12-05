
#include "internal.hpp"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>

namespace {
using namespace arkocr;
using Microsoft::WRL::ComPtr;

constexpr wchar_t app_title[] = L"明日方舟 OCR 录制器 / Arknights OCR Recorder";
constexpr wchar_t window_class[] = L"ArknightsOcrRecorder.Main";
constexpr UINT_PTR refresh_timer = 1;

enum Control : int { Browse = 101, Start, Stop, OpenFolder };

struct ComApartment {
    ComApartment() {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
            throw Error("com_init", "Cannot initialize the folder picker.");
    }
    ~ComApartment() { CoUninitialize(); }
};

fs::path known_folder(REFKNOWNFOLDERID folder) {
    PWSTR raw{};
    const auto hr = SHGetKnownFolderPath(folder, KF_FLAG_DEFAULT, nullptr, &raw);
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(raw, CoTaskMemFree);
    if (FAILED(hr)) throw Error("settings", "Cannot locate the Windows user folder.");
    return fs::path(path.get()) / L"ArknightsOcrRecorder";
}

class Settings {
public:
    Settings() : file_(known_folder(FOLDERID_LocalAppData) / L"settings.ini") {
        const auto fallback = known_folder(FOLDERID_Documents);
        std::wstring value(32768, L'\0');
        const auto length = GetPrivateProfileStringW(L"Recorder", L"OutputFolder", fallback.c_str(),
            value.data(), static_cast<DWORD>(value.size()), file_.c_str());
        value.resize(length);
        output = fs::path(value);
        if (!output.is_absolute()) output = fallback;
        consent = GetPrivateProfileIntW(L"Recorder", L"Consent", 0, file_.c_str()) == 1;
    }

    void save() const {
        fs::create_directories(file_.parent_path());
        if (!fs::exists(file_)) {
            Handle file(CreateFileW(file_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            constexpr wchar_t bom = 0xfeff;
            DWORD written{};
            if (file.value == INVALID_HANDLE_VALUE ||
                !WriteFile(file.value, &bom, sizeof(bom), &written, nullptr) || written != sizeof(bom)) {
                throw Error("settings", "Cannot create settings.ini.");
            }
        }
        if (!WritePrivateProfileStringW(L"Recorder", L"OutputFolder", output.c_str(), file_.c_str()) ||
            !WritePrivateProfileStringW(L"Recorder", L"Consent", consent ? L"1" : L"0", file_.c_str())) {
            throw Error("settings", "Cannot save settings.ini.");
        }
    }

    fs::path output;
    bool consent = false;
private:
    fs::path file_;
};

std::wstring wtext(const std::string& value) {
    try { return wide(value); }
    catch (const Error&) { return L"系统错误 / System error"; }
}

void show_error(HWND window, const std::exception& error) {
    const auto message = L"操作失败 / Operation failed\n\n" + wtext(error.what());
    MessageBoxW(window, message.c_str(), app_title, MB_OK | MB_ICONERROR);
}

bool is_active(RecorderState state) {
    return state == RecorderState::WaitingForGame || state == RecorderState::Recording ||
           state == RecorderState::Packaging;
}

class MainWindow {
public:
    ~MainWindow() { if (font_) DeleteObject(font_); }

    bool create(HINSTANCE instance, int command) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance;
        wc.lpszClassName = window_class;
        wc.lpfnWndProc = dispatch;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        if (!RegisterClassExW(&wc)) return false;
        const UINT dpi = GetDpiForSystem();
        RECT bounds{0, 0, MulDiv(740, dpi, 96), MulDiv(320, dpi, 96)};
        constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        AdjustWindowRectExForDpi(&bounds, style, FALSE, 0, dpi);
        const auto window = CreateWindowExW(0, window_class, app_title, style,
            CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top,
            nullptr, nullptr, instance, this);
        if (!window) return false;
        recorder_.recover(settings_.output);
        refresh();
        ShowWindow(window, command);
        return true;
    }

    HWND window() const { return window_; }

private:
    static LRESULT CALLBACK dispatch(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<MainWindow*>(create->lpCreateParams);
            self->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(window, message, wparam, lparam);
        try {
            return self->handle(message, wparam, lparam);
        } catch (const std::exception& error) {
            show_error(window, error);
            return message == WM_CREATE ? -1 : 0;
        }
    }

    HWND control(const wchar_t* kind, const wchar_t* text, DWORD flags, int id = 0, DWORD ex = 0) const {
        const auto child = CreateWindowExW(ex, kind, text, WS_CHILD | WS_VISIBLE | flags, 0, 0, 0, 0,
            window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        if (!child) throw Error("gui", "Cannot create a window control.");
        return child;
    }

    void create_controls() {
        folder_label_ = control(L"STATIC", L"保存位置 / Save folder", SS_LEFT);
        path_ = control(L"EDIT", settings_.output.c_str(), ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP, 0, WS_EX_CLIENTEDGE);
        browse_ = control(L"BUTTON", L"浏览… / Browse…", BS_PUSHBUTTON | WS_TABSTOP, Browse);
        start_ = control(L"BUTTON", L"开始录制 / Start recording", BS_PUSHBUTTON | WS_TABSTOP, Start);
        stop_ = control(L"BUTTON", L"停止 / Stop", BS_PUSHBUTTON | WS_TABSTOP, Stop);
        open_ = control(L"BUTTON", L"打开保存位置 / Open folder", BS_PUSHBUTTON | WS_TABSTOP, OpenFolder);
        status_ = control(L"STATIC", L"", SS_LEFT | SS_NOPREFIX);
        apply_dpi(GetDpiForWindow(window_));
        if (!SetTimer(window_, refresh_timer, 150, nullptr))
            throw Error("gui", "Cannot start the status refresh timer.");
    }

    void apply_dpi(UINT dpi) {
        dpi_ = dpi;
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        HFONT next{};
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi_))
            next = CreateFontIndirectW(&metrics.lfMessageFont);
        if (next) {
            for (auto child : {folder_label_, path_, browse_, start_, stop_, open_, status_})
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(next), TRUE);
            if (font_) DeleteObject(font_);
            font_ = next;
        }
        layout();
    }

    int px(int logical) const { return MulDiv(logical, dpi_, 96); }

    void layout() const {
        if (!status_) return;
        RECT client{};
        GetClientRect(window_, &client);
        const int width = MulDiv(client.right, 96, dpi_);
        const auto place = [this](HWND child, int x, int y, int w, int h) {
            MoveWindow(child, px(x), px(y), px(std::max(1, w)), px(h), TRUE);
        };
        place(folder_label_, 20, 20, width - 40, 24);
        place(path_, 20, 50, width - 179, 32);
        place(browse_, width - 149, 50, 129, 32);
        place(start_, 20, 100, 187, 35);
        place(stop_, 217, 100, 110, 35);
        place(open_, width - 215, 100, 195, 35);
        place(status_, 20, 155, width - 40, std::max(115, MulDiv(client.bottom, 96, dpi_) - 170));
    }

    fs::path choose_folder() const {
        ComPtr<IFileOpenDialog> dialog;
        auto hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
        if (FAILED(hr)) throw Error("folder_picker", "Cannot create the folder picker.");
        DWORD options{};
        if (FAILED(dialog->GetOptions(&options)) ||
            FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST)))
            throw Error("folder_picker", "Cannot initialize the folder picker.");
        dialog->SetTitle(L"选择保存位置 / Choose a save folder");
        ComPtr<IShellItem> existing;
        if (SUCCEEDED(SHCreateItemFromParsingName(settings_.output.c_str(), nullptr, IID_PPV_ARGS(&existing))))
            dialog->SetFolder(existing.Get());
        hr = dialog->Show(window_);
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
        ComPtr<IShellItem> folder;
        PWSTR raw{};
        if (FAILED(hr) || FAILED(dialog->GetResult(&folder)) || FAILED(folder->GetDisplayName(SIGDN_FILESYSPATH, &raw)))
            throw Error("folder_picker", "Cannot read the selected folder.");
        std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(raw, CoTaskMemFree);
        return fs::path(path.get());
    }

    bool consent() {
        if (settings_.consent) return true;
        const auto result = MessageBoxW(window_,
            L"录制器只保存游戏客户区的原始截图和录制元数据。截图可能显示昵称、UID 等账号信息，"
            L"不会遮挡。数据包保存在本机，由你决定是否分享。是否同意并开始录制？\n\n"
            L"The recorder saves raw screenshots of the game client area and recording metadata. Screenshots "
            L"may show account details such as your nickname and UID, and are saved as captured. "
            L"Packages stay on this computer until you share them. Do you agree to start recording?",
            L"录制同意说明 / Recording consent", MB_YESNO | MB_DEFBUTTON2 | MB_ICONINFORMATION);
        if (result != IDYES) return false;
        settings_.consent = true;
        try { settings_.save(); }
        catch (...) { settings_.consent = false; throw; }
        return true;
    }

    void command(int id) {
        const auto state = recorder_.snapshot().state;
        if (closing_) return;
        if (id == Stop) {
            recorder_.request_stop();
        } else if (id == OpenFolder) {
            fs::create_directories(settings_.output);
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", settings_.output.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                throw Error("open_folder", "Cannot open the save folder.");
        } else if (!is_active(state) && id == Browse) {
            auto path = choose_folder();
            if (!path.empty()) {
                auto previous = std::exchange(settings_.output, std::move(path));
                try { settings_.save(); }
                catch (...) { settings_.output = std::move(previous); throw; }
                SetWindowTextW(path_, settings_.output.c_str());
                recorder_.recover(settings_.output);
            }
        } else if (!is_active(state) && id == Start && consent()) {
            recorder_.start(settings_.output);
        }
        refresh();
    }

    void refresh() {
        const auto status = recorder_.snapshot();
        const bool active = is_active(status.state);
        if (closing_ && !active) {
            DestroyWindow(window_);
            return;
        }
        EnableWindow(browse_, !active && !closing_);
        EnableWindow(start_, !active && !closing_);
        EnableWindow(stop_, active && !closing_ && status.state != RecorderState::Packaging);
        EnableWindow(open_, !closing_);
        std::wstring text;
        switch (status.state) {
        case RecorderState::Idle: text = L"就绪 / Ready"; break;
        case RecorderState::WaitingForGame:
            text = status.message.empty() ? L"等待游戏窗口 / Waiting for the game window" : wtext(status.message);
            break;
        case RecorderState::Recording: text = L"正在录制… / Recording…"; break;
        case RecorderState::Packaging: text = L"正在封包… / Packaging…"; break;
        case RecorderState::Done: text = L"数据包已保存 / Package saved"; break;
        case RecorderState::Failed: text = L"操作失败 / Operation failed"; break;
        }
        if (!status.message.empty() && status.state != RecorderState::WaitingForGame)
            text += L"\r\n" + wtext(status.message);
        if (first_stats(status)) {
            text += L"\r\n已保存 / Saved " + std::to_wstring(status.frames) +
                    L"    重复 / Duplicates " + std::to_wstring(status.duplicates) +
                    L"    字节 / Bytes " + std::to_wstring(status.bytes);
        }
        if (status.client_size) {
            text += L"\r\n客户区 / Client area " + std::to_wstring(status.client_size->first) +
                    L" × " + std::to_wstring(status.client_size->second);
        }
        if (!status.last_package.empty()) text += L"\r\n" + status.last_package.filename().wstring();
        if (text != previous_text_) {
            SetWindowTextW(status_, text.c_str());
            previous_text_ = std::move(text);
        }
    }

    static bool first_stats(const RecorderStatus& status) {
        return status.state == RecorderState::Recording || status.frames || status.duplicates || status.bytes;
    }

    LRESULT handle(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE: create_controls(); return 0;
        case WM_TIMER: refresh(); return 0;
        case WM_COMMAND: if (HIWORD(wparam) == BN_CLICKED) command(LOWORD(wparam)); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_GETMINMAXINFO: {
            auto& limits = *reinterpret_cast<MINMAXINFO*>(lparam);
            limits.ptMinTrackSize = {px(620), px(350)};
            return 0;
        }
        case WM_DPICHANGED: {
            apply_dpi(HIWORD(wparam));
            const auto& rect = *reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window_, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_CLOSE: closing_ = true; recorder_.request_stop(); refresh(); return 0;
        case WM_DESTROY: KillTimer(window_, refresh_timer); PostQuitMessage(0); return 0;
        default: return DefWindowProcW(window_, message, wparam, lparam);
        }
    }

    Settings settings_;
    Recorder recorder_;
    HWND window_{}, folder_label_{}, path_{}, browse_{}, start_{}, stop_{}, open_{}, status_{};
    HFONT font_{};
    UINT dpi_ = 96;
    bool closing_ = false;
    std::wstring previous_text_;
};
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int command) {
    try {
        const Handle instance_lock(CreateMutexW(nullptr, FALSE, L"Local\\ArknightsOcrRecorder"));
        const auto lock_error = GetLastError();
        if (!instance_lock.value) throw Error("instance", "Cannot create the single-instance mutex.");
        if (lock_error == ERROR_ALREADY_EXISTS) {
            MessageBoxW(nullptr, L"录制器已在运行。 / The recorder is already running.", app_title, MB_OK);
            return 0;
        }
        ComApartment apartment;
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&controls);
        MainWindow window;
        if (!window.create(instance, command)) throw Error("gui", "Cannot create the recorder window.");
        MSG message{};
        int result;
        while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
            if (!IsDialogMessageW(window.window(), &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return result < 0 ? 1 : static_cast<int>(message.wParam);
    } catch (const std::exception& error) {
        show_error(nullptr, error);
        return 1;
    }
}
