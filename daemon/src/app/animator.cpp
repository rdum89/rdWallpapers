#include "animator.hpp"
#include "log.hpp"

#include "core/media_foundation.hpp"
#include "core/wic_util.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace rdwallpapers::app {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
namespace wlog = rdwallpapers::app::log;

// A decoder that hangs must not hold up the daemon's worker.
constexpr auto kStartLimit = std::chrono::seconds(10);
constexpr wchar_t kSurfaceClass[] = L"rdWallpapers.AnimSurface";

struct DesktopHost {
    HWND progman = nullptr;
    HWND def_view = nullptr;
    HWND worker = nullptr;
    bool raised = false;  // Windows 11 24H2 layout: icons and wallpaper layer share Progman
};

BOOL CALLBACK find_legacy_desktop(HWND top, LPARAM param) {
    HWND def_view = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view) {
        auto* desktop = reinterpret_cast<DesktopHost*>(param);
        desktop->def_view = def_view;
        desktop->worker = FindWindowExW(nullptr, top, L"WorkerW", nullptr);
        return FALSE;
    }
    return TRUE;
}

DesktopHost find_desktop() {
    DesktopHost d;
    d.progman = FindWindowW(L"Progman", nullptr);
    if (!d.progman) return d;

    DWORD_PTR result = 0;
    SendMessageTimeoutW(d.progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &result);

    d.raised = (GetWindowLongPtrW(d.progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
    if (d.raised) {
        d.def_view = FindWindowExW(d.progman, nullptr, L"SHELLDLL_DefView", nullptr);
        d.worker = FindWindowExW(d.progman, nullptr, L"WorkerW", nullptr);
    } else {
        EnumWindows(find_legacy_desktop, reinterpret_cast<LPARAM>(&d));
    }
    return d;
}

void ensure_surface_class() {
    static std::once_flag once;
    std::call_once(once, [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kSurfaceClass;
        RegisterClassW(&wc);
    });
}

bool is_video_ext(const std::filesystem::path& path) {
    auto ext = path.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return ext == L".mp4" || ext == L".webm";
}

bool is_webp_ext(const std::filesystem::path& path) {
    auto ext = path.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return ext == L".webp";
}

struct WebpFrameMeta {
    UINT left = 0;
    UINT top = 0;
    UINT duration_ms = 0;
    bool dispose_bg = false;
    bool no_blend = false;
};

struct WebpAnimMeta {
    UINT canvas_w = 0;
    UINT canvas_h = 0;
    std::vector<WebpFrameMeta> frames;
};

UINT read_u24_le(const std::uint8_t* p) {
    return static_cast<UINT>(p[0]) | (static_cast<UINT>(p[1]) << 8) | (static_cast<UINT>(p[2]) << 16);
}

UINT read_u32_le(const std::uint8_t* p) {
    return static_cast<UINT>(p[0]) | (static_cast<UINT>(p[1]) << 8) | (static_cast<UINT>(p[2]) << 16) |
           (static_cast<UINT>(p[3]) << 24);
}

WebpAnimMeta parse_webp_meta(const std::filesystem::path& path) {
    WebpAnimMeta meta;
    std::ifstream in(path, std::ios::binary);
    if (!in) return meta;
    std::uint8_t riff[12]{};
    if (!in.read(reinterpret_cast<char*>(riff), sizeof(riff))) return meta;
    if (std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WEBP", 4) != 0) return meta;

    while (in.good()) {
        std::uint8_t hdr[8]{};
        if (!in.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) break;
        const UINT chunk_size = read_u32_le(hdr + 4);
        const std::streamoff padded = static_cast<std::streamoff>(chunk_size) + (chunk_size & 1u);

        if (std::memcmp(hdr, "VP8X", 4) == 0 && chunk_size >= 10) {
            std::uint8_t body[10]{};
            if (!in.read(reinterpret_cast<char*>(body), sizeof(body))) break;
            meta.canvas_w = 1 + read_u24_le(body + 4);
            meta.canvas_h = 1 + read_u24_le(body + 7);
            if (padded > 10) in.seekg(padded - 10, std::ios::cur);
        } else if (std::memcmp(hdr, "ANMF", 4) == 0 && chunk_size >= 16) {
            std::uint8_t body[16]{};
            if (!in.read(reinterpret_cast<char*>(body), sizeof(body))) break;
            WebpFrameMeta f;
            f.left = read_u24_le(body + 0) * 2;
            f.top = read_u24_le(body + 3) * 2;
            f.duration_ms = read_u24_le(body + 12);
            f.dispose_bg = (body[15] & 0x01u) != 0;
            f.no_blend = (body[15] & 0x02u) != 0;
            meta.frames.push_back(f);
            if (padded > 16) in.seekg(padded - 16, std::ios::cur);
        } else {
            in.seekg(padded, std::ios::cur);
        }
    }
    return meta;
}

// path::string() throws for names outside the ANSI code page; the log takes UTF-8.
std::string utf8_name(const std::filesystem::path& path) {
    const auto text = path.filename().u8string();
    return std::string(text.begin(), text.end());
}

// The centred part of the media that has the screen's shape. The back buffer is made this size and
// DXGI stretches it to the window, so the picture fills the screen without distortion.
core::Crop cover_crop(UINT media_w, UINT media_h, UINT screen_w, UINT screen_h) {
    core::Crop crop{0, 0, media_w, media_h};
    if (!screen_w || !screen_h) return crop;
    const auto wide_side = static_cast<unsigned long long>(media_w) * screen_h;
    const auto tall_side = static_cast<unsigned long long>(media_h) * screen_w;
    if (wide_side > tall_side)
        crop.width = std::clamp<UINT>(static_cast<UINT>((tall_side + screen_h / 2) / screen_h), 1, media_w);
    else if (tall_side > wide_side)
        crop.height = std::clamp<UINT>(static_cast<UINT>((wide_side + screen_w / 2) / screen_w), 1, media_h);
    crop.x = (media_w - crop.width) / 2;
    crop.y = (media_h - crop.height) / 2;
    return crop;
}

UINT metadata_uint(IWICMetadataQueryReader* meta, const wchar_t* name, UINT fallback) {
    if (!meta) return fallback;
    PROPVARIANT prop;
    PropVariantInit(&prop);
    UINT value = fallback;
    if (SUCCEEDED(meta->GetMetadataByName(name, &prop))) {
        if (prop.vt == VT_UI1) value = prop.bVal;
        else if (prop.vt == VT_UI2) value = prop.uiVal;
    }
    PropVariantClear(&prop);
    return value;
}

void pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct MfSession {
    HRESULT hr = core::start_media_foundation();
    ~MfSession() {
        if (SUCCEEDED(hr)) MFShutdown();
    }
    bool ok() const { return SUCCEEDED(hr); }
};

struct VideoReader {
    ComPtr<IMFSourceReader> reader;
    UINT32 coded_width = 0;
    UINT32 coded_height = 0;
    UINT32 crop_x = 0;
    UINT32 crop_y = 0;
    UINT32 crop_w = 0;
    UINT32 crop_h = 0;
    UINT32 rotation = 0;
    UINT32 width = 0;
    UINT32 height = 0;
    LONG stride = 0;
    bool dxgi_enabled = false;
};

bool read_video_metrics(IMFSourceReader* reader, VideoReader& out) {
    ComPtr<IMFMediaType> actual;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual))) return false;
    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) return false;

    LONG stride = static_cast<LONG>(w * 4);
    UINT32 raw_stride = 0;
    if (SUCCEEDED(actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
        stride = static_cast<LONG>(raw_stride);
    }

    UINT32 cx = 0, cy = 0, cw = w, ch = h;
    MFVideoArea aperture{};
    UINT32 blob_size = 0;
    const bool has_aperture =
        (SUCCEEDED(actual->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&aperture),
                                   sizeof(aperture), &blob_size)) &&
         blob_size == sizeof(aperture)) ||
        (SUCCEEDED(actual->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&aperture),
                                   sizeof(aperture), &blob_size)) &&
         blob_size == sizeof(aperture));
    if (has_aperture && aperture.OffsetX.value >= 0 && aperture.OffsetY.value >= 0 &&
        aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        const auto ax = static_cast<UINT32>(aperture.OffsetX.value);
        const auto ay = static_cast<UINT32>(aperture.OffsetY.value);
        const auto aw = static_cast<UINT32>(aperture.Area.cx);
        const auto ah = static_cast<UINT32>(aperture.Area.cy);
        if (ax < w && ay < h && aw <= w - ax && ah <= h - ay) {
            cx = ax;
            cy = ay;
            cw = aw;
            ch = ah;
        }
    }

    UINT32 rotation = 0;
    if (FAILED(actual->GetUINT32(MF_MT_VIDEO_ROTATION, &rotation))) {
        ComPtr<IMFMediaType> native;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) {
            native->GetUINT32(MF_MT_VIDEO_ROTATION, &rotation);
        }
    }
    if (rotation != 90 && rotation != 180 && rotation != 270) rotation = 0;

    out.coded_width = w;
    out.coded_height = h;
    out.crop_x = cx;
    out.crop_y = cy;
    out.crop_w = cw;
    out.crop_h = ch;
    out.rotation = rotation;
    out.width = (rotation == 90 || rotation == 270) ? ch : cw;
    out.height = (rotation == 90 || rotation == 270) ? cw : ch;
    out.stride = stride;
    return true;
}

// Narrows the video to `part`, which is in the picture's upright coordinates. The crop is in unrotated ones.
void crop_to_part(VideoReader& vr, const core::Crop& part) {
    core::Crop crop = part;
    if (vr.rotation == 90) crop = {vr.crop_w - part.y - part.height, part.x, part.height, part.width};
    else if (vr.rotation == 180)
        crop = {vr.crop_w - part.x - part.width, vr.crop_h - part.y - part.height, part.width, part.height};
    else if (vr.rotation == 270) crop = {part.y, vr.crop_h - part.x - part.width, part.height, part.width};
    vr.crop_x += crop.x;
    vr.crop_y += crop.y;
    vr.crop_w = crop.width;
    vr.crop_h = crop.height;
    vr.width = part.width;
    vr.height = part.height;
}

// Some files store extra rows or columns around the picture. The video processor turns those into black
// bars and does not report them, so ask it for the size of the picture alone, in square pixels.
void ask_for_picture_size(IMFSourceReader* reader, IMFMediaType* type) {
    ComPtr<IMFMediaType> native;
    if (FAILED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) return;
    UINT32 w = 0, h = 0;
    MFVideoArea picture{};
    UINT32 blob_size = 0;
    if (FAILED(MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &w, &h)) ||
        FAILED(native->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&picture), sizeof(picture),
                               &blob_size)) ||
        blob_size != sizeof(picture) || picture.Area.cx <= 0 || picture.Area.cy <= 0) return;
    const auto picture_w = static_cast<UINT32>(picture.Area.cx);
    const auto picture_h = static_cast<UINT32>(picture.Area.cy);
    if (picture_w >= w && picture_h >= h) return;
    UINT32 across = 1, down = 1;
    if (FAILED(MFGetAttributeRatio(native.Get(), MF_MT_PIXEL_ASPECT_RATIO, &across, &down)) || !across || !down)
        across = down = 1;
    const auto square_w = static_cast<unsigned long long>(picture_w) * across / down / 2 * 2;
    if (square_w == 0 || square_w > 16384) return;
    MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(square_w), picture_h);
    MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
}

bool open_video_reader(const std::filesystem::path& path, IMFDXGIDeviceManager* dxgi_mgr, VideoReader& out) {
    out = {};
    const auto try_open = [&](bool use_dxgi) -> bool {
        ComPtr<IMFAttributes> attrs;
        if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
        if (use_dxgi && dxgi_mgr) {
            if (FAILED(attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgi_mgr))) return false;
            if (FAILED(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE))) return false;
        } else {
            if (FAILED(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE))) return false;
        }

        ComPtr<IMFSourceReader> reader;
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader))) return false;
        // Disable all audio streams at the source reader level.
        if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE))) return false;
        if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) return false;

        ComPtr<IMFMediaType> type;
        if (FAILED(MFCreateMediaType(&type))) return false;
        if (FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video))) return false;
        if (use_dxgi && dxgi_mgr) ask_for_picture_size(reader.Get(), type.Get());
        if (FAILED(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32)) ||
            FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type.Get()))) {
            if (FAILED(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32))) return false;
            if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type.Get())))
                return false;
        }

        if (!read_video_metrics(reader.Get(), out)) return false;
        out.reader = std::move(reader);
        out.dxgi_enabled = use_dxgi && dxgi_mgr != nullptr;
        return true;
    };

    if (dxgi_mgr && try_open(true)) return true;
    return try_open(false);
}

// The start of a video, decoded ahead so that the next round follows the last frame without a wait.
struct VideoStart {
    VideoReader video;
    ComPtr<IMFSample> sample;  // empty when the video could not be opened or read
    LONGLONG time = 0;
};

// How long before its end a video is opened again.
constexpr LONGLONG kPrepareAhead = 15'000'000;  // 1.5 seconds, in units of 100 ns

VideoStart open_video_start(const std::filesystem::path& path, IMFDXGIDeviceManager* dxgi_mgr) {
    const core::wic::ComScope com(COINIT_MULTITHREADED);
    VideoStart start;
    if (!open_video_reader(path, dxgi_mgr, start.video)) return {};
    while (!start.sample) {
        DWORD flags = 0;
        if (FAILED(start.video.reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &start.time,
                                                  &start.sample)) ||
            (flags & MF_SOURCE_READERF_ENDOFSTREAM)) return {};
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) &&
            !read_video_metrics(start.video.reader.Get(), start.video)) return {};
    }
    return start;
}

LONGLONG video_length(IMFSourceReader* reader) {
    PROPVARIANT value;
    PropVariantInit(&value);
    LONGLONG length = 0;
    if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION,
                                                   &value)) &&
        value.vt == VT_UI8) length = static_cast<LONGLONG>(value.uhVal.QuadPart);
    PropVariantClear(&value);
    return length;
}

bool same_format(const VideoReader& a, const VideoReader& b) {
    return a.coded_width == b.coded_width && a.coded_height == b.coded_height && a.crop_x == b.crop_x &&
           a.crop_y == b.crop_y && a.crop_w == b.crop_w && a.crop_h == b.crop_h && a.rotation == b.rotation &&
           a.stride == b.stride;
}

bool upload_sample_to_backbuffer(IMFSample* sample, const VideoReader& vr, ID3D11DeviceContext* context,
                                 ID3D11Texture2D* back_buffer, std::vector<BYTE>& scratch) {
    ComPtr<IMFMediaBuffer> buf;
    DWORD buf_count = 0;
    if (SUCCEEDED(sample->GetBufferCount(&buf_count)) && buf_count == 1) {
        sample->GetBufferByIndex(0, &buf);
    }
    if (!buf) {
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return false;
    }

    // Fast path: hardware-decoded D3D11 texture copy on GPU (unrotated only).
    if (vr.rotation == 0) {
        ComPtr<IMFDXGIBuffer> dxgi_buf;
        if (SUCCEEDED(buf.As(&dxgi_buf))) {
            ComPtr<ID3D11Texture2D> src_tex;
            UINT subresource = 0;
            if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&src_tex))) &&
                SUCCEEDED(dxgi_buf->GetSubresourceIndex(&subresource))) {
                D3D11_TEXTURE2D_DESC src_desc{};
                src_tex->GetDesc(&src_desc);
                if (src_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                    src_desc.Width >= vr.crop_x + vr.crop_w && src_desc.Height >= vr.crop_y + vr.crop_h) {
                    const D3D11_BOX box{vr.crop_x, vr.crop_y, 0, vr.crop_x + vr.crop_w, vr.crop_y + vr.crop_h, 1};
                    context->CopySubresourceRegion(back_buffer, 0, 0, 0, 0, src_tex.Get(), subresource, &box);
                    return true;
                }
            }
        }
    }

    // Fallback: lock CPU buffer and upload via UpdateSubresource (handles crop, negative stride, and rotation).
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) return false;
    struct BufferUnlock {
        IMFMediaBuffer* target;
        ~BufferUnlock() { target->Unlock(); }
    } unlock_guard{buf.Get()};

    const std::size_t coded_row_bytes = static_cast<std::size_t>(vr.coded_width) * 4;
    const std::size_t abs_stride = vr.stride < 0
                                       ? static_cast<std::size_t>(-static_cast<std::int64_t>(vr.stride))
                                       : static_cast<std::size_t>(vr.stride);
    if (abs_stride < coded_row_bytes || abs_stride > static_cast<std::size_t>(len) / vr.coded_height) {
        return false;
    }

    const auto src_row_ptr = [&](UINT32 sy) -> const BYTE* {
        return (vr.stride >= 0) ? (data + sy * abs_stride)
                                : (data + (vr.coded_height - 1 - sy) * abs_stride);
    };

    if (vr.rotation == 0 && vr.stride >= 0 && vr.crop_x == 0 && vr.crop_y == 0 &&
        vr.crop_w == vr.coded_width && vr.crop_h == vr.coded_height) {
        const D3D11_BOX box{0, 0, 0, vr.width, vr.height, 1};
        context->UpdateSubresource(back_buffer, 0, &box, data, static_cast<UINT>(abs_stride), 0);
        return true;
    }

    const std::size_t dst_row_bytes = static_cast<std::size_t>(vr.width) * 4;
    scratch.resize(dst_row_bytes * vr.height);
    if (vr.rotation == 0) {
        for (UINT32 y = 0; y < vr.crop_h; ++y) {
            const BYTE* src = src_row_ptr(vr.crop_y + y) + static_cast<std::size_t>(vr.crop_x) * 4;
            std::memcpy(scratch.data() + y * dst_row_bytes, src, dst_row_bytes);
        }
    } else {
        auto* dst_px = reinterpret_cast<std::uint32_t*>(scratch.data());
        for (UINT32 dy = 0; dy < vr.height; ++dy) {
            std::uint32_t* dst_row = dst_px + static_cast<std::size_t>(dy) * vr.width;
            for (UINT32 dx = 0; dx < vr.width; ++dx) {
                UINT32 sx = 0, sy = 0;
                if (vr.rotation == 90) {          // 90 deg CCW
                    sx = vr.crop_w - 1 - dy;
                    sy = dx;
                } else if (vr.rotation == 180) {  // 180 deg
                    sx = vr.crop_w - 1 - dx;
                    sy = vr.crop_h - 1 - dy;
                } else {                          // 270 deg CCW (90 deg CW)
                    sx = dy;
                    sy = vr.crop_h - 1 - dx;
                }
                const auto* src_row = reinterpret_cast<const std::uint32_t*>(
                    src_row_ptr(vr.crop_y + sy) + static_cast<std::size_t>(vr.crop_x) * 4);
                dst_row[dx] = src_row[sx];
            }
        }
    }
    const D3D11_BOX box{0, 0, 0, vr.width, vr.height, 1};
    context->UpdateSubresource(back_buffer, 0, &box, scratch.data(), static_cast<UINT>(dst_row_bytes), 0);
    return true;
}

}  // namespace

struct Animator::Player {
    enum class RunOutcome { stopped, device_lost };

    struct Surface {
        std::wstring id;
        core::ScreenRect rect;
        HWND hwnd = nullptr;
        ComPtr<IDXGISwapChain1> chain;
    };

    std::vector<Assignment> screens;  // as started; not changed afterwards
    std::filesystem::path media;
    std::vector<Surface> surfaces;  // used by the player's own thread only
    HWND progman = nullptr;
    std::mutex lock;
    std::vector<std::wstring> leaving;  // monitors that something else has taken over
    HANDLE wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool stopping = false;
    bool paused = false;
    std::atomic<bool> alive{true};
    std::promise<bool> init_promise;
    bool init_signaled = false;
    std::thread thread;

    ~Player() {
        if (wake_event) CloseHandle(wake_event);
    }

    void signal_init(bool ok) {
        if (!init_signaled) {
            init_signaled = true;
            init_promise.set_value(ok);
        }
    }

    void wake() const {
        if (wake_event) SetEvent(wake_event);
    }

    void request_stop() {
        {
            std::lock_guard guard(lock);
            stopping = true;
        }
        wake();
    }

    void leave(const std::vector<std::wstring>& ids) {
        {
            std::lock_guard guard(lock);
            leaving.insert(leaving.end(), ids.begin(), ids.end());
        }
        wake();
    }

    // Takes the picture off the monitors it has to leave. The caller then lays it out again.
    void remove_leaving() {
        std::vector<std::wstring> ids;
        {
            std::lock_guard guard(lock);
            ids.swap(leaving);
        }
        if (ids.empty()) return;
        for (auto& surface : surfaces) {
            if (std::find(ids.begin(), ids.end(), surface.id) == ids.end()) continue;
            surface.chain.Reset();
            DestroyWindow(surface.hwnd);
            surface.hwnd = nullptr;
        }
        std::erase_if(surfaces, [](const Surface& surface) { return !surface.hwnd; });
        redraw_desktop();
    }

    void redraw_desktop() const {
        if (progman) RedrawWindow(progman, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    // The part of the picture each surface shows: its slice while the picture is on all the monitors it
    // started on, and otherwise the middle of the whole picture.
    std::vector<core::Crop> parts_of(UINT width, UINT height) const {
        if (surfaces.size() > 1 && surfaces.size() == screens.size()) {
            std::vector<core::ScreenRect> rects;
            for (const auto& surface : surfaces) rects.push_back(surface.rect);
            auto parts = core::panoramic_crops({width, height}, rects, screens.front().gap);
            if (parts.size() == surfaces.size()) return parts;
        }
        std::vector<core::Crop> parts;
        for (const auto& surface : surfaces)
            parts.push_back(cover_crop(width, height, surface.rect.width, surface.rect.height));
        return parts;
    }

    HRESULT size_surfaces(const std::vector<core::Crop>& parts) {
        for (std::size_t i = 0; i < surfaces.size(); ++i) {
            const HRESULT hr =
                surfaces[i].chain->ResizeBuffers(0, parts[i].width, parts[i].height, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    // Shows the frame just drawn on every surface together. Waiting for each screen's refresh in turn would
    // hold a 60 fps video back, so several surfaces do not wait; the frame times already set the pace.
    HRESULT present() {
        const UINT interval = surfaces.size() > 1 ? 0 : 1;
        bool visible = false;
        for (auto& surface : surfaces) {
            const HRESULT hr = surface.chain->Present(interval, 0);
            if (FAILED(hr)) return hr;
            if (hr != DXGI_STATUS_OCCLUDED) visible = true;
        }
        return visible ? S_OK : DXGI_STATUS_OCCLUDED;
    }

    void set_paused(bool value) {
        {
            std::lock_guard guard(lock);
            if (paused == value) return;
            paused = value;
        }
        wake();
    }

    bool wait_if_paused() {
        std::unique_lock guard(lock);
        while (paused && !stopping && leaving.empty()) {
            guard.unlock();
            pump_messages();
            if (wake_event) {
                MsgWaitForMultipleObjectsEx(1, &wake_event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            } else {
                Sleep(200);
            }
            pump_messages();
            guard.lock();
        }
        return !stopping;
    }

    bool sleep_until_or_interrupt(Clock::time_point target) {
        std::unique_lock guard(lock);
        while (!stopping && !paused && leaving.empty()) {
            const auto now = Clock::now();
            if (now >= target) return true;
            const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
            const DWORD wait_ms = static_cast<DWORD>(std::clamp<long long>(left_ms, 1, 60000));
            guard.unlock();
            pump_messages();
            if (wake_event) {
                MsgWaitForMultipleObjectsEx(1, &wake_event, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            } else {
                Sleep(std::min<DWORD>(wait_ms, 25));
            }
            pump_messages();
            guard.lock();
        }
        return false;
    }

    static bool is_device_lost(HRESULT hr) {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
    }

    RunOutcome run_video(ID3D11DeviceContext* context, IMFDXGIDeviceManager* dxgi_mgr) {
        std::vector<BYTE> scratch;
        bool first_iteration = true;
        LONGLONG resume_at = 0;  // where a pause stopped the video

        for (;;) {
            if (!first_iteration && !wait_if_paused()) return RunOutcome::stopped;
            remove_leaving();

            VideoReader vr;
            if (!open_video_reader(media, dxgi_mgr, vr)) {
                wlog::warn("Animator: cannot open video " + utf8_name(media));
                return RunOutcome::stopped;
            }
            // What each surface copies out of a frame. These hold no reader, so that a pause frees it.
            std::vector<VideoReader> views;
            const auto lay_out = [&] {
                const auto parts = parts_of(vr.width, vr.height);
                VideoReader view = vr;
                view.reader.Reset();
                views.assign(parts.size(), view);
                for (std::size_t i = 0; i < parts.size(); ++i) crop_to_part(views[i], parts[i]);
                return size_surfaces(parts);
            };
            const HRESULT init_resize_hr = lay_out();
            if (FAILED(init_resize_hr)) {
                wlog::warn("Animator: cannot size the surface for " + utf8_name(media));
                return is_device_lost(init_resize_hr) ? RunOutcome::device_lost : RunOutcome::stopped;
            }
            first_iteration = false;

            if (resume_at > 0) {
                PROPVARIANT pos;
                PropVariantInit(&pos);
                pos.vt = VT_I8;
                pos.hVal.QuadPart = resume_at;
                vr.reader->SetCurrentPosition(GUID_NULL, pos);  // if refused, it plays from the start
                PropVariantClear(&pos);
                resume_at = 0;
            }

            auto base_wall = Clock::now();
            LONGLONG base_ts = -1;
            LONGLONG last_ts = 0;
            LONGLONG last_duration = 0;
            bool need_reopen = false;
            bool presented = false;
            bool joining = false;     // the next frame starts another round
            bool join_logged = false;
            const LONGLONG length = video_length(vr.reader.Get());
            std::future<VideoStart> next;  // the next round, opened shortly before this one ends
            std::future<void> closing;     // closing a decoder takes time, so it does not hold up a frame

            while (!need_reopen) {
                {
                    std::lock_guard guard(lock);
                    if (stopping) return RunOutcome::stopped;
                    if ((paused || !leaving.empty()) && presented) {
                        // Release the decoder while paused so GPU/CPU video resources drop to zero.
                        resume_at = last_ts;
                        need_reopen = true;
                        break;
                    }
                }
                pump_messages();

                DWORD flags = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> sample;
                const HRESULT hr = vr.reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts,
                                                         &sample);
                if (FAILED(hr)) {
                    wlog::warn("Animator: ReadSample failed");
                    return is_device_lost(hr) ? RunOutcome::device_lost : RunOutcome::stopped;
                }
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    if (!read_video_metrics(vr.reader.Get(), vr)) {
                        wlog::warn("Animator: cannot refresh video format for " + utf8_name(media));
                        return RunOutcome::stopped;
                    }
                    const HRESULT resize_hr = lay_out();
                    if (FAILED(resize_hr)) {
                        wlog::warn("Animator: cannot resize the surface for " + utf8_name(media));
                        return is_device_lost(resize_hr) ? RunOutcome::device_lost : RunOutcome::stopped;
                    }
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                    if (!presented) {
                        wlog::warn("Animator: no playable video frames in " + utf8_name(media));
                        return RunOutcome::stopped;
                    }
                    // The next round starts when the last frame has had its time, or now if that frame was not seen.
                    if (base_ts < 0) base_wall = Clock::now();
                    else base_wall += std::chrono::microseconds((last_ts - base_ts + last_duration) / 10);
                    base_ts = -1;
                    joining = true;
                    VideoStart start;
                    if (next.valid()) start = next.get();
                    if (!start.sample) {
                        PROPVARIANT pos;
                        PropVariantInit(&pos);
                        pos.vt = VT_I8;
                        pos.hVal.QuadPart = 0;
                        const HRESULT seek_hr = vr.reader->SetCurrentPosition(GUID_NULL, pos);
                        PropVariantClear(&pos);
                        if (FAILED(seek_hr)) {
                            need_reopen = true;
                            break;
                        }
                        continue;
                    }
                    closing = std::async(std::launch::async, [old = std::move(vr.reader)]() mutable { old.Reset(); });
                    const bool same = same_format(vr, start.video);
                    vr = std::move(start.video);
                    sample = std::move(start.sample);
                    ts = start.time;
                    if (!same) {
                        const HRESULT resize_hr = lay_out();
                        if (FAILED(resize_hr)) {
                            wlog::warn("Animator: cannot resize the surface for " + utf8_name(media));
                            return is_device_lost(resize_hr) ? RunOutcome::device_lost : RunOutcome::stopped;
                        }
                    }
                }
                if (!sample) continue;
                LONGLONG duration = 0;
                if (SUCCEEDED(sample->GetSampleDuration(&duration)) && duration > 0) last_duration = duration;
                else if (base_ts >= 0 && ts > last_ts) last_duration = ts - last_ts;
                last_ts = ts;
                if (!next.valid() && length > 0 && ts >= length - kPrepareAhead) {
                    next = std::async(std::launch::async, [path = media, mgr = ComPtr<IMFDXGIDeviceManager>(dxgi_mgr)] {
                        return open_video_start(path, mgr.Get());
                    });
                }

                if (base_ts < 0) {
                    base_ts = ts;
                    if (!joining) base_wall = Clock::now();
                }
                if (joining && !join_logged) {
                    // Above zero, the next round was ready too late.
                    const auto late = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - base_wall);
                    wlog::info("Animator: " + utf8_name(media) + " starts again, " +
                               std::to_string(std::max<long long>(0, late.count())) + " ms late");
                    join_logged = true;
                }
                joining = false;
                if (presented) {
                    const auto offset = std::chrono::microseconds((ts - base_ts) / 10);
                    if (Clock::now() - (base_wall + offset) > std::chrono::milliseconds(500)) {
                        // This PC cannot keep up, or was busy: carry on from here instead of rushing to catch up.
                        base_ts = ts;
                        base_wall = Clock::now();
                    } else if (!sleep_until_or_interrupt(base_wall + offset)) {
                        resume_at = ts;
                        need_reopen = true;
                        break;
                    }
                }

                for (std::size_t i = 0; i < surfaces.size(); ++i) {
                    ComPtr<ID3D11Texture2D> back_buffer;
                    if (FAILED(surfaces[i].chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
                        wlog::warn("Animator: cannot acquire video surface");
                        return RunOutcome::stopped;
                    }
                    if (!upload_sample_to_backbuffer(sample.Get(), views[i], context, back_buffer.Get(), scratch)) {
                        wlog::warn("Animator: cannot upload video frame");
                        return RunOutcome::stopped;
                    }
                }
                const HRESULT present_hr = present();
                if (FAILED(present_hr)) {
                    wlog::warn("Animator: video presentation failed");
                    return is_device_lost(present_hr) ? RunOutcome::device_lost : RunOutcome::stopped;
                }
                presented = true;
                signal_init(true);
                if (present_hr == DXGI_STATUS_OCCLUDED) {
                    base_ts = -1;
                    if (!sleep_until_or_interrupt(Clock::now() + std::chrono::milliseconds(500))) {
                        need_reopen = true;
                        break;
                    }
                }
            }
            // vr goes out of scope here, releasing the IMFSourceReader while paused.
        }
    }

    RunOutcome run_wic_animation(ID3D11DeviceContext* context) {
        const core::wic::ComScope com;
        if (!com.usable()) return RunOutcome::stopped;

        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
            return RunOutcome::stopped;

        const bool is_webp = is_webp_ext(media);
        const WebpAnimMeta webp = is_webp ? parse_webp_meta(media) : WebpAnimMeta{};
        bool first_iteration = true;

        for (;;) {
            if (!first_iteration && !wait_if_paused()) return RunOutcome::stopped;
            remove_leaving();

            ComPtr<IWICBitmapDecoder> decoder;
            if (FAILED(factory->CreateDecoderFromFilename(media.c_str(), nullptr, GENERIC_READ,
                                                          WICDecodeMetadataCacheOnDemand, &decoder))) {
                wlog::warn("Animator: cannot open animated image " + utf8_name(media));
                return RunOutcome::stopped;
            }
            UINT frame_count = 0;
            if (FAILED(decoder->GetFrameCount(&frame_count)) || frame_count == 0) return RunOutcome::stopped;

            // The picture's full size: WebP VP8X or GIF logical screen; otherwise the first frame's size.
            UINT media_w = is_webp ? webp.canvas_w : 0;
            UINT media_h = is_webp ? webp.canvas_h : 0;
            if (!media_w || !media_h) {
                ComPtr<IWICMetadataQueryReader> global;
                if (SUCCEEDED(decoder->GetMetadataQueryReader(&global))) {
                    media_w = metadata_uint(global.Get(), L"/logscrdesc/Width", 0);
                    media_h = metadata_uint(global.Get(), L"/logscrdesc/Height", 0);
                }
            }
            if (!media_w || !media_h) {
                ComPtr<IWICBitmapFrameDecode> first;
                if (FAILED(decoder->GetFrame(0, &first)) || FAILED(first->GetSize(&media_w, &media_h)))
                    return RunOutcome::stopped;
            }
            if (!media_w || !media_h) return RunOutcome::stopped;
            const auto parts = parts_of(media_w, media_h);
            // The whole picture is composed in memory, so its full size is limited, not only the crop.
            if (media_w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || media_h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                FAILED(size_surfaces(parts))) {
                wlog::warn("Animator: cannot size the surface for " + utf8_name(media));
                return RunOutcome::stopped;
            }
            first_iteration = false;

            constexpr std::uint32_t black = 0xFF000000u;
            std::vector<std::uint32_t> canvas(static_cast<std::size_t>(media_w) * media_h, black);
            std::vector<std::uint32_t> before;
            std::vector<std::uint32_t> pixels;

            bool need_reopen = false;
            bool presented = false;
            std::optional<Clock::time_point> next_frame_time;
            while (!need_reopen) {
                bool decoded_this_loop = false;
                std::fill(canvas.begin(), canvas.end(), black);  // each loop starts from an empty picture
                for (UINT i = 0; i < frame_count; ++i) {
                    {
                        std::lock_guard guard(lock);
                        if (stopping) return RunOutcome::stopped;
                        if ((paused || !leaving.empty()) && presented) {
                            need_reopen = true;
                            break;
                        }
                    }
                    pump_messages();

                    ComPtr<IWICBitmapFrameDecode> frame;
                    if (FAILED(decoder->GetFrame(i, &frame))) continue;

                    UINT delay_ms = 100;
                    UINT left = 0;
                    UINT top = 0;
                    UINT disposal = 0;
                    bool no_blend = false;
                    if (is_webp && i < webp.frames.size()) {
                        const auto& fm = webp.frames[i];
                        delay_ms = std::max<UINT>(20, fm.duration_ms ? fm.duration_ms : 100);
                        left = fm.left;
                        top = fm.top;
                        disposal = fm.dispose_bg ? 2u : 0u;
                        no_blend = fm.no_blend;
                    } else {
                        ComPtr<IWICMetadataQueryReader> meta;
                        if (FAILED(frame->GetMetadataQueryReader(&meta))) meta.Reset();
                        delay_ms = std::max<UINT>(20, metadata_uint(meta.Get(), L"/grctlext/Delay", 10) * 10);
                        left = metadata_uint(meta.Get(), L"/imgdesc/Left", 0);
                        top = metadata_uint(meta.Get(), L"/imgdesc/Top", 0);
                        disposal = metadata_uint(meta.Get(), L"/grctlext/Disposal", 0);
                    }

                    ComPtr<IWICFormatConverter> converter;
                    if (FAILED(factory->CreateFormatConverter(&converter))) continue;
                    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                                     WICBitmapPaletteTypeCustom)))
                        continue;

                    UINT fw = 0, fh = 0;
                    if (FAILED(converter->GetSize(&fw, &fh)) || left >= media_w || top >= media_h) continue;
                    const UINT copy_w = std::min(fw, media_w - left);
                    const UINT copy_h = std::min(fh, media_h - top);
                    if (!copy_w || !copy_h) continue;
                    pixels.resize(static_cast<std::size_t>(copy_w) * copy_h);
                    const WICRect src_rect{0, 0, static_cast<INT>(copy_w), static_cast<INT>(copy_h)};
                    if (FAILED(converter->CopyPixels(&src_rect, copy_w * 4, static_cast<UINT>(pixels.size() * 4),
                                                     reinterpret_cast<BYTE*>(pixels.data()))))
                        continue;

                    if (disposal == 3) before = canvas;
                    const std::size_t origin = static_cast<std::size_t>(top) * media_w + left;
                    for (UINT y = 0; y < copy_h; ++y) {
                        std::uint32_t* dst = canvas.data() + origin + static_cast<std::size_t>(y) * media_w;
                        const std::uint32_t* src = pixels.data() + static_cast<std::size_t>(y) * copy_w;
                        for (UINT x = 0; x < copy_w; ++x) {
                            if (no_blend) {
                                dst[x] = black | (src[x] & 0x00FFFFFFu);
                                continue;
                            }
                            const std::uint32_t alpha = src[x] >> 24;
                            if (alpha == 255) {
                                dst[x] = src[x];
                            } else if (alpha) {  // premultiplied "over" onto the opaque canvas
                                const std::uint32_t keep = 255 - alpha;
                                const std::uint32_t rb = (((dst[x] & 0x00FF00FFu) * keep) >> 8) & 0x00FF00FFu;
                                const std::uint32_t g = (((dst[x] & 0x0000FF00u) * keep) >> 8) & 0x0000FF00u;
                                dst[x] = black | ((src[x] & 0x00FFFFFFu) + (rb | g));
                            }
                        }
                    }

                    for (std::size_t n = 0; n < surfaces.size(); ++n) {
                        ComPtr<ID3D11Texture2D> back_buffer;
                        if (FAILED(surfaces[n].chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
                            wlog::warn("Animator: cannot acquire image surface");
                            return RunOutcome::stopped;
                        }
                        const std::uint32_t* visible =
                            canvas.data() + static_cast<std::size_t>(parts[n].y) * media_w + parts[n].x;
                        context->UpdateSubresource(back_buffer.Get(), 0, nullptr, visible, media_w * 4, 0);
                    }
                    const HRESULT present_hr = present();
                    if (FAILED(present_hr)) {
                        wlog::warn("Animator: image presentation failed");
                        return is_device_lost(present_hr) ? RunOutcome::device_lost : RunOutcome::stopped;
                    }
                    presented = true;
                    decoded_this_loop = true;
                    signal_init(true);
                    if (present_hr == DXGI_STATUS_OCCLUDED) {
                        next_frame_time.reset();
                        if (!sleep_until_or_interrupt(Clock::now() + std::chrono::milliseconds(500))) {
                            need_reopen = true;
                            break;
                        }
                        continue;
                    }

                    // GIF disposal: 2 clears the frame's area, 3 restores what was there before it.
                    if (disposal == 2) {
                        for (UINT y = 0; y < copy_h; ++y)
                            std::fill_n(canvas.data() + origin + static_cast<std::size_t>(y) * media_w, copy_w,
                                        black);
                    } else if (disposal == 3) {
                        canvas = before;
                    }

                    const auto now = Clock::now();
                    const auto step = std::chrono::milliseconds(delay_ms);
                    if (!next_frame_time || *next_frame_time + step < now) {
                        next_frame_time = now + step;
                    } else {
                        *next_frame_time += step;
                    }
                    if (!sleep_until_or_interrupt(*next_frame_time)) {
                        need_reopen = true;
                        break;
                    }
                }
                if (!need_reopen && !decoded_this_loop) {
                    wlog::warn("Animator: no playable animation frames in " + utf8_name(media));
                    return RunOutcome::stopped;
                }
            }
        }
    }

    void thread_main() {
        struct InitGuard {
            Player* self;
            ~InitGuard() {
                self->signal_init(false);
                self->alive.store(false, std::memory_order_release);
            }
        } guard{this};

        const core::wic::ComScope com(COINIT_MULTITHREADED);
        ensure_surface_class();

        const DesktopHost desktop = find_desktop();
        HWND parent = desktop.raised ? desktop.progman : desktop.worker;
        if (!parent) {
            wlog::warn("Animator: desktop host window not found");
            return;
        }

        struct SurfaceGuard {
            Player* self;
            ~SurfaceGuard() {
                for (auto& surface : self->surfaces) {
                    surface.chain.Reset();
                    DestroyWindow(surface.hwnd);
                }
                self->surfaces.clear();
                self->redraw_desktop();
            }
        } surface_guard{this};
        progman = desktop.progman;
        for (const auto& screen : screens) {
            const auto& rect = screen.rect;
            POINT corners[2] = {
                {rect.x, rect.y},
                {rect.x + static_cast<int>(rect.width), rect.y + static_cast<int>(rect.height)},
            };
            SetLastError(0);
            if (!MapWindowPoints(HWND_DESKTOP, parent, corners, 2) && GetLastError() != 0) {
                wlog::warn("Animator: MapWindowPoints failed");
                return;
            }
            HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE, kSurfaceClass, L"", WS_CHILD | WS_DISABLED,
                                        corners[0].x, corners[0].y, corners[1].x - corners[0].x,
                                        corners[1].y - corners[0].y, parent, nullptr, GetModuleHandleW(nullptr),
                                        nullptr);
            if (!hwnd) {
                wlog::warn("Animator: CreateWindowExW failed (error " + std::to_string(GetLastError()) + ")");
                return;
            }
            surfaces.push_back({screen.monitor_id, rect, hwnd, nullptr});
            SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
            const HWND after = (parent == desktop.progman && desktop.def_view) ? desktop.def_view : HWND_TOP;
            SetWindowPos(hwnd, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        for (int device_attempt = 0; device_attempt < 3; ++device_attempt) {
            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11DeviceContext> context;
            HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr,
                                           0, D3D11_SDK_VERSION, &device, nullptr, &context);
            if (FAILED(hr)) {
                hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
            }
            ComPtr<IDXGIDevice> dxgi_device;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> factory;
            if (SUCCEEDED(hr)) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(device.As(&mt))) mt->SetMultithreadProtected(TRUE);
                hr = device.As(&dxgi_device);
            }
            if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
            if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
            for (auto& surface : surfaces) {
                if (FAILED(hr)) break;
                DXGI_SWAP_CHAIN_DESC1 desc{};
                desc.Width = static_cast<UINT>(surface.rect.width);
                desc.Height = static_cast<UINT>(surface.rect.height);
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1;
                desc.Scaling = DXGI_SCALING_STRETCH;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = 2;
                desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                hr = factory->CreateSwapChainForHwnd(device.Get(), surface.hwnd, &desc, nullptr, nullptr, &surface.chain);
            }

            RunOutcome outcome = RunOutcome::stopped;
            if (SUCCEEDED(hr)) {
                if (is_video_ext(media)) {
                    const MfSession mf;
                    if (!mf.ok()) {
                        wlog::warn("Animator: Media Foundation startup failed");
                    } else {
                        UINT reset_token = 0;
                        ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
                        if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr))) {
                            if (FAILED(dxgi_mgr->ResetDevice(device.Get(), reset_token))) dxgi_mgr.Reset();
                        }
                        outcome = run_video(context.Get(), dxgi_mgr.Get());
                    }
                } else {
                    outcome = run_wic_animation(context.Get());
                }
            } else {
                wlog::warn("Animator: Direct3D11 swap chain setup failed");
            }

            // Whatever failed first, a graphics driver that restarted is the reason, also while paused.
            if (device && FAILED(device->GetDeviceRemovedReason())) outcome = RunOutcome::device_lost;
            for (auto& surface : surfaces) surface.chain.Reset();
            context.Reset();
            device.Reset();

            if (outcome != RunOutcome::device_lost || device_attempt == 2) break;
            wlog::info("Animator: Direct3D11 device lost; recreating surface");
            if (!sleep_until_or_interrupt(Clock::now() + std::chrono::milliseconds(250))) {
                if (!wait_if_paused()) break;
            }
        }
    }
};

Animator::Animator() = default;
Animator::~Animator() { stop_all(); }

bool Animator::start(const std::vector<Assignment>& screens) {
    // The current player keeps running until the new one is ready, so a file that cannot play leaves it alone.
    auto player = std::make_shared<Player>();
    player->screens = screens;
    player->media = screens.front().media;
    player->paused = paused_;
    auto init_future = player->init_promise.get_future();
    // The thread shares ownership, so a player that has to be abandoned below stays valid until it ends.
    player->thread = std::thread([raw = player] {
        try {
            raw->thread_main();
        } catch (const std::exception& error) {
            raw->signal_init(false);
            wlog::warn(std::string("Animator: ") + error.what());
        }
    });
    if (init_future.wait_for(kStartLimit) != std::future_status::ready) {
        wlog::warn("Animator: " + utf8_name(player->media) + " did not start in time");
        player->request_stop();
        player->thread.detach();
        return false;
    }
    if (!init_future.get()) {
        player->request_stop();
        if (player->thread.joinable()) player->thread.join();
        return false;
    }
    for (const auto& screen : screens) players_[screen.monitor_id] = player;
    return true;
}

void Animator::stop(const std::vector<std::wstring>& monitor_ids) {
    std::map<std::shared_ptr<Player>, std::vector<std::wstring>> left;
    for (const auto& id : monitor_ids) {
        const auto it = players_.find(id);
        if (it == players_.end()) continue;
        left[it->second].push_back(id);
        players_.erase(it);
    }
    for (const auto& [player, ids] : left) {
        const bool still_used = std::any_of(players_.begin(), players_.end(),
                                            [&](const auto& entry) { return entry.second == player; });
        if (still_used) player->leave(ids);
        else player->request_stop();
    }
    for (const auto& [player, ids] : left) {
        const bool still_used = std::any_of(players_.begin(), players_.end(),
                                            [&](const auto& entry) { return entry.second == player; });
        if (!still_used && player->thread.joinable()) player->thread.join();
    }
}

std::optional<std::filesystem::path> Animator::start_group(const std::vector<Assignment>& assignments) {
    Animator pending;
    pending.set_paused(paused_);
    std::vector<Assignment> across;
    for (const auto& assignment : assignments) {
        if (assignment.across) across.push_back(assignment);
        else if (!pending.start({assignment})) return assignment.media;
    }
    if (!across.empty() && !pending.start(across)) return across.front().media;
    std::vector<std::wstring> ids;
    for (const auto& [id, player] : pending.players_) ids.push_back(id);
    stop(ids);
    players_.merge(pending.players_);
    return {};
}

bool Animator::plays_across(const std::filesystem::path& media, int gap) const {
    if (players_.size() < 2) return false;
    const auto& first = players_.begin()->second;
    return first->media == media && first->screens.size() == players_.size() && first->screens.front().gap == gap &&
           std::all_of(players_.begin(), players_.end(), [&](const auto& entry) { return entry.second == first; });
}

void Animator::stop_all() {
    for (auto& [id, player] : players_) player->request_stop();
    for (auto& [id, player] : players_) {
        if (player->thread.joinable()) player->thread.join();
    }
    players_.clear();
}

void Animator::set_paused(bool paused) {
    paused_ = paused;
    for (auto& [id, player] : players_) player->set_paused(paused);
}

void Animator::resume_visible(const std::function<bool(const core::ScreenRect&)>& covered) {
    paused_ = false;
    // An animation across several monitors plays while any of them can be seen.
    std::map<std::shared_ptr<Player>, bool> hidden;
    for (const auto& [id, player] : players_) {
        const auto screen = std::find_if(player->screens.begin(), player->screens.end(),
                                         [&](const Assignment& s) { return s.monitor_id == id; });
        const bool here = screen != player->screens.end() && covered(screen->rect);
        const auto [entry, added] = hidden.try_emplace(player, here);
        if (!added) entry->second = entry->second && here;
    }
    for (const auto& [player, all_covered] : hidden) player->set_paused(all_covered);
}

std::vector<std::filesystem::path> Animator::reap_finished() {
    std::vector<std::filesystem::path> ended;
    for (auto it = players_.begin(); it != players_.end();) {
        if (!it->second->alive.load(std::memory_order_acquire)) {
            if (it->second->thread.joinable()) it->second->thread.join();
            ended.push_back(it->second->media);
            it = players_.erase(it);
        } else {
            ++it;
        }
    }
    return ended;
}

bool Animator::any_active() const {
    for (const auto& [id, player] : players_) {
        if (player->alive.load(std::memory_order_acquire)) return true;
    }
    return false;
}

}  // namespace rdwallpapers::app
