#version 460

layout (location = 0) out vec2 tcoord;

// see Params in source/video/renderer.cpp.
layout (std140, binding = 0) uniform Params
{
    vec4 corners[4];
    vec4 matrix[3];
    vec4 limits;
    vec4 chroma;
    vec4 tone;
} params;

void main(void) {
    vec4 corner = params.corners[gl_VertexID];
    tcoord = corner.zw;
    gl_Position = vec4(corner.xy, 0, 1);
}
