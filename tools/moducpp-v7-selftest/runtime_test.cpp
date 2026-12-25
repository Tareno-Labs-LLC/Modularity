// runtime_test <Features.so>: runs the compiled script against a stub ScriptContext and fails
// when any of its Check() calls does, or when a callback was not reached.
#include "SceneObject.h"
#include "ScriptRuntime.h"
#include "XR/XRInput.h"

#include <cstdlib>
#include <dlfcn.h>
#include <iostream>
#include <map>

namespace {
std::vector<SceneObject> gObjects;
std::map<std::string, std::string> gSettings;
std::vector<std::string> gLog;
std::vector<std::string> gShots;
bool gLeftTracked = true;
bool gFailed = false;

SceneObject* find(int id) {
    for (SceneObject& object : gObjects) if (object.id == id) return &object;
    return nullptr;
}
void expect(bool ok, const std::string& what) {
    std::cout << (ok ? "ok " : "FAILED ") << what << "\n";
    if (!ok) gFailed = true;
}
void setControllers(const char* profile) {
    Modularity::XR::SetDeviceController(Modularity::XR::XRDevice::Left, profile);
    Modularity::XR::SetDeviceController(Modularity::XR::XRDevice::Right, profile);
}
} // namespace

// The engine calls the script API needs here. Anything else is left unresolved on purpose:
// loading is lazy, so an unexpected call names the missing function.
void ScriptContext::MarkDirty() {}
void ScriptContext::AddConsoleMessage(const std::string& message, ConsoleMessageType) { gLog.push_back(message); }
SceneObject* ScriptContext::FindObjectById(int id) { return find(id); }
SceneObject* ScriptContext::FindObjectByName(const std::string& name) {
    for (SceneObject& object : gObjects) if (object.name == name) return &object;
    return nullptr;
}
SceneObject* ScriptContext::ResolveObjectRef(const std::string& ref) {
    return ref.rfind("Object.ID-", 0) == 0 ? find(std::atoi(ref.c_str() + 10)) : nullptr;
}
std::string ScriptContext::GetSetting(const std::string& key, const std::string& fallback) const {
    const auto it = gSettings.find(key);
    return it == gSettings.end() ? fallback : it->second;
}
void ScriptContext::SetSetting(const std::string& key, const std::string& value) { gSettings[key] = value; }
void ScriptContext::AutoSetting(const std::string& key, bool& value) { if (gSettings.count(key)) value = gSettings[key] == "1"; }
void ScriptContext::AutoSetting(const std::string& key, int& value) { if (gSettings.count(key)) value = std::atoi(gSettings[key].c_str()); }
void ScriptContext::AutoSetting(const std::string& key, float& value) { if (gSettings.count(key)) value = std::strtof(gSettings[key].c_str(), nullptr); }
void ScriptContext::AutoSetting(const std::string&, glm::vec3&) {}
void ScriptContext::AutoSetting(const std::string& key, std::string& value) { if (gSettings.count(key)) value = gSettings[key]; }
void ScriptContext::SetPosition(const glm::vec3& position) { object->position = position; }
void ScriptContext::SyncObjectLocalTransform(int) {}
bool ScriptContext::TeleportObjectRigidbody(int, const glm::vec3&, const glm::vec3&) { return true; }
bool ScriptContext::GetRigidbodyPose(glm::vec3& position, glm::vec3& rotation) const {
    position = glm::vec3(4, 0, 0);
    rotation = glm::vec3(0, 90, 0);
    return true;
}
bool ScriptContext::GetContactNormal(glm::vec3& normal) const { normal = glm::vec3(0, 1, 0); return true; }
bool ScriptContext::IsXRActive() const { return true; }
bool ScriptContext::IsXRDeviceTracked(int device) const { return gLeftTracked && device == static_cast<int>(Modularity::XR::XRDevice::Left); }
std::string ScriptContext::GetXRInteractionProfile(int) const { return Modularity::XR::DeviceDescriptor().controllers[0].interactionProfile; }
const Modularity::XR::XRDeviceDescriptor& ScriptContext::GetXRDeviceDescriptor() const { return Modularity::XR::DeviceDescriptor(); }
bool ScriptContext::PlayObjectAudioOneShot(int objectId, const std::string& clip, float volume) {
    gShots.push_back(std::to_string(objectId) + ":" + clip + ":" + std::to_string(volume).substr(0, 4));
    return true;
}

int main(int argc, char** argv) {
    void* module = argc > 1 ? dlopen(argv[1], RTLD_LAZY | RTLD_LOCAL) : nullptr;
    if (!module) {
        std::cerr << "cannot load the script: " << dlerror() << "\n";
        return 2;
    }
    using Call = void (*)(ScriptContext&, float);
    using Collide = void (*)(ScriptContext&, SceneObject*);
    const auto begin = reinterpret_cast<Call>(dlsym(module, "Script_Begin"));
    const auto tick = reinterpret_cast<Call>(dlsym(module, "Script_TickUpdate"));
    const auto enter = reinterpret_cast<Collide>(dlsym(module, "Script_OnCollideEnter"));
    const auto exit = reinterpret_cast<Collide>(dlsym(module, "Script_OnCollideExit"));
    expect(begin && tick && enter && exit, "entry points exported");
    if (gFailed) return 1;

    const char* names[] = {"", "Hand", "Door", "Rock", "CrateA", "CrateB"};
    for (int id = 1; id <= 5; ++id) gObjects.emplace_back(names[id], ObjectType::Empty, id);
    find(1)->tag = "Player";
    find(1)->position = glm::vec3(1, 0, 0);
    find(2)->position = glm::vec3(0, 0, 5);
    find(3)->tag = "Stone";
    // The keys [SoundSet] string arrays saved, plus per-device gains from before HapticGain.
    gSettings = {{"stone0", "stone0.wav"}, {"grass0", "grass0.wav"}, {"door", "Object.ID-2"},
                 {"crates", "Object.ID-4;Object.ID-5"}, {"speaker", "Object.ID-3"}, {"questHapticGain", "0.6"}};
    setControllers("/interaction_profiles/valve/index_controller");

    ScriptComponent component;
    component.path = "Features.moducpp";
    const auto call = [&](auto fn, auto argument) {
        ScriptContext context;
        context.object = find(1);
        context.script = &component;
        fn(context, argument);
    };
    call(begin, 0.01f);
    call(tick, 0.01f);
    call(enter, find(1));
    call(enter, find(3));
    call(exit, find(3));
    call(tick, 0.01f);
    // A destroyed door, moved storage and different controllers.
    gObjects.erase(gObjects.begin() + 1);
    gObjects.reserve(gObjects.capacity() + 64);
    setControllers("/interaction_profiles/oculus/touch_controller");
    call(tick, 0.01f);

    bool finished = false;
    for (const std::string& line : gLog) {
        std::cout << line << "\n";
        if (line.rfind("FAILED", 0) == 0) gFailed = true;
        if (line == "ok done") finished = true;
    }
    expect(finished, "reached the last tick");
    expect(gShots == std::vector<std::string>{"3:land.wav:0.50", "1:land.wav:1.00"}, "one-shots through a reference and Object");
    expect(find(4)->position.y == 9 && !find(5)->enabled, "each over a list");
    std::cout << (gFailed ? "FAILED\n" : "all passed\n");
    return gFailed ? 1 : 0;
}
