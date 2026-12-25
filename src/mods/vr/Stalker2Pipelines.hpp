#pragma once
// Reads the recipes of STALKER 2's graphics pipelines from the engine's own list of them (FD3D12PipelineStateCacheBase::
// LowLevelGraphicsPipelineStateCache). UEVR arrives long after they were made, so it cannot see them being made.
//
// The list belongs to other threads. It is only ever read, through a call that fails instead of crashing, and a recipe
// counts only when both shaders match the hashes the engine keeps beside them.
#include <cstring>
#include <optional>
#include <unordered_map>
#include <vector>

#include "PipelineTwins.hpp"

namespace uevr::quad_views::stalker2 {
class EnginePipelines {
public:
    // `device`: the engine's device object, which every uniform buffer points at.
    bool attach(const void* device) {
        const auto adapter = read<uintptr_t>(uintptr_t(device) + DEVICE_ADAPTER);
        m_list = adapter.value_or(0) != 0 ? *adapter + ADAPTER_PIPELINES : 0;
        if (m_list == 0 || !refresh()) { m_list = 0; return false; }
        for (size_t i = 0; i < m_count; ++i) { if (entry_recipe(i)) { return true; } } // One good recipe proves the layout.
        m_list = 0;
        return false;
    }
    size_t count() const { return m_count; }
    std::optional<PipelineRecipe> find(ID3D12PipelineState* pipeline) {
        if (m_list == 0) { return std::nullopt; }
        // Always from the list as it is now: the engine drops pipelines, and a new one may lie where an old one was.
        if (!refresh()) { return std::nullopt; }
        const auto at = m_index.find(pipeline);
        return at != m_index.end() ? entry_recipe(at->second) : std::nullopt;
    }

    static constexpr size_t DEVICE_ADAPTER = 0x10, ADAPTER_PIPELINES = 0x2C8, PIPELINE_OBJECT = 0x20, LIST_PLACES = 0x10; // PIPELINE_OBJECT: FD3D12PipelineState to ID3D12PipelineState
    static constexpr size_t ENTRY = 0x310, ROOT = 0x08, VS = 0x10, MS = 0x20, AS = 0x30, PS = 0x40, GS = 0x50, BLEND = 0x60, SAMPLE_MASK = 0x1A8, RASTER = 0x1AC, DEPTH = 0x1D8, INPUT = 0x210,
        STRIP = 0x220, TOPOLOGY = 0x224, TARGETS = 0x228, DSV = 0x24C, SAMPLE = 0x250, VS_HASH = 0x278, PS_HASH = 0x2B8, EXTENSIONS = 0x2D8, OBJECT = 0x300;

private:
    static bool copy(uintptr_t from, void* to, size_t size) {
        SIZE_T done{};
        return from >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void*)from, to, size, &done) && done == size;
    }
    template <class T> static std::optional<T> read(uintptr_t from) { T value{}; return copy(from, &value, sizeof(T)) ? std::optional<T>{value} : std::nullopt; }
    template <class T> T field(size_t entry, size_t offset) const { T value{}; std::memcpy(&value, m_entries.data() + entry * ENTRY + offset, sizeof(T)); return value; }

    bool refresh() {
        struct Header { uintptr_t data; uint32_t num, max; bool operator==(const Header&) const = default; };
        const auto before = read<Header>(m_list);
        if (!before || before->num == 0 || before->num > before->max || before->num > 200000) { return false; }
        std::vector<uint8_t> entries(size_t(before->num) * ENTRY);
        if (!copy(before->data, entries.data(), entries.size())) { return false; }
        // Which places are in use. A freed one keeps its old pointers, and they may meet another pipeline by now.
        struct Places { uint32_t few[4]; uintptr_t many; uint32_t num, max; };
        const auto places = read<Places>(m_list + LIST_PLACES);
        if (!places || places->num != before->num || places->max < places->num) { return false; }
        std::vector<uint32_t> used((size_t(places->num) + 31) / 32);
        if (places->many != 0) { if (!copy(places->many, used.data(), used.size() * 4)) { return false; } }
        else if (used.size() <= 4) { std::memcpy(used.data(), places->few, used.size() * 4); }
        else { return false; }
        const auto after = read<Header>(m_list);
        if (!after || after->data != before->data) { return false; } // Moved meanwhile.
        m_entries = std::move(entries);
        m_count = before->num;
        m_index.clear();
        for (size_t i = 0; i < m_count; ++i) {
            if ((used[i / 32] >> (i % 32) & 1) == 0) { continue; }
            const auto object = read<ID3D12PipelineState*>(field<uintptr_t>(i, OBJECT) + PIPELINE_OBJECT);
            if (object && *object != nullptr) { m_index[*object] = i; }
        }
        return true;
    }
    std::optional<std::string> shader(size_t entry, size_t at, size_t hash) const {
        const auto from = field<uintptr_t>(entry, at);
        const auto size = field<uint64_t>(entry, at + 8);
        if (size < 32 || size > (4u << 20)) { return std::nullopt; }
        std::string code(size_t(size), 0);
        if (!copy(from, code.data(), code.size()) || std::memcmp(code.data(), "DXBC", 4) != 0 ||
            std::memcmp(code.data() + 4, m_entries.data() + entry * ENTRY + hash, 16) != 0) { return std::nullopt; }
        return code;
    }
    std::optional<PipelineRecipe> entry_recipe(size_t i) const {
        for (const auto other : {MS, AS, GS}) { if (field<uint64_t>(i, other + 8) != 0) { return std::nullopt; } }
        for (size_t e = 0; e < 5; ++e) { if (field<uint64_t>(i, EXTENSIONS + e * 8) != 0) { return std::nullopt; } }
        PipelineRecipe r{};
        r.root = field<ID3D12RootSignature*>(i, ROOT);
        auto vs = shader(i, VS, VS_HASH);
        if (!vs) { return std::nullopt; }
        r.vs = std::move(*vs);
        if (field<uint64_t>(i, PS + 8) != 0) { auto ps = shader(i, PS, PS_HASH); if (!ps) { return std::nullopt; } r.ps = std::move(*ps); }
        const auto elements = field<uint32_t>(i, INPUT + 8);
        if (elements > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) { return std::nullopt; }
        r.input.resize(elements);
        if (elements != 0 && !copy(field<uintptr_t>(i, INPUT), r.input.data(), elements * sizeof(D3D12_INPUT_ELEMENT_DESC))) { return std::nullopt; }
        for (auto& e : r.input) {
            char name[32]{};
            if (!copy(uintptr_t(e.SemanticName), name, 16)) { return std::nullopt; }
            e.SemanticName = r.names.emplace_back(name).c_str();
        }
        r.blend = field<D3D12_BLEND_DESC>(i, BLEND);
        r.sample_mask = field<UINT>(i, SAMPLE_MASK);
        r.raster = field<D3D12_RASTERIZER_DESC>(i, RASTER);
        r.depth = field<D3D12_DEPTH_STENCIL_DESC1>(i, DEPTH);
        r.strip = field<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(i, STRIP);
        r.topology = field<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(i, TOPOLOGY);
        r.targets = field<D3D12_RT_FORMAT_ARRAY>(i, TARGETS);
        r.dsv = field<DXGI_FORMAT>(i, DSV);
        r.sample = field<DXGI_SAMPLE_DESC>(i, SAMPLE);
        return r;
    }

    uintptr_t m_list{};
    size_t m_count{};
    std::vector<uint8_t> m_entries{};
    std::unordered_map<ID3D12PipelineState*, size_t> m_index{};
};
} // namespace uevr::quad_views::stalker2
