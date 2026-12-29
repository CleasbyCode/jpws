#include "args.h"
#include "common.h"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
    void printInfo() {
        std::fprintf(stdout, R"(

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
    }

    [[nodiscard]] std::string displayProgramName(std::string_view program_name) {
        std::string_view prog = pathFilename(program_name);
        if (prog.empty()) {
            prog = "jpws";
        }
        // program_name comes from argv[0], which the launching process controls
        // and could load with terminal escape sequences.
        return sanitizeForDisplay(prog);
    }

    [[nodiscard]] std::runtime_error usageError(std::string_view program_name) {
        constexpr std::string_view PREFIX = "Usage: ";
        const std::string prog = displayProgramName(program_name);
        std::string msg;
        msg.reserve(PREFIX.size() * 2 + prog.size() * 2 + 48);
        msg.append(PREFIX)
           .append(prog)
           .append(" [-alt] <cover_image> <pwsh_script>\n")
           .append(PREFIX.size(), ' ')
           .append(prog)
           .append(" --info");
        return std::runtime_error(msg);
    }

    [[nodiscard]] const char* argumentAt(int argc, char** argv, int index, const char* program_name) {
        if (argv == nullptr || index < 0 || index >= argc || argv[index] == nullptr) {
            throw usageError(program_name);
        }
        return argv[index];
    }

    [[nodiscard]] int parseOptionAndGetPathIndex(int argc, char** argv, const char* program_name, ProgramArgs& out) {
        if (argc == 4) {
            const std::string_view option = argumentAt(argc, argv, 1, program_name);
            if (option == "-alt") {
                out.option = Option::Alt;
                return 2;
            }
            throw usageError(program_name);
        }

        if (argc != 3) {
            throw usageError(program_name);
        }

        return 1;
    }

    void assignInputPaths(ProgramArgs& out, int path_arg, int argc, char** argv, const char* program_name) {
        out.image_file_path = argumentAt(argc, argv, path_arg, program_name);
        out.pwsh_file_path = argumentAt(argc, argv, path_arg + 1, program_name);

        if (out.image_file_path.empty() || out.pwsh_file_path.empty()) {
            throw usageError(program_name);
        }
    }
}

std::optional<ProgramArgs> ProgramArgs::parse(int argc, char** argv) {
    const char* program_name = (argc > 0 && argv != nullptr && argv[0] != nullptr) ? argv[0] : "jpws";

    if (argc < 2) {
        throw usageError(program_name);
    }

    if (std::string_view(argumentAt(argc, argv, 1, program_name)) == "--info") {
        if (argc != 2) {
            throw usageError(program_name);
        }
        printInfo();
        return std::nullopt;
    }

    ProgramArgs out{};
    const int path_arg = parseOptionAndGetPathIndex(argc, argv, program_name, out);
    assignInputPaths(out, path_arg, argc, argv, program_name);
    return out;
}
