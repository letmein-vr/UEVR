// AFW gap fill: closes the holes the frame warp leaves in hands and weapons.
//
// The frame warp moves every pixel of the rendered eye to the other eye on its own. Where a surface is seen at a
// steeper angle by the rendered eye its pixels land more than one pixel apart, and what the plugin has from the previous
// frame shows through as a pattern of dots: the background, or the weapon where it was then. The plugin only closes
// cracks one pixel wide.
//
// Here every pixel at or beside something within a metre looks the other way: it follows its line of sight through the
// rendered eye's image, at the depths found around it. If that meets a surface, the surface belongs at this pixel. A real
// gap is left alone, since the rendered eye sees no surface there.
//
// What only the warped eye sees of a hand or weapon is in that eye's previous frame, but at the place it had then. It is
// moved along by its motion since, instead of being shown in the old place or cut away. Background that the hand or
// weapon covered in that frame comes from the rendered eye, brought to the brightness of the image around it.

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
    uint   g_has_motion;
    row_major float4x4 g_history_to_space; // clip space of the previous frame -> the space g_moved and g_turn are in
    row_major float4x4 g_space_to_warped;  // -> clip space of the warped eye
    float2 g_motion_size;                  // rendered size and jitter of the previous frame
    float2 g_motion_jitter;
};

Texture2D<float4>   g_color        : register(t0); // the rendered eye
Texture2D<float>    g_depth        : register(t1);
Texture2D<float>    g_warped_depth : register(t2);
Texture2D<float4>   g_history_color : register(t3); // the warped eye, rendered in the previous frame
Texture2D<float>    g_history_depth : register(t4);
Texture2D<float2>   g_history_mv   : register(t5);
Texture2D<float2>   g_mv           : register(t6);
Texture2D<float4>   g_light        : register(t7); // from HistoryTiles
Texture2D<float4>   g_speedup      : register(t8);
Texture2D<float4>   g_arrivals     : register(t9); // from FindArrivals
Texture2D<float4>   g_moved        : register(t10); // from HistoryMotion in afw_object_motion.hlsl
Texture2D<float4>   g_turn         : register(t11);
RWTexture2D<float4> g_warped_color : register(u0);
SamplerState        g_linear       : register(s0);

static const float NEARER = 1.3; // this much nearer is a different surface
static const float SAME = 1.08;  // this close is the same surface
static const float CONTINUOUS = 1.2;  // a larger step between neighbouring pixels is an edge
static const int REACH = 6;      // px
static const int MAX_STEPS = 64;
static const int TILE = 32;      // px, as in HistoryTiles
static const int TILE_REACH = 3;
static const float GONE = 1.1;
static const float NONE = 10000.0;
static const int MOTION_TILE = 8; // rendered px
static const float STRETCHED = 0.7;
static const float ROUGH = 8.0; // px
static const int SPREAD = 48; // px, how far background is carried into a place no eye has seen
static const int SHINE_TAPS = 3;
static const float SHINE_STEP = 10.0; // px

#ifdef SHOW_SOURCE // for looking at which rule filled a pixel
#define SHOW(color, tint) float4(lerp(color, tint, 0.4), 1.0)
#else
#define SHOW(color, tint) float4(color, 1.0)
#endif

float warped_depth(int2 k)
{
    return g_warped_depth.Load(int3(clamp(k, int2(0, 0), int2(g_size) - 1), 0));
}

// The warped depth around a group of pixels, read once for all of them.
static const int GROUP = 8;
static const int CACHE = GROUP + 2 * REACH;
groupshared float gs_depth[CACHE * CACHE];
groupshared uint gs_near;

bool is_same(float a, float b)
{
    return max(a, b) <= min(a, b) * SAME;
}

// Depth of the rendered eye at a position in px, interpolated on a continuous surface.
float rendered_depth(float2 p)
{
    const float2 q = p - 0.5;
    const int2 k = int2(floor(q));
    const int2 last = int2(g_size) - 1;
    const float a = g_depth.Load(int3(clamp(k, int2(0, 0), last), 0));
    const float b = g_depth.Load(int3(clamp(k + int2(1, 0), int2(0, 0), last), 0));
    const float c = g_depth.Load(int3(clamp(k + int2(0, 1), int2(0, 0), last), 0));
    const float d = g_depth.Load(int3(clamp(k + int2(1, 1), int2(0, 0), last), 0));

    if (max(max(a, b), max(c, d)) > min(min(a, b), min(c, d)) * CONTINUOUS + g_edge)
        return g_depth.Load(int3(clamp(int2(floor(p)), int2(0, 0), last), 0));

    const float2 f = frac(q);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// The near surface of the rendered eye that belongs at this pixel. belongs = safe to show without knowing the past,
// stretch = how many pixels here get by without a pixel of their own there.
bool find_surface(uint2 pixel, uint2 in_group, float own, float from_depth, out float2 place, out float surface_depth, out bool belongs, out float stretch)
{
    stretch = 0.0;
    place = 0.0;
    surface_depth = 0.0;
    belongs = false;

    float around[8 * REACH];
    float nearest = own > g_near ? own : 0.0;
    float farthest = own > g_near ? own : 1e30;

    [unroll] for (int i = 0; i < 8 * REACH; ++i)
    {
        const int n = i % 8 < 4 ? i % 8 : i % 8 + 1;
        const int2 k = int2(in_group) + REACH + (int2(n % 3, n / 3) - 1) * (i / 8 + 1);
        const float d = gs_depth[k.y * CACHE + k.x];
        around[i] = d;
        if (d > g_near)
        {
            nearest = max(nearest, d);
            farthest = min(farthest, d);
        }
    }

    if (nearest == 0.0)
        return false;

    nearest = max(nearest, from_depth);

    const float2 uv = (float2(pixel) + 0.5) / g_size;
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float4 origin = mul(g_to_rendered, float4(ndc, 0.0, 1.0));
    const float4 along = mul(g_to_rendered, float4(0.0, 0.0, 1.0, 0.0));

    nearest *= SAME;
    farthest /= SAME;

    float2 last_p = 0.0;
    float last_surface = 0.0;
    float last_gap = -1.0;

    // A pixel at a time.
    const float4 from = origin + along * nearest;
    const float4 to = origin + along * farthest;
    const float2 way = (to.xy / to.w - from.xy / from.w) * 0.5 * g_size;
    const int steps = clamp(int(ceil(max(abs(way.x), abs(way.y)))), 2, MAX_STEPS);

    [loop] for (int s = 0; s <= steps; ++s)
    {
        const float4 clip = origin + along * lerp(nearest, farthest, float(s) / steps);
        const float2 p = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) * g_size;
        if (clip.w <= 0.0 || any(p < 0.0) || any(p >= g_size))
            return false;

        const float surface = rendered_depth(p);
        const float gap = clip.z / clip.w - surface; // positive in front of the surface

        if (gap <= 0.0)
        {
            if (last_gap < 0.0 || max(surface, last_surface) > min(surface, last_surface) * CONTINUOUS)
                return false;

            const float t = last_gap / max(last_gap - gap, 1e-9);
            const float depth = lerp(nearest, farthest, (float(s) - 1.0 + t) / steps);

            // Something shown in front of the surface may be a part of the weapon only this eye sees, unless it is a
            // hole: then the surface goes on at both sides of it.
            belongs = depth > own * NEARER + g_edge || is_same(depth, own);
            [unroll] for (int j = 0; j < 4; ++j)
            {
                bool before = false;
                bool after = false;
                [unroll] for (int k = 0; k < REACH; ++k)
                {
                    before = before || is_same(depth, around[k * 8 + j]);
                    after = after || is_same(depth, around[k * 8 + 7 - j]);
                }
                belongs = belongs || (before && after);
            }

            stretch = abs(surface - last_surface) / (g_edge * max(length(p - last_p), 0.25));
            surface_depth = depth;
            place = lerp(last_p, p, t);
            return true;
        }

        last_p = p;
        last_surface = surface;
        last_gap = gap;
    }
    return false;
}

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

float history_depth(float2 p)
{
    return g_history_depth.Load(int3(clamp(int2(floor(p)), int2(0, 0), int2(g_size) - 1), 0));
}

// Edge depth gives pixels that something moved away from a made up motion, for the frame warp.
bool is_marked(float2 p, float depth, float2 mv_px)
{
    float3 before;
    project(g_history_to_prev, p, depth, before);
    return all(abs((mv_px - (before.xy - p)) / g_size - 0.05) < 0.001);
}

// Where a near thing at p in the warped eye's previous frame went since, px, and its depth there. False = unknown.
bool history_motion(float2 p, out float2 motion, out float depth_now)
{
    motion = 0.0;
    depth_now = history_depth(p);

    [branch] if (g_has_motion != 0)
    {
        // Measured by the game's velocity buffer.
        const float2 uv = p / g_size;
        const int2 tile = int2(uv * g_motion_size + g_motion_jitter) / MOTION_TILE;
        const float4 moved = g_moved.Load(int3(tile, 0));
        const float4 then = mul(g_history_to_space, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth_now, 1.0));
        const float3 position = then.xyz / then.w;
        const float4 now = mul(g_space_to_warped, float4(position - moved.xyz - cross(g_turn.Load(int3(tile, 0)).xyz, position), 1.0));
        if (moved.w == 0.0 || now.w <= 0.0)
            return false;

        motion = float2(now.x / now.w * 0.5 + 0.5, 0.5 - now.y / now.w * 0.5) * g_size - p;
        depth_now = now.z / now.w;
        return true;
    }

    const float2 mv = g_history_mv.Load(int3(clamp(int2(floor(p)), int2(0, 0), int2(g_size) - 1), 0)) * g_mv_to_px;
    uint2 tiles;
    g_speedup.GetDimensions(tiles.x, tiles.y);
    const float4 speedup = g_speedup.SampleLevel(g_linear, p / (float2(tiles) * TILE), 0);
    motion = -mv * 0.5 + (speedup.z > 0.01 ? speedup.xy / speedup.z : 0.0);
    return !is_marked(floor(p) + 0.5, depth_now, mv);
}

// True if the rendered eye sees past a thing at p in the warped image. Its place is a prediction: the longer the way,
// the larger the area that has to be clear.
bool seen_through(float2 p, float depth, float moved)
{
    float3 at;
    if (!project(g_to_rendered, p, depth, at))
        return false;

    const float reach = g_has_motion != 0 ? 1.5 : clamp(1.5 + moved * 0.12, 1.5, 10.0);
    float front = 0.0;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const float2 o = float2(i % 3, i / 3) - 1.0;
        front = max(front, g_depth.Load(int3(clamp(int2(at.xy + o * reach), int2(0, 0), int2(g_size) - 1), 0)));
        front = max(front, g_depth.Load(int3(clamp(int2(at.xy + o * reach * 0.5), int2(0, 0), int2(g_size) - 1), 0)));
    }
    return front * GONE + g_edge < at.z;
}

// Which motion brings near things to a tile of the warped image: up to two, xy and zw. Large = none.
[numthreads(8, 8, 1)]
void FindArrivals(uint3 id : SV_DispatchThreadID)
{
    uint2 tiles;
    g_speedup.GetDimensions(tiles.x, tiles.y);
    if (any(id.xy >= tiles))
        return;

    const float2 p = (float2(id.xy) + 0.5) * TILE;
    float2 best = 1e30;
    float4 motions = NONE;
    const int N = 2 * TILE_REACH + 1;

    [loop] for (int i = 0; i < N * N; ++i)
    {
        const int2 k = int2(id.xy) + int2(i % N, i / N) - TILE_REACH;
        if (any(k < 0) || any(k >= int2(tiles)) || g_speedup.Load(int3(k, 0)).w == 0.0)
            continue;

        // A near pixel of the tile, for its motion.
        const float2 middle = (float2(k) + 0.5) * TILE;
        float2 motion = 0.0;
        bool known = false;
        [loop] for (int j = 0; j < 25 && !known; ++j)
        {
            const float2 found = middle + (float2((j + 12) % 25 % 5, (j + 12) % 25 / 5) - 2.0) * TILE * 0.2;
            float ignored;
            if (history_depth(found) > g_near)
                known = history_motion(found, motion, ignored);
        }
        if (!known)
            continue;

        const float2 to = abs(middle + motion - p);
        const float far = max(to.x, to.y);
        if (far > TILE * 2.0)
            continue;

        if (far < best.x)
        {
            best = float2(far, best.x);
            motions = float4(motion, motions.xy);
        }
        else if (far < best.y)
        {
            best.y = far;
            motions.zw = motion;
        }
    }

    g_warped_color[id.xy] = motions;
}

// The part of a near thing that moved to p since the warped eye's previous frame: its place there and its depth now.
// rough = the closest there is, where things that move differently leave a gap between them.
bool find_moved(float2 p, out float2 source, out float depth, out float2 rough)
{
    source = 0.0;
    depth = 0.0;
    rough = -1.0;
    float rough_miss = g_has_motion != 0 ? ROUGH : 0.0;
    const float4 motions = g_arrivals.Load(int3(int2(p) / TILE, 0));

    [unroll] for (int n = 0; n < 2; ++n)
    {
        float2 motion = n == 0 ? motions.xy : motions.zw;
        if (motion.x > NONE * 0.5)
            continue;

        float2 q = p - motion;
        float d = 0.0;
        float miss = 1e30;
        [loop] for (int s = 0; s < 5; ++s)
        {
            if (history_depth(q) <= g_near)
            {
                d = 0.0;
                break;
            }
            float2 there;
            if (!history_motion(q, there, d))
            {
                miss = 1e30;
                break;
            }
            miss = max(abs(q.x + there.x - p.x), abs(q.y + there.y - p.y));
            motion = there;
            if (miss < rough_miss && all(q >= 0.0) && all(q < g_size) && !seen_through(p, d, 0.0))
            {
                rough = q;
                rough_miss = miss;
            }
            if (miss < 0.35)
                break;
            q = p - there;
        }

        if (d > g_near && miss < 1.5 && d > depth && all(q >= 0.0) && all(q < g_size) &&
            !seen_through(p, d, length(motion)))
        {
            source = q;
            depth = d;
        }
    }
    return depth > 0.0;
}

// Colour of the rendered eye for background at p, at the brightness of the warped eye. False = hidden there.
bool background(float2 p, out float3 color)
{
    color = 0.0;

    // The depth behind, from the rendered eye itself: start far away and follow what is there.
    float depth = 0.0;
    float3 at;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        if (!project(g_to_rendered, p, depth, at))
            return false;
        depth = g_depth.Load(int3(int2(at.xy), 0));
        if (depth > g_near)
            return false;
    }
    if (!project(g_to_rendered, p, depth, at) || g_depth.Load(int3(int2(at.xy), 0)) > g_near)
        return false;

    uint2 tiles;
    g_light.GetDimensions(tiles.x, tiles.y);
    float4 light = 0.0;
    [loop] for (int y = -4; y <= 4; ++y)
    {
        [loop] for (int x = -4; x <= 4; ++x)
        {
            const float2 o = float2(x, y);
            light += g_light.SampleLevel(g_linear, (p + o * TILE) / (float2(tiles) * TILE), 0) * exp(-dot(o, o) / 6.0);
        }
    }
    const float3 gain = light.w > 0.02 ? light.rgb / light.w : 1.0;
    color = saturate(g_color.SampleLevel(g_linear, at.xy / g_size, 0).rgb * gain);
    return true;
}

// True if something farther away shows within a pixel or two of p.
bool is_outline(Texture2D<float> depth_texture, float2 p, float depth)
{
    float farthest = depth;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const float2 o = float2(i & 1, i >> 1) * 3.0 - 1.5;
        farthest = min(farthest, depth_texture.Load(int3(clamp(int2(p + o), int2(0, 0), int2(g_size) - 1), 0)));
    }
    return depth > farthest * NEARER + g_edge;
}

// How a near thing shines depends on the eye. Its place comes from the drawn eye, but with that eye's highlights it would
// flicker: this one shows its own again in the next frame. The difference in brightness around it, without the detail.
float3 own_shine(float2 drawn_at, float drawn_depth, float2 last_at, float last_depth)
{
    float3 sum = 0.0;
    float count = 0.0;
    [loop] for (int i = 0; i < SHINE_TAPS * SHINE_TAPS; ++i)
    {
        const float2 o = float2(i % SHINE_TAPS - SHINE_TAPS / 2, i / SHINE_TAPS - SHINE_TAPS / 2) * SHINE_STEP;
        const float2 a = drawn_at + o;
        const float2 b = last_at + o;
        if (any(min(a, b) < 0.0) || any(max(a, b) >= g_size))
            continue;
        const float da = g_depth.Load(int3(int2(a), 0));
        const float db = g_history_depth.Load(int3(int2(b), 0));
        if (max(da, drawn_depth) > min(da, drawn_depth) * CONTINUOUS || max(db, last_depth) > min(db, last_depth) * CONTINUOUS)
            continue;
        sum += g_history_color.SampleLevel(g_linear, b / g_size, 0).rgb - g_color.SampleLevel(g_linear, a / g_size, 0).rgb;
        count += 1.0;
    }
    return sum / max(count, 1.0);
}

[numthreads(GROUP, GROUP, 1)]
void FillGaps(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 in_group : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    if (index == 0)
        gs_near = 0;
    GroupMemoryBarrierWithGroupSync();

    bool any_near = false;
    [loop] for (uint i = index; i < uint(CACHE * CACHE); i += GROUP * GROUP)
    {
        const float d = warped_depth(int2(group.xy) * GROUP - REACH + int2(i % CACHE, i / CACHE));
        gs_depth[i] = d;
        any_near = any_near || d > g_near;
    }
    if (any_near)
        InterlockedOr(gs_near, 1);
    GroupMemoryBarrierWithGroupSync();

    if (any(float2(id.xy) >= g_size))
        return;

    const float own = gs_depth[(in_group.y + REACH) * CACHE + in_group.x + REACH];
    const float2 here = float2(id.xy) + 0.5;

    float moved_depth = 0.0;
    float2 moved_from = 0.0;
    float2 rough_from = -1.0;
    if (g_has_history != 0)
    {
        find_moved(here, moved_from, moved_depth, rough_from);
    }

    float2 surface_place;
    float surface_depth;
    bool belongs;
    float stretch;
    const bool surface = gs_near != 0 && find_surface(id.xy, in_group.xy, own, moved_depth, surface_place, surface_depth, belongs, stretch);

    // The rendered eye sees all the way to that surface: nothing is in front of it any more.
    if (surface)
    {
        // Along its outline there the colour is mixed with the background. Inside the outline here, the previous frame
        // has the clean one. It also has more of a surface the rendered eye sees at a steep angle.
        if (moved_depth > 0.0 && is_same(surface_depth, moved_depth) && ((g_has_motion != 0 && stretch > STRETCHED) ||
            (is_outline(g_depth, surface_place, surface_depth) && !is_outline(g_history_depth, moved_from, history_depth(moved_from)))))
        {
            g_warped_color[id.xy] = SHOW(g_history_color.SampleLevel(g_linear, moved_from / g_size, 0).rgb, float3(1.0, 1.0, 0.0));
        }
        else if (belongs || g_has_history != 0)
        {
            float3 color = g_color.SampleLevel(g_linear, surface_place / g_size, 0).rgb;
            if (moved_depth > 0.0 && is_same(surface_depth, moved_depth))
                color = saturate(color + own_shine(surface_place, rendered_depth(surface_place), moved_from, history_depth(moved_from)));
            g_warped_color[id.xy] = SHOW(color, float3(1.0, 0.0, 0.0));
        }
        return;
    }

    if (moved_depth > 0.0)
    {
        g_warped_color[id.xy] = SHOW(g_history_color.SampleLevel(g_linear, moved_from / g_size, 0).rgb, float3(0.0, 1.0, 0.0));
        return;
    }

    if (rough_from.x >= 0.0)
    {
        g_warped_color[id.xy] = SHOW(g_history_color.SampleLevel(g_linear, rough_from / g_size, 0).rgb, float3(0.0, 1.0, 1.0));
        return;
    }

    if (g_has_history == 0)
        return;

    // Background here. The previous frame of this eye does not have it where a near thing stood.
    float3 then;
    if (!project(g_to_history, here, own > g_near ? 0.0 : own, then))
        return;

    uint2 tiles;
    g_speedup.GetDimensions(tiles.x, tiles.y);
    if (g_speedup.SampleLevel(g_linear, then.xy / (float2(tiles) * TILE), 0).w == 0.0)
        return;

    float covered = 0.0;
    float2 cover = then.xy;
    [unroll] for (int j = 0; j < 9; ++j)
    {
        const float2 q = then.xy + (float2(j % 3, j / 3) - 1.0) * 2.0;
        const float d = history_depth(q);
        if (d > covered)
        {
            covered = d;
            cover = q;
        }
    }

    if (covered <= g_near)
        return;

    float3 behind;
    if (background(here, behind))
    {
        g_warped_color[id.xy] = SHOW(behind, float3(0.0, 0.0, 1.0));
        return;
    }

    // Neither eye has seen this place. If the thing that is still shown here has moved on, continue the background
    // beside it.
    float2 motion;
    float ignored;
    if (!history_motion(cover, motion, ignored) || dot(motion, motion) < 4.0)
        return;

    [loop] for (int o = 0; o <= SPREAD; o += 2)
    {
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            const float2 q = then.xy + float2(side * (o + 3), 0.0);
            if (all(q >= 0.0) && all(q < g_size) && history_depth(q) <= g_near && history_depth(q - float2(side * 2, 0.0)) <= g_near)
            {
                const float2 mirrored = then.xy + float2(side * (2 * o + 2), 0.0);
                const bool clear = all(mirrored >= 0.0) && all(mirrored < g_size) && history_depth(mirrored) <= g_near;
                g_warped_color[id.xy] = SHOW(g_history_color.SampleLevel(g_linear, (clear ? mirrored : q) / g_size, 0).rgb, float3(1.0, 0.0, 1.0));
                return;
            }
        }
    }
}
