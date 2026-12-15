#version 440
// SPDX-License-Identifier: AGPL-3.0-only
// Picture engine (GPU): output conversion for the encoder (like OutputColor::fromRgba, 8 bit). The target is RGBA8
// with several code values packed into one texel, so a readback returns the plane bytes directly:
// target.w (mode) 0 = Y (texel x covers pixels 4x..4x+3), 1 = NV12 CbCr (2 pairs: pixels 4x..4x+3, rows 2y, 2y+1),
// 2 = Cb plane of 4:2:0 (4 values: pixels 8x..8x+7, rows 2y, 2y+1), 3 = Cr plane of 4:2:0.
// 10 bit (16-bit little-endian words, two bytes per value; lut.x = code value scale 1020 as OutputColor, lut.y = 64 for
// P010's high bits else 1): 4 = Y (2 pixels per texel), 5 = P010 CbCr (one pair per texel: pixels 2x, 2x+1),
// 6 = Cb plane of 4:2:0 (2 values: pixels 4x..4x+3), 7 = Cr plane.
// chroma.x = export color space: 0 = the picture as it is (Rec.709), 1 = Rec.2020 SDR, 2 = HLG, 3 = PQ. The same steps as
// the tables of OutputColor.cpp (convertPixel) in floating point; keep both alike.
// yuv columns 0..2: Y, Cb, Cr = dot(column.rgb, rgb) + column.a (all in 0..1 code value / 255)
layout(location = 0) in vec2 dpos;
layout(location = 0) out vec4 fragColor;
layout(std140, binding = 0) uniform Uniforms {
    vec4 rect;    // destination rectangle drawn, pixels of the target: x0, y0, x1, y1
    vec4 target;  // target width, height, NDC y sign (1 or -1), mode
    vec4 inv0;    // destination -> source pixel map: a, b, c (x), opacity
    vec4 inv1;    // d, e, f (y), mip level
    vec4 src;     // source width, height (of level 0), chroma subsampling log2 x, y
    vec4 chroma;  // x = export color space (0 Rec.709, 1 Rec.2020, 2 HLG, 3 PQ)
    mat4 yuv;     // columns: R G B (A unused) = yuv * vec4(Y, U, V, 1)
    vec4 lut;     // 3D LUT: scale, offset; transition: progress, softness
    vec4 crop;    // source pixels kept: x0, y0, x1, y1 (x1 < x0 = no crop)
};
layout(binding = 1) uniform sampler2D tex0;
layout(binding = 2) uniform sampler2D tex1;
layout(binding = 3) uniform sampler2D tex2;
layout(binding = 4) uniform sampler3D lut3;

// Rec.709 display signal (BT.1886) -> BT.2020 primaries in the export's transfer, SDR white = 203 nits
vec3 toSpace(vec3 c, int space)
{
    vec3 l = pow(clamp(c, 0.0, 1.0), vec3(2.4));
    vec3 e = l;
    if (c.r != c.g || c.g != c.b) // grey stays exactly grey
        e = clamp(vec3(dot(vec3(0.627403896, 0.329283038, 0.043313066), l),
                       dot(vec3(0.069097289, 0.919540395, 0.011362316), l),
                       dot(vec3(0.016391439, 0.088013308, 0.895595253), l)), 0.0, 1.0);
    if (space == 1) return pow(e, vec3(1.0 / 2.4));
    if (space == 3) { // SMPTE ST 2084, 1.0 = 10000 nits
        vec3 y = pow(e * 0.0203, vec3(0.1593017578125));
        return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
    }
    // HLG: inverse OOTF of a 1000-nit display (gamma 1.2) on the luminance, then the OETF
    float lum = dot(vec3(0.2627, 0.6780, 0.0593), e);
    if (lum <= 0.0) return vec3(0.0);
    vec3 s = clamp(e * (pow(0.203, 1.0 / 1.2) * pow(lum, -1.0 / 6.0)), 0.0, 1.0);
    vec3 low = sqrt(3.0 * s);
    vec3 high = 0.17883277 * log(max(12.0 * s - 0.28466892, 1e-6)) + 0.55991073;
    return mix(high, low, vec3(lessThanEqual(s, vec3(1.0 / 12.0))));
}

vec3 rgbAt(int x, int y)
{
    ivec2 size = textureSize(tex0, 0);
    vec4 c = texelFetch(tex0, clamp(ivec2(x, y), ivec2(0), size - 1), 0);
    vec3 rgb = c.a > 0.0 ? c.rgb / c.a : vec3(0.0);
    int space = int(chroma.x + 0.5);
    return space == 0 ? rgb : toSpace(rgb, space);
}

vec3 avg2x2(int x, int y) { return (rgbAt(x, y) + rgbAt(x + 1, y) + rgbAt(x, y + 1) + rgbAt(x + 1, y + 1)) * 0.25; }

float code(int k, vec3 c) { return clamp(dot(yuv[k].rgb, c) + yuv[k].a, 0.0, 1.0); }

// A 10-bit code value as its 16-bit word's bytes (low, high), each / 255
vec2 word(float v)
{
    float w = floor(v * lut.x + 0.5) * lut.y;
    float hi = floor(w / 256.0);
    return vec2(w - hi * 256.0, hi) / 255.0;
}

void main()
{
    int mode = int(target.w + 0.5);
    ivec2 t = ivec2(floor(dpos));
    vec4 o;
    if (mode == 0) {
        for (int k = 0; k < 4; ++k) o[k] = code(0, rgbAt(4 * t.x + k, t.y));
    } else if (mode == 1) {
        vec3 c0 = avg2x2(4 * t.x, 2 * t.y), c1 = avg2x2(4 * t.x + 2, 2 * t.y);
        o = vec4(code(1, c0), code(2, c0), code(1, c1), code(2, c1));
    } else if (mode <= 3) {
        int which = mode == 2 ? 1 : 2;
        for (int k = 0; k < 4; ++k) o[k] = code(which, avg2x2(8 * t.x + 2 * k, 2 * t.y));
    } else if (mode == 4) {
        o = vec4(word(code(0, rgbAt(2 * t.x, t.y))), word(code(0, rgbAt(2 * t.x + 1, t.y))));
    } else if (mode == 5) {
        vec3 c = avg2x2(2 * t.x, 2 * t.y);
        o = vec4(word(code(1, c)), word(code(2, c)));
    } else {
        int which = mode == 6 ? 1 : 2;
        o = vec4(word(code(which, avg2x2(4 * t.x, 2 * t.y))), word(code(which, avg2x2(4 * t.x + 2, 2 * t.y))));
    }
    fragColor = o;
}
