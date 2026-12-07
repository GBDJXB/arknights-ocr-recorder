
#include "internal.hpp"
#include "gui_resources.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <limits>

namespace {
using namespace arkocr;
using Microsoft::WRL::ComPtr;

constexpr wchar_t app_title[] = L"明日方舟 OCR 录制器 / Arknights OCR Recorder";
constexpr wchar_t window_class[] = L"ArknightsOcrRecorder.Main";
constexpr UINT_PTR refresh_timer = 1;
constexpr double initial_bytes_per_pixel = 0.37;

enum Control : int { Browse = 101, Start, Stop, OpenFolder, Interval };

// 1024-based, matching format_bytes in the size estimate.
std::wstring megabytes(std::uint64_t bytes) {
    wchar_t text[32]{};
    swprintf_s(text, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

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

fs::path environment_path(const wchar_t* name) {
    const auto size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring value(size, L'\0');
    const auto length = GetEnvironmentVariableW(name, value.data(), size);
    if (!length || length >= size) return {};
    value.resize(length);
    return fs::path(value);
}

class Settings {
public:
    Settings() : file_(known_folder(FOLDERID_LocalAppData) / L"settings.ini") {
        const auto profile = environment_path(L"USERPROFILE");
        const auto fallback = profile.is_absolute() ? profile / L"ArknightsOcrRecorder" : known_folder(FOLDERID_Profile);
        std::wstring value(32768, L'\0');
        const auto length = GetPrivateProfileStringW(L"Recorder", L"OutputFolder", fallback.c_str(),
            value.data(), static_cast<DWORD>(value.size()), file_.c_str());
        value.resize(length);
        output = fs::path(value);
        if (!output.is_absolute()) output = fallback;
        consent = GetPrivateProfileIntW(L"Recorder", L"Consent", 0, file_.c_str()) == 1;
        const auto stored_interval = std::chrono::seconds{GetPrivateProfileIntW(
            L"Recorder", L"IntervalSeconds", static_cast<INT>(default_capture_interval.count()), file_.c_str())};
        if (stored_interval >= min_capture_interval && stored_interval <= max_capture_interval)
            interval = stored_interval;
        const auto stored_scale = GetPrivateProfileIntW(L"Recorder", L"UiScale", default_ui_scale, file_.c_str());
        if (stored_scale >= min_ui_scale && stored_scale <= max_ui_scale)
            player.ui_scale = static_cast<int>(stored_scale);
        const auto stored_skin = GetPrivateProfileIntW(L"Recorder", L"HudSkin",
            static_cast<int>(HudSkin::Default), file_.c_str());
        if (stored_skin == static_cast<UINT>(HudSkin::Other)) player.hud_skin = HudSkin::Other;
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
        const auto seconds = std::to_wstring(interval.count());
        const auto scale = std::to_wstring(player.ui_scale);
        const auto skin = std::to_wstring(static_cast<int>(player.hud_skin));
        if (!WritePrivateProfileStringW(L"Recorder", L"OutputFolder", output.c_str(), file_.c_str()) ||
            !WritePrivateProfileStringW(L"Recorder", L"Consent", consent ? L"1" : L"0", file_.c_str()) ||
            !WritePrivateProfileStringW(L"Recorder", L"IntervalSeconds", seconds.c_str(), file_.c_str()) ||
            !WritePrivateProfileStringW(L"Recorder", L"UiScale", scale.c_str(), file_.c_str()) ||
            !WritePrivateProfileStringW(L"Recorder", L"HudSkin", skin.c_str(), file_.c_str())) {
            throw Error("settings", "Cannot save settings.ini.");
        }
    }

    fs::path output;
    bool consent = false;
    PlayerSettings player;
    std::chrono::seconds interval = default_capture_interval;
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

int read_ui_scale(HWND dialog) {
    wchar_t value[5]{};
    const auto length = GetDlgItemTextW(dialog, IDC_UI_SCALE, value, _countof(value));
    if (!length || length > 3) return 0;
    int scale = 0;
    for (UINT i = 0; i < length; ++i) {
        if (value[i] < L'0' || value[i] > L'9') return 0;
        scale = 10 * scale + (value[i] - L'0');
    }
    return scale >= min_ui_scale && scale <= max_ui_scale ? scale : 0;
}

HudSkin selected_skin(HWND dialog) {
    return IsDlgButtonChecked(dialog, IDC_SKIN_DEFAULT) == BST_CHECKED ? HudSkin::Default : HudSkin::Other;
}

void update_settings_warning(HWND dialog) {
    const auto scale = read_ui_scale(dialog);
    const wchar_t* warning = L"";
    if (!scale) {
        warning = L"请输入 1–200 的整数。 / Enter a whole number from 1 to 200.";
    } else if (scale != default_ui_scale || selected_skin(dialog) != HudSkin::Default) {
        warning = L"当前设置会显著降低数据对 OCR 的可用性，请调整游戏设置。\n"
                  L"These settings make the data much less useful for OCR. Please change them in the game.";
    }
    SetDlgItemTextW(dialog, IDC_SETTINGS_WARNING, warning);
    EnableWindow(GetDlgItem(dialog, IDOK), scale != 0);
}

INT_PTR CALLBACK player_settings_dialog(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        auto* settings = reinterpret_cast<PlayerSettings*>(lparam);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(settings));
        SetWindowTextW(dialog, L"确认游戏设置 / Confirm game settings");
        SetDlgItemTextW(dialog, IDC_SETTINGS_INTRO,
            L"OCR 需要「设置 → UI缩放」为 100，并使用默认 HUD 皮肤（不使用皮肤模组）。"
            L"卫戍协议的默认 HUD 在右上角显示醒目的绿色倒计时。录制器无法自动核验。\n"
            L"OCR needs Settings → UI scale set to 100 and the default HUD skin (no mod). "
            L"The default Stronghold Protocol HUD has a large green countdown at the top right. "
            L"The recorder cannot verify these settings.");
        SetDlgItemTextW(dialog, IDC_SCALE_LABEL, L"游戏内 UI缩放 / In-game UI scale");
        SetDlgItemTextW(dialog, IDC_SKIN_LABEL, L"HUD 皮肤 / HUD skin");
        SetDlgItemTextW(dialog, IDC_SKIN_DEFAULT, L"默认皮肤 / Default");
        SetDlgItemTextW(dialog, IDC_SKIN_OTHER, L"其他皮肤或模组 / Other skin or mod");
        SetDlgItemTextW(dialog, IDOK, L"确认并开始 / Confirm and start");
        SetDlgItemTextW(dialog, IDCANCEL, L"取消 / Cancel");
        CheckRadioButton(dialog, IDC_SKIN_DEFAULT, IDC_SKIN_OTHER,
            settings->hud_skin == HudSkin::Default ? IDC_SKIN_DEFAULT : IDC_SKIN_OTHER);
        SetDlgItemInt(dialog, IDC_UI_SCALE, static_cast<UINT>(settings->ui_scale), FALSE);
        update_settings_warning(dialog);
        return TRUE;
    }
    if (message == WM_CLOSE) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    const int id = LOWORD(wparam);
    if (id == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (id == IDOK) {
        const auto scale = read_ui_scale(dialog);
        if (scale) {
            auto* settings = reinterpret_cast<PlayerSettings*>(GetWindowLongPtrW(dialog, DWLP_USER));
            settings->ui_scale = scale;
            settings->hud_skin = selected_skin(dialog);
            EndDialog(dialog, IDOK);
        }
        return TRUE;
    }
    if ((id == IDC_UI_SCALE && HIWORD(wparam) == EN_CHANGE) ||
        ((id == IDC_SKIN_DEFAULT || id == IDC_SKIN_OTHER) && HIWORD(wparam) == BN_CLICKED)) {
        update_settings_warning(dialog);
        return TRUE;
    }
    return FALSE;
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
        RECT bounds{0, 0, MulDiv(740, dpi, 96), MulDiv(440, dpi, 96)};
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
        folder_warning_ = control(L"STATIC",
            L"该文件夹由 OneDrive 同步，数据包会上传到云端，占用云空间。 / This folder syncs to OneDrive.",
            SS_LEFT | SS_NOPREFIX);
        update_folder_warning();
        interval_label_ = control(L"STATIC", L"", SS_LEFT);
        slider_ = control(TRACKBAR_CLASSW, L"截图间隔 / Capture interval", TBS_AUTOTICKS | WS_TABSTOP, Interval);
        SendMessageW(slider_, TBM_SETRANGE, TRUE,
            MAKELPARAM(min_capture_interval.count(), max_capture_interval.count()));
        SendMessageW(slider_, TBM_SETPOS, TRUE, settings_.interval.count());
        SendMessageW(slider_, TBM_SETPAGESIZE, 0, 1);
        estimate_ = control(L"STATIC", L"", SS_LEFT | SS_NOPREFIX);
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
            for (auto child : {folder_label_, path_, browse_, folder_warning_, interval_label_, slider_, estimate_, start_, stop_, open_, status_})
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
        place(folder_warning_, 20, 88, width - 40, 36);
        place(interval_label_, 20, 130, width - 40, 22);
        place(slider_, 16, 155, width - 32, 36);
        place(estimate_, 20, 194, width - 40, 36);
        place(start_, 20, 235, 187, 35);
        place(stop_, 217, 235, 110, 35);
        place(open_, width - 215, 235, 195, 35);
        place(status_, 20, 289, width - 40, std::max(115, MulDiv(client.bottom, 96, dpi_) - 304));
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
            L"录制器只保存游戏客户区的 JPEG 截图和录制元数据。截图可能显示昵称、UID 等账号信息，"
            L"不会遮挡。数据包写入你选择的文件夹。若文件夹启用了云同步，数据包也会同步。是否同意并开始录制？\n\n"
            L"The recorder saves JPEG screenshots of the game client area and recording metadata. Screenshots "
            L"may show account details such as your nickname and UID. Packages are written to the folder you "
            L"choose and may sync if cloud sync is enabled. Do you agree to start recording?",
            L"录制同意说明 / Recording consent", MB_YESNO | MB_DEFBUTTON2 | MB_ICONINFORMATION);
        if (result != IDYES) return false;
        settings_.consent = true;
        try { settings_.save(); }
        catch (...) { settings_.consent = false; throw; }
        return true;
    }

    void start_recording() {
        auto confirmed = settings_.player;
        const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_PLAYER_SETTINGS),
            window_, player_settings_dialog, reinterpret_cast<LPARAM>(&confirmed));
        if (result == -1) throw Error("gui", "Cannot open the game settings dialog.");
        if (result != IDOK) return;
        confirmed.confirmed_at_utc = utc_now();
        auto previous = std::exchange(settings_.player, confirmed);
        try { settings_.save(); }
        catch (...) { settings_.player = std::move(previous); throw; }
        if (consent()) recorder_.start(settings_.output, settings_.interval, std::move(confirmed));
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
                update_folder_warning();
                recorder_.recover(settings_.output);
            }
        } else if (!is_active(state) && id == Start) {
            start_recording();
        }
        refresh();
    }

    void update_folder_warning() const {
        const fs::path roots[] = {environment_path(L"OneDrive"), environment_path(L"OneDriveConsumer"),
                                 environment_path(L"OneDriveCommercial")};
        ShowWindow(folder_warning_, is_onedrive_path(settings_.output, roots) ? SW_SHOW : SW_HIDE);
    }

    void change_interval() {
        if (closing_ || is_active(recorder_.snapshot().state)) return;
        const auto interval = std::chrono::seconds{SendMessageW(slider_, TBM_GETPOS, 0, 0)};
        if (interval == settings_.interval) return;
        const auto previous = std::exchange(settings_.interval, interval);
        try { settings_.save(); }
        catch (...) {
            settings_.interval = previous;
            SendMessageW(slider_, TBM_SETPOS, TRUE, previous.count());
            throw;
        }
        refresh();
    }

    void refresh_estimate(const RecorderStatus& status, bool active) {
        using Clock = std::chrono::steady_clock;
        const auto now = Clock::now();
        if (!active && now >= next_idle_search_) {
            next_idle_search_ = now + std::chrono::seconds{1};
            const auto found = find_game_window();
            idle_client_size_.reset();
            if (found.window)
                idle_client_size_ = std::pair{found.window->client_width, found.window->client_height};
        }
        const auto& detected_size = active ? status.client_size : idle_client_size_;
        const auto [width, height] = detected_size.value_or(std::pair{1920, 1080});
        const bool measured = active && status.frames > 0;
        const auto per_minute = measured
            ? estimate_bytes_per_minute(1, 1, settings_.interval, static_cast<double>(status.bytes) / status.frames)
            : estimate_bytes_per_minute(width, height, settings_.interval, initial_bytes_per_pixel);
        const auto for_minutes = [per_minute](std::uint64_t minutes) {
            return wide(format_bytes(std::min(per_minute, std::numeric_limits<std::uint64_t>::max() / minutes) * minutes));
        };
        auto text = L"预计 / Estimate: 约 " + for_minutes(1) + L"/分钟 · " + for_minutes(10) +
                    L"/10 分钟 · " + for_minutes(30) + L"/30 分钟一局";
        if (!measured && !detected_size) text += L"（按 1920×1080 估算）";
        if (text != previous_estimate_) {
            SetWindowTextW(estimate_, text.c_str());
            previous_estimate_ = std::move(text);
        }

        if (displayed_interval_ != settings_.interval) {
            const auto label = L"截图间隔 / Interval: " + std::to_wstring(settings_.interval.count()) + L" 秒";
            SetWindowTextW(interval_label_, label.c_str());
            displayed_interval_ = settings_.interval;
        }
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
        EnableWindow(slider_, !active && !closing_);
        refresh_estimate(status, active);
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
                    L"    大小 / Size " + megabytes(status.bytes);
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
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lparam) == slider_) change_interval();
            return 0;
        case WM_SIZE: layout(); return 0;
        case WM_GETMINMAXINFO: {
            auto& limits = *reinterpret_cast<MINMAXINFO*>(lparam);
            limits.ptMinTrackSize = {px(620), px(460)};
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
    HWND window_{}, folder_label_{}, path_{}, browse_{}, folder_warning_{};
    HWND interval_label_{}, slider_{}, estimate_{}, start_{}, stop_{}, open_{}, status_{};
    HFONT font_{};
    UINT dpi_ = 96;
    bool closing_ = false;
    std::wstring previous_text_, previous_estimate_;
    std::chrono::seconds displayed_interval_{};
    std::chrono::steady_clock::time_point next_idle_search_{};
    std::optional<std::pair<int, int>> idle_client_size_;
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
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
        if (!InitCommonControlsEx(&controls)) throw Error("gui", "Cannot initialize common controls.");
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
