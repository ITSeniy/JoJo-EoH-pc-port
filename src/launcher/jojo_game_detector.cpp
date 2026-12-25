// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "launcher/jojo_game_detector.h"

#include <array>
#include <system_error>
#include <unordered_set>

#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/file_format/npbind.h"
#include "core/file_format/psf.h"

namespace JoJoLauncher {

namespace {

constexpr std::array<const char*, 5> kKnownJoJoTitleIds = {
    "CUSA04909", // Americas
    "CUSA03027", // Europe
    "CUSA02631", // Japan
    "CUSA04897", // Asia
    "CUSA02657", // Trial / Alternate SKU
};

bool IsKnownJoJoTitleId(std::string_view id) {
    for (const char* known : kKnownJoJoTitleIds) {
        if (id == known) {
            return true;
        }
    }
    return false;
}

bool InspectCandidateFolder(const std::filesystem::path& dir, DetectedGameInfo& out) {
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) {
        return false;
    }

    const auto eboot = dir / "eboot.bin";
    const auto sfo_path = dir / "sce_sys" / "param.sfo";
    if (!std::filesystem::is_regular_file(eboot, ec)) {
        return false;
    }

    std::string detected_id = dir.filename().string();
    std::string detected_title = "JoJo's Bizarre Adventure: Eyes of Heaven";
    std::string detected_ver = "01.00";

    PSF psf;
    if (std::filesystem::is_regular_file(sfo_path, ec) && psf.Open(sfo_path)) {
        if (auto id = psf.GetString("TITLE_ID"); id.has_value() && !id->empty()) {
            detected_id = std::string(*id);
        }
        if (auto t = psf.GetString("TITLE"); t.has_value() && !t->empty()) {
            detected_title = std::string(*t);
        }
        if (auto v = psf.GetString("APP_VER"); v.has_value() && !v->empty()) {
            detected_ver = std::string(*v);
        }
    }

    std::string detected_npcomm = "NPWR09694_00";
    const auto npbind_path = dir / "sce_sys" / "npbind.dat";
    if (std::filesystem::is_regular_file(npbind_path, ec)) {
        NPBindFile npbind;
        if (npbind.Load(Common::FS::PathToUTF8String(npbind_path))) {
            const auto ids = npbind.GetNpCommIds();
            if (!ids.empty() && !ids.front().empty()) {
                detected_npcomm = ids.front();
            }
        }
    }

    out.found = true;
    out.title_id = std::move(detected_id);
    out.title = std::move(detected_title);
    out.app_version = std::move(detected_ver);
    out.np_comm_id = std::move(detected_npcomm);
    out.game_dir = dir;
    out.eboot_path = eboot;
    return true;
}

void CollectDlcDirectories(DetectedGameInfo& info, const std::filesystem::path& exe_dir) {
    info.dlc_dirs.clear();
    if (!info.found) {
        return;
    }

    std::vector<std::filesystem::path> scan_roots = {info.game_dir};
    const auto cwd_title_dir = std::filesystem::current_path() / "game_data" / info.title_id;
    if (cwd_title_dir != info.game_dir) {
        scan_roots.push_back(cwd_title_dir);
    }
    if (!exe_dir.empty()) {
        const auto exe_title_dir = exe_dir / "game_data" / info.title_id;
        if (exe_title_dir != info.game_dir && exe_title_dir != cwd_title_dir) {
            scan_roots.push_back(exe_title_dir);
        }
    }

    std::unordered_set<std::string> seen_names;
    std::error_code ec;
    for (const auto& root : scan_roots) {
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            if (entry.path().filename() == "sce_sys" || entry.path().filename() == "sce_module") {
                continue;
            }
            if (std::filesystem::is_regular_file(entry.path() / "sce_sys" / "param.sfo", ec)) {
                const std::string name = entry.path().filename().string();
                if (seen_names.insert(name).second) {
                    info.dlc_dirs.push_back(entry.path());
                }
            }
        }
    }
}

} // namespace

DetectedGameInfo DetectGameInstallation(const std::filesystem::path& exe_path,
                                        const std::string& explicit_game_arg) {
    DetectedGameInfo result;
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    const std::filesystem::path exe_dir =
        exe_path.empty() ? std::filesystem::path{} : std::filesystem::absolute(exe_path, ec).parent_path();

    if (!explicit_game_arg.empty()) {
        std::filesystem::path arg_path{explicit_game_arg};
        if (std::filesystem::is_regular_file(arg_path, ec)) {
            if (InspectCandidateFolder(arg_path.parent_path(), result)) {
                result.eboot_path = arg_path;
                CollectDlcDirectories(result, exe_dir);
                return result;
            }
        } else if (std::filesystem::is_directory(arg_path, ec)) {
            if (InspectCandidateFolder(arg_path, result)) {
                CollectDlcDirectories(result, exe_dir);
                return result;
            }
        }
    }

    std::vector<std::filesystem::path> search_roots;
    if (!cwd.empty()) {
        search_roots.push_back(cwd / "game_data");
    }
    if (!exe_dir.empty() && (exe_dir / "game_data") != (cwd / "game_data")) {
        search_roots.push_back(exe_dir / "game_data");
    }
    for (const auto& install_dir : EmulatorSettings.GetGameInstallDirs()) {
        if (!install_dir.empty()) {
            search_roots.push_back(install_dir);
        }
    }

    // 1. Prefer known JoJo: Eyes of Heaven Title IDs across all regions (US, EU, JP, Asia)
    for (const auto& root : search_roots) {
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        for (const char* known_id : kKnownJoJoTitleIds) {
            if (InspectCandidateFolder(root / known_id, result)) {
                CollectDlcDirectories(result, exe_dir);
                return result;
            }
        }
        // Also check subdirectories whose param.sfo TITLE_ID matches a known JoJo region
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            DetectedGameInfo temp;
            if (InspectCandidateFolder(entry.path(), temp) && IsKnownJoJoTitleId(temp.title_id)) {
                result = std::move(temp);
                CollectDlcDirectories(result, exe_dir);
                return result;
            }
        }
    }

    // 2. Fallback to any valid PS4 game folder placed directly in local game_data/
    for (size_t idx = 0; idx < search_roots.size() && idx < 2; ++idx) {
        const auto& root = search_roots[idx];
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        if (InspectCandidateFolder(root, result)) {
            CollectDlcDirectories(result, exe_dir);
            return result;
        }
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (entry.is_directory(ec) && InspectCandidateFolder(entry.path(), result)) {
                CollectDlcDirectories(result, exe_dir);
                return result;
            }
        }
    }

    result.game_dir = cwd / "game_data" / "CUSA04909";
    result.eboot_path = result.game_dir / "eboot.bin";
    return result;
}

} // namespace JoJoLauncher
