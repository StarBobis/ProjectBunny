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
	UINT auxSrvRootParam = UINT_MAX; // 1-DWORD descriptor table for t0..t{N-1}, space120
	UINT auxSrvCount = 0;
	UINT originalParamCount = 0;
	bool iniParamsIsBuffer = false;
	bool iniParamsIsRootCbv = false;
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
	UINT auxSrvRootParam = UINT_MAX;
	bool iniParamsIsBuffer = false;
	bool iniParamsIsRootCbv = false;
	bool hasSamplerTableOverride = false;
	uint8_t samplerOverrideMode = 0;
	bool sampler0IsComparison = false;
};

// Inspects a DXBC or DXIL shader to determine whether it declares IniParams
// (Root CBV at b0, space120, or Texture1D<float4> / Buffer<float4> at configuredRegister or named "IniParams").
bool DX12ShaderDetectIniParams(const void *bytes, SIZE_T size, int configuredRegister,
	UINT *outRegister, bool *outIsBuffer, bool *outIsRootCbv = nullptr);

// Inspects a DXIL shader to determine how many auxiliary SRVs (t0..t{N-1}, space120) it declares.
UINT DX12ShaderDetectAuxSrvs(const void *bytes, SIZE_T size);

// Inspects a DXBC or DXIL shader to determine whether it declares space-0 sampler s0
// (and whether s0 is a comparison sampler).
void DX12ShaderDetectSampler0(const void *bytes, SIZE_T size,
	bool *outDeclared, bool *outComparison);

// Augments a game root signature with ALLOW_STREAM_OUTPUT, a 1-slot SRV
// descriptor table (or in-table injection for covering/unbounded space-0 SRV
// tables) for IniParams, an optional 1-DWORD space120 aux SRV table (t0..t{N-1}),
// and/or caller-graphics s0 sampler overrides.
// Returns true iff an augmented root signature or bind-time table override is active.
bool DX12AugmentRootSignature(ID3D12Device *device, UINT nodeMask, ID3D12RootSignature *originalRoot,
	bool needStreamOutput, int iniParamsSlot, bool needIniParams, bool iniParamsIsBuffer,
	bool isCompute, DX12AugmentedRootResult &out,
	bool hasSamplerOverride = false, uint8_t samplerOverrideMode = 0,
	bool sampler0IsComparison = false, bool shaderDeclaresS0 = false,
	bool iniParamsIsRootCbv = false, UINT auxSrvCount = 0);

// Clears cached augmented root signatures and device-owned IniParams upload state.
void DX12ClearDerivedRootSignatures();
void DX12ClearDerivedRootSignaturesForDevice(ID3D12Device *device);

// Returns a device-cached 1x1 RGBA8_UNORM (0,0,0,0) Texture2D SRV for unbound space120 aux SRV slots.
std::shared_ptr<const DX12TextureView> DX12GetOrCreateZeroBlack1x1TextureView(ID3D12Device *device);

// Fast lock-free probe and pre-submit flush for deferred Texture1D IniParams uploads
// recorded inside native D3D12 RenderPasses or Compute command lists.
bool DX12HasPendingIniParamsUploads() noexcept;
void DX12FlushPendingIniParamsUploads(ID3D12CommandQueue *queue,
	void (STDMETHODCALLTYPE *execute)(ID3D12CommandQueue *, UINT, ID3D12CommandList *const *));

// Test hook to exercise augmented root bind failure fallback without corrupting GPU state.
void DX12SetForceFailAugmentedRootBindForTest(bool forceFail) noexcept;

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
		const std::vector<DX12AugmentedTableSrvPatch> *srvPatches = nullptr,
		bool iniParamsIsRootCbv = false,
		UINT auxSrvRootParam = UINT_MAX,
		const std::vector<std::shared_ptr<const DX12TextureView>> *auxSrvViews = nullptr,
		bool deferAuxSrvToLegacy = false);

	bool Bind(ID3D12GraphicsCommandList *list, DX12SimulateContext &state,
		ID3D12RootSignature *augmentedRoot, const DX12AugmentedBindOptions &options,
		bool isCompute, const float *iniParams = nullptr,
		const std::vector<DX12AugmentedTableSrvPatch> *srvPatches = nullptr,
		const std::vector<std::shared_ptr<const DX12TextureView>> *auxSrvViews = nullptr,
		bool deferAuxSrvToLegacy = false)
	{
		return Bind(list, state, augmentedRoot, options.iniParamsRootParam, options.iniParamsIsBuffer,
			isCompute, iniParams, options.iniParamsTableSlot, options.hasSamplerTableOverride,
			options.samplerOverrideMode, options.sampler0IsComparison, srvPatches,
			options.iniParamsIsRootCbv, options.auxSrvRootParam, auxSrvViews, deferAuxSrvToLegacy);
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

// RAII guard for global ShaderRegex / ShaderFixes replacement PSOs that require an
// augmented root signature. If binding the augmented root signature fails (e.g., missing
// descriptor state), temporarily reverts the command list to the unaugmented game PSO so
// a mismatched PSO/root-signature pair can never reach the GPU and cause a TDR.
class DX12ShaderFixRootOrFallbackScope {
public:
	DX12ShaderFixRootOrFallbackScope() = default;
	DX12ShaderFixRootOrFallbackScope(const DX12ShaderFixRootOrFallbackScope &) = delete;
	DX12ShaderFixRootOrFallbackScope &operator=(const DX12ShaderFixRootOrFallbackScope &) = delete;
	~DX12ShaderFixRootOrFallbackScope();

	bool BindForBoundReplacement(ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
		bool isCompute, bool useShaderFixRoot = true);

private:
	DX12AugmentedRootBindScope rootScope;
	ID3D12GraphicsCommandList *fallbackList = nullptr;
	ID3D12PipelineState *restorePatchedPso = nullptr;
};
