#version 460

layout (binding = 0) uniform sampler2D luma;
layout (binding = 1) uniform sampler2D chroma;

layout (location = 0) in vec2 tcoord;
layout (location = 0) out vec4 outColor;

// see Params in source/video/renderer.cpp.
layout (std140, binding = 0) uniform Params
{
    vec4 corners[4];
    vec4 matrix[3];
    // the last coordinates inside of the picture, xy: luma, zw: chroma. what is
    // past them is padding.
    vec4 limits;
    // xy: added to the coordinates of the chroma.
    vec4 chroma;
    // x: 0 sdr, 1 pq, 2 hlg. y: the brightest the picture gets, white is 1.
    vec4 tone;
} params;

const mat3 BT2020_TO_BT709 = mat3(
     1.6605, -0.1246, -0.0182,
    -0.5876,  1.1329, -0.1006,
    -0.0728, -0.0083,  1.1187
);

// how bright white is in hdr, in nits.
const float WHITE = 203.0;

vec3 pq(vec3 c) {
    vec3 p = pow(max(c, vec3(0.0)), vec3(1.0 / 78.84375));
    return pow(max(p - 0.8359375, vec3(0.0)) / (18.8515625 - 18.6875 * p), vec3(1.0 / 0.1593017578125)) * (10000.0 / WHITE);
}

vec3 hlg(vec3 c) {
    vec3 low = c * c / 3.0;
    vec3 high = (exp((c - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    vec3 scene = mix(high, low, lessThanEqual(c, vec3(0.5)));
    float y = dot(scene, vec3(0.2627, 0.6780, 0.0593));
    return scene * pow(max(y, 1e-6), 0.2) * (1000.0 / WHITE);
}

// leaves dark and mid tones alone, and fits the highlights into what is left.
vec3 compress(vec3 c, float peak) {
    const float j = 0.5;
    float x = max(max(c.r, c.g), c.b);
    if (x <= j || peak <= 1.0) {
        return c;
    }
    float a = -j * j * (peak - 1.0) / (j * j - 2.0 * j + peak);
    float b = (j * j - 2.0 * j * peak + peak) / (peak - 1.0);
    float y = (b * b + 2.0 * b * j + j * j) / (b - a) * (x + a) / (x + b);
    return c * (min(y, 1.0) / x);
}

void main(void) {
    vec4 c = vec4(texture(luma, min(tcoord, params.limits.xy)).r, texture(chroma, min(tcoord + params.chroma.xy, params.limits.zw)).rg, 1.0);
    vec3 rgb = vec3(dot(params.matrix[0], c), dot(params.matrix[1], c), dot(params.matrix[2], c));

    if (params.tone.x > 0.5) {
        rgb = clamp(rgb, 0.0, 1.0);
        vec3 linear = params.tone.x < 1.5 ? pq(rgb) : hlg(rgb);
        linear = max(BT2020_TO_BT709 * linear, vec3(0.0));
        rgb = pow(compress(linear, params.tone.y), vec3(1.0 / 2.2));
    }

    outColor = vec4(rgb, 1.0);
}
