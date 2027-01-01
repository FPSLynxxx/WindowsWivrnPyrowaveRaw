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
    texture2d<float> foveaUV  [[texture(4)]]
) {
    if (in.uv.x < 0.06 && in.uv.y < 0.06) {
        return (u.hasFrame > 0) ? float4(0.0, 1.0, 0.0, 1.0) : float4(1.0, 0.1, 0.1, 1.0);
    }

    if (u.hasFrame == 0) {
        // Clearly visible cyan standby grid while waiting for first stream frame from PC
        float2 grid = abs(fract(in.uv * 16.0 - 0.5) - 0.5) / fwidth(in.uv * 16.0);
        float line = 1.0 - min(min(grid.x, grid.y), 1.0);
        float3 bg = mix(float3(0.06, 0.12, 0.22), float3(0.25, 0.72, 0.98), line * 0.75);
        return float4(bg, 1.0);
    }

    constexpr sampler linSampler(filter::linear, address::clamp_to_edge);
    constexpr sampler nearSampler(filter::nearest, address::clamp_to_edge);

    float y  = periphY.sample(linSampler, in.uv).r;
    float cb = periphCb.sample(linSampler, in.uv).r;
    float cr = periphCr.sample(linSampler, in.uv).r;

    if (u.fw > 0 && u.fh > 0) {
        float px = in.uv.x * float(u.eyeWidth);
        float py = in.uv.y * float(u.eyeHeight);
        float rx = px - float(u.fx);
        float ry = py - float(u.fy);

        if (rx >= 0.0 && rx < float(u.fw) && ry >= 0.0 && ry < float(u.fh)) {
            float2 fuv = float2(rx / float(u.fw), ry / float(u.fh));
            // Bit-exact nearest sample inside RAW fovea core
            float fy_val = foveaY.sample(nearSampler, fuv).r;
            float2 fcbcr = foveaUV.sample(linSampler, fuv).rg;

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

            y  = mix(y,  fy_val,  alpha);
            cb = mix(cb, fcbcr.x, alpha);
            cr = mix(cr, fcbcr.y, alpha);
        }
    }

    // Draw a subtle 2px cyan border around the 384x384 RAW fovea box so we can verify rendering & alignment
    if (u.fw > 0 && u.fh > 0) {
        float px = in.uv.x * float(u.eyeWidth);
        float py = in.uv.y * float(u.eyeHeight);
        float rx = px - float(u.fx);
        float ry = py - float(u.fy);
        if (rx >= 0.0 && rx < float(u.fw) && ry >= 0.0 && ry < float(u.fh)) {
            if (rx < 3.0 || rx > float(u.fw) - 3.0 || ry < 3.0 || ry > float(u.fh) - 3.0) {
                return float4(0.0, 1.0, 0.8, 1.0);
            }
        }
    }

    float3 rgb = bt709FullToRGB(y, cb, cr);
    return float4(rgb, 1.0);
}
