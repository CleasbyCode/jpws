#pragma once

#include "common.h"

#include <span>
#include <string>

struct JpegWarningSummary {
    bool fatal_error = false;
    bool has_warning = false;

    [[nodiscard]] bool hasUnsafeTailWarning() const noexcept {
        return fatal_error || has_warning;
    }
};

enum class JpegColorFamily : unsigned char {
    Unsupported,
    YCbCr,
    Grayscale,
};

struct JpegHeaderMetadata {
    bool ok = false;
    int width = 0;
    int height = 0;
    int num_components = 0;
    int max_h_samp_factor = 0;
    int max_v_samp_factor = 0;
    JpegColorFamily color_family = JpegColorFamily::Unsupported;
    bool has_standard_subsamp = false;
    bool is_411 = false;
    std::string error_message;
};

[[nodiscard]] JpegHeaderMetadata readJpegHeaderMetadata(std::span<const Byte> jpg);
[[nodiscard]] JpegWarningSummary inspectJpegWarnings(std::span<const Byte> jpg);
[[nodiscard]] JpegWarningSummary inspectJpegFullDecode(std::span<const Byte> jpg);
