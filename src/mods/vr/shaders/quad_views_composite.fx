// Turns the 2x2 grid of quad views into two whole eyes side by side. See QuadViews.hpp: the grid is
// Layout::rect, and the blend is inner_weight, which tests/QuadViewsD3D12Tests.cpp holds this to.
#define CompositeRS \
"RootFlags(DENY_HULL_SHADER_ROOT_ACCESS | DENY_DOMAIN_SHADER_ROOT_ACCESS | DENY_GEOMETRY_SHADER_ROOT_ACCESS),"\
"RootConstants(num32BitConstants = 16, b0),"\
"DescriptorTable(SRV(t0, numDescriptors = 2)),"\
"StaticSampler(s0, filter = FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU = TEXTURE_ADDRESS_CLAMP, addressV = TEXTURE_ADDRESS_CLAMP, visibility = SHADER_VISIBILITY_PIXEL)"

Texture2D<float4> Grid : register(t0);
Texture2D<float4> Made : register(t1); // The eye that was not drawn, made by the frame warp (quad_views_warp.fx): one column.
SamplerState Linear : register(s0);

cbuffer Constants : register(b0)
{
    float4 Window[2]; // Per eye, pixels of the whole eye: x, y, width, height.
    float2 Eye;       // One whole eye.
    float2 Outer;     // One outer view.
    float2 Cell;      // From an eye's outer view to the other eye's, and to its own inner view.
    float Copied;     // Where in the grid the copy of this picture begins.
    float MadeEye;    // 0: both eyes were drawn. Otherwise the eye in Made, plus one; negative if only its outer view is.
};

// Four pixels in the top corner of the left eye, outside what a headset shows, say that a picture is composited already. A new
// frame of four views draws over them. So presenting the same picture twice is harmless, whatever the frame count said.
float3 Mark(uint x) { return x & 1 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 1.0); }

bool Composited()
{
    float difference = 0.0;
    for (uint x = 0; x < 4; ++x) { difference += dot(abs(Grid.Load(int3(x + uint(Copied), 0, 0)).rgb - Mark(x)), 1.0); }
    return difference < 0.05;
}

// One triangle over everything, or nothing at all when the picture is composited already.
[RootSignature(CompositeRS)]
float4 CompositeVertexShader(uint id : SV_VertexID) : SV_Position
{
    if (Composited()) { return float4(-2.0, -2.0, 0.0, 1.0); }
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

// The outer view is made up to three times larger. Catmull-Rom keeps edges crisper than a plain linear filter: 4x4 texels in nine
// linear samples. Kept between the nearest texels, so a bright edge gets no dark halo. low and high: the outermost texel centres.
float4 Enlarged(Texture2D<float4> from, float2 at, float2 low, float2 high, float2 size)
{
    at = clamp(at, low, high);
    const float2 centre = floor(at - 0.5) + 0.5, f = at - centre;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
    const float2 x[3] = {clamp(centre - 1.0, low, high), clamp(centre + w2 / w12, low, high), clamp(centre + 2.0, low, high)};
    const float2 w[3] = {w0, w12, w3};
    float4 sum = 0.0;
    [unroll] for (uint i = 0; i < 3; ++i) { [unroll] for (uint j = 0; j < 3; ++j) { sum += from.SampleLevel(Linear, float2(x[i].x, x[j].y) / size, 0.0) * w[i].x * w[j].y; } }
    const float2 next = min(centre + 1.0, high);
    const float4 a = from.Load(int3(centre, 0)), b = from.Load(int3(next.x, centre.y, 0)), c = from.Load(int3(centre.x, next.y, 0)), d = from.Load(int3(next, 0));
    return clamp(sum, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}

// How much of the inner view shows, `at` pixels from its corner.
float InnerWeight(float2 at, float4 window)
{
    const float2 to_end = window.zw - at;
    const float2 band = window.zw * 0.1;
    const float2 start_weight = float2(window.x > 0.0 ? at.x / band.x : 1.0, window.y > 0.0 ? at.y / band.y : 1.0);
    const float2 end_weight = float2(window.x + window.z < Eye.x ? to_end.x / band.x : 1.0, window.y + window.w < Eye.y ? to_end.y / band.y : 1.0);
    const float2 edges = min(start_weight, end_weight);
    return any(at < 0.0) || any(to_end <= 0.0) ? 0.0 : saturate(min(edges.x, edges.y));
}

// For OFXR-Bridge: the outer views alone, side by side, as large as they were drawn.
[RootSignature(CompositeRS)]
float4 OuterPixelShader(float4 position : SV_Position) : SV_Target0
{
    const uint eye = position.x >= Outer.x ? 1 : 0;
    [branch] if (eye + 1 == uint(abs(MadeEye))) { return float4(Made.Load(int3(int2(position.xy) - int2(eye * Outer.x, 0), 0)).rgb, 1.0); }
    return float4(Grid.Load(int3(int2(position.xy) + int2(eye * (Cell.x - Outer.x), 0), 0)).rgb, 1.0);
}

// And the inner views, with how much of them shows as alpha. The colour is not multiplied by it.
[RootSignature(CompositeRS)]
float4 InnerPixelShader(float4 position : SV_Position) : SV_Target0
{
    const uint eye = position.x >= Window[0].z ? 1 : 0;
    const float2 at = position.xy - float2(eye * Window[0].z, 0.0);
    [branch] if (float(eye) + 1.0 == MadeEye) // Its alpha is nought where nothing was to be had: the outer view shows there.
    {
        const float4 made = Made.Load(int3(int2(at) + int2(0, Cell.y), 0));
        return float4(made.rgb, InnerWeight(at, Window[eye]) * made.a);
    }
    return float4(Grid.Load(int3(int2(at) + int2(eye * Cell.x, Cell.y), 0)).rgb, InnerWeight(at, Window[eye]));
}

float4 Whole(float4 position, uniform bool plain)
{
    if (position.y < 1.0 && position.x < 4.0) { return float4(Mark(uint(position.x)), 1.0); }

    const uint eye = position.x >= Eye.x ? 1 : 0;
    const float2 p = position.xy - float2(eye * Eye.x, 0.0);
    const float4 window = Window[eye];

    float2 size;
    Grid.GetDimensions(size.x, size.y);
    const float2 from_start = p - window.xy;
    float weight = InnerWeight(from_start, window);

    float4 inner = 0.0;
    [branch] if (eye + 1 == uint(abs(MadeEye)))
    {
        [branch] if (weight > 0.0)
        {
            [branch] if (MadeEye < 0.0) { inner = Grid.Load(int3(int2(from_start) + int2(eye * Cell.x, Cell.y), 0)); }
            else
            {
                inner = Made.Load(int3(int2(from_start) + int2(0, Cell.y), 0));
                weight *= inner.a; // Nothing to be had there: the outer view.
            }
        }
        [branch] if (weight >= 1.0) { return inner; }
        Made.GetDimensions(size.x, size.y);
        const float4 outer_made = plain ? Made.SampleLevel(Linear, clamp(p * Outer / Eye, 0.5, Outer - 0.5) / size, 0.0) : Enlarged(Made, p * Outer / Eye, 0.5, Outer - 0.5, size);
        return float4(lerp(outer_made, inner, weight).rgb, 1.0);
    }
    [branch] if (weight > 0.0) { inner = Grid.Load(int3(int2(from_start) + int2(eye * Cell.x, Cell.y), 0)); }
    [branch] if (weight >= 1.0) { return inner; }
    // Half a texel inside the view, so the filter never reads its neighbour in the grid.
    const float2 corner = float2(eye * Cell.x, 0.0);
    const float2 there = p * Outer / Eye + corner;
    return lerp(plain ? Grid.SampleLevel(Linear, clamp(there, corner + 0.5, corner + Outer - 0.5) / size, 0.0) : Enlarged(Grid, there, corner + 0.5, corner + Outer - 0.5, size), inner, weight);
}
[RootSignature(CompositeRS)]
float4 CompositePixelShader(float4 position : SV_Position) : SV_Target0 { return Whole(position, false); }
// Only the window on the desktop shows it: one sample instead of thirteen.
[RootSignature(CompositeRS)]
float4 PlainPixelShader(float4 position : SV_Position) : SV_Target0 { return Whole(position, true); }
