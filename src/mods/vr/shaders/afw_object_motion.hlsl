// AFW object motion: completes the motion vectors of hands and weapons.
//
// With the ghosting fix a motion vector has to span two frames, the time between two images of the same eye. Unreal
// only knows where an object was one frame ago, so its vectors have two frames of camera motion but one of object
// motion. The plugin (CorrectMotionVectors, FixUEObjectMotion) adds the missing half from the previous frame, which is
// the other eye's. Two things are left wrong:
//  - What only this eye sees of a weapon is not in that frame. The plugin leaves such pixels as they are, half done, or
//    takes the motion of something else.
//  - A surface the game writes no velocity for, such as a scope's lens, counts as standing still in the world.
// To the frame warp and to DLSS those parts then move away from the rest of the weapon: they were drawn twice, or torn.
//
// Here everything near is done again. What the other eye did not see gets the motion of the frame before from the part of
// the weapon next to it that it did see, and the second kind the whole motion of what surrounds it. Doubling the one
// frame Unreal knows is not enough: with a quick turn two frames in a row differ by a hundred pixels.
//
// All motions are in metres, in the view space of this eye's previous frame.

cbuffer Params : register(b0)
{
    float2 g_mv_size;       // motion vector texture, px
    float2 g_in_size;       // rendered part of the depth and velocity textures, px
    float2 g_jitter;        // a point at p in the unjittered image was rendered at p + jitter, input px
    float2 g_mv_to_uv;
    row_major float4x4 g_clip_to_prev_view; // clip space of this frame -> view space of this eye's previous frame
    row_major float4x4 g_prev_view_to_clip;
    row_major float4x4 g_prev_clip_to_view;
    row_major float4x4 g_prev_view_to_other;  // -> clip space of the frame in between, the other eye's
    row_major float4x4 g_other_to_prev_view;  // clip space its velocities point to -> here
    float2 g_other_size;
    float2 g_other_jitter;
    float  g_near_plane;
    float3 g_padding;
    // For HistoryMotion, which looks at the other eye's previous frame: its clip space -> the space above, that space ->
    // clip space of this frame, and the space its own tiles are in -> this one, directions only.
    row_major float4x4 g_history_to_prev_view;
    row_major float4x4 g_prev_view_to_clip_now;
    row_major float4x4 g_history_turn;
    row_major float4x4 g_other_now_to_prev_view; // clip space of the frame in between -> here
#ifdef AFW_BUFFERS
    uint2 g_texture_size;
    uint  g_depth_pitch;    // bytes in a row
    uint  g_velocity_pitch;
    uint2 g_tile_count;
    uint  g_tile_pitch;
    uint  g_padding2;
#endif
};

#ifdef AFW_BUFFERS // afw_early_velocity.hlsl
ByteAddressBuffer   g_depth          : register(t0);
ByteAddressBuffer   g_velocity       : register(t1);
ByteAddressBuffer   g_other_depth    : register(t2);
ByteAddressBuffer   g_other_velocity : register(t3);
ByteAddressBuffer   g_moving_tiles   : register(t4); // from MotionTiles: last, before, still
ByteAddressBuffer   g_spread_tiles   : register(t5); // from SpreadTiles: its g_out0 to g_out3
RWByteAddressBuffer g_out            : register(u0);

uint2 velocity_bytes(ByteAddressBuffer from, int2 k) { return from.Load2(k.y * g_velocity_pitch + k.x * 8); }

float4 from_bytes(uint2 v)
{
    return float4(v.x & 0xFFFF, v.x >> 16, v.y & 0xFFFF, v.y >> 16) / 65535.0;
}

float4 tile_at(ByteAddressBuffer from, uint layer, int2 k)
{
    // Always read: with a branch here the reads of SpreadTiles wait for one another.
    const int2 inside = clamp(k, int2(0, 0), int2(g_tile_count) - 1);
    const uint2 v = from.Load2((layer * g_tile_count.y + inside.y) * g_tile_pitch + inside.x * 8);
    return f16tof32(uint4(v.x & 0xFFFF, v.x >> 16, v.y & 0xFFFF, v.y >> 16)) * (all(inside == k) ? 1.0 : 0.0);
}

void write_tile(uint layer, uint2 k, float4 value)
{
    if (any(k >= g_tile_count))
        return;
    const uint4 v = f32tof16(value);
    g_out.Store2((layer * g_tile_count.y + k.y) * g_tile_pitch + k.x * 8, uint2(v.x | v.y << 16, v.z | v.w << 16));
}

float  depth_at(int2 k)          { return asfloat(g_depth.Load(k.y * g_depth_pitch + k.x * 4)); }
float  other_depth_at(int2 k)    { return asfloat(g_other_depth.Load(k.y * g_depth_pitch + k.x * 4)); }
float4 velocity_at(int2 k)       { return from_bytes(velocity_bytes(g_velocity, k)); }
float4 other_velocity_at(int2 k) { return from_bytes(velocity_bytes(g_other_velocity, k)); }
float4 tile_last(int2 k)         { return tile_at(g_moving_tiles, 0, k); }
float4 tile_before(int2 k)       { return tile_at(g_moving_tiles, 1, k); }
float4 tile_still(int2 k)        { return tile_at(g_moving_tiles, 2, k); }
float4 spread_before(int2 k)     { return tile_at(g_spread_tiles, 0, k); }
float4 spread_turn(int2 k)       { return tile_at(g_spread_tiles, 2, k); }
#define WRITE_TILE(n, k, value) write_tile(n, k, value)
#else
Texture2D<float>    g_depth          : register(t0);
Texture2D<float4>   g_velocity       : register(t1); // Unreal's encoded velocity
Texture2D<float>    g_other_depth    : register(t2); // the frame in between
Texture2D<float4>   g_other_velocity : register(t3);
Texture2D<float4>   g_tile_last      : register(t4); // from MotionTiles
Texture2D<float4>   g_tile_before    : register(t5);
Texture2D<float4>   g_tile_still     : register(t6);
Texture2D<float4>   g_spread_before  : register(t7); // from SpreadTiles
Texture2D<float4>   g_spread_turn    : register(t8);
Texture2D<float4>   g_still_motion   : register(t9);
Texture2D<float4>   g_still_turn     : register(t10);
Texture2D<float4>   g_history_last   : register(t11); // MotionTiles of the frame before
Texture2D<float4>   g_history_still  : register(t12);
RWTexture2D<float2> g_mv             : register(u0);
RWTexture2D<float4> g_out0           : register(u0, space1);
RWTexture2D<float4> g_out1           : register(u1, space1);
RWTexture2D<float4> g_out2           : register(u2, space1);
RWTexture2D<float4> g_out3           : register(u3, space1);

float  depth_at(int2 k)          { return g_depth.Load(int3(k, 0)); }
float  other_depth_at(int2 k)    { return g_other_depth.Load(int3(k, 0)); }
float4 velocity_at(int2 k)       { return g_velocity.Load(int3(k, 0)); }
float4 other_velocity_at(int2 k) { return g_other_velocity.Load(int3(k, 0)); }
float4 tile_last(int2 k)         { return g_tile_last.Load(int3(k, 0)); }
float4 tile_before(int2 k)       { return g_tile_before.Load(int3(k, 0)); }
float4 tile_still(int2 k)        { return g_tile_still.Load(int3(k, 0)); }
float4 spread_before(int2 k)     { return g_spread_before.Load(int3(k, 0)); }
float4 spread_turn(int2 k)       { return g_spread_turn.Load(int3(k, 0)); }
#define WRITE_TILE(n, k, value) g_out##n[k] = value
#endif

static const int TILE = 8;          // input px
static const float REACH = 1.5;     // metres, held things
static const float SAME_DEPTH = 0.03;
static const int DIRECTIONS = 16;
static const int AT_ONCE = 8;       // directions followed together: one by one, the pass mostly waits for its own reads
static const int ENCLOSED = 10;     // of the directions
static const float WALK = 0.01;     // metres in a frame
static const float CLEAR = 0.002;   // motion in a frame, of the distance: 3 px or so

int2 clamp_texel(int2 k)
{
    return clamp(k, int2(0, 0), int2(g_in_size) - 1);
}

float2 to_ndc(float2 uv)
{
    return float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
}

float2 to_uv(float4 clip)
{
    return float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
}

float distance_of(float depth)
{
    return g_near_plane / max(depth, 1e-9);
}

float3 unproject(float4x4 to_view, float2 uv, float depth)
{
    const float4 p = mul(to_view, float4(to_ndc(uv), depth, 1.0));
    return p.xyz / p.w;
}

// Offset to the place Unreal saw it at, uv, and the depth there. False = the game wrote no velocity.
bool decode(float4 encoded, float depth, out float2 offset, out float depth_then)
{
    const float2 v = (encoded.xy - 32767.0 / 65535.0) / (0.499 * 0.5);
    offset = v * abs(v) * 0.5 * float2(-0.5, 0.5);
    const uint high = uint(round(encoded.z * 65535.0));
    const uint low = uint(round(encoded.w * 65535.0)) & 0xFFFE;
    depth_then = depth - asfloat((high << 16) | low);
    return encoded.x > 0.0 && depth_then > 0.0;
}

// How the surface moved by itself in the last frame.
bool last_motion(int2 k, float depth, out float2 offset, out float3 last, out float3 position)
{
    float depth_then;
    last = 0.0;
    position = 0.0;
    if (!decode(velocity_at(k), depth, offset, depth_then))
        return false;

    const float2 uv = (float2(k) + 0.5 - g_jitter) / g_in_size;
    position = unproject(g_prev_clip_to_view, uv + offset, depth_then);
    last = position - unproject(g_clip_to_prev_view, uv, depth);
    return true;
}

// And in the one before, if the other eye saw the surface then: position is where it was in that frame.
bool motion_before(float3 position, out float3 before)
{
    before = 0.0;
    const float4 clip = mul(g_prev_view_to_other, float4(position, 1.0));
    if (g_other_size.x == 0.0 || clip.w <= 0.0)
        return false;

    const float2 uv = to_uv(clip);
    if (any(uv < 0.0) || any(uv >= 1.0))
        return false;

    const float expected = clip.z / clip.w;
    const int2 center = int2(floor(uv * g_other_size + g_other_jitter));
    float best = SAME_DEPTH * expected;
    float depth = 0.0;
    int2 texel = center;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const int2 k = clamp(center + int2(i % 3, i / 3) - 1, int2(0, 0), int2(g_other_size) - 1);
        const float d = other_depth_at(k);
        const float off = abs(d - expected);
        if (off < best)
        {
            best = off;
            depth = d;
            texel = k;
        }
    }

    float2 offset;
    float depth_then;
    if (depth == 0.0 || !decode(other_velocity_at(texel), depth, offset, depth_then))
        return false;

    // Measured at that pixel: on a surface seen almost edge-on it is a few millimetres away from this one.
    const float2 its_uv = (float2(texel) + 0.5 - g_other_jitter) / g_other_size;
    before = unproject(g_other_to_prev_view, its_uv + offset, depth_then) - unproject(g_other_now_to_prev_view, its_uv, depth);
    return true;
}

// Tiles of the input. g_out0: mean motion in the last frame and distance of near things (0 = none), g_out1: motion in
// the frame before, and whether it is known, g_out2: distance of near things without a velocity (0 = none), and whether
// there is anything near in or beside the tile.
[numthreads(8, 8, 1)]
void MotionTiles(uint3 id : SV_DispatchThreadID)
{
    float4 last_sum = 0.0;
    float4 before_sum = 0.0;
    float2 still = 0.0;
    float weight = 0.0;
    float any_near = 0.0;

    [loop] for (int i = 0; i < (TILE + 4) * (TILE + 4); ++i)
    {
        const int2 o = int2(i % (TILE + 4), i / (TILE + 4)) - 2;
        const int2 k = int2(id.xy) * TILE + o;
        if (any(k < 0) || any(k >= int2(g_in_size)))
            continue;

        const float depth = depth_at(k);
        const float distance = distance_of(depth);
        if (distance > REACH)
            continue;

        any_near = 1.0;
        if (any(o < 0) || any(o >= TILE))
            continue;

        float2 offset;
        float3 last;
        float3 position;
        if (last_motion(k, depth, offset, last, position))
        {
            last_sum += float4(last, distance);
            weight += 1.0;

            float3 before;
            if (((o.x | o.y) & 1) == 0 && motion_before(position, before)) // a quarter of them will do
                before_sum += float4(before, 1.0);
        }
        else
        {
            still += float2(distance, 1.0);
        }
    }

    WRITE_TILE(0, id.xy, last_sum / max(weight, 1.0));
    WRITE_TILE(1, id.xy, float4(before_sum.xyz / max(before_sum.w, 1.0), before_sum.w > 0.0 ? 1.0 : 0.0));
    WRITE_TILE(2, id.xy, float4(still.x / max(still.y, 1.0), any_near, 0.0, 0.0));
}

// The motion of a rigid body, moved + cross(turn, position), from the motion at a few places of it.
struct Rigid
{
    float3 position;
    float3 motion;
    float3 cross_sum;
    float  weight;
    float3 square; // xx yy zz
    float3 mixed;  // xy xz yz
};

void add(inout Rigid r, float3 position, float3 motion, float weight)
{
    r.position += position * weight;
    r.motion += motion * weight;
    r.cross_sum += cross(position, motion) * weight;
    r.square += position * position * weight;
    r.mixed += position.xxy * position.yzz * weight;
    r.weight += weight;
}

void solve(Rigid r, float apart, out float3 moved, out float3 turn)
{
    const float3 position = r.position / r.weight;
    const float3 motion = r.motion / r.weight;
    const float3 right = r.cross_sum / r.weight - cross(position, motion);
    const float3 square = r.square / r.weight - position * position;
    const float3 mixed = r.mixed / r.weight - position.xxy * position.yzz;

    // Places closer together than that say nothing about a turn.
    const float3 diagonal = square.yxx + square.zzy + apart * apart;
    const float3 row0 = float3(diagonal.x, -mixed.x, -mixed.y);
    const float3 row1 = float3(-mixed.x, diagonal.y, -mixed.z);
    const float3 row2 = float3(-mixed.y, -mixed.z, diagonal.z);
    const float3 c0 = cross(row1, row2);
    const float3 c1 = cross(row2, row0);
    const float3 c2 = cross(row0, row1);
    turn = (c0 * right.x + c1 * right.y + c2 * right.z) / dot(row0, c0);
    moved = motion - cross(turn, position);
}

float3 tile_position(int2 k, float distance)
{
    return unproject(g_clip_to_prev_view, ((float2(k) + 0.5) * TILE - g_jitter) / g_in_size, g_near_plane / distance);
}

// g_out0, g_out2: motion in the frame before for tiles that moved, from the tiles around where it is known.
// g_out1, g_out3: whole motion for tiles with a near surface without a velocity: that of the moving thing around it.
[numthreads(8, 8, 1)]
void SpreadTiles(uint3 id : SV_DispatchThreadID)
{
    const int2 tiles = int2(ceil(g_in_size / TILE));
    const float4 last = tile_last(id.xy);
    const float4 before = tile_before(id.xy);
    const float still = tile_still(id.xy).x;

    Rigid spread = (Rigid)0;
    Rigid around = (Rigid)0;
    int hits = 0;

    if (before.w > 0.0)
        add(spread, tile_position(int2(id.xy), last.w), before.xyz, 2.0);

    if (still > 0.0 || last.w > 0.0)
    {
        [loop] for (int i = 0; i < DIRECTIONS; i += AT_ONCE)
        {
            float2 directions[AT_ONCE];
            int find_before[AT_ONCE]; // this many in each direction
            bool find_edge[AT_ONCE];
            bool going[AT_ONCE];
            int j;
            [unroll] for (j = 0; j < AT_ONCE; ++j)
            {
                sincos(6.2831853 * (i + j) / DIRECTIONS, directions[j].y, directions[j].x);
                find_before[j] = last.w > 0.0 ? 3 : 0;
                find_edge[j] = still > 0.0;
                going[j] = true;
            }

            bool any_going = true;
            [loop] for (int s = 1; s < 96 && any_going; ++s)
            {
                any_going = false;
                int2 k[AT_ONCE];
                float4 its_last[AT_ONCE];
                float4 its_before[AT_ONCE];
                float its_still[AT_ONCE];
                [unroll] for (j = 0; j < AT_ONCE; ++j)
                {
                    k[j] = int2(floor(float2(id.xy) + 0.5 + directions[j] * s));
                    its_last[j] = tile_last(k[j]); // 0 outside
                    its_before[j] = tile_before(k[j]);
                    its_still[j] = tile_still(k[j]).x;
                }
                [unroll] for (j = 0; j < AT_ONCE; ++j)
                {
                    going[j] = going[j] && all(k[j] >= 0) && all(k[j] < tiles);
                    if (!going[j])
                        continue;

                    const float3 differs = its_last[j].xyz - last.xyz;
                    // Two frames in a row take unequally long, so while the player walks the last one says too little about the one
                    // before. An arm close to the eye is much nearer where only this eye sees it, but it moves alike.
                    const bool alike = length(last.xyz) > WALK && length(differs) < 0.1 * length(last.xyz);
                    if (find_before[j] > 0 && its_before[j].w > 0.0 && (alike || abs(its_last[j].w - last.w) < 0.35 * last.w))
                    {
                        // The same thing moved alike in the last frame too.
                        const float3 apart = differs / 0.01;
                        add(spread, tile_position(k[j], its_last[j].w), its_before[j].xyz, 1.0 / (float(s) * (1.0 + dot(apart, apart))));
                        --find_before[j];
                    }

                    if (find_edge[j])
                    {
                        if (its_last[j].w > 0.0)
                        {
                            // Around it, not behind or in front of it: a wall seen past a weapon stands still.
                            if (abs(its_last[j].w - still) < 0.35 * still)
                            {
                                const bool known = its_before[j].w > 0.0;
                                add(around, tile_position(k[j], its_last[j].w), its_last[j].xyz + (known ? its_before[j].xyz : its_last[j].xyz),
                                    (known ? 1.0 : 0.02) / s);
                                ++hits;
                            }
                            find_edge[j] = false;
                        }
                        else if (its_still[j] == 0.0)
                        {
                            find_edge[j] = false;
                        }
                    }
                    going[j] = find_before[j] > 0 || find_edge[j];
                    any_going = any_going || going[j];
                }
            }
        }
    }

    float3 moved = 0.0;
    float3 turn = 0.0;
    if (spread.weight > 0.0)
        solve(spread, 0.01, moved, turn);
    WRITE_TILE(0, id.xy, float4(moved, spread.weight > 0.0 ? 1.0 : 0.0));
    WRITE_TILE(2, id.xy, float4(turn, 0.0));

    moved = 0.0;
    turn = 0.0;
    if (hits >= ENCLOSED)
        solve(around, 0.01, moved, turn);
    WRITE_TILE(1, id.xy, float4(moved, hits >= ENCLOSED ? 1.0 : 0.0));
    WRITE_TILE(3, id.xy, float4(turn, 0.0));
}

// Motion since this eye's previous frame of a surface the game wrote a velocity for. now = where it is.
bool whole_motion(int2 k, float depth, float3 now, out float3 moved)
{
    float2 offset;
    float3 last;
    float3 position;
    moved = 0.0;
    if (!last_motion(k, depth, offset, last, position))
        return false;

    float3 before;
    if (!motion_before(position, before))
    {
        const float4 spread = spread_before(k / TILE);
        before = spread.w > 0.0 ? spread.xyz + cross(spread_turn(k / TILE).xyz, now) : last;
    }
    moved = last + before;
    return true;
}

#ifndef AFW_BUFFERS
[numthreads(8, 8, 1)]
void FixMotion(uint3 id : SV_DispatchThreadID)
{
    if (any(float2(id.xy) >= g_mv_size))
        return;

    const float2 uv = (float2(id.xy) + 0.5) / g_mv_size;
    const int2 center = clamp_texel(int2(floor(uv * g_in_size + g_jitter)));
    if (tile_still(center / TILE).y == 0.0)
        return;

    // The game gives every pixel the motion of the nearest surface around it.
    float depth = 0.0;
    int2 nearest = center;
    [unroll] for (int i = 0; i < 9; ++i)
    {
        const int2 k = clamp_texel(center + int2(i % 3, i / 3) - 1);
        const float d = depth_at(k);
        if (d > depth)
        {
            depth = d;
            nearest = k;
        }
    }
    if (distance_of(depth) > REACH)
        return;

    const float3 still = unproject(g_clip_to_prev_view, uv, depth);
    float3 moved = 0.0;
    if (velocity_at(nearest).x > 0.0)
    {
        // Whatever the plugin made of it is replaced: on surfaces the other eye saw almost edge-on it is off by hundreds
        // of pixels in every other pixel, which DLSS turns into bright dots.
        if (!whole_motion(nearest, depth, still, moved))
            return;
    }
    else
    {
        const float4 around = g_still_motion.Load(int3(nearest / TILE, 0));
        // Else it is the world and stands still. The plugin gives it the motion of a hand that covered it for the other eye.
        if (around.w != 0.0)
            moved = around.xyz + cross(g_still_turn.Load(int3(nearest / TILE, 0)).xyz, still);
    }

    const float4 then = mul(g_prev_view_to_clip, float4(still + moved, 1.0));
    if (then.w <= 0.0)
        return;

    g_mv[id.xy] = (to_uv(then) - uv) / g_mv_to_uv;
}

// For the gap fill: how near things in the other eye's previous frame moved since. Tiles of that image.
// Position now = position - (g_out0 + cross(g_out1, position)); g_out0.w = known, 2 = and in the
// frame before it moved clearly past something in the same tile that has no velocity, so motion vectors tell them apart.
// g_still_motion is that of the other eye's previous frame here.
[numthreads(8, 8, 1)]
void HistoryMotion(uint3 id : SV_DispatchThreadID)
{
    g_out0[id.xy] = 0.0;
    g_out1[id.xy] = 0.0;

    const int2 tiles = int2(ceil(g_other_size / TILE));
    if (any(int2(id.xy) >= tiles))
        return;

    // How far away the thing in this tile is and how it moved until then. Along an outline: in the tiles beside it.
    float distance = 0.0;
    float3 guess = 0.0;
    bool stands = false;
    bool mixed = false;
    [unroll] for (int n = 0; n < 9; ++n)
    {
        const int i = (n + 4) % 9;
        const int2 k = clamp(int2(id.xy) + int2(i % 3, i / 3) - 1, int2(0, 0), tiles - 1);
        const float4 last = g_history_last.Load(int3(k, 0));
        const float still = g_history_still.Load(int3(k, 0)).x;
        if (distance == 0.0 && max(last.w, still) > 0.0)
        {
            distance = last.w > 0.0 ? last.w : still;
            guess = last.xyz;
            mixed = last.w > 0.0 && still > 0.0 && length(last.xyz) > CLEAR * last.w;
            stands = last.w == 0.0 && g_still_motion.Load(int3(k, 0)).w == 0.0;
        }
    }
    if (distance == 0.0)
        return;

    // Without a velocity it is the world, unless a moving thing surrounds it. The hand that reaches into it is just as far
    // away, and must not take it along.
    if (stands)
    {
        g_out0[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    // Where it should be in this frame, and what moves there.
    const float2 uv = ((float2(id.xy) + 0.5) * TILE - g_other_jitter) / g_other_size;
    const float3 then = unproject(g_history_to_prev_view, uv, g_near_plane / distance);
    const float4 clip = mul(g_prev_view_to_clip_now, float4(then - mul((float3x3)g_history_turn, guess), 1.0));
    if (clip.w <= 0.0)
        return;

    const float expected = distance_of(clip.z / clip.w);
    const float2 middle = (to_uv(clip) * g_in_size + g_jitter) / TILE;
    const int2 tiles_now = int2(ceil(g_in_size / TILE));
    const float3 guess_now = mul((float3x3)g_history_turn, guess);
    Rigid motion = (Rigid)0;

    [loop] for (int j = 0; j < DIRECTIONS; j += AT_ONCE)
    {
        float2 directions[AT_ONCE];
        int wanted[AT_ONCE];
        int i;
        [unroll] for (i = 0; i < AT_ONCE; ++i)
        {
            sincos(6.2831853 * (j + i) / DIRECTIONS, directions[i].y, directions[i].x);
            wanted[i] = 3;
        }

        bool going = true;
        [loop] for (int s = 0; s < 64 && going; ++s)
        {
            int2 k[AT_ONCE];
            float4 last[AT_ONCE];
            [unroll] for (i = 0; i < AT_ONCE; ++i)
            {
                k[i] = int2(floor(middle + directions[i] * s));
                last[i] = g_tile_last.Load(int3(k[i], 0)); // 0 outside
            }
            going = false;
            [unroll] for (i = 0; i < AT_ONCE; ++i)
            {
                if (wanted[i] == 0)
                    continue;
                going = true;
                if ((s == 0 && i + j != 0) || any(k[i] < 0) || any(k[i] >= tiles_now))
                    continue;

                const bool alike = length(guess_now) > WALK && length(last[i].xyz - guess_now) < 0.5 * length(guess_now); // as in SpreadTiles
                if (last[i].w > 0.0 && (alike || abs(last[i].w - expected) < 0.35 * expected))
                {
                    add(motion, tile_position(k[i], last[i].w) + last[i].xyz, last[i].xyz, 1.0 / (s + 0.5));
                    --wanted[i];
                }
            }
        }
    }

    if (motion.weight == 0.0)
        return;

    float3 moved;
    float3 turn;
    // The tiles are only millimetres apart on a weapon close to the eye.
    solve(motion, 0.002, moved, turn);
    g_out0[id.xy] = float4(moved, mixed ? 2.0 : 1.0);
    g_out1[id.xy] = float4(turn, 0.0);
}
#endif
