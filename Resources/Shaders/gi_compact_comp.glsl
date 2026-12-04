#version 430 core
// Voxel GI: sparse voxel lists + coarse occupancy.
//
// Two lists: static voxels (flagged by the static voxelization) and dynamic ones.
// A full rebuild compacts the whole volume into both; a dynamic update compacts
// only the box around the moving objects into the dynamic list, so lighting and
// bouncing can be redone for just those voxels while the static lighting stays.
// The coarse 4^3 occupancy grid lets the voxel shadow march leap empty space.
//
//   mode 0: reset (dispatch over coarse cells): list counters, coarse grid if resetCoarse
//   mode 1: compact the box regionMin + id; empty voxels get their radiance zeroed
//   mode 2: write both lists' indirect dispatch arguments (one thread)
layout (local_size_x = 8, local_size_y = 8, local_size_z = 8) in;

layout (r32ui, binding = 0) uniform readonly uimage3D voxelAlbedo;
layout (r8ui, binding = 3) uniform readonly uimage3D voxelFlags;
layout (rgba16f, binding = 4) uniform writeonly image3D radianceOut;
layout (r8ui, binding = 5) uniform uimage3D coarseOccupancy;
layout (rgba16f, binding = 7) uniform writeonly image3D directOut;

// dispatch args first so each buffer can be the GL_DISPATCH_INDIRECT_BUFFER as is.
layout (std430, binding = 0) buffer StaticList {
    uint sDispatchX, sDispatchY, sDispatchZ, sCount;
    uint staticVoxels[];
};
layout (std430, binding = 2) buffer DynamicList {
    uint dDispatchX, dDispatchY, dDispatchZ, dCount;
    uint dynamicVoxels[];
};

uniform int mode = 1;
uniform int volumeResolution;
uniform int coarseResolution;
uniform uint staticCapacity;
uniform uint dynamicCapacity;
uniform bool collectStatic = true;     // false on a dynamic update: static list is kept
uniform bool resetCoarse = true;
uniform ivec3 regionMin = ivec3(0);
uniform ivec3 regionSize = ivec3(0);

const uint GROUP_SIZE = 64u;
const uint MAX_GROUPS_X = 65535u;

void writeArgs(uint n, out uint x, out uint y, out uint z)
{
    uint groups = (n + GROUP_SIZE - 1u) / GROUP_SIZE;
    x = min(groups, MAX_GROUPS_X);
    y = groups == 0u ? 0u : (groups + MAX_GROUPS_X - 1u) / MAX_GROUPS_X;
    z = groups == 0u ? 0u : 1u;
}

void main()
{
    ivec3 id = ivec3(gl_GlobalInvocationID);
    if (mode == 0) {
        if (id == ivec3(0)) {
            if (collectStatic) sCount = 0u;
            dCount = 0u;
        }
        if (!resetCoarse || any(greaterThanEqual(id, ivec3(coarseResolution)))) return;
        imageStore(coarseOccupancy, id, uvec4(0u));
        return;
    }
    if (mode == 2) {
        if (id != ivec3(0)) return;
        sCount = min(sCount, staticCapacity);
        dCount = min(dCount, dynamicCapacity);
        writeArgs(sCount, sDispatchX, sDispatchY, sDispatchZ);
        writeArgs(dCount, dDispatchX, dDispatchY, dDispatchZ);
        return;
    }

    if (any(greaterThanEqual(id, regionSize))) return;
    ivec3 p = regionMin + id;
    if (any(greaterThanEqual(p, ivec3(volumeResolution)))) return;
    if (imageLoad(voxelAlbedo, p).r == 0u) {
        if (collectStatic) {
            imageStore(radianceOut, p, vec4(0.0));
            imageStore(directOut, p, vec4(0.0));
        }
        return;
    }
    imageStore(coarseOccupancy, p >> 2, uvec4(1u));
    uint packedCoord = uint(p.x) | (uint(p.y) << 10u) | (uint(p.z) << 20u);
    if (imageLoad(voxelFlags, p).r != 0u) {
        if (!collectStatic) return;
        uint index = atomicAdd(sCount, 1u);
        if (index < staticCapacity) staticVoxels[index] = packedCoord;
    } else {
        uint index = atomicAdd(dCount, 1u);
        if (index < dynamicCapacity) dynamicVoxels[index] = packedCoord;
    }
}
