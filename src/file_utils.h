#pragma once

#include "common.h"

#include <span>
#include <string>

enum class FileTypeCheck : std::uint8_t { cover_image = 1, script_file = 2 };

[[nodiscard]] vBytes readFile(const std::string& path, FileTypeCheck file_type);

// Write `bytes` to a new "jpws_<13 hex digits>.jpg" (mode 0600) in the current
// directory and return its name. The file is fsynced before it is named, and is
// named in one step that never replaces an existing entry, so no process ever
// sees a partial image under that name. Directory fsync errors (other than
// EINVAL/EOPNOTSUPP) and hard-link staging cleanup failures are reported while
// preserving the published output file. Run jpws in a trusted, private output
// directory when O_TMPFILE is unavailable.
[[nodiscard]] std::string writeOutputFile(std::span<const Byte> bytes);
