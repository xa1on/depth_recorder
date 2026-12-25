#if DEPTH_MSAA
Texture2DMS<float> DepthTex : register(t0);
Texture2DMS<float> PostDepthTex : register(t1);
#else
Texture2D<float> DepthTex : register(t0);
Texture2D<float> PostDepthTex : register(t1);
#endif
RWTexture2D<unorm float> OutGray : register(u0);
RWTexture2D<unorm float4> OutRgba : register(u1);

cbuffer Params : register(b0) {
    uint g_width;
    uint g_height;
    uint g_mode;       // 0 = Gray8, 1 = ColorPhase, 2 = Rgb24Lossless, 3 = RawFloat32
    uint g_linearize;
    uint g_reversed_z;
    float g_z_near;
    float g_z_far;
    float g_clear_depth;
    float2 g_source_scale;
    float2 g_source_offset;
    uint g_composite_post_clear;
    uint g_src_width;
    uint g_src_height;
    uint g_pad2;
};

float LoadPrimary(int2 coord) {
#if DEPTH_MSAA
    return DepthTex.Load(coord, 0);
#else
    return DepthTex.Load(int3(coord, 0));
#endif
}

float LoadPost(int2 coord) {
#if DEPTH_MSAA
    return PostDepthTex.Load(coord, 0);
#else
    return PostDepthTex.Load(int3(coord, 0));
#endif
}

float LinearizeDepth(float d) {
    d = saturate(d);
    if (g_reversed_z != 0) d = 1.0f - d;
    float denom = g_z_far - d * (g_z_far - g_z_near);
    if (denom <= 1e-6f) return 1.0f;
    float z_view = (g_z_near * g_z_far) / denom;
    return saturate((z_view - g_z_near) / max(g_z_far - g_z_near, 1e-6f));
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_width || dtid.y >= g_height) return;

    // Map pixel centers onto the depth texture, including reduced render resolutions.
    const int2 source = int2((float2(dtid.xy) + 0.5f) * g_source_scale + g_source_offset);
    float d_unclamped = LoadPrimary(source);
    bool from_post_clear = false;

    if (g_composite_post_clear != 0) {
        const float d_post = LoadPost(source);
        if (abs(d_post - g_clear_depth) > 1e-6f) {
            // Reject fullscreen flat post-process quads (all 4 corners non-clear with identical depth).
            const int max_x = max((int)g_src_width - 1, 0);
            const int max_y = max((int)g_src_height - 1, 0);
            const float c0 = LoadPost(int2(0, 0));
            const float c1 = LoadPost(int2(max_x, 0));
            const float c2 = LoadPost(int2(0, max_y));
            const float c3 = LoadPost(int2(max_x, max_y));
            const bool is_fullscreen_flat =
                (abs(c0 - g_clear_depth) > 1e-6f) &&
                (abs(c0 - c1) <= 1e-6f) && (abs(c0 - c2) <= 1e-6f) && (abs(c0 - c3) <= 1e-6f);
            if (!is_fullscreen_flat) {
                d_unclamped = d_post;
                from_post_clear = true;
            }
        }
    }

    if (g_mode == 3) {
        // Mode 3: Bit-exact IEEE-754 float32 packed little-endian into RGBA8 bytes.
        // Sign bit (0x80000000) tags pixels composited from a post-clear pass (e.g. FPS viewmodel).
        uint bits = asuint(d_unclamped);
        if (from_post_clear) bits |= 0x80000000u;
        float r = float( bits        & 0xFFu) / 255.0f;
        float g = float((bits >>  8) & 0xFFu) / 255.0f;
        float b = float((bits >> 16) & 0xFFu) / 255.0f;
        float a = float((bits >> 24) & 0xFFu) / 255.0f;
        OutRgba[dtid.xy] = float4(r, g, b, a);
        return;
    }

    float d_raw = saturate(d_unclamped);

    if (g_mode == 0) {
        float d = (g_linearize != 0) ? LinearizeDepth(d_raw) : d_raw;
        OutGray[dtid.xy] = d;
        return;
    }

    if (g_mode == 1) {
        float d = (g_linearize != 0) ? LinearizeDepth(d_raw) : d_raw;
        float theta = 6.28318530718f * 8.0f * d;
        float g = 0.5f + 0.5f * cos(theta);
        float b = 0.5f + 0.5f * sin(theta);
        OutRgba[dtid.xy] = float4(d, g, b, 1.0f);
        return;
    }

    // Mode 2: Exact 24-bit integer packing across RGB bytes (float has 24-bit exact significand)
    uint u24 = (uint)clamp(round(d_raw * 16777215.0f), 0.0f, 16777215.0f);
    float r = (float)((u24 >> 16) & 0xFF) / 255.0f;
    float g = (float)((u24 >> 8) & 0xFF) / 255.0f;
    float b = (float)(u24 & 0xFF) / 255.0f;
    OutRgba[dtid.xy] = float4(r, g, b, 1.0f);
}
