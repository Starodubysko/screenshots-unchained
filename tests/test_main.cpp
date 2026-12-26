#include "test_common.hpp"
#include "color_math.hpp"

#include <miniz.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace su::test {

namespace {

int g_failures = 0;

bool decode_png_with_type_for_test(
    const std::filesystem::path &path,
    uint8_t expected_color_type,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels) {
    std::vector<PngChunk> chunks;
    if (!parse_png(path, chunks)) {
        return false;
    }
    const PngChunk *ihdr = find_chunk(chunks, "IHDR");
    if (ihdr == nullptr || ihdr->data.size() < 13 || ihdr->data[9] != expected_color_type) {
        return false;
    }
    out_w = read_be32(ihdr->data.data());
    out_h = read_be32(ihdr->data.data() + 4);
    out_bd = ihdr->data[8];
    if (out_w == 0 || out_h == 0 || (out_bd != 8 && out_bd != 16)) {
        return false;
    }
    std::vector<uint8_t> zlib_stream;
    for (const auto &c : chunks) {
        if (c.type == "IDAT") {
            zlib_stream.insert(zlib_stream.end(), c.data.begin(), c.data.end());
        }
    }
    const uint32_t channels = (expected_color_type == 0) ? 1u : 3u;
    const uint32_t bpp = ((out_bd == 16) ? 2u : 1u) * channels;
    const size_t row_bytes = static_cast<size_t>(out_w) * bpp;
    const size_t raw_bytes = (row_bytes + 1u) * out_h;
    std::vector<uint8_t> inflated(raw_bytes);
    mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
    if (mz_uncompress(inflated.data(), &dst_len, zlib_stream.data(), static_cast<mz_ulong>(zlib_stream.size())) != MZ_OK ||
        dst_len != raw_bytes) {
        return false;
    }

    auto paeth_pred = [](uint8_t a, uint8_t b, uint8_t c) -> uint8_t {
        const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
        const int pa = std::abs(p - static_cast<int>(a));
        const int pb = std::abs(p - static_cast<int>(b));
        const int pc = std::abs(p - static_cast<int>(c));
        if (pa <= pb && pa <= pc) return a;
        if (pb <= pc) return b;
        return c;
    };

    out_pixels.assign(row_bytes * out_h, 0);
    for (uint32_t y = 0; y < out_h; ++y) {
        const uint8_t *src = inflated.data() + static_cast<size_t>(y) * (row_bytes + 1u);
        const uint8_t ft = src[0];
        const uint8_t *filt = src + 1;
        uint8_t *dst = out_pixels.data() + static_cast<size_t>(y) * row_bytes;
        const uint8_t *prev = (y > 0) ? (dst - row_bytes) : nullptr;
        for (size_t i = 0; i < row_bytes; ++i) {
            const uint8_t a = (i >= bpp) ? dst[i - bpp] : 0;
            const uint8_t b = prev ? prev[i] : 0;
            const uint8_t c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            uint8_t pred = 0;
            switch (ft) {
            case 0: pred = 0; break;
            case 1: pred = a; break;
            case 2: pred = b; break;
            case 3: pred = static_cast<uint8_t>((static_cast<unsigned>(a) + static_cast<unsigned>(b)) >> 1); break;
            case 4: pred = paeth_pred(a, b, c); break;
            default: return false;
            }
            dst[i] = static_cast<uint8_t>(filt[i] + pred);
        }
    }
    return true;
}

} // namespace

void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

int failure_count() {
    return g_failures;
}

uint32_t read_be32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint16_t read_be16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

bool parse_png(const std::filesystem::path &path, std::vector<PngChunk> &chunks) {
    const std::vector<uint8_t> bytes = read_file_bytes(path);
    if (bytes.empty()) return false;

    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), kSig, 8) != 0) return false;

    size_t pos = 8;
    while (pos + 12 <= bytes.size()) {
        const uint32_t len = read_be32(bytes.data() + pos);
        const uint8_t *type = bytes.data() + pos + 4;
        if (pos + 12 + len > bytes.size()) return false;
        const uint32_t stored_crc = read_be32(bytes.data() + pos + 8 + len);
        const uint32_t calc_crc = static_cast<uint32_t>(
            mz_crc32(MZ_CRC32_INIT, type, static_cast<mz_ulong>(len + 4)));
        if (stored_crc != calc_crc) {
            std::fprintf(stderr, "CRC mismatch in chunk %.4s\n", type);
            return false;
        }
        PngChunk c;
        c.type.assign(reinterpret_cast<const char *>(type), 4);
        c.data.assign(bytes.data() + pos + 8, bytes.data() + pos + 8 + len);
        chunks.push_back(std::move(c));
        pos += 12 + len;
    }
    return !chunks.empty() && chunks.back().type == "IEND";
}

const PngChunk *find_chunk(const std::vector<PngChunk> &chunks, const char *name) {
    for (const auto &c : chunks) {
        if (c.type == name) return &c;
    }
    return nullptr;
}

bool decode_png_rgb_for_test(
    const std::filesystem::path &path,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels) {
    return decode_png_with_type_for_test(path, 2, out_w, out_h, out_bd, out_pixels);
}

bool decode_png_gray_for_test(
    const std::filesystem::path &path,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels) {
    return decode_png_with_type_for_test(path, 0, out_w, out_h, out_bd, out_pixels);
}

bool has_valid_jxl_signature(const std::vector<uint8_t> &b) {
    static constexpr uint8_t kContainerSig[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    return (b.size() > 16 && b[0] == 0xFF && b[1] == 0x0A) ||
           (b.size() > 24 && std::memcmp(b.data(), kContainerSig, 12) == 0);
}

std::filesystem::path make_unique_test_dir(const wchar_t *suite_name) {
    static std::atomic<uint64_t> seq{0};
    const uint64_t id = seq.fetch_add(1u, std::memory_order_relaxed);
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    const DWORD pid = GetCurrentProcessId();
    for (uint64_t attempt = 0; attempt < 1000u; ++attempt) {
        const std::wstring name =
            std::wstring(suite_name) + L"_" +
            std::to_wstring(pid) + L"_" +
            std::to_wstring(id) + L"_" +
            std::to_wstring(attempt);
        const std::filesystem::path cand = base / name;
        if (CreateDirectoryW(long_io_path(cand, true).c_str(), nullptr) != 0) {
            return cand;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            return cand;
        }
    }
    return base / (std::wstring(suite_name) + L"_" + std::to_wstring(pid) + L"_" + std::to_wstring(id));
}

std::filesystem::path long_io_path(const std::filesystem::path &path, bool force_prefix) {
    const std::wstring &raw = path.native();
    if (raw.empty() || raw.rfind(L"\\\\?\\", 0) == 0 || raw.rfind(L"\\\\.\\", 0) == 0) {
        return path;
    }
    const DWORD needed = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return path;
    }
    std::wstring full(needed, L'\0');
    const DWORD written = GetFullPathNameW(raw.c_str(), needed, full.data(), nullptr);
    if (written == 0 || written >= needed) {
        return path;
    }
    full.resize(written);
    if ((!force_prefix && full.size() < 248u) ||
        full.rfind(L"\\\\?\\", 0) == 0 || full.rfind(L"\\\\.\\", 0) == 0) {
        return path;
    }
    if (full.size() >= 2u && full[0] == L'\\' && full[1] == L'\\') {
        return std::filesystem::path(L"\\\\?\\UNC\\" + full.substr(2));
    }
    if (full.size() >= 2u && full[1] == L':') {
        return std::filesystem::path(L"\\\\?\\" + full);
    }
    return path;
}

bool path_exists_long(const std::filesystem::path &path) {
    const std::filesystem::path io = long_io_path(path);
    return GetFileAttributesW(io.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void remove_tree_long(const std::filesystem::path &dir) {
    std::error_code ec;
    std::filesystem::remove_all(long_io_path(dir, true), ec);
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path &path) {
    const std::filesystem::path io = long_io_path(path);
    FILE *f = _wfopen(io.c_str(), L"rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(sz > 0 ? static_cast<size_t>(sz) : 0u);
    if (!bytes.empty()) {
        std::fread(bytes.data(), 1, bytes.size(), f);
    }
    std::fclose(f);
    return bytes;
}

bool decode_jxl_for_test(
    const std::filesystem::path &path,
    JxlBasicInfo &out_info,
    JxlColorEncoding &out_ce,
    std::vector<uint16_t> &out_pixels_u16) {
    const auto bytes = read_file_bytes(path);
    if (bytes.empty()) {
        return false;
    }
    JxlDecoder *dec = JxlDecoderCreate(nullptr);
    if (dec == nullptr) {
        return false;
    }
    struct Guard {
        JxlDecoder *d = nullptr;
        ~Guard() { if (d) JxlDecoderDestroy(d); }
    } guard{dec};

    if (JxlDecoderSubscribeEvents(
            dec,
            JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS) {
        return false;
    }
    if (JxlDecoderSetKeepOrientation(dec, JXL_TRUE) != JXL_DEC_SUCCESS) {
        return false;
    }
    if (JxlDecoderSetInput(dec, bytes.data(), bytes.size()) != JXL_DEC_SUCCESS) {
        return false;
    }
    JxlDecoderCloseInput(dec);

    JxlPixelFormat fmt{};
    fmt.num_channels = 3;
    fmt.data_type = JXL_TYPE_UINT16;
    fmt.endianness = JXL_LITTLE_ENDIAN;
    fmt.align = 0;

    bool got_info = false;
    bool got_color = false;
    bool got_image = false;
    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
        if (st == JXL_DEC_BASIC_INFO) {
            if (JxlDecoderGetBasicInfo(dec, &out_info) != JXL_DEC_SUCCESS) {
                return false;
            }
            got_info = true;
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            if (JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &out_ce) != JXL_DEC_SUCCESS) {
                return false;
            }
            got_color = true;
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            size_t out_bytes = 0;
            if (JxlDecoderImageOutBufferSize(dec, &fmt, &out_bytes) != JXL_DEC_SUCCESS) {
                return false;
            }
            out_pixels_u16.resize((out_bytes + 1u) / 2u);
            if (JxlDecoderSetImageOutBuffer(dec, &fmt, out_pixels_u16.data(), out_bytes) != JXL_DEC_SUCCESS) {
                return false;
            }
            JxlBitDepth bd{};
            bd.type = JXL_BIT_DEPTH_FROM_CODESTREAM;
            if (JxlDecoderSetImageOutBitDepth(dec, &bd) != JXL_DEC_SUCCESS) {
                return false;
            }
        } else if (st == JXL_DEC_FULL_IMAGE) {
            got_image = true;
        } else if (st == JXL_DEC_SUCCESS) {
            break;
        } else {
            return false;
        }
    }
    return got_info && got_color && got_image;
}

RawCaptureData make_test_hdr_image(uint32_t w, uint32_t h) {
    using namespace su::color;
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 10; // RGBA16F
    raw.color_kind = SourceColorKind::ScRgb;
    raw.pixel_stride = 8;
    raw.row_stride = w * 8;
    raw.pixels.resize(static_cast<size_t>(w) * h * 8);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float t = (w > 1u) ? (static_cast<float>(x) / static_cast<float>(w - 1)) : 0.0f;
            float nits = t * 1000.0f;
            if (x == 0 && y == 0) nits = 203.0f;
            if (x == 1 && y == 0) nits = 1000.0f;
            const float scrgb = nits / kScRgbUnitNits;

            uint16_t px[4] = {
                float_to_half(scrgb),
                float_to_half(scrgb),
                float_to_half(scrgb),
                float_to_half(1.0f)};
            if (x == 2 && y == 0) {
                px[0] = 0x7E00u;
            }
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 8, px, 8);
        }
    }
    return raw;
}

RawCaptureData make_test_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind) {
    using namespace su::color;
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 24; // RGB10A2
    raw.color_kind = kind;
    raw.pixel_stride = 4;
    raw.row_stride = w * 4;
    raw.pixels.resize(static_cast<size_t>(w) * h * 4);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float t = (w > 1u) ? (static_cast<float>(x) / static_cast<float>(w - 1)) : 0.0f;
            uint32_t r = 0, g = 0, b = 0;
            if (kind == SourceColorKind::Hdr10Pq) {
                const float nits = (x == 0 && y == 0) ? 203.0f : ((x == 1 && y == 0) ? 1000.0f : t * 1000.0f);
                const float pq = nits_to_pq(nits);
                r = g = b = static_cast<uint32_t>(std::clamp(std::lround(pq * 1023.0f), 0L, 1023L));
            } else {
                r = static_cast<uint32_t>(std::clamp(std::lround(t * 1023.0f), 0L, 1023L));
                g = static_cast<uint32_t>(std::clamp(std::lround(t * 0.5f * 1023.0f), 0L, 1023L));
                b = 512u;
            }
            const uint32_t packed = (3u << 30) | (b << 20) | (g << 10) | r;
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 4, &packed, 4);
        }
    }
    return raw;
}

RawCaptureData make_textured_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind) {
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 24;
    raw.color_kind = kind;
    raw.pixel_stride = 4;
    raw.row_stride = w * 4;
    raw.pixels.resize(static_cast<size_t>(w) * h * 4);
    uint32_t state = 0x12345678u;
    auto next_u32 = [&]() -> uint32_t {
        state = state * 1664525u + 1013904223u;
        return state;
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float u = (w > 1u) ? (static_cast<float>(x) / static_cast<float>(w - 1)) : 0.0f;
            const float v = (h > 1u) ? (static_cast<float>(y) / static_cast<float>(h - 1)) : 0.0f;
            const uint32_t noise = (next_u32() >> 26) & 63u;
            uint32_t r = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(u * 900.0f)) + static_cast<int>(noise), 0, 1023));
            uint32_t g = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(v * 820.0f)) + static_cast<int>(noise >> 1), 0, 1023));
            uint32_t b = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround((1.0f - u) * 760.0f)) + static_cast<int>((noise * 3u) & 63u), 0, 1023));
            const uint32_t packed = (3u << 30) | (b << 20) | (g << 10) | r;
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 4, &packed, 4);
        }
    }
    return raw;
}

} // namespace su::test

int main() {
    su::test::run_color_math_tests();
    su::test::run_encoders_core_tests();
    su::test::run_exr_and_depth_tests();
    su::test::run_config_hotkey_tests();
    su::test::run_encoder_edge_tests();
    if (su::test::failure_count() != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", su::test::failure_count());
        return 1;
    }
    std::printf("All Screenshots Unchained math & encoder tests passed.\n");
    return 0;
}
