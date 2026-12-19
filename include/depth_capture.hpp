#pragma once

#include "capture.hpp"

#include <reshade.hpp>

namespace su {

void on_depth_init_runtime(reshade::api::effect_runtime *runtime);
void on_depth_destroy_runtime(reshade::api::effect_runtime *runtime);
void on_depth_destroy_swapchain(reshade::api::swapchain *sc);
void on_depth_destroy_command_queue(reshade::api::command_queue *queue);
void on_depth_destroy_device(reshade::api::device *dev);

struct DepthProbeInfo {
    DepthCaptureStatus status = DepthCaptureStatus::Off;
    uint32_t width = 0;
    uint32_t height = 0;
};

DepthProbeInfo probe_depth_status(reshade::api::effect_runtime *runtime);
bool wants_depth_capture(reshade::api::swapchain *sc, reshade::api::resource back_buffer);
reshade::api::resource prepare_depth_copy(
    reshade::api::effect_runtime *runtime,
    reshade::api::command_queue *queue,
    reshade::api::command_list *cmd,
    reshade::api::swapchain *sc,
    reshade::api::resource back_buffer,
    bool in_finish_effects,
    bool effects_ran_this_frame,
    DepthCaptureStatus &out_status);

} // namespace su
