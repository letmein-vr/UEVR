// Rebuilds a game's pipelines for view instancing: patches their shaders with src/mods/vr/DxilCameraPatch.hpp, has
// Microsoft's validator check them, and has the driver make the pipelines.
// Usage: probe <pipelines.bin> [threads]
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib, "d3d12")
#pragma comment(lib, "dxgi")
#include "../../src/mods/vr/DxilCameraPatch.hpp"
using Microsoft::WRL::ComPtr;
struct Entry { const uint8_t* recipe; std::string_view part[5]; }; // vs, ps, gs, root signature, input elements
struct Made { std::string code; uint32_t reads{}; std::string error; };
template <class T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE K> struct alignas(void*) Sub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = K; T v{}; };
struct Stream {
    Sub<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root; Sub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs; Sub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
    Sub<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend; Sub<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK> mask; Sub<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> raster;
    Sub<D3D12_DEPTH_STENCIL_DESC1, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1> depth; Sub<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> input; Sub<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE> strip;
    Sub<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topology; Sub<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> targets; Sub<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> dsv;
    Sub<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC> sample; Sub<D3D12_VIEW_INSTANCING_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING> views;
};
template <class T> void take(T& out, const uint8_t* recipe, size_t at) { memcpy(&out, recipe + at, sizeof(T)); }
int main(int argc, char** argv) { setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 1;
    std::ifstream f{argv[1], std::ios::binary}; const std::string all{std::istreambuf_iterator<char>{f}, {}}; std::vector<Entry> entries; size_t at = 4;
    for (uint32_t i = 0, n = *reinterpret_cast<const uint32_t*>(all.data()); i < n; ++i) {
        Entry e{reinterpret_cast<const uint8_t*>(all.data() + at)}; at += 0x300;
        for (auto& p : e.part) { uint32_t size; memcpy(&size, all.data() + at, 4); p = {all.data() + at + 4, size}; at += 4 + size; }
        UINT targets, dsv; take(targets, e.recipe, 0x248); take(dsv, e.recipe, 0x24C);
        if (dsv == DXGI_FORMAT_D32_FLOAT_S8X24_UINT && (targets == 0 || targets >= 5) && e.part[2].empty()) entries.push_back(e);
    }
    const HMODULE dll = LoadLibraryExW(DXC_DLL, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS); const auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance"));
    ComPtr<IDXGIFactory6> factory; CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)); ComPtr<IDXGIAdapter1> card; factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&card));
    ComPtr<ID3D12Device2> device; if (FAILED(D3D12CreateDevice(card.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return 1;
    std::map<std::string_view, Made> shaders; for (const auto& e : entries) for (int k = 0; k < 2; ++k) if (!e.part[k].empty()) shaders[e.part[k]];
    std::vector<std::pair<const std::string_view, Made>*> work; for (auto& s : shaders) work.push_back(&s);
    const unsigned threads = argc > 2 ? atoi(argv[2]) : 6; std::atomic<size_t> next{}; const auto t0 = std::chrono::steady_clock::now();
    const auto run = [&](auto&& body) { std::vector<std::thread> t; for (unsigned i = 0; i < threads; ++i) t.emplace_back(body); for (auto& x : t) x.join(); };
    const auto seconds = [&](auto since) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count(); };
    run([&] {
        ComPtr<IDxcCompiler3> compiler; ComPtr<IDxcAssembler> assembler; ComPtr<IDxcValidator> validator; ComPtr<IDxcUtils> utils;
        create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)); create(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler)); create(CLSID_DxcValidator, IID_PPV_ARGS(&validator)); create(CLSID_DxcUtils, IID_PPV_ARGS(&utils));
        for (size_t i; (i = next++) < work.size();) {
            auto& [code, made] = *work[i]; const DxcBuffer in{code.data(), code.size(), 0}; ComPtr<IDxcResult> r; ComPtr<IDxcBlobUtf8> text;
            if (FAILED(compiler->Disassemble(&in, IID_PPV_ARGS(&r))) || FAILED(r->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr)) || !text) { made.error = "disassemble"; continue; }
            uevr::quad_views::dxil::CameraPatch p{}; try { p = uevr::quad_views::dxil::patch_camera_reads({text->GetStringPointer(), text->GetStringLength()}); } catch (const std::exception& x) { made.error = std::string("exception: ") + x.what(); continue; } made.reads = p.reads;
            if (p.error) { made.error = p.error; continue; }
            if (!p.reads) { made.code = code; continue; }
            ComPtr<IDxcBlobEncoding> source; utils->CreateBlob(p.text.data(), UINT(p.text.size()), DXC_CP_UTF8, &source); ComPtr<IDxcOperationResult> o; ComPtr<IDxcBlob> container; HRESULT hr{};
            const auto why = [&](const char* step) { ComPtr<IDxcBlobEncoding> e; o->GetErrorBuffer(&e); made.error = std::string(step) + (e ? std::string((const char*)e->GetBufferPointer(), std::min(e->GetBufferSize(), size_t(300))) : ""); };
            assembler->AssembleToContainer(source.Get(), &o); o->GetStatus(&hr); if (FAILED(hr)) { why("assemble: "); continue; } o->GetResult(&container);
            validator->Validate(container.Get(), DxcValidatorFlags_InPlaceEdit, &o); o->GetStatus(&hr); if (FAILED(hr)) { why("validate: "); continue; }
            made.code.assign((const char*)container->GetBufferPointer(), container->GetBufferSize());
        }
    });
    std::map<std::string, int> why; size_t good{}, camera{}; for (auto* w : work) { if (w->second.error.empty()) { ++good; camera += w->second.reads != 0; } else ++why[w->second.error]; }
    printf("shaders: %zu, right for two views %zu (%zu read the camera), %.1f s on %u threads\n", work.size(), good, camera, seconds(t0), threads); for (const auto& [w, n] : why) printf("  %d: %s\n", n, w.c_str());
    std::atomic<size_t> made{}, plain{}, skipped{}; std::mutex lock; std::map<std::string, int> refused; next = 0; const auto t1 = std::chrono::steady_clock::now();
    run([&] {
        for (size_t i; (i = next++) < entries.size();) {
            const auto& e = entries[i]; const auto &vs = shaders[e.part[0]], *ps = e.part[1].empty() ? nullptr : &shaders[e.part[1]];
            if (!vs.error.empty() || (ps && !ps->error.empty())) { ++skipped; continue; }
            ComPtr<ID3D12RootSignature> root; if (FAILED(device->CreateRootSignature(0, e.part[3].data(), e.part[3].size(), IID_PPV_ARGS(&root)))) { std::scoped_lock _{lock}; ++refused["root signature"]; continue; }
            std::vector<D3D12_INPUT_ELEMENT_DESC> input(e.part[4].size() / 64); for (size_t k = 0; k < input.size(); ++k) { memcpy(&input[k], e.part[4].data() + k * 64 + 32, 32); input[k].SemanticName = e.part[4].data() + k * 64; }
            Stream s; s.root.v = root.Get(); s.vs.v = {vs.code.data(), vs.code.size()}; if (ps) s.ps.v = {ps->code.data(), ps->code.size()};
            take(s.blend.v, e.recipe, 0x60); take(s.mask.v, e.recipe, 0x1A8); take(s.raster.v, e.recipe, 0x1AC); take(s.depth.v, e.recipe, 0x1D8); s.input.v = {input.data(), UINT(input.size())}; take(s.strip.v, e.recipe, 0x220); take(s.topology.v, e.recipe, 0x224);
            take(s.targets.v, e.recipe, 0x228); take(s.dsv.v, e.recipe, 0x24C); take(s.sample.v, e.recipe, 0x250);
            const D3D12_VIEW_INSTANCE_LOCATION at[2]{{0, 0}, {1, 0}}; s.views.v = {2, at, D3D12_VIEW_INSTANCING_FLAG_NONE};
            D3D12_PIPELINE_STATE_STREAM_DESC d{sizeof(s), &s}; ComPtr<ID3D12PipelineState> pso; const HRESULT hr = device->CreatePipelineState(&d, IID_PPV_ARGS(&pso));
            if (SUCCEEDED(hr)) { ++made; continue; }
            s.vs.v = {e.part[0].data(), e.part[0].size()}; if (ps) s.ps.v = {e.part[1].data(), e.part[1].size()}; s.views.v = {};
            const bool original = SUCCEEDED(device->CreatePipelineState(&d, IID_PPV_ARGS(&pso))); char b[90]; snprintf(b, sizeof b, "%08lx (the game's own: %s)", hr, original ? "accepted" : "refused too"); std::scoped_lock _{lock}; ++refused[b];
        }
    });
    printf("pipelines: %zu, made for two views %zu, left out %zu, %.1f s\n", entries.size(), made.load(), skipped.load(), seconds(t1)); for (const auto& [w, n] : refused) printf("  %d: %s\n", n, w.c_str());
    return made == entries.size() ? 0 : 1;
}
