#pragma once

#include "common.h"

#include <cstddef>
#include <optional>
#include <span>

// True if a JPEG segment of `segment_length` (including the 2-byte length field)
// starting at `pos` lies entirely inside a buffer of `jpg_size` bytes.
[[nodiscard]] constexpr bool jpegSegmentFits(
    std::size_t pos,
    std::size_t segment_length,
    std::size_t jpg_size) noexcept {
    return segment_length >= 2 && pos <= jpg_size && segment_length <= jpg_size - pos;
}

[[nodiscard]] std::span<const Byte, TAIL_PATCH_BYTE_COUNT> tailBytesForOption(Option option) noexcept;

// Walk actual JPEG markers, including entropy stuffing and restart markers.
// Returns true iff `count` bytes immediately before the final EOI lie wholly
// inside the last scan without splitting an FF/00 stuffed byte pair.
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

// Strips metadata, applies EXIF orientation, and iteratively recompresses or
// resizes to eliminate comment-block close sequences "#>" (0x23, 0x3E) from the
// raw JPEG data. When `tail_option` is set, candidates are also screened for
// safe tail patching and non-fatal tail decoding, preferring completely
// warning-free candidates (within a bounded lookahead) before falling back to
// recoverable tail warnings.
// The cover is always re-encoded, so on success the image is always modified;
// max_encoded_size reserves room for the profile in the final output.
// JPWS_MAX_PIXEL_WORK bounds repeated encoding, decoding, orienting, resizing,
// and candidate coefficient inspection (defaults to 2,000,000,000 pixel-ops;
// set to 0 to disable). Failure throws.
void ensureImageCompatible(
    vBytes& image_file_vec,
    std::size_t max_encoded_size = MAX_IMAGE_FILE_SIZE,
    std::optional<Option> tail_option = std::nullopt,
    JpegPipelineStats* stats_out = nullptr);
