#pragma once

#include <d3d12.h>
#include <array>
#include <cstdint>
#include <vector>

namespace bridge::re8
{
// A root signature has at most 64 DWORDs. Keep the layout alongside the
// signature so an unobserved or partially bound signature can be rejected.
struct RootLayout
{
    struct Parameter
    {
        D3D12_ROOT_PARAMETER_TYPE type {};
        UINT count = 0;
    };
    UINT count = 0;
    std::array<Parameter, 64> parameters {};
};

class ComputeBindings
{
    struct Argument
    {
        UINT64 value = 0;
        uint64_t written = 0;
        bool bound = false;
        std::vector<UINT> constants;
    };
    RootLayout layout {};
    std::array<Argument, 64> args {};
    bool known = false;

    bool Matches(UINT index, D3D12_ROOT_PARAMETER_TYPE type) const
    {
        return known && index < layout.count && layout.parameters[index].type == type;
    }

public:
    void SetLayout(const RootLayout* value)
    {
        known = value && value->count <= args.size();
        layout = known ? *value : RootLayout {};
        for (auto& arg : args) arg = {};
    }

    void HeapsChanged()
    {
        for (UINT i = 0; i < layout.count; ++i)
            if (layout.parameters[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                args[i].bound = false;
    }

    void SetTable(UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
    {
        if (!Matches(index, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)) return;
        args[index].value = handle.ptr;
        args[index].bound = true;
    }

    void SetDescriptor(UINT index, D3D12_ROOT_PARAMETER_TYPE type, D3D12_GPU_VIRTUAL_ADDRESS address)
    {
        if (!Matches(index, type)) return;
        args[index].value = address;
        args[index].bound = true;
    }

    void SetConstants(UINT index, UINT count, const void* data, UINT offset)
    {
        if (!Matches(index, D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) || !data) return;
        const UINT size = layout.parameters[index].count;
        if (size == 0 || size > 64 || offset > size || count > size - offset) return;
        auto& arg = args[index];
        if (arg.constants.empty()) arg.constants.resize(size);
        const auto* values = static_cast<const UINT*>(data);
        for (UINT i = 0; i < count; ++i)
        {
            arg.constants[offset + i] = values[i];
            arg.written |= uint64_t { 1 } << (offset + i);
        }
    }

    bool Complete(bool haveHeaps) const
    {
        if (!known) return false;
        for (UINT i = 0; i < layout.count; ++i)
        {
            const auto& param = layout.parameters[i];
            const auto& arg = args[i];
            if (param.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
            {
                if (param.count == 0 || param.count > 64) return false;
                const uint64_t mask = param.count == 64 ? ~uint64_t { 0 } : (uint64_t { 1 } << param.count) - 1;
                if (arg.written != mask) return false;
            }
            else if (!arg.bound || (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && !haveHeaps))
                return false;
        }
        return true;
    }

    template <typename CommandList>
    void Replay(CommandList* list) const
    {
        for (UINT i = 0; i < layout.count; ++i)
        {
            const auto& arg = args[i];
            switch (layout.parameters[i].type)
            {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                list->SetComputeRootDescriptorTable(i, D3D12_GPU_DESCRIPTOR_HANDLE { arg.value });
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                list->SetComputeRoot32BitConstants(i, static_cast<UINT>(arg.constants.size()), arg.constants.data(), 0);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV: list->SetComputeRootConstantBufferView(i, arg.value); break;
            case D3D12_ROOT_PARAMETER_TYPE_SRV: list->SetComputeRootShaderResourceView(i, arg.value); break;
            case D3D12_ROOT_PARAMETER_TYPE_UAV: list->SetComputeRootUnorderedAccessView(i, arg.value); break;
            default: break;
            }
        }
    }
};

template <typename CommandList>
void RestoreComputeBindings(CommandList* list, UINT heapCount, ID3D12DescriptorHeap* const* heaps,
                            ID3D12RootSignature* signature, ID3D12PipelineState* pso,
                            const ComputeBindings& bindings)
{
    list->SetDescriptorHeaps(heapCount, heapCount ? heaps : nullptr);
    list->SetComputeRootSignature(signature);
    list->SetPipelineState(pso);
    bindings.Replay(list);
}

template <typename CommandList, typename Evaluate>
bool EvaluateWithRestoredBindings(CommandList* list, UINT heapCount, ID3D12DescriptorHeap* const* heaps,
                                  ID3D12RootSignature* signature, ID3D12PipelineState* pso,
                                  const ComputeBindings& bindings, Evaluate evaluate)
{
    const bool result = evaluate();
    RestoreComputeBindings(list, heapCount, heaps, signature, pso, bindings);
    return result;
}
} // namespace bridge::re8
