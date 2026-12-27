#include "Engine.h"
#include "CrashReporter.h"
#include "ModularityLspServer.h"
#include "ScriptHostExports.h"
#include "AsanReportPath.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_MSC_VER)
extern int __argc;
extern char** __argv;
#endif
// Hybrid-graphics laptops run an executable on the integrated GPU unless the executable itself
// exports these (NVIDIA Optimus and AMD PowerXpress). GLFW can emit them, but only when built with
// GLFW_USE_HYBRID_HPG, which this build does not enable.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#elif defined(__linux__)
#include <sys/prctl.h>
#include <unistd.h>
#endif

#if !defined(_WIN32) && !defined(__linux__)
#include <unistd.h>  // access() and execv() for the ModuHub hand-off
#endif

#include "Platform/ExecutablePath.h"
#include "Platform/ProcessLaunch.h"

static void setProcessDisplayName(int argc, char** argv) {
#if defined(__linux__)
  prctl(PR_SET_NAME, "Modularity", 0, 0, 0);
  if (argc > 0 && argv && argv[0]) {
    constexpr char processName[] = "Modularity";
    const size_t capacity = std::strlen(argv[0]);
    if (capacity >= sizeof(processName) - 1) {
      std::memcpy(argv[0], processName, sizeof(processName));
    }
  }
#else
  (void)argc;
  (void)argv;
#endif
}

static void logStartupDebug(const char* message) {
  #if defined(NDEBUG)
    (void)message;
  #else
    std::cerr << message << std::endl;
  #endif
}
static bool isLspMode(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    if (arg == "--lsp") return true;
  }
  return false;
}
static bool isAndroidBuildMode(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    if (arg == "--build-android") return true;
  }
  return false;
}
static Engine::AndroidBuildRequest androidBuildRequestFromArgs(int argc, char** argv) {
  Engine::AndroidBuildRequest req;
  auto valueAfter = [&](int i) -> std::string {
    return (i + 1 < argc && argv && argv[i + 1]) ? std::string(argv[i + 1]) : std::string();
  };
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    if (arg.rfind("--abi=", 0) == 0)            req.abi = arg.substr(6);
    else if (arg == "--abi")                    req.abi = valueAfter(i);
    else if (arg.rfind("--out-dir=", 0) == 0)   req.outputDir = arg.substr(10);
    else if (arg.rfind("--output=", 0) == 0)    req.outputApk = arg.substr(9);
    else if (arg.rfind("-o=", 0) == 0)          req.outputApk = arg.substr(3);
    else if (arg == "-o" || arg == "--output")  req.outputApk = valueAfter(i);
    else if (arg == "--debug")                  req.debug = true;
    else if (arg == "--editor")                 req.editor = true;
  }
  return req;
}
static std::string startupProjectPathFromArgs(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    if ((arg == "--project" || arg == "--open") && i + 1 < argc) {return (argv && argv[i + 1]) ? argv[i + 1] : "";}
    if (arg.rfind("--project=", 0) == 0) {return arg.substr(10);}
    if (arg.rfind("--open=", 0) == 0) {return arg.substr(7);}
    if (!arg.empty() && arg[0] != '-') {
      std::filesystem::path path(arg);
      if (path.extension() == ".modu") return arg;
    }
  }
  return "";
}
#if !MODULARITY_RUNTIME_ONLY
// --autoshot <out.png> [--autoshot-delay <s>] [--autoshot-view game|scene]
// [--autoshot-camera px,py,pz,tx,ty,tz] [--autoshot-size WxH] [--autoshot-scene <scene>]
// Parsed before the working directory moves to the executable's folder so a relative output path
// means "relative to where the command was run".
static bool parseFloatList(const std::string& text, float* out, int count) {
  std::string cleaned = text;
  for (char& c : cleaned) if (c == ',' || c == ';') c = ' ';
  std::istringstream in(cleaned);
  for (int i = 0; i < count; ++i) {
    if (!(in >> out[i])) return false;
  }
  return true;
}
static Engine::AutoShotConfig autoShotConfigFromArgs(int argc, char** argv) {
  Engine::AutoShotConfig cfg;
  auto valueOf = [&](int& i, const std::string& arg, const char* name, std::string& out) -> bool {
    const std::string flag = std::string("--") + name;
    if (arg == flag) {
      if (i + 1 >= argc || !argv[i + 1]) return false;
      out = argv[++i];
      return true;
    }
    if (arg.rfind(flag + "=", 0) == 0) {
      out = arg.substr(flag.size() + 1);
      return true;
    }
    return false;
  };
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    std::string v;
    if (valueOf(i, arg, "autoshot-delay", v)) {
      try { cfg.delaySeconds = std::max(0.0, std::stod(v)); } catch (...) {}
    } else if (valueOf(i, arg, "autoshot-view", v)) {
      cfg.sceneView = (v == "scene" || v == "editor");
    } else if (valueOf(i, arg, "autoshot-camera", v)) {
      float f[6];
      if (parseFloatList(v, f, 6)) {
        cfg.hasCamera = true;
        cfg.sceneView = true;
        cfg.cameraPosition = glm::vec3(f[0], f[1], f[2]);
        cfg.cameraTarget = glm::vec3(f[3], f[4], f[5]);
      } else {
        std::cerr << "[AUTOSHOT] ignoring malformed --autoshot-camera (want px,py,pz,tx,ty,tz)" << std::endl;
      }
    } else if (valueOf(i, arg, "autoshot-size", v)) {
      int w = 0, h = 0;
      char sep = 0;
      std::istringstream in(v);
      if ((in >> w >> sep >> h) && (sep == 'x' || sep == 'X') && w > 0 && h > 0) {
        cfg.width = w;
        cfg.height = h;
      } else {
        std::cerr << "[AUTOSHOT] ignoring malformed --autoshot-size (want WxH)" << std::endl;
      }
    } else if (valueOf(i, arg, "autoshot-scene", v)) {
      std::string scene = std::filesystem::path(v).generic_string();
      const std::string marker = "Assets/Scenes/";
      const size_t at = scene.find(marker);
      if (at != std::string::npos) scene = scene.substr(at + marker.size());
      else scene = std::filesystem::path(scene).filename().generic_string();
      if (scene.size() > 6 && scene.compare(scene.size() - 6, 6, ".scene") == 0) scene.resize(scene.size() - 6);
      cfg.sceneName = scene;
    } else if (valueOf(i, arg, "autoshot", v)) {
      std::error_code ec;
      std::filesystem::path out(v);
      if (out.is_relative()) out = std::filesystem::absolute(out, ec);
      cfg.outPath = out.lexically_normal().string();
      cfg.enabled = !cfg.outPath.empty();
    }
  }
  return cfg;
}
#endif

#if !MODULARITY_RUNTIME_ONLY
// ---- ModuHub hand-off -------------------------------------------------------
// Starting the editor with no arguments opens ModuHub instead (the version
// manager / project launcher), which then starts the right editor version.
// Skipped when ModuHub started us (MODUHUB_LAUNCHED), when any argument is
// given (a project path, --lsp, --vr-editor, ...), with --no-hub, or when no
// ModuHub binary can be found, so a plain build keeps booting the editor.
//
// Modularity and ModuHub are portable, so a ModuHub on another drive is fine to
// use. Every candidate is checked first (verifyModuHubBinary): the first one
// that passes is launched. If only files that fail the check were found, the
// user is asked before one is started, and the default is to open the editor.

// Text every real ModuHub build contains: it sets MODUHUB_LAUNCHED when it
// starts the editor (without it the editor would hand straight back to the Hub)
// and MODUHUB_STATUS_FILE for the hand-off status (Engine::updateModuHubStatus).
static const char* const kModuHubRequiredMarkers[] = { "MODUHUB_LAUNCHED", "MODUHUB_STATUS_FILE" };
static const std::uintmax_t kModuHubMinBytes = 64u * 1024u;               // smaller is a script or a stub
static const std::uintmax_t kModuHubMaxBytes = 1024ull * 1024ull * 1024ull;

#if !defined(__APPLE__)
static uint16_t readLe16(const unsigned char* p) { return uint16_t(p[0] | (p[1] << 8)); }
#endif
#if defined(_WIN32) || defined(__APPLE__)
static uint32_t readLe32(const unsigned char* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
#else
static uint16_t readBe16(const unsigned char* p) { return uint16_t((p[0] << 8) | p[1]); }
#endif

// True when the file is a program in this platform's executable format, built
// for the same CPU as the editor where that can be told from the header.
static bool moduHubHeaderMatchesHost(std::ifstream& in, const unsigned char* header) {
#if defined(_WIN32)
  if (header[0] != 'M' || header[1] != 'Z') return false;
  const uint32_t peOffset = readLe32(header + 0x3C);
  unsigned char pe[6] = {};
  in.clear();
  in.seekg(static_cast<std::streamoff>(peOffset), std::ios::beg);
  in.read(reinterpret_cast<char*>(pe), sizeof(pe));
  if (in.gcount() != static_cast<std::streamsize>(sizeof(pe))) return false;
  if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) return false;
  const uint16_t machine = readLe16(pe + 4);
#if defined(_M_X64) || defined(__x86_64__)
  return machine == 0x8664;
#elif defined(_M_ARM64) || defined(__aarch64__)
  return machine == 0xAA64 || machine == 0x8664;   // ARM64 Windows also runs x64 programs
#elif defined(_M_IX86) || defined(__i386__)
  return machine == 0x14C;
#else
  (void)machine;
  return true;
#endif
#elif defined(__APPLE__)
  (void)in;
  const uint32_t magic = readLe32(header);
  return magic == 0xFEEDFACFu ||                                  // 64-bit Mach-O
         magic == 0xBEBAFECAu || magic == 0xBFBAFECAu;            // universal binary (stored big-endian)
#else
  (void)in;
  if (header[0] != 0x7F || header[1] != 'E' || header[2] != 'L' || header[3] != 'F') return false;
  if (header[4] != (sizeof(void*) == 8 ? 2 : 1)) return false;     // EI_CLASS: 64- or 32-bit
  const bool littleEndian = header[5] == 1;                        // EI_DATA
  const uint16_t type = littleEndian ? readLe16(header + 16) : readBe16(header + 16);
  const uint16_t machine = littleEndian ? readLe16(header + 18) : readBe16(header + 18);
  if (type != 2 && type != 3) return false;                        // ET_EXEC or ET_DYN (PIE)
#if defined(__x86_64__)
  return machine == 62;
#elif defined(__aarch64__)
  return machine == 183;
#elif defined(__i386__)
  return machine == 3;
#elif defined(__arm__)
  return machine == 40;
#elif defined(__riscv)
  return machine == 243;
#else
  (void)machine;
  return true;
#endif
#endif
}

// Checks that `path` looks like a genuine ModuHub build. On failure `reason`
// says why in a few words, for the warning popup.
static bool verifyModuHubBinary(const std::filesystem::path& path, std::string& reason) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const std::uintmax_t size = fs::file_size(path, ec);
  if (ec) { reason = "it could not be read"; return false; }
  if (size < kModuHubMinBytes || size > kModuHubMaxBytes) {
    reason = "its size (" + std::to_string(size) + " bytes) doesn't match a ModuHub build";
    return false;
  }
#if !defined(_WIN32)
  if (::access(path.c_str(), X_OK) != 0) { reason = "it isn't marked as a program you can run"; return false; }
#endif
  std::ifstream in(path, std::ios::binary);
  if (!in) { reason = "it could not be opened"; return false; }
  unsigned char header[64] = {};
  in.read(reinterpret_cast<char*>(header), sizeof(header));
  if (in.gcount() != static_cast<std::streamsize>(sizeof(header))) { reason = "it is too short to be a program"; return false; }
  if (!moduHubHeaderMatchesHost(in, header)) { reason = "it isn't a program built for this computer"; return false; }

  // Look for the code references in 1 MiB chunks, keeping a small overlap so a
  // marker that straddles two chunks is still found.
  const size_t markerCount = sizeof(kModuHubRequiredMarkers) / sizeof(kModuHubRequiredMarkers[0]);
  std::vector<bool> found(markerCount, false);
  size_t longest = 0;
  for (const char* m : kModuHubRequiredMarkers) longest = std::max(longest, std::strlen(m));
  in.clear();
  in.seekg(0, std::ios::beg);
  std::string window;
  std::vector<char> chunk(1u << 20);
  size_t remaining = markerCount;
  while (remaining > 0 && in) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize got = in.gcount();
    if (got <= 0) break;
    window.append(chunk.data(), static_cast<size_t>(got));
    for (size_t i = 0; i < markerCount; ++i) {
      if (!found[i] && window.find(kModuHubRequiredMarkers[i]) != std::string::npos) {
        found[i] = true;
        --remaining;
      }
    }
    if (window.size() > longest) window.erase(0, window.size() - (longest - 1));
  }
  if (remaining > 0) {
    reason = "it doesn't contain the code ModuHub uses to start the editor";
    return false;
  }
  return true;
}

#if defined(_WIN32)
static std::wstring widenUtf8(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (count <= 0) return std::wstring(text.begin(), text.end());
  std::wstring wide(static_cast<size_t>(count), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &wide[0], count);
  return wide;
}
#endif

// Warns that `hub` failed the check and asks whether to start it anyway.
// Returns true only when the user picks "Launch Anyway"; closing the popup, or
// having no way to show one, opens the editor instead.
static bool askToLaunchUnverifiedModuHub(const std::filesystem::path& hub, const std::string& reason) {
  const std::string title = "ModuHub check failed";
  const std::string message =
      "Modularity found a program named ModuHub, but it doesn't look like a real ModuHub build, "
      "so it wasn't started.\n\n" + hub.string() + "\n\nWhy: " + reason + ".\n\n"
      "Only launch it if you built or copied it yourself. Otherwise Modularity opens the editor without it.";
  std::cerr << "[ModuHub] " << hub.string() << " failed the ModuHub check: " << reason << std::endl;
#if defined(_WIN32)
  const std::wstring text = widenUtf8(message + "\n\nLaunch it anyway?");
  const std::wstring caption = widenUtf8(title);
  return MessageBoxW(nullptr, text.c_str(), caption.c_str(),
                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND) == IDYES;
#else
  using Modularity::Process::Run;
  using Modularity::Process::RunResult;
#if defined(__APPLE__)
  // The texts go in as script arguments, so nothing in the path needs escaping.
  const RunResult r = Run({"osascript",
                           "-e", "on run argv",
                           "-e", "display alert (item 1 of argv) message (item 2 of argv) as warning "
                                 "buttons {\"Open Editor\", \"Launch Anyway\"} "
                                 "default button \"Open Editor\" cancel button \"Open Editor\"",
                           "-e", "end run",
                           title, message});
  if (r.launched) return r.exitCode == 0 && r.output.find("Launch Anyway") != std::string::npos;
#else
  RunResult r = Run({"zenity", "--question", "--no-markup", "--icon-name=dialog-warning",
                     "--title=" + title, "--text=" + message,
                     "--ok-label=Launch Anyway", "--cancel-label=Open Editor", "--default-cancel"});
  if (r.launched) return r.exitCode == 0;
  r = Run({"kdialog", "--title", title, "--warningcontinuecancel", message,
           "--continue-label", "Launch Anyway", "--cancel-label", "Open Editor"});
  if (r.launched) return r.exitCode == 0;
#endif
  std::cerr << "[ModuHub] No dialog tool to ask with (zenity or kdialog), so it was not started. "
               "Set MODUHUB_PATH or start it yourself if it is yours." << std::endl;
  return false;
#endif
}

// Every place a ModuHub binary may be, most specific first.
static std::vector<std::filesystem::path> moduHubCandidates() {
  namespace fs = std::filesystem;
#if defined(_WIN32)
  const char* hubName = "ModuHub.exe";
#else
  const char* hubName = "ModuHub";
#endif
  std::vector<fs::path> candidates;
  if (const char* env = std::getenv("MODUHUB_PATH")) {
    if (*env) candidates.push_back(env);
  }
  const fs::path exeDir = Modularity::CurrentExecutablePath().parent_path();
  if (!exeDir.empty()) {
    candidates.push_back(exeDir / hubName);
    candidates.push_back(exeDir / "ModuHub" / hubName);
    // A repo checkout: <root>/Modularity/build/Modularity next to <root>/ModuHub/build/ModuHub.
    candidates.push_back(exeDir / ".." / ".." / "ModuHub" / "build" / hubName);
  }
#if defined(_WIN32)
  if (const char* appdata = std::getenv("APPDATA")) candidates.push_back(fs::path(appdata) / "ModuHub" / "bin" / hubName);
#else
  if (const char* xdg = std::getenv("XDG_DATA_HOME")) candidates.push_back(fs::path(xdg) / "ModuHub" / "bin" / hubName);
  else if (const char* home = std::getenv("HOME")) candidates.push_back(fs::path(home) / ".local" / "share" / "ModuHub" / "bin" / hubName);
  if (const char* path = std::getenv("PATH")) {
    std::stringstream ss(path);
    std::string dir;
    while (std::getline(ss, dir, ':')) if (!dir.empty()) candidates.push_back(fs::path(dir) / hubName);
  }
#endif
  // Engine and ModuHub can sit on different drives (e.g. engine on an HDD, ModuHub under
  // ~/Projects on the SSD): look for a ModuHub dev build in $HOME and on every mounted drive.
  std::vector<fs::path> roots;
#if defined(_WIN32)
  DWORD drives = GetLogicalDrives();
  for (int i = 0; i < 26; ++i)
    if (drives & (1u << i)) roots.push_back(fs::path(std::string(1, char('A' + i)) + ":\\"));
#else
  auto addChildren = [&](const fs::path& dir) {
    std::error_code lec;
    for (fs::directory_iterator it(dir, lec), end; !lec && it != end; it.increment(lec)) {
      std::error_code dec;
      if (it->is_directory(dec)) roots.push_back(it->path());
    }
  };
  if (const char* home = std::getenv("HOME")) roots.push_back(home);
  if (const char* user = std::getenv("USER")) {
    addChildren(fs::path("/run/media") / user);
    addChildren(fs::path("/media") / user);
  }
  addChildren("/mnt");
#endif
  for (const auto& root : roots) {
    for (const char* sub : {"", "Projects", "Git-base"}) {
      candidates.push_back(root / sub / "ModuHub" / "build" / hubName);
    }
  }
  return candidates;
}

// Returns the ModuHub to launch, or an empty path to boot the editor. A
// candidate that passes verifyModuHubBinary wins; otherwise the first one found
// is only returned if the user chose to launch it anyway.
static std::filesystem::path findModuHubBinary() {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path firstFailed;
  std::string firstReason;
  std::vector<fs::path> seen;
  for (const auto& candidate : moduHubCandidates()) {
    if (candidate.empty() || !fs::is_regular_file(candidate, ec)) continue;
    const fs::path resolved = fs::weakly_canonical(candidate, ec);
    if (std::find(seen.begin(), seen.end(), resolved) != seen.end()) continue;
    seen.push_back(resolved);
    std::string reason;
    if (verifyModuHubBinary(resolved, reason)) return resolved;
    if (firstFailed.empty()) {
      firstFailed = resolved;
      firstReason = reason;
    }
  }
  if (!firstFailed.empty() && askToLaunchUnverifiedModuHub(firstFailed, firstReason)) return firstFailed;
  return {};
}

// Returns true when ModuHub took over (the caller should exit).
static bool tryLaunchModuHub(int argc, char** argv) {
  (void)argv;
  if (argc > 1) return false;                         // any argument = explicit intent
  if (const char* launched = std::getenv("MODUHUB_LAUNCHED")) { if (*launched) return false; }
  const std::filesystem::path hub = findModuHubBinary();
  if (hub.empty()) return false;
#if defined(_WIN32)
  std::string cmd = "\"" + hub.string() + "\"";
  STARTUPINFOA si{}; si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const std::string dir = hub.parent_path().string();
  if (!CreateProcessA(hub.string().c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi))
    return false;
  CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
  return true;
#else
  // Replace this process; if exec fails just carry on booting the editor.
  std::error_code ec;
  std::filesystem::current_path(hub.parent_path(), ec);
  std::string hubStr = hub.string();
  char* args[] = { hubStr.data(), nullptr };
  ::execv(hubStr.c_str(), args);
  return false;
#endif
}
#endif

static int ModularityMain(int argc, char** argv) {
  ModularityRouteAsanReports();
#if !MODULARITY_RUNTIME_ONLY
  if (tryLaunchModuHub(argc, argv)) return 0;
#endif
  setProcessDisplayName(argc, argv);
  if (isLspMode(argc, argv)) {
    if (auto exeDir = Modularity::CurrentExecutablePath().parent_path(); !exeDir.empty()) {
      std::error_code ec;
      std::filesystem::current_path(exeDir, ec);
    }
    ModularityLspServer lspServer;
    return lspServer.run(argc, argv);
  }
  if (Modularity::CrashReporter::HandleCrashReporterMode(argc, argv)) return 0;
  if (isAndroidBuildMode(argc, argv)) {
    Engine::AndroidBuildRequest req = androidBuildRequestFromArgs(argc, argv);
    req.projectPath = startupProjectPathFromArgs(argc, argv);
    Engine engine;
    std::string error;
    int rc = engine.buildAndroidApkHeadless(req, error);
    if (rc != 0 && !error.empty()) {
      std::cerr << "[Android] Build failed: " << error << std::endl;
    }
    return rc;
  }
  for (int i = 1; i < argc; ++i) {
    const std::string arg = (argv && argv[i]) ? argv[i] : "";
    if (arg != "--build-desktop") continue;
    std::string outDir;
    for (int j = 1; j < argc; ++j) {
      const std::string a = (argv && argv[j]) ? argv[j] : "";
      if (a.rfind("--out-dir=", 0) == 0) outDir = a.substr(10);
    }
    Engine engine;
    std::string error;
    int rc = engine.buildDesktopHeadless(startupProjectPathFromArgs(argc, argv), outDir, error);
    if (rc != 0 && !error.empty()) {
      std::cerr << "[Build] Export failed: " << error << std::endl;
    }
    return rc;
  }
#if !MODULARITY_RUNTIME_ONLY
  const Engine::AutoShotConfig autoShotConfig = autoShotConfigFromArgs(argc, argv);
#endif
  if (auto exeDir = Modularity::CurrentExecutablePath().parent_path(); !exeDir.empty()) {
    std::error_code ec;
    std::filesystem::current_path(exeDir, ec);
    if (ec) std::cerr << "[WARN] Failed to set working dir to executable: " << ec.message() << std::endl;
  }
  const std::string executablePath = (argc > 0 && argv && argv[0]) ? argv[0] : "";
  Modularity::CrashReporter::Initialize("Modularity", executablePath);
  return Modularity::CrashReporter::RunProtected([argc, argv
#if !MODULARITY_RUNTIME_ONLY
                                                   , &autoShotConfig
#endif
                                                   ]() -> int {
    logStartupDebug("[DEBUG] Starting engine initialization...");
    Engine engine;
    engine.setStartupProjectPath(startupProjectPathFromArgs(argc, argv));
#if !MODULARITY_RUNTIME_ONLY
    for (int i = 1; i < argc; ++i) {
      if (std::string(argv[i]) == "--vr-editor") engine.setVREditorMode(true);
    }
    if (autoShotConfig.enabled) engine.setAutoShotConfig(autoShotConfig);
#endif
    for (int i = 1; i < argc; ++i) {
      const std::string a = (argv && argv[i]) ? argv[i] : "";
      if (a == "--play") { engine.setAutoPlayDevMode(true); break; }
    }
    logStartupDebug("[DEBUG] Calling engine.init()...");
    if (!engine.init()) {
      logStartupDebug("[DEBUG] Engine init failed!"); return -1;
    }
    logStartupDebug("[DEBUG] Engine init succeeded, starting run loop...");
    engine.run();
    logStartupDebug("[DEBUG] Run loop ended, shutting down...");
    engine.shutdown();
#if !MODULARITY_RUNTIME_ONLY
    return engine.autoShotExitCode();
#else
    return 0;
#endif
  });
}
int main(int argc, char** argv) {return ModularityMain(argc, argv);}
#if defined(_WIN32)
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
  #if defined(_MSC_VER)
    return ModularityMain(__argc, __argv);
  #else
    return ModularityMain(0, nullptr);
  #endif
}
#endif
