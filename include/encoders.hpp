#pragma once

#include "config.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace su {

enum class EncodeErrorStage : int {
    None = 0,
    TempFileOpen,
    FileWrite,
    AtomicRename,
    CodecEncode,
    InvalidInput,
    OutOfMemory,
};

struct RawCaptureData {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dxgi_format = 0; // 10=RGBA16F, 24=RGB10A2, 240=BGR10A2, 28/29=RGBA8, 87/91=BGRA8
    SourceColorKind color_kind = SourceColorKind::Srgb;
    bool sdr_is_linear = false;
    std::vector<uint8_t> pixels; // Tightly packed rows
    uint32_t pixel_stride = 0;
    uint32_t row_stride = 0;
    std::vector<float> depth_z;  // Linear [0, 1]
};

struct CaptureEncodeOptions {
    ExportFormat export_format = ExportFormat::PngHdr16;
    ExrCompression exr_compression = ExrCompression::Piz;
    JxlQuality jxl_quality = JxlQuality::Balanced;
    ExrPrimaries exr_primaries = ExrPrimaries::Rec2020;
    bool include_depth = false;
    SdrCopyFormat sdr_copy_format = SdrCopyFormat::Png;
    SdrCopyDepth sdr_copy_depth = SdrCopyDepth::Bits8;
    ToneCurve tone_curve = ToneCurve::Neutral;
    float exposure_ev = 0.0f;
    float paper_white_nits = 203.0f;
    float reported_peak_nits = 1000.0f;
    float reported_min_nits = 0.005f;
    bool dithering = true;
    std::filesystem::path output_path;
};

struct EncodeStats {
    uint64_t primary_bytes = 0;
    uint64_t sdr_copy_bytes = 0;
    float max_cll_nits = 0.0f;
    float max_fall_nits = 0.0f;
    float elapsed_seconds = 0.0f;
    std::string sdr_copy_error;
    EncodeErrorStage error_stage = EncodeErrorStage::None;
    uint32_t last_os_error = 0;
    std::filesystem::path written_primary_path;
    std::filesystem::path written_sdr_copy_path;
    std::filesystem::path written_depth_path;
    uint64_t depth_copy_bytes = 0;
    std::string depth_copy_error;
    bool wrote_depth_z = false;
};

bool encode_png_rgb(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    uint8_t bit_depth,
    const uint8_t *rgb_data,
    bool write_srgb_chunk,
    bool write_hdr_chunks,
    float max_cll_nits,
    float max_fall_nits,
    float reported_peak_nits,
    float reported_min_nits,
    std::string &error,
    uint32_t max_threads = 8u);

bool encode_and_write_capture(
    const RawCaptureData &raw,
    const CaptureEncodeOptions &opts,
    const uint8_t *blue_noise_512x256_rgba,
    EncodeStats &stats,
    std::string &error);

} // namespace su
