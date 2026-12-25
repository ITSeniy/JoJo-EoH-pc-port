// SPDX-FileCopyrightText: Copyright 2026 JoJo EoH Standalone Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "launcher/jojo_launcher.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <fmt/format.h>
#include <imgui.h>
#include <nlohmann/json.hpp>
#include <pugixml.hpp>
#include <stb_image.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

#include "common/key_manager.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/file_format/trp.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/user_settings.h"
#include "imgui/big_picture/imgui_impl_sdl3_big_picture.h"
#include "imgui/big_picture/imgui_impl_sdlrenderer3.h"
#include "launcher/jojo_game_detector.h"
#include "launcher/jojo_patches.h"

namespace JoJoLauncher {

using json = nlohmann::json;

namespace {

std::mutex s_prompt_mutex;
std::string s_configured_prompt_mode = "Auto";
std::string s_detected_device_style = "PlayStation";
std::string s_resolved_prompt_style = "PlayStation";
std::atomic<uint64_t> s_prompt_style_epoch{1};
std::atomic<bool> s_auto_capture_mouse_camera{false};

std::string NormalizePromptStyle(const std::string& raw) {
    if (raw == "Auto" || raw.find("Auto") != std::string::npos) {
        return "Auto";
    }
    if (raw == "Xbox" || raw.find("Xbox") != std::string::npos) {
        return "Xbox";
    }
    if (raw == "Keyboard" || raw.find("Keyboard") != std::string::npos) {
        return "Keyboard";
    }
    return "PlayStation";
}

void RecomputeResolvedPromptStyleLocked() {
    const std::string next =
        (s_configured_prompt_mode == "Auto") ? s_detected_device_style : s_configured_prompt_mode;
    if (next != s_resolved_prompt_style) {
        s_resolved_prompt_style = next;
        s_prompt_style_epoch.fetch_add(1, std::memory_order_relaxed);
    }
}

bool IsSteamClientProcessRunning() {
#ifdef _WIN32
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ,
                      &hKey) == ERROR_SUCCESS) {
        DWORD pid = 0;
        DWORD size = sizeof(pid);
        const LONG rc = RegQueryValueExW(hKey, L"pid", nullptr, nullptr,
                                         reinterpret_cast<LPBYTE>(&pid), &size);
        RegCloseKey(hKey);
        if (rc == ERROR_SUCCESS && pid != 0) {
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (proc) {
                DWORD exitCode = 0;
                const BOOL alive = GetExitCodeProcess(proc, &exitCode) && exitCode == STILL_ACTIVE;
                CloseHandle(proc);
                if (alive) {
                    return true;
                }
            }
        }
    }
#endif
    return false;
}

} // namespace

void SetConfiguredPromptMode(const std::string& mode) {
    std::lock_guard lock(s_prompt_mutex);
    s_configured_prompt_mode = NormalizePromptStyle(mode);
    RecomputeResolvedPromptStyleLocked();
}

std::string GetConfiguredPromptMode() {
    std::lock_guard lock(s_prompt_mutex);
    return s_configured_prompt_mode;
}

void NotifyActiveInputDevice(const std::string& device_style) {
    const std::string norm = NormalizePromptStyle(device_style);
    if (norm == "Auto") {
        return;
    }
    std::lock_guard lock(s_prompt_mutex);
    if (s_detected_device_style != norm) {
        s_detected_device_style = norm;
        RecomputeResolvedPromptStyleLocked();
    }
}

std::string GetActivePromptStyle() {
    std::lock_guard lock(s_prompt_mutex);
    return s_resolved_prompt_style;
}

uint64_t GetPromptStyleEpoch() {
    return s_prompt_style_epoch.load(std::memory_order_relaxed);
}

bool ShouldAutoCaptureMouseCamera() {
    return s_auto_capture_mouse_camera.load(std::memory_order_relaxed);
}

struct Config {
    std::string display_mode = "Windowed";
    std::string aspect_ratio = "16:9";
    std::string render_resolution = "1080p (Native Full HD / 100%)";
    u32 target_fps = 60;
    bool fsr_enabled = true;
    bool rcas_enabled = true;
    bool disk_pipeline_cache = true;
    bool fast_shader_optimizations = true;
    bool show_fps_counter = false;
    bool high_cpu_priority = true;

    std::string prompt_style = "Auto";
    bool enable_numpad_face_buttons = true;
    bool mouse_camera_enabled = false;
    bool mouse_camera_auto_lock = false;
    float mouse_camera_sensitivity = 1.0f;

    std::map<std::string, std::string> keybindings = {
        {"cross", "n"},
        {"circle", "b"},
        {"square", "v"},
        {"triangle", "c"},
        {"l1", "q"},
        {"r1", "u"},
        {"l2", "e"},
        {"r2", "o"},
        {"l3", "x"},
        {"r3", "m"},
        {"options", "enter"},
        {"touchpad", "space"},
        {"pad_up", "up"},
        {"pad_down", "down"},
        {"pad_left", "left"},
        {"pad_right", "right"},
        {"axis_left_x_minus", "a"},
        {"axis_left_x_plus", "d"},
        {"axis_left_y_minus", "w"},
        {"axis_left_y_plus", "s"},
        {"axis_right_x_minus", "j"},
        {"axis_right_x_plus", "l"},
        {"axis_right_y_minus", "i"},
        {"axis_right_y_plus", "k"},
    };

    std::map<std::string, std::string> gamepad_bindings = {
        {"cross", "cross"},
        {"circle", "circle"},
        {"square", "square"},
        {"triangle", "triangle"},
        {"l1", "l1"},
        {"r1", "r1"},
        {"l2", "l2"},
        {"r2", "r2"},
        {"l3", "l3"},
        {"r3", "r3"},
        {"options", "options"},
        {"touchpad", "back"},
        {"pad_up", "pad_up"},
        {"pad_down", "pad_down"},
        {"pad_left", "pad_left"},
        {"pad_right", "pad_right"},
    };

    bool close_launcher_on_launch = true;
    bool enable_discord_rpc = true;
};

static std::string MigrateLegacyKeyName(std::string key) {
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (key == "return") {
        return "enter";
    }
    if (key.rfind("keypad ", 0) == 0 && key.size() > 7) {
        const std::string rest = key.substr(7);
        if (rest.size() == 1 && rest[0] >= '0' && rest[0] <= '9') {
            return "kp" + rest;
        }
        if (rest == "+")
            return "kpplus";
        if (rest == "-")
            return "kpminus";
        if (rest == "*")
            return "kpasterisk";
        if (rest == "/")
            return "kpslash";
        if (rest == ".")
            return "kpperiod";
        if (rest == "enter")
            return "kpenter";
    }
    return key;
}

static std::filesystem::path GetConfigPath() {
    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    return user_dir / "launcher_config.json";
}

static void LoadConfig(Config& cfg) {
    const auto path = GetConfigPath();
    const std::filesystem::path local_path = "launcher_config.json";
    const std::filesystem::path target =
        std::filesystem::exists(path) ? path
                                      : (std::filesystem::exists(local_path) ? local_path : "");
    if (target.empty()) {
        return;
    }

    try {
        std::ifstream file(target);
        if (!file.is_open()) {
            return;
        }
        json j;
        file >> j;

        if (j.contains("display")) {
            auto& d = j["display"];
            if (d.contains("display_mode"))
                cfg.display_mode = d["display_mode"].get<std::string>();
            if (d.contains("aspect_ratio"))
                cfg.aspect_ratio = d["aspect_ratio"].get<std::string>();
            if (d.contains("render_resolution"))
                cfg.render_resolution = d["render_resolution"].get<std::string>();
            if (d.contains("target_fps"))
                cfg.target_fps = (d["target_fps"].get<u32>() <= 30) ? 30 : 60;
            if (d.contains("fsr_enabled"))
                cfg.fsr_enabled = d["fsr_enabled"].get<bool>();
            if (d.contains("rcas_enabled"))
                cfg.rcas_enabled = d["rcas_enabled"].get<bool>();
            if (d.contains("disk_pipeline_cache"))
                cfg.disk_pipeline_cache = d["disk_pipeline_cache"].get<bool>();
            if (d.contains("fast_shader_optimizations"))
                cfg.fast_shader_optimizations = d["fast_shader_optimizations"].get<bool>();
            if (d.contains("show_fps_counter"))
                cfg.show_fps_counter = d["show_fps_counter"].get<bool>();
            if (d.contains("high_cpu_priority"))
                cfg.high_cpu_priority = d["high_cpu_priority"].get<bool>();
        }

        if (j.contains("controls")) {
            auto& c = j["controls"];
            if (c.contains("prompt_style"))
                cfg.prompt_style = NormalizePromptStyle(c["prompt_style"].get<std::string>());
            if (c.contains("enable_numpad_face_buttons"))
                cfg.enable_numpad_face_buttons = c["enable_numpad_face_buttons"].get<bool>();
            if (c.contains("mouse_camera_enabled"))
                cfg.mouse_camera_enabled = c["mouse_camera_enabled"].get<bool>();
            if (c.contains("mouse_camera_auto_lock"))
                cfg.mouse_camera_auto_lock = c["mouse_camera_auto_lock"].get<bool>();
            if (c.contains("mouse_camera_sensitivity"))
                cfg.mouse_camera_sensitivity =
                    std::clamp(c["mouse_camera_sensitivity"].get<float>(), 0.2f, 3.0f);
            if (c.contains("keybindings") && c["keybindings"].is_object()) {
                for (auto& [k, v] : c["keybindings"].items()) {
                    cfg.keybindings[k] = MigrateLegacyKeyName(v.get<std::string>());
                }
            }
            if (c.contains("gamepad_bindings") && c["gamepad_bindings"].is_object()) {
                for (auto& [k, v] : c["gamepad_bindings"].items()) {
                    cfg.gamepad_bindings[k] = v.get<std::string>();
                }
            }
        }

        if (j.contains("general")) {
            auto& g = j["general"];
            if (g.contains("close_launcher_on_launch"))
                cfg.close_launcher_on_launch = g["close_launcher_on_launch"].get<bool>();
            if (g.contains("enable_discord_rpc"))
                cfg.enable_discord_rpc = g["enable_discord_rpc"].get<bool>();
        }
    } catch (const std::exception& e) {
        LOG_WARNING(Frontend, "Failed to parse launcher_config.json: {}", e.what());
    }
}

static void SaveConfig(const Config& cfg) {
    json j;
    j["display"]["display_mode"] = cfg.display_mode;
    j["display"]["aspect_ratio"] = cfg.aspect_ratio;
    j["display"]["render_resolution"] = cfg.render_resolution;
    j["display"]["target_fps"] = cfg.target_fps;
    j["display"]["fsr_enabled"] = cfg.fsr_enabled;
    j["display"]["rcas_enabled"] = cfg.rcas_enabled;
    j["display"]["disk_pipeline_cache"] = cfg.disk_pipeline_cache;
    j["display"]["fast_shader_optimizations"] = cfg.fast_shader_optimizations;
    j["display"]["show_fps_counter"] = cfg.show_fps_counter;
    j["display"]["high_cpu_priority"] = cfg.high_cpu_priority;

    j["controls"]["prompt_style"] = cfg.prompt_style;
    j["controls"]["enable_numpad_face_buttons"] = cfg.enable_numpad_face_buttons;
    j["controls"]["mouse_camera_enabled"] = cfg.mouse_camera_enabled;
    j["controls"]["mouse_camera_auto_lock"] = cfg.mouse_camera_auto_lock;
    j["controls"]["mouse_camera_sensitivity"] = cfg.mouse_camera_sensitivity;
    j["controls"]["keybindings"] = cfg.keybindings;
    j["controls"]["gamepad_bindings"] = cfg.gamepad_bindings;

    j["general"]["close_launcher_on_launch"] = cfg.close_launcher_on_launch;
    j["general"]["enable_discord_rpc"] = cfg.enable_discord_rpc;

    const auto p = GetConfigPath();
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);

    std::ofstream file(p);
    if (file.is_open()) {
        file << j.dump(4);
    }
    std::ofstream local_file("launcher_config.json");
    if (local_file.is_open()) {
        local_file << j.dump(4);
    }
}

static void SaveInputConfigFile(const Config& cfg, const std::string& title_id) {
    const auto input_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "input_config";
    std::error_code ec;
    std::filesystem::create_directories(input_dir, ec);

    const std::string resolved_id = title_id.empty() ? "CUSA04909" : title_id;
    std::ostringstream ss;
    ss << "# JoJo's Bizarre Adventure: Eyes of Heaven (" << resolved_id
       << ") Input Configuration\n";
    ss << "# Generated by JoJo EoH Standalone Launcher\n\n";

    ss << "# Keyboard & Mouse bindings\n";
    for (const auto& [btn, raw_key] : cfg.keybindings) {
        const std::string key = MigrateLegacyKeyName(raw_key);
        if (key.empty() || key == "unmapped") {
            continue;
        }
        const std::string out_btn = (btn == "touchpad") ? "touchpad_center" : btn;
        ss << out_btn << " = " << key << "\n";
    }

    if (cfg.enable_numpad_face_buttons) {
        auto emit_alt_if_distinct = [&](const char* action, const char* kp_key) {
            auto it = cfg.keybindings.find(action);
            if (it == cfg.keybindings.end() || MigrateLegacyKeyName(it->second) != kp_key) {
                ss << action << " = " << kp_key << "\n";
            }
        };
        ss << "\n# Secondary NumPad face-button bindings\n";
        emit_alt_if_distinct("triangle", "kp8");
        emit_alt_if_distinct("circle", "kp6");
        emit_alt_if_distinct("cross", "kp2");
        emit_alt_if_distinct("square", "kp4");
    }

    if (cfg.mouse_camera_enabled) {
        ss << "\n# Mouse-to-Right-Stick camera (toggle cursor lock in-game with F7)\n";
        ss << "mouse_to_joystick = right\n";
        ss << fmt::format("mouse_movement_params = 0.5, {:.2f}, 0.125\n",
                          std::clamp(cfg.mouse_camera_sensitivity, 0.2f, 3.0f));
    }

    ss << "\n# Gamepad bindings\n";
    for (const auto& [btn, gp_in] : cfg.gamepad_bindings) {
        if (gp_in.empty() || gp_in == "unmapped") {
            continue;
        }
        const std::string out_btn = (btn == "touchpad") ? "touchpad_center" : btn;
        ss << out_btn << " = " << gp_in << "\n";
    }
    ss << "axis_left_x = axis_left_x\n";
    ss << "axis_left_y = axis_left_y\n";
    ss << "axis_right_x = axis_right_x\n";
    ss << "axis_right_y = axis_right_y\n";
    ss << "analog_deadzone = leftjoystick, 5, 127\n";
    ss << "analog_deadzone = rightjoystick, 5, 127\n";

    const std::string content = ss.str();
    const std::vector<std::filesystem::path> targets = {
        input_dir / (resolved_id + ".ini"),
        input_dir / "default.ini",
    };
    for (const auto& target : targets) {
        std::ofstream f(target);
        if (f.is_open()) {
            f << content;
        }
    }
}

static void ComputeRenderDimensions(const Config& cfg, u32& out_w, u32& out_h,
                                    std::string& out_aspect) {
    if (cfg.aspect_ratio.find("21:9") != std::string::npos) {
        out_aspect = "21:9";
    } else if (cfg.aspect_ratio.find("16:10") != std::string::npos) {
        out_aspect = "16:10";
    } else if (cfg.aspect_ratio.find("4:3") != std::string::npos) {
        out_aspect = "4:3";
    } else {
        out_aspect = "16:9";
    }

    if (cfg.render_resolution.find("540p") != std::string::npos) {
        out_h = 540;
    } else if (cfg.render_resolution.find("720p") != std::string::npos) {
        out_h = 720;
    } else if (cfg.render_resolution.find("900p") != std::string::npos) {
        out_h = 900;
    } else if (cfg.render_resolution.find("1440p") != std::string::npos) {
        out_h = 1440;
    } else if (cfg.render_resolution.find("4K") != std::string::npos ||
               cfg.render_resolution.find("2160p") != std::string::npos) {
        out_h = 2160;
    } else {
        out_h = 1080;
    }

    double ratio = 16.0 / 9.0;
    if (out_aspect == "21:9") {
        ratio = 21.0 / 9.0;
    } else if (out_aspect == "16:10") {
        ratio = 16.0 / 10.0;
    } else if (out_aspect == "4:3") {
        ratio = 4.0 / 3.0;
    }

    const u32 raw_w = static_cast<u32>(std::lround(static_cast<double>(out_h) * ratio));
    out_w = std::max(640u, (raw_w + 7u) & ~7u);
}

static void ApplyConfigToEmulator(const Config& cfg, const std::string& title_id) {
    if (cfg.display_mode == "Windowed") {
        EmulatorSettings.SetFullScreen(false);
        EmulatorSettings.SetFullScreenMode("Windowed");
    } else if (cfg.display_mode == "Borderless Windowed") {
        EmulatorSettings.SetFullScreen(true);
        EmulatorSettings.SetFullScreenMode("Borderless");
    } else {
        EmulatorSettings.SetFullScreen(true);
        EmulatorSettings.SetFullScreenMode("Fullscreen");
    }

    u32 render_w = 1920;
    u32 render_h = 1080;
    std::string aspect_code = "16:9";
    ComputeRenderDimensions(cfg, render_w, render_h, aspect_code);

    EmulatorSettings.SetAspectRatio(aspect_code);
    EmulatorSettings.SetInternalScreenWidth(render_w);
    EmulatorSettings.SetInternalScreenHeight(render_h);
    EmulatorSettings.SetWindowWidth(std::clamp(render_w, 1280u, 3840u));
    EmulatorSettings.SetWindowHeight(std::clamp(render_h, 720u, 2160u));
    EmulatorSettings.SetVblankFrequency(60);

    EmulatorSettings.SetFsrEnabled(cfg.fsr_enabled);
    EmulatorSettings.SetRcasEnabled(cfg.rcas_enabled);
    EmulatorSettings.SetPipelineCacheEnabled(cfg.disk_pipeline_cache);
    EmulatorSettings.SetPipelineCacheArchived(cfg.disk_pipeline_cache);
    EmulatorSettings.SetFastShaderMath(cfg.fast_shader_optimizations);
    EmulatorSettings.SetInlineFetchShader(cfg.fast_shader_optimizations);
    EmulatorSettings.SetShowFpsCounter(cfg.show_fps_counter);
    EmulatorSettings.SetDiscordRPCEnabled(cfg.enable_discord_rpc);
    EmulatorSettings.SetBackgroundControllerInput(true);

    JoJoPatches::Configure({
        .target_fps = (cfg.target_fps <= 30) ? 30u : 60u,
        .render_width = render_w,
        .render_height = render_h,
        .aspect_ratio = aspect_code,
    });

    SetConfiguredPromptMode(cfg.prompt_style);
    s_auto_capture_mouse_camera.store(cfg.mouse_camera_enabled && cfg.mouse_camera_auto_lock,
                                      std::memory_order_relaxed);

    if (cfg.high_cpu_priority) {
#ifdef _WIN32
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
    }

    SaveInputConfigFile(cfg, title_id);
}

void ApplySavedSettings(const std::string& title_id) {
    Config cfg;
    LoadConfig(cfg);
    ApplyConfigToEmulator(cfg, title_id);
}

// -------------------------------------------------------------
// Trophy System Data
// -------------------------------------------------------------
struct TrophyItem {
    int id = 0;
    std::string name;
    std::string detail;
    std::string grade;
    bool unlocked = false;
    uint64_t timestamp = 0;
    std::string icon_filename;
    SDL_Texture* texture = nullptr;
    std::vector<uint8_t> raw_pixels;
    int img_w = 0;
    int img_h = 0;
};

static std::vector<TrophyItem> s_trophies;
static std::mutex s_trophy_mutex;
static std::vector<TrophyItem> s_trophies_staged;
static std::string s_trophy_status_note;
static std::atomic<bool> s_trophies_loading{false};
static std::atomic<bool> s_trophies_ready{false};
static std::atomic<bool> s_trophies_loaded{false};
static std::thread s_trophy_loader_thread;

static SDL_Texture* LoadTexture(SDL_Renderer* renderer, const std::filesystem::path& path) {
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(path, ec)) {
        return nullptr;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return nullptr;
    }
    std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(file)),
                                std::istreambuf_iterator<char>());
    if (buffer.empty()) {
        return nullptr;
    }

    int w = 0, h = 0, channels = 0;
    unsigned char* data = stbi_load_from_memory(buffer.data(), static_cast<int>(buffer.size()), &w,
                                                &h, &channels, 4);
    if (!data) {
        return nullptr;
    }

    SDL_Surface* surface = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, data, w * 4);
    if (!surface) {
        stbi_image_free(data);
        return nullptr;
    }
    SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, surface);
    SDL_DestroySurface(surface);
    stbi_image_free(data);
    return texture;
}

static void TrophyLoaderWorker(DetectedGameInfo game_info) {
    std::vector<TrophyItem> items;
    std::string note;
    const std::string np_comm_id =
        game_info.np_comm_id.empty() ? "NPWR09694_00" : game_info.np_comm_id;
    const auto trophy_dir = Common::FS::GetUserPath(Common::FS::PathType::TrophyDir) / np_comm_id;
    const auto trp_path = game_info.game_dir / "sce_sys" / "trophy" / "trophy00.trp";
    const auto cache_file = trophy_dir / "trophies_cache.json";

    std::error_code ec;
    if (!std::filesystem::exists(cache_file, ec) &&
        !std::filesystem::exists(trophy_dir / "Xml" / "TROP_01.XML", ec) &&
        !std::filesystem::exists(trophy_dir / "Xml" / "TROP.XML", ec)) {
        if (!trp_path.empty() && std::filesystem::exists(trp_path, ec)) {
            TRP trp;
            trp.Extract(trp_path, np_comm_id, trophy_dir);
        }
    }

    std::map<int, std::pair<bool, uint64_t>> unlocks;
    const auto home_root = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "home";
    auto load_unlock_xml = [&](const std::filesystem::path& xml_file) {
        if (!std::filesystem::exists(xml_file, ec)) {
            return;
        }
        pugi::xml_document user_doc;
        if (user_doc.load_file(xml_file.native().c_str())) {
            for (const auto& node : user_doc.child("trophyconf").children()) {
                if (std::string_view(node.name()) == "trophy") {
                    const int id = node.attribute("id").as_int(-1);
                    const bool unlocked = node.attribute("unlockstate").as_bool();
                    const uint64_t ts = node.attribute("timestamp").as_ullong();
                    if (id >= 0 && unlocked) {
                        unlocks[id] = {true, ts};
                    }
                }
            }
        }
    };

    const auto def_user = UserManagement.GetDefaultUser();
    if (def_user.user_id > 0) {
        load_unlock_xml(home_root / std::to_string(def_user.user_id) / "trophy" /
                        (np_comm_id + ".xml"));
    }
    load_unlock_xml(home_root / "1000" / "trophy" / (np_comm_id + ".xml"));
    if (unlocks.empty() && std::filesystem::is_directory(home_root, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(home_root, ec)) {
            if (entry.is_directory(ec)) {
                load_unlock_xml(entry.path() / "trophy" / (np_comm_id + ".xml"));
            }
        }
    }

    bool loaded_from_cache = false;
    if (std::filesystem::exists(cache_file, ec)) {
        try {
            std::ifstream cfile(cache_file);
            if (cfile.is_open()) {
                nlohmann::json j;
                cfile >> j;
                for (const auto& obj : j) {
                    TrophyItem item;
                    item.id = obj.value("id", 0);
                    item.name = obj.value("name", "");
                    item.detail = obj.value("detail", "");
                    item.grade = obj.value("grade", "Bronze");
                    item.icon_filename = obj.value("icon", "");
                    if (auto it = unlocks.find(item.id); it != unlocks.end()) {
                        item.unlocked = it->second.first;
                        item.timestamp = it->second.second;
                    }
                    items.push_back(std::move(item));
                }
                loaded_from_cache = !items.empty();
            }
        } catch (...) {
            items.clear();
            loaded_from_cache = false;
        }
    }

    if (!loaded_from_cache) {
        auto xml_path = trophy_dir / "Xml" / "TROP_01.XML";
        if (!std::filesystem::exists(xml_path, ec)) {
            xml_path = trophy_dir / "Xml" / "TROP.XML";
        }
        if (std::filesystem::exists(xml_path, ec)) {
            pugi::xml_document doc;
            if (doc.load_file(xml_path.native().c_str())) {
                nlohmann::json cache_json = nlohmann::json::array();
                for (const auto& node : doc.child("trophyconf").children()) {
                    if (std::string_view(node.name()) != "trophy") {
                        continue;
                    }
                    TrophyItem item;
                    item.id = node.attribute("id").as_int(0);
                    const std::string ttype = node.attribute("ttype").value();
                    if (ttype == "P")
                        item.grade = "Platinum";
                    else if (ttype == "G")
                        item.grade = "Gold";
                    else if (ttype == "S")
                        item.grade = "Silver";
                    else
                        item.grade = "Bronze";

                    item.name = node.child("name").text().as_string();
                    item.detail = node.child("detail").text().as_string();

                    if (auto it = unlocks.find(item.id); it != unlocks.end()) {
                        item.unlocked = it->second.first;
                        item.timestamp = it->second.second;
                    } else {
                        item.unlocked = node.attribute("unlockstate").as_bool();
                        item.timestamp = node.attribute("timestamp").as_ullong();
                    }

                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "TROP%03d.PNG", item.id);
                    item.icon_filename = buf;

                    nlohmann::json entry;
                    entry["id"] = item.id;
                    entry["name"] = item.name;
                    entry["detail"] = item.detail;
                    entry["grade"] = item.grade;
                    entry["icon"] = item.icon_filename;
                    cache_json.push_back(entry);

                    items.push_back(std::move(item));
                }

                try {
                    std::filesystem::create_directories(trophy_dir, ec);
                    std::ofstream cfile(cache_file);
                    if (cfile.is_open()) {
                        cfile << cache_json.dump(2);
                    }
                } catch (...) {
                }
            }
        }
    }

    if (items.empty()) {
        if (!game_info.found) {
            note = "No game installation detected in game_data/.";
        } else if (KeyManager::GetInstance()->GetAllKeys().TrophyKeySet.ReleaseTrophyKey.empty()) {
            note = "Encrypted trophy00.trp requires TrophyKeySet.ReleaseTrophyKey in user/keys.json "
                   "(or pre-extracted TROP.XML under user/trophy/" +
                   np_comm_id + "/Xml/).";
        } else {
            note = "No trophy XML metadata found for " + np_comm_id + ".";
        }
    }

    for (auto& item : items) {
        const auto icon_path = trophy_dir / "Icons" / item.icon_filename;
        if (std::filesystem::exists(icon_path, ec)) {
            std::ifstream file(icon_path, std::ios::binary);
            if (file.is_open()) {
                std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(file)),
                                            std::istreambuf_iterator<char>());
                if (!buffer.empty()) {
                    int w = 0, h = 0, channels = 0;
                    unsigned char* pixels = stbi_load_from_memory(
                        buffer.data(), static_cast<int>(buffer.size()), &w, &h, &channels, 4);
                    if (pixels) {
                        item.img_w = w;
                        item.img_h = h;
                        item.raw_pixels.assign(pixels, pixels + (w * h * 4));
                        stbi_image_free(pixels);
                    }
                }
            }
        }
    }

    std::sort(items.begin(), items.end(), [](const TrophyItem& a, const TrophyItem& b) {
        if (a.grade == "Platinum" && b.grade != "Platinum")
            return true;
        if (b.grade == "Platinum" && a.grade != "Platinum")
            return false;
        if (a.unlocked != b.unlocked)
            return a.unlocked > b.unlocked;
        return a.id < b.id;
    });

    {
        std::lock_guard lock(s_trophy_mutex);
        s_trophies_staged = std::move(items);
        s_trophy_status_note = std::move(note);
        s_trophies_ready = true;
    }
}

static void StartLazyLoadingTrophies(const DetectedGameInfo& game_info) {
    if (s_trophies_loaded || s_trophies_loading) {
        return;
    }
    s_trophies_loading = true;
    if (s_trophy_loader_thread.joinable()) {
        s_trophy_loader_thread.join();
    }
    s_trophy_loader_thread = std::thread(TrophyLoaderWorker, game_info);
}

// -------------------------------------------------------------
// Interactive Keybinding & Gamepad Remapper Helpers
// -------------------------------------------------------------
struct RemapEntry {
    const char* display_name;
    const char* action_key;
    bool supports_gamepad;
};

static const std::vector<RemapEntry> s_remap_actions = {
    {"[X] Cross / A Button", "cross", true},
    {"[O] Circle / B Button", "circle", true},
    {"[S] Square / X Button", "square", true},
    {"[T] Triangle / Y Button", "triangle", true},
    {"L1 / Left Bumper", "l1", true},
    {"R1 / Right Bumper", "r1", true},
    {"L2 / Left Trigger", "l2", true},
    {"R2 / Right Trigger", "r2", true},
    {"L3 / Left Stick Click", "l3", true},
    {"R3 / Right Stick Click", "r3", true},
    {"Options / Start Button", "options", true},
    {"Touchpad / Select Button", "touchpad", true},
    {"D-Pad Up", "pad_up", true},
    {"D-Pad Down", "pad_down", true},
    {"D-Pad Left", "pad_left", true},
    {"D-Pad Right", "pad_right", true},
    {"Left Stick Up (Move Forward)", "axis_left_y_minus", false},
    {"Left Stick Down (Move Backward)", "axis_left_y_plus", false},
    {"Left Stick Left (Move Left)", "axis_left_x_minus", false},
    {"Left Stick Right (Move Right)", "axis_left_x_plus", false},
    {"Right Stick Up (Camera Up)", "axis_right_y_minus", false},
    {"Right Stick Down (Camera Down)", "axis_right_y_plus", false},
    {"Right Stick Left (Camera Left)", "axis_right_x_minus", false},
    {"Right Stick Right (Camera Right)", "axis_right_x_plus", false},
};

static std::string KeycodeToBindingName(SDL_Keycode code) {
    if (code >= SDLK_A && code <= SDLK_Z) {
        return std::string(1, static_cast<char>('a' + (code - SDLK_A)));
    }
    if (code >= SDLK_0 && code <= SDLK_9) {
        return std::string(1, static_cast<char>('0' + (code - SDLK_0)));
    }
    if (code >= SDLK_F1 && code <= SDLK_F12) {
        return "f" + std::to_string(1 + (code - SDLK_F1));
    }
    switch (code) {
    case SDLK_SPACE:
        return "space";
    case SDLK_RETURN:
        return "enter";
    case SDLK_ESCAPE:
        return "escape";
    case SDLK_BACKSPACE:
        return "backspace";
    case SDLK_TAB:
        return "tab";
    case SDLK_CAPSLOCK:
        return "capslock";
    case SDLK_DELETE:
        return "delete";
    case SDLK_INSERT:
        return "insert";
    case SDLK_HOME:
        return "home";
    case SDLK_END:
        return "end";
    case SDLK_PAGEUP:
        return "pgup";
    case SDLK_PAGEDOWN:
        return "pgdown";
    case SDLK_LSHIFT:
        return "lshift";
    case SDLK_RSHIFT:
        return "rshift";
    case SDLK_LCTRL:
        return "lctrl";
    case SDLK_RCTRL:
        return "rctrl";
    case SDLK_LALT:
        return "lalt";
    case SDLK_RALT:
        return "ralt";
    case SDLK_UP:
        return "up";
    case SDLK_DOWN:
        return "down";
    case SDLK_LEFT:
        return "left";
    case SDLK_RIGHT:
        return "right";
    case SDLK_KP_0:
        return "kp0";
    case SDLK_KP_1:
        return "kp1";
    case SDLK_KP_2:
        return "kp2";
    case SDLK_KP_3:
        return "kp3";
    case SDLK_KP_4:
        return "kp4";
    case SDLK_KP_5:
        return "kp5";
    case SDLK_KP_6:
        return "kp6";
    case SDLK_KP_7:
        return "kp7";
    case SDLK_KP_8:
        return "kp8";
    case SDLK_KP_9:
        return "kp9";
    case SDLK_KP_PERIOD:
        return "kpperiod";
    case SDLK_KP_COMMA:
        return "kpcomma";
    case SDLK_KP_DIVIDE:
        return "kpslash";
    case SDLK_KP_MULTIPLY:
        return "kpasterisk";
    case SDLK_KP_MINUS:
        return "kpminus";
    case SDLK_KP_PLUS:
        return "kpplus";
    case SDLK_KP_EQUALS:
        return "kpequals";
    case SDLK_KP_ENTER:
        return "kpenter";
    case SDLK_GRAVE:
        return "grave";
    case SDLK_MINUS:
        return "minus";
    case SDLK_EQUALS:
        return "equals";
    case SDLK_LEFTBRACKET:
        return "lbracket";
    case SDLK_RIGHTBRACKET:
        return "rbracket";
    case SDLK_BACKSLASH:
        return "backslash";
    case SDLK_SEMICOLON:
        return "semicolon";
    case SDLK_APOSTROPHE:
        return "apostrophe";
    case SDLK_COMMA:
        return "comma";
    case SDLK_PERIOD:
        return "period";
    case SDLK_SLASH:
        return "slash";
    default:
        return {};
    }
}

static std::string MouseButtonToBindingName(Uint8 button) {
    switch (button) {
    case SDL_BUTTON_LEFT:
        return "leftbutton";
    case SDL_BUTTON_RIGHT:
        return "rightbutton";
    case SDL_BUTTON_MIDDLE:
        return "middlebutton";
    case SDL_BUTTON_X1:
        return "sidebuttonback";
    case SDL_BUTTON_X2:
        return "sidebuttonforward";
    default:
        return {};
    }
}

static std::string GamepadButtonToBindingName(Uint8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH:
        return "cross";
    case SDL_GAMEPAD_BUTTON_EAST:
        return "circle";
    case SDL_GAMEPAD_BUTTON_WEST:
        return "square";
    case SDL_GAMEPAD_BUTTON_NORTH:
        return "triangle";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
        return "l1";
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
        return "r1";
    case SDL_GAMEPAD_BUTTON_LEFT_STICK:
        return "l3";
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK:
        return "r3";
    case SDL_GAMEPAD_BUTTON_START:
        return "options";
    case SDL_GAMEPAD_BUTTON_BACK:
        return "back";
    case SDL_GAMEPAD_BUTTON_MISC1:
        return "qam";
    case SDL_GAMEPAD_BUTTON_DPAD_UP:
        return "pad_up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
        return "pad_down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        return "pad_left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        return "pad_right";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1:
        return "l4";
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1:
        return "r4";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2:
        return "l5";
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2:
        return "r5";
    default:
        return {};
    }
}

// -------------------------------------------------------------
// Launcher Main Entry Point
// -------------------------------------------------------------
LaunchResult Run(int argc, char* argv[]) {
    LaunchResult result{};
    Config cfg;
    LoadConfig(cfg);

    const DetectedGameInfo detected_game = DetectGameInstallation(
        argc > 0 ? std::filesystem::path(argv[0]) : std::filesystem::path{});

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK)) {
        LOG_ERROR(Frontend, "JoJoLauncher: Failed to initialize SDL: {}", SDL_GetError());
        ApplyConfigToEmulator(cfg, detected_game.title_id);
        result.should_launch_game = true;
        return result;
    }

    std::vector<SDL_Gamepad*> opened_gamepads;
    auto refresh_launcher_gamepads = [&]() {
        for (SDL_Gamepad* gp : opened_gamepads) {
            if (gp) {
                SDL_CloseGamepad(gp);
            }
        }
        opened_gamepads.clear();
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        if (ids) {
            for (int i = 0; i < count; ++i) {
                if (SDL_Gamepad* gp = SDL_OpenGamepad(ids[i])) {
                    opened_gamepads.push_back(gp);
                }
            }
            SDL_free(ids);
        }
    };
    refresh_launcher_gamepads();

    constexpr int WINDOW_WIDTH = 1000;
    constexpr int WINDOW_HEIGHT = 680;

    SDL_Window* window =
        SDL_CreateWindow("JoJo's Bizarre Adventure: Eyes of Heaven - Standalone Launcher",
                         WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_RESIZABLE);
    if (!window) {
        LOG_ERROR(Frontend, "JoJoLauncher: Failed to create window: {}", SDL_GetError());
        for (SDL_Gamepad* gp : opened_gamepads) {
            SDL_CloseGamepad(gp);
        }
        ApplyConfigToEmulator(cfg, detected_game.title_id);
        result.should_launch_game = true;
        return result;
    }

    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);

    const std::filesystem::path icon_path =
        detected_game.found ? (detected_game.game_dir / "sce_sys" / "icon0.png")
                            : (std::filesystem::current_path() / "game_data" / "CUSA04909" /
                               "sce_sys" / "icon0.png");
    if (std::filesystem::exists(icon_path)) {
        std::ifstream file(icon_path, std::ios::binary | std::ios::ate);
        if (file.is_open()) {
            const std::streamsize size = file.tellg();
            file.seekg(0, std::ios::beg);
            if (size > 0) {
                std::vector<unsigned char> buffer(static_cast<size_t>(size));
                if (file.read(reinterpret_cast<char*>(buffer.data()), size)) {
                    int icon_w = 0, icon_h = 0, icon_ch = 0;
                    unsigned char* icon_pixels = stbi_load_from_memory(
                        buffer.data(), static_cast<int>(buffer.size()), &icon_w, &icon_h, &icon_ch,
                        4);
                    if (icon_pixels) {
                        SDL_Surface* icon_surf = SDL_CreateSurfaceFrom(
                            icon_w, icon_h, SDL_PIXELFORMAT_RGBA32, icon_pixels, icon_w * 4);
                        if (icon_surf) {
                            SDL_SetWindowIcon(window, icon_surf);
                            SDL_DestroySurface(icon_surf);
                        }
                        stbi_image_free(icon_pixels);
                    }
                }
            }
        }
    }

    SDL_Renderer* renderer = SDL_CreateRenderer(window, "software");
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, "opengl");
    }
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, nullptr);
    }
    if (!renderer) {
        LOG_ERROR(Frontend, "JoJoLauncher: Failed to create SDL renderer: {}", SDL_GetError());
        SDL_DestroyWindow(window);
        for (SDL_Gamepad* gp : opened_gamepads) {
            SDL_CloseGamepad(gp);
        }
        ApplyConfigToEmulator(cfg, detected_game.title_id);
        result.should_launch_game = true;
        return result;
    }
    SDL_SetRenderVSync(renderer, 1);

    SDL_Texture* bg_wallpaper = nullptr;
    std::vector<std::filesystem::path> bg_candidates = {"launcher_bg.png", "launcher_bg.jpg"};
    if (detected_game.found) {
        bg_candidates.push_back(detected_game.game_dir / "sce_sys" / "pic0.png");
        bg_candidates.push_back(detected_game.game_dir / "sce_sys" / "pic1.png");
    }
    for (const auto& p : bg_candidates) {
        bg_wallpaper = LoadTexture(renderer, p);
        if (bg_wallpaper) {
            break;
        }
    }

    SDL_Texture* cover_art = nullptr;
    std::vector<std::filesystem::path> cover_candidates;
    if (detected_game.found) {
        cover_candidates.push_back(detected_game.game_dir / "sce_sys" / "icon0.png");
    }
    cover_candidates.push_back("launcher_bg.png");
    for (const auto& p : cover_candidates) {
        cover_art = LoadTexture(renderer, p);
        if (cover_art) {
            break;
        }
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 5.0f;
    style.TabRounding = 5.0f;
    style.FrameBorderSize = 1.0f;
    style.WindowBorderSize = 0.0f;
    style.WindowPadding = ImVec2(16.0f, 16.0f);
    style.FramePadding = ImVec2(10.0f, 7.0f);
    style.ItemSpacing = ImVec2(10.0f, 9.0f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = ImVec4(0.96f, 0.96f, 0.98f, 1.00f);
    colors[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.55f, 0.60f, 1.00f);
    colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.05f, 0.14f, 0.92f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.12f, 0.08f, 0.20f, 0.82f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.12f, 0.08f, 0.20f, 0.96f);
    colors[ImGuiCol_Border] = ImVec4(0.35f, 0.22f, 0.50f, 0.70f);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.18f, 0.12f, 0.28f, 0.85f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.28f, 0.18f, 0.42f, 0.90f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.38f, 0.24f, 0.55f, 1.00f);
    colors[ImGuiCol_TitleBg] = ImVec4(0.12f, 0.07f, 0.20f, 1.00f);
    colors[ImGuiCol_TitleBgActive] = ImVec4(0.22f, 0.12f, 0.35f, 1.00f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.98f, 0.75f, 0.28f, 1.00f);
    colors[ImGuiCol_SliderGrab] = ImVec4(0.92f, 0.68f, 0.22f, 1.00f);
    colors[ImGuiCol_SliderGrabActive] = ImVec4(1.00f, 0.82f, 0.35f, 1.00f);
    colors[ImGuiCol_Button] = ImVec4(0.25f, 0.15f, 0.38f, 0.90f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.92f, 0.68f, 0.22f, 0.85f);
    colors[ImGuiCol_ButtonActive] = ImVec4(1.00f, 0.80f, 0.32f, 1.00f);
    colors[ImGuiCol_Header] = ImVec4(0.28f, 0.18f, 0.42f, 0.80f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.85f, 0.62f, 0.20f, 0.80f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.95f, 0.72f, 0.25f, 1.00f);
    colors[ImGuiCol_Tab] = ImVec4(0.18f, 0.11f, 0.28f, 0.85f);
    colors[ImGuiCol_TabHovered] = ImVec4(0.92f, 0.68f, 0.22f, 0.85f);
    colors[ImGuiCol_TabActive] = ImVec4(0.32f, 0.18f, 0.48f, 1.00f);
    colors[ImGuiCol_TabUnfocused] = ImVec4(0.14f, 0.08f, 0.22f, 0.85f);
    colors[ImGuiCol_TabUnfocusedActive] = ImVec4(0.24f, 0.14f, 0.36f, 1.00f);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    const bool steam_dll_present = Libraries::Network::SteamworksHLE::IsRuntimeDllPresent();
    bool steam_process_running = IsSteamClientProcessRunning();
    auto last_steam_probe = std::chrono::steady_clock::now();

    bool running = true;
    int selected_tab = 0;
    std::string remapping_kb_action;
    std::string remapping_gp_action;
    Uint64 remap_armed_tick = 0;
    std::string trophy_note_ui;

    while (running) {
        SDL_WaitEventTimeout(nullptr, 16);
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            const bool intercepting = !remapping_kb_action.empty() || !remapping_gp_action.empty();
            if (!intercepting) {
                ImGui_ImplSDL3_ProcessEvent(&event);
            }

            if (event.type == SDL_EVENT_QUIT) {
                running = false;
                result.exit_requested = true;
            } else if (event.type == SDL_EVENT_GAMEPAD_ADDED ||
                       event.type == SDL_EVENT_GAMEPAD_REMOVED) {
                refresh_launcher_gamepads();
            }

            if (!remapping_kb_action.empty() && (SDL_GetTicks() - remap_armed_tick > 120)) {
                if (event.type == SDL_EVENT_KEY_DOWN) {
                    if (event.key.key != SDLK_ESCAPE) {
                        const std::string key_str = KeycodeToBindingName(event.key.key);
                        if (!key_str.empty()) {
                            cfg.keybindings[remapping_kb_action] = key_str;
                            SaveInputConfigFile(cfg, detected_game.title_id);
                            SaveConfig(cfg);
                        }
                    }
                    remapping_kb_action.clear();
                } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    const std::string btn_str = MouseButtonToBindingName(event.button.button);
                    if (!btn_str.empty()) {
                        cfg.keybindings[remapping_kb_action] = btn_str;
                        SaveInputConfigFile(cfg, detected_game.title_id);
                        SaveConfig(cfg);
                    }
                    remapping_kb_action.clear();
                } else if (event.type == SDL_EVENT_MOUSE_WHEEL) {
                    std::string wheel_str;
                    if (event.wheel.y > 0)
                        wheel_str = "mousewheelup";
                    else if (event.wheel.y < 0)
                        wheel_str = "mousewheeldown";
                    else if (event.wheel.x > 0)
                        wheel_str = "mousewheelright";
                    else if (event.wheel.x < 0)
                        wheel_str = "mousewheelleft";
                    if (!wheel_str.empty()) {
                        cfg.keybindings[remapping_kb_action] = wheel_str;
                        SaveInputConfigFile(cfg, detected_game.title_id);
                        SaveConfig(cfg);
                        remapping_kb_action.clear();
                    }
                }
            } else if (!remapping_gp_action.empty() && (SDL_GetTicks() - remap_armed_tick > 120)) {
                if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE) {
                    remapping_gp_action.clear();
                } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                    const std::string gp_str = GamepadButtonToBindingName(event.gbutton.button);
                    if (!gp_str.empty()) {
                        cfg.gamepad_bindings[remapping_gp_action] = gp_str;
                        SaveInputConfigFile(cfg, detected_game.title_id);
                        SaveConfig(cfg);
                        remapping_gp_action.clear();
                    }
                } else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                           event.gaxis.value > 20000) {
                    std::string trig;
                    if (event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER)
                        trig = "l2";
                    else if (event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
                        trig = "r2";
                    if (!trig.empty()) {
                        cfg.gamepad_bindings[remapping_gp_action] = trig;
                        SaveInputConfigFile(cfg, detected_game.title_id);
                        SaveConfig(cfg);
                        remapping_gp_action.clear();
                    }
                }
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now - last_steam_probe > std::chrono::seconds(3)) {
            last_steam_probe = now;
            steam_process_running = IsSteamClientProcessRunning();
        }

        if (s_trophies_ready) {
            std::lock_guard lock(s_trophy_mutex);
            s_trophies = std::move(s_trophies_staged);
            trophy_note_ui = s_trophy_status_note;
            s_trophies_ready = false;
            s_trophies_loading = false;
            s_trophies_loaded = true;
            if (s_trophy_loader_thread.joinable()) {
                s_trophy_loader_thread.join();
            }
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        int win_w = WINDOW_WIDTH, win_h = WINDOW_HEIGHT;
        SDL_GetWindowSize(window, &win_w, &win_h);

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(static_cast<float>(win_w), static_cast<float>(win_h)));
        ImGui::Begin("JoJoEoHLauncher", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus);

        ImGui::BeginGroup();
        if (cover_art) {
            ImGui::Image(reinterpret_cast<ImTextureID>(cover_art), ImVec2(54, 54));
            ImGui::SameLine();
        }
        ImGui::BeginGroup();
        ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                           "JOJO'S BIZARRE ADVENTURE: EYES OF HEAVEN");
        if (detected_game.found) {
            ImGui::TextColored(
                ImVec4(0.70f, 0.85f, 0.75f, 1.0f),
                "Detected: %s [%s v%s] • %zu DLC(s) • %s", detected_game.title.c_str(),
                detected_game.title_id.c_str(), detected_game.app_version.c_str(),
                detected_game.dlc_dirs.size(),
                (steam_dll_present && steam_process_running) ? "Steam P2P Online Ready"
                                                             : "Offline Mode Ready");
        } else {
            ImGui::TextColored(
                ImVec4(0.95f, 0.45f, 0.40f, 1.0f),
                "Game files not found in game_data/ (supports CUSA04909, CUSA03027, CUSA02631)");
        }
        ImGui::EndGroup();
        ImGui::EndGroup();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(16.0f, 8.0f));
        if (ImGui::Button("Display & Graphics", ImVec2(195, 36)))
            selected_tab = 0;
        ImGui::SameLine();
        if (ImGui::Button("Controls & Keybindings", ImVec2(215, 36)))
            selected_tab = 1;
        ImGui::SameLine();
        if (ImGui::Button("Trophies", ImVec2(145, 36)))
            selected_tab = 2;
        ImGui::SameLine();
        if (ImGui::Button("General & Multiplayer", ImVec2(210, 36)))
            selected_tab = 3;
        ImGui::PopStyleVar();

        ImGui::Spacing();

        const float footer_height = 68.0f;
        ImGui::BeginChild("MainContentRegion", ImVec2(0, -footer_height), true,
                          ImGuiWindowFlags_AlwaysVerticalScrollbar);

        // -------------------------------------------------------------
        // TAB 0: DISPLAY & GRAPHICS
        // -------------------------------------------------------------
        if (selected_tab == 0) {
            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f), "DISPLAY & ENGINE SETTINGS");
            ImGui::TextDisabled(
                "Configure CyberConnect2 NU2 engine framerate, native 3D resolution, and camera aspect ratio.");
            ImGui::Spacing();

            const char* display_modes[] = {"Windowed", "Borderless Windowed",
                                           "Exclusive Fullscreen"};
            int current_mode = 0;
            if (cfg.display_mode == "Borderless Windowed")
                current_mode = 1;
            else if (cfg.display_mode == "Exclusive Fullscreen")
                current_mode = 2;

            if (ImGui::Combo("Display Mode", &current_mode, display_modes,
                             IM_ARRAYSIZE(display_modes))) {
                cfg.display_mode = display_modes[current_mode];
                SaveConfig(cfg);
            }

            const char* fps_modes[] = {
                "60 FPS (NU2 Engine Unlocked — 1x Simulation Speed)",
                "30 FPS (Original PS4 Console Cap)",
            };
            int current_fps_idx = (cfg.target_fps <= 30) ? 1 : 0;
            if (ImGui::Combo("Framerate Mode", &current_fps_idx, fps_modes,
                             IM_ARRAYSIZE(fps_modes))) {
                cfg.target_fps = (current_fps_idx == 1) ? 30 : 60;
                SaveConfig(cfg);
            }
            ImGui::TextDisabled(
                "Note: Online P2P sessions automatically sync all players to the lobby host's FPS mode.");

            const char* aspect_ratios[] = {
                "16:9 (Standard Widescreen)",
                "21:9 Ultrawide (Native Hor+ 3D Camera)",
                "16:10 (Steam Deck / WUXGA)",
                "4:3 (Classic)",
            };
            int current_aspect = 0;
            if (cfg.aspect_ratio.find("21:9") != std::string::npos)
                current_aspect = 1;
            else if (cfg.aspect_ratio.find("16:10") != std::string::npos)
                current_aspect = 2;
            else if (cfg.aspect_ratio.find("4:3") != std::string::npos)
                current_aspect = 3;

            if (ImGui::Combo("Aspect Ratio", &current_aspect, aspect_ratios,
                             IM_ARRAYSIZE(aspect_ratios))) {
                cfg.aspect_ratio = (current_aspect == 1)   ? "21:9 Ultrawide"
                                   : (current_aspect == 2) ? "16:10"
                                   : (current_aspect == 3) ? "4:3"
                                                           : "16:9";
                SaveConfig(cfg);
            }

            const char* resolutions[] = {
                "540p (Ultra Low-End / 50% Scale)",
                "720p (Low-End Hardware / 67% Scale)",
                "900p (Balanced / 83% Scale)",
                "1080p (Native Full HD / 100% Scale)",
                "1440p (2K Quad HD / 133% Scale)",
                "4K (2160p Ultra HD / 200% Scale)",
            };
            int current_res = 3;
            if (cfg.render_resolution.find("540p") != std::string::npos)
                current_res = 0;
            else if (cfg.render_resolution.find("720p") != std::string::npos)
                current_res = 1;
            else if (cfg.render_resolution.find("900p") != std::string::npos)
                current_res = 2;
            else if (cfg.render_resolution.find("1080p") != std::string::npos)
                current_res = 3;
            else if (cfg.render_resolution.find("1440p") != std::string::npos)
                current_res = 4;
            else if (cfg.render_resolution.find("4K") != std::string::npos ||
                     cfg.render_resolution.find("2160p") != std::string::npos)
                current_res = 5;

            if (ImGui::Combo("Internal 3D Resolution", &current_res, resolutions,
                             IM_ARRAYSIZE(resolutions))) {
                cfg.render_resolution = resolutions[current_res];
                SaveConfig(cfg);
            }

            u32 preview_w = 1920, preview_h = 1080;
            std::string preview_aspect;
            ComputeRenderDimensions(cfg, preview_w, preview_h, preview_aspect);
            ImGui::TextDisabled("Effective NU2 Engine Render Target: %ux%u (%s)", preview_w,
                                preview_h, preview_aspect.c_str());

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "VULKAN & SHADER CACHE OPTIMIZATIONS");
            ImGui::Spacing();

            if (ImGui::Checkbox("Enable AMD FidelityFX Super Resolution (FSR 1.0)",
                                &cfg.fsr_enabled)) {
                SaveConfig(cfg);
            }
            if (ImGui::Checkbox("Enable RCAS Sharpness Enhancement", &cfg.rcas_enabled)) {
                SaveConfig(cfg);
            }
            if (ImGui::Checkbox("Enable Persistent SPIR-V & Driver Disk Pipeline Cache",
                                &cfg.disk_pipeline_cache)) {
                SaveConfig(cfg);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(Eliminates Dual Heat Attack & stage transition shader stutters)");

            if (ImGui::Checkbox("Enable Fast Shader Math & Fetch Shader Inlining",
                                &cfg.fast_shader_optimizations)) {
                SaveConfig(cfg);
            }
            if (ImGui::Checkbox("Show In-Game FPS Counter", &cfg.show_fps_counter)) {
                SaveConfig(cfg);
            }
            if (ImGui::Checkbox("High CPU Process Scheduling Priority", &cfg.high_cpu_priority)) {
                SaveConfig(cfg);
            }
        }

        // -------------------------------------------------------------
        // TAB 1: CONTROLS & KEYBINDINGS
        // -------------------------------------------------------------
        else if (selected_tab == 1) {
            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "CONTROLS, MOUSE CAMERA & GAMEPAD CONFIGURATION");
            ImGui::TextColored(
                ImVec4(0.45f, 0.88f, 0.55f, 1.0f), "Connected Gamepads Detected: %zu",
                opened_gamepads.size());
            ImGui::Spacing();

            const char* prompt_styles[] = {
                "Auto (Switch Dynamically Between Gamepad & Keyboard)",
                "PlayStation (Triangle / Circle / Cross / Square)",
                "Xbox (Y / B / A / X)",
                "Keyboard & Mouse",
            };
            int current_prompt = 0;
            if (cfg.prompt_style == "PlayStation")
                current_prompt = 1;
            else if (cfg.prompt_style == "Xbox")
                current_prompt = 2;
            else if (cfg.prompt_style == "Keyboard")
                current_prompt = 3;

            if (ImGui::Combo("In-Game Button Prompts", &current_prompt, prompt_styles,
                             IM_ARRAYSIZE(prompt_styles))) {
                cfg.prompt_style = (current_prompt == 1)   ? "PlayStation"
                                   : (current_prompt == 2) ? "Xbox"
                                   : (current_prompt == 3) ? "Keyboard"
                                                           : "Auto";
                SetConfiguredPromptMode(cfg.prompt_style);
                SaveConfig(cfg);
            }
            ImGui::TextDisabled(
                "Custom prompt packs load from user/custom_textures/{PlayStation,Xbox,Keyboard}/<XXH3_64>.png.");

            if (ImGui::Checkbox("Enable Secondary NumPad Face Buttons (KP8/KP6/KP2/KP4)",
                                &cfg.enable_numpad_face_buttons)) {
                SaveInputConfigFile(cfg, detected_game.title_id);
                SaveConfig(cfg);
            }

            if (ImGui::Checkbox("Enable Mouse-to-Right-Stick Camera (Toggle Lock In-Game with F7)",
                                &cfg.mouse_camera_enabled)) {
                SaveInputConfigFile(cfg, detected_game.title_id);
                SaveConfig(cfg);
            }
            if (cfg.mouse_camera_enabled) {
                ImGui::Indent();
                if (ImGui::Checkbox("Auto-Lock Mouse Cursor on Game Launch",
                                    &cfg.mouse_camera_auto_lock)) {
                    SaveConfig(cfg);
                }
                if (ImGui::SliderFloat("Mouse Camera Sensitivity", &cfg.mouse_camera_sensitivity,
                                       0.20f, 3.00f, "%.2f")) {
                    SaveInputConfigFile(cfg, detected_game.title_id);
                    SaveConfig(cfg);
                }
                ImGui::Unindent();
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "KEYBOARD, NUMPAD & MOUSE REMAPPER");
            ImGui::TextDisabled(
                "Click 'Rebind Key/Mouse' then press any keyboard key, NumPad key, mouse button, or scroll wheel.");

            if (!remapping_kb_action.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.20f, 1.0f));
                ImGui::Text(
                    ">> Listening for Keyboard / NumPad / Mouse input for [%s] (Press ESC to cancel) <<",
                    remapping_kb_action.c_str());
                ImGui::PopStyleColor();
            }
            if (!remapping_gp_action.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.92f, 0.55f, 1.0f));
                ImGui::Text(
                    ">> Listening for Gamepad Button / Trigger for [%s] (Press ESC to cancel) <<",
                    remapping_gp_action.c_str());
                ImGui::PopStyleColor();
            }

            ImGui::Spacing();
            ImGui::BeginTable("UnifiedInputTable", 5,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg);
            ImGui::TableSetupColumn("PS4 Action", ImGuiTableColumnFlags_WidthFixed, 235.0f);
            ImGui::TableSetupColumn("Keyboard / Mouse", ImGuiTableColumnFlags_WidthFixed, 145.0f);
            ImGui::TableSetupColumn("Rebind KB/Mouse", ImGuiTableColumnFlags_WidthFixed, 140.0f);
            ImGui::TableSetupColumn("Gamepad", ImGuiTableColumnFlags_WidthFixed, 120.0f);
            ImGui::TableSetupColumn("Rebind Gamepad", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            for (const auto& entry : s_remap_actions) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", entry.display_name);

                ImGui::TableSetColumnIndex(1);
                std::string cur_kb = MigrateLegacyKeyName(cfg.keybindings[entry.action_key]);
                std::transform(cur_kb.begin(), cur_kb.end(), cur_kb.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f), "%s", cur_kb.c_str());

                ImGui::TableSetColumnIndex(2);
                std::string kb_btn = (remapping_kb_action == entry.action_key)
                                         ? "Listening...##kb_"
                                         : "Rebind Key/Mouse##kb_";
                kb_btn += entry.action_key;
                if (ImGui::Button(kb_btn.c_str(), ImVec2(130, 24))) {
                    remapping_gp_action.clear();
                    remapping_kb_action = entry.action_key;
                    remap_armed_tick = SDL_GetTicks();
                }

                ImGui::TableSetColumnIndex(3);
                if (entry.supports_gamepad) {
                    std::string cur_gp = cfg.gamepad_bindings[entry.action_key];
                    std::transform(
                        cur_gp.begin(), cur_gp.end(), cur_gp.begin(),
                        [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                    ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.98f, 1.0f), "%s", cur_gp.c_str());
                } else {
                    ImGui::TextDisabled("Analog Stick");
                }

                ImGui::TableSetColumnIndex(4);
                if (entry.supports_gamepad) {
                    std::string gp_btn = (remapping_gp_action == entry.action_key)
                                             ? "Press Pad...##gp_"
                                             : "Rebind Pad##gp_";
                    gp_btn += entry.action_key;
                    if (ImGui::Button(gp_btn.c_str(), ImVec2(115, 24))) {
                        remapping_kb_action.clear();
                        remapping_gp_action = entry.action_key;
                        remap_armed_tick = SDL_GetTicks();
                    }
                }
            }
            ImGui::EndTable();

            ImGui::Spacing();
            if (ImGui::Button("Reset All Controls to Defaults", ImVec2(240, 30))) {
                Config def;
                cfg.keybindings = def.keybindings;
                cfg.gamepad_bindings = def.gamepad_bindings;
                cfg.enable_numpad_face_buttons = def.enable_numpad_face_buttons;
                cfg.mouse_camera_enabled = def.mouse_camera_enabled;
                cfg.mouse_camera_auto_lock = def.mouse_camera_auto_lock;
                cfg.mouse_camera_sensitivity = def.mouse_camera_sensitivity;
                SaveInputConfigFile(cfg, detected_game.title_id);
                SaveConfig(cfg);
            }
        }

        // -------------------------------------------------------------
        // TAB 2: TROPHIES
        // -------------------------------------------------------------
        else if (selected_tab == 2) {
            if (!s_trophies_loaded && !s_trophies_loading) {
                StartLazyLoadingTrophies(detected_game);
            }

            if (s_trophies_loading) {
                ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                                   "EYES OF HEAVEN TROPHY VIEWER");
                ImGui::TextDisabled("Loading trophy metadata and icons in background thread...");
                ImGui::Spacing();
                const float cur_time = static_cast<float>(ImGui::GetTime());
                ImGui::ProgressBar(std::fmod(cur_time * 0.4f, 1.0f), ImVec2(-1.0f, 24.0f),
                                   "Loading Trophy Metadata...");
            } else {
                for (auto& item : s_trophies) {
                    if (!item.texture && !item.raw_pixels.empty()) {
                        SDL_Surface* surface =
                            SDL_CreateSurfaceFrom(item.img_w, item.img_h, SDL_PIXELFORMAT_RGBA32,
                                                  item.raw_pixels.data(), item.img_w * 4);
                        if (surface) {
                            item.texture = SDL_CreateTextureFromSurface(renderer, surface);
                            SDL_DestroySurface(surface);
                        }
                        item.raw_pixels.clear();
                        item.raw_pixels.shrink_to_fit();
                    }
                }

                int unlocked_count = 0;
                int platinum_count = 0;
                int gold_count = 0;
                int silver_count = 0;
                int bronze_count = 0;

                for (const auto& t : s_trophies) {
                    if (t.unlocked) {
                        unlocked_count++;
                        if (t.grade == "Platinum")
                            platinum_count++;
                        else if (t.grade == "Gold")
                            gold_count++;
                        else if (t.grade == "Silver")
                            silver_count++;
                        else
                            bronze_count++;
                    }
                }

                ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                                   "EYES OF HEAVEN TROPHY VIEWER");
                if (!trophy_note_ui.empty()) {
                    ImGui::Spacing();
                    ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f), "%s",
                                       trophy_note_ui.c_str());
                } else {
                    ImGui::TextDisabled("Trophy progress for %s (%s).",
                                        detected_game.title_id.c_str(),
                                        detected_game.np_comm_id.c_str());
                    ImGui::Spacing();

                    const float progress =
                        s_trophies.empty()
                            ? 0.0f
                            : static_cast<float>(unlocked_count) / s_trophies.size();
                    char progress_text[64];
                    std::snprintf(progress_text, sizeof(progress_text),
                                  "%d / %d Unlocked (%.1f%%)", unlocked_count,
                                  static_cast<int>(s_trophies.size()), progress * 100.0f);
                    ImGui::ProgressBar(progress, ImVec2(-1.0f, 22.0f), progress_text);

                    ImGui::Spacing();
                    ImGui::TextColored(ImVec4(0.40f, 0.85f, 1.00f, 1.0f), "Platinum: %d",
                                       platinum_count);
                    ImGui::SameLine(180);
                    ImGui::TextColored(ImVec4(1.00f, 0.84f, 0.00f, 1.0f), "Gold: %d", gold_count);
                    ImGui::SameLine(320);
                    ImGui::TextColored(ImVec4(0.80f, 0.80f, 0.80f, 1.0f), "Silver: %d",
                                       silver_count);
                    ImGui::SameLine(460);
                    ImGui::TextColored(ImVec4(0.80f, 0.50f, 0.20f, 1.0f), "Bronze: %d",
                                       bronze_count);

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    for (const auto& item : s_trophies) {
                        ImGui::PushID(item.id);
                        ImGui::BeginChild(item.id + 1000, ImVec2(0, 68), true);

                        if (item.texture) {
                            ImGui::Image(reinterpret_cast<ImTextureID>(item.texture),
                                         ImVec2(48, 48));
                        } else {
                            ImGui::Button("T", ImVec2(48, 48));
                        }
                        ImGui::SameLine();

                        ImGui::BeginGroup();
                        const ImVec4 grade_color =
                            (item.grade == "Platinum") ? ImVec4(0.40f, 0.85f, 1.00f, 1.0f)
                            : (item.grade == "Gold")   ? ImVec4(1.00f, 0.84f, 0.00f, 1.0f)
                            : (item.grade == "Silver") ? ImVec4(0.85f, 0.85f, 0.85f, 1.0f)
                                                       : ImVec4(0.85f, 0.55f, 0.25f, 1.0f);

                        ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "%s",
                                           item.name.c_str());
                        ImGui::SameLine();
                        ImGui::TextColored(grade_color, "[%s]", item.grade.c_str());

                        ImGui::SameLine(ImGui::GetWindowWidth() - 150.0f);
                        if (item.unlocked) {
                            ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.40f, 1.0f), "[UNLOCKED]");
                        } else {
                            ImGui::TextColored(ImVec4(0.60f, 0.60f, 0.65f, 1.0f), "[LOCKED]");
                        }

                        ImGui::TextColored(ImVec4(0.75f, 0.75f, 0.80f, 1.0f), "%s",
                                           item.detail.c_str());
                        ImGui::EndGroup();

                        ImGui::EndChild();
                        ImGui::PopID();
                    }
                }
            }
        }

        // -------------------------------------------------------------
        // TAB 3: GENERAL & MULTIPLAYER
        // -------------------------------------------------------------
        else if (selected_tab == 3) {
            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "GENERAL OPTIONS & INTEGRATIONS");
            ImGui::Spacing();

            if (ImGui::Checkbox("Close Launcher automatically after game launches",
                                &cfg.close_launcher_on_launch)) {
                SaveConfig(cfg);
            }

            if (ImGui::Checkbox("Enable Discord Rich Presence Integration",
                                &cfg.enable_discord_rpc)) {
                SaveConfig(cfg);
            }
            ImGui::TextDisabled(
                "Shows active region, internal resolution, 30/60 FPS mode, and live P2P party size on Discord.");

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "STEAMWORKS P2P MULTIPLAYER STATUS (1v1 & 2v2)");
            if (steam_dll_present && steam_process_running) {
                ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.45f, 1.0f),
                                   "[ONLINE READY] steam_api64.dll & Steam Client Detected");
                ImGui::TextColored(
                    ImVec4(0.35f, 0.88f, 0.45f, 1.0f),
                    "[OK] SceNpMatching2 Worldwide Room Search, 1v1 & 2v2 (4-Player) Mesh Active");
                ImGui::TextColored(
                    ImVec4(0.35f, 0.88f, 0.45f, 1.0f),
                    "[OK] Deterministic 10.244.0.0/16 Virtual Routing & Automatic Lobby FPS Sync");
            } else {
                ImGui::TextColored(
                    ImVec4(0.95f, 0.75f, 0.30f, 1.0f),
                    "[OFFLINE MODE] %s — Story Mode, Free Battle & Local Play Work Without Steam",
                    !steam_dll_present ? "steam_api64.dll not placed next to executable"
                                       : "Steam desktop client is not running");
                ImGui::TextDisabled(
                    "To enable Online P2P Multiplayer, place steam_api64.dll alongside the executable and start Steam.");
            }

            ImGui::Spacing();
            ImGui::TextDisabled(
                "Online Multiplayer Guide:\n"
                "1. Host: Online Battle -> Player Match -> Create Session (supports both 1v1 and 2v2 4-player rooms).\n"
                "2. Join via Search: Online Battle -> Player Match -> Search Session (lists public rooms worldwide).\n"
                "3. Join via Invite: Press Shift+Tab in Steam Overlay to invite friends directly.");

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.28f, 1.0f),
                               "DETECTED GAME INSTALLATION (MULTI-REGION)");
            if (detected_game.found) {
                ImGui::Text("Game Title:  %s", detected_game.title.c_str());
                ImGui::Text("Title ID:    %s (Version %s)", detected_game.title_id.c_str(),
                            detected_game.app_version.c_str());
                ImGui::Text("NPCommID:    %s", detected_game.np_comm_id.c_str());
                ImGui::Text("Mounted DLC: %zu package(s)", detected_game.dlc_dirs.size());
                ImGui::TextWrapped("Path:        %s",
                                   Common::FS::PathToUTF8String(detected_game.game_dir).c_str());
            } else {
                ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.40f, 1.0f),
                                   "No game folder detected yet.");
                ImGui::TextDisabled(
                    "Place CUSA04909 (US), CUSA03027 (EU), CUSA02631 (JP), or CUSA04897 (Asia) inside game_data/.");
            }
        }

        ImGui::EndChild();

        ImGui::Separator();
        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.92f, 0.68f, 0.22f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.00f, 0.80f, 0.32f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.85f, 0.60f, 0.15f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.10f, 0.05f, 0.15f, 1.00f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);

        if (ImGui::Button("LAUNCH GAME", ImVec2(220, 42))) {
            ApplyConfigToEmulator(cfg, detected_game.title_id);
            SaveConfig(cfg);
            result.should_launch_game = true;
            running = false;
        }

        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);

        ImGui::SameLine();
        ImGui::SetCursorPosX(static_cast<float>(win_w) - 140.0f);
        if (ImGui::Button("Exit", ImVec2(120, 42))) {
            result.exit_requested = true;
            running = false;
        }

        ImGui::End();

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 20, 10, 32, 255);
        SDL_RenderClear(renderer);

        if (bg_wallpaper) {
            SDL_RenderTexture(renderer, bg_wallpaper, nullptr, nullptr);
        }

        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    if (s_trophy_loader_thread.joinable()) {
        s_trophy_loader_thread.join();
    }

    for (auto& t : s_trophies) {
        if (t.texture) {
            SDL_DestroyTexture(t.texture);
            t.texture = nullptr;
        }
    }
    s_trophies.clear();

    if (bg_wallpaper)
        SDL_DestroyTexture(bg_wallpaper);
    if (cover_art)
        SDL_DestroyTexture(cover_art);

    for (SDL_Gamepad* gp : opened_gamepads) {
        if (gp) {
            SDL_CloseGamepad(gp);
        }
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);

    return result;
}

} // namespace JoJoLauncher
