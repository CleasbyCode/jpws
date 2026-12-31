#pragma once

#include "common.h"

#include <span>
#include <string>

enum class FileTypeCheck : std::uint8_t { cover_image = 1, script_file = 2 };

[[nodiscard]] vBytes readFile(const std::string& path, FileTypeCheck file_type);
[[nodiscard]] std::string writeOutputFile(std::span<const Byte> bytes);
