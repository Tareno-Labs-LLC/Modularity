#include "Platform/ProcessLaunch.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Modularity {
namespace Process {

#ifdef _WIN32

namespace {

// Arguments are UTF-8 (the editor and player ship a manifest that makes the ANSI code page
// UTF-8, so path::string() is UTF-8 too). A build without that manifest hands over
// path::string() in the ANSI code page, which is almost never valid UTF-8 once it holds a
// non-ASCII character, so fall back to the ANSI code page for such text.
std::wstring Widen(const std::string& text) {
    if (text.empty()) return std::wstring();
    UINT codePage = CP_UTF8;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) {
        codePage = CP_ACP;
        count = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    }
    if (count <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(codePage, 0, text.data(), static_cast<int>(text.size()), &wide[0], count);
    return wide;
}

std::wstring BuildCommandLine(const std::vector<std::string>& argv) {
    std::wstring line;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) line += L' ';
        line += QuoteWindowsArgument(Widen(argv[i]));
    }
    return line;
}

}  // namespace

std::wstring QuoteWindowsArgument(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (size_t i = 0;; ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++i;
            ++backslashes;
        }
        if (i == arg.size()) {
            // Double trailing backslashes so the closing quote stays a quote.
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

RunResult Run(const std::vector<std::string>& argv, const std::filesystem::path& workingDir) {
    RunResult result;
    if (argv.empty()) return result;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        result.output = "Could not create a pipe for " + argv[0] + ".";
        return result;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nulInput = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nulInput != INVALID_HANDLE_VALUE ? nulInput : nullptr;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;

    std::wstring commandLine = BuildCommandLine(argv);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');
    const std::wstring cwd = workingDir.wstring();

    PROCESS_INFORMATION pi{};
    const BOOL launched = CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE,
                                         CREATE_NO_WINDOW, nullptr, cwd.empty() ? nullptr : cwd.c_str(),
                                         &si, &pi);
    CloseHandle(writePipe);
    if (nulInput != INVALID_HANDLE_VALUE) CloseHandle(nulInput);
    if (!launched) {
        CloseHandle(readPipe);
        result.output = "Could not start " + argv[0] + " (Windows error " + std::to_string(GetLastError()) + ").";
        return result;
    }
    result.launched = true;

    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(readPipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        result.output.append(buffer, read);
    }
    CloseHandle(readPipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return result;
}

bool Spawn(const std::vector<std::string>& argv) {
    if (argv.empty()) return false;
    std::wstring commandLine = BuildCommandLine(argv);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr,
                        nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool OpenWithSystemHandler(const std::string& target) {
    if (target.empty()) return false;
    const std::wstring wide = Widen(target);
    const HINSTANCE rc = ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(rc) > 32;
}

#else  // POSIX

namespace {

std::vector<char*> MakeArgv(std::vector<std::string>& storage) {
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& arg : storage) argv.push_back(&arg[0]);
    argv.push_back(nullptr);
    return argv;
}

}  // namespace

RunResult Run(const std::vector<std::string>& args, const std::filesystem::path& workingDir) {
    RunResult result;
    if (args.empty()) return result;

    // Everything the child needs is built before fork(): after it, the child may only call
    // async-signal-safe functions (same rule as RunGit in VersionControl.cpp).
    std::vector<std::string> storage = args;
    std::vector<char*> argv = MakeArgv(storage);
    const std::string cwd = workingDir.string();

    int outPipe[2] = {-1, -1};
    if (::pipe(outPipe) != 0) {
        result.output = "Could not create a pipe for " + args[0] + ".";
        return result;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        result.output = "Could not start " + args[0] + " (fork failed).";
        return result;
    }
    if (pid == 0) {
        const int nul = ::open("/dev/null", O_RDONLY);
        if (nul >= 0) ::dup2(nul, STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(outPipe[1], STDERR_FILENO);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(126);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(outPipe[1]);

    char buffer[4096];
    for (;;) {
        const ssize_t n = ::read(outPipe[0], buffer, sizeof(buffer));
        if (n > 0) {
            result.output.append(buffer, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    ::close(outPipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    result.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    result.launched = result.exitCode != 127;
    if (!result.launched && result.output.empty()) {
        result.output = args[0] + " was not found. Install it and make sure it is on PATH.";
    }
    return result;
}

bool Spawn(const std::vector<std::string>& args) {
    if (args.empty()) return false;
    std::vector<std::string> storage = args;
    std::vector<char*> argv = MakeArgv(storage);

    // Double fork: the intermediate child exits at once, so the program is re-parented to
    // init and never lingers as a zombie of the editor.
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        ::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild != 0) ::_exit(grandchild < 0 ? 1 : 0);
        const int nul = ::open("/dev/null", O_RDWR);
        if (nul >= 0) {
            ::dup2(nul, STDIN_FILENO);
            ::dup2(nul, STDOUT_FILENO);
            ::dup2(nul, STDERR_FILENO);
        }
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool OpenWithSystemHandler(const std::string& target) {
    if (target.empty()) return false;
#if defined(__APPLE__)
    return Spawn({"open", target});
#else
    return Spawn({"xdg-open", target});
#endif
}

#endif

}  // namespace Process
}  // namespace Modularity
