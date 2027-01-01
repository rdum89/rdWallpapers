#include "scanner.hpp"
#include "media_foundation.hpp"
#include "overrides.hpp"
#include "tick.hpp"
#include "wic_util.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace rdwallpapers::core {
namespace {

using wic::ComPtr;
using json = nlohmann::json;
constexpr int kCacheVersion = 7;

struct MfScope {
    HRESULT hr = start_media_foundation();
    ~MfScope() {
        if (SUCCEEDED(hr)) MFShutdown();
    }
    bool ok() const { return SUCCEEDED(hr); }
};

struct CachedMetadata {
    std::uintmax_t size_bytes = 0;
    std::int64_t modified_ticks = 0;
    std::int64_t created_ticks = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool animated = false;
};

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

std::filesystem::path path_from_utf8(const std::string& value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const unsigned char ch : value) encoded.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(encoded);
}

std::int64_t modified_ticks(const std::filesystem::file_time_type& value) {
    return static_cast<std::int64_t>(value.time_since_epoch().count());
}

std::int64_t file_created_ticks(const std::filesystem::path& path, std::int64_t fallback) {
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs)) {
        return fallback;
    }
    const auto ticks = (static_cast<std::uint64_t>(attrs.ftCreationTime.dwHighDateTime) << 32) |
                       static_cast<std::uint64_t>(attrs.ftCreationTime.dwLowDateTime);
    return ticks == 0 ? fallback : static_cast<std::int64_t>(ticks);
}

constexpr bool is_junction(std::filesystem::file_type type) {
#ifdef _MSC_VER
    return type == std::filesystem::file_type::junction;
#else
    return (void)type, false;
#endif
}

using CacheMap = std::map<std::wstring, CachedMetadata, CaseInsensitivePathLess>;

CacheMap read_cache(const std::filesystem::path& path,
                    std::vector<ScanIssue>& issues) {
    CacheMap cache;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) issues.push_back({path, "Cannot inspect metadata cache: " + ec.message()});
        return cache;
    }
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open metadata cache");
        const auto data = json::parse(input);
        if (!data.is_object() || data.value("version", 0) != kCacheVersion || !data.contains("items") || !data.at("items").is_array()) {
            throw std::runtime_error("Unsupported metadata cache format");
        }
        for (const auto& entry : data.at("items")) {
            const auto item_path = path_from_utf8(entry.at("path").get<std::string>());
            cache[override_key(item_path)] = {
                entry.at("size_bytes").get<std::uintmax_t>(),
                entry.at("modified_ticks").get<std::int64_t>(),
                entry.value("created_ticks", std::int64_t{0}),
                entry.at("width").get<std::uint32_t>(),
                entry.at("height").get<std::uint32_t>(),
                entry.at("animated").get<bool>()
            };
        }
    } catch (const std::exception& error) {
        issues.push_back({path, std::string("Ignoring invalid metadata cache: ") + error.what()});
        cache.clear();
    }
    return cache;
}

std::optional<std::string> write_cache(const std::filesystem::path& path,
                                       const std::vector<LibraryItem>& items) {
    try {
        json data = {{"version", kCacheVersion}, {"items", json::array()}};
        for (const auto& item : items) {
            data["items"].push_back({
                {"path", path_to_utf8(item.path)},
                {"size_bytes", item.size_bytes},
                {"modified_ticks", modified_ticks(item.modified_time)},
                {"created_ticks", item.created_ticks},
                {"width", item.width},
                {"height", item.height},
                {"animated", item.animated}
            });
        }
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
        return replace_file(path, data.dump(2) + "\n");
    } catch (const std::exception& error) {
        return error.what();
    }
}

bool video_extension(const std::filesystem::path& extension) {
    auto value = extension.wstring();
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return value == L".mp4" || value == L".webm";
}

bool supported_extension(std::filesystem::path extension) {
    auto value = extension.wstring();
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return value == L".jpg" || value == L".jpeg" || value == L".png" || value == L".bmp" || value == L".gif" ||
           value == L".tif" || value == L".tiff" || value == L".webp" || value == L".mp4" || value == L".webm";
}

bool animation_container(const std::filesystem::path& extension) {
    auto value = extension.wstring();
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return value == L".gif" || value == L".webp";
}

// True for a file kept online by OneDrive or a similar service: opening it would download it.
bool cloud_only(const std::filesystem::path& path) {
    constexpr DWORD recall_on_open = 0x00040000, recall_on_data_access = 0x00400000;  // winnt.h
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & (FILE_ATTRIBUTE_OFFLINE | recall_on_open | recall_on_data_access)) != 0;
}

std::string hresult_text(HRESULT result) {
    return "WIC decoder failed (HRESULT " + std::to_string(static_cast<unsigned long>(result)) + ")";
}

std::string mf_hresult_text(HRESULT result) {
    return "Media Foundation failed (HRESULT " + std::to_string(static_cast<unsigned long>(result)) + ")";
}

ScanIssue inspect_video(const std::filesystem::path& path, LibraryItem& item, std::optional<MfScope>& mf) {
    if (!mf) mf.emplace();
    if (!mf->ok()) return {path, mf_hresult_text(mf->hr)};

    IMFSourceReader* raw_reader = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &raw_reader);
    ComPtr<IMFSourceReader> reader(raw_reader);
    if (FAILED(hr)) return {path, mf_hresult_text(hr)};

    IMFMediaType* raw_type = nullptr;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &raw_type);
    ComPtr<IMFMediaType> type(raw_type);
    if (FAILED(hr)) return {path, mf_hresult_text(hr)};

    UINT32 w = 0, h = 0;
    MFVideoArea aperture{};
    UINT32 blob_size = 0;
    if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&aperture), sizeof(aperture),
                                &blob_size)) &&
        blob_size == sizeof(aperture) && aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        w = static_cast<UINT32>(aperture.Area.cx);
        h = static_cast<UINT32>(aperture.Area.cy);
    } else if (SUCCEEDED(type->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&aperture), sizeof(aperture),
                                       &blob_size)) &&
               blob_size == sizeof(aperture) && aperture.Area.cx > 0 && aperture.Area.cy > 0) {
        w = static_cast<UINT32>(aperture.Area.cx);
        h = static_cast<UINT32>(aperture.Area.cy);
    } else {
        hr = MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &w, &h);
        if (FAILED(hr)) return {path, mf_hresult_text(hr)};
    }
    if (w == 0 || h == 0) return {path, "Video has invalid frame size"};

    UINT32 rotation = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_VIDEO_ROTATION, &rotation)) && (rotation == 90 || rotation == 270)) {
        std::swap(w, h);
    }
    item.width = w;
    item.height = h;
    item.animated = true;
    return {};
}

ScanIssue inspect_file(const std::filesystem::directory_entry& entry, IWICImagingFactory* factory,
                       std::optional<MfScope>& mf, LibraryItem& item, const CachedMetadata* cached) {
    item.path = entry.path();
    std::error_code ec;
    item.size_bytes = entry.file_size(ec);
    if (ec) return {entry.path(), "Cannot read file size: " + ec.message()};
    item.modified_time = entry.last_write_time(ec);
    if (ec) return {entry.path(), "Cannot read modification time: " + ec.message()};
    const auto mod_ticks = modified_ticks(item.modified_time);
    if (cached && cached->size_bytes == item.size_bytes && cached->modified_ticks == mod_ticks) {
        item.width = cached->width;
        item.height = cached->height;
        item.animated = cached->animated;
        item.created_ticks = cached->created_ticks != 0 ? cached->created_ticks
                                                        : file_created_ticks(entry.path(), mod_ticks);
        return {};
    }
    item.created_ticks = file_created_ticks(entry.path(), mod_ticks);
    if (video_extension(entry.path().extension())) {
        return inspect_video(entry.path(), item, mf);
    }

    IWICBitmapDecoder* raw_decoder = nullptr;
    auto hr = factory->CreateDecoderFromFilename(entry.path().c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &raw_decoder);
    ComPtr<IWICBitmapDecoder> decoder(raw_decoder);
    if (FAILED(hr)) return {entry.path(), hresult_text(hr)};

    UINT frame_count = 0;
    hr = decoder->GetFrameCount(&frame_count);
    if (FAILED(hr) || frame_count == 0) return {entry.path(), FAILED(hr) ? hresult_text(hr) : "Image has no frames"};
    item.animated = frame_count > 1 && animation_container(entry.path().extension());

    UINT canvas_w = 0;
    UINT canvas_h = 0;
    if (item.animated) {
        auto ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return std::towlower(ch); });
        if (ext == L".webp") {
            std::ifstream in(entry.path(), std::ios::binary);
            unsigned char hdr[30]{};
            if (in.read(reinterpret_cast<char*>(hdr), sizeof(hdr)) &&
                std::equal(hdr, hdr + 4, "RIFF") && std::equal(hdr + 8, hdr + 12, "WEBP") &&
                std::equal(hdr + 12, hdr + 16, "VP8X")) {
                canvas_w = 1u + (static_cast<UINT>(hdr[24]) | (static_cast<UINT>(hdr[25]) << 8) |
                                 (static_cast<UINT>(hdr[26]) << 16));
                canvas_h = 1u + (static_cast<UINT>(hdr[27]) | (static_cast<UINT>(hdr[28]) << 8) |
                                 (static_cast<UINT>(hdr[29]) << 16));
            }
        } else if (ext == L".gif") {
            IWICMetadataQueryReader* raw_meta = nullptr;
            if (SUCCEEDED(decoder->GetMetadataQueryReader(&raw_meta))) {
                const ComPtr<IWICMetadataQueryReader> meta(raw_meta);
                const auto read_u16 = [&](const wchar_t* query) -> UINT {
                    PROPVARIANT var;
                    PropVariantInit(&var);
                    UINT val = 0;
                    if (SUCCEEDED(meta->GetMetadataByName(query, &var))) {
                        if (var.vt == VT_UI2) val = var.uiVal;
                        else if (var.vt == VT_UI4) val = var.ulVal;
                    }
                    PropVariantClear(&var);
                    return val;
                };
                canvas_w = read_u16(L"/logscrdesc/Width");
                canvas_h = read_u16(L"/logscrdesc/Height");
            }
        }
    }

    if (canvas_w > 0 && canvas_h > 0) {
        item.width = canvas_w;
        item.height = canvas_h;
        return {};
    }

    IWICBitmapFrameDecode* raw_frame = nullptr;
    hr = decoder->GetFrame(0, &raw_frame);
    ComPtr<IWICBitmapFrameDecode> frame(raw_frame);
    if (FAILED(hr)) return {entry.path(), hresult_text(hr)};
    hr = frame->GetSize(&item.width, &item.height);
    if (FAILED(hr)) return {entry.path(), hresult_text(hr)};
    // Orientations 5-8 are turned a quarter, so the displayed size is the stored size swapped.
    if (wic::orientation(frame.get()) >= 5) std::swap(item.width, item.height);
    return {};
}

} // namespace

ScanResult scan_library(const std::vector<std::filesystem::path>& folders,
                        const std::filesystem::path& cache_file, std::stop_token stop) {
    ScanResult result;
    const auto cached = read_cache(cache_file, result.issues);
    // Declared before any COM object, so it is destroyed after all of them are released.
    const wic::ComScope com;
    if (!com.usable()) {
        result.issues.push_back({{}, hresult_text(com.result())});
        return result;
    }

    IWICImagingFactory* raw_factory = nullptr;
    const auto factory_result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                                  IID_PPV_ARGS(&raw_factory));
    ComPtr<IWICImagingFactory> factory(raw_factory);
    if (FAILED(factory_result)) {
        result.issues.push_back({{}, hresult_text(factory_result)});
        return result;
    }

    std::optional<MfScope> mf;
    std::set<std::wstring, CaseInsensitivePathLess> seen_files;
    std::set<std::wstring, CaseInsensitivePathLess> seen_dirs;
    bool cache_dirty = false;
    std::size_t cache_hits = 0;

    for (const auto& folder : folders) {
        std::error_code ec;
        if (!std::filesystem::is_directory(folder, ec)) {
            result.issues.push_back({folder, ec ? ec.message() : "Library folder does not exist"});
            continue;
        }

        std::vector<std::filesystem::path> pending_dirs{folder};
        while (!pending_dirs.empty()) {
            const auto dir = std::move(pending_dirs.back());
            pending_dirs.pop_back();
            if (stop.stop_requested()) {
                result.stopped = true;
                return result;
            }
            if (!seen_dirs.insert(override_key(dir)).second) continue;

            std::filesystem::directory_iterator it(dir, ec);
            const std::filesystem::directory_iterator end;
            if (ec) {
                result.issues.push_back({dir, "Cannot scan directory: " + ec.message()});
                ec.clear();
                continue;
            }
            while (it != end) {
                if (stop.stop_requested()) {
                    result.stopped = true;
                    return result;
                }
                std::error_code type_error;
                const auto entry_path = it->path();
                const bool is_dir = it->is_directory(type_error);
                if (is_dir && !type_error) {
                    // A link can point back to a folder above it, which would never end.
                    const auto own_type = it->symlink_status(type_error).type();
                    const bool is_link = own_type == std::filesystem::file_type::symlink || is_junction(own_type);
                    if (type_error) {
                        result.issues.push_back({entry_path, "Cannot inspect entry: " + type_error.message()});
                    } else if (!is_link) {
                        pending_dirs.push_back(entry_path);
                    }
                } else if (type_error) {
                    result.issues.push_back({entry_path, "Cannot inspect entry: " + type_error.message()});
                } else {
                    const bool regular_file = it->is_regular_file(type_error);
                    if (!regular_file) {
                        if (type_error) result.issues.push_back({entry_path, "Cannot inspect entry: " + type_error.message()});
                    } else if (supported_extension(entry_path.extension())) {
                        const auto key = override_key(entry_path);
                        if (seen_files.insert(key).second) {
                            LibraryItem item;
                            const auto cached_item = cached.find(key);
                            const auto* cache_value = cached_item == cached.end() ? nullptr : &cached_item->second;
                            // A file seen before is in the cache and need not be opened.
                            if (!cache_value && cloud_only(entry_path)) {
                                ++result.cloud_only;
                                it.increment(ec);
                                if (ec) {
                                    result.issues.push_back({entry_path, "Directory scan error: " + ec.message()});
                                    ec.clear();
                                    break;
                                }
                                continue;
                            }
                            auto issue = inspect_file(*it, factory.get(), mf, item, cache_value);
                            if (!issue.reason.empty()) {
                                ++result.unreadable;
                                result.issues.push_back(std::move(issue));
                            } else {
                                if (cache_value && cache_value->size_bytes == item.size_bytes &&
                                    cache_value->modified_ticks == modified_ticks(item.modified_time) &&
                                    cache_value->created_ticks == item.created_ticks) {
                                    ++cache_hits;
                                } else {
                                    cache_dirty = true;
                                }
                                result.items.push_back(std::move(item));
                            }
                        }
                    }
                }

                it.increment(ec);
                if (ec) {
                    result.issues.push_back({entry_path, "Directory scan error: " + ec.message()});
                    ec.clear();
                    break;
                }
            }
        }
    }

    std::error_code exists_ec;
    if (cache_dirty || cache_hits != cached.size() || !std::filesystem::exists(cache_file, exists_ec)) {
        if (const auto error = write_cache(cache_file, result.items)) {
            result.issues.push_back({cache_file, *error});
        }
    }
    return result;
}

} // namespace rdwallpapers::core
