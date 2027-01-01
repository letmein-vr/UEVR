// What UEVR's own frame warp (afw_*.hlsl) needs of one view of quad views, taken where DLSS is given it, see QuadAfwWarp.hpp.
#define AfwRS "RootConstants(num32BitConstants = 12, b0), DescriptorTable(SRV(t0, numDescriptors = 5), UAV(u0, numDescriptors = 4))"
cbuffer Constants : register(b0)
{
    int2 From; int2 Size;         // The view in the game's depth and velocity.
    int2 MoveFrom; int2 MoveSize; // And in its movement, which may have a texel for every pixel made.
    float2 MoveScale;             // Its units to its texels.
    uint HasVelocity; uint Padding;
};
Texture2D<float>    GameDepth    : register(t0);
Texture2D<float2>   RightMove    : register(t1); // Put right by quad_views_warp.fx.
Texture2D<float2>   GameMove     : register(t2);
Texture2D<float4>   GameVelocity : register(t3); // Unreal's own, with how much nearer a thing has come.
Texture2D<float2>   NearMove     : register(t4); // Ours, after afw_object_motion.hlsl.
RWTexture2D<float>  OutDepth     : register(u0);
RWTexture2D<float4> OutVelocity  : register(u1);
RWTexture2D<float2> OutMove      : register(u2);
RWTexture2D<float2> DlssMove     : register(u3);

// The lens of a scope that shows a picture is marked with a movement from far outside the view: DLSS then keeps nothing of before.
bool on_lens(float2 move) { return abs(move.x * MoveScale.x) > 3.5 * MoveSize.x; }

[RootSignature(AfwRS)]
[numthreads(8, 8, 1)]
void Take(uint3 id : SV_DispatchThreadID)
{
    const int2 p = int2(id.xy);
    if (all(p < Size))
    {
        OutDepth[p] = GameDepth.Load(int3(p + From, 0));
        float4 velocity = 0.0;
        if (HasVelocity != 0) { velocity = GameVelocity.Load(int3(p + From, 0)); }
        OutVelocity[p] = velocity;
    }
    if (all(p < MoveSize))
    {
        float2 move = RightMove.Load(int3(p + MoveFrom, 0));
        if (on_lens(move)) { move = GameMove.Load(int3(p + MoveFrom, 0)); }
        OutMove[p] = move;
    }
}

[RootSignature(AfwRS)]
[numthreads(8, 8, 1)]
void Give(uint3 id : SV_DispatchThreadID)
{
    const int2 p = int2(id.xy);
    if (any(p >= MoveSize) || on_lens(DlssMove[p + MoveFrom])) { return; }
    DlssMove[p + MoveFrom] = NearMove.Load(int3(p, 0));
}
