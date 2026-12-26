#pragma once
// Makes a two-view twin of each of the game's pipelines that a shared pass draws with (DxilCameraPatch.hpp), on threads
// of its own. Until a twin is ready, and for the few that cannot be made, PairedDraws.hpp draws once per view.
#include <windows.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "DxilCameraPatch.hpp"

namespace uevr::quad_views {
// Everything a graphics pipeline is made of, owned by value.
struct PipelineRecipe {
    ID3D12RootSignature* root{}; // Only to compare. Null: not known.
    std::string vs{}, ps{};
    std::vector<D3D12_INPUT_ELEMENT_DESC> input{};
    std::deque<std::string> names{}; // What input[i].SemanticName points at.
    D3D12_BLEND_DESC blend{};
    UINT sample_mask{};
    D3D12_RASTERIZER_DESC raster{};
    D3D12_DEPTH_STENCIL_DESC1 depth{};
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip{};
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology{};
    D3D12_RT_FORMAT_ARRAY targets{};
    DXGI_FORMAT dsv{};
    DXGI_SAMPLE_DESC sample{1, 0};
};

// Takes a shader apart, has it changed and puts it together again. One per thread.
struct ShaderPatcher {
    template <class T> using Com = Microsoft::WRL::ComPtr<T>;
    Com<IDxcCompiler3> compiler{};
    Com<IDxcAssembler> assembler{};
    Com<IDxcValidator> validator{};
    Com<IDxcUtils> utils{};
    bool make(DxcCreateInstanceProc create) {
        return SUCCEEDED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) && SUCCEEDED(create(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler))) &&
            SUCCEEDED(create(CLSID_DxcValidator, IID_PPV_ARGS(&validator))) && SUCCEEDED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
    }
    // The changed shader; `code` itself when nothing had to change. Empty: `error` says why not.
    template <class Change> std::string patch(const std::string& code, std::string& error, Change&& change) {
        const DxcBuffer in{code.data(), code.size(), 0};
        Com<IDxcResult> result{};
        Com<IDxcBlobUtf8> text{};
        if (FAILED(compiler->Disassemble(&in, IID_PPV_ARGS(&result))) || FAILED(result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&text), nullptr)) || text == nullptr) { error = "not readable"; return {}; }
        dxil::CameraPatch patched{};
        try { patched = change(std::string_view{text->GetStringPointer(), text->GetStringLength()}); } catch (const std::exception&) { error = "unexpected shader"; return {}; }
        if (patched.error != nullptr) { error = patched.error; return {}; }
        if (patched.reads == 0) { return code; }
        Com<IDxcBlobEncoding> source{};
        Com<IDxcOperationResult> step{};
        Com<IDxcBlob> made{};
        HRESULT status{E_FAIL};
        if (FAILED(utils->CreateBlob(patched.text.data(), UINT32(patched.text.size()), DXC_CP_UTF8, &source)) || FAILED(assembler->AssembleToContainer(source.Get(), &step)) ||
            FAILED(step->GetStatus(&status)) || FAILED(status) || FAILED(step->GetResult(&made))) { error = "not assembled"; return {}; }
        status = E_FAIL;
        if (FAILED(validator->Validate(made.Get(), DxcValidatorFlags_InPlaceEdit, &step)) || FAILED(step->GetStatus(&status)) || FAILED(status)) { error = "not valid"; return {}; }
        return {static_cast<const char*>(made->GetBufferPointer()), made->GetBufferSize()};
    }
};

class PipelineTwins {
public:
    // Finds the recipe of one of the game's pipelines; called on the worker threads, one at a time.
    using Source = std::function<std::optional<PipelineRecipe>(ID3D12PipelineState*)>;
    struct Counts { uint32_t made{}, refused{}, waiting{}; };

    ~PipelineTwins() { stop(); }

    bool start(ID3D12Device* device, Source source) {
        std::scoped_lock _{m_mutex};
        if (!m_threads.empty()) { return true; }
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        if (device == nullptr || FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device))) ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
            options.ViewInstancingTier == D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED) { m_why = "the graphics card or driver has no view instancing"; return false; }
        if (!load_compiler()) { m_why = "dxcompiler.dll was not found"; return false; }
        m_source = std::move(source);
        m_stop = false;
        for (int i = 0; i < THREADS; ++i) { m_threads.emplace_back([this] { work(); }); }
        m_ready = true;
        return true;
    }
    void stop() {
        m_ready = false;
        { std::scoped_lock _{m_mutex}; m_stop = true; }
        m_wake.notify_all();
        for (auto& t : m_threads) { t.join(); }
        m_threads.clear();
    }
    // Forgets everything. Only when the graphics card is done with the twins too.
    void clear() {
        stop();
        for (auto& slot : m_slots) {
            if (auto* const twin = slot.twin.exchange(nullptr)) { twin->Release(); }
            if (auto* const pipeline = slot.pipeline.exchange(nullptr)) { pipeline->Release(); }
        }
        for (const auto& job : m_queue) { job.root->Release(); }
        m_queue.clear();
        m_device.Reset();
        m_source = {};
        m_asked = m_made = m_refused = 0;
    }
    void set_enabled(bool enabled) { m_enabled = enabled; }
    bool running() const { return m_ready.load(std::memory_order_relaxed); }
    const char* why() const { return m_why; }
    Counts counts() const { return {m_made.load(), m_refused.load(), m_asked.load() - m_made.load() - m_refused.load()}; }
    std::string take_error() { std::scoped_lock _{m_mutex}; return std::exchange(m_error, {}); }

    // Any thread that records. Null: none yet, or never. `ask`: have it made.
    ID3D12PipelineState* find(ID3D12PipelineState* pipeline, ID3D12RootSignature* root, bool ask) {
        if (pipeline == nullptr || !m_ready.load(std::memory_order_acquire) || !m_enabled.load(std::memory_order_relaxed)) { return nullptr; }
        for (size_t i = 0, at = size_t(uint64_t(uintptr_t(pipeline)) * 0x9E3779B97F4A7C15ull >> 40) % SLOTS; i < 64; ++i, at = (at + 1) % SLOTS) {
            auto& slot = m_slots[at];
            auto* seen = slot.pipeline.load(std::memory_order_acquire);
            if (seen == pipeline) { return slot.twin.load(std::memory_order_acquire); }
            if (seen != nullptr) { continue; }
            if (!ask || root == nullptr) { return nullptr; }
            if (!slot.pipeline.compare_exchange_strong(seen, pipeline)) { if (seen == pipeline) { return nullptr; } continue; }
            pipeline->AddRef(); // Kept, so that its address can never come to mean another pipeline.
            root->AddRef();
            m_asked.fetch_add(1);
            { std::scoped_lock _{m_mutex}; m_queue.push_back({&slot, pipeline, root}); }
            m_wake.notify_one();
            return nullptr;
        }
        return nullptr;
    }

    // Loads dxcompiler.dll. Null: not found.
    DxcCreateInstanceProc compiler() { return load_compiler() ? m_create : nullptr; }

private:
    static constexpr int THREADS = 3;
    static constexpr size_t SLOTS = 16381;
    struct Slot { std::atomic<ID3D12PipelineState*> pipeline{}, twin{}; };
    struct Job { Slot* slot{}; ID3D12PipelineState* pipeline{}; ID3D12RootSignature* root{}; };
    template <class T> using Com = Microsoft::WRL::ComPtr<T>;

    template <class T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE K> struct alignas(void*) Part { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{K}; T value{}; };
    struct Stream {
        Part<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root;
        Part<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        Part<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        Part<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend;
        Part<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK> sample_mask;
        Part<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> raster;
        Part<D3D12_DEPTH_STENCIL_DESC1, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1> depth;
        Part<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> input;
        Part<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE> strip;
        Part<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topology;
        Part<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> targets;
        Part<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> dsv;
        Part<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC> sample;
        Part<D3D12_VIEW_INSTANCING_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING> views;
    };

    std::string make(ShaderPatcher& compiler, const Job& job, ID3D12PipelineState** out) {
        std::optional<PipelineRecipe> recipe{};
        for (int tries = 0; tries < 8 && !recipe && !m_stop; ++tries) { // The engine may not have finished adding it.
            if (tries > 0) { Sleep(100); }
            std::scoped_lock _{m_source_mutex};
            recipe = m_source(job.pipeline);
            if (recipe && recipe->root != nullptr && recipe->root != job.root) { recipe.reset(); } // Another pipeline's.
        }
        if (!recipe) { return "no recipe"; }
        std::string error{};
        const auto shader = [&](const std::string& code) -> const std::string* {
            { std::scoped_lock _{m_mutex}; if (const auto found = m_shaders.find(code); found != m_shaders.end()) { return &found->second; } }
            auto patched = compiler.patch(code, error, [](std::string_view text) { return dxil::patch_camera_reads(text); });
            std::scoped_lock _{m_mutex};
            return patched.empty() ? nullptr : &m_shaders.try_emplace(code, std::move(patched)).first->second; // Never removed.
        };
        const auto* const vs = shader(recipe->vs);
        if (vs == nullptr) { return "vertex shader " + error; }
        const std::string* ps{};
        if (!recipe->ps.empty() && (ps = shader(recipe->ps)) == nullptr) { return "pixel shader " + error; }
        Stream s{};
        s.root.value = job.root;
        s.vs.value = {vs->data(), vs->size()};
        if (ps != nullptr) { s.ps.value = {ps->data(), ps->size()}; }
        s.blend.value = recipe->blend;
        s.sample_mask.value = recipe->sample_mask;
        s.raster.value = recipe->raster;
        s.depth.value = recipe->depth;
        s.input.value = {recipe->input.data(), UINT(recipe->input.size())};
        s.strip.value = recipe->strip;
        s.topology.value = recipe->topology;
        s.targets.value = recipe->targets;
        s.dsv.value = recipe->dsv;
        s.sample.value = recipe->sample;
        static constexpr D3D12_VIEW_INSTANCE_LOCATION at[2]{{0, 0}, {1, 0}}; // Each view to a viewport of its own.
        s.views.value = {2, at, D3D12_VIEW_INSTANCING_FLAG_NONE};
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(s), &s};
        return SUCCEEDED(m_device->CreatePipelineState(&desc, IID_PPV_ARGS(out))) ? std::string{} : "the driver refused it";
    }
    void work() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ShaderPatcher compiler{};
        const bool usable = compiler.make(m_create);
        for (;;) {
            Job job{};
            {
                std::unique_lock lock{m_mutex};
                m_wake.wait(lock, [&] { return m_stop || !m_queue.empty(); });
                if (m_stop) { return; }
                job = m_queue.front();
                m_queue.pop_front();
            }
            ID3D12PipelineState* twin{};
            auto error = usable ? make(compiler, job, &twin) : std::string{"no compiler"};
            job.root->Release();
            if (twin != nullptr) {
                job.slot->twin.store(twin, std::memory_order_release); // Lives as long as the game: lists may still use it.
                m_made.fetch_add(1);
            } else {
                m_refused.fetch_add(1);
                std::scoped_lock _{m_mutex};
                m_error = std::move(error);
            }
        }
    }
    bool load_compiler() {
        if (m_create != nullptr) { return true; }
        std::vector<std::filesystem::path> places{};
        wchar_t path[MAX_PATH]{};
        HMODULE self{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&load_flags, &self) && GetModuleFileNameW(self, path, MAX_PATH)) {
            places.push_back(std::filesystem::path{path}.parent_path());
        }
        std::error_code ec{};
        std::vector<std::filesystem::path> kits{};
        for (const auto& kit : std::filesystem::directory_iterator{L"C:\\Program Files (x86)\\Windows Kits\\10\\bin", ec}) { kits.push_back(kit.path() / "x64"); }
        std::sort(kits.rbegin(), kits.rend()); // Newest first.
        places.insert(places.end(), kits.begin(), kits.end());
        for (const auto& place : places) {
            const auto file = place / "dxcompiler.dll";
            if (!std::filesystem::exists(file, ec)) { continue; }
            const auto dll = LoadLibraryExW(file.c_str(), nullptr, load_flags);
            m_create = dll != nullptr ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance")) : nullptr;
            if (ShaderPatcher test{}; m_create != nullptr && test.make(m_create)) { return true; }
            m_create = nullptr;
        }
        return false;
    }
    static inline const DWORD load_flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;

    std::mutex m_mutex{}, m_source_mutex{};
    std::condition_variable m_wake{};
    std::vector<std::thread> m_threads{};
    std::atomic<bool> m_stop{}, m_ready{}, m_enabled{true};
    std::atomic<uint32_t> m_asked{}, m_made{}, m_refused{};
    const char* m_why{""};
    std::string m_error{};
    Com<ID3D12Device2> m_device{};
    DxcCreateInstanceProc m_create{};
    Source m_source{};
    std::deque<Job> m_queue{};
    std::map<std::string, std::string> m_shaders{};
    std::array<Slot, SLOTS> m_slots{};
};
} // namespace uevr::quad_views
