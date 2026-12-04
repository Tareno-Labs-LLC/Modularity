#version 330 core
// Screen-space GI, stage 1: a cheap depth + normal pre-pass of the opaque scene at
// the GI resolution (often half the screen). Only what is actually on screen ends
// up in it, so the cone tracing that follows runs once per visible low-res pixel
// instead of once per shaded (and overdrawn) full-res fragment.
layout (location = 0) in vec3 aPos;
layout (location = 1) in vec3 aNormal;

uniform mat4 model;
uniform mat3 normalMatrix;
uniform mat4 viewProj;

out vec3 vWorldPos;
out vec3 vNormal;

void main()
{
    vec4 world = model * vec4(aPos, 1.0);
    vWorldPos = world.xyz;
    vNormal = normalMatrix * aNormal;
    gl_Position = viewProj * world;
}
