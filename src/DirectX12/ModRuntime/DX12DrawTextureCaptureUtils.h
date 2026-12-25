#pragma once

#include <d3d12.h>
#include <string>
#include <memory>
#include <optional>
#include <wrl/client.h>
#include "Config/DX12Config.h"

struct DX12TextureView;
struct DX12OutputDescriptor;
class DX12CustomComputeSession;
enum class DX12NamedTextureResult { OtherResource, Unavailable, MissingFile, Resolved };
class DX12DescriptorSummary;
struct DX12GraphicsTextureSource {
	enum class Operation { Copy, Reference, ResolveMsaa, CopyDesc };
	Bunny::CommandListTarget target;
	std::wstring resource;
	Operation operation = Operation::Copy;
	Bunny::ResourceCopyOptionFlags options = Bunny::ResourceCopyOptionFlags::None;
	bool unlessNull = false;
	bool SetViewport() const { return Bunny::HasCopyOption(options, Bunny::ResourceCopyOptionFlags::SetViewport); }
	bool NoViewCache() const { return Bunny::HasCopyOption(options, Bunny::ResourceCopyOptionFlags::NoViewCache); }
	bool ReuseUnchanged() const { return Bunny::HasCopyOption(options, Bunny::ResourceCopyOptionFlags::ReuseUnchanged); }
	bool Mono() const { return Bunny::HasCopyOption(options, Bunny::ResourceCopyOptionFlags::Mono); }
	static std::optional<DX12GraphicsTextureSource> Parse(const std::wstring &value);
};

bool DX12ResolveDynamicSlot(MigotoCommandVmUtils::State &vm, const Bunny::CommandListTarget &target,
	const std::wstring &iniNamespace, uint32_t *outSlot);
bool DX12ResolveSlotRange(MigotoCommandVmUtils::State &vm, const Bunny::CommandListTarget &target,
	const std::wstring &iniNamespace, uint32_t *outFirst, uint32_t *outCount);

bool DX12EnsureNamedRenderTargetView(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outResource, D3D12_CPU_DESCRIPTOR_HANDLE &outRtv,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap, D3D12_RESOURCE_STATES &outRestoreState,
	bool requireRenderTargetFlag = false);
bool DX12EnsureNamedDepthStencilView(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outResource, D3D12_CPU_DESCRIPTOR_HANDLE &outDsv,
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap, D3D12_RESOURCE_STATES &outRestoreState);
bool DX12EnsureNamedStreamOutputBuffer(ID3D12Device *device, const std::wstring &name,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outBuffer, Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter,
	UINT64 &outByteWidth, D3D12_RESOURCE_STATES &outRestoreState);
bool DX12EnsureStreamOutputCounterForBuffer(ID3D12Device *device, ID3D12Resource *buffer,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter);
bool DX12CreateTypedRtvForResource(ID3D12Device *device, ID3D12Resource *resource,
	D3D12_CPU_DESCRIPTOR_HANDLE &outRtv, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap,
	DXGI_FORMAT preferredFormat = DXGI_FORMAT_UNKNOWN);
bool DX12CreateTypedDsvForResource(ID3D12Device *device, ID3D12Resource *resource,
	D3D12_CPU_DESCRIPTOR_HANDLE &outDsv, Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> &outHeap,
	DXGI_FORMAT preferredFormat = DXGI_FORMAT_UNKNOWN);
bool DX12FindNamedStreamOutputCounter(D3D12_GPU_VIRTUAL_ADDRESS bufferVa,
	Microsoft::WRL::ComPtr<ID3D12Resource> &outCounter, UINT64 &outCounterOffset);
void DX12ZeroStreamOutputCounter(ID3D12GraphicsCommandList *list, ID3D12Resource *counter);
void DX12InvalidateLoadedResourceViews(const std::wstring &name);
bool DX12ReadUploadBytes(ID3D12Resource *source, UINT64 offset, UINT bytes, void *destination);

class DX12DrawTextureCaptureUtils
{
public:
	static std::shared_ptr<const DX12TextureView> NullView(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const Bunny::CommandListTarget &target, const DX12DescriptorSummary *native, UINT64 generation);
	static void ClearNullViewsLocked();
	static void ClearCopyReusePool();
	static DX12NamedTextureResult ReadNamedView(ID3D12Device *device, ID3D12GraphicsCommandList *list, const DX12CustomComputeSession *session,
		const std::wstring &name, std::shared_ptr<const DX12TextureView> &view,
		uint32_t *matchFormat = nullptr, const std::wstring *sourceName = nullptr);
	static bool ReadView(ID3D12Device *device, SIZE_T cpuHandle, std::shared_ptr<const DX12TextureView> &view);
	static std::shared_ptr<const DX12TextureView> Copy(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12TextureView &source, UINT64 generation, DX12GraphicsTextureSource::Operation operation,
		const std::wstring *destinationName = nullptr);
	static bool Save(const std::wstring &name, const std::shared_ptr<const DX12TextureView> &view, UINT64 generation, uint32_t matchFormat = UINT32_MAX);
	static std::shared_ptr<const DX12TextureView> CaptureIniParams(ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64 generation);
	static std::shared_ptr<const DX12TextureView> CaptureCursor(ID3D12Device *device, ID3D12GraphicsCommandList *list, bool color);
	static std::shared_ptr<const DX12TextureView> ReadBackBuffer(
		ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64 generation, bool copy,
		DX12BackBufferSelect select = DX12BackBufferSelect::Active,
		const std::wstring *destinationName = nullptr);
	static std::shared_ptr<const DX12TextureView> ReadOutputTarget(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12OutputDescriptor &output, bool isDepth, bool copy, UINT64 generation,
		std::optional<D3D12_RESOURCE_STATES> explicitBeforeState = std::nullopt,
		const std::wstring *destinationName = nullptr);
	static std::shared_ptr<const DX12TextureView> ReadDepthTargetReusable(ID3D12Device *device, ID3D12GraphicsCommandList *list,
		const DX12OutputDescriptor &output, const std::wstring &destinationName, UINT64 generation);
};
