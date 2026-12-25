#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <memory>
#include <vector>

class DX12SimulateContext;
struct DX12TextureView;

struct DX12AugmentedRootResult {
	Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
	UINT iniParamsRootParam = UINT_MAX;
	int iniParamsTableSlot = -1; // >= 0: inject IniParams into covering space-0 SRV table(s)
	UINT originalParamCount = 0;
	bool iniParamsIsBuffer = false;
	int iniParamsRegister = -1;
	bool hasSamplerTableOverride = false;
	uint8_t samplerOverrideMode = 0; // Bunny::DX12CustomShaderSamplerMode
	bool sampler0IsComparison = false;
};

struct DX12AugmentedTableSrvPatch {
	UINT rootParameterIndex = 0;
	UINT descriptorOffset = 0;
	D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = {};
	std::shared_ptr<const DX12TextureView> textureView;
};

struct DX12AugmentedBindOptions {
	UINT iniParamsRootParam = UINT_MAX;
	int iniParamsTableSlot = -1;
	bool iniParamsIsBuffer = false;
	bool hasSamplerTableOverride = false;
	uint8_t samplerOverrideMode = 0;
	bool sampler0IsComparison = false;
};

// Inspects a DXBC or DXIL shader to determine whether it declares IniParams
// (Texture1D<float4> or Buffer<float4> at configuredRegister or named "IniParams").
bool DX12ShaderDetectIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer);

// Inspects a DXBC or DXIL shader to determine whether it declares space-0 sampler s0
// (and whether s0 is a comparison sampler).
void DX12ShaderDetectSampler0(const void *bytes, SIZE_T size,
	bool *outDeclared, bool *outComparison);

// Augments a game root signature with ALLOW_STREAM_OUTPUT, a 1-slot SRV
// descriptor table (or in-table injection for covering/unbounded space-0 SRV
// tables) for IniParams, and/or caller-graphics s0 sampler overrides.
// Returns true iff an augmented root signature or bind-time table override is active.
bool DX12AugmentRootSignature(ID3D12Device *device, UINT nodeMask, ID3D12RootSignature *originalRoot,
	bool needStreamOutput, int iniParamsSlot, bool needIniParams, bool iniParamsIsBuffer,
	bool isCompute, DX12AugmentedRootResult &out,
	bool hasSamplerOverride = false, uint8_t samplerOverrideMode = 0,
	bool sampler0IsComparison = false, bool shaderDeclaresS0 = false);

// Clears cached augmented root signatures and device-owned IniParams upload state.
void DX12ClearDerivedRootSignatures();
void DX12ClearDerivedRootSignaturesForDevice(ID3D12Device *device);

// Looks up the stored game root signature for a recorded PSO when command-list root tracking was idle.
ID3D12RootSignature *DX12GetStoredPsoRootSignature(ID3D12PipelineState *pipeline, bool isCompute);

// RAII scope that binds an augmented root signature (with optional injected IniParams SRV
// and/or overridden s0 sampler descriptor), replays tracked game root arguments, and restores
// the game's original root signature, descriptor heaps, and root arguments on destruction.
class DX12AugmentedRootBindScope {
public:
	DX12AugmentedRootBindScope() = default;
	DX12AugmentedRootBindScope(const DX12AugmentedRootBindScope &) = delete;
	DX12AugmentedRootBindScope &operator=(const DX12AugmentedRootBindScope &) = delete;
	~DX12AugmentedRootBindScope();

	bool Bind(ID3D12GraphicsCommandList *list, DX12SimulateContext &state,
		ID3D12RootSignature *augmentedRoot, UINT iniParamsRootParam, bool iniParamsIsBuffer,
		bool isCompute, const float *iniParams = nullptr,
		int iniParamsTableSlot = -1, bool hasSamplerTableOverride = false,
		uint8_t samplerOverrideMode = 0, bool sampler0IsComparison = false,
		const std::vector<DX12AugmentedTableSrvPatch> *srvPatches = nullptr);

	bool Bind(ID3D12GraphicsCommandList *list, DX12SimulateContext &state,
		ID3D12RootSignature *augmentedRoot, const DX12AugmentedBindOptions &options,
		bool isCompute, const float *iniParams = nullptr,
		const std::vector<DX12AugmentedTableSrvPatch> *srvPatches = nullptr)
	{
		return Bind(list, state, augmentedRoot, options.iniParamsRootParam, options.iniParamsIsBuffer,
			isCompute, iniParams, options.iniParamsTableSlot, options.hasSamplerTableOverride,
			options.samplerOverrideMode, options.sampler0IsComparison, srvPatches);
	}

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
