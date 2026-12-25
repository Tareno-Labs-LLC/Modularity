// Infinite ocean: a camera-centred clipmap (Resources/Shaders/ocean_vert.glsl) shaded by frag.glsl?MODU_OCEAN.
// The surface has no vertex data and no per-frame allocation; the only GPU resources are two R32F ground-height
// textures (near / far, baked by the world streamer) that give the fragment stage the water depth for colour,
// transparency and shore foam. Wave motion is a pure function of world position and time (Gerstner sum), so both
// eyes, every ring and the water-height query API (World::OceanSurface) agree exactly.
#include "RenderTerrainInternal.h"

#include "World/OceanWaves.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace {
const std::string kOceanVert = "Resources/Shaders/ocean_vert.glsl";
const std::string kOceanFrag = "Resources/Shaders/frag.glsl?MODU_OCEAN";
const std::string kOceanEmpty;
constexpr int kHeightUnit = 20;
constexpr int kDensityUnit = 21;

// cells per ring side, ring count and base cell size by quality
struct OceanGridPlan { int cells; int rings; float baseCell; };
OceanGridPlan PlanFor(int quality) {
    switch (quality) {
        case 0: return {64, 9, 2.0f};     // 18 km reach
        case 1: return {96, 10, 1.5f};
        default: return {128, 11, 1.0f};  // ring 10 reaches 64 * 1024 = 65 km
    }
}

void UploadGrid(GLuint& tex, uint64_t& version, const World::HeightGrid* grid) {
    if (!grid || grid->res < 2 || grid->heights.size() < static_cast<size_t>(grid->res) * static_cast<size_t>(grid->res)) return;
    if (tex != 0 && version == grid->version) return;
    if (tex == 0) glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, grid->res, grid->res, 0, GL_RED, GL_FLOAT, grid->heights.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    version = grid->version;
}

glm::vec4 InfoOf(const World::HeightGrid* g) {
    if (!g || g->res < 2) return glm::vec4(0.0f);
    return glm::vec4(static_cast<float>(g->x0), static_cast<float>(g->z0), static_cast<float>(g->size), static_cast<float>(g->res));
}
}  // namespace

void Renderer::TerrainState::prepareOcean() {
    if (!ocean.enabled) return;
    UploadGrid(oceanNearTex, oceanNearVersion, ocean.nearGrid.get());
    UploadGrid(oceanFarTex, oceanFarVersion, ocean.farGrid.get());
}

size_t Renderer::TerrainState::appendOceanItem(const SceneObject& anyObject, const glm::mat4& view,
                                               const glm::vec3& cameraPosition, std::vector<SceneRenderItem>& items) {
    if (!ocean.enabled) return 0;
    if (!oceanDummyMesh) {
        static const float kTriangle[] = {0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
        oceanDummyMesh = std::make_unique<Mesh>(kTriangle, sizeof(kTriangle));
    }
    items.emplace_back();
    SceneRenderItem& item = items.back();
    glm::mat4 model(1.0f);
    InitLeaderItem(item, anyObject, oceanDummyMesh.get(), model, view, cameraPosition, kOceanVert, kOceanFrag, true);
    item.oceanItem = true;
    // Farthest and lowest thing in the scene: draw first among the blended items.
    item.cameraDistanceSq = 1.0e14f;
    item.cameraDepth = 1.0e7f;
    return 1;
}

void Renderer::TerrainState::bindOcean(Renderer& renderer, Shader* shader, const glm::vec3& cameraPosition) {
    if (!shader) return;
    const OceanGridPlan plan = PlanFor(ocean.quality);
    glActiveTexture(GL_TEXTURE0 + kHeightUnit);
    glBindTexture(GL_TEXTURE_2D, oceanNearTex);
    glActiveTexture(GL_TEXTURE0 + kDensityUnit);
    glBindTexture(GL_TEXTURE_2D, oceanFarTex);
    glActiveTexture(GL_TEXTURE0);
    shader->setInt("oceanNearTex", kHeightUnit);
    shader->setInt("oceanFarTex", kDensityUnit);
    shader->setVec4("oceanNearInfo", InfoOf(oceanNearTex ? ocean.nearGrid.get() : nullptr));
    shader->setVec4("oceanFarInfo", InfoOf(oceanFarTex ? ocean.farGrid.get() : nullptr));
    shader->setVec3("oceanCamera", cameraPosition);
    shader->setVec4("oceanGrid", glm::vec4(static_cast<float>(plan.cells), plan.baseCell, ocean.seaLevel, static_cast<float>(plan.rings)));

    using Clock = std::chrono::steady_clock;
    static const Clock::time_point start = Clock::now();
    const double t = std::chrono::duration<double>(Clock::now() - start).count();
    (void)renderer;
    World::OceanWaveTable table;
    World::BuildOceanWaveTable(ocean, t, table);
    for (int i = 0; i < World::kOceanWaveCount; ++i) {
        static const char* const kA[World::kOceanWaveCount] = {"oceanWaveA[0]", "oceanWaveA[1]", "oceanWaveA[2]", "oceanWaveA[3]", "oceanWaveA[4]", "oceanWaveA[5]"};
        static const char* const kB[World::kOceanWaveCount] = {"oceanWaveB[0]", "oceanWaveB[1]", "oceanWaveB[2]", "oceanWaveB[3]", "oceanWaveB[4]", "oceanWaveB[5]"};
        shader->setVec4(kA[i], table.a[i]);
        shader->setVec4(kB[i], table.b[i]);
    }
    shader->setVec3("oceanShallow", ocean.shallowColor);
    shader->setVec3("oceanDeep", ocean.deepColor);
    shader->setVec4("oceanParams", glm::vec4(ocean.clarity, ocean.reflection, ocean.foam, ocean.seaLevel));
    shader->setVec4("oceanParams2", glm::vec4(static_cast<float>(std::fmod(t, 3600.0)), ocean.quality >= 1 ? 1.0f : 0.5f,
                                              ocean.quality >= 1 ? 1.0f : 0.0f, 0.0f));
}

void Renderer::TerrainState::drawOcean(Shader* shader, long long& triangles) {
    if (!shader) return;
    const OceanGridPlan plan = PlanFor(ocean.quality);
    if (vegetationVao == 0) glGenVertexArrays(1, &vegetationVao);
    if (vegetationVao == 0) return;
    glBindVertexArray(vegetationVao);
    glDrawArraysInstanced(GL_TRIANGLES, 0, plan.cells * plan.cells * 6, plan.rings);
    glBindVertexArray(0);
    triangles += static_cast<long long>(plan.cells) * plan.cells * 2 * plan.rings;
}
