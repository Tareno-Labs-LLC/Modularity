#version 330 core
// Screen-space GI pre-pass output: world normal in xyz (the same geometric normal
// frag.glsl calls geomN, so the upsample can compare them) and linear view depth
// in w. w = 0 marks background.
in vec3 vWorldPos;
in vec3 vNormal;

uniform vec3 viewPos;
uniform vec3 viewForward;

out vec4 FragColor;

void main()
{
    float depth = dot(vWorldPos - viewPos, viewForward);
    FragColor = vec4(normalize(vNormal), max(depth, 1e-4));
}
