#include "compositor.hpp"
#include "media_foundation.hpp"
#include "wic_util.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <ocidl.h>
#include <stdexcept>
#include <string_view>

namespace rdwallpapers::core {
namespace {

using wic::ComPtr;

void check(HRESULT result, const char* action) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string(action) + " failed (HRESULT " +
                                 std::to_string(static_cast<unsigned long>(result)) + ")");
    }
}

ComPtr<IWICImagingFactory> make_factory() {
    IWICImagingFactory* raw = nullptr;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&raw)),
          "Creating the imaging factory");
    return ComPtr<IWICImagingFactory>(raw);
}

ComPtr<IWICBitmapSource> cache_bitmap(IWICImagingFactory* factory, IWICBitmapSource* source) {
    IWICBitmap* raw = nullptr;
    check(factory->CreateBitmapFromSource(source, WICBitmapCacheOnLoad, &raw), "Decoding the picture");
    return ComPtr<IWICBitmapSource>(raw);
}

ComPtr<IWICBitmapSource> rotate(IWICImagingFactory* factory, IWICBitmapSource* source,
                                WICBitmapTransformOptions transform) {
    IWICBitmapFlipRotator* raw = nullptr;
    check(factory->CreateBitmapFlipRotator(&raw), "Creating the rotator");
    ComPtr<IWICBitmapFlipRotator> rotator(raw);
    check(rotator->Initialize(source, transform), "Rotating the picture");
    return cache_bitmap(factory, rotator.get());
}

ComPtr<IWICBitmapSource> to_premultiplied(IWICImagingFactory* factory, IWICBitmapSource* source) {
    IWICFormatConverter* raw_converter = nullptr;
    check(factory->CreateFormatConverter(&raw_converter), "Creating the converter");
    const ComPtr<IWICFormatConverter> converter(raw_converter);
    check(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom),
          "Converting the picture");
    return cache_bitmap(factory, converter.get());
}

// True when an ICC profile describes itself as sRGB, so converting it would change nothing.
bool names_srgb(IWICColorContext* context) {
    UINT size = 0;
    if (FAILED(context->GetProfileBytes(0, nullptr, &size)) || size == 0) return true;  // unreadable: leave alone
    std::vector<BYTE> bytes(size);
    if (FAILED(context->GetProfileBytes(size, bytes.data(), &size))) return true;
    // Only the profile's own description counts: other text in it, such as a copyright, can mention sRGB too.
    // ICC layout: a 128-byte header, a big-endian tag count, then 12 bytes per tag (name, offset, size).
    const auto number = [&](std::size_t at) {
        return (std::size_t{bytes[at]} << 24) | (std::size_t{bytes[at + 1]} << 16) | (std::size_t{bytes[at + 2]} << 8) |
               std::size_t{bytes[at + 3]};
    };
    std::string_view text;
    if (bytes.size() >= 132) {
        const std::string_view all(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        for (std::size_t i = 0, at = 132; i < number(128) && at + 12 <= bytes.size(); ++i, at += 12) {
            const std::size_t start = number(at + 4);
            if (all.substr(at, 4) == "desc" && start < all.size()) text = all.substr(start, number(at + 8));
        }
    }
    return text.find("sRGB") != std::string_view::npos ||
           text.find(std::string_view("s\0R\0G\0B", 7)) != std::string_view::npos;
}

// `source` (pixels of `frame`) converted from the frame's embedded colour profile to sRGB, or nothing
// when there is no profile to convert from.
ComPtr<IWICBitmapSource> to_srgb(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame,
                                 IWICBitmapSource* source) {
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0) return nullptr;
    std::vector<ComPtr<IWICColorContext>> contexts;
    std::vector<IWICColorContext*> raw_contexts;
    for (UINT i = 0; i < count; ++i) {
        IWICColorContext* raw = nullptr;
        if (FAILED(factory->CreateColorContext(&raw))) return nullptr;
        contexts.emplace_back(raw);
        raw_contexts.push_back(raw);
    }
    if (FAILED(frame->GetColorContexts(count, raw_contexts.data(), &count))) return nullptr;

    IWICColorContext* profile = nullptr;
    IWICColorContext* adobe_rgb = nullptr;
    for (auto* context : raw_contexts) {
        WICColorContextType type = WICColorContextUninitialized;
        if (FAILED(context->GetType(&type))) continue;
        UINT space = 0;
        if (type == WICColorContextProfile && !profile) profile = context;
        else if (type == WICColorContextExifColorSpace && SUCCEEDED(context->GetExifColorSpace(&space)) && space == 2)
            adobe_rgb = context;
    }
    if (profile && names_srgb(profile)) return nullptr;
    IWICColorContext* from = profile ? profile : adobe_rgb;
    if (!from) return nullptr;

    IWICColorContext* raw_target = nullptr;
    if (FAILED(factory->CreateColorContext(&raw_target))) return nullptr;
    const ComPtr<IWICColorContext> target(raw_target);
    if (FAILED(target->InitializeFromExifColorSpace(1))) return nullptr;  // 1 = sRGB
    IWICColorTransform* raw_transform = nullptr;
    if (FAILED(factory->CreateColorTransformer(&raw_transform))) return nullptr;
    ComPtr<IWICColorTransform> transform(raw_transform);
    if (FAILED(transform->Initialize(source, from, target.get(), GUID_WICPixelFormat32bppBGRA))) return nullptr;
    return ComPtr<IWICBitmapSource>(transform.release());
}

// The first frame, as premultiplied sRGB BGRA, turned the way its EXIF orientation asks. With `reduce_to`
// (the turned size), a larger 24-bit picture is scaled while it is decoded: the scaler sits directly on
// the frame, which lets the JPEG decoder skip detail that would be thrown away.
ComPtr<IWICBitmapSource> load(IWICImagingFactory* factory, const std::filesystem::path& path, Size reduce_to = {}) {
    IWICBitmapDecoder* raw_decoder = nullptr;
    check(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                             WICDecodeMetadataCacheOnDemand, &raw_decoder),
          "Opening the picture");
    const ComPtr<IWICBitmapDecoder> decoder(raw_decoder);
    IWICBitmapFrameDecode* raw_frame = nullptr;
    check(decoder->GetFrame(0, &raw_frame), "Reading the picture");
    const ComPtr<IWICBitmapFrameDecode> frame(raw_frame);

    const unsigned turn = wic::orientation(frame.get());
    IWICBitmapSource* pixels = frame.get();
    ComPtr<IWICBitmapScaler> scaler;
    if (reduce_to.width > 0 && reduce_to.height > 0) {
        if (turn >= 5) std::swap(reduce_to.width, reduce_to.height);
        UINT width = 0, height = 0;
        WICPixelFormatGUID format{};
        if (SUCCEEDED(frame->GetSize(&width, &height)) && SUCCEEDED(frame->GetPixelFormat(&format)) &&
            IsEqualGUID(format, GUID_WICPixelFormat24bppBGR) && reduce_to.width < width &&
            reduce_to.height < height) {
            IWICBitmapScaler* raw_scaler = nullptr;
            check(factory->CreateBitmapScaler(&raw_scaler), "Creating the scaler");
            scaler.reset(raw_scaler);
            check(scaler->Initialize(frame.get(), reduce_to.width, reduce_to.height,
                                     WICBitmapInterpolationModeHighQualityCubic),
                  "Scaling");
            pixels = scaler.get();
        }
    }

    ComPtr<IWICBitmapSource> image;
    if (const auto managed = to_srgb(factory, frame.get(), pixels)) {
        try {
            image = to_premultiplied(factory, managed.get());
        } catch (const std::exception&) {
            image.reset();  // a profile Windows cannot apply: use the picture's own numbers
        }
    }
    if (!image) image = to_premultiplied(factory, pixels);

    // Mirrored cases are two explicit steps so the order is unambiguous.
    switch (turn) {
    case 2: return rotate(factory, image.get(), WICBitmapTransformFlipHorizontal);
    case 3: return rotate(factory, image.get(), WICBitmapTransformRotate180);
    case 4: return rotate(factory, image.get(), WICBitmapTransformFlipVertical);
    case 5: image = rotate(factory, image.get(), WICBitmapTransformRotate90);
            return rotate(factory, image.get(), WICBitmapTransformFlipHorizontal);
    case 6: return rotate(factory, image.get(), WICBitmapTransformRotate90);
    case 7: image = rotate(factory, image.get(), WICBitmapTransformRotate270);
            return rotate(factory, image.get(), WICBitmapTransformFlipHorizontal);
    case 8: return rotate(factory, image.get(), WICBitmapTransformRotate270);
    default: return image;
    }
}

Size size_of(IWICBitmapSource* source) {
    Size size;
    check(source->GetSize(&size.width, &size.height), "Reading the picture size");
    return size;
}

struct Pixels {
    int x = 0;  // position on the canvas
    int y = 0;
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> data;
};

// Scales to the placement's size and copies only the part that lands on the canvas.
Pixels visible_pixels(IWICImagingFactory* factory, IWICBitmapSource* image, const Placement& at, Size canvas) {
    Pixels out;
    const auto x0 = std::max<std::int64_t>(0, at.x);
    const auto y0 = std::max<std::int64_t>(0, at.y);
    const auto x1 = std::min<std::int64_t>(canvas.width, static_cast<std::int64_t>(at.x) + at.width);
    const auto y1 = std::min<std::int64_t>(canvas.height, static_cast<std::int64_t>(at.y) + at.height);
    if (x1 <= x0 || y1 <= y0) return {};
    out.x = static_cast<int>(x0);
    out.y = static_cast<int>(y0);
    out.width = static_cast<int>(x1 - x0);
    out.height = static_cast<int>(y1 - y0);

    IWICBitmapSource* source = image;
    ComPtr<IWICBitmapScaler> scaler;
    UINT src_w = 0, src_h = 0;
    const bool same_size = SUCCEEDED(image->GetSize(&src_w, &src_h)) && src_w == at.width && src_h == at.height;
    if (!same_size) {
        IWICBitmapScaler* raw_scaler = nullptr;
        check(factory->CreateBitmapScaler(&raw_scaler), "Creating the scaler");
        scaler = ComPtr<IWICBitmapScaler>(raw_scaler);
        const bool shrinking = at.width < src_w && at.height < src_h;
        check(scaler->Initialize(image, at.width, at.height,
                                 shrinking ? WICBitmapInterpolationModeHighQualityCubic
                                           : WICBitmapInterpolationModeFant),
              "Scaling");
        source = scaler.get();
    }

    const std::size_t pixel_count = static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height);
    const std::size_t byte_count = pixel_count * 4;
    if (byte_count > std::numeric_limits<UINT>::max()) throw std::runtime_error("Rendered image exceeds 4 GB limit");
    out.data.resize(pixel_count);
    const WICRect part{static_cast<INT>(x0 - at.x), static_cast<INT>(y0 - at.y), out.width, out.height};
    const UINT stride = static_cast<UINT>(out.width) * 4;
    check(source->CopyPixels(&part, stride, static_cast<UINT>(byte_count),
                             reinterpret_cast<BYTE*>(out.data.data())),
          "Copying pixels");
    return out;
}

std::uint32_t opaque(Colour c) {
    return 0xFF000000u | (static_cast<std::uint32_t>(c.red) << 16) |
           (static_cast<std::uint32_t>(c.green) << 8) | c.blue;
}

Canvas blank(Size size, Colour colour) {
    return {size.width, size.height,
            std::vector<std::uint32_t>(static_cast<std::size_t>(size.width) * size.height, opaque(colour))};
}

void fill_rect(Canvas& canvas, int left, int top, int right, int bottom, Colour colour) {
    left = std::max(left, 0);
    top = std::max(top, 0);
    right = std::min(right, static_cast<int>(canvas.width));
    bottom = std::min(bottom, static_cast<int>(canvas.height));
    for (int y = top; y < bottom; ++y) {
        for (int x = left; x < right; ++x) canvas.pixels[static_cast<std::size_t>(y) * canvas.width + x] = opaque(colour);
    }
}

// Draws premultiplied pixels over what is already there, clipped to the canvas.
void blend(Canvas& canvas, const Pixels& image, int offset_x = 0, int offset_y = 0) {
    const int dest_x = image.x + offset_x;
    const int dest_y = image.y + offset_y;
    const int start_row = std::max(0, -dest_y);
    const int end_row = std::min(image.height, static_cast<int>(canvas.height) - dest_y);
    const int start_col = std::max(0, -dest_x);
    const int end_col = std::min(image.width, static_cast<int>(canvas.width) - dest_x);
    for (int row = start_row; row < end_row; ++row) {
        const auto* src_row = image.data.data() + static_cast<std::size_t>(row) * image.width;
        auto* dst_row = canvas.pixels.data() + static_cast<std::size_t>(dest_y + row) * canvas.width;
        for (int column = start_col; column < end_col; ++column) {
            const std::uint32_t source = src_row[column];
            const std::uint32_t alpha = source >> 24;
            if (alpha == 255) {
                dst_row[dest_x + column] = source;
                continue;
            }
            if (alpha == 0) continue;
            auto& target = dst_row[dest_x + column];
            const std::uint32_t keep = 255 - alpha;
            std::uint32_t mixed = 0xFF000000u;
            for (int shift = 0; shift <= 16; shift += 8) {
                const std::uint32_t value = ((source >> shift) & 0xFF) + (((target >> shift) & 0xFF) * keep + 127) / 255;
                mixed |= std::min(value, 255u) << shift;
            }
            target = mixed;
        }
    }
}

Colour edge_colour(const Pixels& image, int darken_percent) {
    std::uint64_t red = 0, green = 0, blue = 0, count = 0;
    for (int y = 0; y < image.height; ++y) {
        const bool whole_row = y == 0 || y == image.height - 1;
        for (int x = 0; x < image.width; x += whole_row ? 1 : std::max(1, image.width - 1)) {
            const std::uint32_t pixel = image.data[static_cast<std::size_t>(y) * image.width + x];
            const std::uint32_t alpha = pixel >> 24;
            if (alpha < 128) continue;  // mostly transparent edges do not count
            red += ((pixel >> 16) & 0xFF) * 255 / alpha;
            green += ((pixel >> 8) & 0xFF) * 255 / alpha;
            blue += (pixel & 0xFF) * 255 / alpha;
            ++count;
        }
    }
    if (count == 0) return {};
    const int clamped_darken = std::clamp(darken_percent, 0, 100);
    const auto result = [&](std::uint64_t total) {
        return static_cast<std::uint8_t>(
            std::min<std::uint64_t>(255, total / count * static_cast<std::uint64_t>(100 - clamped_darken) / 100));
    };
    return {result(red), result(green), result(blue)};
}

Colour shade(Colour c, int percent) {
    const auto one = [&](int value) {
        const int target = percent > 0 ? 255 : 0;
        return static_cast<std::uint8_t>(value + (target - value) * std::abs(percent) / 100);
    };
    return {one(c.red), one(c.green), one(c.blue)};
}

// Frame bands, outermost first so each inner one paints over it. Bevels are lit from the top left.
void draw_bands(Canvas& canvas, const Placement& picture, const FrameStyle& style) {
    int outer = style.margin();
    for (auto band = style.bands.rbegin(); band != style.bands.rend(); ++band) {
        const int left = picture.x - outer;
        const int top = picture.y - outer;
        const int right = picture.x + static_cast<int>(picture.width) + outer;
        const int bottom = picture.y + static_cast<int>(picture.height) + outer;
        fill_rect(canvas, left, top, right, bottom, band->colour);
        if (band->bevel) {
            const int edge = std::min(4, band->width / 2);
            fill_rect(canvas, left, top, right, top + edge, shade(band->colour, 35));
            fill_rect(canvas, left, top, left + edge, bottom, shade(band->colour, 35));
            fill_rect(canvas, left, bottom - edge, right, bottom, shade(band->colour, -35));
            fill_rect(canvas, right - edge, top, right, bottom, shade(band->colour, -35));
        }
        outer -= band->width;
    }
}

}  // namespace

Colour Canvas::at(std::uint32_t x, std::uint32_t y) const {
    const std::uint32_t pixel = pixels.at(static_cast<std::size_t>(y) * width + x);
    return {static_cast<std::uint8_t>(pixel >> 16), static_cast<std::uint8_t>(pixel >> 8),
            static_cast<std::uint8_t>(pixel)};
}

RenderResult render_fitted(const std::filesystem::path& source, Size screen, FitMode mode, Colour background,
                           double offset_x, double offset_y) {
    RenderResult result;
    const wic::ComScope com;
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        const auto factory = make_factory();
        const auto image = load(factory.get(), source);
        const Placement at = place_fit(mode, size_of(image.get()), screen, offset_x, offset_y);
        result.canvas = blank(screen, background);
        if (mode == FitMode::tile) {
            if (at.width > 0 && at.height > 0) {
                const Pixels tile = visible_pixels(factory.get(), image.get(), {0, 0, at.width, at.height},
                                                   {at.width, at.height});
                for (int y = 0; y < static_cast<int>(screen.height); y += static_cast<int>(at.height)) {
                    for (int x = 0; x < static_cast<int>(screen.width); x += static_cast<int>(at.width)) {
                        blend(result.canvas, tile, x, y);
                    }
                }
            }
        } else {
            blend(result.canvas, visible_pixels(factory.get(), image.get(), at, screen));
        }
    } catch (const std::exception& error) {
        result = {{}, error.what()};
    }
    return result;
}

RenderResult render_thumbnail(const std::filesystem::path& source, Size target, Colour background) {
    RenderResult result;
    const wic::ComScope com;
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        const auto factory = make_factory();
        const auto image = load(factory.get(), source, target);
        const Placement at = place_fit(FitMode::fit, size_of(image.get()), target);
        result.canvas = blank(target, background);
        blend(result.canvas, visible_pixels(factory.get(), image.get(), at, target));
    } catch (const std::exception& error) {
        result = {{}, error.what()};
    }
    return result;
}

RenderResult render_framed(const std::filesystem::path& source, Size screen, const FrameStyle& style,
                           double offset_x, double offset_y) {
    RenderResult result;
    const wic::ComScope com;
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        const auto factory = make_factory();
        const auto image = load(factory.get(), source);
        const Placement at = place_framed(size_of(image.get()), screen, style.margin(), offset_x, offset_y);
        const Pixels pixels = visible_pixels(factory.get(), image.get(), at, screen);
        const Colour background = style.sample_edge ? edge_colour(pixels, style.darken_percent) : style.background;
        result.canvas = blank(screen, background);
        draw_bands(result.canvas, at, style);
        // Transparent areas of the picture show the background, not the innermost band.
        fill_rect(result.canvas, at.x, at.y, at.x + static_cast<int>(at.width),
                  at.y + static_cast<int>(at.height), background);
        blend(result.canvas, pixels);
    } catch (const std::exception& error) {
        result = {{}, error.what()};
    }
    return result;
}

PanoramaResult render_panoramic(const std::filesystem::path& source, const std::vector<ScreenRect>& screens,
                                int bezel_gap, Colour background) {
    PanoramaResult result;
    const wic::ComScope com;
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        const auto factory = make_factory();
        const auto image = load(factory.get(), source);
        const auto placements = place_panoramic(size_of(image.get()), screens, bezel_gap);
        for (std::size_t i = 0; i < placements.size(); ++i) {
            const Size screen{screens[i].width, screens[i].height};
            Canvas canvas = blank(screen, background);
            blend(canvas, visible_pixels(factory.get(), image.get(), placements[i], screen));
            result.canvases.push_back(std::move(canvas));
        }
    } catch (const std::exception& error) {
        result = {{}, error.what()};
    }
    return result;
}

namespace {

std::optional<std::string> save_encoded(const std::filesystem::path& target, const Canvas& canvas,
                                        const GUID& container, DWORD move_flags,
                                        std::optional<float> quality = std::nullopt) {
    const wic::ComScope com;
    static std::atomic<std::uint64_t> temp_seq{0};
    const auto seq = temp_seq.fetch_add(1, std::memory_order_relaxed);
    const auto temp_name = target.filename().wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                           std::to_wstring(seq) + L".tmp";
    const auto temp = target.has_parent_path() ? (target.parent_path() / temp_name) : std::filesystem::path(temp_name);
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        const std::size_t expected_pixels = static_cast<std::size_t>(canvas.width) * static_cast<std::size_t>(canvas.height);
        if (expected_pixels == 0 || canvas.pixels.size() != expected_pixels) throw std::runtime_error("Nothing to save");
        if (static_cast<std::size_t>(canvas.width) * 3 > std::numeric_limits<UINT>::max() ||
            expected_pixels * 3 > std::numeric_limits<UINT>::max()) {
            throw std::runtime_error("Canvas exceeds WIC 32-bit buffer limit");
        }
        if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path());
        std::vector<BYTE> bgr(canvas.pixels.size() * 3);
        BYTE* dst = bgr.data();
        for (const std::uint32_t pixel : canvas.pixels) {
            *dst++ = static_cast<BYTE>(pixel);
            *dst++ = static_cast<BYTE>(pixel >> 8);
            *dst++ = static_cast<BYTE>(pixel >> 16);
        }
        {
            const auto factory = make_factory();
            IWICStream* raw_stream = nullptr;
            check(factory->CreateStream(&raw_stream), "Creating a stream");
            const ComPtr<IWICStream> stream(raw_stream);
            check(stream->InitializeFromFilename(temp.c_str(), GENERIC_WRITE), "Creating the cache file");
            IWICBitmapEncoder* raw_encoder = nullptr;
            check(factory->CreateEncoder(container, nullptr, &raw_encoder), "Creating the encoder");
            const ComPtr<IWICBitmapEncoder> encoder(raw_encoder);
            check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), "Starting the encoder");
            IWICBitmapFrameEncode* raw_frame = nullptr;
            IPropertyBag2* raw_options = nullptr;
            check(encoder->CreateNewFrame(&raw_frame, quality ? &raw_options : nullptr), "Creating the frame");
            const ComPtr<IWICBitmapFrameEncode> frame(raw_frame);
            const ComPtr<IPropertyBag2> options(raw_options);
            if (quality && options) {
                wchar_t name[] = L"ImageQuality";
                PROPBAG2 option{};
                option.pstrName = name;
                VARIANT value{};
                value.vt = VT_R4;
                value.fltVal = *quality;
                check(options->Write(1, &option, &value), "Setting the picture quality");
            }
            check(frame->Initialize(options.get()), "Starting the frame");
            check(frame->SetSize(canvas.width, canvas.height), "Setting the size");
            WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
            check(frame->SetPixelFormat(&format), "Setting the pixel format");
            if (!IsEqualGUID(format, GUID_WICPixelFormat24bppBGR)) throw std::runtime_error("Encoder refused 24-bit");
            check(frame->WritePixels(canvas.height, canvas.width * 3, static_cast<UINT>(bgr.size()), bgr.data()),
                  "Writing pixels");
            check(frame->Commit(), "Finishing the frame");
            check(encoder->Commit(), "Finishing the file");
        }  // the stream is closed before the file is renamed
        for (int attempt = 1;; ++attempt) {
            if (MoveFileExW(temp.c_str(), target.c_str(), move_flags)) break;
            const DWORD code = GetLastError();
            if (attempt == 20 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION)) {
                std::error_code ignored;
                std::filesystem::remove(temp, ignored);
                return "Cannot replace cache file (Windows error " + std::to_string(code) + ")";
            }
            Sleep(50);
        }
    } catch (const std::exception& error) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return error.what();
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::string> save_png(const std::filesystem::path& target, const Canvas& canvas,
                                    bool write_through) {
    const DWORD flags = MOVEFILE_REPLACE_EXISTING | (write_through ? MOVEFILE_WRITE_THROUGH : 0u);
    return save_encoded(target, canvas, GUID_ContainerFormatPng, flags);
}

std::optional<std::string> save_jpeg(const std::filesystem::path& target, const Canvas& canvas, float quality) {
    return save_encoded(target, canvas, GUID_ContainerFormatJpeg, MOVEFILE_REPLACE_EXISTING, quality);
}

std::optional<std::string> save_bmp(const std::filesystem::path& target, const Canvas& canvas) {
    return save_encoded(target, canvas, GUID_ContainerFormatBmp, MOVEFILE_REPLACE_EXISTING);
}

RenderResult render_video_frame(const std::filesystem::path& source, Size screen, Colour background) {
    RenderResult result;
    const wic::ComScope com;
    const HRESULT mf_hr = start_media_foundation();
    struct MfGuard {
        bool started;
        ~MfGuard() { if (started) MFShutdown(); }
    } mf_guard{SUCCEEDED(mf_hr)};
    try {
        if (!com.usable()) check(com.result(), "Starting COM");
        if (FAILED(mf_hr)) check(mf_hr, "Starting Media Foundation");

        IMFAttributes* raw_attrs = nullptr;
        check(MFCreateAttributes(&raw_attrs, 1), "Creating MF attributes");
        const ComPtr<IMFAttributes> attrs(raw_attrs);
        check(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE), "Enabling video processing");

        IMFSourceReader* raw_reader = nullptr;
        check(MFCreateSourceReaderFromURL(source.c_str(), attrs.get(), &raw_reader), "Opening the video");
        const ComPtr<IMFSourceReader> reader(raw_reader);
        check(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE), "Deselecting streams");
        check(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE), "Selecting video stream");

        IMFMediaType* raw_out = nullptr;
        check(MFCreateMediaType(&raw_out), "Creating output media type");
        const ComPtr<IMFMediaType> out_type(raw_out);
        check(out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Setting major type");
        check(out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32), "Setting RGB32 subtype");
        check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, out_type.get()),
              "Configuring RGB32 decode");

        struct VideoMetrics {
            UINT32 width = 0;
            UINT32 height = 0;
            LONG stride = 0;
            UINT32 crop_x = 0;
            UINT32 crop_y = 0;
            UINT32 crop_w = 0;
            UINT32 crop_h = 0;
            UINT32 rotation = 0;
        };
        const auto read_metrics = [&](VideoMetrics& out) {
            IMFMediaType* raw_actual = nullptr;
            check(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &raw_actual),
                  "Reading decoded video type");
            const ComPtr<IMFMediaType> actual(raw_actual);
            UINT32 vid_w = 0, vid_h = 0;
            check(MFGetAttributeSize(actual.get(), MF_MT_FRAME_SIZE, &vid_w, &vid_h), "Reading video dimensions");
            if (vid_w == 0 || vid_h == 0) throw std::runtime_error("Video has invalid dimensions");

            LONG stride = static_cast<LONG>(vid_w * 4);
            UINT32 raw_stride = 0;
            if (SUCCEEDED(actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
                stride = static_cast<LONG>(raw_stride);
            }

            UINT32 cx = 0, cy = 0, cw = vid_w, ch = vid_h;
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
                if (ax < vid_w && ay < vid_h && aw <= vid_w - ax && ah <= vid_h - ay) {
                    cx = ax;
                    cy = ay;
                    cw = aw;
                    ch = ah;
                }
            }

            UINT32 rotation = 0;
            if (FAILED(actual->GetUINT32(MF_MT_VIDEO_ROTATION, &rotation))) {
                IMFMediaType* raw_native = nullptr;
                if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &raw_native))) {
                    const ComPtr<IMFMediaType> native(raw_native);
                    native->GetUINT32(MF_MT_VIDEO_ROTATION, &rotation);
                }
            }

            out = {vid_w, vid_h, stride, cx, cy, cw, ch, rotation};
        };

        VideoMetrics vm;
        read_metrics(vm);

        ComPtr<IMFSample> sample;
        for (int tries = 0; tries < 10 && !sample; ++tries) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            IMFSample* raw_sample = nullptr;
            check(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &raw_sample),
                  "Reading video frame");
            sample = ComPtr<IMFSample>(raw_sample);
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) read_metrics(vm);
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        }
        if (!sample) throw std::runtime_error("Video produced no frames");

        IMFMediaBuffer* raw_buf = nullptr;
        check(sample->ConvertToContiguousBuffer(&raw_buf), "Extracting video buffer");
        const ComPtr<IMFMediaBuffer> buf(raw_buf);
        BYTE* data = nullptr;
        DWORD len = 0;
        check(buf->Lock(&data, nullptr, &len), "Locking video buffer");
        struct BufferUnlock {
            IMFMediaBuffer* target;
            ~BufferUnlock() { target->Unlock(); }
        } unlock_guard{buf.get()};

        const std::size_t full_row_bytes = static_cast<std::size_t>(vm.width) * 4;
        const std::size_t abs_stride = vm.stride < 0
                                           ? static_cast<std::size_t>(-static_cast<std::int64_t>(vm.stride))
                                           : static_cast<std::size_t>(vm.stride);
        if (!data || abs_stride < full_row_bytes || abs_stride > static_cast<std::size_t>(len) / vm.height) {
            throw std::runtime_error("Video frame buffer does not match stride");
        }

        const std::size_t crop_row_bytes = static_cast<std::size_t>(vm.crop_w) * 4;
        std::vector<BYTE> bgra(crop_row_bytes * vm.crop_h);
        for (UINT32 y = 0; y < vm.crop_h; ++y) {
            const UINT32 src_y = vm.crop_y + y;
            const BYTE* src_row = (vm.stride >= 0) ? (data + src_y * abs_stride)
                                                   : (data + (vm.height - 1 - src_y) * abs_stride);
            const BYTE* src_crop = src_row + static_cast<std::size_t>(vm.crop_x) * 4;
            BYTE* dst_row = bgra.data() + y * crop_row_bytes;
            std::memcpy(dst_row, src_crop, crop_row_bytes);
            for (UINT32 x = 0; x < vm.crop_w; ++x) dst_row[x * 4 + 3] = 0xFF;
        }

        const auto factory = make_factory();
        IWICBitmap* raw_bmp = nullptr;
        check(factory->CreateBitmapFromMemory(vm.crop_w, vm.crop_h, GUID_WICPixelFormat32bppPBGRA,
                                              static_cast<UINT>(crop_row_bytes), static_cast<UINT>(bgra.size()),
                                              bgra.data(), &raw_bmp),
              "Wrapping video frame");
        const ComPtr<IWICBitmap> bmp(raw_bmp);
        IWICBitmapSource* source_bmp = bmp.get();
        ComPtr<IWICBitmapFlipRotator> rotator;
        Size frame_size{vm.crop_w, vm.crop_h};
        if (vm.rotation == 90 || vm.rotation == 180 || vm.rotation == 270) {
            IWICBitmapFlipRotator* raw_rotator = nullptr;
            check(factory->CreateBitmapFlipRotator(&raw_rotator), "Creating video rotator");
            rotator.reset(raw_rotator);
            const WICBitmapTransformOptions option =
                vm.rotation == 90    ? WICBitmapTransformRotate270
                : vm.rotation == 180 ? WICBitmapTransformRotate180
                                     : WICBitmapTransformRotate90;
            check(rotator->Initialize(bmp.get(), option), "Rotating video frame");
            source_bmp = rotator.get();
            if (vm.rotation == 90 || vm.rotation == 270) std::swap(frame_size.width, frame_size.height);
        }
        const Placement placement = place_fit(FitMode::fit, frame_size, screen);
        Canvas canvas = blank(screen, background);
        blend(canvas, visible_pixels(factory.get(), source_bmp, placement, screen));
        result.canvas = std::move(canvas);
    } catch (const std::exception& error) {
        result = {{}, error.what()};
    }
    return result;
}

}  // namespace rdwallpapers::core
