#include "Engine.h"

#include <cstdio>
#include <cstdlib>

void Engine::resetWorldStreaming() {
    if (!worldStreamer) return;

    renderer.setStreamedTerrain(nullptr);
    renderer.setWorldFarPlane(0.0f);
    renderer.setOcean({});
    worldStreamer.reset();
    nextWorldLogTime = 0.0;
}

void Engine::updateWorldStreaming(const SceneObject* runtimeCamera) {
    if (!rendererInitialized || usingVulkan() || showLauncher || projectLoadInProgress ||
        sceneLoadInProgress || !projectManager.currentProject.isLoaded || isProject2DPipeline()) {
        resetWorldStreaming();
        return;
    }

    const bool runtimeView = playerMode || isPlaying || testMode;
    const SceneObject* worldObject = nullptr;
    for (const SceneObject& object : sceneObjects) {
        if (object.hasWorld && object.world.enabled && IsObjectEnabledInHierarchy(object) &&
            (runtimeView || object.world.streamInEditor)) {
            worldObject = &object;
            break;
        }
    }
    if (!worldObject) {
        resetWorldStreaming();
        return;
    }

    const WorldComponent& config = worldObject->world;
    if (!worldStreamer) worldStreamer = std::make_unique<World::Streamer>();
    if (!worldStreamer->configure(config)) {
        renderer.setStreamedTerrain(nullptr);
        renderer.setWorldFarPlane(0.0f);
        renderer.setOcean({});
        return;
    }

    const SceneObject* library = nullptr;
    if (!config.vegetationLibrary.empty()) {
        for (const SceneObject& object : sceneObjects) {
            if (object.hasInstancer && object.instancer.enabled && object.name == config.vegetationLibrary) {
                library = &object;
                break;
            }
        }
    }

    World::PropsSettings props;
    props.density = config.vegetationDensity;
    props.maxTreesPerHectare = config.forestMaxTreesPerHectare;
    props.maxBillboardLevel = 0;
    worldVegetationKinds.clear();
    if (library) {
        const auto& prototypes = library->instancer.prototypes;
        worldVegetationKinds.reserve(prototypes.size());
        for (const InstancerPrototype& prototype : prototypes) {
            const SceneObject* source = findObjectById(prototype.sourceObjectId);
            World::VegetationProto kind;
            if (source) {
                kind.kind = World::ClassifyVegetationName(source->name);
                kind.weight = prototype.scatterWeight;
                kind.scaleMin = prototype.scaleMin;
                kind.scaleMax = prototype.scaleMax;
                kind.young = source->name.find("small") != std::string::npos;
            } else {
                kind.kind = World::VegetationKind::Count;
            }
            worldVegetationKinds.push_back(kind);
        }
        worldStreamer->setVegetation(prototypes, worldVegetationKinds, props);
    } else {
        worldStreamer->setVegetation({}, {}, props);
    }

    const SceneObject* viewer = runtimeView ? runtimeCamera : nullptr;
    if (runtimeView && xrSystem.isRunning()) {
        if (const SceneObject* xrCamera = findXRCameraObject()) viewer = xrCamera;
    }
    const glm::vec3 focus = viewer ? viewer->position : camera.position;
    const bool wantCollision = (isPlaying || playerMode || specMode) && physics && physics->isReady();
    worldStreamer->update(glm::dvec3(focus), wantCollision, physics.get());

    renderer.setStreamedTerrain(&worldStreamer->tiles());
    renderer.setWorldFarPlane(config.viewDistance);
    World::OceanParams ocean;
    if (config.oceanEnabled) {
        ocean.enabled = true;
        ocean.seaLevel = static_cast<float>(worldStreamer->seaLevel());
        ocean.waveAmplitude = config.oceanWaveAmplitude;
        ocean.waveLength = config.oceanWaveLength;
        ocean.waveSpeed = config.oceanWaveSpeed;
        ocean.windDegrees = config.oceanWindDegrees;
        ocean.choppiness = config.oceanChoppiness;
        ocean.clarity = config.oceanClarity;
        ocean.foam = config.oceanFoam;
        ocean.reflection = config.oceanReflection;
        ocean.quality = config.oceanQuality;
        ocean.shallowColor = config.oceanShallowColor;
        ocean.deepColor = config.oceanDeepColor;
        ocean.nearGrid = worldStreamer->oceanNearGrid();
        ocean.farGrid = worldStreamer->oceanFarGrid();
    }
    renderer.setOcean(ocean);

    static const bool logWorld = std::getenv("MODU_WORLD_LOG") != nullptr;
    if (logWorld && glfwGetTime() >= nextWorldLogTime) {
        std::fprintf(stderr, "[World] %s\n", worldStreamer->describe().c_str());
        nextWorldLogTime = glfwGetTime() + 1.5;
    }
}
