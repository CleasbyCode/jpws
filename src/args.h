#pragma once

#include "common.h"

#include <optional>
#include <string>

struct ProgramArgs {
    Option option{Option::None};
    std::string image_file_path;
    std::string pwsh_file_path;

    static std::optional<ProgramArgs> parse(int argc, char** argv);
};
