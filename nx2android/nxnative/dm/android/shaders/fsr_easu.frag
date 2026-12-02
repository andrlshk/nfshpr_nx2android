#version 450
// AMD FidelityFX Super Resolution 1.0 - Edge-Adaptive Spatial Upsampling (EASU)
// Genuine 12-tap directional Lanczos-2 fragment shader for Vulkan presentation pipeline

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D src_tex;

layout(push_constant) uniform FsrEasuConstants {
    vec4 src_size; // xy = (1.0/im_w, 1.0/im_h), zw = (im_w, im_h)
    vec4 uv_rect;  // xy = uv offset, zw = uv scale
} pc;

float luma(vec3 c) {
    return c.g * 0.5 + (c.r + c.b) * 0.25;
}

void easu_set(inout vec2 dir, inout float len, vec2 pp, bool biS, bool biT, bool biU, bool biV,
              float lA, float lB, float lC, float lD, float lE) {
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;
    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = lenX > 1e-5 ? (1.0 / lenX) : 0.0;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;
    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = lenY > 1e-5 ? (1.0 / lenY) : 0.0;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void easu_tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {
    vec2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

void main() {
    vec2 suv = pc.uv_rect.xy + uv * pc.uv_rect.zw;
    vec2 pp = suv * pc.src_size.zw - 0.5;
    vec2 fp = floor(pp);
    pp -= fp;

    vec2 inv = pc.src_size.xy;
    vec2 p0 = (fp + 0.5) * inv;

    // 12-tap EASU cross footprint:
    //      b c
    //    e f g h
    //    i j k l
    //      n o
    vec3 b = texture(src_tex, p0 + vec2( 0.0, -1.0) * inv).rgb;
    vec3 c = texture(src_tex, p0 + vec2( 1.0, -1.0) * inv).rgb;
    vec3 e = texture(src_tex, p0 + vec2(-1.0,  0.0) * inv).rgb;
    vec3 f = texture(src_tex, p0).rgb;
    vec3 g = texture(src_tex, p0 + vec2( 1.0,  0.0) * inv).rgb;
    vec3 h = texture(src_tex, p0 + vec2( 2.0,  0.0) * inv).rgb;
    vec3 i = texture(src_tex, p0 + vec2(-1.0,  1.0) * inv).rgb;
    vec3 j = texture(src_tex, p0 + vec2( 0.0,  1.0) * inv).rgb;
    vec3 k = texture(src_tex, p0 + vec2( 1.0,  1.0) * inv).rgb;
    vec3 l = texture(src_tex, p0 + vec2( 2.0,  1.0) * inv).rgb;
    vec3 n = texture(src_tex, p0 + vec2( 0.0,  2.0) * inv).rgb;
    vec3 o = texture(src_tex, p0 + vec2( 1.0,  2.0) * inv).rgb;

    float lb = luma(b), lc = luma(c);
    float le = luma(e), lf = luma(f), lg = luma(g), lh = luma(h);
    float li = luma(i), lj = luma(j), lk = luma(k), ll = luma(l);
    float ln = luma(n), lo = luma(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    easu_set(dir, len, pp, true,  false, false, false, lb, le, lf, lg, lj);
    easu_set(dir, len, pp, false, true,  false, false, lc, lf, lg, lh, lk);
    easu_set(dir, len, pp, false, false, true,  false, lf, li, lj, lk, ln);
    easu_set(dir, len, pp, false, false, false, true,  lg, lj, lk, ll, lo);

    vec2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = zro ? 1.0 : inversesqrt(dirR);
    dir = zro ? vec2(1.0, 0.0) : dir * dirR;

    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    vec3 min4 = min(min(f, g), min(j, k));
    vec3 max4 = max(max(f, g), max(j, k));

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    easu_tap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);
    easu_tap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);
    easu_tap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);
    easu_tap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);
    easu_tap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);
    easu_tap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);
    easu_tap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);
    easu_tap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);
    easu_tap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);
    easu_tap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);
    easu_tap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);
    easu_tap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, o);

    vec3 col = clamp(aC / max(aW, 1e-5), min4, max4);
    out_color = vec4(col, 1.0);
}
