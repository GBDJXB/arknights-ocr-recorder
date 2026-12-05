
#include "internal.hpp"
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace arkocr {
namespace {
using Microsoft::WRL::ComPtr;

class ComApartment {
public:
    ComApartment() : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {
        if (FAILED(result_) && result_ != RPC_E_CHANGED_MODE)
            throw Error("com_init", "Cannot initialize COM for PNG encoding.");
    }
    ~ComApartment() { if (SUCCEEDED(result_)) CoUninitialize(); }
private:
    HRESULT result_;
};

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw Error("png_encoder", what);
}
}

std::vector<std::uint8_t> encode_png(const Frame& frame) {
    if (frame.rgb.size() != pixel_bytes(frame.width, frame.height))
        throw Error("png_encoder", "Invalid RGB8 frame.");
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(&factory)), "Cannot create WIC imaging factory.");
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder), "Cannot create PNG encoder.");
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "Cannot create PNG memory stream.");
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "Cannot initialize PNG encoder.");
    ComPtr<IWICBitmapFrameEncode> bitmap;
    ComPtr<IPropertyBag2> options;
    check(encoder->CreateNewFrame(&bitmap, &options), "Cannot create PNG frame.");
    check(bitmap->Initialize(options.Get()), "Cannot initialize PNG frame.");
    check(bitmap->SetSize(frame.width, frame.height), "Cannot set PNG dimensions.");

    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check(bitmap->SetPixelFormat(&format), "Cannot select BGR8 input.");
    if (!IsEqualGUID(format, GUID_WICPixelFormat24bppBGR))
        throw Error("png_encoder", "WIC did not accept BGR8 input.");
    auto bgr = frame.rgb;
    for (std::size_t i = 0; i < bgr.size(); i += 3) std::swap(bgr[i], bgr[i + 2]);
    check(bitmap->WritePixels(frame.height, frame.width * 3, static_cast<UINT>(bgr.size()), bgr.data()),
          "Cannot write PNG pixels.");
    check(bitmap->Commit(), "Cannot finish PNG frame.");
    check(encoder->Commit(), "Cannot finish PNG stream.");

    STATSTG stat{};
    check(stream->Stat(&stat, STATFLAG_NONAME), "Cannot get PNG size.");
    LARGE_INTEGER zero{};
    check(stream->Seek(zero, STREAM_SEEK_SET, nullptr), "Cannot seek PNG stream.");
    if (stat.cbSize.HighPart != 0) throw Error("png_encoder", "PNG exceeds stream read limit.");
    std::vector<std::uint8_t> png(stat.cbSize.LowPart);
    ULONG read{};
    check(stream->Read(png.data(), static_cast<ULONG>(png.size()), &read), "Cannot read encoded PNG.");
    if (read != png.size()) throw Error("png_encoder", "PNG ended unexpectedly.");
    return png;
}
}
