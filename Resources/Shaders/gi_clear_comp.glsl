#version 430 core
// Voxel GI: clears the voxel grids. clearAll wipes everything (a static rebuild).
// Otherwise only voxels the static pass did not flag are cleared, inside the box
// regionMin + gl_GlobalInvocationID, so a dynamic update touches only the space
// the moving objects occupied - not the whole volume. Cleared voxels also get
// their radiance zeroed, since no later pass revisits them.
layout (local_size_x = 8, local_size_y = 8, local_size_z = 8) in;

layout (r32ui, binding = 0) uniform uimage3D voxelAlbedo;
layout (r32ui, binding = 1) uniform uimage3D voxelNormal;
layout (r32ui, binding = 2) uniform uimage3D voxelEmission;
layout (r8ui, binding = 3) uniform uimage3D voxelFlags;
layout (rgba16f, binding = 4) uniform writeonly image3D radianceOut;
layout (rgba16f, binding = 7) uniform writeonly image3D directOut;

uniform int volumeResolution;
uniform bool clearAll = true;
uniform ivec3 regionMin = ivec3(0);
uniform ivec3 regionSize = ivec3(0);

void main()
{
    ivec3 local = ivec3(gl_GlobalInvocationID);
    if (any(greaterThanEqual(local, regionSize))) return;
    ivec3 p = regionMin + local;
    if (any(greaterThanEqual(p, ivec3(volumeResolution)))) return;

    if (!clearAll) {
        if (imageLoad(voxelAlbedo, p).r == 0u) return;     // already empty
        if (imageLoad(voxelFlags, p).r != 0u) return;      // static, keep
        imageStore(radianceOut, p, vec4(0.0));
        imageStore(directOut, p, vec4(0.0));
    }
    imageStore(voxelAlbedo, p, uvec4(0u));
    imageStore(voxelNormal, p, uvec4(0u));
    imageStore(voxelEmission, p, uvec4(0u));
    if (clearAll) {
        imageStore(voxelFlags, p, uvec4(0u));
    }
}
