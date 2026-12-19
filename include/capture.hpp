#pragma once

#include <reshade.hpp>
#include <cstdint>
#include <string>

namespace su {

enum class CaptureOutcome : int {
    None = 0,
    Ok,
    OkSdrCopyFailed,
    OkDepthCopyFailed,
    Failed,
    DroppedQueueFull,
    CanceledClosed,
};

enum class CaptureErrorStage : int {
    None = 0,
    SwapchainNotReady,
    UnsupportedFormat,
    ResolveAlloc,
    ReadbackAlloc,
    MapFailed,
    InvalidRowPitch,
    HostOom,
    WorkerStart,
    EncodeTempOpen,
    EncodeWrite,
    EncodeRename,
    EncodeCodec,
    EncodeInvalidInput,
    EncodeOom,
    EncodeSdrCopy,
    EncodeDepthCopy,
};

enum class DepthCaptureStatus : int {
    Off = 0,
    Ok,
    UnsupportedApi,
    EffectsOff,
    NoDepthSrv,
    MsaaUnsupported,
    PipelineInit,
    StagingAlloc,
    MapFailed,
    EncodeFailed,
};

struct CaptureTelemetry {
    CaptureOutcome last_outcome = CaptureOutcome::None;
    CaptureErrorStage last_error_stage = CaptureErrorStage::None;
    uint32_t last_os_error = 0;
    uint32_t last_width = 0;
    uint32_t last_height = 0;
    uint32_t last_dxgi_format = 0;
    bool last_used_msaa_resolve = false;
    bool last_used_fence = false;
    bool last_wrote_depth_z = false;
    DepthCaptureStatus last_depth_status = DepthCaptureStatus::Off;
    float last_encode_ms = 0.0f;
    uint64_t last_primary_bytes = 0;
    uint32_t captures_ok = 0;
    uint32_t captures_failed = 0;
    uint32_t captures_dropped = 0;
    uint32_t in_flight_slots = 0;
    uint32_t queue_depth = 0;
    uint64_t staging_vram_bytes = 0;
};

void request_capture();
bool is_capture_requested();
void on_capture_frame_poll(reshade::api::device *dev, reshade::api::command_queue *queue, uint64_t frame_index);
void signal_pending_capture_fences(reshade::api::command_queue *queue);
bool consume_capture_if_requested(
    reshade::api::command_queue *queue,
    reshade::api::command_list *cmd,
    reshade::api::swapchain *sc,
    reshade::api::resource source_res,
    reshade::api::resource_usage current_usage,
    uint64_t frame_index,
    reshade::api::resource depth_source = {0},
    DepthCaptureStatus depth_status = DepthCaptureStatus::Off);

void on_capture_destroy_swapchain(reshade::api::swapchain *sc, bool resize);
void on_capture_destroy_command_queue(reshade::api::command_queue *queue);
void on_capture_destroy_device(reshade::api::device *dev);
void shutdown_capture_worker();

void set_blue_noise_data(const uint8_t *data, size_t bytes);

struct CaptureToast {
    std::string message;
    bool in_progress = false;
    bool is_error = false;
    double age_seconds = 0.0;
};

std::string get_last_capture_status();
bool get_capture_toast(CaptureToast &out);

CaptureTelemetry get_capture_telemetry();
const char *capture_outcome_label(CaptureOutcome outcome);
const char *capture_error_stage_label(CaptureErrorStage stage);
inline const char *depth_capture_status_label(DepthCaptureStatus status) noexcept {
    switch (status) {
    case DepthCaptureStatus::Ok:              return "Ok";
    case DepthCaptureStatus::UnsupportedApi:  return "UnsupportedApi";
    case DepthCaptureStatus::EffectsOff:      return "EffectsOff";
    case DepthCaptureStatus::NoDepthSrv:      return "NoDepthSrv";
    case DepthCaptureStatus::MsaaUnsupported: return "MsaaUnsupported";
    case DepthCaptureStatus::PipelineInit:    return "PipelineInit";
    case DepthCaptureStatus::StagingAlloc:    return "StagingAlloc";
    case DepthCaptureStatus::MapFailed:       return "MapFailed";
    case DepthCaptureStatus::EncodeFailed:    return "EncodeFailed";
    default:                                  return "Off";
    }
}

} // namespace su
