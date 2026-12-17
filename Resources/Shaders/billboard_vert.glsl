#version 330 core

// Impostor trees (RenderBillboards.cpp): one instance = one tree, a camera-facing quad built from gl_VertexID.
layout(location = 0) in vec3 aPos;          // tile-local position (y = absolute ground height)
layout(location = 1) in uint aPacked;       // scale*16 (10) | type (4) | yaw (8) | mesh rank (8) | hasMesh (1)

uniform mat4 model;                         // tile translation
uniform mat4 view;
uniform mat4 projection;
uniform vec3 bbCamera;
uniform vec4 bbMesh;                        // x: all mesh trees inside, y: no mesh trees beyond, w: max impostor distance
uniform vec4 bbRect[128];                   // 8 views x 16 types: u0 v0 u1 v1 of the tree in the atlas
uniform vec2 bbSize[16];                    // world width / height of an unscaled tree

out vec3 FragPos;
out vec3 Normal;                            // x: atlas layer, y: dither fade (frag.glsl MODU_BILLBOARD)
out vec2 TexCoord;

void main()
{
    uint pk = aPacked;
    float scale = float(pk & 1023u) / 16.0;
    int type = int((pk >> 10) & 15u);
    float yaw = float((pk >> 14) & 255u) / 255.0 * 6.2831853;
    float rank = float((pk >> 22) & 255u) / 254.0;
    bool hasMesh = ((pk >> 30) & 1u) != 0u;

    vec3 world = (model * vec4(aPos, 1.0)).xyz;
    vec3 toCam = bbCamera - world;
    float dist = length(toCam);
    float fade = 1.0;
    if (hasMesh) {
        // Mesh trees are kept in rank order: the fraction still drawn as meshes falls from 1 at bbMesh.x to 0 at bbMesh.y.
        float keep = clamp(1.0 - (dist - bbMesh.x) / max(bbMesh.y - bbMesh.x, 1.0), 0.0, 1.0);
        fade = smoothstep(0.0, 0.10, rank - keep);
    }
    // Impostors of mesh-tree tiles also thin out with distance (to 30% at 1.2 km); the survivors grow so coverage stays.
    float sizeBoost = 1.0;
    if (hasMesh) {
        float far = clamp((dist - bbMesh.y) / 1100.0, 0.0, 1.0);
        float keepFar = mix(1.0, 0.30, far);
        float pick = fract(rank * 37.17 + 0.31);
        if (pick > keepFar) fade = 0.0;
        sizeBoost = inversesqrt(keepFar);
    }
    scale *= sizeBoost;
    if (dist > bbMesh.w) fade = 0.0;
    if (fade <= 0.001) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        FragPos = vec3(0.0); Normal = vec3(0.0, 1.0, 0.0); TexCoord = vec2(0.0);
        return;
    }

    // Which of the 8 baked views matches the viewing angle (relative to the tree's own yaw).
    vec2 horiz = toCam.xz;
    float len2 = max(length(horiz), 1e-4);
    float az = atan(horiz.x, horiz.y) - yaw;
    az = az - 6.2831853 * floor(az / 6.2831853);
    int view8 = int(az / 6.2831853 * 8.0 + 0.5) & 7;
    vec4 rect = bbRect[type * 8 + view8];

    float h = bbSize[type].y * scale;
    float aspect = (rect.z - rect.x) / max(rect.w - rect.y, 1e-4) * 0.5;     // atlas cells are 256 x 512 px, so u spans half as many texels
    float w = h * aspect * 2.0;
    int c = gl_VertexID & 3;
    vec2 q = vec2(float(c & 1), float(c >> 1));
    vec3 right = vec3(horiz.y, 0.0, -horiz.x) / len2;
    world += right * ((q.x - 0.5) * w) + vec3(0.0, q.y * h, 0.0);

    TexCoord = vec2(mix(rect.x, rect.z, q.x), mix(rect.w, rect.y, q.y));
    FragPos = world;
    Normal = vec3(float(type), fade, q.y);
    gl_Position = projection * view * vec4(world, 1.0);
}
