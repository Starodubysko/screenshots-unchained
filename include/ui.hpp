#pragma once

#include <reshade.hpp>

namespace su {

void draw_unchained_window(reshade::api::effect_runtime *runtime);
void draw_unchained_addons(reshade::api::effect_runtime *runtime);
void draw_unchained_hud(reshade::api::effect_runtime *runtime);
bool on_unchained_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source);

} // namespace su
