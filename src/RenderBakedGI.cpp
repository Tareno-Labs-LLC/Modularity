// Baked GI runtime: loads a .modugi bake (GIBakeFile.h) and uploads its ambient-cube probe
// grid as one RGBA16F 3D texture that frag.glsl samples on desktop GL and GLES alike. The
// baked ReflectionCast cubes are kept CPU-side and uploaded by updateReflectionCastTargets
// when their probe target is created. Everything here is runtime-safe; the bake itself lives
// in RenderGIBake.cpp (editor only).

#include "Rendering.h"
#include "HardwareProfile.h"

#include <algorithm>
#include <iostream>

namespace {

// Unit 16 is the live voxel volume's unit; the two are never active in the same pass, and on
// GLES the live GI samplers are compiled out. Needs more than 16 fragment units.
constexpr int kBakedGIUnit = 16;

bool BakedGIUnitAvailable() {
    return Modularity::HardwareProfile::Static().maxTextureImageUnits > kBakedGIUnit;
}

} // namespace

bool Renderer::uploadBakedGI(const GIBakeData& data) {
    releaseBakedGI();
    if (!BakedGIUnitAvailable()) return false;
    const int slabs = data.hasDirect ? 12 : 6;
    const glm::ivec3 dims = data.dims;
    if (dims.x < 1 || dims.y < 1 || dims.z < 1) return false;
    const size_t expected = static_cast<size_t>(dims.x) * dims.y * dims.z * slabs * 4;
    if (data.grid.size() != expected) return false;

    GLint max3D = 0;
    glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &max3D);
    if (max3D > 0 && (dims.x > max3D || dims.y * slabs > max3D || dims.z > max3D)) {
        std::cerr << "[BakedGI] grid " << dims.x << "x" << dims.y * slabs << "x" << dims.z
                  << " exceeds GL_MAX_3D_TEXTURE_SIZE " << max3D << "; rebake with a larger spacing\n";
        return false;
    }

    GLint prevUnpackBuffer = 0;
    GLint prevAlignment = 4;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);   // a stray PBO would turn the pointer into an offset
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);

    GLint prevActive = GL_TEXTURE0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glActiveTexture(GL_TEXTURE0 + kBakedGIUnit);
    glGenTextures(1, &bakedGI.gridTex);
    glBindTexture(GL_TEXTURE_3D, bakedGI.gridTex);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA16F, dims.x, dims.y * slabs, dims.z, 0, GL_RGBA, GL_HALF_FLOAT,
                 data.grid.data());
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_3D, 0);
    glActiveTexture(static_cast<GLenum>(prevActive));
    glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));

    bakedGI.origin = data.origin;
    bakedGI.spacing = data.spacing;
    bakedGI.dims = dims;
    bakedGI.hasDirect = data.hasDirect;
    bakedGI.inputHash = data.inputHash;
    bakedGI.gpuBytes = expected * sizeof(uint16_t);
    bakedGI.reflections = data.reflections;
    ++bakedGI.reflectionRevision;
    bakedGI.valid = true;
    return true;
}

void Renderer::releaseBakedGI() {
    if (bakedGI.gridTex) glDeleteTextures(1, &bakedGI.gridTex);
    bakedGI.gridTex = 0;
    bakedGI.valid = false;
    bakedGI.hasDirect = false;
    bakedGI.dims = glm::ivec3(0);
    bakedGI.gpuBytes = 0;
    bakedGI.inputHash = 0;
    bakedGI.loadedPath.clear();
    bakedGI.installedFromMemory = false;
    if (!bakedGI.reflections.empty()) {
        bakedGI.reflections.clear();
        bakedGI.reflections.shrink_to_fit();
        ++bakedGI.reflectionRevision;
    }
}

void Renderer::ensureBakedGI(const SkyboxSettings& settings) {
    const std::string& path = settings.giBakePath;
    if (path.empty()) {
        // "Clear Bake" (or a scene without one): drop whatever was loaded.
        if (bakedGI.valid || bakedGI.gridTex) releaseBakedGI();
        bakedGI.failedPath.clear();
        return;
    }
    // Disabled: keep the texture so toggling the checkbox is instant.
    if (!settings.giBakedEnabled) return;
    if (bakedGI.valid && bakedGI.loadedPath == path) return;
    if (bakedGI.failedPath == path) return;

    GIBakeData data;
    std::string error;
    if (!LoadGIBake(path, data, &error)) {
        std::cerr << "[BakedGI] could not load " << path << ": " << error << "\n";
        releaseBakedGI();
        bakedGI.failedPath = path;
        bakedGIError = error;
        return;
    }
    if (!uploadBakedGI(data)) {
        std::cerr << "[BakedGI] could not upload " << path << "\n";
        releaseBakedGI();
        bakedGI.failedPath = path;
        bakedGIError = BakedGIUnitAvailable() ? "upload failed" : "needs more than 16 texture units";
        return;
    }
    bakedGI.loadedPath = path;
    bakedGI.failedPath.clear();
    bakedGIError.clear();
    std::cerr << "[BakedGI] loaded " << path << " (" << bakedGI.dims.x << "x" << bakedGI.dims.y << "x"
              << bakedGI.dims.z << " probes, " << bakedGI.reflections.size() << " reflections, "
              << bakedGI.gpuBytes / (1024 * 1024) << " MB)\n";
}

bool Renderer::installBakedGI(const GIBakeData& data, const std::string& path) {
    if (!uploadBakedGI(data)) {
        releaseBakedGI();
        bakedGIError = "upload failed";
        return false;
    }
    bakedGI.loadedPath = path;
    bakedGI.installedFromMemory = true;
    bakedGI.failedPath.clear();
    bakedGIError.clear();
    return true;
}

const GIBakeReflection* Renderer::findBakedReflection(int objectId, int resolution) const {
    if (!bakedGI.valid) return nullptr;
    for (const GIBakeReflection& r : bakedGI.reflections) {
        if (r.objectId == objectId && r.resolution == resolution) return &r;
    }
    return nullptr;
}

Renderer::BakedGIInfo Renderer::bakedGIInfo() const {
    BakedGIInfo info;
    info.valid = bakedGI.valid;
    info.dims = bakedGI.dims;
    info.spacing = bakedGI.spacing;
    info.hasDirect = bakedGI.hasDirect;
    info.gpuBytes = bakedGI.gpuBytes;
    info.reflections = bakedGI.reflections.size();
    info.inputHash = bakedGI.inputHash;
    info.error = bakedGIError;
    return info;
}

bool Renderer::uploadBakedReflection(ReflectionCastTarget& target, const GIBakeReflection& baked) {
    if (baked.resolution < 1 || baked.mipCount < 1) return false;
    size_t needed = 0;
    for (int m = 0; m < baked.mipCount; ++m) {
        const size_t r = static_cast<size_t>(std::max(1, baked.resolution >> m));
        needed += r * r * 3 * 6;
    }
    if (baked.texels.size() != needed) return false;

    // A baked probe only needs the cube; a later live capture recreates the FBO and depth.
    releaseReflectionCastTarget(target);
    target.resolution = baked.resolution;
    glGenTextures(1, &target.cube);

    GLint prevUnpackBuffer = 0;
    GLint prevAlignment = 4;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);   // RGB16F rows are 6 bytes per texel

    glBindTexture(GL_TEXTURE_CUBE_MAP, target.cube);
    const uint16_t* src = baked.texels.data();
    for (int m = 0; m < baked.mipCount; ++m) {
        const int r = std::max(1, baked.resolution >> m);
        for (int face = 0; face < 6; ++face) {
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, m, GL_RGB16F, r, r, 0, GL_RGB, GL_HALF_FLOAT, src);
            src += static_cast<size_t>(r) * r * 3;
        }
    }
    // The stored chain may stop short of 1x1; MAX_LEVEL keeps the texture complete. Explicit
    // mips also give GLES (which cannot generate RGB16F mips) roughness-blurred reflections.
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, baked.mipCount - 1);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                    baked.mipCount > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_CUBE_MAP, 0);

    glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));
    target.maxLod = static_cast<float>(baked.mipCount - 1);
    target.hasCapture = true;
    return true;
}
