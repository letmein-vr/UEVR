// AFW early velocity: completes the game's velocity of hands and weapons before the game itself reads it.
//
// With the ghosting fix every eye has its own history, two frames old, but Unreal's velocity has only one frame of object
// motion (see afw_object_motion.hlsl). Lumen looks its earlier results up with it: off by the way the player walked in a
// frame, over 100 px on a weapon close to the eye. It found nothing there and began anew in every frame, as noise.
//
// This runs in the middle of the game's own command list. Everything is in buffers bound as root descriptors, so that the
// game's descriptor heaps stay as they are.

#define AFW_BUFFERS
#include "afw_object_motion.hlsl"

float2 encode(float2 offset)
{
    const float2 v = offset * float2(-4.0, 4.0);
    return clamp(sign(v) * sqrt(abs(v)) * (0.499 * 0.5) + 32767.0 / 65535.0, 1.0 / 65535.0, 1.0);
}

[numthreads(8, 8, 1)]
void FixVelocity(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= g_texture_size))
        return;

    const int2 k = int2(id.xy);
    uint2 result = velocity_bytes(g_velocity, k);
    [branch] if ((result.x & 0xFFFF) != 0 && all(float2(k) < g_in_size) && tile_still(k / TILE).y != 0.0)
    {
        const float depth = depth_at(k);
        const float2 uv = (float2(k) + 0.5 - g_jitter) / g_in_size;
        const float3 now = unproject(g_clip_to_prev_view, uv, depth);
        float3 moved;
        [branch] if (distance_of(depth) <= REACH && whole_motion(k, depth, now, moved))
        {
            const float4 then = mul(g_prev_view_to_clip, float4(now + moved, 1.0));
            if (then.w > 0.0)
            {
                const uint2 xy = uint2(round(encode(to_uv(then) - uv) * 65535.0));
                const uint z = asuint(depth - then.z / then.w);
                result = uint2(xy.x | xy.y << 16, z >> 16 | (z & 0xFFFE) << 16 | (result.y & 0x10000));
            }
        }
    }
    g_out.Store2(k.y * g_velocity_pitch + k.x * 8, result);
}

// The game goes on to render into its velocity: gives back what is still ours. g_other_velocity is what we gave it, g_out what is
// there now.
[numthreads(8, 8, 1)]
void PutBack(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= g_texture_size))
        return;

    const uint at = id.y * g_velocity_pitch + id.x * 8;
    const uint2 original = g_velocity.Load2(at);
    const uint2 given = g_other_velocity.Load2(at);
    [branch] if (any(given != original) && all(g_out.Load2(at) == given))
        g_out.Store2(at, original);
}
