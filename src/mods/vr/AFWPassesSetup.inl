// How AFWObjectMotion, AFWEdgeDepth and AFWWarp make their pipelines. Included once by D3D12Component.cpp, and by the tests, which have no game.
#include "shaders/Compiled/afw_edge_depth_EdgeDepth.inc"
#include "shaders/Compiled/afw_fill_gaps_FillGaps.inc"
#include "shaders/Compiled/afw_fill_gaps_FindArrivals.inc"
#include "shaders/Compiled/afw_history_tiles_HistoryTiles.inc"
#include "shaders/Compiled/afw_object_motion_MotionTiles.inc"
#include "shaders/Compiled/afw_object_motion_SpreadTiles.inc"
#include "shaders/Compiled/afw_object_motion_FixMotion.inc"
#include "shaders/Compiled/afw_object_motion_HistoryMotion.inc"
#include "shaders/Compiled/afw_warp_Clear.inc"
#include "shaders/Compiled/afw_warp_Seed.inc"
#include "shaders/Compiled/afw_warp_Warp.inc"

bool vrmod::AFWObjectMotion::setup(ID3D12Device* device) {
    if (device == nullptr) {
        return false;
    }

    std::array<D3D12_DESCRIPTOR_RANGE, 3> ranges{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = NUM_SRVS;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = NUM_SRVS;
    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[2].NumDescriptors = 4;
    ranges[2].RegisterSpace = 1;
    ranges[2].OffsetInDescriptorsFromTableStart = NUM_SRVS + 1;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = (UINT)ranges.size();
    parameters[0].DescriptorTable.pDescriptorRanges = ranges.data();
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;

    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = (UINT)parameters.size();
    root_desc.pParameters = parameters.data();

    d3d12::ComPtr<ID3DBlob> blob{};
    d3d12::ComPtr<ID3DBlob> error{};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = NUM_SLOTS * NUM_DESCRIPTORS;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = (UINT64)NUM_SLOTS * CONSTANTS_SIZE;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE no_read{};

    const auto pipeline = [&](const void* code, size_t size, d3d12::ComPtr<ID3D12PipelineState>& pso, const wchar_t* name) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = m_root_signature.Get();
        desc.CS = {code, size};
        if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)))) {
            return false;
        }
        pso->SetName(name);
        return true;
    };

    if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root_signature))) ||
        FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_heap))) ||
        FAILED(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_constants))) ||
        FAILED(m_constants->Map(0, &no_read, (void**)&m_constants_data)) ||
        !pipeline(afw_object_motion_MotionTiles, sizeof(afw_object_motion_MotionTiles), m_tiles_pso, L"AFW Motion Tiles") ||
        !pipeline(afw_object_motion_SpreadTiles, sizeof(afw_object_motion_SpreadTiles), m_spread_pso, L"AFW Spread Tiles") ||
        !pipeline(afw_object_motion_FixMotion, sizeof(afw_object_motion_FixMotion), m_fix_pso, L"AFW Fix Motion") ||
        !pipeline(afw_object_motion_HistoryMotion, sizeof(afw_object_motion_HistoryMotion), m_history_pso, L"AFW History Motion"))
    {
        spdlog::error("[AFW] Object motion fix: setup failed");
        return false;
    }

    m_descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool vrmod::AFWEdgeDepth::setup(ID3D12Device* device) {
    if (device == nullptr) {
        return false;
    }

    std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = NUM_SRVS;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].OffsetInDescriptorsFromTableStart = NUM_SRVS;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = (UINT)ranges.size();
    parameters[0].DescriptorTable.pDescriptorRanges = ranges.data();
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = (UINT)parameters.size();
    root_desc.pParameters = parameters.data();
    root_desc.NumStaticSamplers = 1;
    root_desc.pStaticSamplers = &sampler;

    d3d12::ComPtr<ID3DBlob> blob{};
    d3d12::ComPtr<ID3DBlob> error{};
    if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root_signature))))
    {
        spdlog::error("[AFW] Edge depth: failed to create the root signature");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = NUM_SLOTS * NUM_DESCRIPTORS;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_heap)))) {
        spdlog::error("[AFW] Edge depth: failed to create the descriptor heap");
        return false;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = (UINT64)NUM_SLOTS * CONSTANTS_SIZE;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE no_read{};
    if (FAILED(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_constants))) ||
        FAILED(m_constants->Map(0, &no_read, (void**)&m_constants_data)))
    {
        spdlog::error("[AFW] Edge depth: failed to create the constant buffer");
        return false;
    }

    m_descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = m_root_signature.Get();
    pso_desc.CS = {afw_edge_depth_EdgeDepth, sizeof(afw_edge_depth_EdgeDepth)};
    if (FAILED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&m_pso)))) {
        spdlog::error("[AFW] Edge depth: failed to create the pipeline state");
        return false;
    }

    m_pso->SetName(L"AFW Edge Depth");

    pso_desc.CS = {afw_fill_gaps_FillGaps, sizeof(afw_fill_gaps_FillGaps)};
    if (FAILED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&m_fill_pso)))) {
        spdlog::error("[AFW] Gap fill: failed to create the pipeline state");
        return false;
    }

    m_fill_pso->SetName(L"AFW Gap Fill");

    pso_desc.CS = {afw_history_tiles_HistoryTiles, sizeof(afw_history_tiles_HistoryTiles)};
    if (FAILED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&m_tiles_pso)))) {
        spdlog::error("[AFW] History tiles: failed to create the pipeline state");
        return false;
    }

    m_tiles_pso->SetName(L"AFW History Tiles");

    pso_desc.CS = {afw_fill_gaps_FindArrivals, sizeof(afw_fill_gaps_FindArrivals)};
    if (FAILED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&m_arrivals_pso)))) {
        spdlog::error("[AFW] Arrivals: failed to create the pipeline state");
        return false;
    }

    m_arrivals_pso->SetName(L"AFW Arrivals");
    return true;
}

bool vrmod::AFWWarp::setup(ID3D12Device* device) {
    if (device == nullptr) {
        return false;
    }

    std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = NUM_SRVS;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = NUM_UAVS;
    ranges[1].OffsetInDescriptorsFromTableStart = NUM_SRVS;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = (UINT)ranges.size();
    parameters[0].DescriptorTable.pDescriptorRanges = ranges.data();
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;

    std::array<D3D12_STATIC_SAMPLER_DESC, 2> samplers{};
    for (UINT i = 0; i < samplers.size(); ++i) {
        samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;
    }

    D3D12_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.NumParameters = (UINT)parameters.size();
    root_desc.pParameters = parameters.data();
    root_desc.NumStaticSamplers = (UINT)samplers.size();
    root_desc.pStaticSamplers = samplers.data();

    d3d12::ComPtr<ID3DBlob> blob{};
    d3d12::ComPtr<ID3DBlob> error{};
    if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root_signature))))
    {
        spdlog::error("[AFW] UEVR warp: failed to create the root signature");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = NUM_SLOTS * NUM_DESCRIPTORS;
    heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_heap)))) {
        spdlog::error("[AFW] UEVR warp: failed to create the descriptor heap");
        return false;
    }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = (UINT64)NUM_SLOTS * CONSTANTS_SIZE;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE no_read{};
    if (FAILED(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_constants))) ||
        FAILED(m_constants->Map(0, &no_read, (void**)&m_constants_data)))
    {
        spdlog::error("[AFW] UEVR warp: failed to create the constant buffer");
        return false;
    }

    m_descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    const auto create = [&](const D3D12_SHADER_BYTECODE& shader, d3d12::ComPtr<ID3D12PipelineState>& pso, const wchar_t* name) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = m_root_signature.Get();
        pso_desc.CS = shader;
        if (FAILED(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)))) {
            spdlog::error("[AFW] UEVR warp: failed to create a pipeline state");
            return false;
        }

        pso->SetName(name);
        return true;
    };
    return create({afw_warp_Clear, sizeof(afw_warp_Clear)}, m_clear_pso, L"AFW Warp Clear") &&
           create({afw_warp_Seed, sizeof(afw_warp_Seed)}, m_seed_pso, L"AFW Warp Seed") &&
           create({afw_warp_Warp, sizeof(afw_warp_Warp)}, m_warp_pso, L"AFW Warp");
}
