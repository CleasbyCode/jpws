#pragma once

#include "common.h"

#include <cstddef>
#include <optional>
#include <span>

[[nodiscard]] constexpr bool jpegSegmentFits(
    std::size_t pos, std::size_t segment_length, std::size_t jpg_size) noexcept {
    return segment_length >= 2 && pos <= jpg_size && segment_length <= jpg_size - pos;
}

[[nodiscard]] std::span<const Byte, TAIL_PATCH_BYTE_COUNT> tailBytesForOption(Option option) noexcept;
[[nodiscard]] bool tailPatchFits(std::span<const Byte> jpg, std::size_t count) noexcept;

struct JpegPipelineStats {
    std::size_t transforms = 0;
    std::size_t decodes = 0;
    std::size_t encodes = 0;
    std::size_t resizes = 0;
    std::size_t inspections = 0;
    std::optional<std::size_t> first_fallback_pos;
    int final_width = 0;
    int final_height = 0;
};

void ensureImageCompatible(
    vBytes& image_file_vec,
    std::size_t max_encoded_size = MAX_IMAGE_FILE_SIZE,
    std::optional<Option> tail_option = std::nullopt,
    JpegPipelineStats* stats_out = nullptr);
