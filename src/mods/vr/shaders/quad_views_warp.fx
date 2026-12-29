// The frame warp for quad views: one eye is drawn a frame, and the other eye's outer and inner view are made here from
// A, that eye's own last picture, and B, the picture just drawn for the other eye, with the depth of both. See FrameWarp.hpp.
// The method is the "accepted" reconstruction of the Black Ops 3 mod (afw_warp.cpp): a coarse mesh of each source is drawn from
// the new place and says roughly where in the source each pixel comes from; every pixel then solves for the exact place itself.
#define WarpRS \
"RootFlags(DENY_HULL_SHADER_ROOT_ACCESS | DENY_DOMAIN_SHADER_ROOT_ACCESS | DENY_GEOMETRY_SHADER_ROOT_ACCESS),"\
"RootConstants(num32BitConstants = 62, b0),"\
"DescriptorTable(SRV(t0, numDescriptors = 3)),"\
"DescriptorTable(SRV(t3, numDescriptors = 2, flags = DATA_VOLATILE)),"\
"StaticSampler(s0, filter = FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU = TEXTURE_ADDRESS_CLAMP, addressV = TEXTURE_ADDRESS_CLAMP)"

struct Camera // Unreal's axes and centimetres. The place is relative to the target's.
{
    float3 place; float x0;
    float3 forward; float x1;
    float3 right; float x2;
    float3 up; float x3;
    float4 lens; // Projection: x scale, y scale, x shift, y shift.
};
cbuffer Constants : register(b0)
{
    Camera Target, A, B;
    float Mesh;  // The mesh's source: 0 A, 1 B.
    float Tint;  // Colours by where a pixel came from, to look at. Negative: without the rule for plants, to compare.
};
#define OUT_SIZE float2(Target.x0, Target.x1)   // The view being made, pixels.
#define DEPTH_SIZE float2(Target.x2, Target.x3) // The same view's depth, texels.
#define A_X A.x0
#define B_X B.x0                                 // The column of each source in the grids.
#define CELL_Y A.x1                              // Where the view begins in its column.
#define NEAR A.x2
#define CLOSEST (NEAR * 0.5)                     // A stock at the shoulder reaches past the eye: all that the game draws counts.
#define USE_A (A.x3 > 0.5)
#define FRAMES A.x3                              // How old A is.
#define INNER (B.x1 > 0.5)
#define LATER B.x2                               // How many frames after B the picture is made for: nought in the game, one when a recording is compared.
#define WALKED Target.place                     // How far the player has gone since A, without the head. (The target is at nought.)

Texture2D<float4> Pictures : register(t0);
Texture2D<float> Depths : register(t1);
Texture2D<float4> Moves : register(t2); // How things move by themselves, in a frame and over their distance; right and up. z: 1 carried along by the player, and this on top; 0.25 near by, and the player stood: nobody knows. w: 1 on the lens of a scope that shows a picture.
Texture2D<float4> SeedsA : register(t3); // Where in the source, distance from the target (negative: a stretched cell).
Texture2D<float4> SeedsB : register(t4);
SamplerState Linear : register(s0);

static const float SKY = 1.0e7, EDGE = 0.04, EDGE_CM = 2.0, STALE = 0.03, STALE_CM = 4.0, NEARER = 0.03;
static const float HAND = 90.0; // Centimetres.
static const float ARMS_LENGTH = 70.0;
static const float PLANTS = 600.0; // Up to here plants lean by where the camera is, and so stand elsewhere for each eye.
static const float GOOD = 1.5, NEAR_MISS = 6.0; // Depth texels off.

float2 column(bool a) { return float2(a ? A_X : B_X, CELL_Y); }
float distance_of(float d) { return d > 0.0 ? min(NEAR / d, SKY) : SKY; }
float distance_at(bool a, int2 p) { return distance_of(Depths.Load(int3(int2(column(a)) + clamp(p, int2(0, 0), int2(DEPTH_SIZE) - 1), 0))); }
// The game shakes its depth by part of a texel every frame, for DLSS; the finished picture stands still. How much is in the last row.
float2 jitter(bool a)
{
    uint w, h;
    Depths.GetDimensions(w, h);
    const int2 p = int2((a ? A_X : B_X) + (INNER ? 2 : 0), h - 1);
    return float2(Depths.Load(int3(p, 0)), Depths.Load(int3(p + int2(1, 0), 0)));
}
int2 texel_of(bool a, float2 uv) { return int2(floor(uv * DEPTH_SIZE + jitter(a))); }
float distance_uv(bool a, float2 uv) { return distance_at(a, texel_of(a, uv)); }

float3 ray(float3 forward, float3 right, float3 up, float4 lens, float2 uv)
{
    const float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return forward + right * ((ndc.x - lens.z) / lens.x) + up * ((ndc.y - lens.w) / lens.y);
}
// The picture on a scope's lens is new every frame, though the lens itself hardly moves.
// Nought: not on a lens. Else 4 and how far beyond the lens's middle it is along the tube (cm), as measured in that very picture: a gun that moves
// takes nothing away from it. Ten more in the middle half of the lens, where there is no tube, only the aiming mark standing before the lens.
float glass_mark(bool a, float2 uv) { return Moves.Load(int3(int2(column(a)) + clamp(texel_of(a, uv), int2(0, 0), int2(DEPTH_SIZE) - 1), 0)).w; }
float glass_at(bool a, float2 uv) { const float w = glass_mark(a, uv); return w > 10.0 ? w - 10.0 : w; }
// Is this place of the new picture on the tube's side of the step at the lens's edge? The depths reach a texel or two beyond a thing: there the tube's distance has the lens's
// colour, which would come out as dots on the inside of the tube. A lens is nearly flat, the step to the tube is a millimetre or more.
bool lens_ends(float2 uv, float here)
{
    const float2 t = 2.0 / DEPTH_SIZE;
    const float4 m = float4(glass_at(false, uv + float2(t.x, 0.0)), glass_at(false, uv - float2(t.x, 0.0)), glass_at(false, uv + float2(0.0, t.y)), glass_at(false, uv - float2(0.0, t.y)));
    return max(max(m.x, m.y), max(m.z, m.w)) - here > 0.05;
}
float3 drift_at(bool a, int2 p) { return Moves.Load(int3(int2(column(a)) + clamp(p, int2(0, 0), int2(DEPTH_SIZE) - 1), 0)).xyz; }
// xy: where in the view, z: how far.
float3 seen_from(float3 forward, float3 right, float3 up, float4 lens, float3 offset)
{
    const float z = dot(offset, forward);
    const float2 ndc = float2(dot(offset, right) * lens.x, dot(offset, up) * lens.y) / max(z, 0.001) + lens.zw;
    return float3(ndc * float2(0.5, -0.5) + 0.5, z);
}
// Does it go where the player goes? While they stand, the gun and a rail beside it look alike, and the old picture of the step that
// sets off does not say. For that one frame it is taken by how near it is. (Asking the new picture cost more and was no better.)
bool carried(float z, float3 drift) { return drift.z > 0.5 || (drift.z > 0.1 && z < ARMS_LENGTH && dot(WALKED, WALKED) > 0.000004); }
bool moves(bool a, float2 uv)
{
    const float3 drift = drift_at(a, texel_of(a, uv));
    return any(drift.xy != 0.0) || carried(distance_uv(a, uv), drift);
}
// What moves by itself has gone on moving since the old picture.
float3 place_of(bool a, float2 uv, float z, float3 drift)
{
    if (a) { return A.place + (ray(A.forward, A.right, A.up, A.lens, uv) + (A.right * drift.x + A.up * drift.y) * FRAMES) * z + (carried(z, drift) ? WALKED : 0.0); }
    const float3 place = B.place + ray(B.forward, B.right, B.up, B.lens, uv) * z;
    return LATER > 0.5 ? place + (B.right * drift.x + B.up * drift.y) * LATER * z + (carried(z, drift) ? WALKED * LATER / max(FRAMES, 1.0) : 0.0) : place;
}
float3 in_target(float3 p) { return seen_from(Target.forward, Target.right, Target.up, Target.lens, p); }

// ---- The mesh: a cell for every 2x2 depth texels ----
struct Vertex { float4 position : SV_Position; float2 uv : PLACE; float z : DISTANCE; nointerpolation float stretched : STRETCHED; };

[RootSignature(WarpRS)]
Vertex SeedVertexShader(uint id : SV_VertexID)
{
    const bool a = Mesh < 0.5;
    const uint cell = id / 6, k = id % 6, across = uint(DEPTH_SIZE.x) / 2;
    const int2 corner = int2((0x1Au >> k) & 1u, (0x34u >> k) & 1u), first = int2(cell % across, cell / across) * 2;
    Vertex v;
    v.position = float4(0.0, 0.0, -1.0, 1.0); v.uv = 0.0; v.z = 0.0; v.stretched = 0.0;
    const float4 z = float4(distance_at(a, first), distance_at(a, first + int2(2, 0)), distance_at(a, first + int2(0, 2)), distance_at(a, first + int2(2, 2)));
    const float low = min(min(z.x, z.y), min(z.z, z.w)), high = max(max(z.x, z.y), max(z.z, z.w));
    // A cell across a step in depth is drawn behind everything: a last resort that hides no real surface.
    const bool edge = high > low * (1.0 + EDGE) + EDGE_CM;
    const int2 node = min(first + corner * 2, int2(DEPTH_SIZE) - 1);
    const float3 p = place_of(a, (float2(node) + 0.5 - jitter(a)) / DEPTH_SIZE, distance_at(a, node), drift_at(a, node));
    const float3 t = in_target(p);
    if (t.z < CLOSEST) { return v; }
    v.uv = (float2(node) + 0.5 - jitter(a)) / DEPTH_SIZE;
    v.position = float4((t.xy * float2(2.0, -2.0) + float2(-1.0, 1.0)) * t.z, (edge ? 0.25 : 0.5 + 0.5 * CLOSEST / t.z) * t.z, t.z); // Nearer is larger.
    v.z = t.z; v.stretched = edge ? 1.0 : 0.0;
    return v;
}
[RootSignature(WarpRS)]
float4 SeedPixelShader(Vertex v) : SV_Target0
{
    return float4(v.uv, v.stretched > 0.5 ? -v.z : v.z, 1.0);
}

// ---- Every pixel ----
struct Found { float2 uv, mapped; float3 place; float z, off; };
Found nothing() { Found f; f.uv = 0.0; f.mapped = 0.0; f.place = 0.0; f.z = 0.0; f.off = 1.0e9; return f; }

Found look(bool a, float2 uv, float2 target)
{
    Found f = nothing();
    f.uv = uv;
    f.place = place_of(a, uv, distance_uv(a, uv), drift_at(a, texel_of(a, uv)));
    const float3 t = in_target(f.place);
    f.z = t.z;
    if (t.z > CLOSEST && all(uv >= 0.0) && all(uv <= 1.0)) { f.mapped = t.xy; f.off = length((t.xy - target) * DEPTH_SIZE); }
    return f;
}
Found solve(bool a, float2 target, float2 uv)
{
    [unroll] for (int i = 0; i < 3; ++i) { uv = saturate(uv + target - look(a, uv, target).mapped); }
    Found f = look(a, uv, target);
    // What is left to correct must stay on the same surface, or a small miss makes a thin rail wider.
    const float z0 = distance_uv(a, uv), z1 = distance_uv(a, saturate(uv + target - f.mapped));
    if (abs(z1 - z0) > min(z0, z1) * EDGE + EDGE_CM) { f.off = 1.0e9; }
    return f;
}
Found find(bool a, float2 target, float2 seed, float seed_z)
{
    Found best = solve(a, target, seed);
    // A rail one texel wide falls between the mesh's points: try the nearest neighbour too.
    const float2 texel = 1.0 / DEPTH_SIZE, step[4] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1)};
    const float own = distance_uv(a, seed);
    float2 near_uv = seed;
    float near_z = own;
    [unroll] for (int k = 0; k < 4; ++k)
    {
        const float2 uv = saturate(seed + step[k] * texel);
        const float z = distance_uv(a, uv);
        if (z < near_z) { near_z = z; near_uv = uv; }
    }
    [branch] if (seed_z < 0.0 || best.z > abs(seed_z) * (1.0 + EDGE) + EDGE_CM || near_z < own * (1.0 - EDGE) - EDGE_CM)
    {
        const Found n = solve(a, target, near_uv);
        if (n.off <= GOOD && (best.off > GOOD || n.z < best.z)) { best = n; }
    }
    return best;
}
// Beside a step in depth the picture mixes both sides' colours.
bool at_edge(bool a, float2 uv, int r)
{
    const int2 p = texel_of(a, uv);
    const float4 z = float4(distance_at(a, p + int2(r, 0)), distance_at(a, p - int2(r, 0)), distance_at(a, p + int2(0, r)), distance_at(a, p - int2(0, r)));
    return max(max(z.x, z.y), max(z.z, z.w)) > min(min(z.x, z.y), min(z.z, z.w)) * (1.0 + 2.0 * EDGE) + 2.0 * EDGE_CM;
}
// Does the eye just drawn see through this point of the old picture? Then what was there has moved.
bool gone(Found f, bool moving)
{
    if (f.off >= NEAR_MISS) { return false; }
    float3 place = f.place;
    if (LATER > 0.5) { const float3 drift = drift_at(true, texel_of(true, f.uv)); place -= (A.right * drift.x + A.up * drift.y) * LATER * distance_uv(true, f.uv) + (carried(distance_uv(true, f.uv), drift) ? WALKED * LATER / FRAMES : 0.0); }
    const float3 s = seen_from(B.forward, B.right, B.up, B.lens, place - B.place);
    if (s.z <= CLOSEST || any(s.xy <= 0.002) || any(s.xy >= 0.998)) { return false; }
    const int2 p = int2(floor(s.xy * DEPTH_SIZE + jitter(false) - 0.5));
    const float4 around = float4(distance_at(false, p), distance_at(false, p + int2(1, 0)), distance_at(false, p + int2(0, 1)), distance_at(false, p + int2(1, 1)));
    const float nearest = min(min(around.x, around.y), min(around.z, around.w));
    // Hands, gun and whatever else moves by itself: the old one counts only where the new picture has it at the same place, or has something before it.
    if (!moving && f.z < PLANTS && Tint > -0.5) { return false; } // It does not move: the other eye merely has it elsewhere.
    // A surface seen at a slant changes its distance from texel to texel: in between is on it too.
    const float farthest = max(max(around.x, around.y), max(around.z, around.w)), room = 0.01 * s.z + 0.5;
    const bool slant = farthest <= nearest * (1.0 + EDGE) + EDGE_CM && s.z >= nearest - room && s.z <= farthest + room;
    if (moving || f.z < HAND) { return !slant && !any(abs(around - s.z) <= room) && nearest >= 0.99 * s.z - 0.5; }
    return nearest > s.z * (1.0 + STALE) + STALE_CM;
}
// The other way round: a still thing near by that this eye's last picture sees through stands there for the other eye only.
bool others(Found f)
{
    if (!USE_A || Tint < -0.5 || f.z >= PLANTS || moves(false, f.uv)) { return false; }
    const float3 s = seen_from(A.forward, A.right, A.up, A.lens, f.place - A.place);
    if (s.z <= CLOSEST || any(s.xy <= 0.002) || any(s.xy >= 0.998)) { return false; }
    const int2 p = int2(floor(s.xy * DEPTH_SIZE + jitter(true) - 0.5));
    const float nearest = min(min(distance_at(true, p), distance_at(true, p + int2(1, 0))), min(distance_at(true, p + int2(0, 1)), distance_at(true, p + int2(1, 1))));
    return nearest > s.z * (1.0 + STALE) + STALE_CM;
}
// Where this eye's own last picture has what the new one shows here: the game says how far it has moved since. Nothing: it was hidden.
// The two eyes see another shine and other sides of what is near, so that a gun would change its looks with every other frame.
bool seen_before(Found b, out float2 uv)
{
    const float3 drift = drift_at(false, texel_of(false, b.uv));
    const float far_off = distance_uv(false, b.uv);
    float3 p = b.place - (B.right * drift.x + B.up * drift.y) * far_off * FRAMES - (carried(far_off, drift) ? WALKED : 0.0) - A.place;
    float3 s = seen_from(A.forward, A.right, A.up, A.lens, p);
    float z = distance_uv(true, saturate(s.xy));
    // The movement says nothing of coming nearer: the old depth does.
    if (abs(z - s.z) < 0.06 * s.z + 0.5) { p += A.forward * (z - s.z); s = seen_from(A.forward, A.right, A.up, A.lens, p); z = distance_uv(true, saturate(s.xy)); }
    uv = s.xy;
    return s.z > CLOSEST && all(s.xy > 0.002) && all(s.xy < 0.998) && abs(z - s.z) < 0.01 * s.z + 0.25;
}
// The gun and hands go on as they went when this eye last saw them: then its own picture has them right, shine and all. Taking the
// other eye's here and there gives a chequered pattern where a side is seen at a slant.
bool goes_on(Found a, Found b)
{
    const float3 was = drift_at(true, texel_of(true, a.uv)), is = drift_at(false, texel_of(false, b.uv));
    const float2 far_off = (is.xy - was.xy) * FRAMES, off = far_off * Target.lens.xy * 0.5 * DEPTH_SIZE;
    if (a.z >= HAND || b.z >= HAND) { return false; }
    const bool along = carried(distance_uv(true, a.uv), was);
    if (along != carried(distance_uv(false, b.uv), is)) { return false; }
    // Within a pixel, or half a millimetre: that is more than a pixel at a stock against the cheek.
    if (dot(off, off) >= 0.75 * 0.75 && length(far_off) * a.z >= 0.06) { return false; }
    if (along || b.z > a.z * 0.95 - 0.5) { return true; }
    // Something nearer in the new picture: the other eye's only, if this one looked past its place. Or else it has come before it.
    const float3 p = b.place - (B.right * is.x + B.up * is.y) * distance_uv(false, b.uv) * FRAMES;
    const float3 s = seen_from(A.forward, A.right, A.up, A.lens, p - A.place);
    if (s.z <= CLOSEST || any(s.xy <= 0.002) || any(s.xy >= 0.998)) { return false; }
    const int2 q = int2(floor(s.xy * DEPTH_SIZE + jitter(true) - 0.5));
    return min(min(distance_at(true, q), distance_at(true, q + int2(1, 0))), min(distance_at(true, q + int2(0, 1)), distance_at(true, q + int2(1, 1)))) > s.z * (1.0 + STALE) + 0.5;
}
// Catmull-Rom between the nearest texels, as in quad_views_composite.fx: a picture that moved half a pixel stays crisp.
float4 colour(bool a, float2 uv)
{
    float2 size;
    Pictures.GetDimensions(size.x, size.y);
    const float2 low = column(a) + 0.5, high = column(a) + OUT_SIZE - 0.5, at = clamp(column(a) + uv * OUT_SIZE, low, high);
    const float2 centre = floor(at - 0.5) + 0.5, f = at - centre;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
    const float2 x[3] = {clamp(centre - 1.0, low, high), clamp(centre + w2 / w12, low, high), clamp(centre + 2.0, low, high)}, w[3] = {w0, w12, w3};
    float4 sum = 0.0;
    [unroll] for (uint i = 0; i < 3; ++i) { [unroll] for (uint j = 0; j < 3; ++j) { sum += Pictures.SampleLevel(Linear, float2(x[i].x, x[j].y) / size, 0.0) * w[i].x * w[j].y; } }
    const float2 next = min(centre + 1.0, high);
    const float4 p = Pictures.Load(int3(centre, 0)), q = Pictures.Load(int3(next.x, centre.y, 0)), r = Pictures.Load(int3(centre.x, next.y, 0)), t = Pictures.Load(int3(next, 0));
    return clamp(sum, min(min(p, q), min(r, t)), max(max(p, q), max(r, t)));
}

[RootSignature(WarpRS)]
float4 WarpVertexShader(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0); }

// Alpha: 1 a real pixel, 0 none found. The composite then shows the outer view in an inner one's gap.
// told: for frame generation. The thing's own movement in a frame over its distance, along the new picture's right, up and ahead, and
// its depth as the game has it, negative for what the player carries.
float4 told_of(bool a, float2 uv, float z)
{
    const float3 drift = drift_at(a, texel_of(a, uv));
    const float own_z = distance_uv(a, uv);
    float3 way = a ? A.right * drift.x + A.up * drift.y : B.right * drift.x + B.up * drift.y;
    way *= own_z / max(z, 0.001);
    const float d = z >= SKY ? 0.0 : NEAR / max(z, 0.001);
    return float4(dot(way, Target.right), dot(way, Target.up), dot(way, Target.forward), carried(own_z, drift) ? -d : d);
}
float4 warped(float4 position, out float4 told)
{
    told = 0.0;
    const float2 target = (position.xy - float2(0.0, CELL_Y)) / OUT_SIZE;
    const int2 last = int2(DEPTH_SIZE) / 2 - 1, cell = clamp(int2(target * (last + 1)), 0, last);
    const float4 sa = SeedsA.Load(int3(cell, 0)), sb = SeedsB.Load(int3(cell, 0));
    Found a = nothing();
    [branch] if (USE_A) { a = find(true, target, sa.z != 0.0 ? sa.xy : target, sa.z); }
    const Found b = find(false, target, sb.z != 0.0 ? sb.xy : target, sb.z);
    const bool old = USE_A && gone(a, moves(true, a.uv)), good_a = a.off <= GOOD && !old, good_b = b.off <= GOOD;

    const float lens_b = good_b ? glass_mark(false, b.uv) : 0.0;
    const bool glass = lens_b > 0.5;
    bool from_a = false;
    int kind = -1;
    float2 uv = target;
    if (good_a && good_b)
    {
        // Hands and gun move by themselves: from the picture of this very frame.
        const bool nearer = b.z < a.z * (1.0 - NEARER), other = nearer && others(b);
        // But what this eye alone has before them hides them, as a gun's stock close to the face hides the hand.
        const bool before_all = a.z < b.z * (1.0 - NEARER) - 1.0 && a.z < HAND;
        from_a = before_all || goes_on(a, b) || ((b.z >= HAND || other || (Tint > -0.5 && !nearer && !moves(true, a.uv))) && !moves(false, b.uv) && (!nearer || other));
        // What stood at that edge may have moved since: rather the new picture, where it has no edge itself.
        [branch] if (from_a && !other && b.z < a.z * (1.0 + NEARER) && at_edge(true, a.uv, 1)) { from_a = at_edge(false, b.uv, 1) || at_edge(false, b.uv, 2); }
        // The lens is always the newest picture's. But the inside of the tube just before it, which the other eye cannot see, is not lens.
        [branch] if (glass && !before_all) { const float lens_a = glass_at(true, a.uv); from_a = lens_b < 10.0 && ((lens_a > 0.5 ? lens_a < lens_b - 0.03 : a.z < b.z) || lens_ends(b.uv, lens_b)); }
        kind = from_a ? 0 : 1;
    }
    else if (good_a) { from_a = true; kind = 0; }
    // Close to the eye a slanted surface seldom fits to the texel. Where the mesh of the old picture has it, it still stands before what is behind.
    else if (USE_A && !old && a.off < NEAR_MISS && a.z < HAND && sa.z > 0.0 && abs(sa.z - a.z) < 0.1 * a.z + 0.5 && (!good_b || b.z > a.z * (1.0 + NEARER) + 1.0)) { from_a = true; kind = 2; }
    else if (!old && a.off < NEAR_MISS && a.z >= HAND && good_b && b.z > a.z * (1.0 + NEARER)) { from_a = true; kind = 2; }
    else if (good_b) { kind = 1; }
    // Not where something has just moved away: what nearly fits there is the edge of the thing itself.
    else if (!old && min(a.off, b.off) < NEAR_MISS) { from_a = a.off <= b.off; kind = 2; }
    // Turning brings in a strip that the old sharp picture did not have. Where the gun reached that border, it goes on beyond it, and
    // the other eye's picture would show what is behind it: the outer view has the gun there.
    [branch] if (INNER && USE_A && kind == 1 && !good_a && b.z >= HAND)
    {
        const float3 s = seen_from(A.forward, A.right, A.up, A.lens, b.place - A.place);
        if (s.z > CLOSEST && (any(s.xy < 0.0) || any(s.xy > 1.0)) && distance_uv(true, clamp(s.xy, 0.003, 0.997)) < HAND) { told = told_of(false, b.uv, b.z); return 0.0; }
    }
    float4 result = 0.0;
    if (kind >= 0)
    {
        uv = from_a ? a.uv : b.uv;
        told = told_of(from_a, uv, from_a ? a.z : b.z);
        float2 before;
        [branch] if (USE_A && !from_a && good_b && !glass && (b.z < HAND || moves(false, b.uv)) && seen_before(b, before)) { uv = before; from_a = true; kind = 5; }
    }
    else
    {
        if (INNER) { if (sb.z != 0.0) { told = told_of(false, sb.xy, abs(sb.z)); } return 0.0; }
        // Seen by neither: what lies behind reaches in. Not hands, gun or other moving things, and not what is far beyond at some other place.
        const int2 step[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
        float farthest = 0.0;
        int first = 32;
        [loop] for (int r = 1; r <= 32 && r <= first * 2; r *= 2)
        {
            [unroll] for (int k = 0; k < 8; ++k)
            {
                const int2 q = clamp(cell + step[k] * r, 0, last);
                const float4 na = USE_A ? SeedsA.Load(int3(q, 0)) : 0.0, nb = SeedsB.Load(int3(q, 0));
                if (nb.z > max(farthest * 1.1, HAND) && !moves(false, nb.xy)) { farthest = nb.z; uv = nb.xy; from_a = false; }
                [branch] if (na.z > max(farthest * 1.1, HAND) && !moves(true, na.xy) && !gone(look(true, na.xy, (q + 0.5) / float2(last + 1)), false)) { farthest = na.z; uv = na.xy; from_a = true; }
            }
            if (farthest > 0.0) { first = min(first, r); }
        }
        // A crack within the hands and gun, not a place they have left: what is beside it closes it, not the background.
        uint hands = 0;
        float closest = HAND;
        float2 beside = uv;
        [unroll] for (int j = 0; j < 16; ++j)
        {
            const float4 n = SeedsB.Load(int3(clamp(cell + step[j & 7] * (j < 8 ? 1 : 2), 0, last), 0));
            if (n.z > 0.0 && n.z < HAND) { ++hands; if (n.z < closest) { closest = n.z; beside = n.xy; } }
        }
        if (hands >= 10) { farthest = closest; uv = beside; from_a = false; }
        kind = farthest > 0.0 ? 3 : 4;
        const float2 finer = saturate(uv + target - (cell + 0.5) / float2(last + 1));
        if (kind == 3 && distance_uv(from_a, finer) > distance_uv(from_a, uv) * 0.9 && !at_edge(from_a, finer, 1)) { uv = finer; }
        if (kind == 4) { from_a = USE_A; }
        else { told = told_of(from_a, uv, farthest); }
    }
    result = float4(colour(from_a, uv).rgb, 1.0);
    // 4: why, for the replay: how far the old and the new one miss, and the rules' answers.
    if (Tint > 3.5) { return float4(min(a.off, 8.0) / 8.0, min(b.off, 8.0) / 8.0, ((old ? 1.0 : 0.0) + (goes_on(a, b) ? 2.0 : 0.0) + (from_a ? 4.0 : 0.0) + (abs(a.z - b.z) < 0.05 * a.z + 0.5 ? 8.0 : 0.0) + (sa.z > 0.0 ? 16.0 : 0.0)) / 32.0, 1.0); }
    // 3: a mark in the outer view, to tell made pictures from drawn ones.
    if (Tint > 2.5) { if (!INNER && all(abs(target - float2(0.5, 0.06)) < 0.015)) { result.rgb = float3(0.0, 1.0, 0.0); } return result; }
    if (Tint > 0.5)
    {
        const float3 tint[6] = {float3(1.0, 1.0, 1.0), float3(0.6, 0.7, 1.5), float3(0.5, 1.4, 1.4), float3(1.5, 0.5, 1.5), float3(1.6, 0.4, 0.4), float3(1.4, 1.4, 0.5)};
        if (Tint > 1.5) { result.rgb = result.rgb * 0.5 + float3(0.0, moves(false, b.uv) ? 0.4 : 0.0, moves(true, a.uv) ? 0.4 : 0.0); return result; }
        result.rgb = result.rgb * tint[kind] + 0.03 * (tint[kind] - 0.4) * (kind > 0 ? 1.0 : 0.0);
    }
    return result;
}

[RootSignature(WarpRS)]
float4 WarpPixelShader(float4 position : SV_Position) : SV_Target0 { float4 told; return warped(position, told); }
struct MadeAndTold { float4 made : SV_Target0; float4 told : SV_Target1; };
[RootSignature(WarpRS)]
MadeAndTold WarpToldPixelShader(float4 position : SV_Position) { MadeAndTold o; o.made = warped(position, o.told); return o; }

// ---- For OFXR-Bridge's frame generation: where each place of both eyes' pictures was in the picture handed over before ----
cbuffer Guide : register(b0, space2)
{
    int2 GuideTo; int2 GuideSize;        // The eye's half of the texture.
    int2 GuideFrom; int2 GuideFromSize;  // Where the view is in what is read.
    float4 GuideLens;                    // Of the new picture: x scale, y scale, x shift, y shift.
    float GuideNear; float GuideMade; int2 GuideShake; // Made: read from Told, not from the drawn eye's depth.
    float4 Past0, Past1, Past2;          // As Then0 to 2, to the picture before.
    float4 PastWalk;                     // The player's way since, as that one sees it; w: at all.
    float PastFrames;
};
Texture2D<float> GuideDepths : register(t0, space2);
Texture2D<float4> GuideMoves : register(t1, space2);
Texture2D<float4> Told : register(t2, space2);
RWTexture2D<float2> GuideMotion : register(u0, space2); // To there, in texels of this.
RWTexture2D<float> GuideDepth : register(u1, space2);
#define GuideRS "RootConstants(num32BitConstants = 33, b0, space = 2), DescriptorTable(SRV(t0, space = 2, numDescriptors = 3), UAV(u0, space = 2, numDescriptors = 2))"
[RootSignature(GuideRS)]
[numthreads(8, 8, 1)]
void GuideComputeShader(uint3 id : SV_DispatchThreadID)
{
    if (any(int2(id.xy) >= GuideSize)) { return; }
    const float2 at = (float2(id.xy) + 0.5) / float2(GuideSize);
    float3 way;
    float d;
    bool along;
    [branch] if (GuideMade > 0.5)
    {
        const float4 told = Told.Load(int3(clamp(int2(at * float2(GuideFromSize)), 0, GuideFromSize - 1) + GuideFrom, 0));
        way = told.xyz; d = abs(told.w); along = told.w < 0.0;
    }
    else
    {
        const float2 shake = float2(GuideDepths.Load(int3(GuideShake, 0)), GuideDepths.Load(int3(GuideShake + int2(1, 0), 0)));
        const int3 p = int3(clamp(int2(floor(at * float2(GuideFromSize) + shake)), 0, GuideFromSize - 1) + GuideFrom, 0);
        const float3 drift = GuideMoves.Load(p).xyz;
        d = GuideDepths.Load(p); way = float3(drift.xy, 0.0);
        along = drift.z > 0.5 || (drift.z > 0.1 && GuideNear < ARMS_LENGTH * d);
    }
    const float z = d > 0.0 ? min(GuideNear / d, SKY) : SKY;
    const float2 ndc = at * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float3 moved = float3(way.xy * GuideLens.xy + way.z * GuideLens.zw, way.z) * PastFrames;
    const float4 v = float4((float3(ndc, 1.0) - moved) * z, 1.0);
    float3 q = float3(dot(Past0, v), dot(Past1, v), dot(Past2, v));
    if (along && PastWalk.w > 0.5) { q -= PastWalk.xyz; }
    GuideMotion[int2(id.xy) + GuideTo] = q.z > 0.5 ? clamp((q.xy / q.z * float2(0.5, -0.5) + 0.5 - at), -4.0, 4.0) * float2(GuideSize) : 0.0;
    GuideDepth[int2(id.xy) + GuideTo] = d;
}

// ---- What DLSS is about to read: its depth and movement copied into ours, its movement put right ----
// The game's movement of a pixel is the camera's since this eye was last drawn, two frames ago, and the thing's own in one frame.
// Taken apart here: the thing's own part is kept for the warp, and DLSS gets it for as many frames as its history is old.
cbuffer Copy : register(b0, space1)
{
    int2 From; int2 To; int2 Size; float2 Shake; int2 ShakeTo;
    int2 MoveFrom;              // Where the view begins in the game's movement.
    float2 MoveScale;           // Its units to its texels; nought: there is none.
    float2 Lens;                // Projection scale, x and y.
    float Near; float More; int2 MoveSize;     // More: how many frames of a thing's own movement DLSS is not told of.
    float4 Then0, Then1, Then2; // From this picture and distance to where it was in the last one: (x, y, 1) * distance, 1.
    float4 Walked1, Walked2;    // The player's way in one frame and since the last picture, as the last one sees it.
    float4 Glass;               // The lens of a scope that shows a picture: right, up, ahead, how wide it is (nought: none).
    float2 Shift;               // Of the projection.
    float2 Barrel; float Barrel2; // Where the scope points, likewise. (Three at once would begin a new row.)
    float3 Second;              // From that lens to a second one beside it, as binoculars have. Nought: none.
};
Texture2D<float> GameDepth : register(t0, space1);
Texture2D<float2> GameMove : register(t1, space1);
RWTexture2D<float> OurDepth : register(u0, space1);
RWTexture2D<float4> OurMove : register(u1, space1);   // A thing's own movement in a frame, over its distance; right and up. z: on top of the player's.
RWTexture2D<float2> DlssMove : register(u2, space1);
#define CopyRS "RootConstants(num32BitConstants = 52, b0, space = 1), DescriptorTable(SRV(t0, space = 1, numDescriptors = 2), UAV(u0, space = 1, numDescriptors = 3))"

// The movement has a texel for every texel of the depth, or for every pixel DLSS makes of them, and then it is the nearest thing's around.
#define FINE (any(MoveSize != Size))
// How far a place is, in depth texels of the last picture, from where it would be had only the camera moved.
// z: what the player carries goes where the player goes, and then this is what it moved besides. Walking forward, a gun comes no
// nearer, and a movement across the picture alone would leave it pixels off.
#define REACH 140.0
#define ARM 90.0
#define LITTLE (1.5 * 1.5)
#define UNSURE (0.35 * 0.35)
float3 then_of(float2 at, float d)
{
    const float2 ndc = at * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float z = d > 0.0 ? min(Near / d, 1.0e7) : 1.0e7;
    const float4 v = float4(ndc * z, z, 1.0);
    return float3(dot(Then0, v), dot(Then1, v), dot(Then2, v));
}
float2 texels_from(float2 at, float3 q) { return (q.xy / q.z * float2(0.5, -0.5) + 0.5 - at) * float2(Size); }
float2 in_texels(float2 move) { return move * MoveScale * float2(Size) / float2(MoveSize); }
// Straight ahead walking hardly moves the picture, and somewhere on a swaying gun it even looks like a still thing: the rest of the
// same surface tells. A bush close by sways a little all over.
bool carried_around(float2 at, float d)
{
    const float2 ROUND[8] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1), float2(0.7, 0.7), float2(-0.7, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7)};
    [loop] for (uint i = 0; i < 16; ++i)
    {
        const float2 there = at + ROUND[i & 7] * (i < 8 ? 24.0 : 48.0) / float2(Size);
        if (any(there <= 0.0) || any(there >= 1.0)) { continue; }
        const float e = GameDepth.Load(int3(int2(there * float2(Size) + Shake) + From, 0));
        if (e < d * 0.75 || e > d * 1.33) { continue; }
        const int2 p = FINE ? int2(there * float2(MoveSize)) : int2(there * float2(Size) + Shake);
        const float2 off = in_texels(GameMove.Load(int3(p + MoveFrom, 0))) - texels_from(there, then_of(there, e));
        if (dot(off, off) > LITTLE) { return true; }
    }
    return false;
}
// At a seam between two parts of a gun the movement may be the other part's, which at a run is pixels off for this one's distance.
// If it fits a distance close by far better, it is that one's.
float2 beside_rim(float2 at, float2 there, float2 besides)
{
    float least = dot(besides, besides) * 0.1;
    [loop] for (int i = 0; i < 24; ++i)
    {
        const int2 step = int2((i + (i > 11)) % 5, (i + (i > 11)) / 5) - 2;
        const float e = GameDepth.Load(int3(clamp(int2(at * float2(Size) + Shake) + step, 0, Size - 1) + From, 0));
        const float3 c = then_of(at, e) - Walked1.xyz;
        if (Near >= ARM * e || c.z <= 1.0) { continue; }
        const float2 other = there - texels_from(at, c);
        if (dot(other, other) < least) { least = dot(other, other); besides = other; }
    }
    return dot(besides, besides) > UNSURE ? besides : 0.0;
}
float3 own(float2 at, float d, float2 move)
{
    const float3 q = then_of(at, d), c = q - Walked1.xyz;
    // Stepping back, what is nearer than the way since the last picture would have been behind the eye, had it stood still: it is
    // carried, and the game's movement says nothing more about it.
    const bool walking = Walked1.w > 0.5;
    // So is what comes within a centimetre: too near to work out, and nothing in the world gets there.
    if (Near < ARM * d && walking && min(q.z, c.z) < max(0.4 * Near / d, 1.0)) { return float3(0.0, 0.0, 1.0); }
    const float unknown = !walking && Near < ARM * d ? 0.25 : 0.0;
    if (q.z <= 1.0) { return float3(0.0, 0.0, unknown); }
    const float2 there = in_texels(move), off = there - texels_from(at, q);
    // The game writes no movement larger than the view itself: at a run, a stock at the cheek goes further than that. What is cut
    // off there says nothing, but only what the player carries is so near and so fast.
    if (Near < ARM * d && walking && any(abs(there) > 0.97 * float2(Size))) { return float3(0.0, 0.0, 1.0); }
    const bool still = dot(off, off) <= UNSURE || any(abs(off) >= 400.0);
    [branch] if (Near < REACH * d && c.z > 1.0 && walking)
    {
        const float2 besides = there - texels_from(at, c);
        const float a = dot(besides, besides), b = dot(off, off);
        bool carried = a < b && !still;
        [branch] if (Near < ARM * d)
        {
            carried = b > LITTLE || a <= UNSURE;
            // A rim, or a lens, for which the game has written the movement of what is behind it. Texels off, that is: a little may be its own.
            if (!carried && carried_around(at, d)) { if (a > 256.0) { return float3(0.0, 0.0, 1.0); } carried = true; }
        }
        if (carried) { return float3(a > UNSURE ? (a > 4.0 && Near < ARM * d ? beside_rim(at, there, besides) : besides) : 0.0, 1.0); }
    }
    return float3(still ? 0.0 : off, unknown);
}
// The same at a rim, where the movement may be that of the thing before or of what is behind it: still if it fits either.
float3 own_of_either(float2 at, float d, float other, float2 move)
{
    const float3 off = own(at, d, move);
    const float3 behind = own(at, other, move);
    return (any(off.xy != 0.0) || off.z > 0.5) && all(behind.xy == 0.0) && behind.z < 0.5 ? float3(0.0, 0.0, off.z > 0.5 ? 0.0 : off.z) : off;
}
// Is a place on the lens of a scope that shows a picture, or on one of the two of binoculars?
// Nought: no. Else 4 and how far beyond its middle, along the tube; ten more in the middle half of it.
float lens_mark(float along, float beside) { return along + (beside < Glass.w * Glass.w * 0.25 ? 14.0 : 4.0); }
float on_glass(float2 at, float d)
{
    if (Glass.w <= 0.0) { return 0.0; }
    const float z = d > 0.0 ? Near / d : 1.0e7;
    const float3 off = float3((at * float2(2.0, -2.0) + float2(-1.0, 1.0) - Shift) / Lens * z, z) - Glass.xyz;
    // As wide as the glass, a little way along the tube: the tube around it is a part of the gun like any other.
    const float3 barrel = float3(Barrel, Barrel2), other = off - Second;
    const float along = dot(off, barrel), along_other = dot(other, barrel);
    if (abs(along) < 3.0 && dot(off, off) - along * along < Glass.w * Glass.w) { return lens_mark(along, dot(off, off) - along * along); }
    return abs(along_other) < 3.0 && dot(other, other) - along_other * along_other < Glass.w * Glass.w ? lens_mark(along_other, dot(other, other) - along_other * along_other) : 0.0;
}
// The nearest of the texels around.
float nearest_at(int2 at, out int2 which)
{
    float nearest = -1.0;
    which = at;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            const int2 p = clamp(at + int2(x, y), 0, Size - 1);
            const float d = GameDepth.Load(int3(p + From, 0));
            if (d > nearest) { nearest = d; which = p; }
        }
    }
    return nearest;
}
[RootSignature(CopyRS)]
[numthreads(8, 8, 1)]
void DepthComputeShader(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy == 0)) { OurDepth[ShakeTo] = Shake.x; OurDepth[ShakeTo + int2(1, 0)] = Shake.y; }
    if (any(int2(id.xy) >= Size)) { return; }
    // The smoothed rim of a thing holds its colour, and so must move along with it, or it stays behind on the wall.
    int2 which;
    const float nearest = nearest_at(int2(id.xy), which);
    OurDepth[int2(id.xy) + To] = nearest;
    float3 drift = 0.0;
    const float glass = on_glass((float2(which) + 0.5 - Shake) / float2(Size), nearest);
    [branch] if (any(MoveScale != 0.0))
    {
        const float2 at = (float2(which) + 0.5 - Shake) / float2(Size);
        const int2 p = FINE ? clamp(int2(at * float2(MoveSize)), 0, MoveSize - 1) : which;
        drift = own_of_either(at, nearest, GameDepth.Load(int3(int2(id.xy) + From, 0)), GameMove.Load(int3(p + MoveFrom, 0)));
        drift.xy *= float2(-2.0, 2.0) / float2(Size) / Lens;
    }
    OurMove[int2(id.xy) + To] = float4(drift, glass);
}
[RootSignature(CopyRS)]
[numthreads(8, 8, 1)]
void MoveComputeShader(uint3 id : SV_DispatchThreadID)
{
    if (any(int2(id.xy) >= MoveSize)) { return; }
    const int2 p = int2(id.xy) + MoveFrom;
    const float2 move = GameMove.Load(int3(p, 0));
    float2 at = (float2(id.xy) + 0.5) / float2(MoveSize);
    int2 texel = int2(id.xy), which;
    float d;
    [branch] if (FINE) { texel = clamp(int2(floor(at * float2(Size) + Shake)), 0, Size - 1); d = nearest_at(texel, which); }
    else { at -= Shake / float2(Size); d = GameDepth.Load(int3(texel + From, 0)); }
    const float2 units = float2(MoveSize) / float2(Size) / MoveScale;
    // The world in a scope moves without the game telling anyone, and its older pictures smeared over the new one. As if it had
    // come from outside the view, the upscaler has no older one to mix in.
    if (on_glass(at, d) > 0.5) { DlssMove[p] = 4.0 * float2(Size) * units; return; }
    if (More <= 0.0) { DlssMove[p] = move; return; }
    const float3 off = own_of_either(at, d, GameDepth.Load(int3(texel + From, 0)), move);
    float2 right = move + off.xy * More * units;
    [branch] if (off.z > 0.5)
    {
        const float3 q = then_of(at, d), then = q - Walked2.xyz;
        if (then.z > 1.0) { right = (texels_from(at, then) + off.xy * (More + 1.0) * ((q.z - Walked1.z) / then.z)) * units; }
    }
    DlssMove[p] = right;
}
