// AFW gap fill, first part: what the warped eye saw in its own previous frame, summed up in tiles of that image.
//
//  - how bright that eye's image is compared to the rendered eye's, measured on background both see. Exposure and
//    screen effects differ between the eyes and from frame to frame, and the strip beside a hand or weapon comes from
//    the other eye than its surroundings do: it stood out as a lighter or darker outline.
//  - how much faster hands and weapons move now than their last motion vectors in that image say.

cbuffer Params : register(b0)
{
    float2 g_size;                      // px
    float  g_edge;                      // device depth step that counts as an edge
    float  g_near;                      // device depth of a surface one metre away
    row_major float4x4 g_to_rendered;   // clip space of the warped eye -> clip space of the rendered eye
    row_major float4x4 g_to_history;    // clip space of the warped eye -> clip space of its previous frame
    row_major float4x4 g_history_to_prev; // clip space of that frame -> the frame its motion vectors point to
    float2 g_mv_to_px;
    uint   g_has_history;
    uint   g_padding;
};

Texture2D<float4>   g_color         : register(t0); // the rendered eye
Texture2D<float>    g_depth         : register(t1);
Texture2D<float>    g_warped_depth  : register(t2);
Texture2D<float4>   g_history_color : register(t3); // the warped eye, rendered in the previous frame
Texture2D<float>    g_history_depth : register(t4);
Texture2D<float2>   g_history_mv    : register(t5);
Texture2D<float2>   g_mv            : register(t6);
RWTexture2D<float4> g_light         : register(u0); // rgb ratio, weight
RWTexture2D<float4> g_speedup       : register(u1); // extra motion px (premultiplied), its weight, share of near surface
SamplerState        g_linear        : register(s0);

static const int TILE = 32;
static const int STEP = 4;

bool project(float4x4 m, float2 p, float depth, out float3 seen)
{
    const float2 uv = p / g_size;
    const float4 clip = mul(m, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    seen = 0.0;
    if (clip.w <= 0.0)
        return false;

    seen = float3(float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) * g_size, max(clip.z / clip.w, 0.0));
    return all(seen.xy >= 0.0) && all(seen.xy < g_size);
}

bool same_place(float a, float b)
{
    return abs(a - b) <= max(a, b) * 0.1 + g_edge;
}

// Edge depth gives pixels that something moved away from a made up motion, for the frame warp.
bool is_marked(float2 p, float depth, float2 mv_px)
{
    float3 before;
    project(g_history_to_prev, p, depth, before);
    return all(abs((mv_px - (before.xy - p)) / g_size - 0.05) < 0.001);
}

// A group per tile and a thread per sample: one thread for a whole tile spends its time waiting for the textures.
static const int N = TILE / STEP;
groupshared float4 gs_mine[N * N];  // w = background both eyes see
groupshared float3 gs_other[N * N];
groupshared float4 gs_extra[N * N]; // xy extra motion, z = known, w = near

[numthreads(N, N, 1)]
void HistoryTiles(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    float4 mine = 0.0;
    float3 other = 0.0;
    float4 extra = 0.0;

    const int2 k = int2(id.xy) * STEP + STEP / 2;
    if (all(k < int2(g_size)))
    {
        const float2 p = float2(k) + 0.5;
        float3 r;
        float3 h;

        // Light: this pixel as background of the warped image.
        const float shown = g_warped_depth.Load(int3(k, 0));
        if (shown <= g_near && project(g_to_rendered, p, shown, r) && project(g_to_history, p, shown, h) &&
            same_place(g_depth.Load(int3(int2(r.xy), 0)), r.z) && same_place(g_history_depth.Load(int3(int2(h.xy), 0)), h.z))
        {
            other = g_color.SampleLevel(g_linear, r.xy / g_size, 0).rgb;
            mine = float4(g_history_color.SampleLevel(g_linear, h.xy / g_size, 0).rgb, 1.0);
        }

        // Motion: this pixel as a pixel of the previous frame.
        const float d = g_history_depth.Load(int3(k, 0));
        if (d > g_near)
        {
            extra.w = 1.0;
            const float2 before = -g_history_mv.Load(int3(k, 0)) * g_mv_to_px; // over two frames

            float3 now;
            if (!is_marked(p, d, -before) && project(g_to_rendered, p + before * 0.5, d, now)) // about where it is in the rendered eye now
            {
                const int2 q = int2(now.xy);
                const float there = g_depth.Load(int3(q, 0));
                const float2 after = -g_mv.Load(int3(q, 0)) * g_mv_to_px;
                if (there > g_near && max(there, d) < min(there, d) * 1.15 && length(after - before) < 0.02 * g_size.x)
                {
                    // The speed changes evenly: motion over this frame = (3 * after - before) / 4.
                    extra.xyz = float3((after - before) * 0.75, 1.0);
                }
            }
        }
    }

    gs_mine[index] = mine;
    gs_other[index] = other;
    gs_extra[index] = extra;
    GroupMemoryBarrierWithGroupSync();
    if (index != 0)
        return;

    [loop] for (int i = 1; i < N * N; ++i)
    {
        mine += gs_mine[i];
        other += gs_other[i];
        extra += gs_extra[i];
    }

    const float3 ratio = clamp((mine.rgb + 0.05 * N) / (other + 0.05 * N), 0.5, 2.0);
    const float weight = mine.w / float(N * N);
    g_light[group.xy] = float4(ratio * weight, weight);
    g_speedup[group.xy] = extra / float(N * N);
}
