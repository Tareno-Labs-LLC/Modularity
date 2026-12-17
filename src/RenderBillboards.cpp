// Impostor trees for the distant forest. Each streamed tile owns a compact instance buffer (BillboardInstance, 16 B);
// the vertex stage (Resources/Shaders/billboard_vert.glsl) builds a camera-facing quad per instance from gl_VertexID,
// picks the atlas view that matches the viewing angle, thins out instances that are still drawn as meshes
// (rank vs. distance) and collapses the rest. Shading is the engine's own frag.glsl (MODU_BILLBOARD): sky light,
// sun, fog. The atlases are the 8-view albedo billboards shipped with the approved Oak Trees package.
#include "RenderTerrainInternal.h"

#include "../include/Platform/AssetSource.h"
#include "../include/Textures/StbFlipScope.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>

namespace {
const std::string kBillboardVert = "Resources/Shaders/billboard_vert.glsl";
const std::string kBillboardFrag = "Resources/Shaders/frag.glsl?MODU_BILLBOARD";
constexpr int kAtlasSize = 1024;
constexpr int kAtlasUnit = 20;
constexpr int kMaxTypes = 16;

bool Decode(const std::string& path, int& w, int& h, std::vector<uint8_t>& rgba) {
    if (path.empty()) return false;
    const std::vector<uint8_t> bytes = Modularity::Platform::GetAssetSource().ReadAll(path);
    if (bytes.empty()) return false;
    StbFlipScope noFlip(false);
    int channels = 0;
    unsigned char* data = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (!data || w <= 0 || h <= 0) { if (data) stbi_image_free(data); return false; }
    rgba.assign(data, data + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    stbi_image_free(data);
    return true;
}
}  // namespace

void Renderer::TerrainState::releaseBillboards() {
    if (billboardAtlas) glDeleteTextures(1, &billboardAtlas);
    billboardAtlas = 0;
    billboardAtlasKey.clear();
    for (auto& kv : entries) {
        Entry& e = kv.second;
        if (e.billboardVao) glDeleteVertexArrays(1, &e.billboardVao);
        if (e.billboardVbo) glDeleteBuffers(1, &e.billboardVbo);
        e.billboardVao = e.billboardVbo = 0;
    }
}

void Renderer::TerrainState::prepareBillboards(const std::vector<SceneObject>& objects, const std::vector<Batch>& batches) {
    if (!billboards.enabled || billboards.types.empty()) return;
    // ---- atlas array (rebuilt only when the type list / paths change) ----
    std::string key = std::to_string(billboards.version);
    for (const World::BillboardType& t : billboards.types) key += "|" + t.atlasPath;
    if (billboardAtlas == 0 || key != billboardAtlasKey) {
        if (billboardAtlas) glDeleteTextures(1, &billboardAtlas);
        glGenTextures(1, &billboardAtlas);
        glBindTexture(GL_TEXTURE_2D_ARRAY, billboardAtlas);
        const int layers = static_cast<int>(std::min<size_t>(billboards.types.size(), kMaxTypes));
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, kAtlasSize, kAtlasSize, layers, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        billboardRects.assign(static_cast<size_t>(kMaxTypes) * 8, glm::vec4(0.0f, 0.0f, 1.0f, 1.0f));
        billboardSizes.assign(kMaxTypes, glm::vec2(12.0f, 16.0f));
        for (int i = 0; i < layers; ++i) {
            const World::BillboardType& t = billboards.types[static_cast<size_t>(i)];
            billboardSizes[static_cast<size_t>(i)] = glm::vec2(t.width, t.height);
            int w = 0, h = 0;
            std::vector<uint8_t> px;
            if (!Decode(t.atlasPath, w, h, px) || w != kAtlasSize || h != kAtlasSize) {
                std::fprintf(stderr, "[Billboards] atlas '%s' unreadable or not %dx%d; layer left empty\n", t.atlasPath.c_str(), kAtlasSize, kAtlasSize);
                px.assign(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4u, 0);
                w = h = kAtlasSize;
            }
            // Transparent texels carry junk colour: bleed the neighbouring leaf colour in so mip levels do not halo.
            for (size_t k = 0; k < px.size(); k += 4) if (px[k + 3] == 0) { px[k] = 70; px[k + 1] = 95; px[k + 2] = 45; }
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, i, kAtlasSize, kAtlasSize, 1, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            // Tight bounds of the tree inside each of the 4 x 2 view cells (alpha > 32).
            for (int cell = 0; cell < 8; ++cell) {
                const int cx = cell % 4, cy = cell / 4;
                const int x0 = cx * (kAtlasSize / 4), y0 = cy * (kAtlasSize / 2);
                int minX = kAtlasSize, maxX = -1, minY = kAtlasSize, maxY = -1;
                for (int y = y0; y < y0 + kAtlasSize / 2; ++y)
                    for (int x = x0; x < x0 + kAtlasSize / 4; ++x)
                        if (px[(static_cast<size_t>(y) * kAtlasSize + x) * 4u + 3] > 32) {
                            minX = std::min(minX, x); maxX = std::max(maxX, x); minY = std::min(minY, y); maxY = std::max(maxY, y);
                        }
                glm::vec4 rect(0.0f, 0.0f, 1.0f, 1.0f);
                if (maxX >= minX && maxY >= minY)
                    rect = glm::vec4(static_cast<float>(minX) / kAtlasSize, static_cast<float>(minY) / kAtlasSize,
                                     static_cast<float>(maxX + 1) / kAtlasSize, static_cast<float>(maxY + 1) / kAtlasSize);
                billboardRects[static_cast<size_t>(i) * 8 + static_cast<size_t>(cell)] = rect;
            }
        }
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
        glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        billboardAtlasKey = key;
    }
    // ---- per-tile instance buffers ----
    for (const Batch& batch : batches) {
        const SceneObject& tile = objectAt(objects, batch.objectIndex);
        auto found = entries.find(batch.entryId);
        if (found == entries.end()) continue;
        Entry& e = found->second;
        const TerrainComponent& t = tile.terrain;
        if (e.billboardRevision == t.billboardRevision && (e.billboardVbo != 0 || !t.billboards)) continue;
        const size_t count = t.billboards ? t.billboards->size() : 0;
        if (count == 0) {
            if (e.billboardVao) glDeleteVertexArrays(1, &e.billboardVao);
            if (e.billboardVbo) glDeleteBuffers(1, &e.billboardVbo);
            e.billboardVao = e.billboardVbo = 0;
            e.billboardCount = 0;
            e.billboardRevision = t.billboardRevision;
            continue;
        }
        if (!e.billboardVbo) glGenBuffers(1, &e.billboardVbo);
        if (!e.billboardVao) glGenVertexArrays(1, &e.billboardVao);
        glBindVertexArray(e.billboardVao);
        glBindBuffer(GL_ARRAY_BUFFER, e.billboardVbo);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(count * sizeof(BillboardInstance)), t.billboards->data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(BillboardInstance), reinterpret_cast<void*>(0));
        glVertexAttribDivisor(0, 1);
        glEnableVertexAttribArray(1);
        glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(BillboardInstance), reinterpret_cast<void*>(offsetof(BillboardInstance, packed)));
        glVertexAttribDivisor(1, 1);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        e.billboardCount = static_cast<int>(count);
        e.billboardRevision = t.billboardRevision;
    }
}

size_t Renderer::TerrainState::appendBillboardItems(const std::vector<SceneObject>& objects, const glm::mat4& view,
                                                    const glm::vec3& cameraPosition, std::vector<SceneRenderItem>& items) {
    if (!billboards.enabled || billboardAtlas == 0) return 0;
    size_t appended = 0;
    const size_t oldSize = items.size();
    for (size_t batchIndex = 0; batchIndex < viewBatches.size(); ++batchIndex) {
        const Batch& batch = viewBatches[batchIndex];
        auto found = entries.find(batch.entryId);
        if (found == entries.end() || found->second.billboardCount <= 0 || found->second.billboardVao == 0) continue;
        const SceneObject& obj = objectAt(objects, batch.objectIndex);
        const glm::vec3 toTile = glm::vec3(batch.model[3]) - cameraPosition;
        if (glm::length(toTile) - obj.terrain.size * 0.75f > billboards.maxDistance) continue;
        items.emplace_back();
        SceneRenderItem& item = items.back();
        InitLeaderItem(item, obj, viewPool[batch.first], batch.model, view, cameraPosition, kBillboardVert, kBillboardFrag, false);
        item.billboardBatch = static_cast<int>(batchIndex);
        ++appended;
    }
    if (appended > 0) {
        const auto firstTransparent = std::find_if(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(oldSize),
            [](const SceneRenderItem& it) { return !it.sortOpaque; });
        std::rotate(firstTransparent, items.begin() + static_cast<std::ptrdiff_t>(oldSize), items.end());
    }
    return appended;
}

void Renderer::TerrainState::bindBillboards(Renderer& renderer, const Batch& batch, const SceneObject& tile, Shader* shader,
                                            const glm::vec3& cameraPosition) {
    (void)renderer; (void)tile;
    if (!shader) return;
    glActiveTexture(GL_TEXTURE0 + kAtlasUnit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, billboardAtlas);
    glActiveTexture(GL_TEXTURE0);
    shader->setInt("bbAtlas", kAtlasUnit);
    shader->setMat4("model", batch.model);
    shader->setVec3("bbCamera", cameraPosition);
    shader->setVec4("bbMesh", glm::vec4(billboards.meshFullDistance, billboards.meshEndDistance, 0.0f, billboards.maxDistance));
    // The rect / size tables are identical for every tile of a frame (and the program keeps its uniforms): set once per frame.
    if (billboardUniformEpoch != epoch) {
        billboardUniformEpoch = epoch;
        for (size_t i = 0; i < billboardRects.size(); ++i) {
            const std::string name = "bbRect[" + std::to_string(i) + "]";
            shader->setVec4(name.c_str(), billboardRects[i]);
        }
        for (size_t i = 0; i < billboardSizes.size(); ++i) {
            const std::string name = "bbSize[" + std::to_string(i) + "]";
            shader->setVec2(name.c_str(), billboardSizes[i]);
        }
    }
}

void Renderer::TerrainState::drawBillboards(const Batch& batch, long long& triangles) {
    auto found = entries.find(batch.entryId);
    if (found == entries.end() || found->second.billboardVao == 0 || found->second.billboardCount <= 0) return;
    glBindVertexArray(found->second.billboardVao);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, found->second.billboardCount);
    glBindVertexArray(0);
    triangles += static_cast<long long>(found->second.billboardCount) * 2;
}
