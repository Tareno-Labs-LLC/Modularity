#version 430 core
// Voxelization, stage 2 of 3: dominant-axis projection with conservative
// rasterization (after jose-villegas/VCTRenderer, voxelization.geom).
//
// A triangle rasterized along an axis it is nearly edge-on to covers almost no
// fragments, so it is projected along whichever axis it faces most directly.
// That alone still misses every voxel the triangle only partly covers - thin
// walls come out with holes and the GI leaks through them - so the projected
// triangle is also dilated by half a voxel along each edge, and the fragment
// shader discards whatever the dilation added beyond the triangle's own
// (likewise enlarged) bounding box.
layout (triangles) in;
layout (triangle_strip, max_vertices = 3) out;

in vec3 vWorldPos[];
in vec3 vNormal[];
in vec2 vUv[];

out vec3 gVoxelPos;              // position in voxel units, 0..volumeResolution
out vec3 gNormal;
out vec2 gUv;
flat out vec4 gTriangleAABB;     // dilated NDC bounds of the projected triangle

uniform vec3 volumeMin;
uniform float volumeExtent;
uniform int volumeResolution;
uniform bool conservative = true;

// xy is the raster plane, z the axis projected away. Both swizzles are their
// own inverse, which is what lets unproject() reuse them.
vec3 swizzleAxis(vec3 v, int axis)
{
    if (axis == 0) return v.zyx;
    if (axis == 1) return v.xzy;
    return v;
}

void main()
{
    vec3 faceNormal = abs(cross(vWorldPos[1] - vWorldPos[0], vWorldPos[2] - vWorldPos[0]));
    int axis = 2;
    if (faceNormal.x >= faceNormal.y && faceNormal.x >= faceNormal.z) axis = 0;
    else if (faceNormal.y >= faceNormal.z) axis = 1;

    float invExtent = 1.0 / max(volumeExtent, 1e-6);
    vec3 pos[3];
    vec3 nrm[3];
    vec2 uv[3];
    for (int i = 0; i < 3; ++i) {
        pos[i] = swizzleAxis((vWorldPos[i] - volumeMin) * invExtent * 2.0 - 1.0, axis);
        nrm[i] = vNormal[i];
        uv[i] = vUv[i];
    }

    // Counter-clockwise in the raster plane, or the edge planes below push
    // inward instead of outward.
    float area = (pos[1].x - pos[0].x) * (pos[2].y - pos[0].y) -
                 (pos[2].x - pos[0].x) * (pos[1].y - pos[0].y);
    if (area < 0.0) {
        vec3 tp = pos[1]; pos[1] = pos[2]; pos[2] = tp;
        vec3 tn = nrm[1]; nrm[1] = nrm[2]; nrm[2] = tn;
        vec2 tu = uv[1];  uv[1] = uv[2];   uv[2] = tu;
    }

    // One voxel is 2/res in NDC, so half of one is 1/res.
    vec2 halfPixel = vec2(1.0 / float(max(volumeResolution, 1)));
    vec4 aabb = vec4(-2.0, -2.0, 2.0, 2.0);

    vec3 trianglePlaneN = cross(pos[1] - pos[0], pos[2] - pos[0]);
    float planeLen = length(trianglePlaneN);
    if (conservative && abs(area) > 1e-12 && planeLen > 1e-12) {
        trianglePlaneN /= planeLen;
        float trianglePlaneW = -dot(pos[0], trianglePlaneN);

        aabb.xy = min(pos[0].xy, min(pos[1].xy, pos[2].xy)) - halfPixel;
        aabb.zw = max(pos[0].xy, max(pos[1].xy, pos[2].xy)) + halfPixel;

        if (abs(trianglePlaneN.z) > 1e-6) {
            // Edge lines in homogeneous 2D form, each pushed out by half a
            // voxel, then re-intersected to find the dilated corners.
            vec3 h0 = vec3(pos[0].xy, 1.0);
            vec3 h1 = vec3(pos[1].xy, 1.0);
            vec3 h2 = vec3(pos[2].xy, 1.0);
            vec3 planes[3];
            planes[0] = cross(h0 - h2, h2);
            planes[1] = cross(h1 - h0, h0);
            planes[2] = cross(h2 - h1, h1);
            planes[0].z -= dot(halfPixel, abs(planes[0].xy));
            planes[1].z -= dot(halfPixel, abs(planes[1].xy));
            planes[2].z -= dot(halfPixel, abs(planes[2].xy));

            vec3 isect[3];
            isect[0] = cross(planes[0], planes[1]);
            isect[1] = cross(planes[1], planes[2]);
            isect[2] = cross(planes[2], planes[0]);
            bool valid = abs(isect[0].z) > 1e-12 && abs(isect[1].z) > 1e-12 && abs(isect[2].z) > 1e-12;
            if (valid) {
                for (int i = 0; i < 3; ++i) {
                    vec2 xy = isect[i].xy / isect[i].z;
                    float z = -(xy.x * trianglePlaneN.x + xy.y * trianglePlaneN.y + trianglePlaneW) /
                              trianglePlaneN.z;
                    pos[i] = vec3(xy, z);
                }
            }
        }
    }

    for (int i = 0; i < 3; ++i) {
        vec3 unit = swizzleAxis(pos[i], axis) * 0.5 + 0.5;
        gVoxelPos = unit * float(volumeResolution);
        gNormal = nrm[i];
        gUv = uv[i];
        gTriangleAABB = aabb;
        // Depth is clamped by the caller (GL_DEPTH_CLAMP), so a dilated corner
        // that pokes past the volume's front or back is not clipped away.
        gl_Position = vec4(pos[i].xy, pos[i].z, 1.0);
        EmitVertex();
    }
    EndPrimitive();
}
