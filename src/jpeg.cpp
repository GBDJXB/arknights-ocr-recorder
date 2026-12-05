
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
            throw Error("com_init", "Cannot initialize COM for JPEG encoding.");
    }
    ~ComApartment() { if (SUCCEEDED(result_)) CoUninitialize(); }
private:
    HRESULT result_;
};

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw Error("jpeg_encoder", what);
}
}

std::vector<std::uint8_t> encode_jpeg(const Frame& frame) {
    if (frame.rgb.size() != pixel_bytes(frame.width, frame.height))
        throw Error("jpeg_encoder", "Invalid RGB8 frame.");
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(&factory)), "Cannot create WIC imaging factory.");
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder), "Cannot create JPEG encoder.");
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "Cannot create JPEG memory stream.");
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "Cannot initialize JPEG encoder.");
    ComPtr<IWICBitmapFrameEncode> bitmap;
    ComPtr<IPropertyBag2> options;
    check(encoder->CreateNewFrame(&bitmap, &options), "Cannot create JPEG frame.");
    wchar_t quality_name[] = L"ImageQuality";
    wchar_t subsampling_name[] = L"JpegYCrCbSubsampling";
    PROPBAG2 properties[2]{};
    properties[0].pstrName = quality_name;
    properties[1].pstrName = subsampling_name;
    VARIANT values[2]{};
    values[0].vt = VT_R4;
    values[0].fltVal = 0.95f;
    values[1].vt = VT_UI1;
    values[1].bVal = WICJpegYCrCbSubsampling444;
    check(options->Write(2, properties, values), "Cannot set JPEG quality and chroma subsampling.");
    check(bitmap->Initialize(options.Get()), "Cannot initialize JPEG frame.");
    check(bitmap->SetSize(frame.width, frame.height), "Cannot set JPEG dimensions.");

    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check(bitmap->SetPixelFormat(&format), "Cannot select BGR8 input.");
    if (!IsEqualGUID(format, GUID_WICPixelFormat24bppBGR))
        throw Error("jpeg_encoder", "WIC did not accept BGR8 input.");
    auto bgr = frame.rgb;
    for (std::size_t i = 0; i < bgr.size(); i += 3) std::swap(bgr[i], bgr[i + 2]);
    check(bitmap->WritePixels(frame.height, static_cast<UINT>(frame.width) * 3, static_cast<UINT>(bgr.size()), bgr.data()),
          "Cannot write JPEG pixels.");
    check(bitmap->Commit(), "Cannot finish JPEG frame.");
    check(encoder->Commit(), "Cannot finish JPEG stream.");

    STATSTG stat{};
    check(stream->Stat(&stat, STATFLAG_NONAME), "Cannot get JPEG size.");
    LARGE_INTEGER zero{};
    check(stream->Seek(zero, STREAM_SEEK_SET, nullptr), "Cannot seek JPEG stream.");
    if (stat.cbSize.HighPart != 0) throw Error("jpeg_encoder", "JPEG exceeds stream read limit.");
    std::vector<std::uint8_t> jpeg(stat.cbSize.LowPart);
    ULONG read{};
    check(stream->Read(jpeg.data(), static_cast<ULONG>(jpeg.size()), &read), "Cannot read encoded JPEG.");
    if (read != jpeg.size()) throw Error("jpeg_encoder", "JPEG ended unexpectedly.");
    return jpeg;
}
}
