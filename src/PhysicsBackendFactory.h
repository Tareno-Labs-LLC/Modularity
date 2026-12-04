#pragma once

#include "IPhysicsBackend.h"
#include "ProjectManager.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Physics backend registry.
//
// Backends are identified by a string id ("Jolt", "PhysX", ...), which is also
// what a project stores in `physicsBackend=`. Jolt is linked into the engine.
// Any other backend is a loadable module (a shared library) that exports
// Modu_GetPhysicsBackendModule(); the engine scans for modules at startup, so
// a physics engine can be added or removed by dropping its library in/out of a
// search folder without rebuilding or breaking the engine.
//
// Module search folders (first match per id wins):
//   <exe dir>/physics, <exe dir>/../lib/physics, $MODULARITY_PHYSICS_DIR,
//   plus anything registered with AddPhysicsBackendSearchDir().
// Module file names: *modularity_physics_*.so / .dll / .dylib
//
// Modules are never unloaded (same lifetime rule as script libraries: engine
// state holds pointers into them).
// ---------------------------------------------------------------------------

// Bump when IPhysicsBackend's vtable or the types it exposes (SceneObject,
// ProjectPhysicsSettings, PhysicsCollisionEvent, ...) change layout.
#define MODULARITY_PHYSICS_MODULE_ABI_VERSION 1u

#define MODU_PHYSICS_MODULE_ENTRY_NAME "Modu_GetPhysicsBackendModule"

struct ModuPhysicsBackendModule {
    uint32_t abiVersion;          // must equal MODULARITY_PHYSICS_MODULE_ABI_VERSION
    uint32_t sceneObjectSize;     // sizeof(SceneObject) the module was built against
    const char* id;               // stable id stored in project files, e.g. "PhysX"
    const char* label;            // display name for the editor
    IPhysicsBackend* (*create)(); // heap-allocates a backend; host owns it
};

extern "C" {
typedef const ModuPhysicsBackendModule* (*ModuGetPhysicsBackendModuleFn)();
}

// Exports the entry point from a physics module.
//   MODU_DEFINE_PHYSICS_MODULE("PhysX", "PhysX", MyBackendClass)
#if defined(_WIN32)
#define MODU_PHYSICS_EXPORT extern "C" __declspec(dllexport)
#else
#define MODU_PHYSICS_EXPORT extern "C" __attribute__((visibility("default")))
#endif
#define MODU_DEFINE_PHYSICS_MODULE(ID, LABEL, BACKEND_CLASS)                                      \
    static IPhysicsBackend* ModuCreatePhysicsBackendImpl() { return new BACKEND_CLASS(); }        \
    MODU_PHYSICS_EXPORT const ModuPhysicsBackendModule* Modu_GetPhysicsBackendModule() {          \
        static const ModuPhysicsBackendModule mod = {                                             \
            MODULARITY_PHYSICS_MODULE_ABI_VERSION, (uint32_t)sizeof(SceneObject), ID, LABEL,      \
            &ModuCreatePhysicsBackendImpl};                                                       \
        return &mod;                                                                              \
    }

struct PhysicsBackendInfo {
    std::string id;
    std::string label;
    bool external = false;     // loaded from a module (false = linked into the engine)
    std::string modulePath;    // empty for built-in backends
};

// Registered backends (built-in + discovered modules). Scans on first use.
const std::vector<PhysicsBackendInfo>& GetAvailablePhysicsBackends();
bool IsPhysicsBackendAvailable(const std::string& id);
// Label for an id; unavailable ids come back as "<id> (not installed)".
std::string PhysicsBackendDisplayLabel(const std::string& id);
void AddPhysicsBackendSearchDir(const std::string& dir);
void RescanPhysicsBackends();

// Creates the requested backend. Falls back to Jolt, then to any available
// backend, if the requested one is not installed. Returns nullptr only when no
// backend exists at all.
std::unique_ptr<IPhysicsBackend> CreatePhysicsBackend(const std::string& id);
