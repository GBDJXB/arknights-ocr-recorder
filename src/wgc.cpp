#include "internal.hpp"

#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/base.h>
#include <wrl/client.h>

#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <exception>
#include <mutex>

namespace arkocr {
namespace {

using Microsoft::WRL::ComPtr;
namespace capture = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;
namespace d3d = winrt::Windows::Graphics::DirectX::Direct3D11;

// Microsoft Windows.UI.Composition Win32 sample demonstrates CreateForWindow
// and the Windows.Graphics.Capture + D3D11 frame-pool flow (MIT licensed):
// https://github.com/microsoft/Windows.UI.Composition-Win32-Samples/tree/master/cpp/ScreenCaptureforHWND

class Apartment final {
public:
    Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~Apartment() { winrt::uninit_apartment(); }
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
};

std::string hresult_hex(HRESULT hr) {
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
        << static_cast<std::uint32_t>(hr);
    return out.str();
}

[[noreturn]] void throw_hresult(const char* operation, HRESULT hr) {
    throw Error("wgc_hresult", std::string(operation) + " failed with HRESULT " + hresult_hex(hr) + ".");
}

struct MappedResource final {
    ID3D11DeviceContext* context = nullptr;
    ID3D11Resource* resource = nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    ~MappedResource() {
        if (context && resource && mapped.pData) context->Unmap(resource, 0);
    }
};


struct FrameInbox {
    std::mutex mutex;
    capture::Direct3D11CaptureFrame latest{nullptr};
    std::exception_ptr error;
    bool closed = false;
};

HWND native_window(const GameWindow& window) {
    return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(window.hwnd));
}
}

struct WgcStream::Impl {
    explicit Impl(const GameWindow& window) : hwnd(native_window(window)), initial_crop(client_crop(hwnd)) {
        if (!initial_crop) throw Error("window_changed", "The game client area changed while starting capture.");
        if (!capture::GraphicsCaptureSession::IsSupported())
            throw Error("wgc_unsupported", "Windows Graphics Capture is unavailable.");

        auto interop = winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        auto hr = interop->CreateForWindow(hwnd, winrt::guid_of<capture::GraphicsCaptureItem>(), winrt::put_abi(item));
        if (FAILED(hr)) throw_hresult("IGraphicsCaptureItemInterop::CreateForWindow", hr);
        size = item.Size();
        (void)pixel_bytes(size.Width, size.Height);

        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
        if (FAILED(hr)) throw_hresult("D3D11CreateDevice", hr);

        ComPtr<IDXGIDevice> dxgi_device;
        winrt::check_hresult(device.As(&dxgi_device));
        winrt::com_ptr<IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable.put()));
        auto winrt_device = inspectable.as<d3d::IDirect3DDevice>();
        pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrt_device, dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size);
        session = pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);

        arrived = pool.FrameArrived(winrt::auto_revoke, [inbox = inbox](const auto& sender, const auto&) noexcept {
            std::lock_guard lock(inbox->mutex);
            try {
                if (inbox->closed || inbox->error) return;
                if (auto frame = sender.TryGetNextFrame()) inbox->latest = std::move(frame);
            } catch (...) {
                inbox->error = std::current_exception();
            }
        });
        item_closed = item.Closed(winrt::auto_revoke, [inbox = inbox](const auto&, const auto&) noexcept {
            std::lock_guard lock(inbox->mutex);
            inbox->closed = true;
            inbox->latest = nullptr;
        });
        // Retain the OS capture indicator policy.
        session.StartCapture();
    }

    ~Impl() {
        arrived.revoke();
        item_closed.revoke();
        {
            std::lock_guard lock(inbox->mutex);
            inbox->closed = true;
            inbox->latest = nullptr;
        }
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
    }

    Frame read_frame(const capture::Direct3D11CaptureFrame& frame, const ClientCrop& crop) {
        const auto surface = frame.Surface();
        const auto access = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> source;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&source)));
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (desc.Width != static_cast<UINT>(size.Width) || desc.Height != static_cast<UINT>(size.Height) ||
            desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            throw Error("wgc_texture_size_invalid", "WGC texture does not match the capture geometry.");
        }
        if (!staging) {
            desc.Width = crop.width;
            desc.Height = crop.height;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, &staging));
        }
        const D3D11_BOX region{static_cast<UINT>(crop.left), static_cast<UINT>(crop.top), 0,
                              static_cast<UINT>(crop.left + crop.width),
                              static_cast<UINT>(crop.top + crop.height), 1};
        context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source.Get(), 0, &region);
        MappedResource mapped{context.Get(), staging.Get(), {}};
        winrt::check_hresult(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped.mapped));
        auto result = frame_from_bgra_rows(crop.width, crop.height,
            {static_cast<const std::uint8_t*>(mapped.mapped.pData),
             static_cast<std::size_t>(mapped.mapped.RowPitch) * crop.height},
            mapped.mapped.RowPitch, 0, 0);
        result.source_time_100ns = frame.SystemRelativeTime().count();
        return result;
    }

    Apartment apartment;
    HWND hwnd;
    std::optional<ClientCrop> initial_crop;
    winrt::Windows::Graphics::SizeInt32 size{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> staging;
    std::shared_ptr<FrameInbox> inbox = std::make_shared<FrameInbox>();
    capture::GraphicsCaptureItem item{nullptr};
    capture::Direct3D11CaptureFramePool pool{nullptr};
    capture::GraphicsCaptureSession session{nullptr};
    capture::Direct3D11CaptureFramePool::FrameArrived_revoker arrived;
    capture::GraphicsCaptureItem::Closed_revoker item_closed;
};

WgcStream::WgcStream(const GameWindow& window) {
    try {
        impl_ = std::make_unique<Impl>(window);
    } catch (const winrt::hresult_error& error) {
        throw_hresult("Start Windows Graphics Capture", error.code());
    }
}

WgcStream::~WgcStream() = default;

bool WgcStream::size_changed() const {
    {
        std::lock_guard lock(impl_->inbox->mutex);
        if (impl_->inbox->closed) return true;
    }
    return client_crop(impl_->hwnd) != impl_->initial_crop;
}

CaptureRead WgcStream::latest() {
    try {
        capture::Direct3D11CaptureFrame frame{nullptr};
        {
            std::lock_guard lock(impl_->inbox->mutex);
            if (impl_->inbox->error) std::rethrow_exception(impl_->inbox->error);
            if (impl_->inbox->closed) return {.miss = GapCause::WindowUnavailable};
            std::swap(frame, impl_->inbox->latest);
        }
        if (!frame) return {};
        const auto crop = client_crop(impl_->hwnd);
        if (crop != impl_->initial_crop) return {.miss = GapCause::WindowChanged};
        const auto content = frame.ContentSize();
        if (content.Width != impl_->size.Width || content.Height != impl_->size.Height ||
            content.Width != crop->frame_width || content.Height != crop->frame_height) {
            return {.miss = GapCause::WindowChanged};
        }
        const auto time = utc_now();
        auto result = impl_->read_frame(frame, *crop);
        if (client_crop(impl_->hwnd) != crop) return {.miss = GapCause::WindowChanged};
        result.captured_at_utc = time;
        return {std::move(result)};
    } catch (const winrt::hresult_error& error) {
        throw_hresult("Read Windows Graphics Capture frame", error.code());
    }
}
}
