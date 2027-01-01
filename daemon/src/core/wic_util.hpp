#pragma once

// Shared Windows Imaging Component helpers for the scanner and compositor.

#include <memory>
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>

namespace rdwallpapers::core::wic {

template <typename T>
struct ComRelease {
    void operator()(T* value) const noexcept {
        if (value) value->Release();
    }
};

template <typename T>
using ComPtr = std::unique_ptr<T, ComRelease<T>>;

// Declare before any COM object, so it is destroyed after all of them are released.
class ComScope {
public:
    explicit ComScope(DWORD coinit = COINIT_MULTITHREADED) : result_(CoInitializeEx(nullptr, coinit)) {}
    ~ComScope() {
        if (SUCCEEDED(result_)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

    bool usable() const { return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE; }
    HRESULT result() const { return result_; }

private:
    HRESULT result_;
};

// EXIF orientation 1-8 of a frame; 1 when absent.
inline unsigned orientation(IWICBitmapFrameDecode* frame) {
    IWICMetadataQueryReader* raw_reader = nullptr;
    if (FAILED(frame->GetMetadataQueryReader(&raw_reader))) return 1;
    const ComPtr<IWICMetadataQueryReader> reader(raw_reader);
    for (const wchar_t* query : {L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}"}) {
        PROPVARIANT value;
        PropVariantInit(&value);
        const bool found = SUCCEEDED(reader->GetMetadataByName(query, &value)) && value.vt == VT_UI2;
        const unsigned result = found ? value.uiVal : 0;
        PropVariantClear(&value);
        if (result >= 1 && result <= 8) return result;
    }
    return 1;
}

}  // namespace rdwallpapers::core::wic
