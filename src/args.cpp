#include "args.h"
#include "common.h"

#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {
    void printInfo() {
        errno = 0;
        const int rc = std::fprintf(stdout, R"(

JPG-PowerShell Polyglot for X-Twitter (jpws v2.1)
Created by Nicholas Cleasby (@CleasbyCode) 12/12/2024

CLI tool for embedding a PowerShell script within a JPG image,
creating a tweetable JPG-PowerShell polyglot file.

──────────────────────────
Compile & run (Linux)
──────────────────────────

$ sudo apt install libturbojpeg0-dev libjpeg-dev

$ chmod +x compile_jpws.sh
$ ./compile_jpws.sh
# Optional: JPWS_NATIVE=1 ./compile_jpws.sh  (enables native AVX2/FMA SIMD)

Compilation successful. Executable 'jpws' created.

$ sudo install -m 0755 jpws /usr/local/bin/jpws
$ jpws

Usage:  jpws [-alt] <cover_image> <powershell_script>
        jpws --info

Share your "PowerShell-embedded" JPG image on X-Twitter.

Max script size is %zu bytes. (Optional 3-byte UTF-8 BOM is stripped before embedding.)
Max input and output image size is 5 MiB (5,242,880 bytes).

Security notice:
  - Generated images contain unauthenticated, plaintext executable PowerShell code.
  - Embedding provides no encryption or confidentiality; never embed secrets,
    API keys, tokens, or credentials.
  - JPEG validation checks image decodability only, not script safety or trust.
  - Treat downloaded polyglot images as untrusted executables: inspect the
    embedded script and run only in an appropriately restricted environment.

https://github.com/CleasbyCode/jpws

    )", MAX_SCRIPT_FILE_SIZE);
        const int write_err = (rc < 0) ? (errno != 0 ? errno : EIO) : 0;
        if (const auto err = flushStdoutErrno(write_err)) {
            throw std::runtime_error(
                "Output Error: Failed to write to standard output: " + std::system_category().message(*err));
        }
    }

    [[nodiscard]] std::runtime_error usageError(std::string_view program_name) {
        std::string_view base = pathFilename(program_name);
        const std::string prog = sanitizeForDisplay(base.empty() ? "jpws" : base);
        return std::runtime_error(
            "Usage: " + prog + " [-alt] <cover_image> <pwsh_script>\n       " + prog + " --info");
    }
}

std::optional<ProgramArgs> ProgramArgs::parse(int argc, char** argv) {
    const char* program_name = (argc > 0 && argv != nullptr && argv[0] != nullptr) ? argv[0] : "jpws";
    const auto arg = [&](int index) -> std::string_view {
        if (argv == nullptr || index < 0 || index >= argc || argv[index] == nullptr) {
            throw usageError(program_name);
        }
        return argv[index];
    };

    if (argc < 2) {
        throw usageError(program_name);
    }
    if (arg(1) == "--info") {
        if (argc != 2) {
            throw usageError(program_name);
        }
        printInfo();
        return std::nullopt;
    }

    ProgramArgs out{};
    int path_arg = 1;
    if (arg(1) == "-alt") {
        out.option = Option::Alt;
        path_arg = 2;
    }
    if (argc - path_arg != 2) {
        throw usageError(program_name);
    }

    out.image_file_path = arg(path_arg);
    out.pwsh_file_path = arg(path_arg + 1);
    if (out.image_file_path.empty() || out.pwsh_file_path.empty()) {
        throw usageError(program_name);
    }
    return out;
}
