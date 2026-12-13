#include "test_common.hpp"
#include "color_math.hpp"

#include <miniz.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace su::test {

using namespace su::color;

void run_encoders_core_tests() {
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests_core";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const RawCaptureData raw = make_test_hdr_image(512, 64);
    EncodeStats stats{};
    std::string err;

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"test_sdr8.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG sdr8");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        const PngChunk *srgb = find_chunk(chunks, "sRGB");
        check(ihdr && ihdr->data[8] == 8 && ihdr->data[9] == 2, "sdr8 IHDR 8-bit RGB");
        check(srgb && srgb->data.size() == 1 && srgb->data[0] == 0, "sdr8 sRGB chunk");
    }

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr16;
        opts.output_path = tmp_dir / L"test_sdr16.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG sdr16");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        check(ihdr && ihdr->data[8] == 16 && ihdr->data[9] == 2, "sdr16 IHDR 16-bit RGB");
        check(find_chunk(chunks, "sRGB") != nullptr, "sdr16 sRGB chunk");
    }

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"test_hdr16_hdr.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"test_hdr16_sdr.png"), "companion _hdr -> _sdr replacement");

        CaptureEncodeOptions opts_fallback = opts;
        opts_fallback.output_path = tmp_dir / L"plain_hdr16.png";
        check(encode_and_write_capture(raw, opts_fallback, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"plain_hdr16_sdr.png"), "companion fallback _sdr copy saved");

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG hdr16");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        const PngChunk *cicp = find_chunk(chunks, "cICP");
        const PngChunk *chrm = find_chunk(chunks, "cHRM");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(ihdr && ihdr->data[8] == 16, "hdr16 16-bit");
        check(find_chunk(chunks, "sRGB") == nullptr, "hdr16 omits sRGB chunk");
        check(find_chunk(chunks, "cLLi") == nullptr, "hdr16 does not write lowercase cLLi");
        check(cicp && cicp->data == std::vector<uint8_t>({9, 16, 0, 1}), "hdr16 cICP BT.2020 PQ");
        check(chrm && chrm->data.size() == 32 && read_be32(chrm->data.data() + 8) == 70800u, "hdr16 cHRM BT.2020");
        check(mdcv && mdcv->data.size() == 24 && read_be16(mdcv->data.data()) == 35400u, "hdr16 mDCV");
        check(clli && clli->data.size() == 8 && read_be32(clli->data.data()) >= 9990000u, "hdr16 cLLI ~1000 nits");

        const PngChunk *idat = find_chunk(chunks, "IDAT");
        check(idat != nullptr, "hdr16 IDAT exists");
        if (idat) {
            const size_t row_bytes = raw.width * 6;
            const size_t raw_bytes = (row_bytes + 1) * raw.height;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK, "IDAT uncompress");
            const uint8_t filter_type = inflated[0];
            uint16_t pq16_r = 0;
            if (filter_type == 1 || filter_type == 4 || filter_type == 2) {
                pq16_r = read_be16(&inflated[1]);
            }
            const int expected = static_cast<int>(std::lround(nits_to_pq(203.0f) * 65535.0f));
            check(std::abs(static_cast<int>(pq16_r) - expected) <= 2, "hdr16 203 nits PQ16 pixel check");
        }
    }

    {
        const uint32_t pw = 800u, ph = 400u;
        std::vector<uint8_t> rgb_be(static_cast<size_t>(pw) * ph * 6u);
        uint32_t rng = 0x13572468u;
        for (size_t i = 0; i < rgb_be.size(); i += 2) {
            rng = rng * 1664525u + 1013904223u;
            rgb_be[i + 0] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
            rgb_be[i + 1] = static_cast<uint8_t>((rng >> 16) & 0xFFu);
        }
        const std::filesystem::path multi_png = tmp_dir / L"multi_idat_mdcv.png";
        check(encode_png_rgb(multi_png, pw, ph, 16, rgb_be.data(),
                             true, true, 1200.0f, 350.0f, 2000.0f, 0.05f, err),
              err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(multi_png, chunks), "Multi-IDAT noisy PNG valid");
        check(find_chunk(chunks, "sRGB") == nullptr, "HDR direct PNG omits sRGB even if write_srgb_chunk=true");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && mdcv->data.size() == 24 &&
              read_be32(mdcv->data.data() + 16) == 20000000u &&
              read_be32(mdcv->data.data() + 20) == 500u,
              "Direct encode_png_rgb writes custom mDCV peak (2000) and min (0.05 -> 500)");
        check(clli && clli->data.size() == 8 &&
              read_be32(clli->data.data() + 0) == 12000000u &&
              read_be32(clli->data.data() + 4) == 3500000u,
              "Direct encode_png_rgb writes cLLI MaxCLL/MaxFALL");

        std::vector<uint8_t> combined_idat;
        int idat_count = 0;
        for (const auto &c : chunks) {
            if (c.type == "IDAT") {
                ++idat_count;
                combined_idat.insert(combined_idat.end(), c.data.begin(), c.data.end());
            }
        }
        check(idat_count >= 2, "Large noisy 16-bit PNG splits IDAT into >= 2 chunks");
        const size_t expected_raw = (static_cast<size_t>(pw) * 6u + 1u) * ph;
        std::vector<uint8_t> out_raw(expected_raw);
        mz_ulong dst_len = static_cast<mz_ulong>(expected_raw);
        check(mz_uncompress(out_raw.data(), &dst_len, combined_idat.data(),
                            static_cast<mz_ulong>(combined_idat.size())) == MZ_OK &&
              dst_len == expected_raw,
              "Multi-IDAT stream concatenates and decompresses cleanly");
    }

    {
        CaptureEncodeOptions opts;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.export_format = ExportFormat::JxlSdr8;
        opts.output_path = tmp_dir / L"test_sdr8.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes8 = read_file_bytes(opts.output_path);
        check(bytes8.size() > 16 && bytes8[0] == 0xFF && bytes8[1] == 0x0A, "JXL SDR8 valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR8 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 8 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR8 lossless metadata");
            check(ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "JXL SDR8 sRGB color encoding");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"test_sdr12.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes12 = read_file_bytes(opts.output_path);
        check(has_valid_jxl_signature(bytes12), "JXL SDR12 from HDR valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR12 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR12 12-bit integer metadata");
            check(ce.color_space == JXL_COLOR_SPACE_RGB && ce.white_point == JXL_WHITE_POINT_D65 &&
                  ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "JXL SDR12 sRGB metadata");
        }

        opts.export_format = ExportFormat::JxlSdr16;
        opts.output_path = tmp_dir / L"test_sdr16.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes16 = read_file_bytes(opts.output_path);
        check(has_valid_jxl_signature(bytes16), "JXL SDR16 from HDR valid signature");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR16 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR16 normalizes to 12-bit lossless metadata");
        }
        check(bytes16 == bytes12, "JXL SDR16 matches JXL SDR12 encoding");

        const RawCaptureData raw_sdr10 = make_test_hdr10_image(512, 64, SourceColorKind::Srgb);
        opts.output_path = tmp_dir / L"test_sdr10.jxl";
        check(encode_and_write_capture(raw_sdr10, opts, nullptr, stats, err), err.c_str());
        const auto bytes10 = read_file_bytes(opts.output_path);
        check(bytes10.size() > 16 && bytes10[0] == 0xFF && bytes10[1] == 0x0A, "JXL SDR16 from Upgraded 10-bit valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR10 decode");
            check(info.bits_per_sample == 10 && info.uses_original_profile == JXL_TRUE, "JXL SDR10 10-bit lossless metadata");
        }
    }

    {
        const RawCaptureData raw_pq10 = make_test_hdr10_image(512, 64, SourceColorKind::Hdr10Pq);

        CaptureEncodeOptions png_opts;
        png_opts.export_format = ExportFormat::PngHdr16;
        png_opts.sdr_copy_format = SdrCopyFormat::Off;
        png_opts.output_path = tmp_dir / L"ref_pq10_hdr.png";
        check(encode_and_write_capture(raw_pq10, png_opts, nullptr, stats, err), err.c_str());
        const uint64_t png_bytes = stats.primary_bytes;

        CaptureEncodeOptions jxl_opts;
        jxl_opts.export_format = ExportFormat::JxlHdr;
        jxl_opts.jxl_quality = JxlQuality::Lossless;
        jxl_opts.sdr_copy_format = SdrCopyFormat::Png;
        jxl_opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        jxl_opts.output_path = tmp_dir / L"test_pq10_hdr.jxl";
        check(encode_and_write_capture(raw_pq10, jxl_opts, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"test_pq10_sdr.png"), "JXL HDR companion _sdr.png created");
        check(stats.max_cll_nits >= 990.0f && stats.max_cll_nits <= 1010.0f, "JXL HDR10 MaxCLL ~1000 nits");
        check(stats.primary_bytes > 16 && stats.primary_bytes < png_bytes, "JXL HDR10 smaller than 16-bit HDR PNG");

        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(jxl_opts.output_path, info, ce, px), "JXL HDR10 lossless decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 10 && info.uses_original_profile == JXL_TRUE,
                  "JXL HDR10 lossless basic info");
            check(info.intensity_target >= 9999.0f, "JXL HDR10 intensity_target == 10000 nits");
            check(ce.color_space == JXL_COLOR_SPACE_RGB && ce.white_point == JXL_WHITE_POINT_D65 &&
                  ce.primaries == JXL_PRIMARIES_2100 && ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                  "JXL HDR10 Rec.2100 PQ color encoding");
            const uint16_t exp_203 = static_cast<uint16_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
            const uint16_t exp_1000 = static_cast<uint16_t>(std::lround(nits_to_pq(1000.0f) * 1023.0f));
            check(px.size() >= 6 && px[0] == exp_203 && px[3] == exp_1000,
                  "JXL HDR10 lossless pixel (0,0)=203 nits and (1,0)=1000 nits exact");
        }

        const auto bytes_pq10 = read_file_bytes(jxl_opts.output_path);
        check(has_valid_jxl_signature(bytes_pq10), "JXL HDR10 codestream signature");

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.sdr_copy_format = SdrCopyFormat::Png;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits16;
            comp_opts.output_path = tmp_dir / L"comp_png16_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            std::vector<PngChunk> chunks;
            check(parse_png(tmp_dir / L"comp_png16_sdr.png", chunks), "companion 16-bit SDR PNG valid");
            const PngChunk *ihdr = find_chunk(chunks, "IHDR");
            check(ihdr && ihdr->data[8] == 16 && ihdr->data[9] == 2, "companion 16-bit SDR PNG IHDR is 16-bit");
        }

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.sdr_copy_format = SdrCopyFormat::Jxl;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits8;
            comp_opts.output_path = tmp_dir / L"comp_jxl8_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb = read_file_bytes(tmp_dir / L"comp_jxl8_sdr.jxl");
            check(sb.size() > 16 && sb[0] == 0xFF && sb[1] == 0x0A, "companion 8-bit SDR JXL valid");
        }

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.jxl_quality = JxlQuality::Lossless;
            comp_opts.sdr_copy_format = SdrCopyFormat::Jxl;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits12;
            comp_opts.output_path = tmp_dir / L"comp_jxl12_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb12 = read_file_bytes(tmp_dir / L"comp_jxl12_sdr.jxl");
            check(has_valid_jxl_signature(sb12), "companion 12-bit SDR JXL valid");
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"comp_jxl12_sdr.jxl", info, ce, px), "companion JXL 12-bit decode");
                check(info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE &&
                      ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "companion JXL 12-bit metadata header");
            }
            {
                RawCaptureData shadow_pq = make_test_hdr10_image(32, 16, SourceColorKind::Hdr10Pq);
                const uint32_t q_203pct = static_cast<uint32_t>(std::lround(nits_to_pq(2.03f) * 1023.0f));
                const uint32_t packed = (3u << 30) | (q_203pct << 20) | (q_203pct << 10) | q_203pct;
                for (size_t i = 0; i < 32u * 16u; ++i) {
                    std::memcpy(shadow_pq.pixels.data() + i * 4u, &packed, 4);
                }
                CaptureEncodeOptions sh_opts;
                sh_opts.export_format = ExportFormat::JxlHdr;
                sh_opts.jxl_quality = JxlQuality::Lossless;
                sh_opts.tone_curve = ToneCurve::Neutral;
                sh_opts.sdr_copy_format = SdrCopyFormat::Jxl;
                sh_opts.sdr_copy_depth = SdrCopyDepth::Bits12;
                sh_opts.output_path = tmp_dir / L"shadow_srgb_hdr.jxl";
                check(encode_and_write_capture(shadow_pq, sh_opts, nullptr, stats, err), err.c_str());

                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"shadow_srgb_sdr.jxl", info, ce, px),
                      "Shadow 12-bit SDR JXL decode");
                const int exp_srgb12 = static_cast<int>(std::lround(linear_to_srgb_scalar(0.01f) * 4095.0f));
                check(!px.empty() && std::abs(static_cast<int>(px[0]) - exp_srgb12) <= 6,
                      "2.03 nits shadow encodes to IEC 61966-2-1 sRGB code (~409), not gamma 2.2 (~505)");
            }

            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits16;
            comp_opts.output_path = tmp_dir / L"comp_jxl16_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb16 = read_file_bytes(tmp_dir / L"comp_jxl16_sdr.jxl");
            check(has_valid_jxl_signature(sb16), "companion non-8-bit SDR JXL valid");
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"comp_jxl16_sdr.jxl", info, ce, px), "companion JXL normalized 12-bit decode");
                check(info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE &&
                      ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "companion JXL Bits16 normalizes to 12-bit sRGB");
            }
            check(sb12.size() == sb16.size(), "companion JXL Bits16 matches 12-bit output size");
        }

        {
            const RawCaptureData tex_hdr = make_textured_hdr10_image(256, 256, SourceColorKind::Hdr10Pq);
            const JxlQuality presets[3] = {
                JxlQuality::Lossless, JxlQuality::Balanced, JxlQuality::Compact};
            const wchar_t *tags[3] = {L"lossless", L"balanced", L"compact"};
            uint64_t hdr_sizes[3] = {};
            uint64_t sdr12_sizes[3] = {};
            uint64_t sdr8_sizes[3] = {};

            for (int i = 0; i < 3; ++i) {
                CaptureEncodeOptions qopts;
                qopts.export_format = ExportFormat::JxlHdr;
                qopts.jxl_quality = presets[i];
                qopts.sdr_copy_format = SdrCopyFormat::Jxl;
                qopts.sdr_copy_depth = SdrCopyDepth::Bits12;
                qopts.output_path = tmp_dir / (std::wstring(L"q_") + tags[i] + L"_hdr.jxl");
                check(encode_and_write_capture(tex_hdr, qopts, nullptr, stats, err), err.c_str());
                hdr_sizes[i] = stats.primary_bytes;
                sdr12_sizes[i] = stats.sdr_copy_bytes;

                JxlBasicInfo h_info{}, s_info{};
                JxlColorEncoding h_ce{}, s_ce{};
                std::vector<uint16_t> h_px, s_px;
                check(decode_jxl_for_test(qopts.output_path, h_info, h_ce, h_px), "JxlQuality HDR decode");
                check(h_info.bits_per_sample == 10 && h_info.intensity_target >= 9999.0f &&
                      h_ce.primaries == JXL_PRIMARIES_2100 && h_ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                      "JxlQuality HDR profile Rec.2100 PQ preserved");

                const auto sdr12_path = tmp_dir / (std::wstring(L"q_") + tags[i] + L"_sdr.jxl");
                check(decode_jxl_for_test(sdr12_path, s_info, s_ce, s_px), "JxlQuality SDR12 decode");
                check(s_info.bits_per_sample == 12 &&
                      s_ce.primaries == JXL_PRIMARIES_SRGB && s_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "JxlQuality SDR12 profile sRGB preserved");

                qopts.sdr_copy_depth = SdrCopyDepth::Bits8;
                qopts.output_path = tmp_dir / (std::wstring(L"q8_") + tags[i] + L"_hdr.jxl");
                check(encode_and_write_capture(tex_hdr, qopts, nullptr, stats, err), err.c_str());
                sdr8_sizes[i] = stats.sdr_copy_bytes;
                const auto sdr8_path = tmp_dir / (std::wstring(L"q8_") + tags[i] + L"_sdr.jxl");
                check(decode_jxl_for_test(sdr8_path, s_info, s_ce, s_px), "JxlQuality SDR8 decode");
                check(s_info.bits_per_sample == 8 && s_ce.primaries == JXL_PRIMARIES_SRGB,
                      "JxlQuality SDR8 profile sRGB preserved");
            }

            check(hdr_sizes[2] <= hdr_sizes[1] && hdr_sizes[1] < hdr_sizes[0],
                  "JXL HDR size ordering Compact <= Balanced < Lossless");
            check(sdr12_sizes[2] <= sdr12_sizes[1] && sdr12_sizes[1] < sdr12_sizes[0],
                  "JXL SDR12 size ordering Compact <= Balanced < Lossless");
            check(sdr8_sizes[2] <= sdr8_sizes[1] && sdr8_sizes[1] < sdr8_sizes[0],
                  "JXL SDR8 size ordering Compact <= Balanced < Lossless");
        }

        CaptureEncodeOptions scrgb_opts;
        scrgb_opts.export_format = ExportFormat::JxlHdr;
        scrgb_opts.sdr_copy_format = SdrCopyFormat::Off;
        scrgb_opts.output_path = tmp_dir / L"test_scrgb_hdr.jxl";
        check(encode_and_write_capture(raw, scrgb_opts, nullptr, stats, err), err.c_str());
        const auto bytes_scrgb = read_file_bytes(scrgb_opts.output_path);
        check(has_valid_jxl_signature(bytes_scrgb), "JXL scRGB->16bit PQ signature");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(scrgb_opts.output_path, info, ce, px), "JXL scRGB->16bit PQ decode");
            check(info.bits_per_sample == 16 && info.intensity_target >= 9999.0f &&
                  ce.primaries == JXL_PRIMARIES_2100 && ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                  "JXL scRGB->16bit PQ profile preserved");
        }
    }

    {
        RawCaptureData scene;
        scene.width = 128;
        scene.height = 128;
        scene.dxgi_format = 24;
        scene.color_kind = SourceColorKind::Hdr10Pq;
        scene.pixel_stride = 4;
        scene.row_stride = 128 * 4;
        scene.pixels.resize(128u * 128u * 4u);
        for (uint32_t y = 0; y < 128; ++y) {
            for (uint32_t x = 0; x < 128; ++x) {
                const float u = static_cast<float>(x) / 127.0f;
                const float v = static_cast<float>(y) / 127.0f;
                const float wave = 0.08f * std::sin(u * 18.0f) * std::cos(v * 14.0f);
                const float base_nits = 5.0f + 220.0f * u + 400.0f * (v * v);
                const int dx = static_cast<int>(x) - 96;
                const int dy = static_cast<int>(y) - 32;
                const float spec = (dx * dx + dy * dy < 196) ? 600.0f : 0.0f;
                const float3 nits709 = {
                    std::max(1.0f, base_nits * (0.95f + 0.25f * u + wave) + spec),
                    std::max(1.0f, base_nits * (0.85f + 0.15f * v - wave) + spec * 0.9f),
                    std::max(1.0f, base_nits * (0.75f + 0.30f * (1.0f - u) + wave * 0.5f) + spec * 0.8f)};
                const float3 pq = nits_to_pq3(max3(bt709_to_bt2020(nits709), 0.0f));
                const uint32_t rq = static_cast<uint32_t>(std::clamp(std::lround(pq.x * 1023.0f), 0L, 1023L));
                const uint32_t gq = static_cast<uint32_t>(std::clamp(std::lround(pq.y * 1023.0f), 0L, 1023L));
                const uint32_t bq = static_cast<uint32_t>(std::clamp(std::lround(pq.z * 1023.0f), 0L, 1023L));
                const uint32_t packed = (3u << 30) | (bq << 20) | (gq << 10) | rq;
                std::memcpy(scene.pixels.data() + (static_cast<size_t>(y) * 128u + x) * 4u, &packed, 4);
            }
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::JxlHdr;
        opts.sdr_copy_format = SdrCopyFormat::Jxl;
        opts.sdr_copy_depth = SdrCopyDepth::Bits12;

        std::vector<uint16_t> hdr_px[3];
        std::vector<uint16_t> sdr_px[3];
        const JxlQuality qs[3] = {JxlQuality::Lossless, JxlQuality::Balanced, JxlQuality::Compact};
        const wchar_t *names[3] = {L"fid_ll_hdr.jxl", L"fid_bal_hdr.jxl", L"fid_cmp_hdr.jxl"};
        const wchar_t *snames[3] = {L"fid_ll_sdr.jxl", L"fid_bal_sdr.jxl", L"fid_cmp_sdr.jxl"};

        for (int i = 0; i < 3; ++i) {
            opts.jxl_quality = qs[i];
            opts.output_path = tmp_dir / names[i];
            check(encode_and_write_capture(scene, opts, nullptr, stats, err), err.c_str());
            JxlBasicInfo hi{}, si{};
            JxlColorEncoding hce{}, sce{};
            check(decode_jxl_for_test(opts.output_path, hi, hce, hdr_px[i]), "Lossy fidelity HDR decode");
            check(decode_jxl_for_test(tmp_dir / snames[i], si, sce, sdr_px[i]), "Lossy fidelity SDR12 decode");
        }

        auto compute_rmse = [](const std::vector<uint16_t> &a, const std::vector<uint16_t> &b) -> double {
            if (a.size() != b.size() || a.empty()) return 1e9;
            double sum_sq = 0.0;
            for (size_t i = 0; i < a.size(); ++i) {
                const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
                sum_sq += d * d;
            }
            return std::sqrt(sum_sq / static_cast<double>(a.size()));
        };

        const double hdr_rmse_bal = compute_rmse(hdr_px[0], hdr_px[1]);
        const double hdr_rmse_cmp = compute_rmse(hdr_px[0], hdr_px[2]);
        const double sdr_rmse_bal = compute_rmse(sdr_px[0], sdr_px[1]);
        const double sdr_rmse_cmp = compute_rmse(sdr_px[0], sdr_px[2]);
        check(hdr_rmse_bal < 6.0, "Balanced HDR10 JXL decoded RMSE < 6 codes (out of 1023)");
        check(hdr_rmse_cmp < 12.0, "Compact HDR10 JXL decoded RMSE < 12 codes (out of 1023)");
        check(hdr_rmse_bal <= hdr_rmse_cmp + 0.5, "Balanced HDR10 JXL fidelity >= Compact");
        check(sdr_rmse_bal < 20.0, "Balanced SDR12 JXL decoded RMSE < 20 codes (out of 4095)");
        check(sdr_rmse_cmp < 40.0, "Compact SDR12 JXL decoded RMSE < 40 codes (out of 4095)");
        check(sdr_rmse_bal <= sdr_rmse_cmp + 1.0, "Balanced SDR12 JXL fidelity >= Compact");
    }

    {
        RawCaptureData hdr_const;
        hdr_const.width = 32;
        hdr_const.height = 16;
        hdr_const.dxgi_format = 10;
        hdr_const.color_kind = SourceColorKind::ScRgb;
        hdr_const.pixel_stride = 8;
        hdr_const.row_stride = 32 * 8;
        hdr_const.pixels.resize(32u * 16u * 8u);
        const float3 scene_nits = {420.0f, 180.0f, 95.0f};
        const uint16_t px_fp16[4] = {
            float_to_half(scene_nits.x / kScRgbUnitNits),
            float_to_half(scene_nits.y / kScRgbUnitNits),
            float_to_half(scene_nits.z / kScRgbUnitNits),
            float_to_half(1.0f)};
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(hdr_const.pixels.data() + i * 8u, px_fp16, 8);
        }
        const float3 decoded_nits = {
            half_to_float(px_fp16[0]) * kScRgbUnitNits,
            half_to_float(px_fp16[1]) * kScRgbUnitNits,
            half_to_float(px_fp16[2]) * kScRgbUnitNits};

        for (ToneCurve curve : {ToneCurve::Bt2390, ToneCurve::AgX}) {
            const float3 ref_srgb = linear_to_srgb(
                tonemap_linear_sdr(decoded_nits, static_cast<int>(curve), 0.25f, 203.0f, 1000.0f));
            CaptureEncodeOptions opts;
            opts.tone_curve = curve;
            opts.exposure_ev = 0.25f;
            opts.paper_white_nits = 203.0f;
            opts.reported_peak_nits = 1000.0f;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.jxl_quality = JxlQuality::Lossless;

            opts.export_format = ExportFormat::PngSdr16;
            opts.output_path = tmp_dir / (curve == ToneCurve::AgX ? L"curve_agx.png" : L"curve_bt2390.png");
            check(encode_and_write_capture(hdr_const, opts, nullptr, stats, err), err.c_str());
            {
                uint32_t pw = 0, ph = 0;
                uint8_t pbd = 0;
                std::vector<uint8_t> px;
                check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16,
                      "Curve PngSdr16 decode");
                const int er = static_cast<int>(std::lround(ref_srgb.x * 65535.0f));
                const int eg = static_cast<int>(std::lround(ref_srgb.y * 65535.0f));
                const int eb = static_cast<int>(std::lround(ref_srgb.z * 65535.0f));
                check(std::abs(static_cast<int>(read_be16(&px[0])) - er) <= 2 &&
                      std::abs(static_cast<int>(read_be16(&px[2])) - eg) <= 2 &&
                      std::abs(static_cast<int>(read_be16(&px[4])) - eb) <= 2,
                      "AgX/BT.2390 PngSdr16 output matches reference color math");
            }

            opts.export_format = ExportFormat::JxlSdr12;
            opts.output_path = tmp_dir / (curve == ToneCurve::AgX ? L"curve_agx.jxl" : L"curve_bt2390.jxl");
            check(encode_and_write_capture(hdr_const, opts, nullptr, stats, err), err.c_str());
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(opts.output_path, info, ce, px) && info.bits_per_sample == 12,
                      "Curve JxlSdr12 decode");
                const int er = static_cast<int>(std::lround(ref_srgb.x * 4095.0f));
                const int eg = static_cast<int>(std::lround(ref_srgb.y * 4095.0f));
                const int eb = static_cast<int>(std::lround(ref_srgb.z * 4095.0f));
                check(std::abs(static_cast<int>(px[0]) - er) <= 2 &&
                      std::abs(static_cast<int>(px[1]) - eg) <= 2 &&
                      std::abs(static_cast<int>(px[2]) - eb) <= 2,
                      "AgX/BT.2390 JxlSdr12 output matches reference color math");
            }
        }
    }

    {
        RawCaptureData sat_red;
        sat_red.width = 32;
        sat_red.height = 16;
        sat_red.dxgi_format = 24;
        sat_red.color_kind = SourceColorKind::Hdr10Pq;
        sat_red.pixel_stride = 4;
        sat_red.row_stride = 32 * 4;
        sat_red.pixels.resize(32u * 16u * 4u);
        const uint32_t qr = static_cast<uint32_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
        const uint32_t packed = (3u << 30) | qr;
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(sat_red.pixels.data() + i * 4u, &packed, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"cta861_maxfall_red.png";
        check(encode_and_write_capture(sat_red, opts, nullptr, stats, err), err.c_str());
        check(std::fabs(stats.max_cll_nits - 203.0f) < 3.0f, "CTA-861.3 MaxCLL ~203 nits on pure red");
        check(std::fabs(stats.max_fall_nits - 203.0f) < 3.0f,
              "CTA-861.3 MaxFALL ~203 nits (maxRGB), not BT.2020 luma (~53 nits)");
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "CTA-861.3 PNG valid");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(clli != nullptr && clli->data.size() == 8, "CTA-861.3 cLLI chunk present");
        if (clli && clli->data.size() == 8) {
            const float fall_chunk = static_cast<float>(read_be32(clli->data.data() + 4)) / 10000.0f;
            check(std::fabs(fall_chunk - 203.0f) < 3.0f, "cLLI MaxFALL matches CTA-861.3 maxRGB (~203 nits)");
        }
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

} // namespace su::test
