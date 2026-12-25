// Standalone proof for quad views: the inner view has the eye point and direction of the outer view, so it is
// the outer view's picture through a larger viewport, cut to the inner view's rectangle. One draw with view
// instancing then makes both, with a vertex shader that knows nothing about views.
//
// Usage: probe [file of vertex shaders: u32 size, DXBC container, ...]. With a file, also checks that the
// driver accepts those shaders in view-instanced pipelines.
#define main shared_view_main
#include "view_instancing_probe.cpp"
#undef main
#include <fstream>
#include <iterator>

// Two views in the left column of the grid: outer above inner. The eye is kSize * 2 square, so a view is half.
struct Window { UINT x, y; };
static constexpr UINT kEye = kSize * 2;
static void Rects(Window w, bool magnified, D3D12_VIEWPORT (&v)[2], D3D12_RECT (&s)[2]) {
    v[0] = {0, 0, float(kSize), float(kSize), 0, 1}; s[0] = {0, 0, LONG(kSize), LONG(kSize)};
    v[1] = magnified ? D3D12_VIEWPORT{-float(w.x), float(kSize) - float(w.y), float(kEye), float(kEye), 0, 1} : D3D12_VIEWPORT{0, float(kSize), float(kSize), float(kSize), 0, 1};
    s[1] = {0, LONG(kSize), LONG(kSize), LONG(kEye)};
}
enum class Way { Projection, Magnified, Shared }; // Two draws with two projections; two draws, second magnified; one draw.
static Timing DrawPair(Gpu& g, Targets& t, const Pipelines& pipelines, Way way, Window w, UINT objects) {
    g.Begin(); auto* l = g.list.Get(); t.Clear(g); l->SetGraphicsRootSignature(g.root.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->EndQuery(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    D3D12_VIEWPORT v[2]; D3D12_RECT s[2]; Rects(w, way != Way::Projection, v, s);
    const auto start = std::chrono::steady_clock::now();
    for (UINT pass = 0; pass < (way == Way::Shared ? 1u : 2u); ++pass) {
        const UINT n = way == Way::Shared ? 2 : 1; l->RSSetViewports(n, v + pass); l->RSSetScissorRects(n, s + pass); if (n == 2) l->SetViewInstanceMask(3);
        for (UINT o = 0; o < objects; ++o) {
            if (o % 4 == 0) l->SetPipelineState(pipelines[(o / 4) % pipelines.size()].Get());
            l->SetGraphicsRootConstantBufferView(0, g.constants->GetGPUVirtualAddress());
            const UINT values[2]{o, way == Way::Projection ? pass : 0}; l->SetGraphicsRoot32BitConstants(1, 2, values, 0);
            l->DrawInstanced(kVertices, 1, 0, 0);
        }
    }
    const double cpu = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    l->EndQuery(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1); l->ResolveQueryData(g.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, g.stamps.Get(), 0);
    t.Move(g, false); g.Run();
    UINT64* p{}; CHECK(g.stamps->Map(0, nullptr, reinterpret_cast<void**>(&p))); const double gpu = double(p[1] - p[0]) * 1000 / double(g.frequency); g.stamps->Unmap(0, nullptr);
    return {cpu, gpu};
}

// The driver's answer for the game's own vertex shaders, depth only.
static int GameShaders(Gpu& g, const char* path) {
    std::ifstream f{path, std::ios::binary}; const std::vector<char> all{std::istreambuf_iterator<char>{f}, {}};
    D3D12_ROOT_PARAMETER p[19]{}; D3D12_DESCRIPTOR_RANGE r[3]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 64, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16, 0}};
    for (UINT i = 0; i < 16; ++i) { p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[i].Descriptor.ShaderRegister = i; }
    for (UINT i = 0; i < 3; ++i) { p[16 + i].DescriptorTable = {1, &r[i]}; }
    const D3D12_ROOT_SIGNATURE_DESC rs{19, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    ComPtr<ID3DBlob> blob, error; CHECK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)); ComPtr<ID3D12RootSignature> root;
    CHECK(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    size_t plain = 0, viewed = 0, count = 0, lost = 0; double ms[2]{};
    for (size_t at = 0; at + 4 <= all.size();) {
        UINT size{}; memcpy(&size, &all[at], 4); const char* code = &all[at + 4]; at += 4 + size; ++count;
        std::vector<D3D12_INPUT_ELEMENT_DESC> input; UINT parts{}; memcpy(&parts, code + 28, 4);
        for (UINT i = 0; i < parts; ++i) {
            UINT off{}; memcpy(&off, code + 32 + 4 * i, 4); if (memcmp(code + off, "ISG1", 4)) continue;
            const char* sig = code + off + 8; UINT n{}; memcpy(&n, sig, 4);
            for (UINT k = 0; k < n; ++k) { // stream, name, index, system value, component type, register, mask, precision
                UINT e[8]; memcpy(e, sig + 8 + 32 * k, 32); if (e[3]) continue;
                input.push_back({sig + e[1], e[2], e[4] == 1 ? DXGI_FORMAT_R32G32B32A32_UINT : e[4] == 2 ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT, UINT(input.size()), 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
            }
        }
        bool ok[2]{};
        for (int k = 0; k < 2; ++k) {
            struct {
                Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
                Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> input; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
                Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat; Part<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
            } s;
            const D3D12_VIEW_INSTANCE_LOCATION at2[2]{{0, 0}, {1, 0}};
            s.root.value = root.Get(); s.vs.value = {code, size}; s.input.value = {input.data(), UINT(input.size())}; s.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; s.depthFormat.value = DXGI_FORMAT_D32_FLOAT;
            if (k) s.views.value = {2, at2, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING};
            const D3D12_PIPELINE_STATE_STREAM_DESC d{sizeof(s), &s}; ComPtr<ID3D12PipelineState> pso; const auto t = std::chrono::steady_clock::now();
            ok[k] = SUCCEEDED(g.device->CreatePipelineState(&d, IID_PPV_ARGS(&pso))); ms[k] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        }
        plain += ok[0]; viewed += ok[1]; lost += ok[0] && !ok[1];
    }
    printf("game vertex shaders: %zu tried, %zu accepted as they are, %zu accepted with two views, %zu lost; %.2f / %.2f ms each\n", count, plain, viewed, lost, ms[0] / count, ms[1] / count);
    return plain == 0 || lost;
}

#ifndef NO_MAGNIFIED_MAIN
int main(int argc, char** argv) {
    ComPtr<IDXGIFactory6> factory; CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))); ComPtr<IDXGIAdapter1> card; Gpu g;
    CHECK(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&card))); CHECK(D3D12CreateDevice(card.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)));
    const D3D12_COMMAND_QUEUE_DESC qd{}; CHECK(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))); CHECK(g.queue->GetTimestampFrequency(&g.frequency));
    CHECK(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc)));
    CHECK(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc.Get(), nullptr, IID_PPV_ARGS(&g.list))); CHECK(g.list->Close());
    CHECK(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    const D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2}; CHECK(g.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g.queries))); g.stamps = g.Buffer(16, D3D12_HEAP_TYPE_READBACK);
    D3D12_ROOT_PARAMETER rp[2]{}; rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants = {1, 0, 2};
    const D3D12_ROOT_SIGNATURE_DESC rs{2, rp}; ComPtr<ID3DBlob> blob, error; CHECK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
    CHECK(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)));
    g.constants = g.Buffer(sizeof(Constants), D3D12_HEAP_TYPE_UPLOAD);
    const HMODULE dll = LoadLibraryExW(DXC_DLL, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const auto create = dll ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr; if (!create) { puts("no dxcompiler.dll"); return 1; }
    ComPtr<IDxcCompiler3> dxc; CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)));
    const auto vs = Compile(dxc.Get(), L"VSSingle", L"vs_6_6"), ps = Compile(dxc.Get(), L"PS", L"ps_6_6");
    const D3D12_VIEW_INSTANCE_LOCATION at[2]{{0, 0}, {1, 0}}; const D3D12_VIEW_INSTANCING_DESC two{2, at, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING};
    Pipelines single, shared; for (UINT i = 0; i < 16; ++i) { single.push_back(Pipeline(g, vs.Get(), ps.Get(), nullptr, i)); shared.push_back(Pipeline(g, vs.Get(), ps.Get(), &two, i)); }

    Targets a(g, 1), b(g, 1), c(g, 1); int failures = 0;
    for (const Window w : {Window{256, 256}, Window{0, 0}, Window{512, 512}, Window{37, 411}}) {
        Constants m = MakeViews(); // View 1 becomes the window of view 0, as window_projection in QuadViews.hpp.
        const float cx = (2.0f * w.x + kSize) / kEye - 1, cy = 1 - (2.0f * w.y + kSize) / kEye;
        memcpy(m.m[1], m.m[0], sizeof(m.m[0])); for (int row = 0; row < 4; ++row) { m.m[1][row][0] = (m.m[0][row][0] - cx * m.m[0][row][3]) * 2; m.m[1][row][1] = (m.m[0][row][1] - cy * m.m[0][row][3]) * 2; }
        void* p{}; CHECK(g.constants->Map(0, nullptr, &p)); memcpy(p, &m, sizeof(m)); g.constants->Unmap(0, nullptr);
        DrawPair(g, a, single, Way::Projection, w, 400); DrawPair(g, b, single, Way::Magnified, w, 400); DrawPair(g, c, shared, Way::Shared, w, 400);
        const auto want = a.Read(g), magnified = b.Read(g), got = c.Read(g); size_t apart = 0, edge = 0, lit[2]{}; double depth = 0;
        const size_t half = want.size() / 2, pitch = ((kEye * 4 + 255) & ~255u) / 4;
        for (UINT y = 0; y < kEye; ++y) for (UINT x = 0; x < kSize; ++x) {
            const size_t i = y * pitch + x; apart += got[i] != magnified[i] || got[half + i] != magnified[half + i]; lit[y >= kSize] += got[i] != 0;
            if (want[i] != got[i]) ++edge; else { float d0, d1; memcpy(&d0, &want[half + i], 4); memcpy(&d1, &got[half + i], 4); depth = (std::max)(depth, double(std::fabs(d0 - d1))); }
        }
        const bool ok = !apart && lit[0] > 1000 && lit[1] > 1000 && edge * 1000 < size_t(kSize) * kEye; failures += !ok;
        printf("window %u,%u: one draw against two: %zu wrong; against a real inner projection: %zu of %u pixels show another object, depth within %.2g; lit %zu %zu: %s\n", w.x, w.y, apart, edge, kSize * kEye, depth, lit[0], lit[1], ok ? "ok" : "WRONG");
    }
    std::vector<double> cpu[2], gpu[2];
    for (int i = 0; i < 40; ++i) for (int k = 0; k < 2; ++k) { const auto t = DrawPair(g, a, k ? shared : single, k ? Way::Shared : Way::Projection, {256, 256}, 4000); if (i >= 8) { cpu[k].push_back(t.cpuMs); gpu[k].push_back(t.gpuMs); } }
    const auto mid = [](std::vector<double>& v) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
    printf("4000 meshes in two views, median of 32: record CPU %.3f -> %.3f ms, GPU %.3f -> %.3f ms\n", mid(cpu[0]), mid(cpu[1]), mid(gpu[0]), mid(gpu[1]));
    if (argc > 1) failures += GameShaders(g, argv[1]);
    return failures ? 1 : 0;
}
#endif
