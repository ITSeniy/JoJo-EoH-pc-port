// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include "common/types.h"

namespace JoJoPatches {

struct PatchSettings {
    u32 target_fps = 60;
    u32 render_width = 1920;
    u32 render_height = 1080;
    std::string aspect_ratio = "16:9";
};

void Configure(const PatchSettings& settings);
const PatchSettings& GetConfig();

u32 GetEffectiveFps();
bool Is60FpsActive();

void EnforceSessionFpsMode(u32 host_fps);
void ClearSessionFpsOverride();

void ApplyModulePatches(VAddr module_base, size_t module_size);

} // namespace JoJoPatches
