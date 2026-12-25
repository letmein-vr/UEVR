// Patches pixel shaders with src/mods/vr/DxilViewPatch.hpp, checks the result with Microsoft's validator, and
// checks on the card that the inner view of a shared draw sees the outer view's pixel positions.
// Usage: probe [file of pixel shaders: u32 size, DXBC container, ...]
#define NO_MAGNIFIED_MAIN
#include "magnified_viewport_probe.cpp"
#include <map>
#include "../../src/mods/vr/DxilViewPatch.hpp"

struct Dxc {
    ComPtr<IDxcCompiler3> compiler; ComPtr<IDxcAssembler> assembler; ComPtr<IDxcOptimizer> optimizer; ComPtr<IDxcValidator> validator; ComPtr<IDxcUtils> utils;
    std::string error;
    ComPtr<IDxcBlob> Patch(const void* code, size_t size, uint32_t* reads) {
        error.clear(); const DxcBuffer in{code, size, 0}; ComPtr<IDxcResult> r; ComPtr<IDxcBlobUtf8> text;
        if (FAILED(compiler->Disassemble(&in, IID_PPV_ARGS(&r))) || FAILED(r->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr)) || !text) { error = "disassemble"; return {}; }
        const auto patched = uevr::quad_views::dxil::patch_pixel_shader({text->GetStringPointer(), text->GetStringLength()}); *reads = patched.reads;
        if (patched.error) { error = patched.error; return {}; }
        if (!patched.reads) return {};
        ComPtr<IDxcBlobEncoding> source, log; CHECK(utils->CreateBlob(patched.text.data(), UINT(patched.text.size()), DXC_CP_UTF8, &source));
        ComPtr<IDxcOperationResult> made; ComPtr<IDxcBlob> bitcode, optimized, container; HRESULT hr{};
        const auto why = [&](IDxcOperationResult* o, const char* step) { ComPtr<IDxcBlobEncoding> e; o->GetErrorBuffer(&e); error = std::string(step) + ": " + (e ? std::string((const char*)e->GetBufferPointer(), (std::min)(e->GetBufferSize(), size_t(200))) : ""); };
        CHECK(assembler->AssembleToContainer(source.Get(), &made)); made->GetStatus(&hr); if (FAILED(hr)) { why(made.Get(), "assemble"); return {}; }
        CHECK(made->GetResult(&container));
        CHECK(validator->Validate(container.Get(), DxcValidatorFlags_InPlaceEdit, &made)); made->GetStatus(&hr); if (FAILED(hr)) { why(made.Get(), "validate"); return {}; }
        return container;
    }
};

static const char kPositionShader[] = R"(
struct In { float4 pos : SV_Position; nointerpolation uint id : ID; };
uint main(In i) : SV_Target { return uint(round(i.pos.x * 4)) | uint(round(i.pos.y * 4)) << 16 | 0x80000000u; }
)";

int main(int argc, char** argv) {
    const HMODULE dll = LoadLibraryExW(DXC_DLL, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    const auto create = dll ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr; if (!create) { puts("no dxcompiler.dll"); return 1; }
    Dxc dxc; CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc.compiler))); CHECK(create(CLSID_DxcAssembler, IID_PPV_ARGS(&dxc.assembler)));
    CHECK(create(CLSID_DxcOptimizer, IID_PPV_ARGS(&dxc.optimizer))); CHECK(create(CLSID_DxcValidator, IID_PPV_ARGS(&dxc.validator))); CHECK(create(CLSID_DxcUtils, IID_PPV_ARGS(&dxc.utils)));
    int failures = 0;

    if (argc > 1) { // The game's shaders.
        std::ifstream f{argv[1], std::ios::binary}; const std::vector<char> all{std::istreambuf_iterator<char>{f}, {}}; size_t count = 0, good = 0; std::map<std::string, int> why; std::vector<double> ms;
        for (size_t at = 0; at + 4 <= all.size();) {
            UINT size{}; memcpy(&size, &all[at], 4); const char* code = &all[at + 4]; at += 4 + size; ++count; uint32_t reads{};
            const auto t = std::chrono::steady_clock::now(); const auto out = dxc.Patch(code, size, &reads); ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
            if (out) ++good; else ++why[dxc.error.empty() ? "nothing to patch" : dxc.error.substr(0, 170)];
        }
        std::sort(ms.begin(), ms.end()); printf("game pixel shaders: %zu tried, %zu patched and valid; median %.1f ms, slowest %.1f ms\n", count, good, ms[ms.size() / 2], ms.back());
        for (const auto& [w, n] : why) printf("  %d: %s\n", n, w.c_str());
        failures += good != count;
    }

    ComPtr<IDXGIFactory6> factory; CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))); ComPtr<IDXGIAdapter1> card; Gpu g;
    CHECK(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&card))); CHECK(D3D12CreateDevice(card.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)));
    const D3D12_COMMAND_QUEUE_DESC qd{}; CHECK(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))); CHECK(g.queue->GetTimestampFrequency(&g.frequency));
    CHECK(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc))); CHECK(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc.Get(), nullptr, IID_PPV_ARGS(&g.list))); CHECK(g.list->Close());
    CHECK(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    D3D12_ROOT_PARAMETER rp[3]{}; rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].ParameterType = rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants = {1, 0, 2}; rp[2].Constants = {0, uevr::quad_views::dxil::PATCH_SPACE, 4}; rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC rs{3, rp}; ComPtr<ID3DBlob> blob, error; CHECK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
    CHECK(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.root)));
    g.constants = g.Buffer(sizeof(Constants), D3D12_HEAP_TYPE_UPLOAD); { const Constants c = MakeViews(); void* p{}; CHECK(g.constants->Map(0, nullptr, &p)); memcpy(p, &c, sizeof(c)); }
    const auto vs = Compile(dxc.compiler.Get(), L"VSSingle", L"vs_6_6");
    const DxcBuffer source{kPositionShader, sizeof(kPositionShader) - 1, DXC_CP_UTF8}; const wchar_t* args[]{L"-E", L"main", L"-T", L"ps_6_6"}; ComPtr<IDxcResult> r; ComPtr<IDxcBlob> plain;
    CHECK(dxc.compiler->Compile(&source, args, 4, nullptr, IID_PPV_ARGS(&r))); CHECK(r->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&plain), nullptr));
    uint32_t reads{}; const auto patched = dxc.Patch(plain->GetBufferPointer(), plain->GetBufferSize(), &reads); if (!patched) { printf("own shader: %s\n", dxc.error.c_str()); return 1; }
    const D3D12_VIEW_INSTANCE_LOCATION at[2]{{0, 0}, {1, 0}}; const D3D12_VIEW_INSTANCING_DESC two{2, at, D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING};
    for (const bool use : {true, false}) { // Without the patch the inner view must be wrong, or this proves nothing.
        const auto pso = Pipeline(g, vs.Get(), use ? patched.Get() : plain.Get(), &two, 0); Targets t(g, 1); const Window w{137, 411};
        g.Begin(); auto* l = g.list.Get(); t.Clear(g); l->SetGraphicsRootSignature(g.root.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l->SetPipelineState(pso.Get());
        D3D12_VIEWPORT v[2]; D3D12_RECT s[2]; Rects(w, true, v, s); l->RSSetViewports(2, v); l->RSSetScissorRects(2, s); l->SetViewInstanceMask(3);
        const float map[4]{0.5f, 0.5f, w.x * 0.5f, (float(w.y) - kSize) * 0.5f}; // Inner pixel to outer pixel.
        l->SetGraphicsRoot32BitConstants(2, 4, map, 0); l->SetGraphicsRootConstantBufferView(0, g.constants->GetGPUVirtualAddress());
        for (UINT o = 0; o < 400; ++o) { const UINT values[2]{o, 0}; l->SetGraphicsRoot32BitConstants(1, 2, values, 0); l->DrawInstanced(kVertices, 1, 0, 0); }
        t.Move(g, false); g.Run(); const auto got = t.Read(g); const size_t pitch = ((kEye * 4 + 255) & ~255u) / 4; size_t wrong[2]{}, lit[2]{};
        for (UINT y = 0; y < kEye; ++y) for (UINT x = 0; x < kSize; ++x) {
            const uint32_t value = got[y * pitch + x]; if (!value) continue; const int inner = y >= kSize; ++lit[inner];
            const float px = inner ? (x + 0.5f + w.x) * 0.5f : x + 0.5f, py = inner ? (y - kSize + 0.5f + w.y) * 0.5f : y + 0.5f;
            wrong[inner] += std::fabs((value & 0x7FFF) / 4.0f - px) > 0.26f || std::fabs((value >> 16 & 0x7FFF) / 4.0f - py) > 0.26f;
        }
        const bool ok = lit[0] > 1000 && lit[1] > 1000 && !wrong[0] && (use ? !wrong[1] : wrong[1] > 1000); failures += !ok;
        printf("%s: outer %zu of %zu wrong, inner %zu of %zu wrong: %s\n", use ? "patched" : "not patched", wrong[0], lit[0], wrong[1], lit[1], ok ? "as expected" : "WRONG");
    }
    return failures ? 1 : 0;
}
