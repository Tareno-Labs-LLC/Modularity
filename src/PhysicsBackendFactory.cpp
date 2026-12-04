#include "PhysicsBackendFactory.h"

#ifdef MODULARITY_ENABLE_JOLT
#include "JoltPhysicsBackend.h"
#endif
#ifdef MODULARITY_PHYSX_LINKED
// PhysX compiled straight into the engine (Windows, or MODULARITY_PHYSX_AS_MODULE=OFF).
#include "PhysicsSystem.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {

namespace stdfs = std::filesystem;

struct Entry {
    PhysicsBackendInfo info;
    std::function<IPhysicsBackend*()> create;
};

std::mutex gMutex;
std::vector<Entry> gEntries;
std::vector<PhysicsBackendInfo> gInfoCache;
std::vector<std::string> gExtraDirs;
bool gScanned = false;

stdfs::path ExecutableDir() {
    std::error_code ec;
#if defined(_WIN32)
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return stdfs::path(buf).parent_path();
    return stdfs::current_path(ec);
#elif defined(__linux__)
    stdfs::path p = stdfs::read_symlink("/proc/self/exe", ec);
    if (!ec) return p.parent_path();
    return stdfs::current_path(ec);
#else
    return stdfs::current_path(ec);
#endif
}

bool HasId(const std::string& id) {
    return std::any_of(gEntries.begin(), gEntries.end(),
                       [&](const Entry& e) { return e.info.id == id; });
}

bool IsModuleFile(const stdfs::path& p) {
    const std::string name = p.filename().string();
    if (name.find("modularity_physics_") == std::string::npos) return false;
    const std::string ext = p.extension().string();
    return ext == ".so" || ext == ".dll" || ext == ".dylib";
}

void TryLoadModule(const stdfs::path& path) {
#if defined(_WIN32)
    HMODULE handle = LoadLibraryW(path.wstring().c_str());
    auto sym = handle ? reinterpret_cast<ModuGetPhysicsBackendModuleFn>(
                            GetProcAddress(handle, MODU_PHYSICS_MODULE_ENTRY_NAME))
                      : nullptr;
    const char* loadError = "LoadLibrary failed";
#else
    void* handle = dlopen(path.string().c_str(), RTLD_NOW | RTLD_LOCAL);
    auto sym = handle ? reinterpret_cast<ModuGetPhysicsBackendModuleFn>(
                            dlsym(handle, MODU_PHYSICS_MODULE_ENTRY_NAME))
                      : nullptr;
    const char* loadError = dlerror();
#endif
    if (!handle) {
        std::cerr << "[Physics] Could not load backend module " << path.string() << ": "
                  << (loadError ? loadError : "unknown error") << std::endl;
        return;
    }
    // Intentionally never dlclose/FreeLibrary: see header.
    if (!sym) {
        std::cerr << "[Physics] " << path.filename().string()
                  << " has no " << MODU_PHYSICS_MODULE_ENTRY_NAME << " entry point; ignoring."
                  << std::endl;
        return;
    }
    const ModuPhysicsBackendModule* mod = sym();
    if (!mod || !mod->id || !mod->create) return;
    if (mod->abiVersion != MODULARITY_PHYSICS_MODULE_ABI_VERSION ||
        mod->sceneObjectSize != (uint32_t)sizeof(SceneObject)) {
        std::cerr << "[Physics] Backend module " << path.filename().string()
                  << " was built for a different engine ABI (module abi=" << mod->abiVersion
                  << ", sceneObject=" << mod->sceneObjectSize << "; engine abi="
                  << MODULARITY_PHYSICS_MODULE_ABI_VERSION << ", sceneObject=" << sizeof(SceneObject)
                  << "). Rebuild it against this engine." << std::endl;
        return;
    }
    if (HasId(mod->id)) return; // first match wins
    Entry e;
    e.info.id = mod->id;
    e.info.label = (mod->label && *mod->label) ? mod->label : mod->id;
    e.info.external = true;
    e.info.modulePath = path.string();
    e.create = mod->create;
    gEntries.push_back(std::move(e));
}

void ScanDir(const stdfs::path& dir) {
    std::error_code ec;
    if (dir.empty() || !stdfs::is_directory(dir, ec)) return;
    std::vector<stdfs::path> found;
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && IsModuleFile(it->path())) found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    for (const auto& p : found) TryLoadModule(p);
}

void ScanLocked() {
    gEntries.clear();
#ifdef MODULARITY_ENABLE_JOLT
    {
        Entry e;
        e.info.id = "Jolt";
        e.info.label = "Jolt";
        e.create = []() -> IPhysicsBackend* { return new JoltPhysicsBackend(); };
        gEntries.push_back(std::move(e));
    }
#endif
#ifdef MODULARITY_PHYSX_LINKED
    {
        Entry e;
        e.info.id = "PhysX";
        e.info.label = "PhysX";
        e.create = []() -> IPhysicsBackend* { return new PhysicsSystem(); };
        gEntries.push_back(std::move(e));
    }
#endif

    const stdfs::path exeDir = ExecutableDir();
    std::vector<stdfs::path> dirs;
    for (const auto& d : gExtraDirs) dirs.emplace_back(d);
    if (const char* env = std::getenv("MODULARITY_PHYSICS_DIR")) {
        if (*env) dirs.emplace_back(env);
    }
    dirs.push_back(exeDir / "physics");
    dirs.push_back(exeDir / ".." / "lib" / "physics");
    for (const auto& d : dirs) ScanDir(d);

    gInfoCache.clear();
    for (const auto& e : gEntries) gInfoCache.push_back(e.info);
    gScanned = true;
}

void EnsureScanned() {
    if (!gScanned) ScanLocked();
}

} // namespace

const std::vector<PhysicsBackendInfo>& GetAvailablePhysicsBackends() {
    std::lock_guard<std::mutex> lock(gMutex);
    EnsureScanned();
    return gInfoCache;
}

bool IsPhysicsBackendAvailable(const std::string& id) {
    std::lock_guard<std::mutex> lock(gMutex);
    EnsureScanned();
    return HasId(id);
}

std::string PhysicsBackendDisplayLabel(const std::string& id) {
    std::lock_guard<std::mutex> lock(gMutex);
    EnsureScanned();
    for (const auto& e : gEntries) {
        if (e.info.id == id) return e.info.label;
    }
    return id + " (not installed)";
}

void AddPhysicsBackendSearchDir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (dir.empty() ||
        std::find(gExtraDirs.begin(), gExtraDirs.end(), dir) != gExtraDirs.end()) return;
    gExtraDirs.push_back(dir);
    gScanned = false; // pick the new folder up on next use
}

void RescanPhysicsBackends() {
    std::lock_guard<std::mutex> lock(gMutex);
    ScanLocked();
}

std::unique_ptr<IPhysicsBackend> CreatePhysicsBackend(const std::string& id) {
    std::lock_guard<std::mutex> lock(gMutex);
    EnsureScanned();

    auto make = [&](const std::string& wanted) -> std::unique_ptr<IPhysicsBackend> {
        for (const auto& e : gEntries) {
            if (e.info.id == wanted) return std::unique_ptr<IPhysicsBackend>(e.create());
        }
        return nullptr;
    };

    std::unique_ptr<IPhysicsBackend> backend = make(id.empty() ? "Jolt" : id);
    if (backend) return backend;

    std::cerr << "[Physics] Backend '" << id << "' is not installed; falling back." << std::endl;
    backend = make("Jolt");
    if (backend) return backend;
    for (const auto& e : gEntries) {
        backend.reset(e.create());
        if (backend) {
            std::cerr << "[Physics] Using '" << e.info.id << "' instead." << std::endl;
            return backend;
        }
    }
    std::cerr << "[Physics] No physics backend available." << std::endl;
    return nullptr;
}
