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

struct VertexOut {
    float4 position [[position]];
    float2 uv;
};

// Full-screen triangle (vertex_id 0, 1, 2)
vertex VertexOut fullscreenVertex(uint vid [[vertex_id]]) {
    float2 pos[3] = {
        float2(-1.0, -1.0),
        float2( 3.0, -1.0),
        float2(-1.0,  3.0)
    };
    float2 uv[3] = {
        float2(0.0, 1.0),
        float2(2.0, 1.0),
        float2(0.0, -1.0)
    };
    VertexOut out;
    out.position = float4(pos[vid], 0.05, 1.0);
    out.uv = uv[vid];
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

    // Compute view ray on -Z=1 plane for this pixel using Vision Pro's calibrated asymmetric tangents
    float tanX = mix(-u.tanLeft, u.tanRight, in.uv.x);
    float tanY = mix(u.tanTop, -u.tanBottom, in.uv.y);

    // GPU Rotational Asynchronous Timewarp (ATW): counter-rotate view ray by conj(q_frame) * q_cur
    if ((u.frameFlags & 8u) != 0u) {
        float4 qFrame = float4(u.frameQuatX, u.frameQuatY, u.frameQuatZ, u.frameQuatW);
        float4 qCur   = float4(u.curQuatX, u.curQuatY, u.curQuatZ, u.curQuatW);
        float4 qFrameConj = float4(-qFrame.xyz, qFrame.w);
        float4 qDelta = normalize(quatMul(qFrameConj, qCur));
        float3 rayFrame = quatRotate(qDelta, normalize(float3(tanX, tanY, -1.0)));
        if (rayFrame.z >= -0.02) {
            return float4(0.0, 0.0, 0.0, 1.0);
        }
        float invZ = 1.0 / (-rayFrame.z);
        tanX = rayFrame.x * invZ;
        tanY = rayFrame.y * invZ;
    }

    float2 srcUV;
    if ((u.frameFlags & 1u) != 0u) {
        srcUV = float2((tanX + u.tanLeft) / max(u.tanLeft + u.tanRight, 1e-4),
                       (u.tanTop - tanY) / max(u.tanTop + u.tanBottom, 1e-4));
    } else {
        srcUV = float2((tanX / u.srcTan) * 0.5 + 0.5,
                       (-tanY / u.srcTan) * 0.5 + 0.5);
    }

    if (srcUV.x < 0.0 || srcUV.x > 1.0 || srcUV.y < 0.0 || srcUV.y > 1.0) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }

    constexpr sampler linSampler(filter::linear, address::clamp_to_edge);
    constexpr sampler nearSampler(filter::nearest, address::clamp_to_edge);

    float y  = periphY.sample(linSampler, srcUV).r;
    float cb = periphCb.sample(linSampler, srcUV).r;
    float cr = periphCr.sample(linSampler, srcUV).r;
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
                // Bit-exact uncompressed 24-bit RGB 4:4:4 fovea (zero chroma subsampling)
                float3 frgb = foveaRGBA.sample(nearSampler, fuv).rgb;
                rgb = mix(rgb, frgb, alpha);
            } else {
                // Bit-exact nearest luma sample inside RAW NV12 4:2:0 fovea core
                float fy_val = foveaY.sample(nearSampler, fuv).r;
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

    return float4(rgb, 1.0);
}
