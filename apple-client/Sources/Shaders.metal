#include <metal_stdlib>
using namespace metal;

struct FoveaUniforms {
    uint fx;
    uint fy;
    uint fw;
    uint fh;
    uint feather;
    uint eyeWidth;
    uint eyeHeight;
    uint hasFrame;
    float tanLeft;
    float tanRight;
    float tanTop;
    float tanBottom;
    float srcTan;
    uint frameFlags;
    float frameQuatW;
    float frameQuatX;
    float frameQuatY;
    float frameQuatZ;
    float curQuatW;
    float curQuatX;
    float curQuatY;
    float curQuatZ;
    float pad1;
    float pad2;
};

struct QuadVertexUniforms {
    float4x4 mvp;
    float4 tangents; // (tanL, tanR, tanT, tanB)
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
};

// 3D eye quad at z = -10 m sized to SteamVR's exact asymmetric tangents,
// projected through computeProjection * R_view^-1 * R_cur^-1 * R_frame
// (exact perspective-correct ATW + Vision Pro eye canting + reverse-Z depth)
vertex VertexOut eyeQuadVertex(
    uint vid [[vertex_id]],
    constant QuadVertexUniforms &v [[buffer(0)]]
) {
    constexpr float kDist = 10.0;
    float2 uvs[4] = {
        float2(0.0, 0.0), // top-left
        float2(1.0, 0.0), // top-right
        float2(0.0, 1.0), // bottom-left
        float2(1.0, 1.0)  // bottom-right
    };
    float2 uv = uvs[vid];
    float x = (uv.x < 0.5) ? (-v.tangents.x * kDist) : (v.tangents.y * kDist);
    float y = (uv.y < 0.5) ? ( v.tangents.z * kDist) : (-v.tangents.w * kDist);

    VertexOut out;
    out.position = v.mvp * float4(x, y, -kDist, 1.0);
    out.uv = uv;
    return out;
}

static inline float4 quatMul(float4 a, float4 b) {
    // Quaternion layout: (x, y, z, w)
    return float4(
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    );
}

static inline float3 quatRotate(float4 q, float3 v) {
    float3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

static inline float warpAxis(float u, float c, float k) {
    c = clamp(c, 0.05, 0.95);
    if (u < c) {
        float s = clamp((c - u) / c, 0.0, 1.0);
        float se = ((1.0 + k) * s) / (1.0 + k * s);
        return c * (1.0 - se);
    } else {
        float span = 1.0 - c;
        float s = clamp((u - c) / span, 0.0, 1.0);
        float se = ((1.0 + k) * s) / (1.0 + k * s);
        return c + span * se;
    }
}

static inline float3 srgbToLinear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, float3(0.0)), float3(2.4));
    return select(hi, lo, c <= 0.04045);
}

// Lightweight 5-tap Contrast-Adaptive Sharpening (CAS) for 1-channel luma
static inline float casSampleY(texture2d<float> tex, sampler s, float2 uv, float2 texel, float strength) {
    float c = tex.sample(s, uv).r;
    float n = tex.sample(s, uv + float2(0.0, -texel.y)).r;
    float so = tex.sample(s, uv + float2(0.0,  texel.y)).r;
    float w = tex.sample(s, uv + float2(-texel.x, 0.0)).r;
    float e = tex.sample(s, uv + float2( texel.x, 0.0)).r;
    float mn = min(c, min(min(n, so), min(w, e)));
    float mx = max(c, max(max(n, so), max(w, e)));
    float amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0));
    float wt = -amp * (strength * 0.2);
    return clamp((c + (n + so + w + e) * wt) / (1.0 + 4.0 * wt), 0.0, 1.0);
}

// Lightweight 5-tap Contrast-Adaptive Sharpening (CAS) for RGB 4:4:4 fovea
static inline float3 casSampleRGB(texture2d<float> tex, sampler s, float2 uv, float2 texel, float strength) {
    float3 c = tex.sample(s, uv).rgb;
    float3 n = tex.sample(s, uv + float2(0.0, -texel.y)).rgb;
    float3 so = tex.sample(s, uv + float2(0.0,  texel.y)).rgb;
    float3 w = tex.sample(s, uv + float2(-texel.x, 0.0)).rgb;
    float3 e = tex.sample(s, uv + float2( texel.x, 0.0)).rgb;
    float3 mn = min(c, min(min(n, so), min(w, e)));
    float3 mx = max(c, max(max(n, so), max(w, e)));
    float3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, float3(1e-4)), 0.0, 1.0));
    float3 wt = -amp * (strength * 0.2);
    return clamp((c + (n + so + w + e) * wt) / (1.0 + 4.0 * wt), 0.0, 1.0);
}

static inline float3 bt709FullToRGB(float y, float cb, float cr) {
    float u = cb - 0.5;
    float v = cr - 0.5;
    float r = y + 1.5748 * v;
    float g = y - 0.187324 * u - 0.468124 * v;
    float b = y + 1.8556 * u;
    return clamp(float3(r, g, b), 0.0, 1.0);
}

fragment float4 compositeEyeFragment(
    VertexOut in [[stage_in]],
    constant FoveaUniforms &u [[buffer(0)]],
    texture2d<float> periphY  [[texture(0)]],
    texture2d<float> periphCb [[texture(1)]],
    texture2d<float> periphCr [[texture(2)]],
    texture2d<float> foveaY   [[texture(3)]],
    texture2d<float> foveaUV  [[texture(4)]],
    texture2d<float> foveaRGBA [[texture(5)]]
) {
    if (u.hasFrame == 0) {
        // Clearly visible cyan standby grid while waiting for first stream frame from PC
        float2 grid = abs(fract(in.uv * 16.0 - 0.5) - 0.5) / fwidth(in.uv * 16.0);
        float line = 1.0 - min(min(grid.x, grid.y), 1.0);
        float3 bg = mix(float3(0.06, 0.12, 0.22), float3(0.25, 0.72, 0.98), line * 0.75);
        return float4(bg, 1.0);
    }

    // Perspective-correct UV directly from eyeQuadVertex (already ATW-rotated & cant-corrected)
    float2 srcUV = in.uv;
    if (srcUV.x < 0.0 || srcUV.x > 1.0 || srcUV.y < 0.0 || srcUV.y > 1.0) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }

    constexpr sampler linSampler(filter::linear, address::clamp_to_edge);

    // If PC enabled non-linear parafoveal warp (frameFlags bit 4), map display srcUV -> warped periphUV
    float2 periphUV = srcUV;
    if ((u.frameFlags & 16u) != 0u) {
        float2 warpCenter = (u.fw > 0 && u.fh > 0)
            ? float2((float(u.fx) + float(u.fw) * 0.5) / max(float(u.eyeWidth), 1.0),
                     (float(u.fy) + float(u.fh) * 0.5) / max(float(u.eyeHeight), 1.0))
            : float2(u.tanLeft / max(u.tanLeft + u.tanRight, 1e-4),
                     u.tanTop / max(u.tanTop + u.tanBottom, 1e-4));
        periphUV = float2(warpAxis(srcUV.x, warpCenter.x, 0.85),
                          warpAxis(srcUV.y, warpCenter.y, 0.85));
    }

    float2 periphTexel = float2(1.0 / max(float(u.eyeWidth), 1.0), 1.0 / max(float(u.eyeHeight), 1.0));
    float y  = casSampleY(periphY, linSampler, periphUV, periphTexel, 0.45);
    float cb = periphCb.sample(linSampler, periphUV).r;
    float cr = periphCr.sample(linSampler, periphUV).r;
    float3 rgb = bt709FullToRGB(y, cb, cr);

    if (u.fw > 0 && u.fh > 0) {
        float px = srcUV.x * float(u.eyeWidth);
        float py = srcUV.y * float(u.eyeHeight);
        float rx = px - float(u.fx);
        float ry = py - float(u.fy);

        if (rx >= 0.0 && rx < float(u.fw) && ry >= 0.0 && ry < float(u.fh)) {
            float2 fuv = float2(rx / float(u.fw), ry / float(u.fh));
            float alpha = 1.0;
            if (u.feather > 0) {
                float edgeDist = min(min(rx, float(u.fw) - 1.0 - rx),
                                     min(ry, float(u.fh) - 1.0 - ry));
                if (edgeDist < float(u.feather)) {
                    float t = clamp((edgeDist + 0.5) / float(u.feather), 0.0, 1.0);
                    // Exact C1 cosine feather matching server/client decoder
                    alpha = 0.5 - 0.5 * cos(3.14159265358979323846 * t);
                }
            }

            if ((u.frameFlags & 2u) != 0u) {
                // Uncompressed 24-bit RGB 4:4:4 fovea with subtle CAS sharpening
                float2 foveaTexel = float2(1.0 / float(u.fw), 1.0 / float(u.fh));
                float3 frgb = casSampleRGB(foveaRGBA, linSampler, fuv, foveaTexel, 0.35);
                rgb = mix(rgb, frgb, alpha);
            } else {
                // Uncompressed RAW NV12 4:2:0 fovea with subtle CAS luma sharpening
                float2 foveaTexel = float2(1.0 / float(u.fw), 1.0 / float(u.fh));
                float fy_val = casSampleY(foveaY, linSampler, fuv, foveaTexel, 0.35);
                float2 fcbcr = foveaUV.sample(linSampler, fuv).rg;
                y  = mix(y,  fy_val,  alpha);
                cb = mix(cb, fcbcr.x, alpha);
                cr = mix(cr, fcbcr.y, alpha);
                rgb = bt709FullToRGB(y, cb, cr);
            }

            // Optional 3 px bright cyan/green debug highlight box around exact RAW fovea rect
            if ((u.frameFlags & 4u) != 0u) {
                float edgeDist = min(min(rx, float(u.fw) - 1.0 - rx),
                                     min(ry, float(u.fh) - 1.0 - ry));
                if (edgeDist < 3.0) {
                    rgb = float3(0.10, 1.00, 0.55);
                }
            }
        }
    }

    // Convert sRGB-encoded SteamVR/PyroWave RGB -> Linear for Vision Pro's .bgra8Unorm_srgb render target
    // (fixes double-gamma washout and restores native OLED contrast & razor-sharp text)
    return float4(srgbToLinear(rgb), 1.0);
}
