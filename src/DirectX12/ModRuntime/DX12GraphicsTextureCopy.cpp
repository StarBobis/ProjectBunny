#include "DX12ModRuntimeInternal.h"
#include "DX12CapturedTexture.h"
#include "DirectXTex/DirectXTex.h"

std::optional<DX12GraphicsTextureSource> DX12GraphicsTextureSource::Parse(const std::wstring &value)
{
	DX12GraphicsTextureSource source;
	std::wstring_view operand = value;
	if (MigotoIniCommandListUtils::StartsWithI(value, L"resolve_msaa ")) {
		source.operation = Operation::ResolveMsaa;
		operand.remove_prefix(std::wstring_view(L"resolve_msaa ").size());
	} else if (MigotoIniCommandListUtils::StartsWithI(value, L"ref ")) {
		source.operation = Operation::Reference;
		operand.remove_prefix(4);
	} else if (MigotoIniCommandListUtils::StartsWithI(value, L"copy ")) {
		operand.remove_prefix(5);
	}
	auto text = Bunny::IniDocumentText::Trim(std::wstring(operand));
	source.unlessNull = Bunny::MigotoCommandListParserText::StripUnlessNull(text);
	const bool clear = !_wcsicmp(text.c_str(), L"null");
	if (clear || MigotoIniCommandListUtils::StartsWithI(text, L"Resource")) {
		if (clear)
			source.unlessNull = false; // An explicit null always clears the destination in DX11.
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
	const DX12TextureTransitions &states, D3D12_RESOURCE_STATES required, std::vector<D3D12_RESOURCE_BARRIER> &barriers)
{
	if (!source.gameAllocation)
		return true; // Owned snapshots keep the read states needed to copy or resolve them.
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
		if (!(before & required))
			barriers.push_back(Transition(source.resource.Get(), sub, before, required));
	}
	if (count && barriers.size() == count && std::ranges::all_of(barriers, [&](const auto &barrier) {
		return barrier.Transition.StateBefore == barriers.front().Transition.StateBefore;
	})) {
		barriers.resize(1);
		barriers.front().Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	}
	return count != 0;
}

bool SupportsColorResolve(ID3D12Device *device, const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT format)
{
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count <= 1 ||
		(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || format == DXGI_FORMAT_UNKNOWN ||
		DirectX::IsTypeless(format) || DirectX::IsDepthStencil(format))
		return false;
	if (desc.Format != format && (!DirectX::IsTypeless(desc.Format, false) || desc.Format != DirectX::MakeTypeless(format)))
		return false;
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
	return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
		(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE);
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
	ID3D12GraphicsCommandList *list, const DX12TextureView &source, UINT64 generation, DX12GraphicsTextureSource::Operation operation)
{
	if (!device || source.device != device || !list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed || (source.gameAllocation && state->computeBufferStateGeneration != generation))
		return {};
	auto desc = source.resource->GetDesc();
	const bool resolve = operation == DX12GraphicsTextureSource::Operation::ResolveMsaa;
	if (resolve && !SupportsColorResolve(device, desc, source.desc.Format))
		return {};
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	if (!SourceBarriers(device, source, desc, state->capturedTextureStates,
		resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE, barriers))
		return {};
	if (resolve) {
		desc.SampleDesc = {1, 0};
		desc.Format = source.desc.Format;
	}
	desc.Alignment = 0;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = desc.SampleDesc.Count == 1 ? D3D12_RESOURCE_FLAG_NONE :
		desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> texture;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	// An owned MSAA snapshot can be resolved and sampled by independent readers without changing its state.
	const bool colorMsaa = desc.SampleDesc.Count > 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	const auto readState = colorMsaa ? DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE : DX12ModTextureReadState;
	if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, readState,
		nullptr, IID_PPV_ARGS(&texture))) || !DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};
	const auto view = FullTextureView(desc, source.desc);
	device->CreateShaderResourceView(texture.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());

	// A command list may be replayed after F10 or after the destination name is reassigned.
	// Both allocations outlive the recording and return to their initial states on each replay.
	DX12RetainRecordedPipelineObject(list, state, source.resource.Get());
	DX12RetainRecordedPipelineObject(list, state, texture.Get());
	barriers.push_back(Transition(texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		readState, resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST));
	DX12InternalReplayScope replay;
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	if (resolve) {
		for (UINT slice = 0; slice < desc.DepthOrArraySize; ++slice)
			list->ResolveSubresource(texture.Get(), slice, source.resource.Get(), slice, desc.Format);
	} else {
		list->CopyResource(texture.Get(), source.resource.Get());
	}
	for (auto &barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	return std::make_shared<DX12TextureView>(device, texture.Get(), view, heap.Get(), 0);
}
