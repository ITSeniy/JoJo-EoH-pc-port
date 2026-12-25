// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "launcher/jojo_patches.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "common/logging/log.h"

namespace JoJoPatches {

namespace {

constexpr u16 kAny = 0x100;

std::mutex g_patch_mutex;
PatchSettings g_settings{};
std::atomic<u32> g_session_fps_override{0};

u8* g_fps_ctor_byte = nullptr;
u8* g_fps_setter_entry = nullptr;
u8* g_fps_step_float = nullptr;
u8** g_nu_system_singleton = nullptr;
u8** g_engine_singleton = nullptr;
float* g_fixed_fps_float = nullptr;
float* g_particle_fps_float = nullptr;
float* g_frame_step_scale_float = nullptr;
float* g_sound_div_const_float = nullptr;
float* g_sound_divisor_bss = nullptr;
std::vector<s32*> g_cached_centiframe_steps;

bool WriteProtectedMemory(void* dst, const void* src, size_t len) {
    if (!dst || !src || len == 0) {
        return false;
    }
#ifdef _WIN32
    DWORD old_prot = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(dst, src, len);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    DWORD dummy = 0;
    VirtualProtect(dst, len, old_prot, &dummy);
    return true;
#else
    const long page_sz = sysconf(_SC_PAGESIZE);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(dst);
    const uintptr_t page_start = addr & ~(static_cast<uintptr_t>(page_sz) - 1);
    const size_t page_len = (addr + len) - page_start;
    if (mprotect(reinterpret_cast<void*>(page_start), page_len,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    std::memcpy(dst, src, len);
    __builtin___clear_cache(reinterpret_cast<char*>(dst), reinterpret_cast<char*>(dst) + len);
    return true;
#endif
}

template <typename T>
bool WriteValue(void* dst, const T& value) {
    return WriteProtectedMemory(dst, &value, sizeof(T));
}

u8* ResolveRipTarget(u8* disp_addr) {
    s32 disp = 0;
    std::memcpy(&disp, disp_addr, sizeof(s32));
    return disp_addr + sizeof(s32) + disp;
}

bool WriteRipDisp(u8* disp_addr, const void* target) {
    const auto next_rip = reinterpret_cast<intptr_t>(disp_addr + sizeof(s32));
    const auto dst = reinterpret_cast<intptr_t>(target);
    const intptr_t delta = dst - next_rip;
    if (delta < INT32_MIN || delta > INT32_MAX) {
        return false;
    }
    return WriteValue<s32>(disp_addr, static_cast<s32>(delta));
}

bool ContainsBytes(const u8* begin, const u8* end, std::span<const u8> needle) {
    if (begin >= end || needle.empty() || static_cast<size_t>(end - begin) < needle.size()) {
        return false;
    }
    return std::search(begin, end, needle.begin(), needle.end()) != end;
}

std::vector<u8*> FindPatternAll(u8* base, size_t size, std::span<const u8> pattern) {
    std::vector<u8*> matches;
    if (!base || pattern.empty() || size < pattern.size()) {
        return matches;
    }
    u8* cur = base;
    u8* const end = base + size;
    while (cur <= end - pattern.size()) {
        auto it = std::search(cur, end, pattern.begin(), pattern.end());
        if (it == end) {
            break;
        }
        matches.push_back(it);
        cur = it + 1;
    }
    return matches;
}

u8* FindPatternUnique(u8* base, size_t size, std::span<const u8> pattern) {
    auto matches = FindPatternAll(base, size, pattern);
    return matches.size() == 1 ? matches.front() : nullptr;
}

std::vector<u8*> FindPatternMaskedAll(u8* base, size_t size, std::span<const u16> pattern) {
    std::vector<u8*> matches;
    if (!base || pattern.empty() || size < pattern.size()) {
        return matches;
    }

    size_t best_start = 0;
    size_t best_len = 0;
    size_t cur_start = 0;
    size_t cur_len = 0;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] != kAny) {
            if (cur_len == 0) {
                cur_start = i;
            }
            ++cur_len;
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
        } else {
            cur_len = 0;
        }
    }
    if (best_len == 0) {
        return matches;
    }

    std::vector<u8> anchor(best_len);
    for (size_t i = 0; i < best_len; ++i) {
        anchor[i] = static_cast<u8>(pattern[best_start + i]);
    }

    u8* cur = base + best_start;
    u8* const end = base + size;
    const size_t max_cand = size - pattern.size();
    while (cur <= end - best_len) {
        auto it = std::search(cur, end, anchor.begin(), anchor.end());
        if (it == end) {
            break;
        }
        const size_t anchor_idx = static_cast<size_t>(it - base);
        if (anchor_idx >= best_start) {
            const size_t cand_off = anchor_idx - best_start;
            if (cand_off <= max_cand) {
                u8* cand = base + cand_off;
                bool ok = true;
                for (size_t j = 0; j < pattern.size(); ++j) {
                    if (pattern[j] != kAny && cand[j] != static_cast<u8>(pattern[j])) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    matches.push_back(cand);
                }
            }
        }
        cur = it + 1;
    }
    return matches;
}

u8* FindPatternMaskedUnique(u8* base, size_t size, std::span<const u16> pattern) {
    auto matches = FindPatternMaskedAll(base, size, pattern);
    return matches.size() == 1 ? matches.front() : nullptr;
}

void ApplyLiveFpsStateLocked(u32 fps) {
    const bool use_60 = (fps >= 60);
    const u8 fps_byte = use_60 ? 0x3C : 0x1E;
    const float fps_float = use_60 ? 60.0f : 30.0f;
    const float step_dt = use_60 ? (1.0f / 60.0f) : (1.0f / 30.0f);
    const float frame_step_scale = use_60 ? 0.5f : 1.0f;
    const float sound_div_const = use_60 ? 50.0f : 100.0f;
    const s32 centiframe_step = use_60 ? 50 : 100;
    const u32 divider = use_60 ? 1u : 2u;

    if (g_fps_ctor_byte) {
        WriteValue<u8>(g_fps_ctor_byte, fps_byte);
    }

    if (g_fps_setter_entry) {
        if (use_60) {
            constexpr std::array<u8, 5> kForce60 = {0xBE, 0x3C, 0x00, 0x00, 0x00};
            WriteProtectedMemory(g_fps_setter_entry, kForce60.data(), kForce60.size());
        } else {
            constexpr std::array<u8, 5> kOrig30 = {0x83, 0xFE, 0x3B, 0x77, 0x0D};
            WriteProtectedMemory(g_fps_setter_entry, kOrig30.data(), kOrig30.size());
        }
    }

    if (g_fps_step_float) {
        WriteValue<float>(g_fps_step_float, step_dt);
    }

    if (g_fixed_fps_float) {
        WriteValue<float>(g_fixed_fps_float, fps_float);
    }

    if (g_particle_fps_float) {
        WriteValue<float>(g_particle_fps_float, fps_float);
    }

    if (g_frame_step_scale_float) {
        WriteValue<float>(g_frame_step_scale_float, frame_step_scale);
    }

    if (g_sound_div_const_float) {
        WriteValue<float>(g_sound_div_const_float, sound_div_const);
    }

    if (g_sound_divisor_bss) {
        WriteValue<float>(g_sound_divisor_bss, fps_float);
    }

    for (s32* cached_step : g_cached_centiframe_steps) {
        if (cached_step) {
            WriteValue<s32>(cached_step, centiframe_step);
        }
    }

    if (g_engine_singleton && *g_engine_singleton != nullptr) {
        u8* eng = *g_engine_singleton;
        eng[0x902] = fps_byte;
        std::memcpy(eng + 0x460, &divider, sizeof(u32));
    }

    if (g_nu_system_singleton && *g_nu_system_singleton != nullptr) {
        u8* nu_sys = *g_nu_system_singleton;
        std::memcpy(nu_sys + 0xD8, &divider, sizeof(u32));
    }
}

} // namespace

void Configure(const PatchSettings& settings) {
    std::lock_guard lock(g_patch_mutex);
    g_settings = settings;
    g_settings.target_fps = (settings.target_fps >= 60) ? 60 : 30;
    g_settings.render_width = std::clamp<u32>((settings.render_width + 7u) & ~7u, 640u, 3840u);
    g_settings.render_height = std::clamp<u32>((settings.render_height + 1u) & ~1u, 360u, 2160u);
}

const PatchSettings& GetConfig() {
    return g_settings;
}

u32 GetEffectiveFps() {
    const u32 ovr = g_session_fps_override.load(std::memory_order_relaxed);
    return ovr != 0 ? ovr : g_settings.target_fps;
}

bool Is60FpsActive() {
    return GetEffectiveFps() >= 60;
}

void EnforceSessionFpsMode(u32 host_fps) {
    const u32 normalized = (host_fps >= 60) ? 60u : 30u;
    g_session_fps_override.store(normalized, std::memory_order_relaxed);
    std::lock_guard lock(g_patch_mutex);
    ApplyLiveFpsStateLocked(normalized);
    LOG_INFO(Loader, "Synchronized engine simulation framerate to online lobby mode: {} FPS",
             normalized);
}

void ClearSessionFpsOverride() {
    if (g_session_fps_override.exchange(0, std::memory_order_relaxed) != 0) {
        std::lock_guard lock(g_patch_mutex);
        ApplyLiveFpsStateLocked(g_settings.target_fps);
        LOG_INFO(Loader, "Restored local engine framerate mode: {} FPS", g_settings.target_fps);
    }
}

void ApplyModulePatches(VAddr module_base, size_t module_size) {
    if (module_base == 0 || module_size < 0x10000) {
        return;
    }

    std::lock_guard lock(g_patch_mutex);
    u8* base = reinterpret_cast<u8*>(module_base);

    // 1. Defensive Sony NP Toolkit JSON parser null-pointer guard (region-independent AOB)
    // Matches `mov eax, [rdi+0x1c]; ret` + verified 12-byte NOP alignment + adjacent accessor
    constexpr std::array<u8, 29> kJsonAob = {
        0x8B, 0x47, 0x1C, 0xC3, 0x66, 0x66, 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x31, 0xC0, 0x83, 0x7F, 0x1C, 0x05, 0x75, 0x04, 0x48, 0x8B, 0x47, 0x10, 0xC3,
    };
    if (u8* json_site = FindPatternUnique(base, module_size, kJsonAob)) {
        constexpr std::array<u8, 16> kJsonPatch = {
            0x48, 0x85, 0xFF, 0x74, 0x04, 0x8B, 0x47, 0x1C,
            0xC3, 0x31, 0xC0, 0xC3, 0x90, 0x90, 0x90, 0x90,
        };
        if (WriteProtectedMemory(json_site, kJsonPatch.data(), kJsonPatch.size())) {
            LOG_INFO(Loader, "Applied AOB-verified NP Toolkit JSON guard at offset {:#x}",
                     static_cast<size_t>(json_site - base));
        }
    }

    // 2. Locate NU2 & asb2 Engine Framerate, Kinematics, Projectile & Timeline sites
    constexpr std::array<u8, 27> kFpsCtorAob = {
        0x66, 0xC7, 0x83, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0xC6, 0x83, 0x02, 0x09, 0x00,
        0x00, 0x1E, 0x48, 0xC7, 0x83, 0x08, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    constexpr std::array<u8, 23> kFpsSetterAob = {
        0x83, 0xFE, 0x3B, 0x77, 0x0D, 0xB8, 0x3C, 0x00, 0x00, 0x00, 0x31, 0xD2,
        0xF7, 0xF6, 0x85, 0xD2, 0x74, 0x05, 0xBE, 0x3C, 0x00, 0x00, 0x00,
    };
    constexpr std::array<u8, 24> kFpsStepAob = {
        0xC7, 0x44, 0x24, 0x2C, 0x00, 0x00, 0x80, 0x3F, 0xC7, 0x44, 0x24, 0x30,
        0x00, 0x00, 0x00, 0x00, 0xC7, 0x44, 0x24, 0x34, 0x89, 0x88, 0x08, 0x3D,
    };
    constexpr std::array<u8, 14> kNuGetFpsTailAob = {
        0x48, 0x8B, 0x00, 0x8B, 0x80, 0xD8, 0x00, 0x00, 0x00, 0xC4, 0xE1, 0xFA, 0x2A, 0xC0,
    };
    constexpr u16 kFixedFpsInitAob[] = {
        0x48, 0x8D, 0x05, kAny, kAny, kAny, kAny, 0x8B, 0x00, 0xC4, 0xE1, 0xFA, 0x2A,
        0xC0, 0x48, 0x8D, 0x05, kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x5E, 0x00, 0xC5,
        0xFA, 0x2C, 0xC0, 0x48, 0x8D, 0x0D, kAny, kAny, kAny, kAny, 0x89, 0x01,
    };
    constexpr u16 kParticleAndEngineAob[] = {
        0x83, 0x79, 0x44, 0x01, 0x75, 0x15, 0x48, 0x8D, 0x05, kAny, kAny, kAny, kAny,
        0xC4, 0xE1, 0xFA, 0x2C, 0x00, 0x03, 0x41, 0x3C, 0x89, 0x41, 0x3C, 0xEB, 0x04,
        0xC3, 0x8B, 0x41, 0x3C, 0x8D, 0x50, 0x01, 0x89, 0x51, 0x3C, 0x48, 0x8D, 0x0D,
        kAny, kAny, kAny, kAny, 0x0F, 0xAF, 0x01, 0x48, 0x8D, 0x0D, kAny, kAny, kAny,
        kAny, 0x48, 0x8B, 0x09, 0x0F, 0xB6, 0x89, 0x02, 0x09, 0x00, 0x00,
    };
    constexpr u16 kGetFrameStepAob[] = {
        0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x48, 0x89, 0xE5,
        0x48, 0x8B, 0x07, 0xFF, 0x90, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x05, kAny, kAny,
        kAny, kAny, 0xC5, 0xFA, 0x59, 0x80, 0x28, 0x01, 0x00, 0x00, 0x5D, 0xC3,
    };
    constexpr u16 kIsSlowMoAob[] = {
        0x48, 0x8B, 0x3F, 0x48, 0x8B, 0x07, 0xFF, 0x50, 0x20, 0x48, 0x8B, 0x78, 0x18,
        0xE8, kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x10, 0x0D, kAny, kAny, kAny, kAny,
        0xC5, 0xF8, 0x2E, 0xC8, 0x0F, 0x97, 0xC0, 0x0F, 0xB6, 0xC0, 0x5D, 0xC3,
    };
    constexpr u16 kSoundDivisorInitAob[] = {
        0x48, 0x8D, 0x05, kAny, kAny, kAny, kAny, 0x8B, 0x00, 0xC4, 0xE1, 0xFA, 0x2A,
        0xC0, 0xC5, 0xFA, 0x5E, 0x05, kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x11, 0x05,
        kAny, kAny, kAny, kAny, 0x48, 0x83, 0xC4, 0x08, 0x5B, 0x41, 0x5E, 0xC3,
    };
    constexpr u16 kProjCaveAob[] = {
        0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xC3, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x2E, 0x0F, 0x1F, 0x84,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
        0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xEC, 0xB8, 0x00, 0x00, 0x00,
    };
    constexpr u16 kProjLinearAob[] = {
        0x48, 0x8D, 0xB3, 0x08, 0x01, 0x00, 0x00, 0xC5, 0xFA, 0x10, 0x83, 0xD0, 0x0A, 0x00, 0x00,
        0x48, 0x8D, 0x7D, 0xB0, 0xE8, kAny, kAny, kAny, kAny, 0x8B, 0x45, 0xB8, 0x89, 0x45, 0xC8,
    };
    constexpr u16 kProjFallbackStepAob[] = {
        0x48, 0x8B, 0xBB, 0xA0, 0x0A, 0x00, 0x00, 0x48, 0x85, 0xFF, 0x74, 0x07,
        0xE8, kAny, kAny, kAny, kAny, 0xEB, 0x08, 0xC5, 0xFA, 0x10, 0x05, kAny,
        kAny, kAny, kAny, 0xC5, 0xFA, 0x11, 0x85, 0x28, 0xFF, 0xFF, 0xFF,
    };
    constexpr u16 kProjGetStepAob[] = {
        0x48, 0x8B, 0xBF, 0xA0, 0x0A, 0x00, 0x00, 0x48, 0x85, 0xFF, 0x74, 0x05, 0xE9,
        kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x10, 0x05, kAny, kAny, kAny, kAny, 0xC3,
    };
    constexpr u16 kTimelineFwdAob[] = {
        0x03, 0x83, 0xF0, 0x4C, 0x00, 0x00, 0x89, 0x83, 0xE8, 0x4C, 0x00, 0x00, 0x48, 0x8B, 0xBB,
        0x80, 0x4C, 0x00, 0x00, 0x48, 0x85, 0xFF, 0x74, 0x0B, 0x48, 0x8B, 0x07, 0xFF, 0x90, 0xB0,
        0x00, 0x00, 0x00, 0xEB, 0x08, 0xC5, 0xFA, 0x10, 0x05, kAny, kAny, kAny, kAny,
    };
    constexpr u16 kTimelineRevAob[] = {
        0x2B, 0x83, 0xF0, 0x4C, 0x00, 0x00, 0x89, 0x83, 0xE8, 0x4C, 0x00, 0x00, 0x48, 0x8B, 0xBB,
        0x80, 0x4C, 0x00, 0x00, 0x48, 0x85, 0xFF, 0x74, 0x0B, 0x48, 0x8B, 0x07, 0xFF, 0x90, 0xB0,
        0x00, 0x00, 0x00, 0xEB, 0x08, 0xC5, 0xFA, 0x10, 0x05, kAny, kAny, kAny, kAny,
    };

    g_fps_ctor_byte = nullptr;
    g_fps_setter_entry = nullptr;
    g_fps_step_float = nullptr;
    g_nu_system_singleton = nullptr;
    g_engine_singleton = nullptr;
    g_fixed_fps_float = nullptr;
    g_particle_fps_float = nullptr;
    g_frame_step_scale_float = nullptr;
    g_sound_div_const_float = nullptr;
    g_sound_divisor_bss = nullptr;
    g_cached_centiframe_steps.clear();

    if (u8* ctor_hit = FindPatternUnique(base, module_size, kFpsCtorAob)) {
        g_fps_ctor_byte = ctor_hit + 15;
    }
    if (u8* setter_hit = FindPatternUnique(base, module_size, kFpsSetterAob)) {
        g_fps_setter_entry = setter_hit;
    }
    if (u8* step_hit = FindPatternUnique(base, module_size, kFpsStepAob)) {
        g_fps_step_float = step_hit + 20;
    }
    for (u8* tail_hit : FindPatternAll(base, module_size, kNuGetFpsTailAob)) {
        if (tail_hit >= base + 7 && tail_hit[-7] == 0x48 && tail_hit[-6] == 0x8D &&
            tail_hit[-5] == 0x05) {
            g_nu_system_singleton = reinterpret_cast<u8**>(ResolveRipTarget(tail_hit - 4));
            break;
        }
    }

    if (u8* part_hit = FindPatternMaskedUnique(base, module_size, kParticleAndEngineAob)) {
        g_particle_fps_float = reinterpret_cast<float*>(ResolveRipTarget(part_hit + 9));
        g_engine_singleton = reinterpret_cast<u8**>(ResolveRipTarget(part_hit + 49));
    }

    if (u8* snd_hit = FindPatternMaskedUnique(base, module_size, kSoundDivisorInitAob)) {
        g_sound_div_const_float = reinterpret_cast<float*>(ResolveRipTarget(snd_hit + 18));
        g_sound_divisor_bss = reinterpret_cast<float*>(ResolveRipTarget(snd_hit + 26));
    }

    u8* get_frame_step_fn = nullptr;
    float* perm_30_float = nullptr;
    if (u8* gfs_hit = FindPatternMaskedUnique(base, module_size, kGetFrameStepAob)) {
        u8* battle_speed_addr = ResolveRipTarget(gfs_hit + 26) + 0x128;
        g_frame_step_scale_float = reinterpret_cast<float*>(gfs_hit + 2);
        perm_30_float = reinterpret_cast<float*>(gfs_hit + 6);
        get_frame_step_fn = gfs_hit + 10;

        constexpr std::array<u8, 2> kNop2 = {0x66, 0x90};
        WriteProtectedMemory(gfs_hit, kNop2.data(), kNop2.size());
        WriteValue<float>(g_frame_step_scale_float, 1.0f);
        WriteValue<float>(perm_30_float, 30.0f);

        const auto battle_delta = reinterpret_cast<intptr_t>(battle_speed_addr) -
                                  reinterpret_cast<intptr_t>(get_frame_step_fn + 18);
        const auto scale_delta = reinterpret_cast<intptr_t>(g_frame_step_scale_float) -
                                 reinterpret_cast<intptr_t>(get_frame_step_fn + 26);
        if (battle_delta >= INT32_MIN && battle_delta <= INT32_MAX && scale_delta >= INT32_MIN &&
            scale_delta <= INT32_MAX) {
            std::array<u8, 32> gfs_body = {
                0x50, 0x48, 0x8B, 0x07, 0xFF, 0x90, 0xB0, 0x00, 0x00, 0x00, 0xC5,
                0xFA, 0x59, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC5, 0xFA, 0x59, 0x05,
                0x00, 0x00, 0x00, 0x00, 0x58, 0xC3, 0x0F, 0x1F, 0x40, 0x00,
            };
            const s32 disp_battle = static_cast<s32>(battle_delta);
            const s32 disp_scale = static_cast<s32>(scale_delta);
            std::memcpy(gfs_body.data() + 14, &disp_battle, sizeof(s32));
            std::memcpy(gfs_body.data() + 22, &disp_scale, sizeof(s32));
            WriteProtectedMemory(get_frame_step_fn, gfs_body.data(), gfs_body.size());
        }
    }

    size_t preserved_30_sites = 0;
    size_t scaled_tick_sites = 0;
    size_t ui_keyframe_902_sites = 0;
    if (u8* fixed_init = FindPatternMaskedUnique(base, module_size, kFixedFpsInitAob)) {
        u8* centiframes_per_sec_addr = ResolveRipTarget(fixed_init + 3);
        g_fixed_fps_float = reinterpret_cast<float*>(ResolveRipTarget(fixed_init + 17));

        if (perm_30_float && reinterpret_cast<u8*>(g_fixed_fps_float) > base) {
            const size_t code_limit = std::min(
                module_size, static_cast<size_t>(reinterpret_cast<u8*>(g_fixed_fps_float) - base));
            u8* const scan_end = base + code_limit;

            constexpr std::array<u8, 2> kCltdIdiv = {0x99, 0xF7};
            constexpr std::array<u8, 2> kImul = {0x0F, 0xAF};
            constexpr std::array<u8, 3> kVdivXmm1 = {0xC5, 0xF2, 0x5E};
            constexpr std::array<u8, 5> kStoreRbp24 = {0xC5, 0xFA, 0x11, 0x45, 0xDC};
            constexpr std::array<u8, 8> kDivTruncStep = {
                0xC5, 0xFA, 0x5E, 0x00, 0xC5, 0xFA, 0x2C, 0xC0,
            };

            auto is_lea_rip = [](const u8* p) {
                return (p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8D && ((p[2] & 0xC7) == 0x05);
            };

            for (u8* p = base; p + 28 <= scan_end; ++p) {
                if (!is_lea_rip(p) ||
                    ResolveRipTarget(p + 3) != reinterpret_cast<u8*>(g_fixed_fps_float)) {
                    continue;
                }

                u8* p3000 = nullptr;
                u8* const win_begin = (p >= base + 0x30) ? (p - 0x30) : base;
                u8* const win_end = std::min(scan_end - 7, p + 0x30);
                for (u8* q = win_begin; q < win_end; ++q) {
                    if (is_lea_rip(q) && ResolveRipTarget(q + 3) == centiframes_per_sec_addr) {
                        p3000 = q;
                        break;
                    }
                }

                bool keep_authored_30 = false;
                if (p3000 != nullptr) {
                    if (p3000 > p) {
                        keep_authored_30 = true;
                    } else if (ContainsBytes(p + 7, p + 28, kCltdIdiv)) {
                        keep_authored_30 = true;
                    } else if (ContainsBytes(p3000 + 7, p, kImul)) {
                        keep_authored_30 = true;
                    } else if (ContainsBytes(p + 7, p + 12, kVdivXmm1) ||
                               ContainsBytes(p + 7, p + 28, kStoreRbp24)) {
                        keep_authored_30 = true;
                    }
                }

                if (keep_authored_30) {
                    if (WriteRipDisp(p + 3, perm_30_float)) {
                        ++preserved_30_sites;
                    }
                } else {
                    ++scaled_tick_sites;
                    if (p + 24 <= scan_end &&
                        std::memcmp(p + 7, kDivTruncStep.data(), kDivTruncStep.size()) == 0) {
                        if (p[15] == 0x48 && p[16] == 0x8D && p[17] == 0x0D && p[22] == 0x89 &&
                            p[23] == 0x01) {
                            g_cached_centiframe_steps.push_back(
                                reinterpret_cast<s32*>(ResolveRipTarget(p + 18)));
                        } else if (p[15] == 0x89 && p[16] == 0x05) {
                            g_cached_centiframe_steps.push_back(
                                reinterpret_cast<s32*>(ResolveRipTarget(p + 17)));
                        }
                    }
                }
            }

            constexpr std::array<u8, 4> kDisp902 = {0x02, 0x09, 0x00, 0x00};
            constexpr std::array<u8, 4> kFuncPrologue = {0x55, 0x48, 0x89, 0xE5};
            constexpr std::array<u8, 25> kAdvTarget1 = {
                0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x41, 0x89, 0xF6,
                0x48, 0x89, 0xFB, 0x8B, 0x43, 0x6C, 0x89, 0x83, 0xF0, 0x01, 0x00, 0x00,
            };
            constexpr std::array<u8, 13> kAdvTarget2 = {
                0x48, 0x8B, 0xBF, 0x98, 0x02, 0x00, 0x00, 0x48, 0x85, 0xFF, 0x74, 0x05, 0xE9,
            };
            constexpr std::array<u8, 20> kAdvTarget3Head = {
                0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                0x41, 0x54, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x49, 0x89, 0xFE,
            };
            constexpr std::array<u8, 21> kAdvTarget3Tail = {
                0x48, 0x8B, 0x02, 0x48, 0x89, 0x45, 0xD0, 0x49, 0x83, 0xBE, 0xF8,
                0x00, 0x00, 0x00, 0x00, 0x0F, 0x84, 0xD0, 0x02, 0x00, 0x00,
            };
            constexpr std::array<u8, 3> kVcall38Eax = {0xFF, 0x50, 0x38};
            constexpr std::array<u8, 3> kVcall38Ecx = {0xFF, 0x51, 0x38};
            constexpr std::array<u8, 3> kVcall38Edx = {0xFF, 0x52, 0x38};
            constexpr std::array<u8, 2> kAddMem87 = {0x01, 0x87};
            constexpr std::array<u8, 2> kAddMem85 = {0x01, 0x85};
            constexpr std::array<u8, 4> kAddSib27 = {0x42, 0x01, 0x84, 0x27};
            constexpr std::array<u8, 4> kVdivXmm1To0 = {0xC5, 0xFA, 0x5E, 0xC1};
            constexpr std::array<u8, 4> kVaddSib24 = {0x7A, 0x58, 0x84, 0x24};
            constexpr std::array<u8, 6> kIncTick3c = {0x8D, 0x50, 0x01, 0x89, 0x51, 0x3C};
            constexpr std::array<u8, 4> kDivJmp28 = {0xF7, 0xF1, 0xEB, 0x28};
            constexpr std::array<u8, 4> kOff128 = {0x28, 0x01, 0x00, 0x00};
            constexpr std::array<u8, 3> kTruncRet = {0x2C, 0xC0, 0xC3};
            constexpr std::array<u8, 9> kPartDeltaStep = {
                0xC4, 0xE1, 0xFA, 0x2A, 0xC8, 0xC5, 0xFA, 0x5E, 0xC1,
            };
            constexpr std::array<u8, 11> kMsPerTickImul = {
                0x48, 0x69, 0xC9, 0xD3, 0x4D, 0x62, 0x10, 0x48, 0xC1, 0xE9, 0x26,
            };
            constexpr std::array<u8, 9> kFadeStepToFloat = {
                0xC4, 0xE1, 0xFA, 0x2A, 0xC0, 0xC5, 0xFA, 0x10, 0x0D,
            };

            auto is_nop_pad_byte = [](u8 b) {
                switch (b) {
                case 0x90:
                case 0x66:
                case 0x2E:
                case 0x0F:
                case 0x1F:
                case 0x84:
                case 0x80:
                case 0x40:
                case 0x44:
                case 0x00:
                    return true;
                default:
                    return false;
                }
            };

            auto is_advance_target = [&](u8* dest) {
                if (dest < base || dest + 48 > scan_end) {
                    return false;
                }
                if (std::memcmp(dest, kAdvTarget1.data(), kAdvTarget1.size()) == 0 ||
                    std::memcmp(dest, kAdvTarget2.data(), kAdvTarget2.size()) == 0) {
                    return true;
                }
                return std::memcmp(dest, kAdvTarget3Head.data(), kAdvTarget3Head.size()) == 0 &&
                       std::memcmp(dest + 27, kAdvTarget3Tail.data(), kAdvTarget3Tail.size()) == 0;
            };

            enum class Load902Kind : u8 { None, Movzbl, RexMovzbl, RexMovb };

            for (u8* d = base + 4; d + 4 <= scan_end; ++d) {
                if (std::memcmp(d, kDisp902.data(), kDisp902.size()) != 0) {
                    continue;
                }

                u8* ins = nullptr;
                size_t ins_len = 0;
                Load902Kind kind = Load902Kind::None;
                if (d >= base + 4 && d[-4] >= 0x40 && d[-4] <= 0x4F && d[-3] == 0x0F &&
                    d[-2] == 0xB6 && (d[-1] & 0xC0) == 0x80 && (d[-1] & 0x07) != 0x04) {
                    ins = d - 4;
                    ins_len = 8;
                    kind = Load902Kind::RexMovzbl;
                } else if (d >= base + 3 && d[-3] == 0x0F && d[-2] == 0xB6 &&
                           (d[-1] & 0xC0) == 0x80 && (d[-1] & 0x07) != 0x04) {
                    ins = d - 3;
                    ins_len = 7;
                    kind = Load902Kind::Movzbl;
                } else if (d >= base + 3 && d[-3] >= 0x40 && d[-3] <= 0x4F && d[-2] == 0x8A &&
                           (d[-1] & 0xC0) == 0x80 && (d[-1] & 0x07) != 0x04) {
                    ins = d - 3;
                    ins_len = 7;
                    kind = Load902Kind::RexMovb;
                } else {
                    continue;
                }

                u8* fstart = base;
                u8* const back_limit = (ins >= base + 0x2000) ? (ins - 0x2000) : base;
                for (u8* q = ins; q > back_limit; --q) {
                    if (q + 4 <= scan_end &&
                        std::memcmp(q, kFuncPrologue.data(), kFuncPrologue.size()) == 0) {
                        fstart = q;
                        break;
                    }
                    if (q < ins - 8 && q[-1] == 0xC3 &&
                        (q[0] == 0x90 || q[0] == 0x66 || q[0] == 0x0F)) {
                        u8* walk = q;
                        while (walk < ins && is_nop_pad_byte(*walk)) {
                            ++walk;
                        }
                        fstart = walk;
                        break;
                    }
                }

                u8* fend = std::min(scan_end, ins + 0x400);
                u8* const fwd_limit = std::min(scan_end - 4, ins + 0x1000);
                for (u8* q = ins + 7; q < fwd_limit; ++q) {
                    if (std::memcmp(q, kFuncPrologue.data(), kFuncPrologue.size()) == 0) {
                        fend = q;
                        break;
                    }
                }

                bool func_has_3000 = false;
                for (u8* q = fstart; q + 7 <= fend; ++q) {
                    if (is_lea_rip(q) && ResolveRipTarget(q + 3) == centiframes_per_sec_addr) {
                        func_has_3000 = true;
                        break;
                    }
                }
                if (!func_has_3000) {
                    continue;
                }

                u8* const after = ins + ins_len;
                u8* const after_end = std::min(scan_end, after + 30);
                u8* const before_near =
                    std::max(fstart, (ins >= base + 0x38) ? (ins - 0x38) : base);

                bool is_per_tick = false;
                for (u8* q = after; q + 5 <= after_end; ++q) {
                    if (q[0] == 0xE8 || q[0] == 0xE9) {
                        if (is_advance_target(ResolveRipTarget(q + 1))) {
                            is_per_tick = true;
                            break;
                        }
                    }
                }
                if (!is_per_tick) {
                    const bool has_vcall38 = ContainsBytes(after, after_end, kVcall38Eax) ||
                                             ContainsBytes(after, after_end, kVcall38Ecx) ||
                                             ContainsBytes(after, after_end, kVcall38Edx);
                    if (has_vcall38 &&
                        !ContainsBytes(after, std::min(after_end, after + 12), kImul)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(after, std::min(after_end, after + 16), kAddMem87) ||
                               ContainsBytes(after, std::min(after_end, after + 20), kAddMem85) ||
                               ContainsBytes(after, std::min(after_end, after + 18), kAddSib27)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(after, std::min(after_end, after + 12),
                                             kVdivXmm1To0) &&
                               ContainsBytes(after, std::min(after_end, after + 28), kVaddSib24)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(before_near, ins, kIncTick3c)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(after, std::min(after_end, after + 8), kDivJmp28)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(before_near, ins, kOff128) &&
                               ContainsBytes(after, std::min(after_end, after + 20), kTruncRet)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(after, std::min(after_end, after + 20),
                                             kPartDeltaStep)) {
                        is_per_tick = true;
                    } else if (ContainsBytes(after, std::min(after_end, after + 20),
                                             kMsPerTickImul) ||
                               ContainsBytes(after, std::min(after_end, after + 26),
                                             kFadeStepToFloat)) {
                        is_per_tick = true;
                    }
                }

                if (is_per_tick) {
                    continue;
                }

                bool wrote = false;
                if (kind == Load902Kind::Movzbl) {
                    const u8 reg = (ins[2] >> 3) & 0x07;
                    const std::array<u8, 7> patch = {
                        static_cast<u8>(0xB8 + reg), 0x1E, 0x00, 0x00, 0x00, 0x66, 0x90,
                    };
                    wrote = WriteProtectedMemory(ins, patch.data(), patch.size());
                } else if (kind == Load902Kind::RexMovzbl) {
                    const u8 rex = ins[0];
                    const u8 reg = (ins[3] >> 3) & 0x07;
                    if ((rex & 0x04) != 0) {
                        const std::array<u8, 8> patch = {
                            0x41, static_cast<u8>(0xB8 + reg), 0x1E, 0x00, 0x00, 0x00, 0x66, 0x90,
                        };
                        wrote = WriteProtectedMemory(ins, patch.data(), patch.size());
                    } else {
                        const std::array<u8, 8> patch = {
                            static_cast<u8>(0xB8 + reg), 0x1E, 0x00, 0x00, 0x00, 0x0F, 0x1F, 0x00,
                        };
                        wrote = WriteProtectedMemory(ins, patch.data(), patch.size());
                    }
                } else if (kind == Load902Kind::RexMovb) {
                    const u8 rex = ins[0];
                    const u8 reg = (ins[2] >> 3) & 0x07;
                    const u8 new_rex = static_cast<u8>(0x40 | ((rex & 0x04) ? 0x01 : 0x00));
                    const std::array<u8, 7> patch = {
                        new_rex, static_cast<u8>(0xB0 + reg), 0x1E, 0x0F, 0x1F, 0x40, 0x00,
                    };
                    wrote = WriteProtectedMemory(ins, patch.data(), patch.size());
                }

                if (wrote) {
                    ++ui_keyframe_902_sites;
                }
            }
        }
    }

    bool proj_linear_patched = false;
    bool anm_clump_patched = false;
    bool timer_778_patched = false;
    size_t timeline_runners_patched = 0;
    size_t sound_ownerless_patched = 0;
    if (g_frame_step_scale_float && get_frame_step_fn) {
        constexpr u16 kAnmClumpStepAob[] = {
            0x8B, 0x58, 0x20, 0x66, 0x85, 0xDB, 0x74, 0x55, 0x48, 0x8D, 0x0D, kAny,
            kAny, kAny, kAny, 0x8B, 0x09, 0x41, 0xBF, 0x89, 0x88, 0x88, 0x88, 0x4C,
            0x0F, 0xAF, 0xF9, 0x49, 0xC1, 0xEF, 0x25, 0x45, 0x31, 0xE4,
        };
        if (u8* clump_hit = FindPatternMaskedUnique(base, module_size, kAnmClumpStepAob)) {
            u8* site = clump_hit + 8;
            const auto scale_delta = reinterpret_cast<intptr_t>(g_frame_step_scale_float) -
                                     reinterpret_cast<intptr_t>(site + 17);
            if (scale_delta >= INT32_MIN && scale_delta <= INT32_MAX) {
                std::array<u8, 23> repl = {
                    0xB9, 0x32, 0x00, 0x00, 0x00, 0xC5, 0xFA, 0x2A, 0xC1, 0xC5, 0xFA, 0x59,
                    0x05, 0x00, 0x00, 0x00, 0x00, 0xC4, 0x61, 0x7A, 0x2C, 0xF8, 0x90,
                };
                const s32 disp_scale = static_cast<s32>(scale_delta);
                std::memcpy(repl.data() + 13, &disp_scale, sizeof(s32));
                if (WriteProtectedMemory(site, repl.data(), repl.size())) {
                    anm_clump_patched = true;
                }
            }
        }

        if (g_sound_div_const_float) {
            constexpr u16 kBattleTimer778Aob[] = {
                0xC4, 0xC1, 0x7A, 0x10, 0x8E, 0x78, 0x07, 0x00, 0x00, 0xC5, 0xF8, 0x57,
                0xC0, 0xC5, 0xF8, 0x2E, 0xC8, 0x76, 0x3E, 0x48, 0x8D, 0x05, kAny, kAny,
                kAny, kAny, 0x8B, 0x00, 0xB9, 0x89, 0x88, 0x88, 0x88, 0x48, 0x0F, 0xAF,
                0xC8, 0x48, 0xC1, 0xE9, 0x24, 0xC5, 0xFA, 0x2A, 0xD1,
            };
            if (u8* t778_hit = FindPatternMaskedUnique(base, module_size, kBattleTimer778Aob)) {
                u8* site = t778_hit + 19;
                const auto step_delta = reinterpret_cast<intptr_t>(g_sound_div_const_float) -
                                        reinterpret_cast<intptr_t>(site + 8);
                if (step_delta >= INT32_MIN && step_delta <= INT32_MAX) {
                    std::array<u8, 26> repl = {
                        0xC5, 0xFA, 0x10, 0x15, 0x00, 0x00, 0x00, 0x00, 0x66,
                        0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66,
                        0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
                    };
                    const s32 disp_step = static_cast<s32>(step_delta);
                    std::memcpy(repl.data() + 4, &disp_step, sizeof(s32));
                    if (WriteProtectedMemory(site, repl.data(), repl.size())) {
                        timer_778_patched = true;
                    }
                }
            }
        }
        if (u8* slowmo_hit = FindPatternMaskedUnique(base, module_size, kIsSlowMoAob)) {
            WriteRipDisp(slowmo_hit + 22, g_frame_step_scale_float);
        }

        if (u8* proj_fb_hit = FindPatternMaskedUnique(base, module_size, kProjFallbackStepAob)) {
            WriteRipDisp(proj_fb_hit + 23, g_frame_step_scale_float);
        }

        u8* proj_get_hit = FindPatternMaskedUnique(base, module_size, kProjGetStepAob);
        if (proj_get_hit) {
            WriteRipDisp(proj_get_hit + 21, g_frame_step_scale_float);
        }

        u8* proj_lin_hit = FindPatternMaskedUnique(base, module_size, kProjLinearAob);
        if (proj_lin_hit && proj_get_hit && proj_lin_hit >= base + 0x73) {
            u8* cave = proj_lin_hit - 0x73;
            bool cave_verified = true;
            for (size_t i = 0; i < std::size(kProjCaveAob); ++i) {
                if (cave[i] != static_cast<u8>(kProjCaveAob[i])) {
                    cave_verified = false;
                    break;
                }
            }

            const auto get_step_delta =
                reinterpret_cast<intptr_t>(proj_get_hit) - reinterpret_cast<intptr_t>(cave + 9);
            const auto call_cave_delta =
                reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(proj_lin_hit + 12);
            if (cave_verified && get_step_delta >= INT32_MIN && get_step_delta <= INT32_MAX &&
                call_cave_delta >= INT32_MIN && call_cave_delta <= INT32_MAX) {
                std::array<u8, 15> cave_part1 = {
                    0x56, 0x48, 0x89, 0xDF, 0xE8, 0x00, 0x00, 0x00,
                    0x00, 0x5E, 0xEB, 0x04, 0x0F, 0x1F, 0x00,
                };
                constexpr std::array<u8, 15> cave_part2 = {
                    0xC5, 0xFA, 0x59, 0x83, 0xD0, 0x0A, 0x00, 0x00,
                    0xC3, 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00,
                };
                std::array<u8, 8> lin_call = {
                    0xE8, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x1F, 0x00,
                };

                const s32 disp_get_step = static_cast<s32>(get_step_delta);
                const s32 disp_cave = static_cast<s32>(call_cave_delta);
                std::memcpy(cave_part1.data() + 5, &disp_get_step, sizeof(s32));
                std::memcpy(lin_call.data() + 1, &disp_cave, sizeof(s32));

                if (WriteProtectedMemory(cave, cave_part1.data(), cave_part1.size()) &&
                    WriteProtectedMemory(cave + 16, cave_part2.data(), cave_part2.size()) &&
                    WriteProtectedMemory(proj_lin_hit + 7, lin_call.data(), lin_call.size())) {
                    proj_linear_patched = true;
                }
            }
        }

        auto patch_timeline_runner = [&](u8* tl_hit) {
            const auto gfs_delta = reinterpret_cast<intptr_t>(get_frame_step_fn) -
                                   reinterpret_cast<intptr_t>(tl_hit + 29);
            if (gfs_delta < INT32_MIN || gfs_delta > INT32_MAX) {
                return;
            }
            std::array<u8, 9> call_gfs = {
                0xE8, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x1F, 0x40, 0x00,
            };
            const s32 disp_gfs = static_cast<s32>(gfs_delta);
            std::memcpy(call_gfs.data() + 1, &disp_gfs, sizeof(s32));
            if (WriteProtectedMemory(tl_hit + 24, call_gfs.data(), call_gfs.size()) &&
                WriteRipDisp(tl_hit + 39, g_frame_step_scale_float)) {
                ++timeline_runners_patched;
            }
        };

        for (u8* tl_hit : FindPatternMaskedAll(base, module_size, kTimelineFwdAob)) {
            patch_timeline_runner(tl_hit);
        }
        if (u8* tl_rev_hit = FindPatternMaskedUnique(base, module_size, kTimelineRevAob)) {
            patch_timeline_runner(tl_rev_hit);
        }

        constexpr std::array<u8, 26> kSoundScaleCaveAob = {
            0x48, 0x8B, 0x47, 0x38, 0xC3, 0x66, 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x48, 0x8B, 0x5F, 0x38,
        };
        constexpr u16 kSoundOwnerless1Aob[] = {
            0xC5, 0xFA, 0x59, 0x83, 0x4C, 0x05, 0x00, 0x00, 0xEB, 0x0F, 0x48, 0x8D, 0x05,
            kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x10, 0x80, 0x28, 0x01, 0x00, 0x00,
        };
        constexpr u16 kSoundOwnerless2Aob[] = {
            0xC7, 0x04, 0x98, 0x00, 0x00, 0x80, 0xBF, 0xEB, 0x2D, 0x48, 0x8D, 0x05,
            kAny, kAny, kAny, kAny, 0xC5, 0xFA, 0x10, 0x80, 0x28, 0x01, 0x00, 0x00,
        };

        if (u8* snd_cave_hit = FindPatternUnique(base, module_size, kSoundScaleCaveAob)) {
            u8* snd_cave = snd_cave_hit + 5;
            const auto scale_delta = reinterpret_cast<intptr_t>(g_frame_step_scale_float) -
                                     reinterpret_cast<intptr_t>(snd_cave + 8);
            if (scale_delta >= INT32_MIN && scale_delta <= INT32_MAX) {
                std::array<u8, 11> cave_stub = {
                    0xC5, 0xFA, 0x59, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3, 0x66, 0x90,
                };
                const s32 disp_scale = static_cast<s32>(scale_delta);
                std::memcpy(cave_stub.data() + 4, &disp_scale, sizeof(s32));
                if (WriteProtectedMemory(snd_cave, cave_stub.data(), cave_stub.size())) {
                    auto patch_sound_ownerless = [&](u8* site) {
                        u8* battle_speed = ResolveRipTarget(site + 3) + 0x128;
                        const auto bs_delta = reinterpret_cast<intptr_t>(battle_speed) -
                                              reinterpret_cast<intptr_t>(site + 8);
                        const auto call_delta = reinterpret_cast<intptr_t>(snd_cave) -
                                                reinterpret_cast<intptr_t>(site + 13);
                        if (bs_delta < INT32_MIN || bs_delta > INT32_MAX ||
                            call_delta < INT32_MIN || call_delta > INT32_MAX) {
                            return;
                        }
                        std::array<u8, 15> repl = {
                            0xC5, 0xFA, 0x10, 0x05, 0x00, 0x00, 0x00, 0x00,
                            0xE8, 0x00, 0x00, 0x00, 0x00, 0x66, 0x90,
                        };
                        const s32 disp_bs = static_cast<s32>(bs_delta);
                        const s32 disp_call = static_cast<s32>(call_delta);
                        std::memcpy(repl.data() + 4, &disp_bs, sizeof(s32));
                        std::memcpy(repl.data() + 9, &disp_call, sizeof(s32));
                        if (WriteProtectedMemory(site, repl.data(), repl.size())) {
                            ++sound_ownerless_patched;
                        }
                    };

                    for (u8* hit : FindPatternMaskedAll(base, module_size, kSoundOwnerless1Aob)) {
                        patch_sound_ownerless(hit + 10);
                    }
                    if (u8* hit = FindPatternMaskedUnique(base, module_size, kSoundOwnerless2Aob)) {
                        patch_sound_ownerless(hit + 9);
                    }
                }
            }
        }
    }

    const u32 initial_fps = GetEffectiveFps();
    ApplyLiveFpsStateLocked(initial_fps);
    LOG_INFO(Loader,
             "Configured NU2/asb2 framerate state: {} FPS (ctor={}, setter={}, dt={}, "
             "tick_sites={}, keyframe_30_sites={}, ui_keyframe_sites={}, step_caches={}, "
             "kinematics={}, proj_linear={}, anm_clump={}, timer_778={}, timelines={}, "
             "particles={}, sound={}, sound_ownerless={})",
             initial_fps, g_fps_ctor_byte != nullptr, g_fps_setter_entry != nullptr,
             g_fps_step_float != nullptr, scaled_tick_sites, preserved_30_sites,
             ui_keyframe_902_sites, g_cached_centiframe_steps.size(),
             g_frame_step_scale_float != nullptr, proj_linear_patched, anm_clump_patched,
             timer_778_patched, timeline_runners_patched, g_particle_fps_float != nullptr,
             g_sound_divisor_bss != nullptr, sound_ownerless_patched);

    // 3. True Engine-Native 3D Render & Display Resolution Scaling
    const u16 target_w = static_cast<u16>(g_settings.render_width);
    const u16 target_h = static_cast<u16>(g_settings.render_height);
    if (target_w != 1920 || target_h != 1080) {
        constexpr std::array<u8, 19> kResWhitelistAob = {
            0xBB, 0x00, 0x00, 0x00, 0x80, 0x83, 0xF8, 0x05, 0x72, 0xD8,
            0xE9, 0xB4, 0x05, 0x00, 0x00, 0x41, 0x8B, 0x47, 0x0C,
        };
        constexpr std::array<u8, 24> kResDispAob = {
            0x83, 0xFB, 0x03, 0x0F, 0x85, 0xE6, 0x00, 0x00, 0x00, 0x66, 0x41, 0xBA,
            0x38, 0x04, 0x66, 0x41, 0xB8, 0x80, 0x07, 0xE9, 0xD7, 0x00, 0x00, 0x00,
        };
        constexpr std::array<u8, 31> kRes3dAob = {
            0x41, 0x83, 0xF9, 0x03, 0x0F, 0x85, 0xA7, 0x01, 0x00, 0x00, 0x41,
            0xC7, 0x86, 0x54, 0x04, 0x00, 0x00, 0x80, 0x07, 0x38, 0x04, 0x66,
            0x41, 0xBA, 0x38, 0x04, 0x66, 0x41, 0xBB, 0x80, 0x07,
        };
        constexpr std::array<u8, 20> kResHeightOvrAob = {
            0x66, 0x41, 0xC7, 0x86, 0x56, 0x04, 0x00, 0x00, 0x38, 0x04,
            0x66, 0x41, 0xBA, 0x38, 0x04, 0xE9, 0xB0, 0xFE, 0xFF, 0xFF,
        };
        constexpr std::array<u8, 24> kResTableAob = {
            0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x80, 0x07, 0x00, 0x00, 0x38, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };

        u8* wl_site = FindPatternUnique(base, module_size, kResWhitelistAob);
        u8* disp_site = FindPatternUnique(base, module_size, kResDispAob);
        u8* r3d_site = FindPatternUnique(base, module_size, kRes3dAob);
        if (wl_site && disp_site && r3d_site) {
            constexpr std::array<u8, 5> kNop5 = {0x0F, 0x1F, 0x44, 0x00, 0x00};
            WriteProtectedMemory(wl_site + 10, kNop5.data(), kNop5.size());

            WriteValue<u16>(disp_site + 12, target_h);
            WriteValue<u16>(disp_site + 17, target_w);

            WriteValue<u16>(r3d_site + 17, target_w);
            WriteValue<u16>(r3d_site + 19, target_h);
            WriteValue<u16>(r3d_site + 24, target_h);
            WriteValue<u16>(r3d_site + 29, target_w);

            if (u8* hovr_site = FindPatternUnique(base, module_size, kResHeightOvrAob)) {
                WriteValue<u16>(hovr_site + 8, target_h);
                WriteValue<u16>(hovr_site + 13, target_h);
            }
            if (u8* tbl_site = FindPatternUnique(base, module_size, kResTableAob)) {
                WriteValue<u32>(tbl_site + 12, static_cast<u32>(target_w));
                WriteValue<u32>(tbl_site + 16, static_cast<u32>(target_h));
            }
            LOG_INFO(Loader, "Applied native NU2 internal render resolution patch: {}x{}", target_w,
                     target_h);
        }
    }

    // 4. True Engine-Native 3D Camera Aspect Ratio (21:9, 16:10, 4:3)
    u32 aspect_num = 16;
    u32 aspect_den = 9;
    if (g_settings.aspect_ratio == "21:9" || g_settings.aspect_ratio == "21:9 Ultrawide") {
        aspect_num = 21;
        aspect_den = 9;
    } else if (g_settings.aspect_ratio == "16:10") {
        aspect_num = 16;
        aspect_den = 10;
    } else if (g_settings.aspect_ratio == "4:3") {
        aspect_num = 4;
        aspect_den = 3;
    }

    if (aspect_num != 16 || aspect_den != 9) {
        constexpr std::array<u8, 24> kAspectIntAob = {
            0x41, 0xF6, 0x86, 0x34, 0x04, 0x00, 0x00, 0x02, 0x74, 0x0E, 0xBE, 0x10,
            0x00, 0x00, 0x00, 0xBA, 0x09, 0x00, 0x00, 0x00, 0x31, 0xC9, 0xEB, 0x1E,
        };
        constexpr std::array<u8, 20> kAspectFloatAob = {
            0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00,
            0x00, 0x3F, 0x39, 0x8E, 0xE3, 0x3F, 0x00, 0x00, 0x80, 0x3E,
        };

        const float aspect_val = static_cast<float>(aspect_num) / static_cast<float>(aspect_den);
        size_t int_patched = 0;
        for (u8* hit : FindPatternAll(base, module_size, kAspectIntAob)) {
            if (WriteValue<u32>(hit + 11, aspect_num) && WriteValue<u32>(hit + 16, aspect_den)) {
                ++int_patched;
            }
        }
        size_t float_patched = 0;
        for (u8* hit : FindPatternAll(base, module_size, kAspectFloatAob)) {
            if (WriteValue<float>(hit + 12, aspect_val)) {
                ++float_patched;
            }
        }
        LOG_INFO(Loader, "Applied native NU2 camera aspect ratio {}:{} ({:.4f}) [int={}, proj={}]",
                 aspect_num, aspect_den, aspect_val, int_patched, float_patched);
    }
}

} // namespace JoJoPatches
