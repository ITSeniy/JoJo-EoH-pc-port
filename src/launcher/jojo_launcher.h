// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH Standalone Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>

namespace JoJoLauncher {

struct LaunchResult {
    bool should_launch_game = false;
    bool exit_requested = false;
};

LaunchResult Run(int argc, char* argv[]);
void ApplySavedSettings(const std::string& title_id = "");

void SetConfiguredPromptMode(const std::string& mode);
std::string GetConfiguredPromptMode();
void NotifyActiveInputDevice(const std::string& device_style);

std::string GetActivePromptStyle();
uint64_t GetPromptStyleEpoch();
bool ShouldAutoCaptureMouseCamera();

} // namespace JoJoLauncher
