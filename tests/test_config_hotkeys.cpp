#include "test_common.hpp"
#include "config.hpp"
#include "display_hooks.hpp"
#include "hotkey_input.hpp"
#include "log.hpp"
#include "viewfinder.hpp"

#include <cmath>
#include <limits>
#include <string>

namespace su::test {

void run_config_hotkey_tests() {
    Settings def;
    check(def.export_format == ExportFormat::PngHdr16, "Default HDR export_format is PngHdr16");
    check(def.sdr_export_format == ExportFormat::PngSdr16, "Default SDR export_format is PngSdr16");
    check(def.jxl_quality == JxlQuality::Balanced, "Default jxl_quality is Balanced");
    check(def.exr_primaries == ExrPrimaries::Rec2020, "Default exr_primaries is Rec2020");
    check(def.tone_curve == ToneCurve::Neutral, "Default tone_curve is Neutral");
    check(def.sdr_copy_auto, "Default sdr_copy_auto is true");
    check(def.capture_vk == 0x2C && !def.capture_ctrl && !def.capture_shift &&
          def.capture_alt_mode == CaptureAltMode::Right,
          "Default shortcut is Right Alt + Print Screen");
    check(def.viewfinder_mode == ViewfinderMode::Normal && !def.native_hdr_preview,
          "Session-only viewfinder_mode and native_hdr_preview default to Normal/false");
    check(format_hotkey(0, false, false, CaptureAltMode::Off) == "None" &&
          format_hotkey(0, true, true, CaptureAltMode::Right) == "None",
          "format_hotkey formats vk == 0 as None");
    check(format_hotkey(def.capture_vk, def.capture_ctrl, def.capture_shift, def.capture_alt_mode) == "Right Alt + Print Screen",
          "format_hotkey formats Right Alt + Print Screen");
    check(format_hotkey('S', true, false, CaptureAltMode::Off) == "Ctrl + S",
          "format_hotkey formats layout-independent ASCII letter");
    check(format_hotkey('7', false, true, CaptureAltMode::Left) == "Shift + Left Alt + 7",
          "format_hotkey formats layout-independent ASCII digit and Left Alt");
    check(format_hotkey(0x78, true, true, CaptureAltMode::Any) == "Ctrl + Shift + Alt + F9",
          "format_hotkey formats Ctrl + Shift + Alt + F9");

    check(is_forbidden_capture_vk(0x10) && is_forbidden_capture_vk(0xA2) && is_forbidden_capture_vk(0xA5),
          "is_forbidden_capture_vk rejects modifier keys");
    check(is_forbidden_capture_vk(0x5B) && is_forbidden_capture_vk(0x5D) && is_forbidden_capture_vk(0x1B),
          "is_forbidden_capture_vk rejects Win, Apps and Escape");
    check(is_forbidden_capture_vk(0x00) && is_forbidden_capture_vk(0x01) && is_forbidden_capture_vk(0xFF),
          "is_forbidden_capture_vk rejects mouse and out-of-range virtual keys");
    check(!is_forbidden_capture_vk(0x2C) && !is_forbidden_capture_vk(0x24) &&
          !is_forbidden_capture_vk('S') && !is_forbidden_capture_vk(0x78),
          "is_forbidden_capture_vk accepts Print Screen, Home, S and F9");

    {
        const ModifierState altgr = normalize_modifier_state(
            true, false, false, false, false, true);
        check(!altgr.ctrl && !altgr.shift && altgr.r_alt && !altgr.l_alt && altgr.alt_any &&
              altgr.alt_mode == CaptureAltMode::Right,
              "AltGr strips synthesized VK_LCONTROL and reports Right Alt");
        check(modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Right),
              "AltGr matches Right Alt without Ctrl");
        check(!modifiers_match_hotkey(altgr, true, false, CaptureAltMode::Right),
              "AltGr does not falsely match Ctrl + Right Alt");
        check(modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Any),
              "AltGr matches Alt Any");
        check(!modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Left),
              "AltGr does not match Left Alt");

        const ModifierState us_ralt = normalize_modifier_state(
            false, false, false, false, false, true);
        check(!us_ralt.ctrl && us_ralt.alt_mode == CaptureAltMode::Right,
              "US Right Alt reports Right Alt without Ctrl");
        check(modifiers_match_hotkey(us_ralt, false, false, CaptureAltMode::Right),
              "US Right Alt matches Right Alt");
        check(modifiers_match_hotkey(us_ralt, false, false, CaptureAltMode::Any),
              "US Right Alt matches Alt Any");

        const ModifierState rctrl_ralt = normalize_modifier_state(
            true, true, false, false, false, true);
        check(rctrl_ralt.ctrl && rctrl_ralt.alt_mode == CaptureAltMode::Right,
              "Real Right Ctrl + Right Alt preserves Ctrl");
        check(modifiers_match_hotkey(rctrl_ralt, true, false, CaptureAltMode::Right),
              "Real Right Ctrl + Right Alt matches Ctrl + Right Alt");

        const ModifierState ctrl_only = normalize_modifier_state(
            true, false, false, false, false, false);
        check(modifiers_match_hotkey(ctrl_only, true, false, CaptureAltMode::Off),
              "Ctrl-only matches Ctrl without Alt");
        check(!modifiers_match_hotkey(ctrl_only, false, false, CaptureAltMode::Off),
              "Ctrl-only rejected when Ctrl not wanted");

        const ModifierState shift_only = normalize_modifier_state(
            false, false, true, false, false, false);
        check(modifiers_match_hotkey(shift_only, false, true, CaptureAltMode::Off),
              "Shift-only matches Shift");
        check(!modifiers_match_hotkey(shift_only, false, false, CaptureAltMode::Off),
              "Shift-only rejected when Shift not wanted");

        const ModifierState fb_alt_shift = normalize_modifier_state(
            false, false, false, false, false, false, true, true);
        check(!fb_alt_shift.ctrl && fb_alt_shift.shift && fb_alt_shift.alt_any &&
              fb_alt_shift.alt_mode == CaptureAltMode::Any,
              "Runtime fallback Alt + Shift sets Any Alt without Ctrl");
        check(modifiers_match_hotkey(fb_alt_shift, false, true, CaptureAltMode::Any),
              "Runtime fallback Alt + Shift matches Shift + Alt Any");
        check(!modifiers_match_hotkey(fb_alt_shift, false, true, CaptureAltMode::Right),
              "Runtime fallback Alt Any does not match Right Alt");

        const ModifierState fb_ctrl_only = normalize_modifier_state(
            false, false, false, false, false, false, false, false, true);
        check(fb_ctrl_only.ctrl && !fb_ctrl_only.shift && !fb_ctrl_only.alt_any &&
              fb_ctrl_only.alt_mode == CaptureAltMode::Off,
              "Runtime fallback Ctrl sets ctrl when async l_ctrl/r_ctrl are zero");
        check(modifiers_match_hotkey(fb_ctrl_only, true, false, CaptureAltMode::Off),
              "Runtime fallback Ctrl matches Ctrl hotkey");
        check(!modifiers_match_hotkey(fb_ctrl_only, false, false, CaptureAltMode::Off),
              "Runtime fallback Ctrl rejected when Ctrl not wanted");

        const ModifierState altgr_fb_both = normalize_modifier_state(
            true, false, false, false, false, true, false, false, true);
        check(!altgr_fb_both.ctrl && altgr_fb_both.r_alt && !altgr_fb_both.l_alt &&
              altgr_fb_both.alt_mode == CaptureAltMode::Right,
              "AltGr suppresses both l_ctrl and fallback_ctrl when r_alt is held without r_ctrl");
        check(modifiers_match_hotkey(altgr_fb_both, false, false, CaptureAltMode::Right),
              "AltGr with fallback_ctrl matches Right Alt without Ctrl");
        check(!modifiers_match_hotkey(altgr_fb_both, true, false, CaptureAltMode::Right),
              "AltGr with fallback_ctrl does not falsely match Ctrl + Right Alt");

        const ModifierState altgr_fb_only = normalize_modifier_state(
            false, false, false, false, false, true, false, false, true);
        check(!altgr_fb_only.ctrl && altgr_fb_only.alt_mode == CaptureAltMode::Right,
              "AltGr suppresses fallback_ctrl alone when r_alt is held without r_ctrl");

        const ModifierState rctrl_ralt_fb = normalize_modifier_state(
            false, true, false, false, false, true, false, false, true);
        check(rctrl_ralt_fb.ctrl && rctrl_ralt_fb.alt_mode == CaptureAltMode::Right,
              "Real Right Ctrl + Right Alt with fallback_ctrl preserves Ctrl");

        const ModifierState win_ralt = normalize_modifier_state(
            false, false, false, false, false, true, false, false, false, true);
        check(win_ralt.win && !modifiers_match_hotkey(win_ralt, false, false, CaptureAltMode::Right),
              "Windows key prevents matching Right Alt hotkey");
        const ModifierState win_shift = normalize_modifier_state(
            false, false, true, false, false, false, false, false, false, true);
        check(!modifiers_match_hotkey(win_shift, false, true, CaptureAltMode::Off),
              "Win + Shift does not match Shift hotkey (Win+Shift+S guard)");

        const ModifierState both_alt_altgr = normalize_modifier_state(
            true, false, false, false, true, true, false, true, true);
        check(!both_alt_altgr.ctrl && both_alt_altgr.alt_mode == CaptureAltMode::Any,
              "Both Alts on AltGr layout strip synthetic LControl and report Any Alt");

        check(format_hotkey_modifiers(false, false, CaptureAltMode::Off).empty(),
              "format_hotkey_modifiers empty when no modifiers held");
        check(format_hotkey_modifiers(false, false, CaptureAltMode::Right) == "Right Alt + ",
              "format_hotkey_modifiers formats Right Alt prefix");
        check(format_hotkey_modifiers(true, true, CaptureAltMode::Left) == "Ctrl + Shift + Left Alt + ",
              "format_hotkey_modifiers formats Ctrl + Shift + Left Alt prefix");

        const int ascii_vks[] = {
            0x08, 0x09, 0x0D, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
            0x2C, 0x2D, 0x2E, 0x60, 0x69, 0x6A, 0x6B, 0x6D, 0x6E, 0x6F,
            0x70, 0x7B, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0, 0xDB, 0xDC, 0xDD, 0xDE
        };
        bool all_ascii_names = true;
        for (int vk : ascii_vks) {
            const std::string lbl = format_hotkey(vk, false, false, CaptureAltMode::Right);
            if (lbl.rfind("Right Alt + ", 0) != 0 || lbl.size() <= 12) {
                all_ascii_names = false;
                break;
            }
            for (unsigned char ch : lbl) {
                if (ch < 0x20 || ch > 0x7E) {
                    all_ascii_names = false;
                    break;
                }
            }
        }
        check(all_ascii_names, "format_hotkey produces layout-independent printable ASCII names");
        check(format_hotkey(0x24, false, false, CaptureAltMode::Right) == "Right Alt + Home",
              "format_hotkey formats Right Alt + Home");
        check(format_hotkey(0x65, false, false, CaptureAltMode::Right) == "Right Alt + Numpad 5",
              "format_hotkey formats Right Alt + Numpad 5");
        check(format_hotkey(-1, false, false, CaptureAltMode::Off) == "0xFF" &&
              format_hotkey(0x100, false, false, CaptureAltMode::Off) == "0x00" &&
              format_hotkey(0x100, true, false, CaptureAltMode::Off) == "Ctrl + 0x00",
              "format_hotkey formats negative and out-of-range virtual keys safely");

        (void)raw_async_key_down(0xA5);

        const ReShadeKeyBinding rs_home{0x24u, false, false, false};
        Settings s_ralt_home = def;
        s_ralt_home.capture_vk = 0x24;
        s_ralt_home.capture_alt_mode = CaptureAltMode::Right;
        check(!hotkey_conflicts_with_reshade_overlay(def, rs_home, true) &&
              !hotkey_conflicts_with_reshade_overlay(def, rs_home, false),
              "Default Right Alt + Print Screen never conflicts with Home overlay key");
        check(!hotkey_conflicts_with_reshade_overlay(s_ralt_home, rs_home, true),
              "Right Alt + Home does not conflict with Home when ForceShortcutModifiers is on");
        check(hotkey_conflicts_with_reshade_overlay(s_ralt_home, rs_home, false),
              "Right Alt + Home conflicts with Home when ForceShortcutModifiers is off");
        Settings s_bare_home = def;
        s_bare_home.capture_vk = 0x24;
        s_bare_home.capture_alt_mode = CaptureAltMode::Off;
        check(hotkey_conflicts_with_reshade_overlay(s_bare_home, rs_home, true),
              "Bare Home conflicts with Home overlay key");
        check(!hotkey_conflicts_with_reshade_overlay(s_bare_home, ReShadeKeyBinding{}, false),
              "Unbound ReShade overlay key (0,0,0,0) never conflicts");
        const ReShadeKeyBinding rs_prtsc{0x2Cu, false, false, false};
        check(!hotkey_conflicts_with_reshade_overlay(def, rs_prtsc, true),
              "Right Alt + Print Screen does not match bare Print Screen when ForceShortcutModifiers is on");
        check(hotkey_conflicts_with_reshade_overlay(def, rs_prtsc, false),
              "Right Alt + Print Screen matches bare Print Screen when ForceShortcutModifiers is off");
        const ReShadeKeyBinding rs_ctrl_prtsc{0x2Cu, true, false, false};
        check(!hotkey_conflicts_with_reshade_overlay(def, rs_ctrl_prtsc, false),
              "Right Alt + Print Screen does not match Ctrl + Print Screen when ForceShortcutModifiers is off");
        check(!hotkey_binding_conflicts_with_reshade(0, false, false, CaptureAltMode::Off, rs_home, true) &&
              !hotkey_binding_conflicts_with_reshade(0, false, false, CaptureAltMode::Off, rs_home, false),
              "Unbound vk == 0 never conflicts with ReShade overlay key");
        check(hotkey_binding_conflicts_with_reshade(0x24, false, false, CaptureAltMode::Off, rs_home, true),
              "hotkey_binding_conflicts_with_reshade detects matching binding");

        reset_hotkey_suppression();
        check(!is_hotkey_capture_suppressed(), "Hotkey suppression initially off");
        set_hotkey_text_input_active(true, 10u);
        check(is_hotkey_capture_suppressed(), "Text input suppresses capture hotkeys");
        expire_hotkey_listening(13u);
        check(!is_hotkey_capture_suppressed(), "Text input suppression expires after >2 stale frames");
        set_hotkey_listening(true, 20u);
        check(is_hotkey_listening_active() && is_hotkey_capture_suppressed(),
              "Listening activates suppression");
        expire_hotkey_listening(23u);
        check(!is_hotkey_listening_active() && !is_hotkey_capture_suppressed(),
              "Listening expires after >2 stale frames");
        reset_hotkey_suppression();
    }

    check(normalize_output_dir_input("  \"G:\\Shots\\Out\"  ") == "G:\\Shots\\Out",
          "normalize_output_dir_input trims quotes and whitespace");
    check(normalize_output_dir_input("  \"G:\\Shots, HDR\\Out\"  ") == "G:\\Shots, HDR\\Out",
          "normalize_output_dir_input preserves commas inside folder paths");
    check(normalize_output_dir_input("  C:\\  ") == "C:\\",
          "normalize_output_dir_input preserves drive root backslash");
    check(normalize_output_dir_input(std::string("G:\\Shots\0trailing", 17)) == "G:\\Shots",
          "normalize_output_dir_input truncates cleanly at embedded NUL");
    check(!resolve_output_dir(def).empty(), "resolve_output_dir yields default path");
    Settings rel_cfg = def;
    rel_cfg.output_dir_utf8 = "CustomOut";
    check(resolve_output_dir(rel_cfg).filename() == L"CustomOut", "resolve_output_dir keeps relative subdir");
    Settings uni_cfg = def;
    uni_cfg.output_dir_utf8 = reinterpret_cast<const char *>(u8"Shots, HDR\\Shots_\u00E9_\u65E5");
    check(classify_output_dir_mode(uni_cfg) == OutputDirMode::CustomRelative &&
          resolve_output_dir(uni_cfg).filename() == L"Shots_\u00E9_\u65E5",
          "resolve_output_dir preserves commas and UTF-8 Unicode relative paths");

    check(resolve_effective_export_format(def, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngSdr16,
          "Default 10-bit upgraded SDR uses PngSdr16");
    check(resolve_effective_export_format(def, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::PngSdr16,
          "Default FP16 upgraded SDR uses PngSdr16");
    check(resolve_effective_export_format(def, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::PngSdr8,
          "Default 8-bit SDR steps down to PngSdr8");
    check(resolve_effective_export_format(def, true, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngHdr16,
          "Default HDR uses PngHdr16");

    check(resolve_effective_sdr_copy_format(def, true, false) == SdrCopyFormat::Png,
          "Auto SDR copy is Png for HDR game on SDR monitor");
    check(resolve_effective_sdr_copy_format(def, true, true) == SdrCopyFormat::Off,
          "Auto SDR copy is Off for HDR game on Native HDR monitor");
    check(resolve_effective_sdr_copy_format(def, false, false) == SdrCopyFormat::Off,
          "Auto SDR copy is Off for SDR game");

    Settings manual = def;
    manual.sdr_copy_auto = false;
    manual.sdr_copy_format = SdrCopyFormat::Jxl;
    check(resolve_effective_sdr_copy_format(manual, true, true) == SdrCopyFormat::Jxl,
          "Manual SDR copy Jxl honored on Native HDR monitor");
    check(resolve_effective_sdr_copy_format(manual, false, false) == SdrCopyFormat::Off,
          "Manual SDR copy suppressed on SDR source");

    Settings s;
    s.export_format = ExportFormat::JxlHdr;
    s.sdr_export_format = ExportFormat::JxlSdr12;

    check(resolve_effective_export_format(s, true, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::JxlHdr,
          "HDR source keeps JxlHdr");

    check(resolve_effective_export_format(s, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::JxlSdr12,
          "10-bit SDR keeps JxlSdr12");
    check(resolve_effective_export_format(s, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::JxlSdr12,
          "FP16 SDR keeps JxlSdr12");
    check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::JxlSdr8,
          "8-bit SDR steps JxlSdr12 down to JxlSdr8");
    s.sdr_export_format = ExportFormat::PngSdr16;
    check(resolve_effective_export_format(s, false, reshade::api::format::b8g8r8a8_unorm_srgb) == ExportFormat::PngSdr8,
          "8-bit SDR steps PngSdr16 down to PngSdr8");

    s.sdr_copy_depth = SdrCopyDepth::Bits12;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits12,
          "12-bit SDR copy depth kept for JXL");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits16,
          "12-bit SDR copy depth maps to 16-bit for PNG");
    s.sdr_copy_depth = SdrCopyDepth::Bits8;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits8,
          "8-bit SDR copy depth unchanged for PNG");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits8,
          "8-bit SDR copy depth unchanged for JXL");
    s.sdr_copy_depth = SdrCopyDepth::Bits16;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits12,
          "16-bit SDR copy depth resolves to 12-bit for JXL");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits16,
          "16-bit SDR copy depth kept for PNG");

    check(is_hdr_export_format(ExportFormat::ExrHdr16),
          "ExrHdr16 remains an HDR export format");
    check(is_valid_sdr_export_format(ExportFormat::ExrHdr16) &&
          is_valid_sdr_export_format(ExportFormat::PngSdr8) &&
          is_valid_sdr_export_format(ExportFormat::PngSdr16) &&
          is_valid_sdr_export_format(ExportFormat::JxlSdr8) &&
          is_valid_sdr_export_format(ExportFormat::JxlSdr12) &&
          !is_valid_sdr_export_format(ExportFormat::PngHdr16) &&
          !is_valid_sdr_export_format(ExportFormat::JxlHdr),
          "is_valid_sdr_export_format accepts SDR formats and ExrHdr16 while rejecting PngHdr16/JxlHdr");

    s.sdr_export_format = ExportFormat::ExrHdr16;
    check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::ExrHdr16,
          "ExrHdr16 accepted in sdr_export_format on 8-bit SDR without downgrade");
    check(resolve_effective_export_format(s, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::ExrHdr16,
          "ExrHdr16 accepted in sdr_export_format on 10-bit SDR");
    check(resolve_effective_export_format(s, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::ExrHdr16,
          "ExrHdr16 accepted in sdr_export_format on FP16 SDR");

    for (ExportFormat bad_sdr : {ExportFormat::PngHdr16, ExportFormat::JxlHdr}) {
        s.sdr_export_format = bad_sdr;
        check(resolve_effective_export_format(s, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngSdr16,
              "PngHdr16/JxlHdr in sdr_export_format falls back to PngSdr16 on 10-bit");
        check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::PngSdr8,
              "PngHdr16/JxlHdr in sdr_export_format falls back to PngSdr8 on 8-bit");
    }

    s.reported_peak_nits = 900.0f;
    check(std::fabs(compute_effective_reported_peak_nits(s, true, 1200.0f) - 1200.0f) < 1e-4f,
          "Native HDR uses real reported peak");
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 900.0f) < 1e-4f,
          "Spoofed SDR keeps user reported_peak_nits");
    s.reported_peak_nits = std::numeric_limits<float>::quiet_NaN();
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 1000.0f) < 1e-4f,
          "compute_effective_reported_peak_nits sanitizes NaN to 1000 nits");
    s.reported_peak_nits = std::numeric_limits<float>::infinity();
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 1000.0f) < 1e-4f,
          "compute_effective_reported_peak_nits sanitizes +Inf to 1000 nits");
    s.reported_peak_nits = -std::numeric_limits<float>::infinity();
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 1000.0f) < 1e-4f,
          "compute_effective_reported_peak_nits sanitizes -Inf to 1000 nits");
    s.reported_peak_nits = 100.0f;
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 400.0f) < 1e-4f,
          "compute_effective_reported_peak_nits clamps low peak to 400 nits");
    s.reported_peak_nits = 25000.0f;
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 10000.0f) < 1e-4f,
          "compute_effective_reported_peak_nits clamps high peak to 10000 nits");

    {
        check(is_reshade_alive(), "log alive flag starts true");
        SU_LOG("no-host log test %d", 1);
        SU_WARN("no-host warn test");
        set_reshade_alive(false);
        check(!is_reshade_alive(), "set_reshade_alive(false) clears alive flag");
        SU_LOG("suppressed log test %d", 1);
        SU_WARN("suppressed warn test");
        check(!exchange_reshade_alive(true), "exchange_reshade_alive returns prior false");
        check(is_reshade_alive(), "exchange_reshade_alive sets true");
    }

    {
        constexpr char kCaseWs[] = " OTHER.ADDON64 \0 SCREENSHOTS_UNCHAINED.ADDON64 \0 foo.addon";
        constexpr char kStem[] = "alpha.addon64\0screenshots_unchained\0beta.addon64";
        constexpr char kRenamed[] = "foo.addon64\0 CUSTOM_ADDON ";
        constexpr char kSubstr[] = "screenshots_unchained_v2.addon64\0my_screenshots_unchained.addon64";
        check(is_addon_listed_in_early_load_array(kCaseWs, sizeof(kCaseWs), "screenshots_unchained.addon64"),
              "Early-load array case-insensitive and whitespace-trimmed token match");
        check(is_addon_listed_in_early_load_array(kStem, sizeof(kStem), "screenshots_unchained.addon64"),
              "Early-load array stem token match");
        check(is_addon_listed_in_early_load_array(kRenamed, sizeof(kRenamed), "custom_addon.addon64"),
              "Early-load array matches renamed addon stem");
        check(!is_addon_listed_in_early_load_array(kSubstr, sizeof(kSubstr), "screenshots_unchained.addon64"),
              "Early-load array rejects substring non-matches");
        check(!is_addon_listed_in_early_load_array("", 0, "screenshots_unchained.addon64") &&
              !is_addon_listed_in_early_load_array("screenshots_unchained.addon64", 29, ""),
              "Early-load array rejects empty buffer or empty filename");
        check(!is_addon_listed_in_early_load_ini("screenshots_unchained.addon64"),
              "is_addon_listed_in_early_load_ini safely returns false without ReShade host");
        check(!get_self_addon_filename().empty(), "get_self_addon_filename returns non-empty module filename");

        {
            constexpr char kNullSingle[] = "screenshots_unchained.addon64";
            constexpr char kNullMulti[] = "other.addon64\0" "screenshots_unchained.addon64\0" "third.addon64";
            constexpr char kNullMissing[] = "other.addon64\0" "my_screenshots_unchained.addon64";
            constexpr char kEmbeddedComma[] = "other.addon64,screenshots_unchained.addon64";
            check(is_addon_listed_in_early_load_array(kNullSingle, sizeof(kNullSingle), "screenshots_unchained.addon64"),
                  "Early-load null array matches single element with trailing NUL");
            check(is_addon_listed_in_early_load_array(kNullMulti, sizeof(kNullMulti) - 1, "screenshots_unchained.addon64"),
                  "Early-load null array matches multi-element buffer");
            check(!is_addon_listed_in_early_load_array(kNullMissing, sizeof(kNullMissing), "screenshots_unchained.addon64"),
                  "Early-load null array rejects missing item");
            check(!is_addon_listed_in_early_load_array(kEmbeddedComma, sizeof(kEmbeddedComma), "screenshots_unchained.addon64"),
                  "Early-load null array rejects comma-joined single element");

            const std::string p0 = pack_reshade_config_array({});
            const std::string p1 = pack_reshade_config_array({"a.addon64"});
            const std::string p2 = pack_reshade_config_array({"a.addon64", "b.addon64"});
            const std::string p3 = pack_reshade_config_array({"a.addon64", "b.addon64", "c.addon64"});
            const std::string expected_p2 = std::string("a.addon64") + '\0' + "b.addon64";
            const std::string expected_p3 = expected_p2 + '\0' + "c.addon64";
            check(p0.empty() && p1 == "a.addon64" && p2 == expected_p2 && p3 == expected_p3 &&
                  p3.find(',') == std::string::npos,
                  "pack_reshade_config_array joins items with NUL delimiters and no commas");

            ReShadeKeyBinding kb{};
            constexpr char kPrtScAlt[] = "44\0" "0\0" "0\0" "1";
            constexpr char kHomeCtrlShift[] = "36\0" "1\0" "1\0" "0";
            constexpr char kHomeOnly[] = "36";
            constexpr char kCsv[] = "44,0,1,0";
            constexpr char kCsvEmptyMid[] = "36,,1,0";
            constexpr char kBadZero[] = "0\0" "0\0" "0\0" "0";
            constexpr char kBadAlpha[] = "abc";
            check(parse_reshade_key_binding(kPrtScAlt, sizeof(kPrtScAlt), kb) &&
                  kb.vk == 44u && !kb.ctrl && !kb.shift && kb.alt,
                  "parse_reshade_key_binding handles ReShade NUL-delimited Print Screen + Alt");
            check(parse_reshade_key_binding(kHomeCtrlShift, sizeof(kHomeCtrlShift) - 1, kb) &&
                  kb.vk == 36u && kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles ReShade NUL-delimited Ctrl+Shift+Home");
            check(parse_reshade_key_binding(kHomeOnly, sizeof(kHomeOnly), kb) &&
                  kb.vk == 36u && !kb.ctrl && !kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles single-element key");
            check(parse_reshade_key_binding(kCsv, sizeof(kCsv) - 1, kb) &&
                  kb.vk == 44u && !kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles CSV key binding");
            check(parse_reshade_key_binding(kCsvEmptyMid, sizeof(kCsvEmptyMid) - 1, kb) &&
                  kb.vk == 36u && !kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding treats omitted middle slot as 0");
            check(!parse_reshade_key_binding("", 0, kb) &&
                  !parse_reshade_key_binding(kBadZero, sizeof(kBadZero), kb) &&
                  !parse_reshade_key_binding(kBadAlpha, sizeof(kBadAlpha) - 1, kb),
                  "parse_reshade_key_binding rejects empty, zero and non-numeric inputs");
            constexpr char kModOvPos[] = "44,99999999999999999999,0,0";
            constexpr char kModOvNeg[] = "44,-99999999999999999999,0,0";
            check(!parse_reshade_key_binding(kModOvPos, sizeof(kModOvPos) - 1, kb) &&
                  !parse_reshade_key_binding(kModOvNeg, sizeof(kModOvNeg) - 1, kb),
                  "parse_reshade_key_binding rejects 32-bit strtol ERANGE overflow in modifier slots");
            const std::string overlong_key(64, '9');
            check(!parse_reshade_key_binding(overlong_key.data(), overlong_key.size(), kb),
                  "parse_reshade_key_binding safely rejects 64-byte clamped oversized key");
            check(!default_settings().separate_window, "SeparateWindow defaults to false");
        }

        ReShadeKeyBinding rs_key{99u, true, true, true};
        check(!read_reshade_screenshot_key(nullptr, rs_key) && rs_key.vk == 0u && !rs_key.ctrl,
              "read_reshade_screenshot_key resets output and returns false without ReShade host");

        Settings dir_s = default_settings();
        check(classify_output_dir_mode(dir_s) == OutputDirMode::Default, "Empty output dir -> Default");
        dir_s.output_dir_utf8 = "   \"\"  ";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::Default, "Quoted empty output dir -> Default");
        dir_s.output_dir_utf8 = "  \"SubFolder\\Shots\"  ";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomRelative, "Relative path -> CustomRelative");
        dir_s.output_dir_utf8 = "G:\\Captures\\HDR";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomAbsolute, "Drive path -> CustomAbsolute");
        dir_s.output_dir_utf8 = "\\\\server\\share\\shots";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomAbsolute, "UNC path -> CustomAbsolute");
    }

    {
        Settings dirty = default_settings();
        dirty.export_format = static_cast<ExportFormat>(99);
        dirty.sdr_export_format = ExportFormat::PngHdr16;
        dirty.jxl_quality = static_cast<JxlQuality>(-5);
        dirty.capture_vk = 0x1B; // VK_ESCAPE
        dirty.exposure_ev = std::numeric_limits<float>::quiet_NaN();
        dirty.paper_white_nits = 900.0f;
        dirty.reported_peak_nits = 20000.0f;
        dirty.reported_min_nits = -1.0f;
        dirty.reported_max_fall = 50000.0f;
        dirty.output_dir_utf8 = "  \"MyShots\"  ";

        update_live_settings(dirty);
        const Settings live = get_settings_snapshot();
        check(live.export_format == ExportFormat::JxlSdr12 &&
              live.sdr_export_format == ExportFormat::PngSdr16 &&
              live.jxl_quality == JxlQuality::Lossless &&
              live.capture_vk == 0x2C &&
              std::isfinite(live.exposure_ev) && live.exposure_ev == 0.0f &&
              live.paper_white_nits == 400.0f &&
              live.reported_peak_nits == 10000.0f &&
              std::fabs(live.reported_min_nits - 0.0001f) < 1e-6f &&
              live.reported_max_fall == 10000.0f &&
              live.output_dir_utf8 == "MyShots",
              "update_live_settings sanitizes and clamps all fields");

        {
            Settings sdr_exr = default_settings();
            sdr_exr.sdr_export_format = ExportFormat::ExrHdr16;
            update_live_settings(sdr_exr);
            check(get_settings_snapshot().sdr_export_format == ExportFormat::ExrHdr16,
                  "update_live_settings preserves ExrHdr16 in sdr_export_format");

            sdr_exr.sdr_export_format = ExportFormat::JxlHdr;
            update_live_settings(sdr_exr);
            check(get_settings_snapshot().sdr_export_format == ExportFormat::PngSdr16,
                  "update_live_settings falls back JxlHdr in sdr_export_format to PngSdr16");
        }

        dirty.reported_peak_nits = 500.0f;
        dirty.reported_max_fall = 900.0f;
        apply_settings(dirty, nullptr);
        const Settings applied = get_settings_snapshot();
        check(applied.reported_peak_nits == 500.0f && applied.reported_max_fall == 500.0f,
              "apply_settings clamps reported_max_fall to reported_peak_nits");

        for (int bad_vk : {-1, 0x00, 0x01, 0x02, 0x07, 0x15, 0x1B, 0x5D, 0x5F, 0xE5, 0xE7, 0xF6, 0xFE, 0xFF, 0x100}) {
            Settings bad = default_settings();
            bad.capture_vk = bad_vk;
            update_live_settings(bad);
            const Settings snap = get_settings_snapshot();
            check(snap.capture_vk == 0x2C,
                  "Forbidden low/mouse/special/out-of-range capture_vk resets to VK_SNAPSHOT");
        }
        {
            Settings back_ok = default_settings();
            back_ok.capture_vk = 0x08;
            back_ok.viewfinder_mode = ViewfinderMode::ElZone;
            back_ok.native_hdr_preview = true;
            update_live_settings(back_ok);
            const Settings snap = get_settings_snapshot();
            check(snap.capture_vk == 0x08,
                  "Explicit VK_BACK capture_vk remains allowed");
            check(snap.viewfinder_mode == ViewfinderMode::ElZone && snap.native_hdr_preview,
                  "Live session-only viewfinder_mode and native_hdr_preview update in memory");
        }
        reset_settings(nullptr);
        {
            const Settings after_reset = get_settings_snapshot();
            check(after_reset.viewfinder_mode == ViewfinderMode::Normal &&
                  !after_reset.native_hdr_preview,
                  "reset_settings resets viewfinder_mode and native_hdr_preview");
        }
    }

    {
        ResizeLoopTracker tracker;
        check(!tracker.record(1920u, 1200u, 1000u),
              "ResizeLoopTracker steady single resize does not trip");
        check(!tracker.record(0u, 1200u, 1010u) && !tracker.record(1920u, 0u, 1020u),
              "ResizeLoopTracker ignores zero-dimension resizes");

        tracker.reset();
        check(!tracker.record(1920u, 1200u, 1000u) &&
              !tracker.record(1920u, 1200u, 1200u) &&
              !tracker.record(1920u, 1200u, 1400u),
              "ResizeLoopTracker allows up to 3 same-size resizes within 2s");
        check(tracker.record(1920u, 1200u, 1600u),
              "ResizeLoopTracker trips on 4th same-size resize within 2s");

        tracker.reset();
        check(!tracker.record(1920u, 1200u, 0u) &&
              !tracker.record(1920u, 1200u, 2001u) &&
              !tracker.record(1920u, 1200u, 4002u) &&
              !tracker.record(1920u, 1200u, 6003u) &&
              !tracker.record(1920u, 1200u, 8004u),
              "ResizeLoopTracker resets entries spaced over 2s apart and does not trip");

        tracker.reset();
        check(!tracker.record(1920u, 1200u, 0u) &&
              !tracker.record(1920u, 1200u, 100u) &&
              !tracker.record(1920u, 1200u, 1900u) &&
              !tracker.record(1920u, 1200u, 2050u) &&
              !tracker.record(1920u, 1200u, 2150u),
              "ResizeLoopTracker evicts expired samples from sliding window");
        check(tracker.record(1920u, 1200u, 2200u),
              "ResizeLoopTracker trips once 4 same-size resizes fall inside sliding window");

        tracker.reset();
        const uint32_t widths[8] = {1280u, 1366u, 1600u, 1920u, 2048u, 2560u, 3440u, 3840u};
        const uint32_t heights[8] = {720u, 768u, 900u, 1080u, 1152u, 1440u, 1440u, 2160u};
        bool early_trip = false;
        for (uint32_t i = 0; i < 7u; ++i) {
            early_trip |= tracker.record(widths[i], heights[i], 5000u + i * 50u);
        }
        check(!early_trip, "ResizeLoopTracker does not trip on 7 distinct rapid resizes");
        check(tracker.record(widths[7], heights[7], 5350u),
              "ResizeLoopTracker trips on 8th rapid resize of any non-zero dimension");

        tracker.reset();
        check(evaluate_resize_loop_step(tracker, false, false, 2560u, 1440u, 1000u) == ResizeLoopAction::None &&
              evaluate_resize_loop_step(tracker, false, false, 2560u, 1440u, 1100u) == ResizeLoopAction::None &&
              evaluate_resize_loop_step(tracker, false, false, 2560u, 1440u, 1200u) == ResizeLoopAction::None,
              "Non-flip ResizeLoop stays silent for 3 same-size resizes");
        check(evaluate_resize_loop_step(tracker, false, false, 2560u, 1440u, 1300u) == ResizeLoopAction::EnterPassive,
              "Non-flip ResizeLoop enters passive borderless on first loop burst");
        check(evaluate_resize_loop_step(tracker, true, false, 2560u, 1440u, 1400u) == ResizeLoopAction::None &&
              evaluate_resize_loop_step(tracker, true, false, 2560u, 1440u, 1500u) == ResizeLoopAction::None &&
              evaluate_resize_loop_step(tracker, true, false, 2560u, 1440u, 1600u) == ResizeLoopAction::None,
              "Non-flip ResizeLoop resets tracker after entering passive mode");
        check(evaluate_resize_loop_step(tracker, true, false, 2560u, 1440u, 1700u) == ResizeLoopAction::BailoutNative,
              "Non-flip ResizeLoop bails out to native on second burst");

        tracker.reset();
        for (uint32_t i = 0; i < 3u; ++i) {
            check(evaluate_resize_loop_step(tracker, false, true, 1920u, 1200u, 5000u + i * 50u) == ResizeLoopAction::None,
                  "Flip-upgraded swapchain stays silent before first burst threshold");
        }
        check(evaluate_resize_loop_step(tracker, false, true, 1920u, 1200u, 5150u) == ResizeLoopAction::EnterPassive,
              "Flip-upgraded swapchain enters passive borderless on first burst");
        for (uint32_t i = 0; i < 3u; ++i) {
            check(evaluate_resize_loop_step(tracker, true, true, 1920u, 1200u, 5200u + i * 50u) == ResizeLoopAction::None,
                  "Flip-upgraded swapchain resets tracker before passive bailout burst");
        }
        check(evaluate_resize_loop_step(tracker, true, true, 1920u, 1200u, 5350u) == ResizeLoopAction::BailoutFlipGuard,
              "Flip-upgraded swapchain bails out to windowed flip-guard fallback on second burst");
    }

    {
        int cs = 2;
        float br = 80.0f;
        check(sanitize_saved_overlay_style(cs, br) && cs == 0 && std::fabs(br - 203.0f) < 1e-4f,
              "sanitize_saved_overlay_style resets poisoned scRGB (2, 80) to (0, 203)");

        cs = 2;
        br = 80.4f;
        check(sanitize_saved_overlay_style(cs, br) && cs == 0 && std::fabs(br - 203.0f) < 1e-4f,
              "sanitize_saved_overlay_style resets poisoned scRGB near 80 nits");

        cs = 1;
        br = 150.0f;
        check(!sanitize_saved_overlay_style(cs, br) && cs == 1 && std::fabs(br - 150.0f) < 1e-4f,
              "sanitize_saved_overlay_style preserves custom (1, 150)");

        cs = 2;
        br = 203.0f;
        check(!sanitize_saved_overlay_style(cs, br) && cs == 2 && std::fabs(br - 203.0f) < 1e-4f,
              "sanitize_saved_overlay_style preserves (2, 203)");

        cs = 0;
        br = 80.0f;
        check(!sanitize_saved_overlay_style(cs, br) && cs == 0 && std::fabs(br - 80.0f) < 1e-4f,
              "sanitize_saved_overlay_style preserves default color space (0, 80)");
    }
}

} // namespace su::test
