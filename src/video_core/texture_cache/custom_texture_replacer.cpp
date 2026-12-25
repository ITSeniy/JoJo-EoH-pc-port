// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/texture_cache/custom_texture_replacer.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include <stb_image.h>
#include <stb_image_write.h>

#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "launcher/jojo_launcher.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore::CustomTextures {

namespace {

struct StylePaths {
    std::filesystem::path playstation;
    std::filesystem::path xbox;
    std::filesystem::path keyboard;
    std::filesystem::path common;
};

struct CacheKey {
    std::string path;
    vk::Format format{};
    u32 width = 0;
    u32 height = 0;
    u32 mips = 0;

    bool operator==(const CacheKey& o) const noexcept {
        return width == o.width && height == o.height && mips == o.mips && format == o.format &&
               path == o.path;
    }
};

struct CacheKeyHasher {
    size_t operator()(const CacheKey& k) const noexcept {
        size_t h = std::hash<std::string>{}(k.path);
        h ^= static_cast<size_t>(k.format) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= (static_cast<size_t>(k.width) << 16) ^ k.height ^ (k.mips << 28);
        return h;
    }
};

struct ReplacerState {
    std::mutex mutex;
    bool initialized = false;
    bool dump_enabled = false;
    std::filesystem::path dump_dir;
    std::unordered_map<u64, StylePaths> index;
    std::unordered_map<CacheKey, EncodedMipChain, CacheKeyHasher> encoded_cache;
    std::unordered_set<u64> dumped_hashes;
};

ReplacerState& State() {
    static ReplacerState s;
    return s;
}

bool ParseHexHashFilename(const std::filesystem::path& file, u64& out_hash) {
    if (file.extension() != ".png" && file.extension() != ".PNG") {
        return false;
    }
    const std::string stem = file.stem().string();
    if (stem.size() < 16) {
        return false;
    }
    u64 value = 0;
    const auto [ptr, ec] = std::from_chars(stem.data(), stem.data() + 16, value, 16);
    if (ec != std::errc{} || ptr != stem.data() + 16) {
        return false;
    }
    out_hash = value;
    return true;
}

void ScanStyleSubdir(const std::filesystem::path& dir,
                     std::filesystem::path StylePaths::*member,
                     std::unordered_map<u64, StylePaths>& index) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        u64 hash = 0;
        if (ParseHexHashFilename(entry.path(), hash)) {
            index[hash].*member = entry.path();
        }
    }
}

void EnsureInitializedLocked(ReplacerState& st) {
    if (st.initialized) {
        return;
    }
    st.initialized = true;

    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const std::array<std::filesystem::path, 2> roots = {
        std::filesystem::current_path() / "game_data" / "custom_textures",
        user_dir / "custom_textures",
    };

    for (const auto& root : roots) {
        ScanStyleSubdir(root / "Common", &StylePaths::common, st.index);
        ScanStyleSubdir(root / "PlayStation", &StylePaths::playstation, st.index);
        ScanStyleSubdir(root / "Xbox", &StylePaths::xbox, st.index);
        ScanStyleSubdir(root / "Keyboard", &StylePaths::keyboard, st.index);
    }

    std::error_code ec;
    const auto candidate_dump = user_dir / "custom_textures" / "dump";
    if (std::filesystem::is_directory(candidate_dump, ec)) {
        st.dump_enabled = true;
        st.dump_dir = candidate_dump;
    }

    if (!st.index.empty()) {
        LOG_INFO(Render_Vulkan, "Loaded {} custom button/UI texture hashes.", st.index.size());
    }
}

std::vector<u8> ResizeRgbaBilinear(const u8* src, u32 src_w, u32 src_h, u32 dst_w, u32 dst_h) {
    std::vector<u8> dst(static_cast<size_t>(dst_w) * dst_h * 4);
    if (src_w == dst_w && src_h == dst_h) {
        std::memcpy(dst.data(), src, dst.size());
        return dst;
    }
    for (u32 y = 0; y < dst_h; ++y) {
        const float fy = ((static_cast<float>(y) + 0.5f) * static_cast<float>(src_h) /
                          static_cast<float>(dst_h)) -
                         0.5f;
        const int y0 = std::clamp(static_cast<int>(fy), 0, static_cast<int>(src_h) - 1);
        const int y1 = std::clamp(y0 + 1, 0, static_cast<int>(src_h) - 1);
        const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);

        for (u32 x = 0; x < dst_w; ++x) {
            const float fx = ((static_cast<float>(x) + 0.5f) * static_cast<float>(src_w) /
                              static_cast<float>(dst_w)) -
                             0.5f;
            const int x0 = std::clamp(static_cast<int>(fx), 0, static_cast<int>(src_w) - 1);
            const int x1 = std::clamp(x0 + 1, 0, static_cast<int>(src_w) - 1);
            const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

            const u8* p00 = src + (static_cast<size_t>(y0) * src_w + x0) * 4;
            const u8* p10 = src + (static_cast<size_t>(y0) * src_w + x1) * 4;
            const u8* p01 = src + (static_cast<size_t>(y1) * src_w + x0) * 4;
            const u8* p11 = src + (static_cast<size_t>(y1) * src_w + x1) * 4;

            u8* out = dst.data() + (static_cast<size_t>(y) * dst_w + x) * 4;
            for (int c = 0; c < 4; ++c) {
                const float top = p00[c] * (1.0f - wx) + p10[c] * wx;
                const float bot = p01[c] * (1.0f - wx) + p11[c] * wx;
                out[c] = static_cast<u8>(std::clamp(top * (1.0f - wy) + bot * wy + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    return dst;
}

u16 PackRgb565(u8 r, u8 g, u8 b) noexcept {
    return static_cast<u16>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

void EncodeBc1ColorBlock(const u8 block_rgba[16][4], u8 out_bytes[8]) noexcept {
    u8 min_r = 255, min_g = 255, min_b = 255;
    u8 max_r = 0, max_g = 0, max_b = 0;
    for (int i = 0; i < 16; ++i) {
        min_r = std::min(min_r, block_rgba[i][0]);
        min_g = std::min(min_g, block_rgba[i][1]);
        min_b = std::min(min_b, block_rgba[i][2]);
        max_r = std::max(max_r, block_rgba[i][0]);
        max_g = std::max(max_g, block_rgba[i][1]);
        max_b = std::max(max_b, block_rgba[i][2]);
    }

    u16 c0 = PackRgb565(max_r, max_g, max_b);
    u16 c1 = PackRgb565(min_r, min_g, min_b);
    if (c0 < c1) {
        std::swap(c0, c1);
        std::swap(max_r, min_r);
        std::swap(max_g, min_g);
        std::swap(max_b, min_b);
    }

    u8 pal[4][3]{};
    pal[0][0] = max_r;
    pal[0][1] = max_g;
    pal[0][2] = max_b;
    pal[1][0] = min_r;
    pal[1][1] = min_g;
    pal[1][2] = min_b;
    if (c0 > c1) {
        for (int c = 0; c < 3; ++c) {
            pal[2][c] = static_cast<u8>((2 * pal[0][c] + pal[1][c] + 1) / 3);
            pal[3][c] = static_cast<u8>((pal[0][c] + 2 * pal[1][c] + 1) / 3);
        }
    } else {
        for (int c = 0; c < 3; ++c) {
            pal[2][c] = static_cast<u8>((pal[0][c] + pal[1][c]) / 2);
            pal[3][c] = 0;
        }
    }

    const int max_idx = (c0 > c1) ? 4 : 3;
    u32 indices = 0;
    for (int i = 0; i < 16; ++i) {
        int best_idx = 0;
        int best_dist = 0x7fffffff;
        for (int p = 0; p < max_idx; ++p) {
            const int dr = static_cast<int>(block_rgba[i][0]) - pal[p][0];
            const int dg = static_cast<int>(block_rgba[i][1]) - pal[p][1];
            const int db = static_cast<int>(block_rgba[i][2]) - pal[p][2];
            const int dist = dr * dr + dg * dg + db * db;
            if (dist < best_dist) {
                best_dist = dist;
                best_idx = p;
            }
        }
        indices |= (static_cast<u32>(best_idx) << (i * 2));
    }

    out_bytes[0] = static_cast<u8>(c0 & 0xFF);
    out_bytes[1] = static_cast<u8>(c0 >> 8);
    out_bytes[2] = static_cast<u8>(c1 & 0xFF);
    out_bytes[3] = static_cast<u8>(c1 >> 8);
    std::memcpy(out_bytes + 4, &indices, 4);
}

void EncodeBc3AlphaBlock(const u8 block_rgba[16][4], u8 out_bytes[8]) noexcept {
    u8 min_a = 255;
    u8 max_a = 0;
    for (int i = 0; i < 16; ++i) {
        min_a = std::min(min_a, block_rgba[i][3]);
        max_a = std::max(max_a, block_rgba[i][3]);
    }
    out_bytes[0] = max_a;
    out_bytes[1] = min_a;

    u8 pal[8]{};
    pal[0] = max_a;
    pal[1] = min_a;
    if (max_a > min_a) {
        for (int i = 1; i <= 6; ++i) {
            pal[i + 1] = static_cast<u8>(((7 - i) * max_a + i * min_a + 3) / 7);
        }
    } else {
        for (int i = 2; i < 8; ++i) {
            pal[i] = max_a;
        }
    }

    u64 bits = 0;
    for (int i = 0; i < 16; ++i) {
        int best_idx = 0;
        int best_diff = 256;
        const int a = block_rgba[i][3];
        for (int p = 0; p < 8; ++p) {
            const int diff = std::abs(a - static_cast<int>(pal[p]));
            if (diff < best_diff) {
                best_diff = diff;
                best_idx = p;
            }
        }
        bits |= (static_cast<u64>(best_idx & 0x7) << (i * 3));
    }
    for (int b = 0; b < 6; ++b) {
        out_bytes[2 + b] = static_cast<u8>((bits >> (b * 8)) & 0xFF);
    }
}

void AppendEncodedMip(const std::vector<u8>& rgba, u32 w, u32 h, vk::Format format,
                      std::vector<u8>& out_buf) {
    const bool is_bgra =
        (format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb);
    const bool is_bc3 =
        (format == vk::Format::eBc3UnormBlock || format == vk::Format::eBc3SrgbBlock);
    const bool is_bc1 =
        (format == vk::Format::eBc1RgbUnormBlock || format == vk::Format::eBc1RgbSrgbBlock ||
         format == vk::Format::eBc1RgbaUnormBlock || format == vk::Format::eBc1RgbaSrgbBlock);

    if (!is_bc1 && !is_bc3) {
        const size_t start = out_buf.size();
        out_buf.resize(start + rgba.size());
        if (!is_bgra) {
            std::memcpy(out_buf.data() + start, rgba.data(), rgba.size());
        } else {
            for (size_t i = 0; i < rgba.size(); i += 4) {
                out_buf[start + i + 0] = rgba[i + 2];
                out_buf[start + i + 1] = rgba[i + 1];
                out_buf[start + i + 2] = rgba[i + 0];
                out_buf[start + i + 3] = rgba[i + 3];
            }
        }
        return;
    }

    const u32 blocks_x = Common::DivCeil(w, 4u);
    const u32 blocks_y = Common::DivCeil(h, 4u);
    const size_t block_bytes = is_bc3 ? 16 : 8;
    const size_t start = out_buf.size();
    out_buf.resize(start + static_cast<size_t>(blocks_x) * blocks_y * block_bytes);
    u8* dst = out_buf.data() + start;

    for (u32 by = 0; by < blocks_y; ++by) {
        for (u32 bx = 0; bx < blocks_x; ++bx) {
            u8 block[16][4]{};
            for (u32 py = 0; py < 4; ++py) {
                const u32 sy = std::min(by * 4 + py, h - 1);
                for (u32 px = 0; px < 4; ++px) {
                    const u32 sx = std::min(bx * 4 + px, w - 1);
                    std::memcpy(block[py * 4 + px],
                                rgba.data() + (static_cast<size_t>(sy) * w + sx) * 4, 4);
                }
            }
            if (is_bc3) {
                EncodeBc3AlphaBlock(block, dst);
                EncodeBc1ColorBlock(block, dst + 8);
                dst += 16;
            } else {
                EncodeBc1ColorBlock(block, dst);
                dst += 8;
            }
        }
    }
}

} // namespace

bool IsFormatReplaceable(vk::Format format) noexcept {
    switch (format) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eBc1RgbUnormBlock:
    case vk::Format::eBc1RgbSrgbBlock:
    case vk::Format::eBc1RgbaUnormBlock:
    case vk::Format::eBc1RgbaSrgbBlock:
    case vk::Format::eBc3UnormBlock:
    case vk::Format::eBc3SrgbBlock:
        return true;
    default:
        return false;
    }
}

bool HasAnyReplacement(u64 guest_hash) {
    auto& st = State();
    std::lock_guard lock(st.mutex);
    EnsureInitializedLocked(st);
    return st.index.contains(guest_hash);
}

bool BuildReplacementUpload(const Image& image, u64 guest_hash,
                            std::span<const vk::BufferImageCopy> base_copies,
                            EncodedMipChain& out_chain) {
    if (base_copies.empty() || !IsFormatReplaceable(image.info.pixel_format)) {
        return false;
    }

    std::filesystem::path chosen;
    {
        auto& st = State();
        std::lock_guard lock(st.mutex);
        EnsureInitializedLocked(st);
        const auto it = st.index.find(guest_hash);
        if (it == st.index.end()) {
            return false;
        }
        const std::string style = JoJoLauncher::GetActivePromptStyle();
        if (style == "Keyboard" && !it->second.keyboard.empty()) {
            chosen = it->second.keyboard;
        } else if (style == "Xbox" && !it->second.xbox.empty()) {
            chosen = it->second.xbox;
        } else if (style == "PlayStation" && !it->second.playstation.empty()) {
            chosen = it->second.playstation;
        } else if (!it->second.common.empty()) {
            chosen = it->second.common;
        }
        if (chosen.empty()) {
            return false;
        }

        const CacheKey key{
            .path = chosen.string(),
            .format = image.info.pixel_format,
            .width = base_copies[0].imageExtent.width,
            .height = base_copies[0].imageExtent.height,
            .mips = static_cast<u32>(base_copies.size()),
        };
        if (auto cached = st.encoded_cache.find(key); cached != st.encoded_cache.end()) {
            out_chain = cached->second;
            return true;
        }
    }

    std::ifstream file(chosen, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return false;
    }
    const std::streamsize file_size = file.tellg();
    if (file_size <= 0 || file_size > 64 * 1024 * 1024) {
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::vector<u8> file_bytes(static_cast<size_t>(file_size));
    if (!file.read(reinterpret_cast<char*>(file_bytes.data()), file_size)) {
        return false;
    }

    int img_w = 0;
    int img_h = 0;
    int comp = 0;
    stbi_uc* pixels = stbi_load_from_memory(file_bytes.data(), static_cast<int>(file_bytes.size()),
                                            &img_w, &img_h, &comp, 4);
    if (!pixels || img_w <= 0 || img_h <= 0) {
        if (pixels) {
            stbi_image_free(pixels);
        }
        return false;
    }

    EncodedMipChain chain;
    chain.copies.reserve(base_copies.size());

    for (size_t m = 0; m < base_copies.size(); ++m) {
        const u32 mw = std::max(1u, base_copies[m].imageExtent.width);
        const u32 mh = std::max(1u, base_copies[m].imageExtent.height);
        auto resized = ResizeRgbaBilinear(pixels, static_cast<u32>(img_w), static_cast<u32>(img_h),
                                          mw, mh);

        const size_t aligned_off = (chain.bytes.size() + 15u) & ~size_t{15u};
        chain.bytes.resize(aligned_off, 0);

        vk::BufferImageCopy copy = base_copies[m];
        copy.bufferOffset = aligned_off;
        copy.bufferRowLength = 0;
        copy.bufferImageHeight = 0;
        chain.copies.push_back(copy);

        AppendEncodedMip(resized, mw, mh, image.info.pixel_format, chain.bytes);
    }
    stbi_image_free(pixels);

    {
        auto& st = State();
        std::lock_guard lock(st.mutex);
        const CacheKey key{
            .path = chosen.string(),
            .format = image.info.pixel_format,
            .width = base_copies[0].imageExtent.width,
            .height = base_copies[0].imageExtent.height,
            .mips = static_cast<u32>(base_copies.size()),
        };
        st.encoded_cache[key] = chain;
    }

    out_chain = std::move(chain);
    return true;
}

void MaybeDumpUiTexture(const Image& image, u64 guest_hash) {
    auto& st = State();
    std::filesystem::path dump_dir;
    {
        std::lock_guard lock(st.mutex);
        EnsureInitializedLocked(st);
        if (!st.dump_enabled || st.dumped_hashes.contains(guest_hash)) {
            return;
        }
        st.dumped_hashes.insert(guest_hash);
        dump_dir = st.dump_dir;
    }

    const u32 w = image.info.size.width;
    const u32 h = image.info.size.height;
    if (w < 16 || h < 16 || w > 2048 || h > 2048) {
        return;
    }

    std::ofstream manifest(dump_dir / "manifest.txt", std::ios::app);
    if (manifest) {
        manifest << fmt::format("{:016X} {}x{} fmt={} tiled={}\n", guest_hash, w, h,
                                static_cast<u32>(image.info.pixel_format),
                                image.info.props.is_tiled ? 1 : 0);
    }

    if (!image.info.props.is_tiled &&
        (image.info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
         image.info.pixel_format == vk::Format::eR8G8B8A8Srgb ||
         image.info.pixel_format == vk::Format::eB8G8R8A8Unorm ||
         image.info.pixel_format == vk::Format::eB8G8R8A8Srgb)) {
        const size_t expected = static_cast<size_t>(w) * h * 4;
        if (image.info.guest_size >= expected && image.info.guest_address != 0) {
            const auto* src = reinterpret_cast<const u8*>(image.info.guest_address);
            std::vector<u8> rgba(src, src + expected);
            if (image.info.pixel_format == vk::Format::eB8G8R8A8Unorm ||
                image.info.pixel_format == vk::Format::eB8G8R8A8Srgb) {
                for (size_t i = 0; i < rgba.size(); i += 4) {
                    std::swap(rgba[i], rgba[i + 2]);
                }
            }
            const auto out_file = dump_dir / fmt::format("{:016X}.png", guest_hash);
            std::ofstream png_stream(out_file, std::ios::binary);
            if (png_stream.is_open()) {
                stbi_write_png_to_func(
                    [](void* context, void* data, int size) {
                        static_cast<std::ofstream*>(context)->write(static_cast<const char*>(data),
                                                                    size);
                    },
                    &png_stream, static_cast<int>(w), static_cast<int>(h), 4, rgba.data(),
                    static_cast<int>(w * 4));
            }
        }
    }
}

} // namespace VideoCore::CustomTextures
