#pragma once

#include "common.h"

#include <span>

struct JpegWarningSummary {
    bool fatal_error = false;
    bool has_warning = false;

    [[nodiscard]] bool hasUnsafeTailWarning() const noexcept {
        return fatal_error || has_warning;
    }
};

[[nodiscard]] JpegWarningSummary inspectJpegWarnings(std::span<const Byte> jpg);
[[nodiscard]] JpegWarningSummary inspectJpegFullDecode(std::span<const Byte> jpg);
