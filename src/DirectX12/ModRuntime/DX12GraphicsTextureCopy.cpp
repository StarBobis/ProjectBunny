#include "DX12ModRuntimeInternal.h"
#include "DX12CapturedTexture.h"

std::optional<DX12GraphicsTextureSource> DX12GraphicsTextureSource::Parse(const std::wstring &value)
{
	DX12GraphicsTextureSource source;
	const bool explicitCopy = !_wcsnicmp(value.c_str(), L"copy ", 5);
	const bool reference = !_wcsnicmp(value.c_str(), L"ref ", 4);
	source.copy = !reference; // A DX11 custom resource destination defaults to a full copy.
	auto text = Bunny::IniDocumentText::Trim(value.substr(explicitCopy ? 5 : reference ? 4 : 0));
	source.unlessNull = Bunny::MigotoCommandListParserText::StripUnlessNull(text);
	if (!_wcsicmp(text.c_str(), L"null") || MigotoIniCommandListUtils::StartsWithI(text, L"Resource")) {
		source.resource = std::move(text);
		return source;
	}
	if (!Bunny::MigotoCommandListParser::ParseTarget(text, &source.target) ||
		source.target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		(source.target.stage != Bunny::CommandListShaderStage::Pixel && source.target.stage != Bunny::CommandListShaderStage::Vertex))
		return {};
	return source;
}

namespace {
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *resource, UINT subresource,
	D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {resource, subresource, before, after};
	return barrier;
}

bool SourceBarriers(ID3D12Device *device, const DX12TextureView &source, const D3D12_RESOURCE_DESC &desc,
	const DX12TextureTransitions &states, std::vector<D3D12_RESOURCE_BARRIER> &barriers)
{
	if (!source.gameAllocation)
		return true; // Owned textures remain in DX12ModTextureReadState.
	D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format, sizeof(format))) || !format.PlaneCount)
		return false;
	const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
	const UINT count = slices * desc.MipLevels * format.PlaneCount;
	// DX11 copies the complete resource, including subresources outside the source SRV.
	for (UINT sub = 0; sub < count; ++sub) {
		D3D12_RESOURCE_STATES before;
		if (!states.Find(source.gameAllocation, sub, before))
			return false;
		if (!(before & D3D12_RESOURCE_STATE_COPY_SOURCE))
			barriers.push_back(Transition(source.resource.Get(), sub, before, D3D12_RESOURCE_STATE_COPY_SOURCE));
	}
	if (count && barriers.size() == count && std::ranges::all_of(barriers, [&](const auto &barrier) {
		return barrier.Transition.StateBefore == barriers.front().Transition.StateBefore;
	})) {
		barriers.resize(1);
		barriers.front().Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	}
	return count != 0;
}

D3D12_SHADER_RESOURCE_VIEW_DESC FullTextureView(const D3D12_RESOURCE_DESC &desc,
	const D3D12_SHADER_RESOURCE_VIEW_DESC &source)
{
	auto view = DX12DefaultTextureSrv(desc);
	view.Format = source.Format;
	if (source.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || source.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
		if (desc.DepthOrArraySize == 6) {
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
			view.TextureCube = {0, desc.MipLevels, 0};
		} else {
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
			view.TextureCubeArray = {0, desc.MipLevels, 0, UINT(desc.DepthOrArraySize / 6), 0};
		}
	} else {
		const UINT plane = source.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ? source.Texture2D.PlaneSlice :
			source.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ? source.Texture2DArray.PlaneSlice : 0;
		if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D)
			view.Texture2D.PlaneSlice = plane;
		else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
			view.Texture2DArray.PlaneSlice = plane;
	}
	return view;
}
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::Copy(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, const DX12TextureView &source, UINT64 generation)
{
	if (!device || source.device != device || !list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed || (source.gameAllocation && state->computeBufferStateGeneration != generation))
		return {};
	auto desc = source.resource->GetDesc();
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	if (!SourceBarriers(device, source, desc, state->capturedTextureStates, barriers))
		return {};
	desc.Alignment = 0;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = desc.SampleDesc.Count == 1 ? D3D12_RESOURCE_FLAG_NONE :
		desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, DX12ModTextureReadState,
		nullptr, IID_PPV_ARGS(&texture))) || !DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};
	const auto view = FullTextureView(desc, source.desc);
	device->CreateShaderResourceView(texture.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());

	// A command list may be replayed after F10 or after the destination name is reassigned.
	// Both allocations outlive the recording and return to their initial states on each replay.
	DX12RetainRecordedPipelineObject(list, state, source.resource.Get());
	DX12RetainRecordedPipelineObject(list, state, texture.Get());
	barriers.push_back(Transition(texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		DX12ModTextureReadState, D3D12_RESOURCE_STATE_COPY_DEST));
	DX12InternalReplayScope replay;
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	list->CopyResource(texture.Get(), source.resource.Get());
	for (auto &barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	return std::make_shared<DX12TextureView>(device, texture.Get(), view, heap.Get(), 0);
}
