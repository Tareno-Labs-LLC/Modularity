#include "MaterialSlots.h"

#include "ModelLoader.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace {

const OBJLoader::LoadedMesh* RendererMeshInfo(const SceneObject& obj) {
    if (!obj.hasRenderer || obj.meshId < 0) return nullptr;
    if (obj.renderType == RenderType::OBJMesh) return g_objLoader.getMeshInfo(obj.meshId);
    if (obj.renderType == RenderType::Model) return getModelLoader().getMeshInfo(obj.meshId);
    return nullptr;
}

const std::string& SlotTag(const SceneObject& obj, int slot) {
    return slot >= 0 && static_cast<size_t>(slot) < obj.materialTags.size() && !obj.materialTags[slot].empty()
        ? obj.materialTags[static_cast<size_t>(slot)]
        : obj.tag;
}

// Squared distance from p to triangle abc (Ericson, Real-Time Collision Detection 5.1.5).
float TriangleDistanceSq(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const auto distanceSq = [&](const glm::vec3& q) { return glm::dot(p - q, p - q); };
    const glm::vec3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) return distanceSq(a);
    const glm::vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) return distanceSq(b);
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) return distanceSq(a + ab * (d1 / std::max(d1 - d3, FLT_MIN)));
    const glm::vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) return distanceSq(c);
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) return distanceSq(a + ac * (d2 / std::max(d2 - d6, FLT_MIN)));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f) {
        return distanceSq(b + (c - b) * ((d4 - d3) / std::max((d4 - d3) + (d5 - d6), FLT_MIN)));
    }
    const float sum = va + vb + vc;
    if (!(std::abs(sum) > FLT_MIN)) return distanceSq(a);
    return distanceSq(a + ab * (vb / sum) + ac * (vc / sum));
}

float BoxDistanceSq(const glm::vec3& p, const glm::vec3& lo, const glm::vec3& hi) {
    const glm::vec3 d = glm::max(glm::max(lo - p, p - hi), glm::vec3(0.0f));
    return glm::dot(d, d);
}

} // namespace

const OBJLoader::LoadedMesh* ColliderMeshInfo(const SceneObject& obj) {
    const OBJLoader::LoadedMesh* info = RendererMeshInfo(obj);
    const int slot = obj.collider.materialSlot;
    if (info && slot >= 0 && static_cast<size_t>(slot) < info->partMeshIds.size()) {
        if (const auto* part = getModelLoader().getMeshInfo(info->partMeshIds[static_cast<size_t>(slot)])) return part;
    }
    return info;
}

int MaterialSlotAtPoint(const SceneObject& obj, const glm::vec3& worldPoint) {
    const OBJLoader::LoadedMesh* info = IsMultiMaterialModel(obj) ? RendererMeshInfo(obj) : nullptr;
    if (!info || info->partMeshIds.size() < 2) return 0;
    const bool meshCollider = obj.hasCollider && (obj.collider.type == ColliderType::Mesh ||
                                                  obj.collider.type == ColliderType::ConvexMesh);
    if (meshCollider && obj.collider.materialSlot >= 0 &&
        static_cast<size_t>(obj.collider.materialSlot) < info->partMeshIds.size()) {
        return obj.collider.materialSlot;
    }

    // Distances are measured in world scale: a stretched object would otherwise pick a surface
    // that is only near in its own squashed space.
    const glm::mat3 rotation = glm::mat3(
        glm::rotate(glm::rotate(glm::rotate(glm::mat4(1.0f),
            glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f)),
            glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f)),
            glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f)));
    glm::vec3 point = glm::transpose(rotation) * (worldPoint - obj.position);
    if (meshCollider) point -= obj.collider.offset;

    int bestSlot = 0;
    float best = FLT_MAX;
    for (size_t slot = 0; slot < info->partMeshIds.size(); ++slot) {
        const auto* part = getModelLoader().getMeshInfo(info->partMeshIds[slot]);
        if (!part) continue;
        const glm::vec3 boundsA = part->boundsMin * obj.scale, boundsB = part->boundsMax * obj.scale;
        if (BoxDistanceSq(point, glm::min(boundsA, boundsB), glm::max(boundsA, boundsB)) >= best) continue;
        const bool indexed = part->triangleIndices.size() >= 3 && !part->positions.empty();
        const size_t corners = indexed ? part->triangleIndices.size() : part->triangleVertices.size();
        const auto corner = [&](size_t i) {
            return (indexed ? part->positions[part->triangleIndices[i]] : part->triangleVertices[i]) * obj.scale;
        };
        for (size_t i = 0; i + 2 < corners; i += 3) {
            const glm::vec3 a = corner(i), b = corner(i + 1), c = corner(i + 2);
            if (BoxDistanceSq(point, glm::min(a, glm::min(b, c)), glm::max(a, glm::max(b, c))) >= best) continue;
            const float distance = TriangleDistanceSq(point, a, b, c);
            if (distance < best) {
                best = distance;
                bestSlot = static_cast<int>(slot);
            }
        }
    }
    return bestSlot;
}

const std::string& SurfaceTagAtPoint(const SceneObject& obj, const glm::vec3* worldPoint) {
    if (!worldPoint || !IsMultiMaterialModel(obj)) return obj.tag;
    // Searching the mesh is only worth it when the answer depends on the slot.
    bool differs = false;
    for (size_t slot = 1; slot < obj.meshParts.size() && !differs; ++slot) {
        differs = SlotTag(obj, static_cast<int>(slot)) != SlotTag(obj, 0);
    }
    return SlotTag(obj, differs ? MaterialSlotAtPoint(obj, *worldPoint) : 0);
}
