#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <vector>

class DX12SimulateContext;

struct DX12AugmentedRootResult {
	Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
	UINT iniParamsRootParam = UINT_MAX;
	UINT originalParamCount = 0;
	bool iniParamsIsBuffer = false;
	int iniParamsRegister = -1;
};

// Inspects a DXBC or DXIL shader to determine whether it declares IniParams
// (Texture1D<float4> or Buffer<float4> at configuredRegister or named "IniParams").
bool DX12ShaderDetectIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer);

// Augments a game root signature with ALLOW_STREAM_OUTPUT and/or a 1-slot SRV
// descriptor table at the end for IniParams (space 0, t[iniParamsSlot]).
// Returns true iff an augmented root signature was needed and successfully created.
bool DX12AugmentRootSignature(ID3D12Device *device, UINT nodeMask, ID3D12RootSignature *originalRoot,
	bool needStreamOutput, int iniParamsSlot, bool needIniParams, bool iniParamsIsBuffer,
	bool isCompute, DX12AugmentedRootResult &out);

// Clears cached augmented root signatures and device-owned IniParams upload state.
void DX12ClearDerivedRootSignatures();

// Looks up the stored game root signature for a recorded PSO when command-list root tracking was idle.
ID3D12RootSignature *DX12GetStoredPsoRootSignature(ID3D12PipelineState *pipeline, bool isCompute);

// RAII scope that binds an augmented root signature (with optional injected IniParams SRV),
// replays tracked game root arguments, and restores the game's original root signature,
// descriptor heaps, and root arguments on destruction.
class DX12AugmentedRootBindScope {
public:
	DX12AugmentedRootBindScope() = default;
	DX12AugmentedRootBindScope(const DX12AugmentedRootBindScope &) = delete;
	DX12AugmentedRootBindScope &operator=(const DX12AugmentedRootBindScope &) = delete;
	~DX12AugmentedRootBindScope();

	bool Bind(ID3D12GraphicsCommandList *list, DX12SimulateContext &state,
		ID3D12RootSignature *augmentedRoot, UINT iniParamsRootParam, bool iniParamsIsBuffer,
		bool isCompute, const float *iniParams = nullptr);

	explicit operator bool() const { return active; }

private:
	ID3D12GraphicsCommandList *commandList = nullptr;
	DX12SimulateContext *runtimeState = nullptr;
	ID3D12RootSignature *originalRoot = nullptr;
	ID3D12DescriptorHeap *originalCbvHeap = nullptr;
	ID3D12DescriptorHeap *originalSamplerHeap = nullptr;
	bool swappedHeaps = false;
	bool compute = false;
	bool active = false;
};
