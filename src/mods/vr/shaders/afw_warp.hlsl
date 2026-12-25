// AFW frame warp: makes the eye the game did not draw in this frame.
//
// Two pictures can show what belongs at a pixel:
//  - the drawn eye: from this very moment, but from 6 cm aside,
//  - the made eye's own last picture: from almost the same place, but a frame old.
// The own picture is preferred, since a still world hardly shifts in it. The drawn eye decides what is there now: it
// supplies what moved, what is new, and what the own picture did not see.
//
// Seed: throws the depth of both pictures to the made eye, in cells of 2x2 pixels, nearest wins.
// Warp: every pixel looks from that rough depth for the exact place in both pictures and takes one of them.

cbuffer Params : register(b0)
{
    float2 g_size;                         // px
    float  g_edge;                         // device depth step that counts as an edge
    float  g_near;                         // device depth of a surface one metre away
    row_major float4x4 g_to_drawn;         // clip space of the made eye -> the drawn eye
    row_major float4x4 g_from_drawn;
    row_major float4x4 g_to_last;          // -> the made eye's own last picture, for still things
    row_major float4x4 g_from_last;
    row_major float4x4 g_last_to_prev;     // that picture -> the one its motion vectors point to
    row_major float4x4 g_last_to_space;    // that picture -> the space g_moved and g_turn are in
    row_major float4x4 g_space_to_made;
    float2 g_mv_to_px;
    float2 g_motion_size;                  // rendered size and jitter of the last picture
    float2 g_motion_jitter;
    float  g_still;                        // px, own motion below this is none
    uint   g_has_last;
    uint   g_has_motion;
    uint   g_has_depth;                    // g_out_depth is there
    uint   g_debug;                        // tint by where a pixel comes from
};

Texture2D<float4> g_color      : register(t0); // the drawn eye
Texture2D<float>  g_depth      : register(t1);
Texture2D<float4> g_last_color : register(t2); // the made eye's own last picture
Texture2D<float>  g_last_depth : register(t3);
Texture2D<float2> g_last_mv    : register(t4);
Texture2D<float4> g_moved      : register(t5); // HistoryMotion in afw_object_motion.hlsl
Texture2D<float4> g_turn       : register(t6);
RWTexture2D<float4> g_out      : register(u0);
RWTexture2D<uint> g_seed_drawn : register(u1); // depth
RWTexture2D<uint> g_seed_last  : register(u2); // depth (16 bit), where it came from (8 + 8 bit, cells)
RWTexture2D<float> g_out_depth : register(u3);
SamplerState g_linear          : register(s0);
SamplerState g_point           : register(s1);

static const float SAME = 1.05;       // depths this close are the same surface
static const float NEARER = 1.3;
static const float CONTINUOUS = 1.2;
static const float GONE = 1.1;
static const float EXACT = 0.75;      // px
static const float EXACT_MOVED = 1.5; // px, for hands and weapons in the own picture: their motion is known less exactly
static const float ROUGH = 4.0;       // px
static const float TORN = 8.0;        // px, gap between a hand and a weapon that move differently
static const int ROUNDS = 5;
static const int CELL = 2;
static const int MOTION_TILE = 8;
static const int HOLE_REACH = 48;     // cells

// The debug tints: red, green = both pictures fit, the drawn eye / the own picture was taken; orange, cyan = only that one
// fits; yellow = not quite; blue = gap between a hand and a weapon; magenta = neither has it.
float4 show(float3 color, float3 tint) { return float4(g_debug != 0 ? lerp(color, tint, 0.4) : color, 1.0); }

void write(uint2 pixel, float4 color, float depth)
{
    g_out[pixel] = color;
    if (g_has_depth != 0)
        g_out_depth[pixel] = depth;
}

bool project(float4x4 m, float2 p, float depth, out float3 seen)
{
    const float2 uv = p / g_size;
    const float4 clip = mul(m, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    seen = 0.0;
    if (clip.w <= 0.0)
        return false;
    seen = float3(float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) * g_size, max(clip.z / clip.w, 0.0));
    return true;
}

bool inside(float2 p) { return all(p >= 0.0) && all(p < g_size); }

int2 texel(float2 p) { return clamp(int2(floor(p)), int2(0, 0), int2(g_size) - 1); }

bool same_depth(float a, float b) { return max(a, b) <= min(a, b) * SAME + g_edge * 0.5; }

// Interpolated on a continuous surface, one side of it at an edge.
float depth_at(Texture2D<float> source, float2 p)
{
    const float2 q = p - 0.5;
    const float4 d = source.GatherRed(g_point, (floor(q) + 1.0) / g_size); // 01 11 10 00
    const float2 f = frac(q);
    if (max(max(d.x, d.y), max(d.z, d.w)) > min(min(d.x, d.y), min(d.z, d.w)) * CONTINUOUS + g_edge)
        return f.x < 0.5 ? (f.y < 0.5 ? d.w : d.x) : (f.y < 0.5 ? d.z : d.y);
    return lerp(lerp(d.w, d.z, f.x), lerp(d.x, d.y, f.x), f.y);
}

// Where the thing at p in the own last picture is now, and its depth there. moves = it did not stand still.
bool advance(float2 p, float depth, out float3 now, out bool moves)
{
    moves = false;
    if (!project(g_from_last, p, depth, now))
        return false;

    if (depth > g_near)
    {
        moves = true;
        if (g_has_motion != 0)
        {
            const float2 uv = p / g_size;
            const int2 tile = int2(uv * g_motion_size + g_motion_jitter) / MOTION_TILE;
            const float4 moved = g_moved.Load(int3(tile, 0));
            if (moved.w != 0.0)
            {
                const float4 then = mul(g_last_to_space, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
                const float3 at = then.xyz / then.w;
                const float4 clip = mul(g_space_to_made, float4(at - moved.xyz - cross(g_turn.Load(int3(tile, 0)).xyz, at), 1.0));
                if (clip.w <= 0.0)
                    return false;
                now = float3(float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) * g_size, clip.z / clip.w);
                return true;
            }
        }
    }

    // Motion vectors span the two frames before that picture.
    const float2 mv = g_last_mv.Load(int3(texel(p), 0)) * g_mv_to_px;
    float3 before;
    if (!project(g_last_to_prev, p, depth, before))
        return true;
    const float2 own = mv - (before.xy - p);
    if (all(abs(own / g_size - 0.05) < 0.001)) // a mark from edge depth, not a motion
        return true;

    if (depth > g_near)
    {
        now = float3(p - mv * 0.5, depth); // goes with the player
        return true;
    }
    if (any(abs(own) > g_still))
    {
        moves = true;
        now.xy -= own * 0.5;
    }
    return true;
}

[numthreads(8, 8, 1)]
void Clear(uint3 id : SV_DispatchThreadID)
{
    g_seed_drawn[id.xy] = 0;
    g_seed_last[id.xy] = 0;
}

float cell_depth(Texture2D<float> source, float2 p)
{
    const float4 d = source.GatherRed(g_point, p / g_size);
    return max(max(d.x, d.y), max(d.z, d.w));
}

[numthreads(8, 8, 1)]
void Seed(uint3 id : SV_DispatchThreadID)
{
    const float2 p = float2(id.xy) * CELL + CELL * 0.5;
    if (!inside(p))
        return;

    float3 now;
    const float drawn = cell_depth(g_depth, p);
    if (project(g_from_drawn, p, drawn, now) && inside(now.xy))
        InterlockedMax(g_seed_drawn[uint2(now.xy) / CELL], asuint(max(now.z, 1e-9)));

    if (g_has_last == 0) // then nothing below finds a place in the own picture either
        return;
    bool moves;
    const float last = cell_depth(g_last_depth, p);
    if (advance(p, last, now, moves) && inside(now.xy))
    {
        const int2 cell = int2(now.xy) / CELL;
        const uint2 from = uint2(clamp(int2(id.xy) - cell + 128, 0, 255));
        InterlockedMax(g_seed_last[cell], (max(f32tof16(now.z), 1u) << 16) | (from.x << 8) | from.y);
    }
}

struct Found
{
    float2 at;     // px in the source picture
    float  depth;  // as the made eye sees it
    float  source_depth;
    float  miss;   // px
    bool   moves;
    bool   steep;  // a step in the picture is a much longer one here
    float2 torn_at;    // a near thing beside p, when p itself also leads back to a near thing
    float  torn_depth;
    float  torn_miss;
};

static const float NOTHING = 1e6;

// Follows p back to the picture: try a place, see where it ends up, correct by the miss.
Found trace(bool last, float2 p, float2 start)
{
    Found best = (Found)0;
    best.miss = NOTHING;
    best.torn_miss = NOTHING;
    float2 q = start;
    float3 near_before = float3(0.0, 0.0, NOTHING); // place, miss
    float near_depth_before = 0.0;
    float2 q_before = 0.0;
    float2 f_before = 0.0;
    bool steep = false;

    [loop] for (int i = 0; i < ROUNDS; ++i)
    {
        if (!inside(q))
            break;

        float3 now;
        bool moves = false;
        float d;
        bool ok;
        if (last)
        {
            d = depth_at(g_last_depth, q);
            ok = advance(q, d, now, moves);
        }
        else
        {
            d = depth_at(g_depth, q);
            ok = project(g_from_drawn, q, d, now);
        }
        if (!ok)
            break;

        const float2 miss = p - now.xy;
        const float size = max(abs(miss.x), abs(miss.y));
        if (size < best.miss)
        {
            best.at = q;
            best.depth = now.z;
            best.source_depth = d;
            best.miss = size;
            best.moves = moves;
            best.steep = steep;
        }
        if (last)
        {
            const bool near_thing = d > g_near;
            if (near_thing && near_before.z < best.torn_miss)
            {
                best.torn_at = near_before.xy;
                best.torn_depth = near_depth_before;
                best.torn_miss = near_before.z;
            }
            near_before = float3(q, near_thing ? size : NOTHING);
            near_depth_before = now.z;
        }
        if (size < 0.2)
            break;

        // Seen at a steep angle a step there is a longer or shorter one here.
        float gain = 1.0;
        if (i > 0)
        {
            const float2 dq = q - q_before;
            const float slope = dot(now.xy - f_before, dq) / max(dot(dq, dq), 1e-4);
            steep = slope > 1.7;
            if (slope > 0.2)
                gain = clamp(1.0 / slope, 0.25, 4.0);
        }
        q_before = q;
        f_before = now.xy;
        q += miss * gain;
    }
    return best;
}

bool fits(Found found)
{
    return found.miss <= (found.moves && found.source_depth > g_near ? EXACT_MOVED : EXACT);
}

Found trace_drawn(float2 p, float seed)
{
    float3 at;
    Found none = (Found)0;
    none.miss = none.torn_miss = NOTHING;
    if (seed <= 0.0 || !project(g_to_drawn, p, seed, at))
        return none;
    return trace(false, p, at.xy);
}

Found trace_last(float2 p, uint seed, int2 cell)
{
    Found none = (Found)0;
    none.miss = none.torn_miss = NOTHING;
    if (seed == 0)
        return none;
    const int2 from = int2((seed >> 8) & 255, seed & 255) - 128;
    return trace(true, p, p + float2(from * CELL));
}

// The drawn eye sees through the place of a thing. It has to see through everything around it as well.
bool seen_through(float2 p, float depth, float reach)
{
    float3 at;
    if (!project(g_to_drawn, p, depth, at) || !inside(at.xy))
        return false;
    float front = 0.0;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const float2 o = float2(i % 3, i / 3) - 1.0;
        front = max(front, g_depth.Load(int3(texel(at.xy + o * reach), 0)));
    }
    return front * GONE + g_edge < at.z;
}

bool is_outline(Texture2D<float> source, float2 p, float depth)
{
    const float4 a = source.GatherRed(g_point, (p + float2(-1.0, -1.0)) / g_size);
    const float4 b = source.GatherRed(g_point, (p + float2(1.0, 1.0)) / g_size);
    const float farthest = min(min(min(a.x, a.y), min(a.z, a.w)), min(min(b.x, b.y), min(b.z, b.w)));
    return depth > farthest * NEARER + g_edge;
}

// A hand or weapon within a few px: its sharpening halo and mixed colours reach that far.
bool beside_near_thing(Texture2D<float> source, float2 p, float depth)
{
    float front = 0.0;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const float2 o = float2(i & 1, i >> 1) * 2.0 - 1.0;
        const float4 a = source.GatherRed(g_point, (p + o * 1.5) / g_size);
        const float4 b = source.GatherRed(g_point, (p + o * 4.0) / g_size);
        const float4 c = source.GatherRed(g_point, (p + float2(i < 2 ? o.x : 0.0, i < 2 ? 0.0 : o.y) * 5.0) / g_size);
        const float4 m = max(a, max(b, c));
        front = max(front, max(max(m.x, m.y), max(m.z, m.w)));
    }
    return front > max(g_near, depth * NEARER + g_edge);
}

// Catmull-Rom in five fetches, kept within the colours around it.
float3 sharp(Texture2D<float4> source, float2 p)
{
    const float2 c = floor(p - 0.5) + 0.5;
    const float2 f = p - c;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 mid = (c + w2 / w12) / g_size;
    const float2 low = (c - 1.0) / g_size;
    const float2 high = (c + 2.0) / g_size;

    const float3 center = source.SampleLevel(g_linear, mid, 0).rgb;
    const float3 l = source.SampleLevel(g_linear, float2(low.x, mid.y), 0).rgb;
    const float3 r = source.SampleLevel(g_linear, float2(high.x, mid.y), 0).rgb;
    const float3 t = source.SampleLevel(g_linear, float2(mid.x, low.y), 0).rgb;
    const float3 b = source.SampleLevel(g_linear, float2(mid.x, high.y), 0).rgb;
    const float wc = w12.x * w12.y;
    const float wl = w0.x * w12.y;
    const float wr = w3.x * w12.y;
    const float wt = w12.x * w0.y;
    const float wb = w12.x * w3.y;
    const float3 sum = (center * wc + l * wl + r * wr + t * wt + b * wb) / (wc + wl + wr + wt + wb);
    return clamp(sum, min(center, min(min(l, r), min(t, b))), max(center, max(max(l, r), max(t, b))));
}

static const int2 SIDES[8] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1) };
static const int MARGIN = 3;       // cells
static const float OUTLINE = 3.0;     // that of a wall counts more than what is on it
static const float LINE_NOISE = 0.0002;
static const float LINE_SLACK = 4.0; // a wire in front of the sky still counts as the same background
static const float SIDE = 1.5;     // depths this close are the same background, however rough

float side_length(int side, int steps) { return steps * (side < 4 ? 1.0 : 1.4142); }

// Depth in a cell of the made eye, -1 = nothing landed there.
float known_depth(int2 k)
{
    const uint a = g_seed_drawn[k];
    const uint b = g_seed_last[k];
    if (a == 0 && b == 0)
        return -1.0;
    return a != 0 ? asfloat(a) : f16tof32(b >> 16);
}

// Colour of background at about this depth at p, from whichever picture shows it.
bool known_color(float2 p, float depth, float slack, out float3 color)
{
    color = 0.0;
    if (!inside(p))
        return false;
    const float d = known_depth(int2(p) / CELL);
    if (d < 0.0 || max(d, depth) > min(d, depth) * SIDE + slack)
        return false;
    float3 at;
    if (project(g_to_drawn, p, d, at) && inside(at.xy) && max(at.z, g_depth.Load(int3(texel(at.xy), 0))) <= at.z * SIDE + g_edge)
    {
        color = g_color.SampleLevel(g_linear, at.xy / g_size, 0).rgb;
        return true;
    }
    if (project(g_to_last, p, d, at) && inside(at.xy) && g_last_depth.Load(int3(texel(at.xy), 0)) <= at.z * SIDE + g_edge)
    {
        color = g_last_color.SampleLevel(g_linear, at.xy / g_size, 0).rgb;
        return true;
    }
    return false;
}

static const int GROUP = 8;
static const int CACHE = GROUP / CELL + 2;
groupshared uint gs_drawn[CACHE * CACHE];
groupshared uint gs_last[CACHE * CACHE];
groupshared uint gs_near; // a hand or weapon in the own picture is around here
groupshared uint gs_hole; // cells around here neither picture has
groupshared float3 gs_lines[GROUP * GROUP];

static const float LINE_STEP = 9.0; // px between the samples find_lines looks at
static const uint LINE_HOLE = 12;    // cells: gaps between leaves are not worth it
static const int LINE_SIDE = 16;     // samples across

float3 line_sample(Texture2D<float4> color, Texture2D<float> depth, float2 at)
{
    float front = 0.0;
    float back = 1e30;
    [unroll] for (int n = 0; n < 8; ++n)
    {
        const float4 m = depth.GatherRed(g_point, (at + float2(SIDES[n]) * (n < 4 ? 9.0 : 6.5)) / g_size);
        front = max(front, max(max(m.x, m.y), max(m.z, m.w)));
        back = min(back, min(min(m.x, m.y), min(m.z, m.w)));
    }
    if (front > g_near)
        return 0.0; // the outline of a hand or weapon is not a line in the background
    // Over 12 px: a smaller one follows the steps a slanted line is drawn with. Round: a square one leans towards its sides.
    const float2 corner = floor(at + 0.5);
    float2 g = 0.0;
    [unroll] for (int i = 0; i < 36; ++i)
    {
        const float2 o = float2(i % 6, i / 6) * 2.0 - 5.0;
        g += o * exp(-dot(o, o) / 8.0) * dot(color.SampleLevel(g_linear, (corner + o) / g_size, 0).rgb, float3(0.3, 0.6, 0.1));
    }
    g *= 0.2;
    return float3(g.x * g.x, g.y * g.y, g.x * g.y) * dot(g, g) // clear lines count more than clouds
        * (front > back * SIDE + g_edge * LINE_SLACK ? OUTLINE : 1.0);
}

// The direction lines in the background have around here: the products of its gradient, one thread's share of the samples.
float3 find_lines(float2 center, uint index)
{
    float3 sum = 0.0;
    [loop] for (uint i = index; i < uint(LINE_SIDE * LINE_SIDE); i += GROUP * GROUP)
    {
        // On a grid that stays where it is, so that neighbouring groups see almost the same.
        const float2 grid = floor(center / LINE_STEP) + float2(i % LINE_SIDE, i / LINE_SIDE) - (LINE_SIDE / 2 - 1);
        const float2 p = (grid + 0.5) * LINE_STEP;
        const float2 off = (p - center) / (LINE_STEP * LINE_SIDE * 0.5);
        float weight = saturate(1.0 - dot(off, off));
        weight *= weight;
        if (weight <= 0.0 || !inside(p))
            continue;
        const float d = known_depth(int2(p) / CELL);
        if (d < 0.0 || d > g_near)
            continue;
        float3 at;
        if (project(g_to_drawn, p, d, at) && inside(at.xy) && g_depth.Load(int3(texel(at.xy), 0)) <= at.z * SIDE + g_edge)
            sum += weight * line_sample(g_color, g_depth, at.xy);
        else if (g_has_last != 0 && project(g_to_last, p, d, at) && inside(at.xy) && g_last_depth.Load(int3(texel(at.xy), 0)) <= at.z * SIDE + g_edge)
            sum += weight * line_sample(g_last_color, g_last_depth, at.xy);
    }
    return sum;
}

// Goes on with the lines on both sides of a hole. Returns how much there is to go on with.
bool same_side(float a, float b, float slack) { return max(a, b) <= min(a, b) * SIDE + slack; }

float along_lines(float2 p, float depth, float closest_px, out float3 color)
{
    color = 0.0;
    if (gs_hole < LINE_HOLE)
        return 0.0;
    float3 t = 0.0;
    [loop] for (uint i = 0; i < uint(GROUP * GROUP); ++i)
        t += gs_lines[i];
    const float spread = sqrt((t.x - t.y) * (t.x - t.y) + 4.0 * t.z * t.z);
    const float clear = spread / (t.x + t.y + LINE_NOISE);
    if (clear < 0.4)
        return 0.0;
    const float angle = 0.5 * atan2(2.0 * t.z, t.x - t.y); // of the gradient
    const float2 along = float2(-sin(angle), cos(angle));
    const float2 step = along * CELL / max(abs(along.x), abs(along.y));

    const float slack = g_edge * LINE_SLACK;
    float weight = 0.0;
    float first_depth = -1.0;
    int first_steps = 0;
    [unroll] for (int side = -1; side <= 1; side += 2)
    {
        [loop] for (int s = 1; s <= HOLE_REACH; ++s)
        {
            const float2 q = p + step * float(side * s);
            const float2 further = q + step * float(side * MARGIN);
            if (!inside(further))
                break;
            const float d = known_depth(int2(q) / CELL);
            const float e = known_depth(int2(further) / CELL);
            if (d < 0.0 || e < 0.0)
                continue;
            if (max(d, e) > g_near)
                break; // a hand or weapon, the background goes on behind it
            // Something else than on the closest side only if it is not much farther away.
            if (max(d, e) > min(d, e) * SIDE + slack ||
                (!same_side(e, depth, slack) && length(further - p) > closest_px * 1.5))
                break;
            float3 c;
            if (known_color(2.0 * further - p, e, slack, c) || known_color(further, e, slack, c))
            {
                const float w = 1.0 / float((s + MARGIN) * (s + MARGIN));
                if (first_depth >= 0.0 && !same_side(e, first_depth, slack))
                {
                    if (s >= first_steps)
                        break;
                    color = 0.0;
                    weight = 0.0;
                }
                color += c * w;
                weight += w;
                first_depth = e;
                first_steps = s;
            }
            break;
        }
    }
    if (weight <= 0.0)
        return 0.0;
    color /= weight;
    return smoothstep(0.4, 0.7, clear);
}

[numthreads(GROUP, GROUP, 1)]
void Warp(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 in_group : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    const int2 cells = int2(g_size + CELL - 1) / CELL;
    if (index == 0)
    {
        gs_near = 0;
        gs_hole = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (index < uint(CACHE * CACHE))
    {
        const int2 k = clamp(int2(group.xy) * GROUP / CELL - 1 + int2(index % CACHE, index / CACHE), int2(0, 0), cells - 1);
        gs_drawn[index] = g_seed_drawn[k];
        const uint seed = g_seed_last[k];
        gs_last[index] = seed;
        if (f16tof32(seed >> 16) > g_near)
            InterlockedOr(gs_near, 1);
        if (seed == 0 && gs_drawn[index] == 0)
            InterlockedAdd(gs_hole, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    gs_lines[index] = gs_hole >= LINE_HOLE ? find_lines(float2(group.xy * GROUP + GROUP / 2), index) : 0.0;
    GroupMemoryBarrierWithGroupSync();

    if (any(float2(id.xy) >= g_size))
        return;

    const float2 p = float2(id.xy) + 0.5;
    const int2 own_cell = int2(in_group.xy) / CELL + 1;

    // The rough depths around: the nearest one first, then this cell's, then the farthest.
    uint3 drawn = uint3(0, gs_drawn[own_cell.y * CACHE + own_cell.x], 0xffffffff);
    uint3 last = uint3(0, gs_last[own_cell.y * CACHE + own_cell.x], 0xffffffff);
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const int k = (own_cell.y + i / 3 - 1) * CACHE + own_cell.x + i % 3 - 1;
        const uint a = gs_drawn[k];
        const uint b = gs_last[k];
        drawn.x = max(drawn.x, a);
        last.x = max(last.x, b);
        if (a != 0) drawn.z = min(drawn.z, a);
        if (b != 0) last.z = min(last.z, b);
    }

    Found now = trace_drawn(p, asfloat(drawn.x));
    if (now.miss > EXACT && drawn.x != 0 && !same_depth(asfloat(drawn.x), asfloat(drawn.z)))
    {
        const Found other = trace_drawn(p, asfloat(drawn.z));
        if (other.miss < now.miss)
            now = other;
    }

    Found then = (Found)0;
    then.miss = NOTHING;
    float2 torn_at = 0.0;
    float torn_depth = 0.0;
    float torn_miss = TORN;
    const bool steps = last.x != 0 && !same_depth(f16tof32(last.x >> 16), f16tof32(last.z >> 16));
    [loop] for (int t = 0; t < 3 && !fits(then); ++t)
    {
        if (t > 0 && !steps)
            break;
        const uint seed = t == 0 ? last.x : (t == 1 ? last.y : last.z);
        if (t == 1 && (seed == last.x || seed == last.z))
            continue;
        const Found other = trace_last(p, seed, own_cell);
        if (other.torn_miss < torn_miss)
        {
            torn_at = other.torn_at;
            torn_depth = other.torn_depth;
            torn_miss = other.torn_miss;
        }
        if (other.miss < then.miss && !(other.moves && seen_through(p, other.depth, 1.5)))
            then = other;
    }
    if (then.miss <= ROUGH && !then.moves && seen_through(p, then.depth, 4.0))
        then.miss = NOTHING;

    bool has_now = now.miss <= EXACT;
    bool has_then = fits(then);

    // The own picture still has the halo of a thing that has moved on since.
    bool halo = false;
    const float around = max(asfloat(drawn.x), f16tof32(last.x >> 16));
    if (has_then && then.source_depth <= g_near)
    {
        halo = around <= then.depth * NEARER + g_edge && beside_near_thing(g_last_depth, then.at, then.source_depth);
        if (halo && !has_now)
            has_then = false;
    }

    // So does the drawn eye, of a thing that is somewhere else for this one.
    if (has_now && !has_then && now.source_depth <= g_near && around <= now.depth * NEARER + g_edge &&
        beside_near_thing(g_depth, now.at, now.source_depth))
    {
        has_now = false;
        halo = true;
    }

    bool near_here = (has_now && now.source_depth > g_near) || (has_then && then.source_depth > g_near);
    if (!near_here && torn_depth == 0.0 && gs_near != 0)
    {
        // The middle of a wider gap: start from the closest near cell.
        float closest = 1e30;
        uint seed = 0;
        [loop] for (int c = 0; c < CACHE * CACHE; ++c)
        {
            const float2 to = (float2(c % CACHE, c / CACHE) - 0.5) * CELL - float2(in_group.xy) - 0.5;
            const float r2 = dot(to, to);
            if (r2 < closest && f16tof32(gs_last[c] >> 16) > g_near)
            {
                closest = r2;
                seed = gs_last[c];
            }
        }
        const Found other = trace_last(p, seed, own_cell);
        if (other.torn_miss < torn_miss)
        {
            torn_at = other.torn_at;
            torn_depth = other.torn_depth;
        }
    }
    if (!near_here && torn_depth > 0.0 && !seen_through(p, torn_depth, 1.5))
    {
        write(id.xy, show(g_last_color.SampleLevel(g_linear, torn_at / g_size, 0).rgb, float3(0.0, 0.0, 1.0)), torn_depth);
        return;
    }

    if (has_now && has_then)
    {
        bool take_now;
        if (same_depth(now.depth, then.depth))
        {
            // What moves is where the drawn eye shows it; its place in the own picture is a prediction. But along an outline
            // the colour is mixed with what is behind, and seen at a steep angle there is little of it.
            const bool now_outline = is_outline(g_depth, now.at, now.source_depth);
            const bool then_outline = is_outline(g_last_depth, then.at, then.source_depth);
            take_now = halo || (then.moves ? !(now.steep || (now_outline && !then_outline)) : (then_outline && !now_outline));
        }
        else
            take_now = now.depth > then.depth; // else only this eye sees it: seen_through did not drop it
        write(id.xy, take_now ? show(sharp(g_color, now.at), float3(1.0, 0.0, 0.0)) : show(sharp(g_last_color, then.at), float3(0.0, 1.0, 0.0)),
            take_now ? now.depth : then.depth);
        return;
    }
    if (has_now)
    {
        write(id.xy, show(sharp(g_color, now.at), float3(1.0, 0.5, 0.0)), now.depth);
        return;
    }
    if (has_then)
    {
        write(id.xy, show(sharp(g_last_color, then.at), float3(0.0, 1.0, 1.0)), then.depth);
        return;
    }
    const bool rough_now = now.miss <= ROUGH;
    const bool rough_then = then.miss <= ROUGH;
    if (!halo && (rough_now || rough_then))
    {
        const bool take = rough_now && (!rough_then || now.depth >= then.depth);
        write(id.xy, take ? show(g_color.SampleLevel(g_linear, now.at / g_size, 0).rgb, float3(1.0, 1.0, 0.0))
                          : show(g_last_color.SampleLevel(g_linear, then.at / g_size, 0).rgb, float3(1.0, 1.0, 0.0)),
            take ? now.depth : then.depth);
        return;
    }

    // Neither picture has it: go on with the background beside it. The closest side decides which one, others help
    // if they are about as far away. Hands and weapons only if there is nothing else.
    const int2 cell = int2(id.xy) / CELL;
    float side_depth[8];
    int side_steps[8];
    int closest = -1;
    [loop] for (int n = 0; n < 8; ++n)
    {
        side_depth[n] = 1e30;
        side_steps[n] = 0;
        [loop] for (int s = 1; s <= HOLE_REACH; ++s)
        {
            const int2 k = cell + SIDES[n] * s;
            const int2 further = k + SIDES[n] * MARGIN;
            if (any(further < 0) || any(further >= cells))
                break;
            const float d = known_depth(k);
            const float e = known_depth(further);
            if (d < 0.0 || e < 0.0 || max(d, e) > min(d, e) * SIDE + g_edge) // not past the edge and its halo yet
                continue;
            side_depth[n] = max(d, e);
            side_steps[n] = s + MARGIN;
            const bool nearer_thing = closest >= 0 && side_depth[n] > g_near && side_depth[closest] <= g_near;
            const bool behind = closest >= 0 && side_depth[n] <= g_near && side_depth[closest] > g_near;
            if (closest < 0 || behind || (!nearer_thing && side_length(n, side_steps[n]) < side_length(closest, side_steps[closest])))
                closest = n;
            break;
        }
    }

    if (closest < 0) // nothing around either
    {
        write(id.xy, show(g_color.SampleLevel(g_linear, p / g_size, 0).rgb, float3(1.0, 0.0, 1.0)), 0.0);
        return;
    }

    float3 color = 0.0;
    float weight = 0.0;
    [loop] for (int m = 0; m < 8; ++m)
    {
        if (side_steps[m] == 0 || max(side_depth[m], side_depth[closest]) > min(side_depth[m], side_depth[closest]) * SIDE + g_edge)
            continue;
        // Mirrored there, which keeps its texture; a repeated edge would show as streaks.
        const float2 edge = p + float2(SIDES[m] * side_steps[m] * CELL);
        const float2 mirrored = 2.0 * edge - p;
        float3 c;
        if (!known_color(mirrored, side_depth[m], g_edge, c) && !known_color(edge, side_depth[m], g_edge, c))
            continue;
        const float far = side_length(m, side_steps[m]);
        const float w = 1.0 / (far * far * far * far);
        color += c * w;
        weight += w;
    }
    color = weight > 0.0 ? color / weight : g_color.SampleLevel(g_linear, p / g_size, 0).rgb;
    if (side_depth[closest] <= g_near)
    {
        float3 lines;
        const float clear = along_lines(p, side_depth[closest], side_length(closest, side_steps[closest]) * CELL, lines);
        color = lerp(color, lines, clear);
    }
    write(id.xy, show(color, float3(1.0, 0.0, 1.0)), side_depth[closest]);
}
