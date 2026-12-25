// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace VideoCore {

struct Image;

namespace CustomTextures {

struct EncodedMipChain {
    std::vector<u8> bytes;
    std::vector<vk::BufferImageCopy> copies;
};

bool IsFormatReplaceable(vk::Format format) noexcept;
bool HasAnyReplacement(u64 guest_hash);

bool BuildReplacementUpload(const Image& image, u64 guest_hash,
                            std::span<const vk::BufferImageCopy> base_copies,
                            EncodedMipChain& out_chain);

void MaybeDumpUiTexture(const Image& image, u64 guest_hash);

} // namespace CustomTextures
} // namespace VideoCore
