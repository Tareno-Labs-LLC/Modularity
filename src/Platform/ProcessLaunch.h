#pragma once

// Starting other programs without a shell.
//
// Every argument is handed to the program as-is (execvp on POSIX, a correctly escaped
// command line for CreateProcessW on Windows), so a path, URL or registry field that
// contains quotes, `$(...)`, backticks, `;` or `&` is just text. Use these instead of
// building a command string for std::system/popen whenever any part of it comes from a
// file name, a project, a package listing, the network or a script.

#include <filesystem>
#include <string>
#include <vector>

namespace Modularity {
namespace Process {

struct RunResult {
    bool launched = false;  // false: the program could not be started at all
    int exitCode = -1;      // the program's exit status (-1 if it was killed or never ran)
    std::string output;     // stdout and stderr, interleaved as the program wrote them
    bool ok() const { return launched && exitCode == 0; }
};

// Runs argv[0] (looked up on PATH) with the remaining arguments, waits for it to exit and
// captures its output. stdin is empty. `workingDir` is optional.
RunResult Run(const std::vector<std::string>& argv,
              const std::filesystem::path& workingDir = std::filesystem::path());

// Starts argv[0] without waiting for it and without keeping a handle to it (no zombie on
// POSIX). Output goes to /dev/null (NUL on Windows). Returns false if it could not start.
bool Spawn(const std::vector<std::string>& argv);

// Opens a file, folder or URL with the desktop's default handler (ShellExecute on
// Windows, `open` on macOS, `xdg-open` elsewhere). Never goes through a shell.
bool OpenWithSystemHandler(const std::string& target);

#ifdef _WIN32
// Exposed for tests: quotes one argument following the MSVC CommandLineToArgvW rules.
std::wstring QuoteWindowsArgument(const std::wstring& arg);
#endif

}  // namespace Process
}  // namespace Modularity
