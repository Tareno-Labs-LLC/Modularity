
#include "../Engine.h"

#include "XRInput.h"
#include "XRSystem.h"

#include <algorithm>
#include <cmath>

namespace {

using Modularity::XR::XRDevice;
using Modularity::XR::XRPoseKind;

XRDevice ToXRDevice(XRHand hand) {
    return (hand == XRHand::Right) ? XRDevice::Right : XRDevice::Left;
}

XRPoseKind ToXRPoseKind(XRControllerPoseSource source) {
    return (source == XRControllerPoseSource::Aim) ? XRPoseKind::Aim : XRPoseKind::Grip;
}

// Absolute, never accumulated: a frame with no valid pose leaves the last one in place
// instead of stacking the tracking offset on top of it again.
void ApplyPoseToLocalTransform(SceneObject& obj, const Modularity::XR::XRPose& pose,
                               bool trackPosition, bool trackRotation, float scale,
                               const glm::vec3& trackingOffset) {
    if (trackPosition && pose.positionValid) {
        obj.localPosition = trackingOffset + pose.position * scale;
    }
    if (trackRotation && pose.orientationValid) {
        obj.localRotation = NormalizeEulerDegrees(QuatToEulerXYZDegrees(pose.rotation));
    }
    obj.localInitialized = true;
}

float DistanceSquared(const glm::vec3& a, const glm::vec3& b) {
    const glm::vec3 d = a - b;
    return glm::dot(d, d);
}

// A world-space ModuGUI canvas an XR pointer may drive.
bool AcceptsXRPointer(const SceneObject& canvas, uint32_t interactionMask, int canvasId) {
    if (!canvas.hasUI || canvas.ui.type != UIElementType::Canvas || !canvas.ui.renderIn3D ||
        !canvas.ui.interactable || !IsObjectEnabledInHierarchy(canvas)) return false;
    if (canvasId >= 0 && canvas.id != canvasId) return false;
    if (canvas.layer >= 0 && canvas.layer < 32 && !(interactionMask & (1u << canvas.layer))) return false;
    return std::abs(canvas.scale.x * canvas.scale.y * canvas.scale.z) >= 1e-8f;
}

// Same matrix the renderer draws the canvas quad with (BuildSceneObjectModelMatrix).
glm::mat4 CanvasModelMatrix(const SceneObject& canvas) {
    return glm::translate(glm::mat4(1), canvas.position) *
        glm::mat4_cast(EulerXYZDegreesToQuat(canvas.rotation)) *
        glm::scale(glm::mat4(1), canvas.scale);
}

ImVec2 CanvasLocalToPixels(const SceneObject& canvas, const glm::vec3& local) {
    return ImVec2((local.x + 0.5f) * std::max(1.0f, canvas.ui.size.x),
                  (0.5f - local.y) * std::max(1.0f, canvas.ui.size.y));
}

// Where a ray interactor's ray starts: its object, moved by the local Origin Offset.
glm::vec3 XRRayOrigin(const SceneObject& interactor) {
    return interactor.position +
        EulerXYZDegreesToQuat(interactor.rotation) * interactor.xrRayInteractor.originOffset;
}

// How close to the surface a poke must come to press, and how far it may drift
// back before releasing (hysteresis keeps tracking jitter from double-clicking).
float XRPokeTouchDepth(float interactionRadius) {
    return std::clamp(interactionRadius * 0.25f, 0.005f, 0.03f);
}

} // namespace

const SceneObject* Engine::findXROriginObject() const {
    const SceneObject* found = nullptr;
    int extras = 0;
    for (const SceneObject& obj : sceneObjects) {
        if (!obj.hasXROrigin || !obj.xrOrigin.enabled) continue;
        if (!IsObjectEnabledInHierarchy(obj)) continue;
        if (!found) {
            found = &obj;
        } else {
            ++extras;
        }
    }
    if (extras > 0) {
        static int warnedForCount = -1;
        if (warnedForCount != extras) {
            warnedForCount = extras;
            std::fprintf(stderr,
                         "[OpenXR Warning] Scene has %d enabled XR Origins; using the first "
                         "and ignoring the rest.\n",
                         extras + 1);
        }
    }
    return found;
}

const SceneObject* Engine::findXRCameraObject() const {
    for (const SceneObject& obj : sceneObjects) {
        if (!obj.hasXRCamera || !obj.xrCamera.enabled) continue;
        if (!IsObjectEnabledInHierarchy(obj)) continue;
        if (!obj.hasCamera) continue;
        return &obj;
    }
    return nullptr;
}

Modularity::XR::XRTrackingOrigin Engine::resolveXRTrackingOrigin() const {
    const Modularity::XR::XRTrackingOrigin project =
        projectManager.currentProject.openXRSettings.trackingOrigin;
    const SceneObject* origin = findXROriginObject();
    if (!origin) return project;
    switch (origin->xrOrigin.trackingOriginMode) {
        case XROriginComponent::Mode::Floor: return Modularity::XR::XRTrackingOrigin::Floor;
        case XROriginComponent::Mode::EyeLevel: return Modularity::XR::XRTrackingOrigin::Eye;
        default: return project;
    }
}

// Camera Y Offset lifts the whole tracking space (head and hands together) and only in
// Eye Level, where the space's origin sits at the recentred head rather than on the floor.
// In Floor the tracked height already is the player's height; adding to it floats them.
glm::vec3 Engine::xrTrackingOffset(const SceneObject& origin) const {
    const Modularity::XR::XRTrackingOrigin active = xrSystem.isCreated()
        ? xrSystem.session().effectiveTrackingOrigin()
        : resolveXRTrackingOrigin();
    if (active != Modularity::XR::XRTrackingOrigin::Eye) return glm::vec3(0.0f);
    return glm::vec3(0.0f, origin.xrOrigin.cameraYOffset, 0.0f);
}

// The same tracking-to-world transform has to drive the headset's eyes and the tracked
// objects (XR Camera, controllers), or the camera object, its children and the audio
// listener drift away from where the player actually sees from.
glm::mat4 Engine::computeXROriginToWorld(const SceneObject* origin) const {
    if (!origin) return glm::mat4(1.0f);
    const float rigScale = std::max(0.01f, origin->xrOrigin.rigScale);
    return glm::translate(glm::mat4(1.0f), origin->position) *
           glm::mat4_cast(EulerXYZDegreesToQuat(origin->rotation)) *
           glm::translate(glm::mat4(1.0f), xrTrackingOffset(*origin)) *
           glm::scale(glm::mat4(1.0f), glm::vec3(rigScale));
}

void Engine::updateXRComponents(float deltaTime) {
#if !MODULARITY_HAS_OPENXR
    (void)deltaTime;
#else
    if (!isXRRequestedByProject()) return;
#if !MODULARITY_RUNTIME_ONLY
    // Editing must never write tracked poses into the saved scene rig. The workspace is laid
    // out in the project's tracking space, so drop back to it if a Play session changed it.
    if (vrEditor.requested && !playerMode && !isPlaying) {
        std::string trackingError;
        xrSystem.setTrackingOrigin(projectManager.currentProject.openXRSettings.trackingOrigin,
                                   trackingError);
        xrSystem.setOriginToWorld(vrEditor.sceneFromTracking);
        return;
    }
#endif

    const Modularity::XR::XRInputState& input = Modularity::XR::InputState();

    // The scene's XR Origin picks the tracking space; Follow Project Settings keeps the
    // project's. Swapped here, between frames, never inside beginFrame/endFrame.
    if (xrSystem.isCreated()) {
        Modularity::XR::XRTrackingOrigin wanted = resolveXRTrackingOrigin();
#if !MODULARITY_RUNTIME_ONLY
        // The VR editor's panels (Stop Play included) are anchored in the project's tracking
        // space, so Play from the VR editor stays in it rather than stranding them overhead.
        if (vrEditor.requested && !playerMode) {
            wanted = projectManager.currentProject.openXRSettings.trackingOrigin;
        }
#endif
        std::string trackingError;
        if (!xrSystem.setTrackingOrigin(wanted, trackingError) && !trackingError.empty()) {
            addConsoleMessage("OpenXR tracking origin: " + trackingError,
                              ConsoleMessageType::Warning);
        }
    }

    const SceneObject* origin = findXROriginObject();
    const float rigScale = origin ? std::max(0.01f, origin->xrOrigin.rigScale) : 1.0f;
    const glm::vec3 trackingOffset = origin ? xrTrackingOffset(*origin) : glm::vec3(0.0f);
    xrSystem.setOriginToWorld(computeXROriginToWorld(origin));

    if (!input.sessionActive) {
        return;
    }

    for (SceneObject& obj : sceneObjects) {
        if (!obj.hasXRCamera || !obj.xrCamera.enabled) continue;
        if (!obj.xrCamera.applyTracking) continue;
        if (!IsObjectEnabledInHierarchy(obj)) continue;
        ApplyPoseToLocalTransform(obj, input.headPose, obj.xrCamera.trackPosition,
                                  obj.xrCamera.trackRotation, rigScale, trackingOffset);
    }

    for (SceneObject& obj : sceneObjects) {
        if (!obj.hasXRController || !obj.xrController.enabled) continue;
        const XRControllerComponent& controller = obj.xrController;
        const Modularity::XR::XRControllerState& state =
            input.controller(ToXRDevice(controller.hand));

        if (controller.hideWhenNotTracked) {
            const bool tracked = state.active && state.gripPose.isTracked();
            if (obj.enabled != tracked) obj.enabled = tracked;
            if (!tracked) continue;
        }
        if (!IsObjectEnabledInHierarchy(obj)) continue;

        ApplyPoseToLocalTransform(obj, state.pose(ToXRPoseKind(controller.poseSource)),
                                  controller.trackPosition, controller.trackRotation, rigScale,
                                  trackingOffset);
    }

    for (SceneObject& obj : sceneObjects) {
        if (!obj.hasXRActionBasedController || !obj.xrActionBasedController.enabled) continue;
        XRActionBasedControllerComponent& c = obj.xrActionBasedController;
        if (!IsObjectEnabledInHierarchy(obj)) {
            c.selectHeld = c.selectStarted = c.selectEnded = false;
            c.activateHeld = c.activateStarted = c.activateEnded = false;
            c.uiPressHeld = false;
            continue;
        }

        const Modularity::XR::XRControllerState& state = input.controller(ToXRDevice(c.hand));
        const auto readButton = [&state](int button) {
            if (button < 0 || button >= static_cast<int>(Modularity::XR::XRButton::Count)) {
                return std::pair<bool, bool>(false, false);
            }
            const size_t index = static_cast<size_t>(button);
            return std::pair<bool, bool>(state.buttons[index], state.previousButtons[index]);
        };

        const auto [selectNow, selectPrev] = readButton(c.selectButton);
        c.selectHeld = selectNow;
        c.selectStarted = selectNow && !selectPrev;
        c.selectEnded = !selectNow && selectPrev;

        const auto [activateNow, activatePrev] = readButton(c.activateButton);
        c.activateHeld = activateNow;
        c.activateStarted = activateNow && !activatePrev;
        c.activateEnded = !activateNow && activatePrev;

        c.uiPressHeld = readButton(c.uiPressButton).first;
    }

    // Tracking writes local poses. Publish their world poses before interaction
    // and scripts read them, rather than leaving them one tracking sample behind.
    updateHierarchyWorldTransforms();
    updateXRInteraction(deltaTime);
#endif
}

XRActionBasedControllerComponent* Engine::findXRActionController(const SceneObject& interactor) {
    const SceneObject* node = &interactor;
    for (size_t depth = 0; node && depth <= sceneObjects.size(); ++depth) {
        if (node->hasXRActionBasedController) {
            return node->xrActionBasedController.enabled
                ? &const_cast<SceneObject*>(node)->xrActionBasedController : nullptr;
        }
        node = findObjectById(node->parentId);
    }
    return nullptr;
}

// Intersect in canvas-local space so rotation, nonuniform scale and negative
// scale match the rendered quad. Distance remains in world units.
int Engine::raycastXRCanvas(const SceneObject& interactor, float& distance,
                            ImVec2& position, int canvasId) const {
    const glm::vec3 direction = EulerXYZDegreesToQuat(interactor.rotation) * glm::vec3(0, 0, -1);
    int hitId = -1;
    for (const SceneObject& canvas : sceneObjects) {
        if (!AcceptsXRPointer(canvas, interactor.xrRayInteractor.interactionMask, canvasId)) continue;
        const glm::mat4 inverse = glm::inverse(CanvasModelMatrix(canvas));
        const glm::vec3 localOrigin(inverse * glm::vec4(XRRayOrigin(interactor), 1));
        const glm::vec3 localDirection(inverse * glm::vec4(direction, 0));
        if (std::abs(localDirection.z) < 1e-6f) continue;
        const float t = -localOrigin.z / localDirection.z;
        if (!std::isfinite(t) || t < 0 || t > distance) continue;
        const glm::vec3 local = localOrigin + localDirection * t;
        // A captured drag may leave the quad; keep its coordinates until release.
        if (canvasId < 0 && (std::abs(local.x) > 0.5f || std::abs(local.y) > 0.5f)) continue;
        distance = t;
        position = CanvasLocalToPixels(canvas, local);
        hitId = canvas.id;
    }
    return hitId;
}

// Nearest canvas whose quad the point is over, within `distance` (world units) of
// its plane. On return `distance` is the point's unsigned distance to that plane.
// With canvasId (a captured poke) the quad bounds and distance limit are not applied,
// so a drag keeps its coordinates until release.
int Engine::pokeXRCanvas(const glm::vec3& point, uint32_t interactionMask, float& distance,
                         ImVec2& position, int canvasId) const {
    int hitId = -1;
    for (const SceneObject& canvas : sceneObjects) {
        if (!AcceptsXRPointer(canvas, interactionMask, canvasId)) continue;
        // The scale is diagonal, so the quad's plane normal is just the rotated +Z.
        const glm::vec3 normal = EulerXYZDegreesToQuat(canvas.rotation) * glm::vec3(0, 0, 1);
        const float planeDistance = std::abs(glm::dot(point - canvas.position, normal));
        if (!std::isfinite(planeDistance)) continue;
        if (canvasId < 0 && planeDistance > distance) continue;
        const glm::vec3 local(glm::inverse(CanvasModelMatrix(canvas)) * glm::vec4(point, 1));
        if (canvasId < 0 && (std::abs(local.x) > 0.5f || std::abs(local.y) > 0.5f)) continue;
        distance = planeDistance;
        position = CanvasLocalToPixels(canvas, local);
        hitId = canvas.id;
    }
    return hitId;
}

void Engine::updateXRUiInput() {
#if MODULARITY_HAS_OPENXR
    const auto& input = Modularity::XR::InputState();
    const bool interactionOn = (isPlaying || playerMode) && isXRRequestedByProject() &&
        projectManager.currentProject.openXRSettings.interaction.enabled;
    // Editor Play with no headset: interactors work from wherever their objects are
    // (drag the hands in the Scene view). Pokes click by touch; there is no trigger.
    bool desktopPreview = false;
#if !MODULARITY_RUNTIME_ONLY
    desktopPreview = interactionOn && !playerMode && !input.sessionActive;
#endif
    const bool active = interactionOn && (desktopPreview || (input.sessionActive && input.hasFocus));
    renderer.xrDesktopPreview = desktopPreview;
    SceneObject* pointer = nullptr;
    int canvasId = -1;
    ImVec2 position(-FLT_MAX, -FLT_MAX);
    float nearest = FLT_MAX;
    bool held = false;
    bool pressStarted = false;
    bool pointerDirect = false;
    bool pointerTouching = false;
    const auto buttonStarted = [](const Modularity::XR::XRControllerState& state, int button) {
        return button >= 0 && button < static_cast<int>(Modularity::XR::XRButton::Count) &&
            state.buttons[static_cast<size_t>(button)] && !state.previousButtons[static_cast<size_t>(button)];
    };
    const XRActionBasedControllerComponent* directController = nullptr;
    for (SceneObject& obj : sceneObjects) {
        if (!obj.hasXRDirectInteractor) continue;
        obj.xrDirectInteractor.uiHovering = false;
        obj.xrDirectInteractor.uiTouching = false;
    }
    if (desktopPreview) {
        for (SceneObject& obj : sceneObjects) {
            if (!obj.hasXRRayInteractor) continue;
            XRRayInteractorComponent& ray = obj.xrRayInteractor;
            ray.hasHit = false;
            if (!ray.enabled || !ray.uiInteraction || !IsObjectEnabledInHierarchy(obj)) continue;
            float distance = std::max(0.01f, ray.maxDistance);
            ImVec2 unused;
            if (raycastXRCanvas(obj, distance, unused) >= 0) {
                ray.hasHit = true;
                ray.hitPoint = XRRayOrigin(obj) +
                    EulerXYZDegreesToQuat(obj.rotation) * glm::vec3(0.0f, 0.0f, -distance);
            }
        }
    }
    if (active) {
        // Direct interactors poke first. One touching or pressing owns the pointer over
        // every ray; one merely hovering only keeps its own controller's ray off the
        // canvas, so the hand holding a menu doesn't block the other hand's ray.
        for (SceneObject& obj : sceneObjects) {
            if (!obj.hasXRDirectInteractor || !obj.xrDirectInteractor.enabled ||
                !obj.xrDirectInteractor.uiInteraction || !IsObjectEnabledInHierarchy(obj)) continue;
            if (xrUiCapturedInteractorId >= 0 &&
                (!xrUiCapturedDirect || obj.id != xrUiCapturedInteractorId)) continue;
            auto* controller = findXRActionController(obj);
            if (!controller) continue;
            const auto& state = input.controller(ToXRDevice(controller->hand));
            if (!desktopPreview &&
                (!state.active || (!state.aimPose.isTracked() && !state.gripPose.isTracked()))) continue;
            XRDirectInteractorComponent& direct = obj.xrDirectInteractor;
            const float radius = std::max(0.001f, direct.interactionRadius);
            const glm::vec3 pokePoint =
                obj.position + EulerXYZDegreesToQuat(obj.rotation) * direct.uiPokeOffset;
            float distance = radius;
            ImVec2 hitPosition(-FLT_MAX, -FLT_MAX);
            const int hit = pokeXRCanvas(pokePoint, direct.interactionMask,
                                         distance, hitPosition, xrUiCapturedCanvasId);
            const float touchDepth = XRPokeTouchDepth(radius);
            const bool wasTouching = obj.id == xrUiPokeTouchingId;
            const bool touching = hit >= 0 && distance <= (wasTouching ? touchDepth * 1.5f : touchDepth);
            direct.uiPokePoint = pokePoint;
            direct.uiHovering = hit >= 0;
            direct.uiTouching = touching;
            if (xrUiCapturedInteractorId >= 0) {
                pointer = &obj;
                canvasId = xrUiCapturedCanvasId;
                position = hitPosition;
                held = controller->uiPressHeld || touching;
                pointerDirect = true;
                pointerTouching = touching;
                directController = controller;
                break;
            }
            if (hit < 0 || distance >= nearest) continue;
            pointer = &obj;
            canvasId = hit;
            position = hitPosition;
            nearest = distance;
            held = controller->uiPressHeld || touching;
            pressStarted = buttonStarted(state, controller->uiPressButton) || (touching && !wasTouching);
            pointerDirect = true;
            pointerTouching = touching;
            directController = controller;
        }
    }
    if (active && (!pointer || (pointerDirect && !held && xrUiCapturedInteractorId < 0))) {
        bool rayFound = false;
        for (SceneObject& obj : sceneObjects) {
            if (!obj.hasXRRayInteractor || !obj.xrRayInteractor.enabled ||
                !obj.xrRayInteractor.uiInteraction || !IsObjectEnabledInHierarchy(obj)) continue;
            if (xrUiCapturedInteractorId >= 0 &&
                (xrUiCapturedDirect || obj.id != xrUiCapturedInteractorId)) continue;
            auto* controller = findXRActionController(obj);
            if (!controller || controller == directController) continue;
            const auto& state = input.controller(ToXRDevice(controller->hand));
            if (!desktopPreview &&
                (!state.active || (!state.aimPose.isTracked() && !state.gripPose.isTracked()))) continue;
            const bool started = buttonStarted(state, controller->uiPressButton);
            float distance = std::max(0.01f, obj.xrRayInteractor.maxDistance);
            ImVec2 hitPosition(-FLT_MAX, -FLT_MAX);
            const int hit = raycastXRCanvas(obj, distance, hitPosition, xrUiCapturedCanvasId);
            if (xrUiCapturedInteractorId >= 0) {
                pointer = &obj;
                canvasId = xrUiCapturedCanvasId;
                position = hitPosition;
                held = controller->uiPressHeld;
                break;
            }
            // Ray distances aren't comparable with a hovering poke's plane distance;
            // any ray hit replaces that hover.
            if (hit < 0 || (rayFound && distance >= nearest)) continue;
            // A nearer grabbed/hovered object takes precedence over UI behind it.
            if (obj.xrRayInteractor.hasHit && obj.xrRayInteractor.hoveredObjectId >= 0 &&
                DistanceSquared(XRRayOrigin(obj), obj.xrRayInteractor.hitPoint) < distance * distance) continue;
            rayFound = true;
            pointer = &obj;
            canvasId = hit;
            position = hitPosition;
            nearest = distance;
            held = controller->uiPressHeld;
            pressStarted = started;
            pointerDirect = false;
            pointerTouching = false;
        }
    }
    // One ImGui pointer owns a press until release. Pressing before entering a
    // canvas must not manufacture a new click when the ray later crosses it.
    if (pointer && canvasId >= 0) {
        if (xrUiCapturedInteractorId < 0) {
            held = held && pressStarted;
            if (held) {
                xrUiCapturedInteractorId = pointer->id;
                xrUiCapturedCanvasId = canvasId;
                xrUiCapturedDirect = pointerDirect;
            }
        }
        // In the desktop preview the mouse over a Game View canvas wins unless a poke is pressing.
        const auto existing = uiCanvas3DInputs.find(canvasId);
        const bool mouseOwns = desktopPreview && !held && existing != uiCanvas3DInputs.end() &&
                               existing->second.hasInput;
        auto& canvasInput = uiCanvas3DInputs[canvasId];
        if (!mouseOwns) {
            canvasInput.mousePos = position;
            canvasInput.mouseDown[0] = held;
            canvasInput.mouseDown[1] = canvasInput.mouseDown[2] = false;
            canvasInput.mouseWheel = 0;
            canvasInput.hasInput = true;
            canvasInput.hitT = -FLT_MAX; // XR pointer takes priority over the desktop mirror.
        }
    }
    if (!held || !pointer) {
        xrUiCapturedInteractorId = -1;
        xrUiCapturedCanvasId = -1;
        xrUiCapturedDirect = false;
    }
    xrUiPokeTouchingId = (pointer && pointerDirect && pointerTouching) ? pointer->id : -1;
#endif
}

void Engine::updateXRInteraction(float deltaTime) {
#if !MODULARITY_HAS_OPENXR
    (void)deltaTime;
#else
    if (!projectManager.currentProject.openXRSettings.interaction.enabled) return;

    xrInteractableScratch.clear();
    for (SceneObject& obj : sceneObjects) {
        if (!obj.hasXRGrabInteractable) continue;
        XRGrabInteractableComponent& grab = obj.xrGrabInteractable;
        grab.hoverEnteredThisFrame = false;
        grab.hoverExitedThisFrame = false;
        grab.selectEnteredThisFrame = false;
        grab.selectExitedThisFrame = false;
        grab.activatedThisFrame = false;
        grab.deactivatedThisFrame = false;
        if (!grab.enabled || !IsObjectEnabledInHierarchy(obj)) continue;
        xrInteractableScratch.push_back(obj.id);
    }

    const auto layerAllowed = [](uint32_t mask, int layer) {
        if (layer < 0 || layer > 31) return true;
        return (mask & (1u << static_cast<uint32_t>(layer))) != 0;
    };

    // One interactor component (ray or direct) on interactorObj. suppressHover keeps it
    // from hovering or starting a grab, while still tracking its hit for the line visual.
    const auto processInteractor = [&](SceneObject& interactorObj, bool isRay,
                                       XRActionBasedControllerComponent* controller,
                                       bool suppressHover) {
        int& hoveredId = isRay ? interactorObj.xrRayInteractor.hoveredObjectId
                               : interactorObj.xrDirectInteractor.hoveredObjectId;
        int& selectedId = isRay ? interactorObj.xrRayInteractor.selectedObjectId
                                : interactorObj.xrDirectInteractor.selectedObjectId;
        const uint32_t mask = isRay ? interactorObj.xrRayInteractor.interactionMask
                                    : interactorObj.xrDirectInteractor.interactionMask;

        int newHover = -1;
        if (isRay) {
            XRRayInteractorComponent& ray = interactorObj.xrRayInteractor;
            ray.hasHit = false;
            const glm::vec3 origin = XRRayOrigin(interactorObj);
            // The engine's XYZ order; glm::quat(euler) composes the other way round and
            // points the ray wrong once the controller is turned on more than one axis.
            const glm::quat rotation = EulerXYZDegreesToQuat(interactorObj.rotation);
            const glm::vec3 direction = glm::normalize(rotation * glm::vec3(0.0f, 0.0f, -1.0f));

            float bestDistance = ray.maxDistance;
            for (int candidateId : xrInteractableScratch) {
                SceneObject* candidate = findObjectById(candidateId);
                if (!candidate || !layerAllowed(mask, candidate->layer)) continue;
                const float largestAxis = std::max(candidate->scale.x,
                                                   std::max(candidate->scale.y, candidate->scale.z));
                const float radius = std::max(0.05f, largestAxis * 0.5f);
                const glm::vec3 toTarget = candidate->position - origin;
                const float along = glm::dot(toTarget, direction);
                if (along < 0.0f || along > bestDistance) continue;
                const glm::vec3 closest = origin + direction * along;
                if (DistanceSquared(closest, candidate->position) > radius * radius) continue;
                bestDistance = along;
                newHover = candidateId;
                ray.hitPoint = closest;
                ray.hasHit = true;
            }
            if (ray.uiInteraction) {
                ImVec2 canvasPosition;
                const int canvasId = raycastXRCanvas(interactorObj, bestDistance, canvasPosition);
                if (canvasId >= 0) {
                    newHover = -1; // UI in front of a grabbable consumes the ray.
                    ray.hitPoint = origin + direction * bestDistance;
                    ray.hasHit = true;
                }
            }
        } else {
            const XRDirectInteractorComponent& direct = interactorObj.xrDirectInteractor;
            const float radius = direct.interactionRadius;
            float bestDistanceSq = radius * radius;
            for (int candidateId : xrInteractableScratch) {
                SceneObject* candidate = findObjectById(candidateId);
                if (!candidate || !layerAllowed(mask, candidate->layer)) continue;
                const float distanceSq = DistanceSquared(candidate->position, interactorObj.position);
                if (distanceSq > bestDistanceSq) continue;
                bestDistanceSq = distanceSq;
                newHover = candidateId;
            }
        }
        if (suppressHover) newHover = -1;

        if (newHover != hoveredId) {
            if (SceneObject* previous = findObjectById(hoveredId)) {
                if (previous->hasXRGrabInteractable) {
                    previous->xrGrabInteractable.hoverExitedThisFrame = true;
                    previous->xrGrabInteractable.hoveredByObjectId = -1;
                }
            }
            if (SceneObject* current = findObjectById(newHover)) {
                if (current->hasXRGrabInteractable) {
                    current->xrGrabInteractable.hoverEnteredThisFrame = true;
                    current->xrGrabInteractable.hoveredByObjectId = interactorObj.id;
                }
            }
            hoveredId = newHover;
        }

        const bool selectStarted = controller && controller->selectStarted;
        const bool selectEnded = controller && controller->selectEnded;

        if (selectStarted && selectedId < 0 && hoveredId >= 0) {
            if (SceneObject* target = findObjectById(hoveredId)) {
                if (beginXRGrab(*target, interactorObj, controller)) {
                    selectedId = hoveredId;
                    target->xrGrabInteractable.selectEnteredThisFrame = true;
                }
            }
        } else if (selectEnded && selectedId >= 0) {
            if (SceneObject* target = findObjectById(selectedId)) {
                endXRGrab(*target, interactorObj);
                target->xrGrabInteractable.selectExitedThisFrame = true;
            }
            selectedId = -1;
        }

        if (controller && selectedId >= 0) {
            if (SceneObject* target = findObjectById(selectedId)) {
                if (controller->activateStarted) {
                    target->xrGrabInteractable.activatedThisFrame = true;
                } else if (controller->activateEnded) {
                    target->xrGrabInteractable.deactivatedThisFrame = true;
                }
            }
        }

        if (selectedId >= 0) {
            if (SceneObject* target = findObjectById(selectedId)) {
                updateXRGrabFollow(*target, interactorObj, deltaTime);
            } else {
                selectedId = -1;
            }
        }
    };

    for (SceneObject& interactorObj : sceneObjects) {
        const bool hasRay = interactorObj.hasXRRayInteractor && interactorObj.xrRayInteractor.enabled;
        const bool hasDirect =
            interactorObj.hasXRDirectInteractor && interactorObj.xrDirectInteractor.enabled;
        if (!hasRay && !hasDirect) continue;
        if (!IsObjectEnabledInHierarchy(interactorObj)) continue;

        XRActionBasedControllerComponent* controller = findXRActionController(interactorObj);

        // Both may sit on one controller. Direct goes first and, while it is near or
        // holding something, the ray on the same object stays out of the way.
        bool directBusy = false;
        if (hasDirect) {
            processInteractor(interactorObj, false, controller, false);
            directBusy = interactorObj.xrDirectInteractor.hoveredObjectId >= 0 ||
                         interactorObj.xrDirectInteractor.selectedObjectId >= 0;
        }
        if (hasRay) processInteractor(interactorObj, true, controller, directBusy);
    }
#endif
}

bool Engine::beginXRGrab(SceneObject& interactable, SceneObject& interactor,
                         XRActionBasedControllerComponent* controller) {
    XRGrabInteractableComponent& grab = interactable.xrGrabInteractable;
    if (grab.heldByObjectId >= 0) return false;

    const bool isRight = controller && controller->hand == XRHand::Right;
    if (isRight && !grab.allowRightHand) return false;
    if (!isRight && !grab.allowLeftHand) return false;

    grab.heldByObjectId = interactor.id;

    if (interactable.hasRigidbody) {
        grab.wasKinematic = interactable.rigidbody.isKinematic;
        grab.hadGravity = interactable.rigidbody.useGravity;
        grab.stateSaved = true;
        if (grab.movementType != XRGrabInteractableComponent::MovementType::VelocityTracking) {
            interactable.rigidbody.isKinematic = true;
            interactable.rigidbody.useGravity = false;
        } else {
            interactable.rigidbody.useGravity = false;
        }
    }

    if (controller && controller->enableHaptics) {
        Modularity::XR::XRHapticRequest pulse;
        pulse.device = (controller->hand == XRHand::Right) ? Modularity::XR::XRDevice::Right
                                                           : Modularity::XR::XRDevice::Left;
        pulse.amplitude = controller->hapticAmplitude;
        pulse.duration = controller->hapticDuration;
        Modularity::XR::RequestHapticPulse(pulse);
    }
    return true;
}

void Engine::updateXRGrabFollow(SceneObject& interactable, SceneObject& interactor,
                                float deltaTime) {
    const XRGrabInteractableComponent& grab = interactable.xrGrabInteractable;

    glm::vec3 targetPosition = interactor.position;
    glm::quat targetRotation = EulerXYZDegreesToQuat(interactor.rotation);
    if (grab.attachTransformId >= 0) {
        if (const SceneObject* attach = findObjectById(grab.attachTransformId)) {
            const glm::vec3 offset = attach->position - interactable.position;
            targetPosition -= targetRotation * offset;
        }
    }

    switch (grab.movementType) {
        case XRGrabInteractableComponent::MovementType::VelocityTracking: {
            if (interactable.hasRigidbody && deltaTime > 1e-5f) {
                const glm::vec3 delta = targetPosition - interactable.position;
                const glm::vec3 velocity = delta / deltaTime;
                setRigidbodyVelocityFromScript(interactable.id, velocity);
                if (grab.trackRotation) {
                    interactable.rotation =
                        NormalizeEulerDegrees(QuatToEulerXYZDegrees(targetRotation));
                    syncLocalTransform(interactable);
                }
                break;
            }
            [[fallthrough]];
        }
        case XRGrabInteractableComponent::MovementType::Instant:
        case XRGrabInteractableComponent::MovementType::Kinematic:
        default: {
            if (grab.trackPosition) interactable.position = targetPosition;
            if (grab.trackRotation) {
                interactable.rotation = NormalizeEulerDegrees(QuatToEulerXYZDegrees(targetRotation));
            }
            syncLocalTransform(interactable);
            if (interactable.hasRigidbody) {
                teleportPhysicsActorFromScript(interactable.id, interactable.position,
                                               interactable.rotation);
            }
            break;
        }
    }
}

void Engine::endXRGrab(SceneObject& interactable, SceneObject& interactor) {
    XRGrabInteractableComponent& grab = interactable.xrGrabInteractable;
    grab.heldByObjectId = -1;

    if (interactable.hasRigidbody && grab.stateSaved) {
        interactable.rigidbody.isKinematic = grab.wasKinematic;
        interactable.rigidbody.useGravity = grab.hadGravity;
        grab.stateSaved = false;
    }

    if (!grab.throwOnDetach || !interactable.hasRigidbody) return;

#if MODULARITY_HAS_OPENXR
    const Modularity::XR::XRInputState& input = Modularity::XR::InputState();
    XRHand hand = XRHand::Right;
    if (interactor.hasXRActionBasedController) {
        hand = interactor.xrActionBasedController.hand;
    } else if (interactor.hasXRController) {
        hand = interactor.xrController.hand;
    }
    const Modularity::XR::XRControllerState& state =
        input.controller((hand == XRHand::Right) ? Modularity::XR::XRDevice::Right
                                                 : Modularity::XR::XRDevice::Left);
    if (state.hasVelocity) {
        setRigidbodyVelocityFromScript(interactable.id,
                                       state.velocity * grab.throwVelocityScale);
        setRigidbodyAngularVelocityFromScript(
            interactable.id, state.angularVelocity * grab.throwAngularVelocityScale);
    }
#else
    (void)interactor;
#endif
}
