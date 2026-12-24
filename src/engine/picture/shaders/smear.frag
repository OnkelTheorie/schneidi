#version 440
// SPDX-License-Identifier: AGPL-3.0-only
// Picture engine (GPU): a picture on its way through a zoom or spin transition, smeared along that way. The same
// samples, levels and mirrored surroundings as the CPU's movePicture() (engine/picture/HitTransitions.cpp).
// target.w (mode): 0 = one pass per level, each draws the pixels that read it (tex0 = the picture halved `level` times,
// premultiplied); 1 = tex0 halved. Not the card's mip levels: an odd size is rounded down there and what the driver
// does with the last column differs, so the picture jumped a little where one level meets the next
layout(location = 0) in vec2 dpos;
layout(location = 0) out vec4 fragColor;
// (the whole block as in quad.vert: strict OpenGL drivers link only equal ones)
layout(std140, binding = 0) uniform Uniforms {
    vec4 rect;    // destination rectangle drawn, pixels of the target: x0, y0, x1, y1
    vec4 target;  // target width, height, NDC y sign (1 or -1), mode
    vec4 inv0;    // destination -> source pixel map: a, b, c (x), opacity
    vec4 inv1;    // d, e, f (y), mip level
    vec4 src;     // source width, height (of level 0), chroma subsampling log2 x, y
    vec4 chroma;  // chroma offset x, y (chroma texels), sample scale (16-bit planes), grade on (> 0.5)
    mat4 yuv;     // columns: R G B (A unused) = yuv * vec4(Y, U, V, 1)
    vec4 lut;     // 3D LUT: scale, offset; transition: progress, softness
    vec4 crop;    // source pixels kept: x0, y0, x1, y1 (x1 < x0 = no crop)
};
#define way inv0  // log of the scale and turn (radians) where the shutter opens, how much both change until it closes
#define path inv1 // path length per pixel from the middle, largest scale, last level, this pass's level
layout(binding = 1) uniform sampler2D tex0;

const int kSamples = 16, kSteps = 240;

vec4 at(vec2 p)
{
    ivec2 size = textureSize(tex0, 0);
    vec2 s = vec2(size);
    vec2 v = mod(p, 2.0 * s);
    v = min(v, 2.0 * s - v); // mirrored beyond the edges
    v = clamp(v - 0.5, vec2(0.0), s - 1.0);
    ivec2 q = ivec2(floor(v)), r = min(q + 1, size - 1);
    vec2 f = v - vec2(q);
    return mix(mix(texelFetch(tex0, q, 0), texelFetch(tex0, ivec2(r.x, q.y), 0), f.x),
               mix(texelFetch(tex0, ivec2(q.x, r.y), 0), texelFetch(tex0, r, 0), f.x), f.y);
}

void main()
{
    if (target.w > 0.5) {
        ivec2 a = 2 * ivec2(floor(dpos)), b = min(a + 1, textureSize(tex0, 0) - 1);
        fragColor = (texelFetch(tex0, a, 0) + texelFetch(tex0, ivec2(b.x, a.y), 0) + texelFetch(tex0, ivec2(a.x, b.y), 0)
                     + texelFetch(tex0, b, 0)) * 0.25;
        return;
    }
    vec2 d = dpos - target.xy * 0.5;
    float len = path.x * length(d);
    int n = clamp(int(ceil(len / 2.0)), 1, kSamples);
    float spacing = max(len / float(n), path.y);
    int level = 0;
    for (; spacing > 1.41421356 && level < int(path.z); spacing *= 0.5) ++level;
    if (level != int(path.w)) discard;
    float shrink = 1.0 / float(1 << level);
    vec4 sum = vec4(0.0);
    for (int k = 0; k < n; ++k) {
        float t = (float((2 * k + 1) * kSteps / (2 * n)) + 0.5) / float(kSteps);
        vec2 pose = way.xy + way.zw * t;
        float c = exp(-pose.x) * cos(pose.y), s = exp(-pose.x) * sin(pose.y);
        sum += at((target.xy * 0.5 + vec2(c * d.x + s * d.y, c * d.y - s * d.x)) * shrink);
    }
    fragColor = sum / float(n);
}
