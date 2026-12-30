#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include <d3d12.h>
#include <safetyhook.hpp>
#include <spdlog/spdlog.h>

#include "ComPtr.hpp"

// Remembers the compute state the game set on each of its command lists, so that a dispatch of ours can go into the middle
// of one: Direct3D cannot be asked for it, and Unreal does not set again what it believes to be set.
// Covers what a dispatch without descriptor tables changes: the pipeline, the compute root signature and its arguments.
namespace vrmod {
class ComputeState {
public:
    static ComputeState& get() {
        static ComputeState instance{};
        return instance;
    }

    // Any command list of the game's device will do: they share their functions.
    bool install(ID3D12GraphicsCommandList* cmd_list) {
        std::scoped_lock _{m_install_mutex};
        if (m_installed || m_failed || cmd_list == nullptr) {
            return m_installed;
        }

        const auto vtable = *(void***)cmd_list;
        bool ok = hook(m_reset, vtable[10], &on_reset) && hook(m_clear_state, vtable[11], &on_clear_state) &&
                  hook(m_set_pipeline, vtable[25], &on_set_pipeline) && hook(m_execute_bundle, vtable[27], &on_execute_bundle) &&
                  hook(m_set_root_signature, vtable[29], &on_set_root_signature) && hook(m_set_table, vtable[31], &on_set_table) &&
                  hook(m_set_constant, vtable[33], &on_set_constant) && hook(m_set_constants, vtable[35], &on_set_constants) &&
                  hook(m_set_cbv, vtable[37], &on_set_cbv) && hook(m_set_srv, vtable[39], &on_set_srv) &&
                  hook(m_set_uav, vtable[41], &on_set_uav);
        if (d3d12::ComPtr<ID3D12GraphicsCommandList4> list4{}; ok && SUCCEEDED(cmd_list->QueryInterface(IID_PPV_ARGS(&list4)))) {
            ok = hook(m_set_state_object, (*(void***)list4.Get())[75], &on_set_state_object);
        }

        m_installed = ok;
        m_failed = !ok;
        if (!ok) {
            spdlog::error("[AFW] Could not follow the game's compute state");
        }
        return ok;
    }

    // While off, the hooks only pass the calls on. A list is known again after its next reset.
    void set_enabled(bool enabled) {
        if (m_enabled.exchange(enabled) != enabled && enabled) {
            ++m_epoch;
        }
    }

    // Around our own commands. False = it is not known what the game had set, do nothing to the list.
    bool begin(ID3D12GraphicsCommandList* cmd_list) {
        if (!m_installed || !m_enabled) {
            return false;
        }
        const auto& state = find(cmd_list);
        if (!state.known || state.epoch != m_epoch.load(std::memory_order_relaxed)) {
            return false;
        }
        t_ours = true;
        return true;
    }

    // How much compute work and ray tracing the game has recorded so far, to tell what lies between two places in a frame.
    uint32_t work() const { return m_work.load(std::memory_order_relaxed); }
    uint32_t ray_work() const { return m_ray_work.load(std::memory_order_relaxed); }

    void end(ID3D12GraphicsCommandList* cmd_list) {
        const auto& state = find(cmd_list);
        if (state.root_signature != nullptr) {
            cmd_list->SetComputeRootSignature(state.root_signature);
            for (UINT i = 0; i < MAX_ARGUMENTS; ++i) {
                const auto& argument = state.arguments[i];
                switch (argument.kind) {
                case Kind::TABLE:
                    cmd_list->SetComputeRootDescriptorTable(i, D3D12_GPU_DESCRIPTOR_HANDLE{argument.value});
                    break;
                case Kind::CBV:
                    cmd_list->SetComputeRootConstantBufferView(i, argument.value);
                    break;
                case Kind::SRV:
                    cmd_list->SetComputeRootShaderResourceView(i, argument.value);
                    break;
                case Kind::UAV:
                    cmd_list->SetComputeRootUnorderedAccessView(i, argument.value);
                    break;
                case Kind::CONSTANTS:
                    cmd_list->SetComputeRoot32BitConstants(i, argument.count, &state.constants[argument.first], 0);
                    break;
                default:
                    break;
                }
            }
        }
        if (state.pipeline != nullptr) {
            cmd_list->SetPipelineState(state.pipeline);
        } else if (state.state_object != nullptr) {
            if (d3d12::ComPtr<ID3D12GraphicsCommandList4> list4{}; SUCCEEDED(cmd_list->QueryInterface(IID_PPV_ARGS(&list4)))) {
                list4->SetPipelineState1(state.state_object);
            }
        }
        t_ours = false;
    }

private:
    static constexpr UINT MAX_ARGUMENTS = 64; // a root signature is 64 DWORDs at most
    static constexpr UINT MAX_CONSTANTS = 128;

    enum class Kind : uint8_t { NONE, TABLE, CBV, SRV, UAV, CONSTANTS };
    struct Argument {
        Kind kind{};
        uint8_t first{};
        uint8_t count{};
        uint64_t value{};
    };
    struct State {
        bool known{};
        uint32_t epoch{};
        ID3D12RootSignature* root_signature{};
        ID3D12PipelineState* pipeline{};
        ID3D12StateObject* state_object{};
        UINT num_constants{};
        std::array<Argument, MAX_ARGUMENTS> arguments{};
        std::array<uint32_t, MAX_CONSTANTS> constants{};
    };

    using List = ID3D12GraphicsCommandList;

    template <typename T> static bool hook(safetyhook::InlineHook& out, void* target, T detour) {
        auto result = safetyhook::InlineHook::create(target, reinterpret_cast<void*>(detour), safetyhook::InlineHook::StartDisabled);
        if (!result) {
            spdlog::error("[AFW] Compute state: hook failed ({})", (int)result.error().type);
            return false;
        }
        out = std::move(*result); // in place before the first call can come through it
        return out.enable().has_value();
    }

    static bool tracking() { return !t_ours && get().m_enabled.load(std::memory_order_relaxed); }

    // One thread records a list at a time, so only the table of lists is locked.
    static State& find(List* list) {
        static thread_local std::array<std::pair<List*, State*>, 4> recent{};
        auto& entry = recent[((uintptr_t)list >> 8) & 3];
        if (entry.first == list) {
            return *entry.second;
        }

        auto& self = get();
        State* state{};
        {
            std::shared_lock _{self.m_states_mutex};
            if (const auto it = self.m_states.find(list); it != self.m_states.end()) {
                state = it->second.get();
            }
        }
        if (state == nullptr) {
            std::unique_lock _{self.m_states_mutex};
            auto& slot = self.m_states[list];
            if (slot == nullptr) {
                slot = std::make_unique<State>();
            }
            state = slot.get();
        }
        entry = {list, state};
        return *state;
    }

    static void clear_arguments(State& state) {
        state.arguments.fill({});
        state.num_constants = 0;
    }

    static void set(List* list, UINT index, Kind kind, uint64_t value) {
        if (!tracking()) {
            return;
        }
        auto& state = find(list);
        if (index < MAX_ARGUMENTS) {
            state.arguments[index] = {kind, 0, 0, value};
        } else {
            state.known = false;
        }
    }

    static void set_constants(List* list, UINT index, UINT count, const void* values, UINT offset) {
        if (!tracking()) {
            return;
        }
        auto& state = find(list);
        if (index >= MAX_ARGUMENTS || offset + count > 64) {
            state.known = false;
            return;
        }
        auto& argument = state.arguments[index];
        if (argument.kind != Kind::CONSTANTS || argument.count < offset + count) {
            const auto needed = offset + count;
            if (state.num_constants + needed > MAX_CONSTANTS) {
                state.known = false;
                return;
            }
            const auto old = argument;
            argument = {Kind::CONSTANTS, (uint8_t)state.num_constants, (uint8_t)needed, 0};
            std::memset(&state.constants[argument.first], 0, needed * sizeof(uint32_t));
            if (old.kind == Kind::CONSTANTS) {
                std::memcpy(&state.constants[argument.first], &state.constants[old.first], old.count * sizeof(uint32_t));
            }
            state.num_constants += needed;
        }
        std::memcpy(&state.constants[argument.first + offset], values, count * sizeof(uint32_t));
    }

    static HRESULT WINAPI on_reset(List* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline) {
        if (tracking()) {
            auto& state = find(list);
            state.root_signature = nullptr;
            state.pipeline = pipeline;
            state.state_object = nullptr;
            clear_arguments(state);
            state.epoch = get().m_epoch.load(std::memory_order_relaxed);
            state.known = true;
        }
        return get().m_reset.original<decltype(&on_reset)>()(list, allocator, pipeline);
    }

    static void WINAPI on_clear_state(List* list, ID3D12PipelineState* pipeline) {
        if (tracking()) {
            auto& state = find(list);
            state.root_signature = nullptr;
            state.pipeline = pipeline;
            state.state_object = nullptr;
            clear_arguments(state);
        }
        get().m_clear_state.original<decltype(&on_clear_state)>()(list, pipeline);
    }

    static void WINAPI on_set_pipeline(List* list, ID3D12PipelineState* pipeline) {
        if (tracking()) {
            auto& state = find(list);
            state.pipeline = pipeline;
            state.state_object = nullptr;
        }
        get().m_set_pipeline.original<decltype(&on_set_pipeline)>()(list, pipeline);
    }

    static void WINAPI on_set_state_object(ID3D12GraphicsCommandList4* list, ID3D12StateObject* object) {
        if (tracking()) {
            auto& state = find(list);
            state.pipeline = nullptr;
            state.state_object = object;
            get().m_ray_work.fetch_add(1, std::memory_order_relaxed);
        }
        get().m_set_state_object.original<decltype(&on_set_state_object)>()(list, object);
    }

    static void WINAPI on_execute_bundle(List* list, List* bundle) {
        if (tracking()) {
            find(list).known = false; // it leaves its own state behind
        }
        get().m_execute_bundle.original<decltype(&on_execute_bundle)>()(list, bundle);
    }

    static void WINAPI on_set_root_signature(List* list, ID3D12RootSignature* root_signature) {
        if (tracking()) {
            get().m_work.fetch_add(1, std::memory_order_relaxed);
            auto& state = find(list);
            if (state.root_signature != root_signature) {
                state.root_signature = root_signature;
                clear_arguments(state);
            }
        }
        get().m_set_root_signature.original<decltype(&on_set_root_signature)>()(list, root_signature);
    }

    static void WINAPI on_set_table(List* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) {
        set(list, index, Kind::TABLE, table.ptr);
        get().m_set_table.original<decltype(&on_set_table)>()(list, index, table);
    }

    static void WINAPI on_set_constant(List* list, UINT index, UINT value, UINT offset) {
        set_constants(list, index, 1, &value, offset);
        get().m_set_constant.original<decltype(&on_set_constant)>()(list, index, value, offset);
    }

    static void WINAPI on_set_constants(List* list, UINT index, UINT count, const void* values, UINT offset) {
        set_constants(list, index, count, values, offset);
        get().m_set_constants.original<decltype(&on_set_constants)>()(list, index, count, values, offset);
    }

    static void WINAPI on_set_cbv(List* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) {
        set(list, index, Kind::CBV, address);
        get().m_set_cbv.original<decltype(&on_set_cbv)>()(list, index, address);
    }

    static void WINAPI on_set_srv(List* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) {
        set(list, index, Kind::SRV, address);
        get().m_set_srv.original<decltype(&on_set_srv)>()(list, index, address);
    }

    static void WINAPI on_set_uav(List* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) {
        set(list, index, Kind::UAV, address);
        get().m_set_uav.original<decltype(&on_set_uav)>()(list, index, address);
    }

    static inline thread_local bool t_ours{};

    std::mutex m_install_mutex{};
    std::atomic<bool> m_installed{};
    bool m_failed{};
    std::atomic<bool> m_enabled{};
    std::atomic<uint32_t> m_epoch{1};
    std::atomic<uint32_t> m_work{};
    std::atomic<uint32_t> m_ray_work{};
    std::shared_mutex m_states_mutex{};
    std::unordered_map<List*, std::unique_ptr<State>> m_states{};

    safetyhook::InlineHook m_reset{};
    safetyhook::InlineHook m_clear_state{};
    safetyhook::InlineHook m_set_pipeline{};
    safetyhook::InlineHook m_set_state_object{};
    safetyhook::InlineHook m_execute_bundle{};
    safetyhook::InlineHook m_set_root_signature{};
    safetyhook::InlineHook m_set_table{};
    safetyhook::InlineHook m_set_constant{};
    safetyhook::InlineHook m_set_constants{};
    safetyhook::InlineHook m_set_cbv{};
    safetyhook::InlineHook m_set_srv{};
    safetyhook::InlineHook m_set_uav{};
};
}
