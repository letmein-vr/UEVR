#pragma once
// One run of each Nanite material for all views. The engine can start a material's job once for the whole picture, but its
// shaders would then read the first view's camera for every pixel. This makes a twin of each of them that finds each
// pixel's own camera (DxilMaterialPatch.hpp), on threads of its own, and says when the engine's whole list has its twins:
// a job without one would shade the other views' pixels wrongly, so until then each view gets a run of its own.
//
// The engine's list (FNaniteShadingCommands) is read on the render thread, where it is built and waited for. Its compute
// pipelines (FD3D12PipelineStateCacheBase::LowLevelComputePipelineStateCache) belong to other threads and are only read
// through a call that fails instead of crashing; an entry counts only when it names the very code a twin was made from.
#include <windows.h>
#include <intrin.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <optional>
#include <unordered_map>
#include <vector>

#include "DxilMaterialPatch.hpp"
#include "PipelineTwins.hpp"

namespace uevr::quad_views {
class MaterialTwins {
public:
    // Where things lie in the game's objects.
    static constexpr size_t LIST_COUNT = 4, LIST_DATA = 24, LIST_NUM = 32, LIST_SETUP = 72, LIST_BUILD = 80; // FNaniteShadingCommands
    static constexpr size_t JOB = 40, JOB_MATERIAL = 0, MATERIAL_SHADER = 40;                                // FNaniteShadingCommand, FNaniteShadingPipeline
    static constexpr size_t SHADER_CODE = 0xA8, SHADER_SIZE = 0xB0, SHADER_ROOT = 0xE0, ROOT_OBJECT = 8;      // FD3D12ComputeShader, FD3D12RootSignature
    static constexpr size_t DEVICE_ADAPTER = 0x10, ADAPTER_PIPELINES = 0x318, LIST_PLACES = 0x10;            // As in Stalker2Pipelines.hpp
    static constexpr size_t ENTRY = 0x70, ENTRY_ROOT = 0x08, ENTRY_CODE = 0x10, ENTRY_HASH = 0x40, ENTRY_OBJECT = 0x60, PIPELINE_OBJECT = 0x20;
    using Hash = std::array<uint8_t, 16>; // The one inside each shader's code.
    struct Counts { uint32_t made{}, refused{}, waiting{}, unknown{}, wait_us{}, look_us{}, changed{}; }; // The last three: a frame on average, since the last question.

    // `device`: the engine's device object. `compiler`: from PipelineTwins. Render thread.
    bool start(ID3D12Device* device, const void* engine_device, DxcCreateInstanceProc compiler) {
        if (m_started) { return true; }
        const auto adapter = read<uintptr_t>(uintptr_t(engine_device) + DEVICE_ADAPTER);
        if (device == nullptr || compiler == nullptr || adapter == 0) { return false; }
        m_device = device;
        m_pipelines = adapter + ADAPTER_PIPELINES;
        m_create = compiler;
        for (int i = 0; i < THREADS; ++i) { std::thread{[this] { work(); }}.detach(); } // Like everything here they live as long as the game.
        return m_started = true;
    }

    // Render thread, once per frame, before the materials' pass is set up. `wait`: the engine's wait for one of its tasks.
    template <class Wait> bool ready(const void* list, Wait&& wait) {
        if (!m_started || list == nullptr || field<int32_t>(list, LIST_COUNT) <= 0) { return false; }
        // The engine builds it anew every frame, on tasks that may still run.
        const auto start = __rdtsc();
        for (const auto task : {LIST_SETUP, LIST_BUILD}) { if (auto* const t = field<void*>(list, task)) { wait(t); } }
        const auto waited = __rdtsc();
        const bool known = take_list(list);
        m_wait += waited - start;
        m_look += __rdtsc() - waited;
        ++m_frames;
        if (!known) { return false; }
        return m_missing.empty();
    }
    Counts counts() { // Render thread.
        const auto frames = std::max<uint64_t>(m_frames, 1);
        const Counts result{m_made.load(), m_refused.load(), m_asked.load() - m_made.load() - m_refused.load(), m_unknown.load(), uint32_t(m_wait / frames / 4700), uint32_t(m_look / frames / 4700), uint32_t(m_changed / frames)};
        m_wait = m_look = m_changed = m_frames = 0;
        return result;
    }
    std::string take_error() { std::scoped_lock _{m_mutex}; return std::exchange(m_error, {}); }

    // Any thread that records: the twin of one of the game's pipelines. `search`: look an unknown one up in the engine's list,
    // which takes about 0.1 ms, once for each pipeline.
    ID3D12PipelineState* find(ID3D12PipelineState* pipeline, bool search) {
        if (pipeline == nullptr) { return nullptr; }
        auto* slot = slot_of(pipeline);
        if (slot != nullptr && slot->pipeline.load(std::memory_order_acquire) == pipeline) { return slot->twin.load(std::memory_order_acquire); }
        if (!search) { return nullptr; }
        std::scoped_lock _{m_find_mutex};
        slot = slot_of(pipeline);
        if (slot == nullptr) { return nullptr; }
        if (slot->pipeline.load() == pipeline) { return slot->twin.load(); }
        const auto found = look_up(pipeline);
        if (!found) { m_unknown.fetch_add(1); return nullptr; }
        ID3D12PipelineState* twin{};
        { std::scoped_lock lock{m_mutex}; if (const auto at = m_twins.find(*found); at != m_twins.end() && at->second.state == READY) { twin = at->second.pipeline.Get(); } }
        if (twin == nullptr) { m_unknown.fetch_add(1); return nullptr; }
        pipeline->AddRef(); // Kept, so that its address can never come to mean another pipeline.
        slot->twin.store(twin, std::memory_order_release);
        slot->pipeline.store(pipeline, std::memory_order_release);
        return twin;
    }

private:
    static constexpr uint32_t LOOK_TURNS = 64;
    static constexpr int THREADS = 3;
    static constexpr size_t SLOTS = 4093;
    enum State : int { WAITING, READY, REFUSED };
    struct Key { Hash hash{}; ID3D12RootSignature* root{}; auto operator<=>(const Key&) const = default; };
    struct Twin { std::atomic<int> state{WAITING}; Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline{}; };
    struct Job { Twin* twin{}; std::string code{}; Microsoft::WRL::ComPtr<ID3D12RootSignature> root{}; };
    struct Slot { std::atomic<ID3D12PipelineState*> pipeline{}, twin{}; };

    template <class T> static T field(const void* at, size_t offset) { T value{}; std::memcpy(&value, static_cast<const uint8_t*>(at) + offset, sizeof(T)); return value; }
    static bool copy(uintptr_t from, void* to, size_t size) {
        SIZE_T done{};
        return from >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void*)from, to, size, &done) && done == size;
    }
    template <class T> static T read(uintptr_t from) { T value{}; return copy(from, &value, sizeof(T)) ? value : T{}; }

    bool take_list(const void* list) {
        const auto* const data = field<const uint8_t*>(list, LIST_DATA);
        const auto num = field<int32_t>(list, LIST_NUM);
        if (data == nullptr || num <= 0 || num > 100000) { return false; }
        // Its materials are nearly always those of last time, in another order. One that was seen with its twin is only looked at
        // again in turn, a few each frame, as a new material may lie where an old one did.
        m_missing.clear();
        m_shaders.clear();
        m_turn = (m_turn + 1) % LOOK_TURNS;
        for (int32_t i = 0; i < num; ++i) {
            const auto* const material = field<const void*>(data + i * JOB, JOB_MATERIAL);
            const auto place = size_t(uint64_t(uintptr_t(material)) * 0x9E3779B97F4A7C15ull >> 51); // 13 bits, one place each: a clash only costs time.
            if (m_known[place] == material && place % LOOK_TURNS != m_turn) { continue; }
            m_known[place] = nullptr;
            ++m_changed;
            const auto* const shader = material != nullptr ? field<const uint8_t*>(material, MATERIAL_SHADER) : nullptr;
            if (shader == nullptr) { continue; } // There is no job then.
            if (const auto [seen, first] = m_shaders.try_emplace(shader, nullptr); !first) { // Several materials share it.
                if (seen->second->state.load(std::memory_order_acquire) == READY) { m_known[place] = material; }
                continue;
            }
            const auto* const code = field<const uint8_t*>(shader, SHADER_CODE);
            const auto size = field<uint32_t>(shader, SHADER_SIZE);
            const auto* const root = field<const void*>(shader, SHADER_ROOT);
            if (code == nullptr || root == nullptr || size < 32 || size > (4u << 20) || std::memcmp(code, "DXBC", 4) != 0) { return false; }
            Key key{field<Hash>(code, 4), field<ID3D12RootSignature*>(root, ROOT_OBJECT)};
            if (key.root == nullptr) { return false; }
            std::scoped_lock _{m_mutex};
            const auto [at, fresh] = m_twins.try_emplace(key); // Never removed.
            m_shaders[shader] = &at->second;
            if (fresh) {
                m_asked.fetch_add(1);
                m_queue.push_back({&at->second, std::string{reinterpret_cast<const char*>(code), size}, key.root});
                m_wake.notify_one();
            }
            if (at->second.state.load(std::memory_order_acquire) == READY) { m_known[place] = material; } else { m_missing.push_back(&at->second); }
        }
        return true;
    }
    Slot* slot_of(ID3D12PipelineState* pipeline) { // Its own, or the free one it would get.
        for (size_t i = 0, at = size_t(uint64_t(uintptr_t(pipeline)) * 0x9E3779B97F4A7C15ull >> 40) % SLOTS; i < 64; ++i, at = (at + 1) % SLOTS) {
            auto* const seen = m_slots[at].pipeline.load(std::memory_order_acquire);
            if (seen == pipeline || seen == nullptr) { return &m_slots[at]; }
        }
        return nullptr;
    }
    std::optional<Key> look_up(ID3D12PipelineState* pipeline) {
        struct Header { uintptr_t data; uint32_t num, max; };
        const auto list = read<Header>(m_pipelines);
        if (list.data == 0 || list.num == 0 || list.num > list.max || list.num > 200000) { return std::nullopt; }
        m_entries.resize(size_t(list.num) * ENTRY);
        if (!copy(list.data, m_entries.data(), m_entries.size())) { return std::nullopt; }
        for (size_t i = list.num; i-- > 0;) { // New ones are mostly at the end. A freed place keeps old pointers, hence the check of the code.
            const auto* const e = m_entries.data() + i * ENTRY;
            const auto object = field<uintptr_t>(e, ENTRY_OBJECT);
            if (object < 0x10000 || object == ~uintptr_t{} || read<ID3D12PipelineState*>(object + PIPELINE_OBJECT) != pipeline) { continue; }
            struct Start { char magic[4]; Hash hash; };
            const auto start = read<Start>(field<uintptr_t>(e, ENTRY_CODE));
            if (std::memcmp(start.magic, "DXBC", 4) == 0 && start.hash == field<Hash>(e, ENTRY_HASH)) { return Key{start.hash, field<ID3D12RootSignature*>(e, ENTRY_ROOT)}; }
        }
        return std::nullopt;
    }
    void work() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ShaderPatcher patcher{};
        const bool usable = patcher.make(m_create);
        for (;;) {
            Job job{};
            {
                std::unique_lock lock{m_mutex};
                m_wake.wait(lock, [&] { return !m_queue.empty(); });
                job = std::move(m_queue.front());
                m_queue.pop_front();
            }
            std::string error{usable ? "" : "no compiler"};
            const auto code = usable ? patcher.patch(job.code, error, [](std::string_view text) { return dxil::patch_material_shader(text); }) : std::string{};
            Microsoft::WRL::ComPtr<ID3D12PipelineState> made{};
            if (!code.empty()) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = job.root.Get();
                desc.CS = {code.data(), code.size()};
                if (FAILED(m_device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&made)))) { error = "the driver refused it"; }
            }
            const bool good = made != nullptr;
            if (good) { std::scoped_lock _{m_mutex}; job.twin->pipeline = std::move(made); }
            else { std::scoped_lock _{m_mutex}; m_error = std::move(error); }
            job.twin->state.store(good ? READY : REFUSED, std::memory_order_release);
            (good ? m_made : m_refused).fetch_add(1);
        }
    }

    bool m_started{};
    ID3D12Device* m_device{};
    uintptr_t m_pipelines{};
    DxcCreateInstanceProc m_create{};
    std::array<const void*, 8192> m_known{}; // Materials whose shader has its twin. Render thread only, like the next seven.
    uint32_t m_turn{};
    uint64_t m_wait{}, m_look{}, m_changed{}, m_frames{};
    std::vector<Twin*> m_missing{};
    std::unordered_map<const void*, Twin*> m_shaders{};
    std::mutex m_mutex{}, m_find_mutex{};
    std::condition_variable m_wake{};
    std::deque<Job> m_queue{};
    std::map<Key, Twin> m_twins{};
    std::string m_error{};
    std::vector<uint8_t> m_entries{};
    std::array<Slot, SLOTS> m_slots{};
    std::atomic<uint32_t> m_asked{}, m_made{}, m_refused{}, m_unknown{};
};
} // namespace uevr::quad_views
