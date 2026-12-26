#include "test_common.hpp"
#include "color_math.hpp"

#include <miniz.h>

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_PIZ 1
#include <tinyexr.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace su::test {

using namespace su::color;

void run_encoder_edge_tests() {
    const std::filesystem::path tmp_dir = make_unique_test_dir(L"su_unit_tests_edges");
    std::error_code ec;
    {
        // Partial filename collision: when only primary already exists, all outputs advance to _1 together.
        RawCaptureData part_raw = make_test_hdr_image(16, 8);
        part_raw.depth_z.assign(16u * 8u, 0.5f);
        const std::filesystem::path p_hdr = tmp_dir / L"partial_hdr.png";
        const std::filesystem::path p_sdr = tmp_dir / L"partial_sdr.png";
        const std::filesystem::path p_depth = tmp_dir / L"partial_depth.png";
        const std::filesystem::path p_hdr_1 = tmp_dir / L"partial_hdr_1.png";
        const std::filesystem::path p_sdr_1 = tmp_dir / L"partial_sdr_1.png";
        const std::filesystem::path p_depth_1 = tmp_dir / L"partial_depth_1.png";

        CaptureEncodeOptions seed_opts;
        seed_opts.export_format = ExportFormat::PngHdr16;
        seed_opts.sdr_copy_format = SdrCopyFormat::Off;
        seed_opts.include_depth = false;
        seed_opts.output_path = p_hdr;
        EncodeStats st_seed{};
        std::string err_seed;
        check(encode_and_write_capture(part_raw, seed_opts, nullptr, st_seed, err_seed), err_seed.c_str());
        check(std::filesystem::exists(p_hdr) && !std::filesystem::exists(p_sdr) && !std::filesystem::exists(p_depth),
              "Partial collision test seeded primary file only");

        CaptureEncodeOptions grp_opts;
        grp_opts.export_format = ExportFormat::PngHdr16;
        grp_opts.sdr_copy_format = SdrCopyFormat::Png;
        grp_opts.include_depth = true;
        grp_opts.output_path = p_hdr;
        EncodeStats st_grp{};
        std::string err_grp;
        check(encode_and_write_capture(part_raw, grp_opts, nullptr, st_grp, err_grp), err_grp.c_str());
        check(st_grp.written_primary_path == p_hdr_1 &&
              st_grp.written_sdr_copy_path == p_sdr_1 &&
              st_grp.written_depth_path == p_depth_1 &&
              !std::filesystem::exists(p_sdr) &&
              !std::filesystem::exists(p_depth),
              "Partial collision keeps primary, SDR and depth suffixes coordinated at _1");
    }

    remove_tree_long(tmp_dir);
    std::filesystem::create_directories(tmp_dir, ec);

    EncodeStats stats{};
    std::string err;

    {
        RawCaptureData raw8;
        raw8.width = 64;
        raw8.height = 16;
        raw8.dxgi_format = 28; // RGBA8
        raw8.color_kind = SourceColorKind::Srgb;
        raw8.pixel_stride = 4;
        raw8.row_stride = 64 * 4;
        raw8.pixels.resize(64u * 16u * 4u);
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            raw8.pixels[i * 4 + 0] = static_cast<uint8_t>((i * 7u) & 0xFFu);
            raw8.pixels[i * 4 + 1] = static_cast<uint8_t>((i * 13u) & 0xFFu);
            raw8.pixels[i * 4 + 2] = static_cast<uint8_t>((i * 29u) & 0xFFu);
            raw8.pixels[i * 4 + 3] = 255u;
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.dithering = true;
        opts.output_path = tmp_dir / L"exact_sdr.png";
        check(encode_and_write_capture(raw8, opts, nullptr, stats, err), err.c_str());
        check(stats.sdr_copy_bytes == 0, "SDR capture suppresses companion copy");
        check(!std::filesystem::exists(tmp_dir / L"exact_sdr_sdr.png"), "No companion _sdr file created for SDR source");

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "8-bit SDR PNG valid");
        const PngChunk *idat = find_chunk(chunks, "IDAT");
        check(idat != nullptr, "8-bit SDR PNG has IDAT");
        if (idat) {
            const size_t row_bytes = raw8.width * 3u;
            const size_t raw_bytes = (row_bytes + 1u) * raw8.height;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "8-bit SDR IDAT uncompress");
            check(inflated[1] == raw8.pixels[0] && inflated[2] == raw8.pixels[1] && inflated[3] == raw8.pixels[2],
                  "8-bit SDR pixel 0 bit-exact despite dithering=true");
            const uint8_t ft = inflated[0];
            uint8_t prev_r = 0, prev_g = 0, prev_b = 0;
            bool all_exact = true;
            for (uint32_t x = 0; x < raw8.width; ++x) {
                uint8_t r = inflated[1 + x * 3 + 0];
                uint8_t g = inflated[1 + x * 3 + 1];
                uint8_t b = inflated[1 + x * 3 + 2];
                if (ft == 1 || ft == 4) {
                    r = static_cast<uint8_t>(r + prev_r);
                    g = static_cast<uint8_t>(g + prev_g);
                    b = static_cast<uint8_t>(b + prev_b);
                }
                if (r != raw8.pixels[x * 4 + 0] || g != raw8.pixels[x * 4 + 1] || b != raw8.pixels[x * 4 + 2]) {
                    all_exact = false;
                    break;
                }
                prev_r = r;
                prev_g = g;
                prev_b = b;
            }
            check(all_exact, "8-bit SDR row 0 bit-exact without dither noise");
        }
    }

    {
        RawCaptureData raw10_lin;
        raw10_lin.width = 64;
        raw10_lin.height = 16;
        raw10_lin.dxgi_format = 24;
        raw10_lin.color_kind = SourceColorKind::Srgb;
        raw10_lin.sdr_is_linear = true;
        raw10_lin.pixel_stride = 4;
        raw10_lin.row_stride = 64 * 4;
        raw10_lin.pixels.resize(64u * 16u * 4u);
        const uint32_t q18 = static_cast<uint32_t>(std::lround(0.18f * 1023.0f));
        const uint32_t packed = (3u << 30) | (q18 << 20) | (q18 << 10) | q18;
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw10_lin.pixels.data() + i * 4u, &packed, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = false;
        opts.output_path = tmp_dir / L"upg_10bit_lin.png";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Upgraded 10-bit linear PNG valid");
        const PngChunk *idat = find_chunk(chunks, "IDAT");
        check(idat != nullptr, "Upgraded 10-bit linear PNG IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Upgraded 10-bit linear IDAT uncompress");
            const uint8_t r0 = inflated[1];
            check(r0 >= 114 && r0 <= 122, "Upgraded 10-bit linear 0.18 encodes to sRGB ~118 (not 46)");
        }

        opts.export_format = ExportFormat::PngSdr16;
        opts.output_path = tmp_dir / L"upg_10bit_lin16.png";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "Upgraded 10-bit linear PNG16 valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 6u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Upgraded 10-bit linear PNG16 IDAT uncompress");
            const uint16_t r16 = read_be16(&inflated[1]);
            check(r16 >= 29500 && r16 <= 31000, "Upgraded 10-bit linear 0.18 encodes to 16-bit sRGB ~30270");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"upg_10bit_lin.jxl";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());
        const auto jb = read_file_bytes(opts.output_path);
        check(jb.size() > 16 && jb[0] == 0xFF && jb[1] == 0x0A, "Upgraded 10-bit linear JXL codestream valid");

        RawCaptureData raw_fp16_lin;
        raw_fp16_lin.width = 64;
        raw_fp16_lin.height = 16;
        raw_fp16_lin.dxgi_format = 10;
        raw_fp16_lin.color_kind = SourceColorKind::Srgb;
        raw_fp16_lin.sdr_is_linear = true;
        raw_fp16_lin.pixel_stride = 8;
        raw_fp16_lin.row_stride = 64 * 8;
        raw_fp16_lin.pixels.resize(64u * 16u * 8u);
        const uint16_t h18 = float_to_half(0.18f);
        const uint16_t h1 = float_to_half(1.0f);
        const uint16_t px_fp16[4] = {h18, h18, h18, h1};
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw_fp16_lin.pixels.data() + i * 8u, px_fp16, 8);
        }
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"native_fp16_lin.png";
        check(encode_and_write_capture(raw_fp16_lin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "Native FP16 linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Native FP16 linear IDAT uncompress");
            check(inflated[1] >= 114 && inflated[1] <= 122, "Native FP16 linear 0.18 encodes to sRGB ~118");
        }

        RawCaptureData raw10_nonlin = raw10_lin;
        raw10_nonlin.sdr_is_linear = false;
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"nonlin_10bit.png";
        check(encode_and_write_capture(raw10_nonlin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "10-bit non-linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "10-bit non-linear IDAT uncompress");
            check(inflated[1] >= 42 && inflated[1] <= 50, "10-bit sdr_is_linear=false preserves 0.18 (~46)");
        }

        RawCaptureData raw_fp16_nonlin = raw_fp16_lin;
        raw_fp16_nonlin.sdr_is_linear = false;
        opts.output_path = tmp_dir / L"nonlin_fp16.png";
        check(encode_and_write_capture(raw_fp16_nonlin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "FP16 non-linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "FP16 non-linear IDAT uncompress");
            check(inflated[1] >= 42 && inflated[1] <= 50, "FP16 sdr_is_linear=false preserves 0.18 (~46)");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"native_fp16_lin.jxl";
        check(encode_and_write_capture(raw_fp16_lin, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo fp16_info{};
            JxlColorEncoding fp16_ce{};
            std::vector<uint16_t> fp16_px;
            check(decode_jxl_for_test(opts.output_path, fp16_info, fp16_ce, fp16_px), "FP16 linear JXL12 decode");
            check(fp16_info.bits_per_sample == 12 && fp16_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "FP16 sdr_is_linear=true encodes 12-bit sRGB JXL");
        }

        const uint32_t q_srgb = static_cast<uint32_t>(
            std::lround(linear_to_srgb_scalar(static_cast<float>(q18) / 1023.0f) * 1023.0f));
        const uint32_t packed_srgb = (3u << 30) | (q_srgb << 20) | (q_srgb << 10) | q_srgb;
        RawCaptureData raw10_srgb = raw10_nonlin;
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw10_srgb.pixels.data() + i * 4u, &packed_srgb, 4);
        }
        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"upg_10bit_srgb_ref.jxl";
        check(encode_and_write_capture(raw10_srgb, opts, nullptr, stats, err), err.c_str());
        const auto jxl_srgb_ref = read_file_bytes(opts.output_path);
        opts.output_path = tmp_dir / L"upg_10bit_nonlin_018.jxl";
        check(encode_and_write_capture(raw10_nonlin, opts, nullptr, stats, err), err.c_str());
        const auto jxl_nonlin = read_file_bytes(opts.output_path);
        {
            JxlBasicInfo lin_info{}, srgb_info{};
            JxlColorEncoding lin_ce{}, srgb_ce{};
            std::vector<uint16_t> lin_px, srgb_px;
            check(decode_jxl_for_test(tmp_dir / L"upg_10bit_lin.jxl", lin_info, lin_ce, lin_px),
                  "Upgraded 10-bit linear JXL decode");
            check(lin_info.bits_per_sample == 12 && lin_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "Upgraded 10-bit linear JXL upgrades to 12-bit sRGB for shadow precision");
            const int exp12 = static_cast<int>(std::lround(
                linear_to_srgb_scalar(static_cast<float>(q18) / 1023.0f) * 4095.0f));
            check(!lin_px.empty() && std::abs(static_cast<int>(lin_px[0]) - exp12) <= 6,
                  "Upgraded 10-bit linear JXL pixel value matches sRGB(0.18) at 12-bit");
            check(decode_jxl_for_test(tmp_dir / L"upg_10bit_srgb_ref.jxl", srgb_info, srgb_ce, srgb_px),
                  "10-bit non-linear sRGB JXL decode");
            check(srgb_info.bits_per_sample == 10, "Non-linear 10-bit sRGB JXL stays 10-bit");
        }
        check(jxl_srgb_ref != jxl_nonlin, "Non-linear 10-bit JXL differentiates sRGB vs linear values");

        const RawCaptureData raw_mt = make_test_hdr_image(32, 160);
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"mt_160_png.png";
        check(encode_and_write_capture(raw_mt, opts, nullptr, stats, err), err.c_str());
        check(stats.primary_bytes > 0 && stats.sdr_copy_bytes > 0 && stats.sdr_copy_error.empty(),
              "Multithreaded height >= 128 PNG+PNG companion succeeds");

        opts.sdr_copy_format = SdrCopyFormat::Jxl;
        opts.sdr_copy_depth = SdrCopyDepth::Bits12;
        opts.output_path = tmp_dir / L"mt_160_jxl.png";
        check(encode_and_write_capture(raw_mt, opts, nullptr, stats, err), err.c_str());
        check(stats.primary_bytes > 0 && stats.sdr_copy_bytes > 0 && stats.sdr_copy_error.empty(),
              "Multithreaded height >= 128 PNG+JXL companion succeeds");
    }

    {
        const RawCaptureData raw_hdr = make_test_hdr_image(64, 16);
        const std::filesystem::path uni_dir = tmp_dir / L"\u0421\u043a\u0440\u0456\u043d\u0448\u043e\u0442\u0438";
        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.png";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Unicode Cyrillic path PNG valid");

        opts.export_format = ExportFormat::JxlHdr;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.jxl";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        const auto jb = read_file_bytes(opts.output_path);
        check(jb.size() > 16 && jb[0] == 0xFF && jb[1] == 0x0A, "Unicode Cyrillic path JXL valid");

        opts.export_format = ExportFormat::ExrHdr16;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.exr";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        const std::string exr_u8 = path_to_utf8(opts.output_path);
        EXRVersion ver{};
        check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS, "Unicode Cyrillic path EXR valid");
    }

    {
        RawCaptureData raw_bright = make_test_hdr_image(64, 16);
        const uint16_t h_max = float_to_half(500000.0f / kScRgbUnitNits);
        const uint16_t h_one = float_to_half(1.0f);
        const uint16_t bright_px[4] = {h_max, h_max, h_max, h_one};
        std::memcpy(raw_bright.pixels.data(), bright_px, 8);

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.reported_peak_nits = 4000.0f;
        opts.output_path = tmp_dir / L"mdcv_clamp.png";
        check(encode_and_write_capture(raw_bright, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "mDCV clamp PNG valid");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 100000000u, "mDCV max clamped at 10000 nits without overflow");
        check(clli && read_be32(clli->data.data()) == 100000000u, "cLLI max clamped at 10000 nits");

        const RawCaptureData raw_1000 = make_test_hdr_image(64, 16);
        opts.output_path = tmp_dir / L"mdcv_4000.png";
        check(encode_and_write_capture(raw_1000, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "mDCV 4000 nits PNG valid");
        mdcv = find_chunk(chunks, "mDCV");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 40000000u, "mDCV reflects reported_peak_nits = 4000");
    }

    {
        const RawCaptureData raw_hdr = make_test_hdr_image(64, 16);
        std::filesystem::create_directories(tmp_dir / L"fail_comp_sdr.png", ec);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"fail_comp_hdr.png";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), "Primary PNG still succeeds on companion error");
        check(stats.sdr_copy_bytes == 0 && !stats.sdr_copy_error.empty(), "Companion SDR write error surfaced in EncodeStats");
    }

    {
        std::vector<uint8_t> synth_bn(512u * 256u * 4u);
        uint32_t rng = 0xCAFEBABEu;
        for (size_t i = 0; i < synth_bn.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            synth_bn[i] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
        }
        RawCaptureData raw_blk = make_test_hdr10_image(32, 16, SourceColorKind::Srgb);
        std::memset(raw_blk.pixels.data(), 0, 4);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.output_path = tmp_dir / L"dither_black_keep.png";
        check(encode_and_write_capture(raw_blk, opts, synth_bn.data(), stats, err), err.c_str());
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Blue-noise dithered PNG valid");
        const PngChunk *idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (32u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Blue-noise dithered IDAT uncompress");
            check(inflated[1] == 0 && inflated[2] == 0 && inflated[3] == 0,
                  "CPU TPDF blue-noise dither preserves exact (0,0,0) pure black");
        }

        RawCaptureData raw_bgra;
        raw_bgra.width = 16;
        raw_bgra.height = 8;
        raw_bgra.dxgi_format = 87;
        raw_bgra.color_kind = SourceColorKind::Srgb;
        raw_bgra.pixel_stride = 4;
        raw_bgra.row_stride = 16 * 4;
        raw_bgra.pixels.resize(16u * 8u * 4u);
        for (size_t i = 0; i < 16u * 8u; ++i) {
            raw_bgra.pixels[i * 4 + 0] = 0u;
            raw_bgra.pixels[i * 4 + 1] = 0u;
            raw_bgra.pixels[i * 4 + 2] = 255u;
            raw_bgra.pixels[i * 4 + 3] = 255u;
        }
        opts.output_path = tmp_dir / L"bgra8_red.png";
        check(encode_and_write_capture(raw_bgra, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "BGRA8 PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (16u * 3u + 1u) * 8u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "BGRA8 IDAT uncompress");
            check(inflated[1] == 255 && inflated[2] == 0 && inflated[3] == 0, "BGRA8 preserves Red channel order");
        }

        RawCaptureData raw_bgr10;
        raw_bgr10.width = 16;
        raw_bgr10.height = 8;
        raw_bgr10.dxgi_format = 240;
        raw_bgr10.color_kind = SourceColorKind::Srgb;
        raw_bgr10.pixel_stride = 4;
        raw_bgr10.row_stride = 16 * 4;
        raw_bgr10.pixels.resize(16u * 8u * 4u);
        const uint32_t packed_blue = (3u << 30) | 1023u;
        for (size_t i = 0; i < 16u * 8u; ++i) {
            std::memcpy(raw_bgr10.pixels.data() + i * 4u, &packed_blue, 4);
        }
        opts.output_path = tmp_dir / L"bgr10_blue.png";
        check(encode_and_write_capture(raw_bgr10, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "B10G10R10A2 PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (16u * 3u + 1u) * 8u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "B10G10R10A2 IDAT uncompress");
            check(inflated[1] == 0 && inflated[2] == 0 && inflated[3] == 255, "B10G10R10A2 preserves Blue channel order");
        }
    }

    {
        const RawCaptureData raw_odd = make_test_hdr_image(64, 33);
        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"odd_33.png";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height PNG succeeds");

        opts.export_format = ExportFormat::JxlHdr;
        opts.output_path = tmp_dir / L"odd_33.jxl";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height JXL succeeds");

        opts.export_format = ExportFormat::ExrHdr16;
        opts.output_path = tmp_dir / L"odd_33.exr";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height EXR succeeds");

        RawCaptureData bad_raw = raw_odd;
        bad_raw.pixels.resize(16u);
        std::string bad_err;
        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"truncated_should_fail.png";
        check(!encode_and_write_capture(bad_raw, opts, nullptr, stats, bad_err) && !bad_err.empty(),
              "Truncated pixels buffer cleanly rejected with error");
    }

    {
        check(is_high_bit_depth_format(reshade::api::format::b10g10r10a2_unorm),
              "is_high_bit_depth_format recognizes b10g10r10a2_unorm");
        Settings s_bgr = default_settings();
        check(resolve_effective_export_format(s_bgr, false, reshade::api::format::b10g10r10a2_unorm) == ExportFormat::PngSdr16,
              "b10g10r10a2_unorm SDR keeps PngSdr16");
        s_bgr.sdr_export_format = ExportFormat::JxlSdr12;
        check(resolve_effective_export_format(s_bgr, false, reshade::api::format::b10g10r10a2_unorm) == ExportFormat::JxlSdr12,
              "b10g10r10a2_unorm SDR keeps JxlSdr12");

        const uint32_t qr = static_cast<uint32_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
        const uint32_t qg = static_cast<uint32_t>(std::lround(nits_to_pq(18.0f) * 1023.0f));
        const uint32_t qb = static_cast<uint32_t>(std::lround(nits_to_pq(406.0f) * 1023.0f));
        const uint32_t packed_bgr10 = (3u << 30) | (qr << 20) | (qg << 10) | qb;

        RawCaptureData bgr_hdr;
        bgr_hdr.width = 32;
        bgr_hdr.height = 16;
        bgr_hdr.dxgi_format = 240;
        bgr_hdr.color_kind = SourceColorKind::Hdr10Pq;
        bgr_hdr.pixel_stride = 4;
        bgr_hdr.row_stride = 32 * 4;
        bgr_hdr.pixels.resize(32u * 16u * 4u);
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(bgr_hdr.pixels.data() + i * 4u, &packed_bgr10, 4);
        }

        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"bgr10_hdr16.png";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16,
                  "B10G10R10A2 HDR16 PNG decodes");
            const uint16_t r16 = read_be16(&px[0]);
            const uint16_t g16 = read_be16(&px[2]);
            const uint16_t b16 = read_be16(&px[4]);
            const uint16_t exp_r = static_cast<uint16_t>((qr * 65535u + 511u) / 1023u);
            const uint16_t exp_g = static_cast<uint16_t>((qg * 65535u + 511u) / 1023u);
            const uint16_t exp_b = static_cast<uint16_t>((qb * 65535u + 511u) / 1023u);
            check(r16 == exp_r && g16 == exp_g && b16 == exp_b,
                  "B10G10R10A2 HDR16 PNG preserves exact R/G/B PQ channel order");
        }

        opts.export_format = ExportFormat::JxlHdr;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.output_path = tmp_dir / L"bgr10_hdr10.jxl";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "B10G10R10A2 HDR10 JXL decode");
            check(info.bits_per_sample == 10 && ce.primaries == JXL_PRIMARIES_2100 &&
                  ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ &&
                  px.size() >= 3 && px[0] == qr && px[1] == qg && px[2] == qb,
                  "B10G10R10A2 HDR10 JXL preserves 10-bit Rec.2100 PQ exact R/G/B");
        }

        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::Rec2020;
        opts.output_path = tmp_dir / L"bgr10_direct_rec2020.exr";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            const std::string exr_u8 = path_to_utf8(opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS &&
                  ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS,
                  "B10G10R10A2 EXR header parse");
            EXRImage img{};
            InitEXRImage(&img);
            const bool img_ok = LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "B10G10R10A2 EXR image load");
            if (img_ok && img.images != nullptr) {
                const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
                const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
                const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
                check(std::fabs(r0 - 1.0f) < 1e-2f &&
                      std::fabs(g0 - (18.0f / 203.0f)) < 5e-3f &&
                      std::fabs(b0 - 2.0f) < 2e-2f,
                      "B10G10R10A2 direct PQ->EXR Rec.2020 preserves exact R/G/B values");
                FreeEXRImage(&img);
            }
            FreeEXRHeader(&hdr);
        }

        RawCaptureData bgr_sdr = bgr_hdr;
        bgr_sdr.color_kind = SourceColorKind::Srgb;
        bgr_sdr.sdr_is_linear = false;
        const uint32_t packed_mid = (3u << 30) | (511u << 20) | (255u << 10) | 767u;
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(bgr_sdr.pixels.data() + i * 4u, &packed_mid, 4);
        }
        opts.export_format = ExportFormat::JxlSdr12;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.output_path = tmp_dir / L"bgr10_sdr10.jxl";
        check(encode_and_write_capture(bgr_sdr, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "B10G10R10A2 SDR10 JXL decode");
            check(info.bits_per_sample == 10 && px.size() >= 3 &&
                  px[0] == 511u && px[1] == 255u && px[2] == 767u,
                  "B10G10R10A2 SDR JXL stays 10-bit with exact R/G/B");
        }
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.output_path = tmp_dir / L"bgr10_sdr8_dither.png";
        check(encode_and_write_capture(bgr_sdr, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 8,
                  "B10G10R10A2 dithered PNG8 decode");
            std::set<uint8_t> red_vals;
            for (size_t i = 0; i < static_cast<size_t>(pw) * ph; ++i) {
                red_vals.insert(px[i * 3u]);
            }
            check(red_vals.size() >= 2u, "B10G10R10A2 8-bit SDR export applies TPDF dithering");
        }
    }

    {
        auto expect_invalid_stride = [&](uint32_t fmt, uint32_t stride, const char *label) {
            RawCaptureData bad;
            bad.width = 16;
            bad.height = 8;
            bad.dxgi_format = fmt;
            bad.color_kind = (fmt == 10) ? SourceColorKind::ScRgb : SourceColorKind::Hdr10Pq;
            bad.pixel_stride = stride;
            bad.row_stride = bad.width * stride;
            bad.pixels.assign(static_cast<size_t>(bad.row_stride) * bad.height, 0);
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::PngHdr16;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.output_path = tmp_dir / L"bad_stride.png";
            EncodeStats bad_stats{};
            std::string bad_err;
            const bool ok = encode_and_write_capture(bad, opts, nullptr, bad_stats, bad_err);
            check(!ok && bad_stats.error_stage == EncodeErrorStage::InvalidInput && !bad_err.empty(), label);
        };
        expect_invalid_stride(10u, 4u, "Reject RGBA16F (10) with pixel_stride=4");
        expect_invalid_stride(24u, 2u, "Reject RGB10A2 (24) with pixel_stride=2");
        expect_invalid_stride(24u, 8u, "Reject RGB10A2 (24) with pixel_stride=8");
        expect_invalid_stride(240u, 2u, "Reject BGR10A2 (240) with pixel_stride=2");
        expect_invalid_stride(240u, 8u, "Reject BGR10A2 (240) with pixel_stride=8");
        expect_invalid_stride(28u, 2u, "Reject RGBA8 (28) with pixel_stride=2");
    }

    {
        std::vector<uint8_t> synth_bn(512u * 256u * 4u);
        uint32_t rng = 0xDEADBEEFu;
        for (size_t i = 0; i < synth_bn.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            synth_bn[i] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
        }
        RawCaptureData white10;
        white10.width = 64;
        white10.height = 32;
        white10.dxgi_format = 24;
        white10.color_kind = SourceColorKind::Srgb;
        white10.pixel_stride = 4;
        white10.row_stride = 64 * 4;
        white10.pixels.resize(64u * 32u * 4u);
        const uint32_t packed_white = 0xFFFFFFFFu;
        for (size_t i = 0; i < 64u * 32u; ++i) {
            std::memcpy(white10.pixels.data() + i * 4u, &packed_white, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"dither_white_keep.png";
        check(encode_and_write_capture(white10, opts, synth_bn.data(), stats, err), err.c_str());

        uint32_t pw = 0, ph = 0;
        uint8_t pbd = 0;
        std::vector<uint8_t> px;
        check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 8,
              "Pure-white dithered PNG8 decode");
        bool all_255 = !px.empty();
        for (uint8_t v : px) {
            if (v != 255u) {
                all_255 = false;
                break;
            }
        }
        check(all_255, "Pure-white 1.0 preserved as exact (255,255,255) under TPDF blue-noise dithering");
    }

    {
        const std::vector<uint8_t> rgb16(16u * 8u * 6u, 0);
        const auto nan_path = tmp_dir / L"nan_meta_hdr.png";
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        check(encode_png_rgb(nan_path, 16, 8, 16, rgb16.data(), false, true, inf, qnan, qnan, qnan, err),
              "encode_png_rgb sanitizes NaN/Inf HDR metadata");
        std::vector<PngChunk> chunks;
        check(parse_png(nan_path, chunks), "NaN-sanitized HDR PNG valid");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 10000u && read_be32(mdcv->data.data() + 20) == 1u,
              "NaN mDCV peak/min safely clamped to finite lower bounds");
        check(clli && read_be32(clli->data.data()) == 0u && read_be32(clli->data.data() + 4) == 0u,
              "Inf/NaN cLLI sanitized to 0");

        const RawCaptureData raw_a = make_test_hdr_image(16, 8);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"no_clobber.png";
        EncodeStats st1{}, st2{};
        check(encode_and_write_capture(raw_a, opts, nullptr, st1, err), err.c_str());
        const auto orig_bytes = read_file_bytes(opts.output_path);
        check(st1.written_primary_path == opts.output_path && st1.error_stage == EncodeErrorStage::None,
              "First capture writes directly to requested output_path");

        check(encode_and_write_capture(raw_a, opts, nullptr, st2, err), err.c_str());
        check(st2.written_primary_path == (tmp_dir / L"no_clobber_1.png") && st2.primary_bytes > 0,
              "Second capture to existing target retries unique _1 suffix without clobbering");
        check(read_file_bytes(opts.output_path) == orig_bytes, "Original file remains untouched");

        const auto dir_collision = tmp_dir / L"dir_target.png";
        std::filesystem::create_directories(dir_collision, ec);
        opts.output_path = dir_collision;
        EncodeStats st_fail{};
        std::string fail_err;
        check(!encode_and_write_capture(raw_a, opts, nullptr, st_fail, fail_err),
              "Directory target collision rejected");
        check(st_fail.error_stage == EncodeErrorStage::AtomicRename && st_fail.last_os_error != 0 &&
              fail_err.find("could not finalize output file") != std::string::npos,
              "Directory target collision reports AtomicRename stage and OS error");
    }

    {
        struct DimCase {
            uint32_t w;
            uint32_t h;
            const wchar_t *tag;
        };
        const DimCase dims[] = {{1u, 1u, L"1x1"}, {7u, 5u, L"7x5"}};
        const ExrCompression exr_comps[3] = {ExrCompression::Piz, ExrCompression::Zip, ExrCompression::Pxr24};
        const wchar_t *exr_tags[3] = {L"piz", L"zip", L"pxr24"};

        for (const DimCase &dc : dims) {
            RawCaptureData dim_raw = make_test_hdr_image(dc.w, dc.h);
            const size_t px_count = static_cast<size_t>(dc.w) * dc.h;
            dim_raw.depth_z.resize(px_count);
            for (size_t i = 0; i < px_count; ++i) {
                dim_raw.depth_z[i] = (i == 0u) ? 0.25f : (static_cast<float>((i % 7u) + 1u) / 8.0f);
            }

            {
                CaptureEncodeOptions opts;
                opts.export_format = ExportFormat::PngSdr8;
                opts.include_depth = true;
                opts.sdr_copy_format = SdrCopyFormat::Off;
                opts.output_path = tmp_dir / (std::wstring(L"dim_") + dc.tag + L"_sdr8.png");
                EncodeStats st{};
                std::string local_err;
                check(encode_and_write_capture(dim_raw, opts, nullptr, st, local_err), local_err.c_str());

                uint32_t pw = 0, ph = 0;
                uint8_t pbd = 0;
                std::vector<uint8_t> px;
                check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) &&
                      pw == dc.w && ph == dc.h && pbd == 8u && px.size() == px_count * 3u,
                      "1x1/odd PNG SDR8 decodes with exact dimensions");

                uint32_t dw = 0, dh = 0;
                uint8_t dbd = 0;
                std::vector<uint8_t> dpx;
                check(st.wrote_depth_z && st.depth_copy_bytes > 0 &&
                      decode_png_gray_for_test(st.written_depth_path, dw, dh, dbd, dpx) &&
                      dw == dc.w && dh == dc.h && dbd == 16u && dpx.size() == px_count * 2u &&
                      read_be16(dpx.data()) == 16384u,
                      "1x1/odd companion gray16 depth PNG decodes accurately");
            }

            for (const ExportFormat fmt : {ExportFormat::PngSdr16, ExportFormat::PngHdr16}) {
                CaptureEncodeOptions opts;
                opts.export_format = fmt;
                opts.include_depth = false;
                opts.sdr_copy_format = SdrCopyFormat::Off;
                opts.output_path = tmp_dir / (std::wstring(L"dim_") + dc.tag +
                    (fmt == ExportFormat::PngHdr16 ? L"_hdr16.png" : L"_sdr16.png"));
                EncodeStats st{};
                std::string local_err;
                check(encode_and_write_capture(dim_raw, opts, nullptr, st, local_err), local_err.c_str());

                uint32_t pw = 0, ph = 0;
                uint8_t pbd = 0;
                std::vector<uint8_t> px;
                check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) &&
                      pw == dc.w && ph == dc.h && pbd == 16u && px.size() == px_count * 6u,
                      "1x1/odd PNG 16-bit RGB decodes with exact dimensions");
            }

            struct JxlDimCase {
                ExportFormat fmt;
                uint32_t expected_bd;
                bool is_hdr;
                const wchar_t *suffix;
            };
            const JxlDimCase jxl_cases[] = {
                {ExportFormat::JxlSdr8, 8u, false, L"_jxl8.jxl"},
                {ExportFormat::JxlSdr12, 12u, false, L"_jxl12.jxl"},
                {ExportFormat::JxlHdr, 16u, true, L"_jxlhdr.jxl"},
            };
            for (const JxlDimCase &jc : jxl_cases) {
                CaptureEncodeOptions opts;
                opts.export_format = jc.fmt;
                opts.jxl_quality = JxlQuality::Balanced;
                opts.include_depth = false;
                opts.sdr_copy_format = SdrCopyFormat::Off;
                opts.output_path = tmp_dir / (std::wstring(L"dim_") + dc.tag + jc.suffix);
                EncodeStats st{};
                std::string local_err;
                check(encode_and_write_capture(dim_raw, opts, nullptr, st, local_err), local_err.c_str());

                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(opts.output_path, info, ce, px) &&
                      info.xsize == dc.w && info.ysize == dc.h &&
                      info.bits_per_sample == jc.expected_bd &&
                      px.size() == px_count * 3u &&
                      ce.transfer_function == (jc.is_hdr ? JXL_TRANSFER_FUNCTION_PQ : JXL_TRANSFER_FUNCTION_SRGB),
                      "1x1/odd JXL SDR/HDR decodes with exact dimensions and bit depth");
            }

            for (int cidx = 0; cidx < 3; ++cidx) {
                for (bool with_z : {false, true}) {
                    CaptureEncodeOptions opts;
                    opts.export_format = ExportFormat::ExrHdr16;
                    opts.exr_compression = exr_comps[cidx];
                    opts.exr_primaries = ExrPrimaries::Rec2020;
                    opts.include_depth = with_z;
                    opts.sdr_copy_format = SdrCopyFormat::Off;
                    opts.output_path = tmp_dir / (std::wstring(L"dim_") + dc.tag + L"_" +
                        exr_tags[cidx] + (with_z ? L"_rgbz.exr" : L"_rgb.exr"));
                    EncodeStats st{};
                    std::string local_err;
                    check(encode_and_write_capture(dim_raw, opts, nullptr, st, local_err), local_err.c_str());
                    check(st.wrote_depth_z == with_z, "1x1/odd EXR wrote_depth_z matches include_depth");

                    const std::vector<uint8_t> bytes = read_file_bytes(opts.output_path);
                    EXRVersion ver{};
                    EXRHeader hdr{};
                    InitEXRHeader(&hdr);
                    const char *perr = nullptr;
                    const bool hdr_ok = !bytes.empty() &&
                        ParseEXRVersionFromMemory(&ver, bytes.data(), bytes.size()) == TINYEXR_SUCCESS &&
                        ParseEXRHeaderFromMemory(&hdr, &ver, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
                    if (perr != nullptr) {
                        FreeEXRErrorMessage(perr);
                        perr = nullptr;
                    }
                    check(hdr_ok && hdr.num_channels == (with_z ? 4 : 3),
                          "1x1/odd EXR header parses with expected channel count");
                    if (hdr_ok) {
                        EXRImage img{};
                        InitEXRImage(&img);
                        const bool img_ok = LoadEXRImageFromMemory(&img, &hdr, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
                        if (perr != nullptr) {
                            FreeEXRErrorMessage(perr);
                            perr = nullptr;
                        }
                        check(img_ok && img.images != nullptr &&
                              img.width == static_cast<int>(dc.w) && img.height == static_cast<int>(dc.h),
                              "1x1/odd EXR image decodes with exact dimensions");
                        if (img_ok && img.images != nullptr) {
                            const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
                            const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
                            const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
                            check(std::fabs(r0 - 1.0f) < 1e-2f &&
                                  std::fabs(g0 - 1.0f) < 1e-2f &&
                                  std::fabs(b0 - 1.0f) < 1e-2f,
                                  "1x1/odd EXR pixel 0 preserves 203-nit white anchor");
                            if (with_z) {
                                const float z0 = reinterpret_cast<const float *>(img.images[3])[0];
                                check(std::fabs(z0 - 0.25f) < 1e-6f, "1x1/odd EXR Z channel preserves pixel 0 depth");
                            }
                            FreeEXRImage(&img);
                        }
                        FreeEXRHeader(&hdr);
                    }
                }
            }
        }
    }

    {
        std::filesystem::path long_dir = tmp_dir;
        for (int seg = 0; seg < 4; ++seg) {
            long_dir /= L"long_seg_" + std::to_wstring(seg) + L"_0123456789abcdef0123456789abcdef0123456789abcdef";
        }
        const std::filesystem::path long_hdr = long_dir / L"cap_long_hdr.png";
        check(long_hdr.native().size() > 260u, "Long path regression target exceeds 260 chars");

        RawCaptureData long_raw = make_test_hdr_image(16, 8);
        long_raw.depth_z.assign(16u * 8u, 0.5f);

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.include_depth = true;
        opts.output_path = long_hdr;

        EncodeStats st1{};
        std::string err1;
        check(encode_and_write_capture(long_raw, opts, nullptr, st1, err1), err1.c_str());
        const std::filesystem::path long_sdr = long_dir / L"cap_long_sdr.png";
        const std::filesystem::path long_depth = long_dir / L"cap_long_depth.png";
        check(st1.written_primary_path == long_hdr &&
              st1.written_sdr_copy_path == long_sdr &&
              st1.written_depth_path == long_depth &&
              st1.written_primary_path.native().rfind(L"\\\\?\\", 0) != 0 &&
              st1.written_sdr_copy_path.native().rfind(L"\\\\?\\", 0) != 0 &&
              st1.written_depth_path.native().rfind(L"\\\\?\\", 0) != 0,
              "Long-path primary and companion paths recorded without extended-length prefix leak");
        check(st1.primary_bytes > 0 && st1.sdr_copy_bytes > 0 && st1.depth_copy_bytes > 0 && st1.wrote_depth_z,
              "Long-path get_file_size populates primary, SDR and depth byte counts");

        uint32_t pw = 0, ph = 0;
        uint8_t pbd = 0;
        std::vector<uint8_t> px;
        check(decode_png_rgb_for_test(long_hdr, pw, ph, pbd, px) && pw == 16u && ph == 8u && pbd == 16u,
              "Long-path HDR PNG decodes cleanly");
        check(decode_png_rgb_for_test(long_sdr, pw, ph, pbd, px) && pw == 16u && ph == 8u && pbd == 8u,
              "Long-path companion SDR PNG decodes cleanly");
        check(decode_png_gray_for_test(long_depth, pw, ph, pbd, px) && pw == 16u && ph == 8u && pbd == 16u &&
              read_be16(px.data()) == 32768u,
              "Long-path companion depth PNG decodes cleanly");

        EncodeStats st2{};
        std::string err2;
        check(encode_and_write_capture(long_raw, opts, nullptr, st2, err2), err2.c_str());
        const std::filesystem::path long_hdr_1 = long_dir / L"cap_long_hdr_1.png";
        const std::filesystem::path long_sdr_1 = long_dir / L"cap_long_sdr_1.png";
        const std::filesystem::path long_depth_1 = long_dir / L"cap_long_depth_1.png";
        check(st2.written_primary_path == long_hdr_1 &&
              st2.written_sdr_copy_path == long_sdr_1 &&
              st2.written_depth_path == long_depth_1 &&
              st2.primary_bytes > 0 && st2.sdr_copy_bytes > 0 && st2.depth_copy_bytes > 0,
              "Long-path collision suffixes primary and companion files with _1");
        std::vector<PngChunk> c2;
        check(parse_png(long_hdr_1, c2), "Long-path _1 suffixed PNG parses cleanly");

        const std::filesystem::path orphan_hdr = long_dir / L"orphan_hdr.png";
        std::filesystem::create_directories(long_io_path(orphan_hdr), ec);
        check(path_exists_long(orphan_hdr), "Long-path directory blocker created for orphan cleanup test");
        opts.output_path = orphan_hdr;
        EncodeStats st_orph{};
        std::string err_orph;
        check(!encode_and_write_capture(long_raw, opts, nullptr, st_orph, err_orph),
              "Long-path primary directory collision fails");
        check(st_orph.error_stage == EncodeErrorStage::AtomicRename && st_orph.last_os_error != 0,
              "Long-path primary directory collision reports AtomicRename and OS error");
        check(!path_exists_long(long_dir / L"orphan_sdr.png") &&
              !path_exists_long(long_dir / L"orphan_depth.png"),
              "Long-path primary failure cleans up orphan _sdr and _depth companions");
    }

    {
        RawCaptureData raw_tr = make_test_hdr_image(16, 8);
        raw_tr.depth_z.assign(16u * 8u, 0.5f);
        const std::filesystem::path trail_bs((tmp_dir / L"trail_bs").wstring() + L"\\");
        const std::filesystem::path trail_fs((tmp_dir / L"trail_fs").wstring() + L"/");
        const std::filesystem::path bad_paths[] = {std::filesystem::path{}, trail_bs, trail_fs};
        for (const std::filesystem::path &bp : bad_paths) {
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::PngHdr16;
            opts.sdr_copy_format = SdrCopyFormat::Png;
            opts.include_depth = true;
            opts.output_path = bp;
            EncodeStats st{};
            std::string local_err;
            check(!encode_and_write_capture(raw_tr, opts, nullptr, st, local_err) &&
                  st.error_stage == EncodeErrorStage::InvalidInput && !local_err.empty(),
                  "Empty or trailing-slash output_path rejected as InvalidInput");
        }
        check(!path_exists_long(tmp_dir / L"trail_bs") &&
              !path_exists_long(tmp_dir / L"trail_fs") &&
              !path_exists_long(tmp_dir / L"trail_bs_sdr.png") &&
              !path_exists_long(tmp_dir / L"trail_bs_depth.png") &&
              !path_exists_long(tmp_dir / L"_sdr.png") &&
              !path_exists_long(tmp_dir / L"_depth.png"),
              "Rejected trailing-slash paths create no directories or companion files");

        const std::vector<uint8_t> rgb8(4u * 4u * 3u, 0);
        std::string direct_err;
        check(!encode_png_rgb(trail_bs, 4, 4, 8, rgb8.data(), true, false, 0.0f, 0.0f, 1000.0f, 0.005f, direct_err),
              "encode_png_rgb rejects trailing-slash path");
    }

    {
        auto make_extreme_scrgb = [](bool half_zero) {
            RawCaptureData r;
            r.width = 16;
            r.height = 8;
            r.dxgi_format = 10;
            r.color_kind = SourceColorKind::ScRgb;
            r.pixel_stride = 8;
            r.row_stride = 16 * 8;
            r.pixels.resize(16u * 8u * 8u);
            const uint16_t hi = float_to_half(40000.0f / kScRgbUnitNits);
            const uint16_t lo = float_to_half(0.0f);
            const uint16_t one = float_to_half(1.0f);
            for (size_t i = 0; i < 16u * 8u; ++i) {
                const uint16_t v = (half_zero && i >= 64u) ? lo : hi;
                const uint16_t px[4] = {v, v, v, one};
                std::memcpy(r.pixels.data() + i * 8u, px, 8);
            }
            return r;
        };

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.output_path = tmp_dir / L"extreme_half_hdr.png";
        EncodeStats st_half{};
        std::string err_half;
        check(encode_and_write_capture(make_extreme_scrgb(true), opts, nullptr, st_half, err_half), err_half.c_str());
        check(std::fabs(st_half.max_cll_nits - 10000.0f) < 1e-2f &&
              std::fabs(st_half.max_fall_nits - 5000.0f) < 1.0f,
              "Extreme scRGB clamps per-pixel luminance to 10000 nits before MaxFALL averaging");
        std::vector<PngChunk> ch_half;
        check(parse_png(opts.output_path, ch_half), "Extreme half scRGB HDR PNG parses cleanly");
        const PngChunk *clli_half = find_chunk(ch_half, "cLLI");
        check(clli_half && clli_half->data.size() == 8u &&
              read_be32(clli_half->data.data()) == 100000000u &&
              std::abs(static_cast<int64_t>(read_be32(clli_half->data.data() + 4)) - 50000000) <= 10000,
              "PNG cLLI reflects 10000-nit MaxCLL and clamped 5000-nit MaxFALL");

        opts.output_path = tmp_dir / L"extreme_all_hdr.png";
        EncodeStats st_all{};
        std::string err_all;
        check(encode_and_write_capture(make_extreme_scrgb(false), opts, nullptr, st_all, err_all), err_all.c_str());
        check(std::fabs(st_all.max_cll_nits - 10000.0f) < 1e-2f &&
              std::fabs(st_all.max_fall_nits - 10000.0f) < 1e-2f,
              "All-40000-nit scRGB clamps both MaxCLL and MaxFALL to 10000 nits");
        std::vector<PngChunk> ch_all;
        check(parse_png(opts.output_path, ch_all), "Extreme all scRGB HDR PNG parses cleanly");
        const PngChunk *clli_all = find_chunk(ch_all, "cLLI");
        check(clli_all && clli_all->data.size() == 8u &&
              read_be32(clli_all->data.data()) == 100000000u &&
              read_be32(clli_all->data.data() + 4) == 100000000u,
              "PNG cLLI clamps both MaxCLL and MaxFALL to 10000 nits");

        const std::vector<uint8_t> rgb16(8u * 4u * 6u, 0);
        const auto mdcv_a_path = tmp_dir / L"mdcv_clamp_a.png";
        std::string mdcv_err;
        check(encode_png_rgb(mdcv_a_path, 8, 4, 16, rgb16.data(), false, true, 0.0f, 0.0f, 2.0f, 5.0f, mdcv_err),
              mdcv_err.c_str());
        std::vector<PngChunk> ch_ma;
        check(parse_png(mdcv_a_path, ch_ma), "mDCV clamped PNG A valid");
        const PngChunk *mdcv_a = find_chunk(ch_ma, "mDCV");
        check(mdcv_a && mdcv_a->data.size() == 24u &&
              read_be32(mdcv_a->data.data() + 16) == 20000u &&
              read_be32(mdcv_a->data.data() + 20) == 19999u,
              "encode_png_rgb clamps mDCV min strictly below max when min >= peak (2 vs 5 nits)");

        const auto mdcv_b_path = tmp_dir / L"mdcv_clamp_b.png";
        check(encode_png_rgb(mdcv_b_path, 8, 4, 16, rgb16.data(), false, true, 0.0f, 0.0f, 1.0f, 10.0f, mdcv_err),
              mdcv_err.c_str());
        std::vector<PngChunk> ch_mb;
        check(parse_png(mdcv_b_path, ch_mb), "mDCV clamped PNG B valid");
        const PngChunk *mdcv_b = find_chunk(ch_mb, "mDCV");
        check(mdcv_b && mdcv_b->data.size() == 24u &&
              read_be32(mdcv_b->data.data() + 16) == 10000u &&
              read_be32(mdcv_b->data.data() + 20) == 9999u,
              "encode_png_rgb clamps mDCV min strictly below max at 1-nit floor");
    }

    {
        const float3 rec2020_green_nits = {0.0f, 203.0f, 0.0f};
        const float3 bt709_nits = bt2020_to_bt709(rec2020_green_nits);
        check(bt709_nits.x < -100.0f && bt709_nits.y > 220.0f && bt709_nits.z < -10.0f,
              "Pure Rec.2020 green maps to negative R/B channels in BT.709 scRGB");

        const uint16_t h_r = float_to_half(bt709_nits.x / kScRgbUnitNits);
        const uint16_t h_g = float_to_half(bt709_nits.y / kScRgbUnitNits);
        const uint16_t h_b = float_to_half(bt709_nits.z / kScRgbUnitNits);
        const uint16_t h_a = float_to_half(1.0f);
        const float3 decoded_bt709_nits = {
            half_to_float(h_r) * kScRgbUnitNits,
            half_to_float(h_g) * kScRgbUnitNits,
            half_to_float(h_b) * kScRgbUnitNits};

        RawCaptureData wg;
        wg.width = 16;
        wg.height = 8;
        wg.dxgi_format = 10;
        wg.color_kind = SourceColorKind::ScRgb;
        wg.pixel_stride = 8;
        wg.row_stride = 16 * 8;
        wg.pixels.resize(16u * 8u * 8u);
        const uint16_t px_half[4] = {h_r, h_g, h_b, h_a};
        for (size_t i = 0; i < 16u * 8u; ++i) {
            std::memcpy(wg.pixels.data() + i * 8u, px_half, 8);
        }

        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"wide_green_hdr.png";
        check(encode_and_write_capture(wg, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16u && px.size() >= 6u,
                  "Wide-gamut HDR PNG16 decodes cleanly");
            const float rn = pq_to_nits(static_cast<float>(read_be16(px.data() + 0)) / 65535.0f);
            const float gn = pq_to_nits(static_cast<float>(read_be16(px.data() + 2)) / 65535.0f);
            const float bn = pq_to_nits(static_cast<float>(read_be16(px.data() + 4)) / 65535.0f);
            check(rn < 1.0f && std::fabs(gn - 203.0f) < 1.5f && bn < 1.0f,
                  "Wide-gamut negative scRGB round-trips pure Rec.2020 green in HDR PNG");
        }

        opts.export_format = ExportFormat::JxlHdr;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.output_path = tmp_dir / L"wide_green_hdr.jxl";
        check(encode_and_write_capture(wg, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px) && info.bits_per_sample == 16u && px.size() >= 3u,
                  "Wide-gamut HDR JXL decodes cleanly");
            const float rn = pq_to_nits(static_cast<float>(px[0]) / 65535.0f);
            const float gn = pq_to_nits(static_cast<float>(px[1]) / 65535.0f);
            const float bn = pq_to_nits(static_cast<float>(px[2]) / 65535.0f);
            check(rn < 1.0f && std::fabs(gn - 203.0f) < 1.5f && bn < 1.0f,
                  "Wide-gamut negative scRGB round-trips pure Rec.2020 green in HDR JXL");
        }

        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::Rec2020;
        opts.exr_compression = ExrCompression::Zip;
        opts.output_path = tmp_dir / L"wide_green_rec2020.exr";
        check(encode_and_write_capture(wg, opts, nullptr, stats, err), err.c_str());
        {
            const std::vector<uint8_t> bytes = read_file_bytes(opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            const bool hdr_ok = !bytes.empty() &&
                ParseEXRVersionFromMemory(&ver, bytes.data(), bytes.size()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromMemory(&hdr, &ver, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
            if (perr != nullptr) {
                FreeEXRErrorMessage(perr);
                perr = nullptr;
            }
            check(hdr_ok, "Wide-gamut Rec.2020 EXR header valid");
            if (hdr_ok) {
                EXRImage img{};
                InitEXRImage(&img);
                const bool img_ok = LoadEXRImageFromMemory(&img, &hdr, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
                if (perr != nullptr) {
                    FreeEXRErrorMessage(perr);
                    perr = nullptr;
                }
                check(img_ok && img.images != nullptr, "Wide-gamut Rec.2020 EXR image load");
                if (img_ok && img.images != nullptr) {
                    const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
                    const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
                    const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
                    check(std::fabs(r0) < 5e-3f && std::fabs(g0 - 1.0f) < 5e-3f && std::fabs(b0) < 5e-3f,
                          "Wide-gamut negative scRGB round-trips pure Rec.2020 green in Rec.2020 EXR");
                    FreeEXRImage(&img);
                }
                FreeEXRHeader(&hdr);
            }
        }

        opts.export_format = ExportFormat::PngSdr16;
        opts.tone_curve = ToneCurve::Neutral;
        opts.exposure_ev = 0.0f;
        opts.paper_white_nits = 203.0f;
        opts.reported_peak_nits = 1000.0f;
        opts.output_path = tmp_dir / L"wide_green_sdr16.png";
        check(encode_and_write_capture(wg, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16u && px.size() >= 6u,
                  "Wide-gamut SDR PNG16 decodes cleanly");
            const float r_out = static_cast<float>(read_be16(px.data() + 0)) / 65535.0f;
            const float g_out = static_cast<float>(read_be16(px.data() + 2)) / 65535.0f;
            const float b_out = static_cast<float>(read_be16(px.data() + 4)) / 65535.0f;
            const float3 expected = linear_to_srgb(
                tonemap_linear_sdr(decoded_bt709_nits, static_cast<int>(opts.tone_curve), 0.0f, 203.0f, 1000.0f));
            check(r_out <= 2.0f / 65535.0f && g_out > b_out && b_out > r_out &&
                  std::fabs(r_out - expected.x) < 2.0f / 65535.0f &&
                  std::fabs(g_out - expected.y) < 2.0f / 65535.0f &&
                  std::fabs(b_out - expected.z) < 2.0f / 65535.0f,
                  "Wide-gamut negative scRGB soft-clips cleanly to sRGB in SDR export");
        }
    }

    {
        RawCaptureData comp_raw = make_test_hdr_image(16, 8);
        comp_raw.depth_z.assign(16u * 8u, 0.5f);

        const std::filesystem::path sdr_dir_col = tmp_dir / L"comp_col_sdr.png";
        std::filesystem::create_directories(sdr_dir_col, ec);
        CaptureEncodeOptions sdr_opts;
        sdr_opts.export_format = ExportFormat::PngHdr16;
        sdr_opts.sdr_copy_format = SdrCopyFormat::Png;
        sdr_opts.include_depth = false;
        sdr_opts.output_path = tmp_dir / L"comp_col_hdr.png";
        EncodeStats st_sdr{};
        std::string err_sdr;
        check(encode_and_write_capture(comp_raw, sdr_opts, nullptr, st_sdr, err_sdr), err_sdr.c_str());
        check(st_sdr.error_stage == EncodeErrorStage::None &&
              st_sdr.primary_bytes > 0 &&
              st_sdr.sdr_copy_bytes == 0 &&
              !st_sdr.sdr_copy_error.empty() &&
              st_sdr.last_os_error != 0,
              "Companion _sdr directory collision populates stats.last_os_error while primary succeeds");

        const std::filesystem::path depth_dir_col = tmp_dir / L"comp_dcol_depth.png";
        std::filesystem::create_directories(depth_dir_col, ec);
        CaptureEncodeOptions depth_opts;
        depth_opts.export_format = ExportFormat::PngHdr16;
        depth_opts.sdr_copy_format = SdrCopyFormat::Off;
        depth_opts.include_depth = true;
        depth_opts.output_path = tmp_dir / L"comp_dcol_hdr.png";
        EncodeStats st_depth{};
        std::string err_depth;
        check(encode_and_write_capture(comp_raw, depth_opts, nullptr, st_depth, err_depth), err_depth.c_str());
        check(st_depth.error_stage == EncodeErrorStage::None &&
              st_depth.primary_bytes > 0 &&
              st_depth.depth_copy_bytes == 0 &&
              !st_depth.wrote_depth_z &&
              !st_depth.depth_copy_error.empty() &&
              st_depth.last_os_error != 0,
              "Companion _depth directory collision populates stats.last_os_error while primary succeeds");
    }

    {
        const uint8_t dummy_px = 0u;
        std::string ovf_err;
        const auto wrap_path = tmp_dir / L"png_zlib_wrap.png";
        check(!encode_png_rgb(wrap_path, 715750000u, 1u, 16u, &dummy_px, false, false, 0.0f, 0.0f, 1000.0f, 0.005f, ovf_err) &&
              ovf_err.find("32-bit zlib") != std::string::npos && !std::filesystem::exists(wrap_path),
              "encode_png_rgb rejects dimensions where deflate bound wraps 32-bit mz_ulong");

        ovf_err.clear();
        const auto over_path = tmp_dir / L"png_zlib_over.png";
        check(!encode_png_rgb(over_path, 0x10000000u, 4u, 16u, &dummy_px, false, false, 0.0f, 0.0f, 1000.0f, 0.005f, ovf_err) &&
              ovf_err.find("32-bit zlib") != std::string::npos && !std::filesystem::exists(over_path),
              "encode_png_rgb rejects filtered_total exceeding 32-bit mz_ulong");
    }

    {
        RawCaptureData fp16_pq;
        fp16_pq.width = 16;
        fp16_pq.height = 8;
        fp16_pq.dxgi_format = 10;
        fp16_pq.color_kind = SourceColorKind::Hdr10Pq;
        fp16_pq.pixel_stride = 8;
        fp16_pq.row_stride = 16 * 8;
        fp16_pq.pixels.resize(16u * 8u * 8u);
        const uint16_t hpq = float_to_half(nits_to_pq(203.0f));
        const uint16_t h1 = float_to_half(1.0f);
        const uint16_t px_pq[4] = {hpq, hpq, hpq, h1};
        for (size_t i = 0; i < 16u * 8u; ++i) {
            std::memcpy(fp16_pq.pixels.data() + i * 8u, px_pq, 8);
        }

        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"fp16_pq_hdr.png";
        check(encode_and_write_capture(fp16_pq, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16u && px.size() >= 6u,
                  "FP16 Hdr10Pq PNG16 decodes cleanly");
            const float nits_r = pq_to_nits(static_cast<float>(read_be16(px.data())) / 65535.0f);
            check(std::fabs(nits_r - 203.0f) < 3.0f, "FP16 Hdr10Pq PNG16 preserves 203-nit PQ luminance");
        }

        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::Rec2020;
        opts.exr_compression = ExrCompression::Zip;
        opts.output_path = tmp_dir / L"fp16_pq_hdr.exr";
        check(encode_and_write_capture(fp16_pq, opts, nullptr, stats, err), err.c_str());
        {
            const std::vector<uint8_t> bytes = read_file_bytes(opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            const bool hdr_ok = !bytes.empty() &&
                ParseEXRVersionFromMemory(&ver, bytes.data(), bytes.size()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromMemory(&hdr, &ver, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
            if (perr != nullptr) {
                FreeEXRErrorMessage(perr);
                perr = nullptr;
            }
            check(hdr_ok, "FP16 Hdr10Pq Rec.2020 EXR header valid");
            if (hdr_ok) {
                EXRImage img{};
                InitEXRImage(&img);
                const bool img_ok = LoadEXRImageFromMemory(&img, &hdr, bytes.data(), bytes.size(), &perr) == TINYEXR_SUCCESS;
                if (perr != nullptr) {
                    FreeEXRErrorMessage(perr);
                    perr = nullptr;
                }
                check(img_ok && img.images != nullptr, "FP16 Hdr10Pq Rec.2020 EXR image load");
                if (img_ok && img.images != nullptr) {
                    const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
                    check(std::fabs(r0 - 1.0f) < 2e-2f, "FP16 Hdr10Pq Rec.2020 EXR maps 203 nits to ~1.0 linear");
                    FreeEXRImage(&img);
                }
                FreeEXRHeader(&hdr);
            }
        }
    }

    {
        // Partial filename collision: when only primary already exists, all outputs advance to _1 together.
        RawCaptureData part_raw = make_test_hdr_image(16, 8);
        part_raw.depth_z.assign(16u * 8u, 0.5f);
        const std::filesystem::path p_hdr = tmp_dir / L"partial_hdr.png";
        const std::filesystem::path p_sdr = tmp_dir / L"partial_sdr.png";
        const std::filesystem::path p_depth = tmp_dir / L"partial_depth.png";
        const std::filesystem::path p_hdr_1 = tmp_dir / L"partial_hdr_1.png";
        const std::filesystem::path p_sdr_1 = tmp_dir / L"partial_sdr_1.png";
        const std::filesystem::path p_depth_1 = tmp_dir / L"partial_depth_1.png";

        CaptureEncodeOptions seed_opts;
        seed_opts.export_format = ExportFormat::PngHdr16;
        seed_opts.sdr_copy_format = SdrCopyFormat::Off;
        seed_opts.include_depth = false;
        seed_opts.output_path = p_hdr;
        EncodeStats st_seed{};
        std::string err_seed;
        check(encode_and_write_capture(part_raw, seed_opts, nullptr, st_seed, err_seed), err_seed.c_str());
        check(std::filesystem::exists(p_hdr) && !std::filesystem::exists(p_sdr) && !std::filesystem::exists(p_depth),
              "Partial collision test seeded primary file only");

        CaptureEncodeOptions grp_opts;
        grp_opts.export_format = ExportFormat::PngHdr16;
        grp_opts.sdr_copy_format = SdrCopyFormat::Png;
        grp_opts.include_depth = true;
        grp_opts.output_path = p_hdr;
        EncodeStats st_grp{};
        std::string err_grp;
        check(encode_and_write_capture(part_raw, grp_opts, nullptr, st_grp, err_grp), err_grp.c_str());
        check(st_grp.written_primary_path == p_hdr_1 &&
              st_grp.written_sdr_copy_path == p_sdr_1 &&
              st_grp.written_depth_path == p_depth_1 &&
              !std::filesystem::exists(p_sdr) &&
              !std::filesystem::exists(p_depth),
              "Partial collision keeps primary, SDR and depth suffixes coordinated at _1");
    }

    remove_tree_long(tmp_dir);
}

} // namespace su::test
