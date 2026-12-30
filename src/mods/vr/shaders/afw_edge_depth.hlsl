// AFW edge depth: turns the game's low resolution, jittered depth (the DLSS input) into depth at the resolution of
// the image AFW warps.
//
// The frame warp moves every colour pixel by its depth. With point sampled low resolution depth, pixels along an
// object's outline get the depth of the wrong side: gun coloured pixels with sky depth are left behind as a thin
// line in the sky, sky coloured pixels with gun depth travel with the gun as light dots. Here:
//  - the DLSS jitter is taken out of the lookup, so the outline stays put from frame to frame,
//  - continuous surfaces are interpolated (device depth is linear in screen space on a plane),
//  - at a depth edge the image itself decides which side a pixel belongs to.
//
// The motion vectors get the same care. The game widens them for DLSS: every pixel takes the motion of the nearest
// surface around it, so a strip of background along a moving gun carries the motion of the gun. The frame warp
// treats whatever moves on its own separately, and that strip then shows up as a detached line beside the gun.
// Here a pixel only keeps a motion that belongs to its own surface.
//
// The frame warp fills the other eye mostly from that eye's previous frame. Something that just moved away (a
// charging handle, a hand) is still in it and shows up twice. Where this frame sees straight through the place
// such a thing had, the pixel is marked as moving, which makes the frame warp take it from this frame.

cbuffer Params : register(b0)
{
    float2 g_out_size;      // warp image size, px
    float2 g_in_size;       // rendered part of the depth texture, px
    float2 g_jitter;        // DLSS jitter offset, input px: a point at p in the unjittered image was rendered at p + jitter
    float  g_edge;          // device depth step that counts as an edge (about one output pixel of eye disparity)
    uint   g_fix_mv;
    row_major float4x4 g_to_prev_clip; // clip space of this frame -> clip space of the frame the motion vectors point to
    float2 g_mv_size;       // motion vector texture, px (its rendered part)
    float2 g_mv_jitter;     // jitter in it, px: 0 once the game brought it to the output resolution
    float2 g_mv_to_uv;      // motion vector -> screen uv
    float2 g_still;         // object motion below this is none, uv
    row_major float4x4 g_to_other;             // clip space of this frame -> the other eye's previous frame
    row_major float4x4 g_from_other;           // and back, for a surface that stands still
    row_major float4x4 g_from_other_attached;  // and back, for one that moves along with the player
    float  g_near;          // device depth of a surface one metre away
    uint   g_has_other;
    float2 g_padding;
    row_major float4x4 g_other_to_prev_clip;   // the other eye's previous frame -> the one its motion vectors point to
};

Texture2D<float4>   g_color     : register(t0);
Texture2D<float>    g_depth     : register(t1);
Texture2D<float2>   g_mv        : register(t2);
Texture2D<float>    g_other_depth : register(t3); // the other eye's previous frame, from this pass
Texture2D<float2>   g_other_mv    : register(t4);
RWTexture2D<float>  g_out_depth : register(u0);
RWTexture2D<float2> g_out_mv    : register(u1);
SamplerState        g_linear    : register(s0);

static const float FOREGROUND_THRESHOLD = 0.08; // a pixel with any foreground in it moves with the foreground
static const float COLOR_WEIGHT = 0.85;

static const float NEARER = 1.3;                // this much nearer is a different surface
static const float GONE = 1.1;                  // same, for a thing that moved away
static const float BORDER = 8.0;                // px
static const int SEARCH = 2;                    // the game widens by one texel, so two away is clear of it

int2 clamp_texel(int2 k)
{
    return clamp(k, int2(0, 0), int2(g_in_size) - 1);
}

float load_depth(int2 k)
{
    return g_depth.Load(int3(clamp_texel(k), 0));
}

// The image colour where this depth texel was rendered.
float3 color_at_texel(int2 k)
{
    return g_color.SampleLevel(g_linear, (float2(k) + 0.5 - g_jitter) / g_in_size, 0).rgb;
}

float2 load_mv(float2 uv)
{
    const int2 k = int2(floor(uv * g_mv_size + g_mv_jitter));
    return g_mv.Load(int3(clamp(k, int2(0, 0), int2(g_mv_size) - 1), 0));
}

float2 to_ndc(float2 uv)
{
    return float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
}

// The surface at uv, depth as seen by another camera: uv, depth. False = outside its view.
bool project(float4x4 to_clip, float2 uv, float depth, out float3 seen)
{
    const float4 clip = mul(to_clip, float4(to_ndc(uv), depth, 1.0));
    seen = float3(0.0, 0.0, 0.0);
    if (clip.w <= 0.0)
        return false;

    seen = float3(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5, max(clip.z / clip.w, 0.0));
    return all(seen.xy >= 0.0) && all(seen.xy < 1.0);
}

// True if this frame looks past the place seen.xy at depth seen.z.
bool sees_through(float3 seen)
{
    const int2 k = int2(floor(seen.xy * g_in_size + g_jitter));
    const int step = max(1, int(g_in_size.x / 350.0 + 0.5)); // hands and weapons also move a little themselves
    float front = 0.0;
    [unroll] for (int i = 0; i < 9; ++i)
        front = max(front, load_depth(k + (int2(i % 3, i / 3) - 1) * step));

    return front * GONE + g_edge < seen.z;
}

// Where a still surface was in the frame to_prev leads to, as a uv offset.
float2 still_motion(float4x4 to_prev, float2 uv, float depth)
{
    const float2 ndc = to_ndc(uv);
    const float4 clip = mul(to_prev, float4(ndc, depth, 1.0));
    const float2 moved = clip.xy / clip.w - ndc;
    return float2(moved.x, -moved.y) * 0.5;
}

// True if the other eye's previous frame shows something in front of this surface that is no longer there.
// The side of a weapon that only the other eye sees must not count as gone while the weapon turns, so the place is
// also predicted from the motion the thing had: gone means this frame sees through both places.
bool uncovered(float2 uv, float depth)
{
    float3 then;
    if (!project(g_to_other, uv, depth, then))
        return false;

    const float cover = g_other_depth.Load(int3(int2(then.xy * g_out_size), 0));
    if (cover <= then.z * GONE + g_edge)
        return false;

    // Hands and weapons only. Thin branches fall between the depth texels from one frame to the next: they looked gone
    // and were broken up into dots.
    if (cover <= g_near)
        return false;

    // They follow the player, the frame warp assumes the same within one metre.
    float3 now;
    if (!project(g_from_other_attached, then.xy, cover, now) || !sees_through(now))
        return false; // it may still be there, hidden from this eye

    // Its motion vector spans two frames, the time between two images of the same eye.
    const float2 moved = g_other_mv.Load(int3(int2(then.xy * g_out_size), 0)) * g_mv_to_uv -
                         still_motion(g_other_to_prev_clip, then.xy, cover);
    return project(g_from_other, then.xy - moved * 0.5, cover, now) && sees_through(now);
}

// Where a still surface was in the previous frame, as a uv offset.
float2 camera_motion(float2 uv, float depth)
{
    return still_motion(g_to_prev_clip, uv, depth);
}

bool is_nearer(float a, float b)
{
    return a > b * NEARER + g_edge;
}

float2 own_motion(float2 uv, int2 center, int2 source, float depth)
{
    const float2 mv = load_mv((float2(source) + 0.5 - g_jitter) / g_in_size);
    const float2 camera = camera_motion(uv, depth);

    if (all(abs(mv * g_mv_to_uv - camera) < g_still))
        return mv;

    // It moves on its own, or a nearer surface next to it does.
    const int N = SEARCH * 2 + 3;
    float d[49];
    bool beside_nearer = false;
    int i;

    [unroll] for (i = 0; i < N * N; ++i)
    {
        const int2 o = int2(i % N, i / N) - (SEARCH + 1);
        d[i] = 0.0;
        if (any(abs(o) > SEARCH))
            continue;
        d[i] = load_depth(source + o);
        if (is_nearer(d[i], depth))
            beside_nearer = true;
    }

    if (!beside_nearer)
        return mv;

    [unroll] for (i = 0; i < N * N; ++i)
    {
        const int2 o = int2(i % N, i / N) - (SEARCH + 1);
        if (any(abs(o) > SEARCH))
            d[i] = load_depth(source + o);
    }

    // Take the motion from the closest texel of this surface that has nothing nearer around it.
    float best = 1e30;
    int2 clear_texel = source;

    [unroll] for (int y = -SEARCH; y <= SEARCH; ++y)
    {
        [unroll] for (int x = -SEARCH; x <= SEARCH; ++x)
        {
            const int c = (y + SEARCH + 1) * N + x + SEARCH + 1;
            float around = 0.0;
            [unroll] for (int j = 0; j < 9; ++j)
                around = max(around, d[c + (j / 3 - 1) * N + j % 3 - 1]);

            const float r2 = float(x * x + y * y);
            if (r2 < best && !is_nearer(around, depth) && !is_nearer(depth, d[c]))
            {
                best = r2;
                clear_texel = source + int2(x, y);
            }
        }
    }

    if (best > 1e29)
        return camera / g_mv_to_uv; // nothing to go by: it stands still

    const float2 clear_uv = (float2(clear_texel) + 0.5 - g_jitter) / g_in_size;
    const float2 object = load_mv(clear_uv) * g_mv_to_uv - camera_motion(clear_uv, load_depth(clear_texel));
    return (all(abs(object) < g_still) ? camera : camera + object) / g_mv_to_uv;
}

[numthreads(8, 8, 1)]
void EdgeDepth(uint3 id : SV_DispatchThreadID)
{
    if (any(float2(id.xy) >= g_out_size))
        return;

    const float2 uv = (float2(id.xy) + 0.5) / g_out_size;
    const float2 p = uv * g_in_size + g_jitter;
    const int2 center = int2(floor(p));

    float d[9];
    float d_min = 1e30;
    float d_max = -1e30;
    uint i;

    [unroll] for (i = 0; i < 9; ++i)
    {
        d[i] = load_depth(center + int2(int(i % 3), int(i / 3)) - 1);
        d_min = min(d_min, d[i]);
        d_max = max(d_max, d[i]);
    }

    // Second difference: zero on a plane however steep it is, the full step at an edge.
    float bend = 0.0;
    [unroll] for (i = 0; i < 3; ++i)
    {
        bend = max(bend, abs(d[i * 3] - 2.0 * d[i * 3 + 1] + d[i * 3 + 2]));
        bend = max(bend, abs(d[i] - 2.0 * d[i + 3] + d[i + 6]));
    }

    int2 source = center;
    float depth;

    [branch] if (bend <= g_edge)
    {
        const float2 q = p - 0.5;
        const int2 base = int2(floor(q)) - center + 1; // 0 or 1 inside the 3x3 block
        const float2 f = frac(q);
        const uint b = uint(base.y * 3 + base.x);
        depth = lerp(lerp(d[b], d[b + 1], f.x), lerp(d[b + 3], d[b + 4], f.x), f.y);
    }
    else
    {
        const float split = 0.5 * (d_min + d_max); // reverse-Z: larger is nearer

        // Where the depth texels alone would put the outline.
        float near_share = 0.0;
        float share_sum = 0.0;
        float2 best = float2(1e30, 1e30);              // squared distance to the closest far / near texel
        float2 best_depth = float2(d_min, d_max);
        int2 best_far = center;
        int2 best_near = center;

        [unroll] for (i = 0; i < 9; ++i)
        {
            const int2 k = center + int2(int(i % 3), int(i / 3)) - 1;
            const float2 to = float2(k) + 0.5 - p;
            const float r2 = dot(to, to);
            const float w = exp(-r2 / (2.0 * 0.6 * 0.6));
            share_sum += w;

            if (d[i] > split)
            {
                near_share += w;
                if (r2 < best.y) { best.y = r2; best_depth.y = d[i]; best_near = k; }
            }
            else
            {
                if (r2 < best.x) { best.x = r2; best_depth.x = d[i]; best_far = k; }
            }
        }

        near_share /= share_sum;

        // What each side looks like, and which one this pixel looks like.
        float4 near_color = 0.0;
        float4 far_color = 0.0;

        [unroll] for (int y = -2; y <= 2; ++y)
        {
            [unroll] for (int x = -2; x <= 2; ++x)
            {
                const int2 k = center + int2(x, y);
                const float2 to = float2(k) + 0.5 - p;
                const float w = exp(-dot(to, to) / (2.0 * 1.5 * 1.5));
                const float4 c = float4(color_at_texel(k), 1.0) * w;

                if (load_depth(k) > split)
                    near_color += c;
                else
                    far_color += c;
            }
        }

        const float3 near_mean = near_color.rgb / max(near_color.a, 1e-6);
        const float3 far_mean = far_color.rgb / max(far_color.a, 1e-6);
        const float3 axis = near_mean - far_mean;
        const float separation = dot(axis, axis);
        const float3 own = g_color.Load(int3(id.xy, 0)).rgb;
        const float likeness = saturate(dot(own - far_mean, axis) / max(separation, 1e-6));

        // Sides that look alike say nothing: fall back to the position.
        const float trust = COLOR_WEIGHT * smoothstep(0.01 * 0.01, 0.04 * 0.04, separation);
        const bool is_near = lerp(near_share, likeness, trust) > FOREGROUND_THRESHOLD;

        depth = is_near ? best_depth.y : best_depth.x;
        source = is_near ? best_near : best_far;
    }

    g_out_depth[id.xy] = depth;

    if (g_fix_mv != 0)
    {
        // The motion vectors are not valid along the border of the image.
        const bool border = any(min(uv, 1.0 - uv) * g_out_size < BORDER) && depth < g_near;

        float2 mv;
        if (border)
            mv = camera_motion(uv, depth) / g_mv_to_uv;
        else if (g_has_other != 0 && uncovered(uv, depth))
            mv = (camera_motion(uv, depth) + 0.05) / g_mv_to_uv;
        else
            mv = own_motion(uv, center, source, depth);

        g_out_mv[id.xy] = mv;
    }
}
