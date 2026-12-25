// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace JoJoLauncher {

struct DetectedGameInfo {
    bool found = false;
    std::string title_id = "CUSA04909";
    std::string title = "JoJo's Bizarre Adventure: Eyes of Heaven";
    std::string app_version = "01.00";
    std::string np_comm_id = "NPWR09694_00";
    std::filesystem::path game_dir;
    std::filesystem::path eboot_path;
    std::vector<std::filesystem::path> dlc_dirs;
};

DetectedGameInfo DetectGameInstallation(const std::filesystem::path& exe_path = {},
                                        const std::string& explicit_game_arg = {});

} // namespace JoJoLauncher
