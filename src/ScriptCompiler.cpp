#include "ScriptCompiler.h"
#include "Platform/ExecutablePath.h"
#include "ModuCPPTranspiler.h"
#include "ScriptRuntime.h"
#include "DevBuildDir.h"
#include <algorithm>
#include <functional>
#include <set>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #include <windows.h>
#elif defined(__linux__)
    #include <sys/resource.h>
    #include <cerrno>
#endif
#if !defined(_WIN32)
    #include <unistd.h>
#endif

namespace {
    // Set while a ScriptBackgroundBuildScope is alive on this thread.
    thread_local bool gBackgroundBuildThread = false;
    constexpr int kBackgroundBuildNice = 10;
}

ScriptBackgroundBuildScope::ScriptBackgroundBuildScope() {
#if defined(_WIN32)
    // Thread priority covers in-process work; spawned compilers get a priority class in
    // runWindowsShellCommand because children do not inherit a thread's priority.
    HANDLE thread = GetCurrentThread();
    previousPriority = GetThreadPriority(thread);
    if (previousPriority != THREAD_PRIORITY_ERROR_RETURN &&
        SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL)) {
        applied = true;
    }
    gBackgroundBuildThread = true;
#elif defined(__linux__)
    // On Linux a nice value belongs to the thread (who == 0 is the caller, not the process),
    // and the compilers this thread spawns inherit it. Elsewhere this would renice the whole
    // editor, so other POSIX systems are left alone.
    errno = 0;
    previousPriority = getpriority(PRIO_PROCESS, 0);
    if (errno == 0 && previousPriority < kBackgroundBuildNice &&
        setpriority(PRIO_PROCESS, 0, kBackgroundBuildNice) == 0) {
        applied = true;
    }
    gBackgroundBuildThread = true;
#endif
}

ScriptBackgroundBuildScope::~ScriptBackgroundBuildScope() {
    gBackgroundBuildThread = false;
    if (!applied) return;
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), previousPriority);
#elif defined(__linux__)
    // Usually refused without CAP_SYS_NICE; harmless, each compile job runs on its own thread.
    (void)setpriority(PRIO_PROCESS, 0, previousPriority);
#endif
}

namespace {
    // An unresolved symbol, reduced from the linker's mangled wall of text to the bit a
    // person recognises ("ScriptContext::SetCursorImage").
    struct UnresolvedSymbol {
        std::string name;
        bool engineImport = false; // the script expects Modularity.exe to export it
    };

    std::string readableSymbolName(std::string demangled) {
        const std::string dllimport = "__declspec(dllimport) ";
        if (const size_t at = demangled.find(dllimport); at != std::string::npos) {
            demangled.erase(at, dllimport.size());
        }
        // "public: bool __cdecl ScriptContext::IsMouseButtonDown(int)const " -> the
        // qualified name between the calling convention and the parameter list.
        for (const char* convention : {"__cdecl ", "__stdcall ", "__fastcall ", "__vectorcall ", "__thiscall "}) {
            const size_t at = demangled.rfind(convention);
            if (at == std::string::npos) continue;
            std::string name = demangled.substr(at + std::strlen(convention));
            const size_t paren = name.find('(');
            return paren == std::string::npos ? name : name.substr(0, paren);
        }
        while (!demangled.empty() && std::isspace(static_cast<unsigned char>(demangled.back()))) {
            demangled.pop_back();
        }
        return demangled;
    }

    // MSVC / lld-link: error LNK2019: unresolved external symbol "<demangled>" (<mangled>) ...
    //                  error LNK2001: unresolved external symbol <plain C name>
    // GNU ld / lld:    undefined reference to `Name(args)'
    std::vector<UnresolvedSymbol> findUnresolvedSymbols(const std::string& linkLog) {
        std::vector<UnresolvedSymbol> symbols;
        std::set<std::string> seen;
        std::istringstream lines(linkLog);
        std::string line;
        while (std::getline(lines, line)) {
            UnresolvedSymbol symbol;
            const std::string msvc = "unresolved external symbol ";
            const std::string gnu = "undefined reference to `";
            if (const size_t at = line.find(msvc); at != std::string::npos) {
                const size_t start = at + msvc.size();
                if (start < line.size() && line[start] == '"') {
                    const size_t close = line.find('"', start + 1);
                    if (close == std::string::npos) continue;
                    const std::string demangled = line.substr(start + 1, close - start - 1);
                    symbol.engineImport = demangled.find("__declspec(dllimport)") != std::string::npos;
                    symbol.name = readableSymbolName(demangled);
                } else {
                    const size_t end = line.find(' ', start);
                    symbol.name = line.substr(start, end == std::string::npos ? std::string::npos : end - start);
                    symbol.engineImport = symbol.name.rfind("__imp_", 0) == 0;
                    if (symbol.engineImport) symbol.name.erase(0, 6);
                }
            } else if (const size_t gnuAt = line.find(gnu); gnuAt != std::string::npos) {
                const size_t start = gnuAt + gnu.size();
                const size_t close = line.find('\'', start);
                if (close == std::string::npos) continue;
                symbol.name = line.substr(start, close - start);
                if (const size_t paren = symbol.name.find('('); paren != std::string::npos) {
                    symbol.name.erase(paren);
                }
                symbol.engineImport = symbol.name.rfind("ScriptContext::", 0) == 0;
            } else {
                continue;
            }
            if (!symbol.name.empty() && seen.insert(symbol.name).second) {
                symbols.push_back(symbol);
            }
        }
        return symbols;
    }

    // Leads a failed link's log with what it means in plain words; the raw linker output
    // stays underneath for when the detail matters. Returns the one-line error to report.
    std::string explainUnresolvedSymbols(std::string& linkLog) {
        const std::vector<UnresolvedSymbol> symbols = findUnresolvedSymbols(linkLog);
        if (symbols.empty()) return "Link failed";

        const bool engineMissing = std::any_of(symbols.begin(), symbols.end(),
                                               [](const UnresolvedSymbol& s) { return s.engineImport; });
        std::ostringstream summary;
        std::ostringstream names;
        constexpr size_t kMaxListed = 10;
        if (engineMissing) {
            summary << "The script compiled, but it uses engine functions that the running\n"
                       "Modularity doesn't have:\n";
        } else {
            summary << "The script compiled, but these functions are used and never defined:\n";
        }
        for (size_t i = 0; i < symbols.size() && i < kMaxListed; ++i) {
            summary << "  - " << symbols[i].name << "\n";
            names << (i ? ", " : "") << symbols[i].name;
        }
        if (symbols.size() > kMaxListed) {
            summary << "  ...and " << (symbols.size() - kMaxListed) << " more\n";
            names << ", ...";
        }
        if (engineMissing) {
            summary << "The script SDK is newer than the Modularity you're running (the engine\n"
                       "was changed but not rebuilt). Rebuild Modularity, then compile again.\n";
        } else {
            summary << "Look for a function that is declared but has no body, or a library the\n"
                       "script needs that isn't linked.\n";
        }
        summary << "\n--- linker output ---\n";
        linkLog = summary.str() + linkLog;

        return engineMissing
            ? "Engine is older than the script SDK - rebuild Modularity (missing: " + names.str() + ")"
            : "Link failed: no definition for " + names.str();
    }

    std::string quoteShellArgument(const fs::path& path) {
#if defined(_WIN32)
        std::string value = path.string();
        std::string quoted = "\"";
        for (char c : value) {
            if (c == '"') quoted.push_back('\\');
            quoted.push_back(c);
        }
        return quoted + "\"";
#else
        std::string quoted = "'";
        for (char c : path.string()) {
            if (c == '\'') quoted += "'\\''";
            else quoted.push_back(c);
        }
        return quoted + "'";
#endif
    }

    std::optional<fs::path> findMakoCompiler() {
#if defined(_WIN32)
        constexpr char pathSeparator = ';';
        constexpr const char* executableName = "mko.exe";
#else
        constexpr char pathSeparator = ':';
        constexpr const char* executableName = "mko";
#endif
        const char* configured = std::getenv("MODUMAKO_COMPILER");
        if (configured && *configured) {
            fs::path candidate(configured);
            std::error_code ec;
            if (fs::exists(candidate, ec) && !ec) return candidate;
        }
        std::vector<fs::path> candidates;
        std::error_code ec;
        const fs::path cwd = fs::current_path(ec);
        if (!ec) {
            candidates.push_back(cwd / "Tools" / executableName);
            candidates.push_back(cwd / executableName);
            fs::path current = cwd;
            while (!current.empty()) {
                candidates.push_back(current / "MAKO" / "bin" / executableName);
                candidates.push_back(current.parent_path() / "MAKO" / "bin" / executableName);
                const fs::path parent = current.parent_path();
                if (parent == current) break;
                current = parent;
            }
        }
        const char* pathEnv = std::getenv("PATH");
        if (pathEnv) {
            std::stringstream paths(pathEnv);
            std::string directory;
            while (std::getline(paths, directory, pathSeparator)) {
                if (!directory.empty()) candidates.emplace_back(fs::path(directory) / executableName);
            }
        }
        for (const fs::path& candidate : candidates) {
            ec.clear();
            if (fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec) && !ec) {
                return fs::absolute(candidate, ec);
            }
        }
        return std::nullopt;
    }
    fs::path makeAbsolute(const fs::path& base, const fs::path& value) {
        if (value.is_absolute()) return value;
        std::error_code ec;
        fs::path normalized = fs::weakly_canonical(base / value, ec);
        if (ec) {
            return fs::absolute(base / value);
        }
        return normalized;
    }
    std::string trimCopy(const std::string& value) {
        size_t start = 0;
        while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
            start++;
        }
        size_t end = value.size();
        while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
            end--;
        }
        return value.substr(start, end - start);
    }

    std::string toLowerCopy(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }
    std::string canonicalizeCppStandard(std::string value) {
        value = toLowerCopy(trimCopy(value));
        if (value == "c++2b") return "c++23";
        if (value == "gnu++2b") return "gnu++23";
        if (value == "c++2c") return "c++26";
        if (value == "gnu++2c") return "gnu++26";
        return value;
    }
    std::string compilerCppStandardFlag(const std::string& value) {
        const std::string normalized = canonicalizeCppStandard(value);
#if defined(_WIN32)
        if (normalized == "c++26" || normalized == "gnu++26") return "c++latest";
        if (normalized == "c++23" || normalized == "gnu++23") return "c++23preview";
        if (normalized == "c++20" || normalized == "gnu++20") return "c++20";
        if (normalized == "c++17" || normalized == "gnu++17") return "c++17";
        if (normalized == "c++14" || normalized == "gnu++14") return "c++14";
#else
        if (normalized == "c++26") return "c++2c";
        if (normalized == "gnu++26") return "gnu++2c";
        if (normalized == "c++23") return "c++2b";
        if (normalized == "gnu++23") return "gnu++2b";
#endif
        return normalized;
    }
    bool addBundledScriptSdkIncludeRoots(const fs::path& start, ScriptBuildConfig& outConfig) {
        if (start.empty()) return false;
        std::error_code ec;
        auto addIfExists = [&](const fs::path& p) {
            if (p.empty()) return;
            if (fs::exists(p, ec)) {
                outConfig.includeDirs.push_back(p);
            }
        };
        fs::path candidate = start;
        for (int depth = 0; depth < 6 && !candidate.empty(); ++depth) {
            const fs::path sdkRoot = candidate / "Resources" / "ScriptSDK";
            if (fs::exists(sdkRoot / "src" / "ScriptRuntime.h", ec)) {
                addIfExists(sdkRoot / "src");
                addIfExists(sdkRoot / "include");
                addIfExists(sdkRoot / "src/ThirdParty");
                addIfExists(sdkRoot / "src/ThirdParty/glm");
                addIfExists(sdkRoot / "src/ThirdParty/glad");
                addIfExists(sdkRoot / "src/ThirdParty/glfw/include");
                addIfExists(sdkRoot / "src/ThirdParty/ModuGUI");
                addIfExists(sdkRoot / "src/ThirdParty/ModuGUI/backends");
                addIfExists(sdkRoot / "src/ThirdParty/assimp/include");
                return true;
            }
            fs::path parent = candidate.parent_path();
            if (parent == candidate) break;
            candidate = parent;
        }
        return false;
    }
    std::string scriptSdkHeaderSignature(const std::string& sharedFlags) {
        static const char* kMarkers[] = {
            "ModuCPPScriptApi.h",
            "ScriptRuntime.h",
        };

        std::vector<fs::path> includeDirs;
        for (size_t pos = sharedFlags.find("/I\""); pos != std::string::npos;
             pos = sharedFlags.find("/I\"", pos + 1)) {
            const size_t start = pos + 3;
            const size_t end = sharedFlags.find('"', start);
            if (end == std::string::npos) break;
            if (end > start) includeDirs.emplace_back(sharedFlags.substr(start, end - start));
        }

        std::vector<std::string> entries;
        std::set<std::string> seenDirs;
        std::error_code ec;

        for (const fs::path& dir : includeDirs) {
            if (dir.empty()) continue;
            const std::string key = dir.lexically_normal().string();
            if (!seenDirs.insert(key).second) continue;

            bool qualifies = false;
            for (const char* marker : kMarkers) {
                ec.clear();
                if (fs::exists(dir / marker, ec) && !ec) { qualifies = true; break; }
            }
            if (!qualifies) continue;

            ec.clear();
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code fileEc;
                if (!it->is_regular_file(fileEc) || fileEc) continue;
                const fs::path& f = it->path();
                const std::string ext = f.extension().string();
                if (ext != ".h" && ext != ".hpp") continue;
                const auto size = fs::file_size(f, fileEc);
                if (fileEc) continue;
                const auto stamp = fs::last_write_time(f, fileEc);
                if (fileEc) continue;
                entries.push_back(
                    key + "|" + f.filename().string() + "|" +
                    std::to_string(static_cast<unsigned long long>(size)) + "|" +
                    std::to_string(static_cast<long long>(stamp.time_since_epoch().count())));
            }
        }

        std::sort(entries.begin(), entries.end());

        std::string joined;
        joined.reserve(entries.size() * 64);
        for (const std::string& e : entries) {
            joined += e;
            joined.push_back(';');
        }
        return " /*sdk:" + std::to_string(std::hash<std::string>{}(joined)) + "*/";
    }

    bool writeTextFileIfChanged(const fs::path& path, const std::string& text, std::string& error) {
        std::error_code ec;
        if (fs::exists(path, ec) && !ec) {
            std::ifstream existing(path, std::ios::binary);
            if (existing.is_open()) {
                std::ostringstream ss;
                ss << existing.rdbuf();
                if (ss.str() == text) {
                    return true;
                }
            }
        }
        fs::create_directories(path.parent_path(), ec);
        ec.clear();
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            error = "Unable to write wrapper file: " + path.string();
            return false;
        }
        out << text;
        out.close();
        if (!out.good()) {
            error = "Failed to flush wrapper file: " + path.string();
            return false;
        }
        return true;
    }
    unsigned long long fnv1a64(const std::string& text) {
        unsigned long long hash = 1469598103934665603ull;
        for (unsigned char c : text) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // <base>.transpile.cache: the key of the transpile that produced the current
    // <base>.moducpp.gen.c(pp), which backend it chose, and the filesystem answers it saw.
    constexpr const char* kTranspileCacheHeader = "modu-transpile-cache-v1";

    bool loadCachedTranspile(const fs::path& cachePath, const std::string& key, const fs::path& genDir,
                             const std::string& baseName, ModuCPPTranspileResult& out) {
        std::ifstream in(cachePath, std::ios::binary);
        if (!in.is_open()) return false;
        std::string line;
        if (!std::getline(in, line) || line != kTranspileCacheHeader) return false;
        if (!std::getline(in, line) || line != "key=" + key) return false;
        if (!std::getline(in, line) || line.rfind("generatedC=", 0) != 0) return false;
        const bool generatedC = line == "generatedC=1";
        std::string genHashLine;
        if (!std::getline(in, genHashLine) || genHashLine.rfind("gen=", 0) != 0) return false;
        while (std::getline(in, line)) {
            if (line.size() < 3 || line[1] != '\t') return false;
            const bool existed = line[0] == '1';
            std::error_code ec;
            const bool exists = fs::exists(fs::path(line.substr(2)), ec) && !ec;
            if (exists != existed) return false;
        }
        const fs::path genPath = genDir / (baseName + (generatedC ? ".moducpp.gen.c" : ".moducpp.gen.cpp"));
        std::ifstream gen(genPath, std::ios::binary);
        if (!gen.is_open()) return false;
        std::ostringstream ss;
        ss << gen.rdbuf();
        out = ModuCPPTranspileResult{};
        out.generatedSource = ss.str();
        out.generatedC = generatedC;
        // The generated file must still be the one this transpile wrote, not a hand edit.
        return !out.generatedSource.empty() &&
               genHashLine == "gen=" + std::to_string(fnv1a64(out.generatedSource));
    }

    void storeCachedTranspile(const fs::path& cachePath, const std::string& key, const ModuCPPTranspileResult& result) {
        std::ostringstream text;
        text << kTranspileCacheHeader << "\n" << "key=" << key << "\n"
             << "generatedC=" << (result.generatedC ? "1" : "0") << "\n"
             << "gen=" << fnv1a64(result.generatedSource) << "\n";
        if (result.readsProjectHeaders) { // depends on header contents this file cannot record
            std::error_code ec;
            fs::remove(cachePath, ec);
            return;
        }
        for (const auto& probe : result.probedPaths) {
            if (probe.first.find('\n') != std::string::npos) return; // unrepresentable: do not cache
            text << (probe.second ? '1' : '0') << '\t' << probe.first << "\n";
        }
        std::string error;
        if (!writeTextFileIfChanged(cachePath, text.str(), error)) {
            std::error_code ec;
            fs::remove(cachePath, ec);
        }
    }

    std::optional<fs::file_time_type> getFileWriteTime(const fs::path& path) {
        if (path.empty()) return std::nullopt;
        std::error_code ec;
        if (!fs::exists(path, ec) || ec) return std::nullopt;
        auto t = fs::last_write_time(path, ec);
        if (ec) return std::nullopt;
        return t;
    }
#if defined(_WIN32)
    std::string findVsTool(const char* toolName);

    fs::path getCurrentExecutablePath() {
        std::wstring buffer(MAX_PATH, L'\0');
        for (;;) {
            DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (len == 0) return {};
            if (len < buffer.size() - 1) {
                buffer.resize(len);
                return fs::path(buffer);
            }
            buffer.resize(buffer.size() * 2);
        }
    }
    bool looksLikeEngineRoot(const fs::path& candidate) {
        std::error_code ec;
        return fs::exists(candidate / "CMakeLists.txt", ec) && fs::exists(candidate / "src" / "ScriptCompiler.cpp", ec);
    }
    std::optional<fs::path> findEngineRootFrom(const fs::path& start) {
        fs::path current = start;
        while (!current.empty()) {
            if (looksLikeEngineRoot(current)) return current;
            fs::path parent = current.parent_path();
            if (parent == current) break;
            current = parent;
        }
        return std::nullopt;
    }
    void appendExistingUniquePath(std::vector<fs::path>& out, std::unordered_set<std::string>& seen, const fs::path& candidate) {
        if (candidate.empty()) return;
        std::error_code ec;
        if (!fs::exists(candidate, ec) || ec) return;
        fs::path normalized = fs::weakly_canonical(candidate, ec);
        if (ec) {
            ec.clear();
            normalized = fs::absolute(candidate, ec);
            if (ec) normalized = candidate;
        }
        const std::string key = normalized.lexically_normal().string();
        if (!seen.insert(key).second) return;
        out.push_back(normalized);
    }
    std::optional<fs::path> findNamedFileRecursively(const fs::path& root, const std::string& filename) {
        std::error_code ec;
        if (!fs::exists(root, ec) || ec) return std::nullopt;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        fs::recursive_directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            const fs::directory_entry& entry = *it;
            if (!entry.is_regular_file(ec) || ec) {
                ec.clear();
                continue;
            }
            if (entry.path().filename() == filename) {
                fs::path found = fs::weakly_canonical(entry.path(), ec);
                if (ec) {
                    ec.clear();
                    return entry.path();
                }
                return found;
            }
        }
        return std::nullopt;
    }
    std::optional<fs::path> findHostImportLibrary() {
        static std::mutex resolveMutex;
        static bool resolved = false;
        static std::optional<fs::path> cachedPath;
        std::lock_guard<std::mutex> lock(resolveMutex);
        if (resolved) return cachedPath;
        resolved = true;
        const fs::path exePath = getCurrentExecutablePath();
        if (exePath.empty()) return std::nullopt;
        const fs::path exeDir = exePath.parent_path();
        const std::string libName = exePath.stem().string() + ".lib";
        std::vector<fs::path> exactCandidates;
        std::unordered_set<std::string> seen;
        appendExistingUniquePath(exactCandidates, seen, exeDir / libName);
        appendExistingUniquePath(exactCandidates, seen, exeDir.parent_path() / libName);
        appendExistingUniquePath(exactCandidates, seen, exeDir.parent_path() / exeDir.filename() / libName);
        // build.ps1 layouts link <root>/Dev-ExportedBuild/<exe> and keep its import lib in
        // <root>/Dev-Resources/<config>/ - for build/ and Build-ASAN/ alike, so scripts
        // link against the exe that is actually running.
        for (const char* config : {"Release", "Debug", "RelWithDebInfo", "MinSizeRel"}) {
            appendExistingUniquePath(exactCandidates, seen, exeDir.parent_path() / "Dev-Resources" / config / libName);
        }
        if (auto engineRoot = findEngineRootFrom(exeDir)) {
            const fs::path buildDir = ModularityDevBuildDir(*engineRoot);
            appendExistingUniquePath(exactCandidates, seen, buildDir / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "Debug" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "Release" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "RelWithDebInfo" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "MinSizeRel" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "player-cache" / "Debug" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "player-cache" / "Release" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "player-cache" / "RelWithDebInfo" / libName);
            appendExistingUniquePath(exactCandidates, seen, buildDir / "player-cache" / "MinSizeRel" / libName);
            // Last resort only: the build tree also holds the Android SDK and embedded
            // compilers (tens of thousands of files), so never walk it when a fixed path hit.
            if (exactCandidates.empty()) {
                if (auto recursiveMatch = findNamedFileRecursively(buildDir, libName)) appendExistingUniquePath(exactCandidates, seen, *recursiveMatch);
            }
        }

        if (!exactCandidates.empty()) {
            cachedPath = exactCandidates.front();
            return cachedPath;
        }
        return std::nullopt;
    }
#endif

    struct DependencyInfo {
        bool hasDepFile = false;
        bool missingDependency = false;
        std::optional<fs::file_time_type> newestInput;
    };

    // Prerequisites of a Make-style .d file (-MMD output), unescaped, in file order.
    // nullopt when the file is missing, empty or malformed.
    std::optional<std::vector<std::string>> readDependencyTokens(const fs::path& depFilePath) {
        std::ifstream depFile(depFilePath, std::ios::binary);
        if (!depFile.is_open()) return std::nullopt;

        std::ostringstream depStream;
        depStream << depFile.rdbuf();
        const std::string content = depStream.str();
        if (content.empty()) return std::nullopt;

        // Flatten line continuations used by Make-style dep files.
        std::string flattened;
        flattened.reserve(content.size());
        for (size_t i = 0; i < content.size(); ++i) {
            if (content[i] == '\\') {
                if (i + 1 < content.size() && content[i + 1] == '\n') {
                    ++i;
                    continue;
                }
                if (i + 2 < content.size() && content[i + 1] == '\r' && content[i + 2] == '\n') {
                    i += 2;
                    continue;
                }
            }
            flattened.push_back(content[i]);
        }

        const size_t colonPos = flattened.find(':');
        if (colonPos == std::string::npos || colonPos + 1 >= flattened.size()) return std::nullopt;

        std::vector<std::string> tokens;
        std::string current;
        bool escaped = false;
        for (size_t i = colonPos + 1; i < flattened.size(); ++i) {
            const char c = flattened[i];
            if (escaped) {
                current.push_back(c);
                escaped = false;
                continue;
            }
            if (c == '\\') {
                escaped = true;
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                continue;
            }
            current.push_back(c);
        }
        if (escaped) {
            current.push_back('\\');
        }
        if (!current.empty()) {
            tokens.push_back(current);
        }
        if (tokens.empty()) return std::nullopt;
        return tokens;
    }

    DependencyInfo readDependencyInfo(const fs::path& depFilePath) {
        DependencyInfo info;
        if (depFilePath.empty()) {
            return info;
        }

        info.hasDepFile = true;
        const std::optional<std::vector<std::string>> tokens = readDependencyTokens(depFilePath);
        if (!tokens) {
            info.missingDependency = true;
            return info;
        }

        std::error_code ec;
        std::unordered_set<std::string> seen;
        for (const std::string& rawToken : *tokens) {
            if (rawToken.empty() || !seen.insert(rawToken).second) continue;

            fs::path depPath = fs::path(rawToken);
            if (depPath.is_relative()) {
                depPath = fs::absolute(depPath, ec);
                ec.clear();
            }

            // One stat answers both "exists" and "when".
            auto depTime = fs::last_write_time(depPath, ec);
            if (ec) {
                info.missingDependency = true;
                ec.clear();
                continue;
            }
            info.newestInput = info.newestInput ? std::max(*info.newestInput, depTime) : depTime;
        }

        if (!info.newestInput) {
            info.missingDependency = true;
        }
        return info;
    }

    std::string posixCompileDriver(bool cxx) {
#if defined(__APPLE__)
    #if defined(__aarch64__)
        constexpr const char* arch = " -arch arm64";
    #else
        constexpr const char* arch = " -arch x86_64";
    #endif
        return std::string(cxx ? "xcrun --sdk macosx clang++" : "xcrun --sdk macosx clang") + arch;
#elif !defined(_WIN32)
        static std::mutex ccacheMutex;
        static int ccacheAvailable = -1;
        std::lock_guard<std::mutex> lock(ccacheMutex);
        if (ccacheAvailable < 0) {
            ccacheAvailable = (std::system("command -v ccache >/dev/null 2>&1") == 0) ? 1 : 0;
        }
        if (ccacheAvailable == 1) {
            return cxx ? "ccache g++" : "ccache gcc";
        }
        return cxx ? "g++" : "gcc";
#else
        return cxx ? "clang++" : "clang";
#endif
    }

    std::string posixScriptCompileDriver(const ScriptBuildConfig& config) {
        if (config.embeddedCompiler) return "embedded-cling";
        if (!config.crossCompilerDriver.empty()) {
            return "\"" + config.crossCompilerDriver + "\"";
        }
        return posixCompileDriver(true);
    }
    std::string posixScriptLinkDriver(const ScriptBuildConfig& config) {
        if (config.embeddedCompiler) return "embedded-cling";
        if (!config.crossCompilerDriver.empty()) {
            return "\"" + config.crossCompilerDriver + "\"";
        }
#if defined(__APPLE__)
        return posixCompileDriver(true);
#else
        return "g++";
#endif
    }

    const char* posixScriptModuleLinkFlags(const ScriptBuildConfig& config) {
#if defined(__APPLE__)
        if (config.crossCompilerDriver.empty() && !config.embeddedCompiler) {
            return " -dynamiclib -Wl,-undefined,dynamic_lookup";
        }
#else
        (void)config;
#endif
        return " -shared";
    }

    bool posixScriptCompilerSupportsNoGnuUnique() {
#if defined(_WIN32) || defined(__APPLE__)
        return false;
#else
        static std::mutex probeMutex;
        static int supported = -1;
        std::lock_guard<std::mutex> lock(probeMutex);
        if (supported < 0) {
            supported = (std::system("g++ -fno-gnu-unique -fsyntax-only -x c++ /dev/null "
                                     ">/dev/null 2>&1") == 0)
                            ? 1
                            : 0;
        }
        return supported == 1;
#endif
    }

    void appendPerModuleStoreFlags(std::ostringstream& cmd, const ScriptBuildConfig& config) {
        if (config.embeddedCompiler) return;
        if (!config.crossCompilerDriver.empty()) return;
        if (!posixScriptCompilerSupportsNoGnuUnique()) return;
        cmd << " -fno-gnu-unique";
    }

    const char* posixOptFlags(const ScriptBuildConfig& config) {
        return config.optimization == ScriptOptimizationLevel::Speed
                   ? " -O2"
                   : " -O0";
    }

    // MODULARITY_SCRIPT_<name>=0 switches one build accelerator off, for telling a toolchain
    // problem apart from a script problem. Anything else (or unset) leaves it on.
    bool scriptBuildFeatureEnabled(const char* envName) {
        const char* value = std::getenv(envName);
        return !(value && value[0] == '0' && value[1] == '\0');
    }

#if !defined(_WIN32)
    std::string runCaptureTrimmed(const std::string& command, int* exitCode = nullptr) {
        std::string output;
        FILE* pipe = popen(command.c_str(), "r");
        if (!pipe) {
            if (exitCode) *exitCode = -1;
            return output;
        }
        std::array<char, 256> buffer{};
        while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
            output += buffer.data();
        }
        const int status = pclose(pipe);
        if (exitCode) *exitCode = status;
        return trimCopy(output);
    }

    // Version and target of the compiler behind `driver`, run once per driver. It is part of
    // every compile signature: -MMD leaves system headers out of the .d files, so a compiler
    // or libstdc++ upgrade is otherwise invisible to the up-to-date check.
    std::string posixCompilerIdentity(const std::string& driver) {
        static std::mutex identityMutex;
        static auto* cache = new std::unordered_map<std::string, std::string>();
        std::lock_guard<std::mutex> lock(identityMutex);
        if (auto it = cache->find(driver); it != cache->end()) return it->second;
        // One query each: GCC prints only the first of -dumpfullversion/-dumpmachine and
        // clang only the last, so a combined call missed clang (Xcode, NDK) upgrades.
        std::string identity = runCaptureTrimmed("{ " + driver + " --version | head -n 1; " + driver +
                                                 " -dumpmachine; } 2>/dev/null");
        for (char& c : identity) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        cache->emplace(driver, identity);
        return identity;
    }

    // mold, then lld: either links a script module in about half the time GNU ld takes and
    // produces an equivalent shared object. Probed once by linking a throwaway module.
    const char* posixFastLinkerFlag() {
#if defined(__APPLE__)
        return "";
#else
        static std::once_flag probeOnce;
        static const char* flag = "";
        std::call_once(probeOnce, []() {
            if (!scriptBuildFeatureEnabled("MODULARITY_SCRIPT_FAST_LINKER")) return;
            std::error_code ec;
            const fs::path tempDir = fs::temp_directory_path(ec);
            if (ec) return;
            const fs::path probe = tempDir / ("modu-ld-probe-" + std::to_string(static_cast<long>(getpid())) + ".so");
            for (const char* candidate : {" -fuse-ld=mold", " -fuse-ld=lld"}) {
                const std::string command =
                    std::string("printf 'int modu_ld_probe(void){return 0;}\\n' | g++ -x c - -shared -fPIC") +
                    candidate + " -o " + quoteShellArgument(probe) + " >/dev/null 2>&1";
                const bool linked = std::system(command.c_str()) == 0 && fs::exists(probe, ec);
                fs::remove(probe, ec);
                if (linked) {
                    flag = candidate;
                    return;
                }
            }
        });
        return flag;
#endif
    }

    // ---------------------------------------------------------------------------------
    // Shared precompiled prefix for script translation units (GCC).
    //
    // Every generated wrapper opens with the same headers - ScriptRuntime.h, then for
    // transpiled ModuCPP the gen.cpp's leading ModuCPPScriptApi.h - and those headers are
    // ~95% of a typical script's compile time and most of its peak memory. The PCH holds
    // exactly that prefix, in that order, built with the script's own flags, so a TU
    // compiled with `-include <prefix>` sees the same declarations it would have parsed
    // itself. If the .gch is missing or does not match, GCC reads the header text instead.
    // ---------------------------------------------------------------------------------
    struct PosixPchPlan {
        std::string variant;
        fs::path header;
        fs::path gch;
        fs::path depFile;
        fs::path sigFile;
        std::string headerText;
        std::string signature;
        std::string buildCommand;
    };

    PosixPchPlan makePosixPchPlan(const fs::path& outDir, const std::string& variant,
                                  const std::vector<const char*>& headers,
                                  const std::string& plainDriver, const std::string& sharedFlags) {
        PosixPchPlan plan;
        plan.variant = variant;
        const fs::path dir = outDir / ".pch" / variant;
        plan.header = dir / "ModuScriptPCH.h";
        plan.gch = dir / "ModuScriptPCH.h.gch";
        plan.depFile = dir / "ModuScriptPCH.d";
        plan.sigFile = dir / "ModuScriptPCH.sig";
        std::ostringstream text;
        text << "// Generated by Modularity - do not edit. Precompiled prefix shared by script\n"
             << "// translation units: the exact headers their wrappers open with, in order.\n";
        for (const char* header : headers) text << "#include \"" << header << "\"\n";
        plan.headerText = text.str();
        plan.signature = "modu-pch-v1\n" + posixCompilerIdentity(plainDriver) + "\n" + sharedFlags + "\n" + plan.headerText;
        plan.buildCommand = plainDriver + " -pipe" + sharedFlags + " -x c++-header";
        return plan;
    }

    struct PosixPchState {
        std::mutex mutex;
        std::unordered_set<std::string> building;               // gch paths being built
        std::unordered_map<std::string, std::string> failedFor; // gch path -> signature that failed
    };
    PosixPchState& posixPchState() {
        // Never destroyed: a background prewarm may still be running at exit.
        static auto* state = new PosixPchState();
        return *state;
    }

    std::string readWholeFile(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) return std::string();
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    bool posixPchFresh(const PosixPchPlan& plan) {
        const auto gchTime = getFileWriteTime(plan.gch);
        if (!gchTime) return false;
        if (readWholeFile(plan.sigFile) != plan.signature) return false;
        const DependencyInfo deps = readDependencyInfo(plan.depFile);
        if (!deps.hasDepFile || deps.missingDependency || !deps.newestInput) return false;
        return *deps.newestInput <= *gchTime;
    }

    // True when plan.gch is current on return. Builds it when it is stale and no other thread
    // is already doing so. While another worker is building it this reports false straight
    // away, so the caller compiles without it instead of idling for the whole PCH build.
    bool ensurePosixPch(const PosixPchPlan& plan) {
        PosixPchState& state = posixPchState();
        const std::string key = plan.gch.lexically_normal().string();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (state.building.count(key) != 0) return false;
            if (posixPchFresh(plan)) return true;
            if (auto failed = state.failedFor.find(key);
                failed != state.failedFor.end() && failed->second == plan.signature) {
                return false;
            }
            state.building.insert(key);
        }

        std::error_code ec;
        fs::create_directories(plan.header.parent_path(), ec);
        std::string writeError;
        bool ok = !ec && writeTextFileIfChanged(plan.header, plan.headerText, writeError);
        const std::string suffix = ".tmp" + std::to_string(static_cast<long>(getpid())) + "." +
            std::to_string(static_cast<unsigned long long>(std::hash<std::thread::id>{}(std::this_thread::get_id())));
        const fs::path tmpGch = plan.gch.string() + suffix;
        const fs::path tmpDep = plan.depFile.string() + suffix;
        std::string output;
        if (ok) {
            const std::string command = plan.buildCommand + " " + quoteShellArgument(plan.header) +
                " -o " + quoteShellArgument(tmpGch) + " -MMD -MF " + quoteShellArgument(tmpDep) +
                " -MT " + quoteShellArgument(plan.gch) + " 2>&1";
            int status = 0;
            output = runCaptureTrimmed(command, &status);
            ok = status == 0 && fs::exists(tmpGch, ec);
        }
        if (ok) {
            // Dependencies first: a reader that sees the new .gch must also see its .d.
            fs::rename(tmpDep, plan.depFile, ec);
            if (!ec) fs::rename(tmpGch, plan.gch, ec);
            ok = !ec && writeTextFileIfChanged(plan.sigFile, plan.signature, writeError);
        }
        fs::remove(tmpGch, ec);
        fs::remove(tmpDep, ec);
        if (!ok) {
            // A half-written signature must not vouch for whatever .gch is left behind.
            fs::remove(plan.sigFile, ec);
            // stderr, not the script's log: the script still builds (from the headers), and
            // the diagnostics parser would report these lines against it.
            std::fprintf(stderr, "[ScriptCompiler] Precompiled header (%s) unavailable; scripts compile without it.\n%s\n",
                         plan.variant.c_str(), output.c_str());
        }

        std::lock_guard<std::mutex> lock(state.mutex);
        state.building.erase(key);
        if (ok) state.failedFor.erase(key);
        else state.failedFor[key] = plan.signature;
        return ok;
    }

    // A TU built against the PCH has a .d that stops at its own files; the headers it got
    // through the PCH are listed in the PCH's .d. Appending them keeps the TU's .d the
    // complete input list the up-to-date check (and the editor's dependency scan) reads.
    void mergePchDependencies(const fs::path& tuDepFile, const fs::path& pchDepFile) {
        const std::string pchDeps = readWholeFile(pchDepFile);
        std::string tuDeps = readWholeFile(tuDepFile);
        if (pchDeps.empty() || tuDeps.empty()) return;
        // The PCH target can be a path with an escaped space before the ':'.
        size_t colon = std::string::npos;
        for (size_t i = 0; i < pchDeps.size(); ++i) {
            if (pchDeps[i] == '\\') { ++i; continue; }
            if (pchDeps[i] == ':' && (i + 1 >= pchDeps.size() || std::isspace(static_cast<unsigned char>(pchDeps[i + 1])))) {
                colon = i;
                break;
            }
        }
        if (colon == std::string::npos) return;
        std::string list = pchDeps.substr(colon + 1);
        while (!list.empty() && std::isspace(static_cast<unsigned char>(list.back()))) list.pop_back();
        while (!tuDeps.empty() && std::isspace(static_cast<unsigned char>(tuDeps.back()))) tuDeps.pop_back();
        if (list.empty()) return;
        std::string merged = tuDeps + " \\\n" + list + "\n";
        std::ofstream out(tuDepFile, std::ios::binary | std::ios::trunc);
        if (out.is_open()) out << merged;
    }

    // The leading #include of transpiled source, skipping comments and blank lines.
    bool transpiledSourceOpensWithModuCppApi(const std::string& source) {
        size_t pos = 0;
        while (pos < source.size()) {
            size_t lineEnd = source.find('\n', pos);
            if (lineEnd == std::string::npos) lineEnd = source.size();
            const std::string line = trimCopy(source.substr(pos, lineEnd - pos));
            pos = lineEnd + 1;
            if (line.empty() || line.rfind("//", 0) == 0) continue;
            return line == "#include \"ModuCPPScriptApi.h\"";
        }
        return false;
    }
#endif

    void appendExtraCompileFlags(std::ostringstream& cmd, const ScriptBuildConfig& config) {
        for (const std::string& flag : config.extraCompileFlags) cmd << " " << flag;
    }
    void appendExtraLinkFlags(std::ostringstream& cmd, const ScriptBuildConfig& config) {
        for (const std::string& flag : config.extraLinkFlags) cmd << " " << flag;
    }

    // loadConfig's discovery reaches the same engine roots from several starting points
    // (config dir, cwd, exe dir), so a project's list repeats most of them. Only the first
    // occurrence changes the search order; the repeats cost a stat per #include per entry.
    std::vector<fs::path> uniqueIncludeDirsOf(const ScriptBuildConfig& config) {
        std::vector<fs::path> unique;
        std::unordered_set<std::string> seen;
        unique.reserve(config.includeDirs.size());
        for (const auto& inc : config.includeDirs) {
            if (seen.insert(inc.lexically_normal().string()).second) unique.push_back(inc);
        }
        return unique;
    }

    // Everything a posix compile line carries between the driver and its file arguments.
    std::string posixSharedCompileFlags(const ScriptBuildConfig& config, const std::string& cppStandardFlag) {
        std::ostringstream flags;
        flags << " -std=" << cppStandardFlag << " -fPIC -g" << posixOptFlags(config);
        appendPerModuleStoreFlags(flags, config);
        appendExtraCompileFlags(flags, config);
        for (const auto& inc : uniqueIncludeDirsOf(config)) {
            flags << " -I\"" << inc.string() << "\"";
        }
        for (const auto& def : config.defines) {
            std::string escaped = def;
            for (size_t pos = 0; pos < escaped.size(); ++pos) {
                if (escaped[pos] == '"') {
                    escaped.insert(pos, "\\");
                    ++pos;
                }
            }
            flags << " -D\"" << escaped << "\"";
        }
        return flags.str();
    }
    // why does windows need all of this :sob:
#if defined(_WIN32)
    std::string getEnvValue(const char* name) {
        const char* value = std::getenv(name);
        return value ? std::string(value) : std::string();
    }

    std::wstring utf8ToWide(const std::string& value) {
        if (value.empty()) return std::wstring();

        int len = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
        if (len <= 0) return std::wstring(value.begin(), value.end());

        std::wstring wide(static_cast<size_t>(len) - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, wide.data(), len);
        return wide;
    }

    fs::path getCommandProcessorPath() {
        std::string comspec = getEnvValue("ComSpec");
        if (!comspec.empty()) {
            return fs::path(comspec);
        }

        wchar_t buffer[MAX_PATH];
        UINT len = GetSystemDirectoryW(buffer, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return fs::path(L"cmd.exe");
        }
        return fs::path(buffer) / "cmd.exe";
    }

    bool runWindowsShellCommand(const std::string& command, std::string& output, int& exitCode) {
        output.clear();
        exitCode = -1;
        if (command.empty()) return false;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE readPipe = nullptr;
        HANDLE writePipe = nullptr;
        if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
            return false;
        }
        if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(readPipe);
            CloseHandle(writePipe);
            return false;
        }

        HANDLE stdinHandle = GetStdHandle(STD_INPUT_HANDLE);
        if (stdinHandle == INVALID_HANDLE_VALUE) {
            stdinHandle = nullptr;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = stdinHandle;
        si.hStdOutput = writePipe;
        si.hStdError = writePipe;

        PROCESS_INFORMATION pi{};
        const fs::path cmdPath = getCommandProcessorPath();
        std::wstring commandLine = L"\"";
        commandLine += cmdPath.wstring();
        commandLine += L"\" /d /s /c \"";
        commandLine += utf8ToWide(command);
        commandLine += L"\"";

        std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
        mutableCommand.push_back(L'\0');

        BOOL launched = CreateProcessW(
            nullptr,
            mutableCommand.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW | (gBackgroundBuildThread ? BELOW_NORMAL_PRIORITY_CLASS : 0),
            nullptr,
            nullptr,
            &si,
            &pi
        );

        CloseHandle(writePipe);
        writePipe = nullptr;

        if (!launched) {
            DWORD lastError = GetLastError();
            CloseHandle(readPipe);
            std::ostringstream ss;
            ss << "CreateProcessW failed with Windows error " << lastError << ": " << command;
            output = ss.str();
            return false;
        }

        std::array<char, 4096> buffer{};
        DWORD bytesRead = 0;
        while (ReadFile(readPipe, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr) &&
               bytesRead > 0) {
            output.append(buffer.data(), bytesRead);
        }

        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD processExitCode = 0;
        if (!GetExitCodeProcess(pi.hProcess, &processExitCode)) {
            processExitCode = static_cast<DWORD>(-1);
        }

        exitCode = static_cast<int>(processExitCode);

        CloseHandle(readPipe);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

    std::string runCapture(const std::string& command) {
        std::string output;
        int exitCode = 0;
        if (!runWindowsShellCommand(command, output, exitCode)) {
            return std::string();
        }
        return output;
    }

    std::string findVsDevCmd() {
        static std::mutex resolveMutex;
        static bool resolved = false;
        static std::string cachedPath;
        std::lock_guard<std::mutex> lock(resolveMutex);
        if (resolved) return cachedPath;
        resolved = true;

        std::string vsInstall = getEnvValue("VSINSTALLDIR");
        if (!vsInstall.empty()) {
            fs::path candidate = fs::path(vsInstall) / "Common7" / "Tools" / "VsDevCmd.bat";
            if (fs::exists(candidate)) {
                cachedPath = candidate.string();
                return cachedPath;
            }
        }

        const std::string clPath = findVsTool("cl.exe");
        if (!clPath.empty()) {
            std::error_code ec;
            fs::path candidate = fs::path(clPath).parent_path();
            for (int depth = 0; depth < 8 && !candidate.empty(); ++depth) {
                fs::path devCmd = candidate / "Common7" / "Tools" / "VsDevCmd.bat";
                if (fs::exists(devCmd, ec)) {
                    cachedPath = devCmd.string();
                    return cachedPath;
                }
                fs::path parent = candidate.parent_path();
                if (parent == candidate) break;
                candidate = parent;
            }
        }

        std::string programFilesX86 = getEnvValue("ProgramFiles(x86)");
        if (programFilesX86.empty()) {
            programFilesX86 = getEnvValue("ProgramFiles");
        }
        if (programFilesX86.empty()) return std::string();

        fs::path vswhere = fs::path(programFilesX86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
        if (!fs::exists(vswhere)) return std::string();

        std::ostringstream cmd;
        cmd << "\"" << vswhere.string() << "\" -latest -products * "
            << "-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 "
            << "-property installationPath";
        std::string installPath = trimCopy(runCapture(cmd.str()));
        if (installPath.empty()) return std::string();

        fs::path devCmd = fs::path(installPath) / "Common7" / "Tools" / "VsDevCmd.bat";
        if (fs::exists(devCmd)) {
            cachedPath = devCmd.string();
            return cachedPath;
        }
        return std::string();
    }

    // well, that's one way to make VS Harder to implement, For God's Sake, MICROSOFT!!!!
    std::string findVsTool(const char* toolName) {
        static std::mutex cacheMutex;
        static std::unordered_map<std::string, std::string> cache;
        const std::string cacheKey = toolName ? std::string(toolName) : std::string();
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (auto it = cache.find(cacheKey); it != cache.end()) {
            return it->second;
        }

        std::string programFilesX86 = getEnvValue("ProgramFiles(x86)");
        if (programFilesX86.empty()) {
            programFilesX86 = getEnvValue("ProgramFiles");
        }
        if (programFilesX86.empty()) return std::string();

        fs::path vswhere = fs::path(programFilesX86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
        if (fs::exists(vswhere)) {
            std::ostringstream cmd;
            cmd << "\"" << vswhere.string() << "\" -latest -products * "
                << "-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 "
                << "-find \"VC\\Tools\\MSVC\\**\\bin\\Hostx64\\x64\\" << toolName << "\"";
            std::string found = trimCopy(runCapture(cmd.str()));
            if (!found.empty() && fs::exists(found)) {
                cache.emplace(cacheKey, found);
                return found;
            }
        }

        std::string vsInstall = getEnvValue("VSINSTALLDIR");
        if (!vsInstall.empty()) {
            fs::path fallback = fs::path(vsInstall) / "VC" / "Tools" / "MSVC";
            if (fs::exists(fallback)) {
                for (const auto& entry : fs::directory_iterator(fallback)) {
                    if (!entry.is_directory()) continue;
                    fs::path candidate = entry.path() / "bin" / "Hostx64" / "x64" / toolName;
                    if (fs::exists(candidate)) {
                        cache.emplace(cacheKey, candidate.string());
                        return candidate.string();
                    }
                }
            }
        }
        return std::string();
    }

    std::string applyToolOverride(const std::string& command, const char* toolName,
                                  const std::string& toolPath) {
        if (toolPath.empty()) return command;
        std::string prefix = std::string(toolName) + " ";
        if (command.rfind(prefix, 0) != 0) return command;
        std::ostringstream replaced;
        replaced << "\"" << toolPath << "\" " << command.substr(prefix.size());
        return replaced.str();
    }

    bool includeEnvHasStandardLibrary() {
        const std::string includeEnv = getEnvValue("INCLUDE");
        if (includeEnv.empty()) return false;

        size_t start = 0;
        while (start <= includeEnv.size()) {
            const size_t end = includeEnv.find(';', start);
            std::string rawPart = (end == std::string::npos)
                ? includeEnv.substr(start)
                : includeEnv.substr(start, end - start);
            const std::string part = trimCopy(rawPart);
            if (!part.empty()) {
                std::error_code ec;
                const fs::path includePath = fs::path(part);
                if (fs::exists(includePath / "algorithm", ec) ||
                    fs::exists(includePath / "vector", ec) ||
                    fs::exists(includePath / "string", ec)) {
                    return true;
                }
            }

            if (end == std::string::npos) break;
            start = end + 1;
        }

        return false;
    }

    void importVsDevEnvironmentOnce() {
        static std::once_flag onceFlag;
        std::call_once(onceFlag, []() {
            if (includeEnvHasStandardLibrary()) return;
            const std::string vsDevCmd = findVsDevCmd();
            if (vsDevCmd.empty()) return;

            std::ostringstream command;
            command << "call \"" << vsDevCmd
                    << "\" -arch=x64 -host_arch=x64 >nul && set";

            const std::string captured = runCapture(command.str());
            if (captured.empty()) return;

            int imported = 0;
            std::istringstream lines(captured);
            std::string entry;
            while (std::getline(lines, entry)) {
                while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r')) {
                    entry.pop_back();
                }
                const size_t equals = entry.find('=');
                if (equals == std::string::npos || equals == 0) continue;
                const std::string key = entry.substr(0, equals);
                const std::string value = entry.substr(equals + 1);
                _putenv_s(key.c_str(), value.c_str());
                SetEnvironmentVariableA(key.c_str(), value.c_str());
                ++imported;
            }

            if (imported > 0) {
                std::fprintf(stderr,
                             "[ScriptCompiler] Imported %d MSVC environment variables from "
                             "VsDevCmd once; compiles and links now skip it.\n",
                             imported);
            }
        });
    }

    bool msvcEnvironmentReady() {
        static bool ready = false;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, []() {
            ready = includeEnvHasStandardLibrary();
        });
        return ready;
    }

    const char* msvcOptFlags(const ScriptBuildConfig& config) {
        return config.optimization == ScriptOptimizationLevel::Speed
                   ? " /O2 /Gy"
                   : " /Od";
    }

    std::string ensureScriptPrecompiledHeader(const fs::path& outDir,
                                              const std::string& sharedFlags);

    std::mutex gPchMutex;
    std::string gPchSignature;
    std::string gPchFlags;
    std::string gPchObject;

    std::string scriptPrecompiledHeaderObject() {
        std::lock_guard<std::mutex> lock(gPchMutex);
        return gPchObject;
    }

    std::string wrapWithVsDevCmdIfNeeded(const std::string& command) {
        importVsDevEnvironmentOnce();
        if (msvcEnvironmentReady()) return command;

        std::string vsDevCmd = findVsDevCmd();
        if (vsDevCmd.empty()) return command;

        std::ostringstream wrapped;
        wrapped << "call \""
                << vsDevCmd
                << "\" -arch=x64 -host_arch=x64 >nul && "
                << command;
        return wrapped.str();
    }

    std::string ensureScriptPrecompiledHeader(const fs::path& outDir,
                                              const std::string& sharedFlags) {
        if (outDir.empty()) return std::string();

        std::lock_guard<std::mutex> lock(gPchMutex);

        const fs::path pchDir = outDir / ".pch";
        const fs::path headerPath = pchDir / "ModuScriptPCH.h";
        const fs::path sourcePath = pchDir / "ModuScriptPCH.cpp";
        const fs::path pchPath = pchDir / "ModuScript.pch";
        const fs::path objPath = pchDir / "ModuScriptPCH.obj";
        const fs::path rspPath = pchDir / "ModuScriptPCH.rsp";
        const fs::path sigPath = pchDir / "ModuScriptPCH.sig";
        // outDir is folded in because gPchSignature is process-global while the .pch
        // lives per project. Without it, opening a second project whose compile flags
        // happen to match reuses the first project's cached flags, pointing /Fp at a
        // .pch belonging to a project that is no longer open.
        const std::string signature =
            outDir.string() + "|" + sharedFlags + scriptSdkHeaderSignature(sharedFlags);

        std::error_code ec;
        // A matching signature says the PCH *would* be built the same way - not that it
        // is still on disk. gPchSignature is process-global and survives the .pch being
        // deleted underneath a running editor, which is exactly what the escape hatch
        // for a stale PCH tells you to do. Returning /Yu /Fp flags for a file that is
        // gone then fails every single script with
        //     fatal error C1083: Cannot open precompiled header file
        // naming a path that plainly does not exist. So verify the artifact, not just
        // the signature, and fall through to rebuild when it is missing.
        if (signature == gPchSignature && fs::exists(pchPath, ec) && !ec) {
            return gPchFlags;
        }
        ec.clear();

        fs::create_directories(pchDir, ec);
        if (ec) return std::string();

        auto makePchFlags = [&]() {
            return "/I\"" + pchDir.string() + "\" /Yu\"ModuScriptPCH.h\" /Fp\"" +
                   pchPath.string() + "\" /FI\"ModuScriptPCH.h\"";
        };

        auto readFile = [](const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            if (!in.is_open()) return std::string();
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        };

        const bool pchPresent = fs::exists(pchPath, ec) && !ec;
        if (pchPresent && readFile(sigPath) == signature) {
            gPchSignature = signature;
            gPchFlags = makePchFlags();
            gPchObject = objPath.string();
            return gPchFlags;
        }

        {
            std::ofstream header(headerPath, std::ios::trunc);
            if (!header.is_open()) return std::string();
            header << "// Generated by Modularity. Shared precompiled header for ModuCPP scripts.\n"
                   << "#pragma once\n"
                   << "#include \"ModuCPPScriptApi.h\"\n"
                   << "#include \"ModuCPPExperimentalScriptApi.h\"\n"
                   << "#include \"ModuEngineScriptApi.h\"\n";
        }
        {
            std::ofstream source(sourcePath, std::ios::trunc);
            if (!source.is_open()) return std::string();
            source << "#include \"" << headerPath.filename().string() << "\"\n";
        }

        std::ostringstream pchRsp;
        pchRsp << sharedFlags
               << " /Yc\"ModuScriptPCH.h\" /Fp\"" << pchPath.string() << "\""
               << " /I\"" << pchDir.string() << "\""
               << " /c \"" << sourcePath.string() << "\" /Fo\"" << objPath.string() << "\"";
        {
            std::ofstream rsp(rspPath, std::ios::trunc);
            if (!rsp.is_open()) return std::string();
            rsp << pchRsp.str();
        }

        std::string buildOutput;
        int exitCode = -1;
        const std::string buildCmd =
            wrapWithVsDevCmdIfNeeded("cl @\"" + rspPath.string() + "\"");
        const bool ran = runWindowsShellCommand(buildCmd, buildOutput, exitCode);
        if (!ran || exitCode != 0 || !fs::exists(pchPath, ec) || ec) {
            std::fprintf(stderr,
                         "[ScriptCompiler] Precompiled header unavailable; scripts will compile "
                         "without it.\n%s\n",
                         buildOutput.c_str());
            gPchSignature.clear();
            gPchFlags.clear();
            gPchObject.clear();
            return std::string();
        }

        {
            std::ofstream sig(sigPath, std::ios::trunc);
            if (sig.is_open()) sig << signature;
        }
        gPchSignature = signature;
        gPchFlags = makePchFlags();
        gPchObject = objPath.string();
        return gPchFlags;
    }
#endif
}

std::vector<fs::path> ScriptCompiler::readDependencyList(const fs::path& depFile) {
    std::vector<fs::path> paths;
    if (const auto tokens = readDependencyTokens(depFile)) {
        paths.reserve(tokens->size());
        for (const std::string& token : *tokens) paths.emplace_back(token);
    }
    return paths;
}

void ScriptCompiler::prewarmToolchainEnvironment() {
#if defined(_WIN32)
    importVsDevEnvironmentOnce();
    (void)msvcEnvironmentReady();
#endif
}

void ScriptCompiler::prewarmProjectBuild(const ScriptBuildConfig& config, std::string* log) const {
    // The transpiler's regexes are function statics compiled on first use - a few hundred
    // milliseconds on a fast desktop, seconds on a low-end laptop - which otherwise lands
    // on the first script compile of every session.
    static std::once_flag transpilerWarm;
    std::call_once(transpilerWarm, []() {
        static const char* kSample =
            "add ModuCPP;\n"
            "add ModuEngine;\n"
            "add ModuInput;\n"
            "public class ModuPrewarm : ModuNode {\n"
            "    [Header(\"Prewarm\")]\n"
            "    [Range(0.0f, 10.0f)] public float speed = 1.0f;\n"
            "    public SceneObj target;\n"
            "    public SceneObj[] items;\n"
            "    public string label = \"x\";\n"
            "    private int counter = 0;\n"
            "    void Begin() { counter = 0; }\n"
            "    void TickUpdate() {\n"
            "        if (target) { counter += 1; }\n"
            "        each items.state(true);\n"
            "        AddLog($\"{counter}\");\n"
            "    }\n"
            "    OnCollideEnter(Col other) { counter = 2; }\n"
            "}\n";
        try {
            ModuCPPTranspileResult result;
            std::string error;
            ModuCPPTranspiler().transpile("ModuPrewarm.moducpp", kSample, result, error);
        } catch (...) {
        }
    });

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
    if (config.embeddedCompiler || !config.crossCompilerDriver.empty() || config.outDir.empty()) return;
    if (!scriptBuildFeatureEnabled("MODULARITY_SCRIPT_PCH")) return;
    const std::string sharedFlags = posixSharedCompileFlags(config, compilerCppStandardFlag(config.cppStandard));
    const PosixPchPlan plan = makePosixPchPlan(config.outDir, "moducpp", {"ScriptRuntime.h", "ModuCPPScriptApi.h"},
                                               "g++", sharedFlags);
    const bool ready = ensurePosixPch(plan);
    if (log) *log += std::string("Script PCH (moducpp) ") + (ready ? "ready" : "unavailable") + "\n";
#else
    (void)config;
    (void)log;
#endif
}

std::string ScriptCompiler::trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
        start++;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        end--;
    }
    return value.substr(start, end - start);
}

std::string ScriptCompiler::escapeDefine(const std::string& def) {
    std::string escaped;
    escaped.reserve(def.size());
    for (char c : def) {
        if (c == '"') {
            escaped += "\\\"";
        } else {
            escaped += c;
        }
    }
    return escaped;
}

bool ScriptCompiler::loadConfig(const fs::path& configPath, ScriptBuildConfig& outConfig,
                                std::string& error) const {
    outConfig = ScriptBuildConfig();

    if (!fs::exists(configPath)) {
        error = "Config file not found: " + configPath.string();
        return false;
    }

    std::ifstream file(configPath);
    if (!file.is_open()) {
        error = "Unable to open config file: " + configPath.string();
        return false;
    }

    fs::path baseDir = configPath.parent_path();
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(file, line)) {
        lineNumber++;
        std::string cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == '#') continue;

        size_t pos = cleaned.find('=');
        if (pos == std::string::npos) continue;

        std::string key = trim(cleaned.substr(0, pos));
        std::string value = trim(cleaned.substr(pos + 1));

        if (key == "cppStandard") {
            outConfig.cppStandard = canonicalizeCppStandard(value);
        } else if (key == "optimization") {
            std::string lowered = value;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lowered == "none" || lowered == "off" || lowered == "0" || lowered == "debug") {
                outConfig.optimization = ScriptOptimizationLevel::None;
            } else if (lowered == "speed" || lowered == "on" || lowered == "2" || lowered == "release") {
                outConfig.optimization = ScriptOptimizationLevel::Speed;
            }
        } else if (key == "scriptsDir") {
            outConfig.scriptsDir = makeAbsolute(baseDir, value);
        } else if (key == "outDir") {
            outConfig.outDir = makeAbsolute(baseDir, value);
        } else if (key == "includeDir") {
            outConfig.includeDirs.push_back(makeAbsolute(baseDir, value));
        } else if (key == "define") {
            outConfig.defines.push_back(value);
        } else if (key == "linux.linkLib") {
            outConfig.linuxLinkLibs.push_back(value);
        } else if (key == "win.linkLib") {
            outConfig.windowsLinkLibs.push_back(value);
        } else {
            // Ignore unknown keys for now
        }
    }

    outConfig.scriptsDir = makeAbsolute(baseDir, outConfig.scriptsDir);
    outConfig.outDir = makeAbsolute(baseDir, outConfig.outDir);
    for (auto& dir : outConfig.includeDirs) {
        dir = makeAbsolute(baseDir, dir);
    }

    // Heuristic: auto-add engine include roots if ScriptRuntime.h is discoverable nearby.
    auto tryAddEngineRoot = [&](const fs::path& start) {
        std::error_code ec;
        auto addIfExists = [&](const fs::path& p) {
            if (p.empty()) return;
            if (fs::exists(p, ec)) {
                outConfig.includeDirs.push_back(p);
            }
        };
        fs::path candidate = start;
        for (int depth = 0; depth < 5 && !candidate.empty(); ++depth) {
            if (fs::exists(candidate / "src" / "ScriptRuntime.h", ec)) {
                addIfExists(candidate / "src");
                addIfExists(candidate / "include");
                addIfExists(candidate / "src/ThirdParty");
                addIfExists(candidate / "src/ThirdParty/glm");
                addIfExists(candidate / "src/ThirdParty/glad");
                addIfExists(candidate / "src/ThirdParty/ModuGUI");
                addIfExists(candidate / "src/ThirdParty/ModuGUI/backends");

                // Assimp headers live under include/, and generated config/revision headers
                // are emitted under build/*/src/ThirdParty/assimp/include.
                addIfExists(candidate / "src/ThirdParty/assimp/include");
                const fs::path devBuildDir = ModularityDevBuildDir(candidate);
                addIfExists(devBuildDir / "src/ThirdParty/assimp/include");
                addIfExists(devBuildDir / "player-cache/src/ThirdParty/assimp/include");
                return true;
            }
            candidate = candidate.parent_path();
        }
        return false;
    };

    tryAddEngineRoot(configPath.parent_path());
    tryAddEngineRoot(fs::current_path());
    tryAddEngineRoot(fs::current_path().parent_path());
    addBundledScriptSdkIncludeRoots(configPath.parent_path(), outConfig);
    addBundledScriptSdkIncludeRoots(fs::current_path(), outConfig);
    addBundledScriptSdkIncludeRoots(fs::current_path().parent_path(), outConfig);
    if (auto exe = Modularity::CurrentExecutablePath(); !exe.empty()) {
        tryAddEngineRoot(exe.parent_path());
        tryAddEngineRoot(exe.parent_path().parent_path());
        addBundledScriptSdkIncludeRoots(exe.parent_path(), outConfig);
        addBundledScriptSdkIncludeRoots(exe.parent_path().parent_path(), outConfig);
    }

    return true;
}

std::string ScriptCompiler::formatLinkFlag(const std::string& lib) {
    if (lib.rfind("-l", 0) == 0 || lib.rfind("-L", 0) == 0) return lib;
    if (lib.find('/') != std::string::npos || lib.find('\\') != std::string::npos) {
        return "\"" + lib + "\"";
    }
    return "-l" + lib;
}

bool ScriptCompiler::makeCommands(const ScriptBuildConfig& config, const fs::path& scriptPath,
                                  ScriptBuildCommands& outCommands, std::string& error) const {
    outCommands = ScriptBuildCommands{};
    if (!fs::exists(scriptPath)) {
        error = "Script file not found: " + scriptPath.string();
        return false;
    }

    std::error_code ec;
    fs::path scriptAbs = fs::absolute(scriptPath, ec);
    if (ec) scriptAbs = scriptPath;

    fs::path relToScripts;
    relToScripts = fs::relative(scriptAbs, config.scriptsDir, ec);
    if (ec) {
        relToScripts.clear();
    }

    auto hasDotDot = [](const fs::path& path) {
        for (const auto& part : path) {
            if (part == "..") return true;
        }
        return false;
    };
    if (relToScripts.empty() || relToScripts.is_absolute() || hasDotDot(relToScripts)) {
        relToScripts.clear();
    }

    fs::path relativeParent = relToScripts.has_parent_path() ? relToScripts.parent_path() : fs::path();
    std::string extLower = scriptAbs.extension().string();
    std::transform(extLower.begin(), extLower.end(), extLower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool isMakoSource = extLower == ".mko" || extLower == ".modumako";
    std::string baseName = NativeScriptArtifactStem(scriptAbs);
#ifdef _WIN32
    const bool msvcTarget = config.crossCompilerDriver.empty() && !config.embeddedCompiler;
    const std::string cppStandardFlag = msvcTarget
        ? compilerCppStandardFlag(config.cppStandard) : canonicalizeCppStandard(config.cppStandard);
#else
    const bool msvcTarget = false;
    const std::string cppStandardFlag = compilerCppStandardFlag(config.cppStandard);
#endif
    fs::path objectPath = config.outDir / relativeParent / (baseName + ".o");
    fs::path secondaryObjectPath;
    fs::path dependencyPath;
    fs::path secondaryDependencyPath;

    fs::path binaryPath = config.outDir / relativeParent;
    if (msvcTarget) {
        objectPath = config.outDir / relativeParent / (baseName + ".obj");
        binaryPath /= baseName + ".dll";
        outCommands.linkBinaryPath = config.outDir / ".staging" / relativeParent / (baseName + ".dll");
    } else {
#if defined(__APPLE__)
        const char* extension = config.crossCompilerDriver.empty() && !config.embeddedCompiler
            ? NativeScriptArtifactExtension() : ".so";
#else
        const char* extension = ".so";
#endif
        binaryPath /= baseName + extension;
        outCommands.linkBinaryPath = config.outDir / ".staging" / relativeParent / (baseName + extension);
        dependencyPath = config.outDir / relativeParent / (baseName + ".d");
    }

    bool isCSource = extLower == ".c";

    // Build a lightweight wrapper that exposes expected entry points with C linkage and optional deltaTime.
    auto readFileToString = [](const fs::path& path, std::string& contents) -> bool {
        std::ifstream f(path);
        if (!f.is_open()) return false;
        std::ostringstream ss;
        ss << f.rdbuf();
        contents = ss.str();
        return true;
    };

    struct FunctionSpec {
        bool present = false;
        bool takesDelta = false;
        bool takesContext = false;
    };

    auto isIdentifierChar = [](char c) {
        const unsigned char uc = static_cast<unsigned char>(c);
        return std::isalnum(uc) != 0 || c == '_';
    };
    auto skipWhitespace = [](const std::string& text, size_t pos) {
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
            ++pos;
        }
        return pos;
    };
    auto trimLocal = [](const std::string& value) {
        size_t start = 0;
        while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])) != 0) {
            ++start;
        }
        size_t end = value.size();
        while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
            --end;
        }
        return value.substr(start, end - start);
    };
    auto findMatchingParenLocal = [](const std::string& text, size_t openPos) {
        if (openPos >= text.size() || text[openPos] != '(') return std::string::npos;
        int depth = 0;
        bool inString = false;
        bool inChar = false;
        bool escaped = false;
        for (size_t i = openPos; i < text.size(); ++i) {
            const char c = text[i];
            if (inString || inChar) {
                if (escaped) {
                    escaped = false;
                } else if (c == '\\') {
                    escaped = true;
                } else if ((inString && c == '"') || (inChar && c == '\'')) {
                    inString = false;
                    inChar = false;
                }
                continue;
            }
            if (c == '"') {
                inString = true;
                continue;
            }
            if (c == '\'') {
                inChar = true;
                continue;
            }
            if (c == '(') {
                ++depth;
                continue;
            }
            if (c == ')') {
                --depth;
                if (depth == 0) return i;
            }
        }
        return std::string::npos;
    };
    auto splitTopLevelCommas = [&](const std::string& text) {
        std::vector<std::string> parts;
        size_t start = 0;
        int parenDepth = 0;
        int angleDepth = 0;
        int bracketDepth = 0;
        bool inString = false;
        bool inChar = false;
        bool escaped = false;
        for (size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (inString || inChar) {
                if (escaped) {
                    escaped = false;
                } else if (c == '\\') {
                    escaped = true;
                } else if ((inString && c == '"') || (inChar && c == '\'')) {
                    inString = false;
                    inChar = false;
                }
                continue;
            }
            if (c == '"') {
                inString = true;
                continue;
            }
            if (c == '\'') {
                inChar = true;
                continue;
            }
            if (c == '(') ++parenDepth;
            else if (c == ')') parenDepth = std::max(0, parenDepth - 1);
            else if (c == '[') ++bracketDepth;
            else if (c == ']') bracketDepth = std::max(0, bracketDepth - 1);
            else if (c == '<') ++angleDepth;
            else if (c == '>') angleDepth = std::max(0, angleDepth - 1);
            else if (c == ',' && parenDepth == 0 && angleDepth == 0 && bracketDepth == 0) {
                parts.push_back(trimLocal(text.substr(start, i - start)));
                start = i + 1;
            }
        }
        parts.push_back(trimLocal(text.substr(start)));
        return parts;
    };

    auto detectFunction = [&](const std::string& source, const std::string& name,
                              const std::string& contextPattern) -> FunctionSpec {
        FunctionSpec spec;
        const std::string contextType =
            contextPattern.find("ModuScriptContext") != std::string::npos
                ? "ModuScriptContext"
                : "ScriptContext";

        size_t cursor = 0;
        while (cursor < source.size()) {
            const size_t namePos = source.find(name, cursor);
            if (namePos == std::string::npos) break;
            const size_t nameEnd = namePos + name.size();
            if ((namePos > 0 && isIdentifierChar(source[namePos - 1])) ||
                (nameEnd < source.size() && isIdentifierChar(source[nameEnd]))) {
                cursor = nameEnd;
                continue;
            }

            const size_t openParen = skipWhitespace(source, nameEnd);
            if (openParen >= source.size() || source[openParen] != '(') {
                cursor = nameEnd;
                continue;
            }

            const size_t lineStart = source.rfind('\n', namePos);
            const size_t prefixStart = lineStart == std::string::npos ? 0 : lineStart + 1;
            const std::string beforeName = trimLocal(source.substr(prefixStart, namePos - prefixStart));
            auto endsWithReturnType = [&](const std::string& returnType) {
                if (beforeName == returnType) return true;
                if (beforeName.size() <= returnType.size() ||
                    beforeName.compare(beforeName.size() - returnType.size(),
                                       returnType.size(), returnType) != 0) {
                    return false;
                }
                return std::isspace(static_cast<unsigned char>(
                           beforeName[beforeName.size() - returnType.size() - 1])) != 0;
            };
            // Native hooks are often declared with linkage/export qualifiers,
            // e.g. `extern "C" MODULARITY_SCRIPT_EXPORT void Script_OnInspector(...)`.
            // Treat any line prefix ending in the supported void return form as
            // a hook declaration so the generated wrapper always exports it.
            if (!endsWithReturnType("void") && !endsWithReturnType("void IEnum")) {
                cursor = nameEnd;
                continue;
            }

            const size_t closeParen = findMatchingParenLocal(source, openParen);
            if (closeParen == std::string::npos) {
                cursor = nameEnd;
                continue;
            }

            FunctionSpec candidate;
            candidate.present = true;
            const std::string paramsText = source.substr(openParen + 1, closeParen - openParen - 1);
            for (const std::string& param : splitTopLevelCommas(paramsText)) {
                if (param.empty()) continue;
                if (param.find(contextType) != std::string::npos &&
                    (param.find('&') != std::string::npos || param.find('*') != std::string::npos)) {
                    candidate.takesContext = true;
                }
                if (param.find("float") != std::string::npos ||
                    param.find("double") != std::string::npos) {
                    candidate.takesDelta = true;
                }
            }
            return candidate;
        }
        return spec;
    };

    fs::path authoringSourcePath = scriptAbs;
    if (isMakoSource) {
        const std::optional<fs::path> makoCompiler = findMakoCompiler();
        if (!makoCompiler) {
            error = "ModuMAKO compiler not found. Install 'mko' on PATH or set MODUMAKO_COMPILER.";
            return false;
        }

        authoringSourcePath = config.outDir / relativeParent /
            (scriptAbs.stem().string() + ".modumako.gen.moducpp");
        std::error_code makoDirError;
        fs::create_directories(authoringSourcePath.parent_path(), makoDirError);
        if (makoDirError) {
            error = "Unable to create ModuMAKO output directory: " + makoDirError.message();
            return false;
        }

        std::string makoLog;
        const std::string makoCommand = quoteShellArgument(*makoCompiler) + " modumako " +
                                        quoteShellArgument(scriptAbs) + " -o " +
                                        quoteShellArgument(authoringSourcePath) + " 2>&1";
        if (!runCommand(makoCommand, makoLog)) {
            error = "ModuMAKO transpile failed" +
                    (makoLog.empty() ? std::string(".") : std::string(":\n") + makoLog);
            return false;
        }
    }

    std::string scriptSource;
    if (!readFileToString(authoringSourcePath, scriptSource)) {
        error = "Unable to read script file: " + authoringSourcePath.string();
        return false;
    }

    fs::path transpiledPath;
    fs::path compileSourcePath = scriptAbs;
    bool transpiledModuCpp = false;
    if (ModuCPPTranspiler::shouldTranspile(authoringSourcePath, scriptSource)) {
        ModuCPPTranspileResult transpiled;
        // An unchanged script reuses its last transpile: same source, same transpiler build
        // and language packs, and every filesystem lookup the output depended on still
        // answering the same. That is the whole of what the output is a function of.
        const fs::path transpileCachePath = config.outDir / relativeParent / (baseName + ".transpile.cache");
        const std::string transpileIdentity = scriptBuildFeatureEnabled("MODULARITY_SCRIPT_TRANSPILE_CACHE")
            ? ModuCPPTranspiler::cacheIdentity() : std::string();
        std::string transpileKey;
        bool transpileCacheHit = false;
        if (!transpileIdentity.empty()) {
            const std::string keyMaterial = transpileIdentity + "\n" +
                authoringSourcePath.lexically_normal().string() + "\n" + scriptSource;
            transpileKey = std::to_string(std::hash<std::string>{}(keyMaterial)) + "-" +
                           std::to_string(fnv1a64(keyMaterial)) + "-" + std::to_string(scriptSource.size());
            transpileCacheHit = loadCachedTranspile(transpileCachePath, transpileKey,
                                                    config.outDir / relativeParent, baseName, transpiled);
        }
        if (!transpileCacheHit) {
            ModuCPPTranspiler transpiler;
            bool transpileOk = false;
            try {
                transpileOk = transpiler.transpile(authoringSourcePath, scriptSource, transpiled, error);
            } catch (const std::regex_error& e) {
                error = std::string("ModuCPP transpile failed in regex processing: ") + e.what();
                return false;
            }
            if (!transpileOk) {
                error = "ModuCPP transpile failed: " + error;
                return false;
            }
        }

        const char* genExt = transpiled.generatedC ? ".moducpp.gen.c" : ".moducpp.gen.cpp";
        const char* staleExt = transpiled.generatedC ? ".moducpp.gen.cpp" : ".moducpp.gen.c";
        transpiledPath = config.outDir / relativeParent / (baseName + genExt);
        if (!transpileCacheHit) {
            if (!writeTextFileIfChanged(transpiledPath, transpiled.generatedSource, error)) {
                return false;
            }
            {
                std::error_code staleEc;
                fs::remove(config.outDir / relativeParent / (baseName + staleExt), staleEc);
            }
            if (!transpileKey.empty()) storeCachedTranspile(transpileCachePath, transpileKey, transpiled);
        }
        if (transpiled.generatedC) {
            isCSource = true;
        }

        scriptSource = std::move(transpiled.generatedSource);
        compileSourcePath = transpiledPath;
        transpiledModuCpp = true;
    }

    const std::vector<fs::path> uniqueIncludeDirs = uniqueIncludeDirsOf(config);

#ifdef _WIN32
        auto appendWindowsIncludesAndDefines = [&](std::ostringstream& cmd) {
            for (const auto& inc : uniqueIncludeDirs) {
                cmd << " /I\"" << inc.string() << "\"";
        }
        cmd << " /DMODULARITY_SCRIPT_IMPORTS";
        for (const auto& def : config.defines) {
            cmd << " /D\"" << escapeDefine(def) << "\"";
        }
    };
#endif

    // Everything a posix compile line carries between the driver and its file arguments;
    // the PCH for this config is built with exactly this string.
    const std::string posixSharedFlags = posixSharedCompileFlags(config, cppStandardFlag);
    // -pipe hands the assembler its input through a pipe instead of a temp file.
    const char* posixPipeFlag = config.embeddedCompiler ? "" : " -pipe";
    const bool nativePosixToolchain = !msvcTarget && !config.embeddedCompiler && config.crossCompilerDriver.empty();
#if defined(_WIN32)
    const char* posixLinkerFlag = "";
    (void)nativePosixToolchain;
#else
    const char* posixLinkerFlag = nativePosixToolchain ? posixFastLinkerFlag() : "";
#endif

#ifdef _WIN32
    const std::optional<fs::path> hostImportLib = msvcTarget ? findHostImportLibrary() : std::nullopt;
    if (msvcTarget && !hostImportLib) {
        const fs::path exePath = getCurrentExecutablePath();
        error = "Unable to locate the host import library for " +
                (exePath.empty() ? std::string("the running executable")
                                 : exePath.filename().string()) +
                ". Rebuild the current Windows target so its .lib is generated before compiling scripts.";
        return false;
    }
#endif

    fs::path wrapperPath;
    bool useWrapper = false;
    std::ostringstream compileCmd;
    std::ostringstream linkCmd;
    std::string buildSignaturePayload;
    std::string linkSignaturePayload;

    if (isCSource && !config.embeddedCompiler) {
        // C scripts compile on their own now. The Modu_* API is implemented once in the engine
        // (ScriptRuntimeCAPI.cpp, exported from the editor and player), so all a script needs
        // is this tiny bridge: it includes the script and exports its Modu_* hooks under the
        // Script_* names the runtime looks up. No Engine.h, ImGui or PCH - the bridge only sees
        // C headers. (The on-device Android editor's TinyCC + Cling path below still generates
        // the old self-contained C++ wrapper.)
        const std::string cContextPattern = "(?:struct\\s+)?ModuScriptContext\\s*\\*";
        FunctionSpec beginSpec = detectFunction(scriptSource, "Modu_Begin", cContextPattern);
        FunctionSpec specSpec = detectFunction(scriptSource, "Modu_Spec", cContextPattern);
        FunctionSpec testEditorSpec = detectFunction(scriptSource, "Modu_TestEditor", cContextPattern);
        FunctionSpec updateSpec = detectFunction(scriptSource, "Modu_Update", cContextPattern);
        FunctionSpec tickUpdateSpec = detectFunction(scriptSource, "Modu_TickUpdate", cContextPattern);
        FunctionSpec inspectorSpec = detectFunction(scriptSource, "Modu_OnInspector", cContextPattern);
        FunctionSpec editorRenderSpec = detectFunction(scriptSource, "Modu_RenderEditorWindow", cContextPattern);
        FunctionSpec editorExitSpec = detectFunction(scriptSource, "Modu_ExitRenderEditorWindow", cContextPattern);

        useWrapper = beginSpec.present || specSpec.present || testEditorSpec.present ||
                     updateSpec.present || tickUpdateSpec.present || inspectorSpec.present ||
                     editorRenderSpec.present || editorExitSpec.present;
        if (!useWrapper) {
            error = "C script has no Modu_ hooks. Expected one of Modu_Begin/Modu_TickUpdate/Modu_OnInspector.";
            return false;
        }

        wrapperPath = config.outDir / relativeParent / (baseName + ".capi.bridge.c");
        std::ostringstream bridge;
        bridge << "// generated from " << compileSourcePath.filename().string() << " - do not edit.\n"
               << "// Exports the script's Modu_* hooks under the entry points the script runtime\n"
               << "// looks up. The Modu_* API itself lives in the engine (ScriptRuntimeCAPI.cpp).\n"
               << "#include \"ScriptRuntimeCAPI.h\"\n"
               << "#include \"" << compileSourcePath.lexically_normal().generic_string() << "\"\n\n"
               << "#if defined(_WIN32)\n"
               << "#define MODU_BRIDGE_EXPORT __declspec(dllexport)\n"
               << "#else\n"
               << "#define MODU_BRIDGE_EXPORT __attribute__((visibility(\"default\")))\n"
               << "#endif\n"
               << "#ifdef __cplusplus\n"
               << "#define MODU_BRIDGE_ENTRY extern \"C\" MODU_BRIDGE_EXPORT\n"
               << "#else\n"
               << "#define MODU_BRIDGE_ENTRY MODU_BRIDGE_EXPORT\n"
               << "#endif\n\n"
               << "// Same layout the engine uses: the runtime hands entry points its ScriptContext*.\n"
               << "struct ModuScriptContext { void* nativeContext; };\n\n"
               // No Modularity_ScriptLayoutSignature: that guards C++ struct layouts, which a C
               // script never touches, and the runtime only checks it when it is exported.
               << "MODU_BRIDGE_ENTRY int Modularity_ScriptAbiVersion(void) { return "
               << MODULARITY_NATIVE_SCRIPT_ABI_VERSION << "; }\n\n";

        auto emitBridge = [&](const char* exportedName, const char* implName,
                              const FunctionSpec& spec, bool runtimeHook) {
            if (!spec.present) return;
            bridge << "MODU_BRIDGE_ENTRY void " << exportedName << "(void* nativeContext"
                   << (runtimeHook ? ", float deltaTime" : "") << ") {\n"
                   << "    ModuScriptContext ctx;\n"
                   << "    ctx.nativeContext = nativeContext;\n";
            if (spec.takesContext && spec.takesDelta) {
                bridge << "    " << implName << "(&ctx, " << (runtimeHook ? "deltaTime" : "0.0f") << ");\n";
            } else if (spec.takesContext) {
                bridge << "    " << implName << "(&ctx);\n";
            } else if (spec.takesDelta) {
                bridge << "    " << implName << "(" << (runtimeHook ? "deltaTime" : "0.0f") << ");\n";
            } else {
                bridge << "    " << implName << "();\n";
            }
            if (runtimeHook && !spec.takesDelta) bridge << "    (void)deltaTime;\n";
            if (!spec.takesContext) bridge << "    (void)ctx;\n";
            bridge << "}\n\n";
        };
        emitBridge("Script_Begin", "Modu_Begin", beginSpec, true);
        emitBridge("Script_Spec", "Modu_Spec", specSpec, true);
        emitBridge("Script_TestEditor", "Modu_TestEditor", testEditorSpec, true);
        emitBridge("Script_Update", "Modu_Update", updateSpec, true);
        emitBridge("Script_TickUpdate", "Modu_TickUpdate", tickUpdateSpec, true);
        emitBridge("Script_OnInspector", "Modu_OnInspector", inspectorSpec, false);
        emitBridge("RenderEditorWindow", "Modu_RenderEditorWindow", editorRenderSpec, false);
        emitBridge("ExitRenderEditorWindow", "Modu_ExitRenderEditorWindow", editorExitSpec, false);
        // Clears per-object state on Stop (ModuCPP's C backend emits Modu_ResetState for scripts
        // with private fields; a hand-written C script may define one too).
        if (detectFunction(scriptSource, "Modu_ResetState", cContextPattern).present) {
            bridge << "MODU_BRIDGE_ENTRY void Script_ResetState(void) { Modu_ResetState(); }\n\n";
        }
        if (!writeTextFileIfChanged(wrapperPath, bridge.str(), error)) {
            return false;
        }

        // Compiled as C++ like C scripts always were (/TP, the C++ driver), so hand-written
        // .c scripts that lean on C++-isms keep building; transpiled ModuCPP C is valid as both.
#ifdef _WIN32
        if (msvcTarget) {
        fs::path bridgeRspPath = config.outDir / relativeParent / (baseName + ".compile.rsp");
        fs::path linkRspPath = config.outDir / relativeParent / (baseName + ".link.rsp");
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        const fs::path importLibPath = config.outDir / ".staging" / relativeParent / (baseName + ".lib");
        const fs::path pdbPath = config.outDir / ".staging" / relativeParent / (baseName + ".pdb");

        std::ostringstream bridgeRsp;
        bridgeRsp << "/nologo /TP /std:" << cppStandardFlag << " /MD /Z7" << msvcOptFlags(config);
        appendWindowsIncludesAndDefines(bridgeRsp);
        bridgeRsp << " /c \"" << wrapperPath.string() << "\" /Fo\"" << objectPath.string() << "\"";

        std::ostringstream linkRsp;
        linkRsp << "/nologo /DLL /DEBUG"
                << (config.optimization == ScriptOptimizationLevel::Speed ? " /OPT:REF /OPT:ICF" : "")
                << " \"" << objectPath.string() << "\""
                << " /OUT:\"" << producedBinaryPath.string() << "\""
                << " /IMPLIB:\"" << importLibPath.string() << "\""
                << " /PDB:\"" << pdbPath.string() << "\""
                << " \"" << hostImportLib->string() << "\"";
        for (const auto& lib : config.windowsLinkLibs) {
            linkRsp << " " << lib;
        }

        if (!writeTextFileIfChanged(bridgeRspPath, bridgeRsp.str(), error) ||
            !writeTextFileIfChanged(linkRspPath, linkRsp.str(), error)) {
            return false;
        }

        compileCmd << "cl @\"" << bridgeRspPath.string() << "\"";
        linkCmd << "link @\"" << linkRspPath.string() << "\"";
        buildSignaturePayload = bridgeRsp.str();
        linkSignaturePayload = linkRsp.str();
        } else
#endif
        {
        compileCmd << posixScriptCompileDriver(config) << posixPipeFlag << posixSharedFlags;
        compileCmd << " -MMD -MF \"" << dependencyPath.string() << "\"";
        compileCmd << " -c \"" << wrapperPath.string() << "\" -o \"" << objectPath.string() << "\"";
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        linkCmd << posixScriptLinkDriver(config) << posixScriptModuleLinkFlags(config) << posixLinkerFlag << " \"" << objectPath.string()
                << "\" -o \"" << producedBinaryPath.string() << "\"";
        for (const auto& lib : config.linuxLinkLibs) {
            linkCmd << " " << formatLinkFlag(lib);
        }
        appendExtraLinkFlags(linkCmd, config);
        }
    } else if (isCSource) {
        const std::string cContextPattern = "(?:struct\\s+)?ModuScriptContext\\s*\\*";
        FunctionSpec beginSpec = detectFunction(scriptSource, "Modu_Begin", cContextPattern);
        FunctionSpec specSpec = detectFunction(scriptSource, "Modu_Spec", cContextPattern);
        FunctionSpec testEditorSpec = detectFunction(scriptSource, "Modu_TestEditor", cContextPattern);
        FunctionSpec updateSpec = detectFunction(scriptSource, "Modu_Update", cContextPattern);
        FunctionSpec tickUpdateSpec = detectFunction(scriptSource, "Modu_TickUpdate", cContextPattern);
        FunctionSpec inspectorSpec = detectFunction(scriptSource, "Modu_OnInspector", cContextPattern);
        FunctionSpec editorRenderSpec = detectFunction(scriptSource, "Modu_RenderEditorWindow", cContextPattern);
        FunctionSpec editorExitSpec = detectFunction(scriptSource, "Modu_ExitRenderEditorWindow", cContextPattern);

        useWrapper = beginSpec.present || specSpec.present || testEditorSpec.present ||
                     updateSpec.present || tickUpdateSpec.present || inspectorSpec.present ||
                     editorRenderSpec.present || editorExitSpec.present;
        if (!useWrapper) {
            error = "C script has no Modu_ hooks. Expected one of Modu_Begin/Modu_TickUpdate/Modu_OnInspector.";
            return false;
        }

        wrapperPath = config.outDir / relativeParent / (baseName + ".capi.wrap.cpp");
        if (msvcTarget) {
            secondaryObjectPath = config.outDir / relativeParent / (baseName + ".wrap.obj");
        } else {
            secondaryObjectPath = config.outDir / relativeParent / (baseName + ".wrap.o");
            secondaryDependencyPath = config.outDir / relativeParent / (baseName + ".wrap.d");
        }
        std::ostringstream wrapper;

        auto emitCImplDecl = [&](const char* name, const FunctionSpec& spec) {
            if (!spec.present) return;
            wrapper << "void " << name << "(";
            if (spec.takesContext && spec.takesDelta) {
                wrapper << "ModuScriptContext* ctx, float deltaTime";
            } else if (spec.takesContext) {
                wrapper << "ModuScriptContext* ctx";
            } else if (spec.takesDelta) {
                wrapper << "float deltaTime";
            }
            wrapper << ");\n";
        };

        wrapper << "#include \"ScriptRuntime.h\"\n";
        wrapper << "#include \"Engine.h\"\n";
        wrapper << "#include \"ThirdParty/ModuGUI/imgui.h\"\n";
        wrapper << "#include <cstring>\n";
        wrapper << "#include <cstdio>\n\n";
        wrapper << "extern \"C\" {\n";
        wrapper << "struct ModuScriptContext { ScriptContext* ctx; };\n";
        wrapper << "struct ModuVec3 { float x; float y; float z; };\n\n";
        wrapper << "static ScriptContext* ModuAsCpp(ModuScriptContext* ctx) {\n";
        wrapper << "    return ctx ? ctx->ctx : nullptr;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetObjectId(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->object) ? cpp->object->id : -1;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_IsObjectEnabled(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->IsObjectEnabled()) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetObjectEnabled(ModuScriptContext* ctx, int enabled) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp) cpp->SetObjectEnabled(enabled != 0);\n";
        wrapper << "}\n\n";
        wrapper << "ModuVec3 Modu_GetPosition(ModuScriptContext* ctx) {\n";
        wrapper << "    ModuVec3 out{0.0f, 0.0f, 0.0f};\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp && cpp->object) {\n";
        wrapper << "        out.x = cpp->object->position.x;\n";
        wrapper << "        out.y = cpp->object->position.y;\n";
        wrapper << "        out.z = cpp->object->position.z;\n";
        wrapper << "    }\n";
        wrapper << "    return out;\n";
        wrapper << "}\n\n";
        wrapper << "ModuVec3 Modu_GetRotation(ModuScriptContext* ctx) {\n";
        wrapper << "    ModuVec3 out{0.0f, 0.0f, 0.0f};\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp && cpp->object) {\n";
        wrapper << "        out.x = cpp->object->rotation.x;\n";
        wrapper << "        out.y = cpp->object->rotation.y;\n";
        wrapper << "        out.z = cpp->object->rotation.z;\n";
        wrapper << "    }\n";
        wrapper << "    return out;\n";
        wrapper << "}\n\n";
        wrapper << "ModuVec3 Modu_GetScale(ModuScriptContext* ctx) {\n";
        wrapper << "    ModuVec3 out{1.0f, 1.0f, 1.0f};\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp && cpp->object) {\n";
        wrapper << "        out.x = cpp->object->scale.x;\n";
        wrapper << "        out.y = cpp->object->scale.y;\n";
        wrapper << "        out.z = cpp->object->scale.z;\n";
        wrapper << "    }\n";
        wrapper << "    return out;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetPosition(ModuScriptContext* ctx, ModuVec3 value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp) cpp->SetPosition(glm::vec3(value.x, value.y, value.z));\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetRotation(ModuScriptContext* ctx, ModuVec3 value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp) cpp->SetRotation(glm::vec3(value.x, value.y, value.z));\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetScale(ModuScriptContext* ctx, ModuVec3 value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (cpp) cpp->SetScale(glm::vec3(value.x, value.y, value.z));\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetRigidbodyVelocity(ModuScriptContext* ctx, ModuVec3 velocity) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetRigidbodyVelocity(glm::vec3(velocity.x, velocity.y, velocity.z))) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_AddRigidbodyForce(ModuScriptContext* ctx, ModuVec3 force) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->AddRigidbodyForce(glm::vec3(force.x, force.y, force.z))) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetRigidbodyVelocity(ModuScriptContext* ctx, ModuVec3* outVelocity) {\n";
        wrapper << "    if (!outVelocity) return 0;\n";
        wrapper << "    outVelocity->x = 0.0f;\n";
        wrapper << "    outVelocity->y = 0.0f;\n";
        wrapper << "    outVelocity->z = 0.0f;\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return 0;\n";
        wrapper << "    glm::vec3 vel(0.0f);\n";
        wrapper << "    if (!cpp->GetRigidbodyVelocity(vel)) return 0;\n";
        wrapper << "    outVelocity->x = vel.x;\n";
        wrapper << "    outVelocity->y = vel.y;\n";
        wrapper << "    outVelocity->z = vel.z;\n";
        wrapper << "    return 1;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetRigidbodyRotation(ModuScriptContext* ctx, ModuVec3 rotation) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetRigidbodyRotation(glm::vec3(rotation.x, rotation.y, rotation.z))) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "float Modu_GetProjectGravityScale(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return cpp ? cpp->GetProjectGravityScale() : 1.0f;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetProjectGravityScale(ModuScriptContext* ctx, float scale) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return;\n";
        wrapper << "    cpp->SetProjectGravityScale(scale);\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_EnsureCapsuleCollider(ModuScriptContext* ctx, float height, float radius) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->EnsureCapsuleCollider(height, radius)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_EnsureRigidbody(ModuScriptContext* ctx, int useGravity, int kinematic) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->EnsureRigidbody(useGravity != 0, kinematic != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_HasAnimation(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->HasAnimation()) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_PlayAnimation(ModuScriptContext* ctx, int restart) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->PlayAnimation(restart != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_StopAnimation(ModuScriptContext* ctx, int resetTime) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->StopAnimation(resetTime != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_PauseAnimation(ModuScriptContext* ctx, int pause) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->PauseAnimation(pause != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_ReverseAnimation(ModuScriptContext* ctx, int restartIfStopped) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->ReverseAnimation(restartIfStopped != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetAnimationTime(ModuScriptContext* ctx, float timeSeconds) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetAnimationTime(timeSeconds)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "float Modu_GetAnimationTime(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return cpp ? cpp->GetAnimationTime() : 0.0f;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_IsAnimationPlaying(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->IsAnimationPlaying()) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetAnimationLoop(ModuScriptContext* ctx, int loop) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetAnimationLoop(loop != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetAnimationPlaySpeed(ModuScriptContext* ctx, float speed) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetAnimationPlaySpeed(speed)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetAnimationPlayOnAwake(ModuScriptContext* ctx, int playOnAwake) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetAnimationPlayOnAwake(playOnAwake != 0)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_IsSprintDown(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->IsSprintDown()) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_IsJumpDown(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->IsJumpDown()) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "ModuVec3 Modu_GetMoveInputWASD(ModuScriptContext* ctx, float pitchDeg, float yawDeg) {\n";
        wrapper << "    ModuVec3 out{0.0f, 0.0f, 0.0f};\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return out;\n";
        wrapper << "    glm::vec3 move = cpp->GetMoveInputWASD(pitchDeg, yawDeg);\n";
        wrapper << "    out.x = move.x;\n";
        wrapper << "    out.y = move.y;\n";
        wrapper << "    out.z = move.z;\n";
        wrapper << "    return out;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_ApplyMouseLook(ModuScriptContext* ctx, float* pitchDeg, float* yawDeg,\n";
        wrapper << "                        float sensitivity, float maxDelta, float deltaTime, int requireMouseButton) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !pitchDeg || !yawDeg) return 0;\n";
        wrapper << "    return cpp->ApplyMouseLook(*pitchDeg, *yawDeg, sensitivity, maxDelta, deltaTime,\n";
        wrapper << "                               requireMouseButton != 0) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_RaycastClosestDetailed(ModuScriptContext* ctx, ModuVec3 origin, ModuVec3 dir, float distance,\n";
        wrapper << "                                ModuVec3* hitPos, ModuVec3* hitNormal, float* hitDistance,\n";
        wrapper << "                                int* hitObjectId, ModuVec3* hitObjectVelocity,\n";
        wrapper << "                                float* hitStaticFriction, float* hitDynamicFriction) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return 0;\n";
        wrapper << "    glm::vec3 hp(0.0f), hn(0.0f, 1.0f, 0.0f), hov(0.0f);\n";
        wrapper << "    float hd = 0.0f;\n";
        wrapper << "    int hid = -1;\n";
        wrapper << "    float hsf = 0.9f;\n";
        wrapper << "    float hdf = 0.9f;\n";
        wrapper << "    bool ok = cpp->RaycastClosestDetailed(glm::vec3(origin.x, origin.y, origin.z),\n";
        wrapper << "                                          glm::vec3(dir.x, dir.y, dir.z), distance,\n";
        wrapper << "                                          hitPos ? &hp : nullptr,\n";
        wrapper << "                                          hitNormal ? &hn : nullptr,\n";
        wrapper << "                                          hitDistance ? &hd : nullptr,\n";
        wrapper << "                                          hitObjectId ? &hid : nullptr,\n";
        wrapper << "                                          hitObjectVelocity ? &hov : nullptr,\n";
        wrapper << "                                          hitStaticFriction ? &hsf : nullptr,\n";
        wrapper << "                                          hitDynamicFriction ? &hdf : nullptr);\n";
        wrapper << "    if (!ok) return 0;\n";
        wrapper << "    if (hitPos) { hitPos->x = hp.x; hitPos->y = hp.y; hitPos->z = hp.z; }\n";
        wrapper << "    if (hitNormal) { hitNormal->x = hn.x; hitNormal->y = hn.y; hitNormal->z = hn.z; }\n";
        wrapper << "    if (hitDistance) *hitDistance = hd;\n";
        wrapper << "    if (hitObjectId) *hitObjectId = hid;\n";
        wrapper << "    if (hitObjectVelocity) { hitObjectVelocity->x = hov.x; hitObjectVelocity->y = hov.y; hitObjectVelocity->z = hov.z; }\n";
        wrapper << "    if (hitStaticFriction) *hitStaticFriction = hsf;\n";
        wrapper << "    if (hitDynamicFriction) *hitDynamicFriction = hdf;\n";
        wrapper << "    return 1;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_AddConsoleMessage(ModuScriptContext* ctx, const char* message, int type) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return;\n";
        wrapper << "    ConsoleMessageType msgType = ConsoleMessageType::Info;\n";
        wrapper << "    switch (type) {\n";
        wrapper << "        case 1: msgType = ConsoleMessageType::Warning; break;\n";
        wrapper << "        case 2: msgType = ConsoleMessageType::Error; break;\n";
        wrapper << "        case 3: msgType = ConsoleMessageType::Success; break;\n";
        wrapper << "        default: msgType = ConsoleMessageType::Info; break;\n";
        wrapper << "    }\n";
        wrapper << "    cpp->AddConsoleMessage(message ? message : \"\", msgType);\n";
        wrapper << "}\n\n";
        wrapper << "float Modu_GetSettingFloat(ModuScriptContext* ctx, const char* key, float fallback) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) return fallback;\n";
        wrapper << "    return cpp->GetSettingFloat(key, fallback);\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetSettingFloat(ModuScriptContext* ctx, const char* key, float value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) return;\n";
        wrapper << "    cpp->SetSettingFloat(key, value);\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSettingBool(ModuScriptContext* ctx, const char* key, int fallback) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) return fallback ? 1 : 0;\n";
        wrapper << "    return cpp->GetSettingBool(key, fallback != 0) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetSettingBool(ModuScriptContext* ctx, const char* key, int value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) return;\n";
        wrapper << "    cpp->SetSettingBool(key, value != 0);\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_SetSettingString(ModuScriptContext* ctx, const char* key, const char* value) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) return;\n";
        wrapper << "    cpp->SetSetting(key, value ? value : \"\");\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSettingString(ModuScriptContext* ctx, const char* key, const char* fallback,\n";
        wrapper << "                          char* outBuffer, int outBufferSize) {\n";
        wrapper << "    if (!outBuffer || outBufferSize <= 0) return 0;\n";
        wrapper << "    outBuffer[0] = '\\0';\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp || !key) {\n";
        wrapper << "        if (fallback) {\n";
        wrapper << "            std::snprintf(outBuffer, static_cast<size_t>(outBufferSize), \"%s\", fallback);\n";
        wrapper << "            return 1;\n";
        wrapper << "        }\n";
        wrapper << "        return 0;\n";
        wrapper << "    }\n";
        wrapper << "    std::string value = cpp->GetSetting(key, fallback ? fallback : \"\");\n";
        wrapper << "    std::snprintf(outBuffer, static_cast<size_t>(outBufferSize), \"%s\", value.c_str());\n";
        wrapper << "    return 1;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSpriteClipCount(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return cpp ? cpp->GetSpriteClipCount() : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSpriteClipIndex(ModuScriptContext* ctx) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return cpp ? cpp->GetSpriteClipIndex() : -1;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetSpriteClipIndex(ModuScriptContext* ctx, int index) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetSpriteClipIndex(index)) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_SetSpriteClipName(ModuScriptContext* ctx, const char* name) {\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    return (cpp && cpp->SetSpriteClipName(name ? name : \"\")) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSpriteClipName(ModuScriptContext* ctx, char* outBuffer, int outBufferSize) {\n";
        wrapper << "    if (!outBuffer || outBufferSize <= 0) return 0;\n";
        wrapper << "    outBuffer[0] = '\\0';\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return 0;\n";
        wrapper << "    std::string value = cpp->GetSpriteClipName();\n";
        wrapper << "    std::snprintf(outBuffer, static_cast<size_t>(outBufferSize), \"%s\", value.c_str());\n";
        wrapper << "    return !value.empty() ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_GetSpriteClipNameAt(ModuScriptContext* ctx, int index, char* outBuffer, int outBufferSize) {\n";
        wrapper << "    if (!outBuffer || outBufferSize <= 0) return 0;\n";
        wrapper << "    outBuffer[0] = '\\0';\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    if (!cpp) return 0;\n";
        wrapper << "    std::string value = cpp->GetSpriteClipNameAt(index);\n";
        wrapper << "    std::snprintf(outBuffer, static_cast<size_t>(outBufferSize), \"%s\", value.c_str());\n";
        wrapper << "    return !value.empty() ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_InspectorText(ModuScriptContext* ctx, const char* text) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    ImGui::TextUnformatted(text ? text : \"\");\n";
        wrapper << "}\n\n";
        wrapper << "void Modu_InspectorSeparator(ModuScriptContext* ctx) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    ImGui::Separator();\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_InspectorDragFloat(ModuScriptContext* ctx, const char* label, float* value,\n";
        wrapper << "                            float speed, float minValue, float maxValue, const char* format) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    if (!label || !value) return 0;\n";
        wrapper << "    const char* fmt = (format && format[0]) ? format : \"%.3f\";\n";
        wrapper << "    return ImGui::DragFloat(label, value, speed, minValue, maxValue, fmt) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_InspectorDragFloat2(ModuScriptContext* ctx, const char* label, float* value,\n";
        wrapper << "                             float speed, float minValue, float maxValue, const char* format) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    if (!label || !value) return 0;\n";
        wrapper << "    const char* fmt = (format && format[0]) ? format : \"%.3f\";\n";
        wrapper << "    return ImGui::DragFloat2(label, value, speed, minValue, maxValue, fmt) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_InspectorDragFloat3(ModuScriptContext* ctx, const char* label, float* value,\n";
        wrapper << "                             float speed, float minValue, float maxValue, const char* format) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    if (!label || !value) return 0;\n";
        wrapper << "    const char* fmt = (format && format[0]) ? format : \"%.3f\";\n";
        wrapper << "    return ImGui::DragFloat3(label, value, speed, minValue, maxValue, fmt) ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_InspectorCheckbox(ModuScriptContext* ctx, const char* label, int* value) {\n";
        wrapper << "    (void)ctx;\n";
        wrapper << "    if (!label || !value) return 0;\n";
        wrapper << "    bool checked = (*value != 0);\n";
        wrapper << "    bool changed = ImGui::Checkbox(label, &checked);\n";
        wrapper << "    *value = checked ? 1 : 0;\n";
        wrapper << "    return changed ? 1 : 0;\n";
        wrapper << "}\n\n";
        wrapper << "int Modu_InspectorObject(ModuScriptContext* ctx, const char* label, int* objectId) {\n";
        wrapper << "    if (!objectId) return 0;\n";
        wrapper << "    ScriptContext* cpp = ModuAsCpp(ctx);\n";
        wrapper << "    int currentId = *objectId;\n";
        wrapper << "    std::string labelText = (label && label[0]) ? label : \"Object\";\n";
        wrapper << "    std::string pickerId = \"##ObjectPicker_\" + labelText;\n";
        wrapper << "    std::string useSelectedId = \"Use Selected##ObjectPicker_\" + labelText;\n";
        wrapper << "    std::string clearId = \"Clear##ObjectPicker_\" + labelText;\n";
        wrapper << "    std::string display = \"None\";\n";
        wrapper << "    if (cpp && currentId >= 0) {\n";
        wrapper << "        if (SceneObject* current = cpp->FindObjectById(currentId)) {\n";
        wrapper << "            display = current->name + \" (\" + std::to_string(current->id) + \")\";\n";
        wrapper << "        } else {\n";
        wrapper << "            currentId = -1;\n";
        wrapper << "        }\n";
        wrapper << "    }\n";
        wrapper << "    bool changed = false;\n";
        wrapper << "    ImGui::TextUnformatted(labelText.c_str());\n";
        wrapper << "    bool comboOpen = ImGui::BeginCombo(pickerId.c_str(), display.c_str());\n";
        wrapper << "    if (ImGui::BeginDragDropTarget()) {\n";
        wrapper << "        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(\"SCENE_OBJECT\")) {\n";
        wrapper << "            if (payload->DataSize == sizeof(int)) {\n";
        wrapper << "                currentId = *(const int*)payload->Data;\n";
        wrapper << "                changed = true;\n";
        wrapper << "            }\n";
        wrapper << "        }\n";
        wrapper << "        ImGui::EndDragDropTarget();\n";
        wrapper << "    }\n";
        wrapper << "    if (comboOpen) {\n";
        wrapper << "        if (ImGui::Selectable(\"None\", currentId < 0)) {\n";
        wrapper << "            currentId = -1;\n";
        wrapper << "            changed = true;\n";
        wrapper << "        }\n";
        wrapper << "        if (cpp && cpp->engine) {\n";
        wrapper << "            const auto& objects = cpp->engine->getSceneObjects();\n";
        wrapper << "            for (const SceneObject& candidate : objects) {\n";
        wrapper << "                std::string candidateLabel = candidate.name + \" (\" + std::to_string(candidate.id) + \")\";\n";
        wrapper << "                bool selected = (candidate.id == currentId);\n";
        wrapper << "                if (ImGui::Selectable(candidateLabel.c_str(), selected)) {\n";
        wrapper << "                    currentId = candidate.id;\n";
        wrapper << "                    changed = true;\n";
        wrapper << "                }\n";
        wrapper << "            }\n";
        wrapper << "        }\n";
        wrapper << "        ImGui::EndCombo();\n";
        wrapper << "    }\n";
        wrapper << "    if (cpp && ImGui::Button(useSelectedId.c_str())) {\n";
        wrapper << "        int selected = cpp->GetSelectedObjectId();\n";
        wrapper << "        if (selected >= 0) {\n";
        wrapper << "            currentId = selected;\n";
        wrapper << "            changed = true;\n";
        wrapper << "        }\n";
        wrapper << "    }\n";
        wrapper << "    if (ImGui::Button(clearId.c_str())) {\n";
        wrapper << "        if (currentId >= 0) {\n";
        wrapper << "            currentId = -1;\n";
        wrapper << "            changed = true;\n";
        wrapper << "        }\n";
        wrapper << "    }\n";
        wrapper << "    if (changed) {\n";
        wrapper << "        *objectId = currentId;\n";
        wrapper << "    }\n";
        wrapper << "    return changed ? 1 : 0;\n";
        wrapper << "}\n\n";

        emitCImplDecl("Modu_Begin", beginSpec);
        emitCImplDecl("Modu_Spec", specSpec);
        emitCImplDecl("Modu_TestEditor", testEditorSpec);
        emitCImplDecl("Modu_Update", updateSpec);
        emitCImplDecl("Modu_TickUpdate", tickUpdateSpec);
        emitCImplDecl("Modu_OnInspector", inspectorSpec);
        emitCImplDecl("Modu_RenderEditorWindow", editorRenderSpec);
        emitCImplDecl("Modu_ExitRenderEditorWindow", editorExitSpec);
        if (beginSpec.present || specSpec.present || testEditorSpec.present || updateSpec.present ||
            tickUpdateSpec.present || inspectorSpec.present || editorRenderSpec.present || editorExitSpec.present) {
            wrapper << "\n";
        }
        wrapper << "MODULARITY_SCRIPT_EXPORT int Modularity_ScriptAbiVersion() {\n";
        wrapper << "    return " << MODULARITY_NATIVE_SCRIPT_ABI_VERSION << ";\n";
        wrapper << "}\n\n";
        wrapper << "MODULARITY_SCRIPT_EXPORT unsigned long long Modularity_ScriptLayoutSignature() {\n";
        wrapper << "    return MODULARITY_SCRIPT_LAYOUT_SIGNATURE();\n";
        wrapper << "}\n\n";

        auto emitScriptBridge = [&](const char* exportedName, const char* implName,
                                    const FunctionSpec& spec) {
            if (!spec.present) return;
            wrapper << "MODULARITY_SCRIPT_EXPORT void " << exportedName
                    << "(ScriptContext& ctx, float deltaTime) {\n";
            wrapper << "    ModuScriptContext cctx{&ctx};\n";
            if (spec.takesContext && spec.takesDelta) {
                wrapper << "    " << implName << "(&cctx, deltaTime);\n";
            } else if (spec.takesContext) {
                wrapper << "    (void)deltaTime;\n";
                wrapper << "    " << implName << "(&cctx);\n";
            } else if (spec.takesDelta) {
                wrapper << "    " << implName << "(deltaTime);\n";
            } else {
                wrapper << "    (void)cctx;\n";
                wrapper << "    (void)deltaTime;\n";
                wrapper << "    " << implName << "();\n";
            }
            wrapper << "}\n\n";
        };

        auto emitEditorBridge = [&](const char* exportedName, const char* implName,
                                    const FunctionSpec& spec) {
            if (!spec.present) return;
            wrapper << "MODULARITY_SCRIPT_EXPORT void " << exportedName
                    << "(ScriptContext& ctx) {\n";
            wrapper << "    ModuScriptContext cctx{&ctx};\n";
            if (spec.takesContext) {
                wrapper << "    " << implName << "(&cctx);\n";
            } else if (spec.takesDelta) {
                wrapper << "    " << implName << "(0.0f);\n";
            } else {
                wrapper << "    (void)cctx;\n";
                wrapper << "    " << implName << "();\n";
            }
            wrapper << "}\n\n";
        };

        emitScriptBridge("Script_Begin", "Modu_Begin", beginSpec);
        emitScriptBridge("Script_Spec", "Modu_Spec", specSpec);
        emitScriptBridge("Script_TestEditor", "Modu_TestEditor", testEditorSpec);
        emitScriptBridge("Script_Update", "Modu_Update", updateSpec);
        emitScriptBridge("Script_TickUpdate", "Modu_TickUpdate", tickUpdateSpec);
        emitEditorBridge("Script_OnInspector", "Modu_OnInspector", inspectorSpec);
        emitEditorBridge("RenderEditorWindow", "Modu_RenderEditorWindow", editorRenderSpec);
        emitEditorBridge("ExitRenderEditorWindow", "Modu_ExitRenderEditorWindow", editorExitSpec);
        wrapper << "}\n";
        if (!writeTextFileIfChanged(wrapperPath, wrapper.str(), error)) {
            return false;
        }

#ifdef _WIN32
        if (msvcTarget) {
        fs::path scriptRspPath = config.outDir / relativeParent / (baseName + ".compile.rsp");
        fs::path wrapperRspPath = config.outDir / relativeParent / (baseName + ".wrap.compile.rsp");
        fs::path linkRspPath = config.outDir / relativeParent / (baseName + ".link.rsp");
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        const fs::path importLibPath = config.outDir / ".staging" / relativeParent / (baseName + ".lib");
        const fs::path pdbPath = config.outDir / ".staging" / relativeParent / (baseName + ".pdb");

        std::ostringstream scriptRsp;
        scriptRsp << "/nologo /TP /std:" << cppStandardFlag << " /MD /Z7" << msvcOptFlags(config);
        appendWindowsIncludesAndDefines(scriptRsp);
        scriptRsp << " /c \"" << compileSourcePath.string() << "\" /Fo\"" << objectPath.string() << "\"";

        std::ostringstream wrapperRsp;
        wrapperRsp << "/nologo /TP /std:" << cppStandardFlag << " /EHsc /MD /Z7" << msvcOptFlags(config);
        appendWindowsIncludesAndDefines(wrapperRsp);
        wrapperRsp << " /c \"" << wrapperPath.string() << "\" /Fo\"" << secondaryObjectPath.string() << "\"";

        std::ostringstream linkRsp;
        linkRsp << "/nologo /DLL /DEBUG"
                << (config.optimization == ScriptOptimizationLevel::Speed
                        ? " /OPT:REF /OPT:ICF" : "")
                << " \"" << objectPath.string() << "\" \"" << secondaryObjectPath.string()
                << "\" /OUT:\"" << producedBinaryPath.string() << "\""
                << " /IMPLIB:\"" << importLibPath.string() << "\""
                << " /PDB:\"" << pdbPath.string() << "\""
                << " \"" << hostImportLib->string() << "\"";
        for (const auto& lib : config.windowsLinkLibs) {
            linkRsp << " " << lib;
        }

        if (!writeTextFileIfChanged(scriptRspPath, scriptRsp.str(), error) ||
            !writeTextFileIfChanged(wrapperRspPath, wrapperRsp.str(), error) ||
            !writeTextFileIfChanged(linkRspPath, linkRsp.str(), error)) {
            return false;
        }

        compileCmd << "cl @\"" << scriptRspPath.string() << "\"";
        compileCmd << " && ";
        compileCmd << "cl @\"" << wrapperRspPath.string() << "\"";
        linkCmd << "link @\"" << linkRspPath.string() << "\"";
        buildSignaturePayload = scriptRsp.str() + "\n---rsp---\n" + wrapperRsp.str();
        linkSignaturePayload = linkRsp.str();
        } else
#endif
        {
        compileCmd << posixScriptCompileDriver(config) << posixPipeFlag << posixSharedFlags;
        compileCmd << " -MMD -MF \"" << dependencyPath.string() << "\"";
        compileCmd << " -c \"" << compileSourcePath.string() << "\" -o \"" << objectPath.string() << "\"";
        compileCmd << " && ";
        compileCmd << posixScriptCompileDriver(config) << posixPipeFlag << posixSharedFlags;
        compileCmd << " -MMD -MF \"" << secondaryDependencyPath.string() << "\"";
        compileCmd << " -c \"" << wrapperPath.string() << "\" -o \"" << secondaryObjectPath.string() << "\"";
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        linkCmd << posixScriptLinkDriver(config) << posixScriptModuleLinkFlags(config) << posixLinkerFlag << " \"" << objectPath.string() << "\" \"" << secondaryObjectPath.string()
                << "\" -o \"" << producedBinaryPath.string() << "\"";
        for (const auto& lib : config.linuxLinkLibs) {
            linkCmd << " " << formatLinkFlag(lib);
        }
        appendExtraLinkFlags(linkCmd, config);
        }
    } else {
        const std::string cppContextPattern = "ScriptContext\\s*[&*]";
        FunctionSpec beginSpec = detectFunction(scriptSource, "Begin", cppContextPattern);
        FunctionSpec specSpec = detectFunction(scriptSource, "Spec", cppContextPattern);
        FunctionSpec testEditorSpec = detectFunction(scriptSource, "TestEditor", cppContextPattern);
        FunctionSpec updateSpec = detectFunction(scriptSource, "Update", cppContextPattern);
        FunctionSpec tickUpdateSpec = detectFunction(scriptSource, "TickUpdate", cppContextPattern);
        FunctionSpec fixedUpdateSpec = detectFunction(scriptSource, "FixedUpdate", cppContextPattern);
        FunctionSpec inspectorSpec = detectFunction(scriptSource, "Script_OnInspector", cppContextPattern);
        FunctionSpec editorRenderSpec = detectFunction(scriptSource, "RenderEditorWindow", cppContextPattern);
        FunctionSpec editorExitSpec = detectFunction(scriptSource, "ExitRenderEditorWindow", cppContextPattern);

        bool needsInspectorWrap = inspectorSpec.present;
        bool needsRenderWrap = editorRenderSpec.present;
        bool needsExitWrap = editorExitSpec.present;
        useWrapper = transpiledModuCpp || beginSpec.present || specSpec.present || testEditorSpec.present ||
                     updateSpec.present || tickUpdateSpec.present || fixedUpdateSpec.present ||
                     needsInspectorWrap || needsRenderWrap || needsExitWrap;

        fs::path sourceToCompile = compileSourcePath;
        if (useWrapper) {
            wrapperPath = config.outDir / relativeParent / (baseName + ".wrap.cpp");
            std::ostringstream wrapper;

            std::string includePath = sourceToCompile.lexically_normal().generic_string();
            if (needsInspectorWrap) {
                wrapper << "#define Script_OnInspector Script_OnInspector_Impl\n";
            }
            if (needsRenderWrap) {
                wrapper << "#define RenderEditorWindow RenderEditorWindow_Impl\n";
            }
            if (needsExitWrap) {
                wrapper << "#define ExitRenderEditorWindow ExitRenderEditorWindow_Impl\n";
            }
            wrapper << "#include \"ScriptRuntime.h\"\n";
            wrapper << "#include \"" << includePath << "\"\n";
            if (needsExitWrap) {
                wrapper << "#undef ExitRenderEditorWindow\n";
            }
            if (needsRenderWrap) {
                wrapper << "#undef RenderEditorWindow\n";
            }
            if (needsInspectorWrap) {
                wrapper << "#undef Script_OnInspector\n";
            }
            wrapper << "\n";
            wrapper << "extern \"C\" {\n";
            wrapper << "MODULARITY_SCRIPT_EXPORT int Modularity_ScriptAbiVersion() {\n";
            wrapper << "    return " << MODULARITY_NATIVE_SCRIPT_ABI_VERSION << ";\n";
            wrapper << "}\n\n";
            wrapper << "MODULARITY_SCRIPT_EXPORT unsigned long long Modularity_ScriptLayoutSignature() {\n";
            wrapper << "    return MODULARITY_SCRIPT_LAYOUT_SIGNATURE();\n";
            wrapper << "}\n\n";
            wrapper << "#ifdef MODULARITY_MODUCPP_SCRIPT_API\n";
            wrapper << "MODULARITY_SCRIPT_EXPORT void Script_ResetState() {\n";
            wrapper << "    ::ModuCPP::ResetScriptState();\n";
            wrapper << "}\n";
            wrapper << "#endif\n\n";

            auto emitTickBridge = [&](const char* exportedName, const char* implName,
                                      const FunctionSpec& spec) {
                if (!spec.present) return;
                wrapper << "MODULARITY_SCRIPT_EXPORT void " << exportedName
                        << "(ScriptContext& ctx, float deltaTime) {\n";
                if (spec.takesContext && spec.takesDelta) {
                    wrapper << "    " << implName << "(ctx, deltaTime);\n";
                } else if (spec.takesContext) {
                    wrapper << "    (void)deltaTime;\n";
                    wrapper << "    " << implName << "(ctx);\n";
                } else if (spec.takesDelta) {
                    wrapper << "    (void)ctx;\n";
                    wrapper << "    " << implName << "(deltaTime);\n";
                } else {
                    wrapper << "    (void)ctx;\n";
                    wrapper << "    (void)deltaTime;\n";
                    wrapper << "    " << implName << "();\n";
                }
                wrapper << "}\n\n";
            };

            auto emitEditorBridge = [&](const char* exportedName, const char* implName,
                                        const FunctionSpec& spec) {
                if (!spec.present) return;
                wrapper << "MODULARITY_SCRIPT_EXPORT void " << exportedName
                        << "(ScriptContext& ctx) {\n";
                if (spec.takesContext) {
                    wrapper << "    " << implName << "(ctx);\n";
                } else if (spec.takesDelta) {
                    wrapper << "    (void)ctx;\n";
                    wrapper << "    " << implName << "(0.0f);\n";
                } else {
                    wrapper << "    (void)ctx;\n";
                    wrapper << "    " << implName << "();\n";
                }
                wrapper << "}\n\n";
            };

            emitTickBridge("Script_Begin", "Begin", beginSpec);
            emitTickBridge("Script_Spec", "Spec", specSpec);
            emitTickBridge("Script_TestEditor", "TestEditor", testEditorSpec);
            emitTickBridge("Script_Update", "Update", updateSpec);
            emitTickBridge("Script_TickUpdate", "TickUpdate", tickUpdateSpec);
            emitTickBridge("Script_FixedUpdate", "FixedUpdate", fixedUpdateSpec);
            if (needsInspectorWrap) {
                emitEditorBridge("Script_OnInspector", "Script_OnInspector_Impl", inspectorSpec);
            }
            if (needsRenderWrap) {
                emitEditorBridge("RenderEditorWindow", "RenderEditorWindow_Impl", editorRenderSpec);
            }
            if (needsExitWrap) {
                emitEditorBridge("ExitRenderEditorWindow", "ExitRenderEditorWindow_Impl", editorExitSpec);
            }

            wrapper << "}\n";
            if (!writeTextFileIfChanged(wrapperPath, wrapper.str(), error)) {
                return false;
            }
            sourceToCompile = wrapperPath;
        }

#ifdef _WIN32
        if (msvcTarget) {
        fs::path compileRspPath = config.outDir / relativeParent / (baseName + ".compile.rsp");
        fs::path linkRspPath = config.outDir / relativeParent / (baseName + ".link.rsp");
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        const fs::path importLibPath = config.outDir / ".staging" / relativeParent / (baseName + ".lib");
        const fs::path pdbPath = config.outDir / ".staging" / relativeParent / (baseName + ".pdb");

        std::ostringstream compileRsp;
        compileRsp << "/nologo /std:" << cppStandardFlag << " /EHsc /MD /Z7" << msvcOptFlags(config);
        appendWindowsIncludesAndDefines(compileRsp);
        const std::string pchFlags =
            ensureScriptPrecompiledHeader(config.outDir, compileRsp.str());
        if (!pchFlags.empty()) {
            compileRsp << " " << pchFlags;
        }
        compileRsp << " /c \"" << sourceToCompile.string() << "\" /Fo\"" << objectPath.string() << "\"";

        std::ostringstream linkRsp;
        linkRsp << "/nologo /DLL /DEBUG"
                << (config.optimization == ScriptOptimizationLevel::Speed
                        ? " /OPT:REF /OPT:ICF" : "")
                << " \"" << objectPath.string() << "\"";
        if (!pchFlags.empty()) {
            const std::string pchObject = scriptPrecompiledHeaderObject();
            if (!pchObject.empty()) {
                linkRsp << " \"" << pchObject << "\"";
            }
        }
        linkRsp << " /OUT:\""
                << producedBinaryPath.string() << "\""
                << " /IMPLIB:\"" << importLibPath.string() << "\""
                << " /PDB:\"" << pdbPath.string() << "\""
                << " \"" << hostImportLib->string() << "\"";
        for (const auto& lib : config.windowsLinkLibs) {
            linkRsp << " " << lib;
        }

        if (!writeTextFileIfChanged(compileRspPath, compileRsp.str(), error) ||
            !writeTextFileIfChanged(linkRspPath, linkRsp.str(), error)) {
            return false;
        }

        compileCmd << "cl @\"" << compileRspPath.string() << "\"";
        linkCmd << "link @\"" << linkRspPath.string() << "\"";
        buildSignaturePayload = compileRsp.str();
        linkSignaturePayload = linkRsp.str();
        } else
#endif
        {
        const std::string compileDriver = posixScriptCompileDriver(config);
        std::ostringstream fileArgs;
        fileArgs << " -MMD -MF \"" << dependencyPath.string() << "\"";
        fileArgs << " -c \"" << sourceToCompile.string() << "\" -o \"" << objectPath.string() << "\"";
        compileCmd << compileDriver << posixPipeFlag << posixSharedFlags << fileArgs.str();
#if !defined(_WIN32) && !defined(__APPLE__)
        // The wrapper opens with ScriptRuntime.h and transpiled source continues with
        // ModuCPPScriptApi.h, so that prefix (or ScriptRuntime.h alone for native C++) can
        // come from the shared PCH. Its rename #defines precede ScriptRuntime.h in the
        // wrapper but never appear in these headers, so the order change is unobservable.
        if (useWrapper && nativePosixToolchain && scriptBuildFeatureEnabled("MODULARITY_SCRIPT_PCH")) {
            const bool moduCppPrefix = transpiledModuCpp && transpiledSourceOpensWithModuCppApi(scriptSource);
            const PosixPchPlan pch = moduCppPrefix
                ? makePosixPchPlan(config.outDir, "moducpp", {"ScriptRuntime.h", "ModuCPPScriptApi.h"}, "g++", posixSharedFlags)
                : makePosixPchPlan(config.outDir, "native", {"ScriptRuntime.h"}, "g++", posixSharedFlags);
            std::string envPrefix;
            if (compileDriver.rfind("ccache ", 0) == 0) {
                // ccache only caches PCH users with these; otherwise it runs every one uncached.
                const char* existing = std::getenv("CCACHE_SLOPPINESS");
                envPrefix = "CCACHE_SLOPPINESS=" +
                    ((existing && *existing) ? std::string(existing) + "," : std::string()) +
                    "pch_defines,time_macros ";
            }
            outCommands.compileWithoutPch = compileCmd.str();
            compileCmd.str(std::string());
            compileCmd << envPrefix << compileDriver << posixPipeFlag << posixSharedFlags
                       << " -include \"" << pch.header.string() << "\"" << fileArgs.str();
            outCommands.pchVariant = pch.variant;
            outCommands.pchHeaderPath = pch.header;
            outCommands.pchPath = pch.gch;
            outCommands.pchDependencyPath = pch.depFile;
            outCommands.pchSignaturePath = pch.sigFile;
            outCommands.pchSignature = pch.signature;
            outCommands.pchHeaderText = pch.headerText;
            outCommands.pchBuildCommand = pch.buildCommand;
        }
#endif
        const fs::path producedBinaryPath = outCommands.linkBinaryPath.empty() ? binaryPath : outCommands.linkBinaryPath;
        linkCmd << posixScriptLinkDriver(config) << posixScriptModuleLinkFlags(config) << posixLinkerFlag << " \"" << objectPath.string() << "\" -o \"" << producedBinaryPath.string() << "\"";
        for (const auto& lib : config.linuxLinkLibs) {
            linkCmd << " " << formatLinkFlag(lib);
        }
        appendExtraLinkFlags(linkCmd, config);
        }
    }

    std::string compileStr = compileCmd.str();
    std::string linkStr = linkCmd.str();
#ifdef _WIN32
    if (msvcTarget) {
    const std::string clPath = findVsTool("cl.exe");
    const std::string linkPath = findVsTool("link.exe");
    compileStr = applyToolOverride(compileStr, "cl", clPath);
    if (!clPath.empty()) {
        const std::string marker = " && cl ";
        const std::string replacement = " && \"" + clPath + "\" ";
        size_t pos = 0;
        while ((pos = compileStr.find(marker, pos)) != std::string::npos) {
            compileStr.replace(pos, marker.size(), replacement);
            pos += replacement.size();
        }
    }
    linkStr = applyToolOverride(linkStr, "link", linkPath);
    compileStr = wrapWithVsDevCmdIfNeeded(compileStr);
    linkStr = wrapWithVsDevCmdIfNeeded(linkStr);
    }
#endif

    outCommands.compile = compileStr;
    outCommands.link = linkStr;
    outCommands.objectPath = objectPath;
    outCommands.secondaryObjectPath = secondaryObjectPath;
    outCommands.dependencyPath = dependencyPath;
    outCommands.secondaryDependencyPath = secondaryDependencyPath;
    outCommands.binaryPath = binaryPath;
    if (outCommands.linkBinaryPath.empty()) {
        outCommands.linkBinaryPath = binaryPath;
    }
    outCommands.wrapperPath = wrapperPath.empty() ? transpiledPath : wrapperPath;
    outCommands.sourcePath = compileSourcePath;
    outCommands.authoringSourcePath = scriptAbs;
    outCommands.signaturePath = config.outDir / relativeParent / (baseName + ".buildsig");
    // The compiler's identity joins the signature because -MMD leaves system headers out
    // of the .d files: a compiler or standard library upgrade must still rebuild.
    std::string compilerIdentity;
#if !defined(_WIN32)
    if (!config.embeddedCompiler) {
        std::string identityDriver = posixScriptCompileDriver(config);
        if (identityDriver.rfind("ccache ", 0) == 0) identityDriver.erase(0, 7);
        compilerIdentity = posixCompilerIdentity(identityDriver);
    }
#endif
    const std::string& signatureCompile = outCommands.compileWithoutPch.empty() ? compileStr : outCommands.compileWithoutPch;
    outCommands.buildSignature = "modu-buildsig-v2\n" + signatureCompile + "\n---compiler---\n" + compilerIdentity +
                                 "\n---payload---\n" + buildSignaturePayload;
    outCommands.linkSignature = linkStr + "\n---payload---\n" + linkSignaturePayload;
    outCommands.usedWrapper = useWrapper;
    if (config.embeddedCompiler) {
        outCommands.embeddedCompiler = true;
        auto& request = outCommands.embeddedRequest;
        request.cppSource = useWrapper ? wrapperPath : compileSourcePath;
        if (isCSource) request.cSource = compileSourcePath;
        request.toolchain = config.embeddedToolchain;
        request.arguments = config.extraCompileFlags;
        request.arguments.push_back("-std=" + canonicalizeCppStandard(config.cppStandard));
        request.includes = config.includeDirs;
        request.defines = config.defines;
    }
    return true;
}

bool ScriptCompiler::runCommand(const std::string& command, std::string& output) {
#ifdef _WIN32
    int exitCode = 0;
    if (!runWindowsShellCommand(command, output, exitCode)) {
        output = "Failed to spawn process: " + command;
        return false;
    }
    return exitCode == 0;
#else
    std::array<char, 256> buffer{};
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) {
        output = "Failed to spawn process: " + command;
        return false;
    }

    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        output += buffer.data();
    }

    int returnCode = pclose(pipe);
    if (returnCode != 0) {
        return false;
    }
    return true;
#endif
}

namespace {
    // The .buildsig file holds the compile signature, this separator, then the link one.
    constexpr const char* kLinkSignatureSeparator = "\n---modu-link-signature---\n";

    // GCC reports a .gch it cannot use (another compiler's, a truncated file) through these;
    // a script's own errors never mention them.
    bool compileLogBlamesPch(const std::string& log) {
        return log.find(".gch") != std::string::npos || log.find("PCH") != std::string::npos ||
               log.find("precompiled header") != std::string::npos;
    }
}

bool ScriptCompiler::compile(const ScriptBuildCommands& commands, ScriptCompileOutput& output,
                             std::string& error) const {
    if (commands.embeddedCompiler) {
        const fs::path artifact = commands.linkBinaryPath.empty() ? commands.binaryPath : commands.linkBinaryPath;
        if (!EmbeddedScript::Compile(commands.embeddedRequest, artifact, output.compileLog, error)) return false;
        output.producedBinaryPath = artifact;
        return true;
    }
    for (const fs::path* path : {&commands.objectPath, &commands.secondaryObjectPath, &commands.binaryPath,
                                 &commands.linkBinaryPath, &commands.signaturePath}) {
        if (path->empty()) continue;
        std::error_code ec;
        fs::create_directories(path->parent_path(), ec);
    }

    const auto sourceTime = getFileWriteTime(commands.sourcePath);
    const auto wrapperTime = getFileWriteTime(commands.wrapperPath);
    const auto objectTime = getFileWriteTime(commands.objectPath);
    const bool hasSecondaryObject = !commands.secondaryObjectPath.empty();
    const auto secondaryObjectTime = hasSecondaryObject
                                         ? getFileWriteTime(commands.secondaryObjectPath)
                                         : std::optional<fs::file_time_type>{};
    const auto binaryTime = getFileWriteTime(commands.binaryPath);

    std::optional<std::string> previousCompileSignature;
    std::optional<std::string> previousLinkSignature;
    if (!commands.signaturePath.empty()) {
        std::ifstream signatureIn(commands.signaturePath, std::ios::binary);
        if (signatureIn.is_open()) {
            std::ostringstream ss;
            ss << signatureIn.rdbuf();
            const std::string stored = ss.str();
            const size_t split = stored.find(kLinkSignatureSeparator);
            if (split != std::string::npos) {
                previousCompileSignature = stored.substr(0, split);
                previousLinkSignature = stored.substr(split + std::strlen(kLinkSignatureSeparator));
            } else {
                previousCompileSignature = stored; // pre-v2 file: never matches, rebuilds once
            }
        }
    }

    std::optional<fs::file_time_type> fallbackNewestInput = sourceTime;
    if (wrapperTime) {
        fallbackNewestInput = fallbackNewestInput
            ? std::max(*fallbackNewestInput, *wrapperTime)
            : wrapperTime;
    }

    auto objectNeedsCompile = [&](const std::optional<fs::file_time_type>& builtTime,
                                  const fs::path& depPath) {
        std::optional<fs::file_time_type> newestInput = fallbackNewestInput;
        bool depsUsable = true;
        if (!depPath.empty()) {
            DependencyInfo depInfo = readDependencyInfo(depPath);
            if (!depInfo.hasDepFile || depInfo.missingDependency || !depInfo.newestInput) {
                depsUsable = false;
            } else {
                newestInput = depInfo.newestInput;
            }
        }
        if (!builtTime || !depsUsable || !newestInput) return true;
        return *builtTime < *newestInput;
    };

    bool needsCompile = objectNeedsCompile(objectTime, commands.dependencyPath);
    if (hasSecondaryObject) {
        needsCompile = objectNeedsCompile(secondaryObjectTime, commands.secondaryDependencyPath) || needsCompile;
    }
    if (!previousCompileSignature || *previousCompileSignature != commands.buildSignature) {
        needsCompile = true;
    }

    if (!needsCompile) {
        output.compileLog += "Skipped compile (up-to-date)\n";
    }

    bool needsLink = true;
    if (binaryTime && objectTime) {
        fs::file_time_type newestObject = *objectTime;
        if (hasSecondaryObject) {
            if (!secondaryObjectTime) {
                needsLink = true;
            } else {
                newestObject = std::max(newestObject, *secondaryObjectTime);
                needsLink = (*binaryTime < newestObject);
            }
        } else {
            needsLink = (*binaryTime < newestObject);
        }
    }
    if (!previousLinkSignature || *previousLinkSignature != commands.linkSignature) {
        needsLink = true;
    }

    // The last failed build's log, for inspection. It is never consulted to skip a build:
    // a failure can be fixed outside this TU's known inputs (an engine header the script
    // never compiled far enough to record, a rebuilt engine import library).
    const fs::path failureMarkerPath =
        commands.signaturePath.empty() ? fs::path() : fs::path(commands.signaturePath.string() + ".fail");
    auto clearFailureMarker = [&]() {
        if (failureMarkerPath.empty()) return;
        std::error_code ec;
        fs::remove(failureMarkerPath, ec);
    };
    auto writeFailureMarker = [&](const std::string& log) {
        if (failureMarkerPath.empty()) return;
        std::error_code ec;
        fs::create_directories(failureMarkerPath.parent_path(), ec);
        std::ofstream marker(failureMarkerPath, std::ios::binary | std::ios::trunc);
        if (marker.is_open()) {
            marker << commands.buildSignature << "\n" << log;
        }
    };

    if (needsCompile) {
#if defined(_WIN32)
        const std::string redirect;
#else
        const std::string redirect = " 2>&1";
#endif
        bool usedPch = false;
        std::string compileCommand = commands.compile;
#if !defined(_WIN32)
        if (!commands.pchPath.empty()) {
            PosixPchPlan plan;
            plan.variant = commands.pchVariant;
            plan.header = commands.pchHeaderPath;
            plan.gch = commands.pchPath;
            plan.depFile = commands.pchDependencyPath;
            plan.sigFile = commands.pchSignaturePath;
            plan.headerText = commands.pchHeaderText;
            plan.signature = commands.pchSignature;
            plan.buildCommand = commands.pchBuildCommand;
            usedPch = ensurePosixPch(plan);
            if (!usedPch) compileCommand = commands.compileWithoutPch;
        }
#endif
        std::string compileLog;
        bool compiled = runCommand(compileCommand + redirect, compileLog);
        if (!compiled && usedPch && compileLogBlamesPch(compileLog)) {
            // A .gch GCC cannot read is an error rather than a silent fallback. Retire it
            // (the next compile rebuilds it) and build this TU from the headers instead.
            std::error_code ec;
            fs::remove(commands.pchSignaturePath, ec);
            usedPch = false;
            compileLog.clear();
            compiled = runCommand(commands.compileWithoutPch + redirect, compileLog);
        }
        output.compileLog += compileLog;
        if (!compiled) {
            error = "Compile failed";
            writeFailureMarker(output.compileLog);
            return false;
        }
#if !defined(_WIN32)
        if (usedPch) mergePchDependencies(commands.dependencyPath, commands.pchDependencyPath);
#endif
        needsLink = true;
    }

    if (needsLink) {
#if defined(_WIN32)
        const std::string linkCommand = commands.link;
#else
        const std::string linkCommand = commands.link + " 2>&1";
#endif
        if (!runCommand(linkCommand, output.linkLog)) {
            error = explainUnresolvedSymbols(output.linkLog);
            writeFailureMarker(output.compileLog + output.linkLog);
            return false;
        }
    } else {
        output.linkLog += "Skipped link (up-to-date)\n";
    }

    output.producedBinaryPath = needsLink ? commands.linkBinaryPath : commands.binaryPath;

    if (!needsLink && binaryTime) {
        // Nothing needed rebuilding, yet the edited file is newer than the binary: a save
        // without changes, or an edit the transpiler drops (comments). Mark the binary as
        // checked against it, as `touch` would in a Makefile, so the editor's change scans
        // (which compare those two times) stop offering the same no-op build again.
        const auto authoringTime = getFileWriteTime(commands.authoringSourcePath);
        if (authoringTime && *binaryTime < *authoringTime) {
            std::error_code touchEc;
            fs::last_write_time(commands.binaryPath, fs::file_time_type::clock::now(), touchEc);
        }
    }

    clearFailureMarker();

    if (!commands.signaturePath.empty()) {
        std::string writeError;
        if (!writeTextFileIfChanged(commands.signaturePath,
                                    commands.buildSignature + kLinkSignatureSeparator + commands.linkSignature,
                                    writeError)) {
            error = writeError;
            return false;
        }
    }

    return true;
}
