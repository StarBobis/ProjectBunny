#include "DX12ModRuntimeInternal.h"
#include "DX12CapturedTexture.h"
#include "DirectXTex/DirectXTex.h"

std::optional<DX12GraphicsTextureSource> DX12GraphicsTextureSource::Parse(const std::wstring &value)
{
	DX12GraphicsTextureSource source;
	auto text = Bunny::MigotoCommandListParserText::StripCopyOptions(value, source.options);
	if (text.empty())
		return {};
	if (MigotoIniCommandListUtils::StartsWithI(text, L"sample ") ||
		MigotoIniCommandListUtils::StartsWithI(text, L"recording ") ||
		MigotoIniCommandListUtils::StartsWithI(text, L"palette ") ||
		MigotoIniCommandListUtils::StartsWithI(text, L"previous ") ||
		MigotoIniCommandListUtils::StartsWithI(text, L"peer ") ||
		text.find(L"->") != std::wstring::npos)
		return {};
	if (Bunny::HasCopyOption(source.options, Bunny::ResourceCopyOptionFlags::CopyDesc))
		source.operation = Operation::CopyDesc;
	else if (Bunny::HasCopyOption(source.options, Bunny::ResourceCopyOptionFlags::ResolveMsaa))
		source.operation = Operation::ResolveMsaa;
	else if (Bunny::HasCopyOption(source.options, Bunny::ResourceCopyOptionFlags::Reference))
		source.operation = Operation::Reference;
	else
		source.operation = Operation::Copy;
	source.unlessNull = Bunny::HasCopyOption(source.options, Bunny::ResourceCopyOptionFlags::UnlessNull);
	const bool clear = !_wcsicmp(text.c_str(), L"null");
	if (clear || MigotoIniCommandListUtils::StartsWithI(text, L"Resource")) {
		if (clear)
			source.unlessNull = false; // An explicit null always clears the destination in DX11.
		source.resource = std::move(text);
		return source;
	}
	if (!Bunny::MigotoCommandListParser::ParseTarget(text, &source.target, true, false))
		return {};
	const bool validTextureTarget =
		source.target.kind == Bunny::CommandListTargetKind::ShaderResource ||
		source.target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
		source.target.kind == Bunny::CommandListTargetKind::RenderTarget ||
		source.target.kind == Bunny::CommandListTargetKind::DepthStencil ||
		source.target.kind == Bunny::CommandListTargetKind::BackBuffer ||
		source.target.kind == Bunny::CommandListTargetKind::IniParams ||
		source.target.kind == Bunny::CommandListTargetKind::CursorMask ||
		source.target.kind == Bunny::CommandListTargetKind::CursorColor ||
		source.target.kind == Bunny::CommandListTargetKind::This;
	if (!validTextureTarget)
		return {};
	return source;
}

bool DX12ResolveDynamicSlot(MigotoCommandVmUtils::State &vm, const Bunny::CommandListTarget &target,
	const std::wstring &iniNamespace, uint32_t *outSlot)
{
	if (!outSlot)
		return false;
	if (!target.IsDynamicSlot()) {
		*outSlot = target.slot;
		return true;
	}
	const uint32_t limit = target.MaxSlotCount();
	if (!limit)
		return false;
	auto context = vm.Context(iniNamespace);
	context.requireDeclaredVariables = true;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	Parser parser(target.slotExpression, context, Parser::Mode::Validated);
	const double value = parser.Parse();
	if (!parser.ok || !std::isfinite(value) || value < 0.0)
		return false;
	const double truncated = std::trunc(value);
	if (truncated >= static_cast<double>(limit))
		return false;
	*outSlot = static_cast<uint32_t>(truncated);
	return true;
}

bool DX12ResolveSlotRange(MigotoCommandVmUtils::State &vm, const Bunny::CommandListTarget &target,
	const std::wstring &iniNamespace, uint32_t *outFirst, uint32_t *outCount)
{
	if (!outFirst || !outCount || !target.IsRange())
		return false;
	const uint32_t limit = target.MaxSlotCount();
	if (!limit)
		return false;
	auto context = vm.Context(iniNamespace);
	context.requireDeclaredVariables = true;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	Parser startParser(target.rangeStartExpression, context, Parser::Mode::Validated);
	const double start = startParser.Parse();
	Parser endParser(target.rangeEndExpression, context, Parser::Mode::Validated);
	const double end = endParser.Parse();
	if (!startParser.ok || !endParser.ok || !std::isfinite(start) || !std::isfinite(end) ||
		end < start || start < 0.0 || end >= static_cast<double>(limit))
		return false;
	const double low = std::trunc(start);
	const double high = std::trunc(end);
	const double length = high - low + 1.0;
	if (length < 1.0 || length > static_cast<double>(limit))
		return false;
	*outFirst = static_cast<uint32_t>(low);
	*outCount = static_cast<uint32_t>(length);
	return true;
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
	const DX12TextureTransitions &states, bool localStatesCurrent, D3D12_RESOURCE_STATES required,
	std::vector<D3D12_RESOURCE_BARRIER> &barriers)
{
	if (!source.gameAllocation)
		return true; // Owned snapshots keep the read states needed to copy or resolve them.
	D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format, sizeof(format))) || !format.PlaneCount)
		return false;
	const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
	const UINT count = slices * desc.MipLevels * format.PlaneCount;
	// DX11 copies the complete resource, including subresources outside the source SRV.
	D3D12_RESOURCE_STATES globalTrackedState = D3D12_RESOURCE_STATE_COMMON;
	bool hasGlobalReadState = false;
	bool queriedGlobal = false;
	for (UINT sub = 0; sub < count; ++sub) {
		D3D12_RESOURCE_STATES before;
		if (!localStatesCurrent || !states.Find(source.gameAllocation, sub, before)) {
			if (!queriedGlobal) {
				queriedGlobal = true;
				bool known = false, barrierTracked = false;
				if (DX12GetResourceCurrentState(source.resource.Get(), &globalTrackedState, &known, &barrierTracked) &&
					known && barrierTracked &&
					(globalTrackedState & ~D3D12_RESOURCE_STATE_GENERIC_READ) == 0) {
					hasGlobalReadState = true;
				}
			}
			if (!hasGlobalReadState)
				return false;
			before = globalTrackedState;
		}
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

struct TextureCopyReuseEntry {
	UINT64 generation = 0;
	ID3D12Device *device = nullptr;
	D3D12_RESOURCE_DESC desc{};
	DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
	D3D12_SRV_DIMENSION viewDimension = D3D12_SRV_DIMENSION_UNKNOWN;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_COMMON;
	UINT64 lastUsedPresent = 0;
	std::shared_ptr<DX12TextureView> view;
};

constexpr size_t kMaxTextureCopyReuseEntries = 64;
std::mutex gTextureCopyReuseMutex;
std::vector<TextureCopyReuseEntry> gTextureCopyReusePool;
std::atomic<bool> gTextureCopyReuseNonEmpty{false};

bool TextureCopyDescMatches(const D3D12_RESOURCE_DESC &a, const D3D12_RESOURCE_DESC &b)
{
	return a.Dimension == b.Dimension &&
		a.Width == b.Width &&
		a.Height == b.Height &&
		a.DepthOrArraySize == b.DepthOrArraySize &&
		a.MipLevels == b.MipLevels &&
		a.Format == b.Format &&
		a.SampleDesc.Count == b.SampleDesc.Count &&
		a.SampleDesc.Quality == b.SampleDesc.Quality &&
		a.Flags == b.Flags;
}

std::shared_ptr<DX12TextureView> AcquireReusableTextureCopy(ID3D12Device *device, UINT64 generation,
	const D3D12_RESOURCE_DESC &desc, const D3D12_SHADER_RESOURCE_VIEW_DESC &viewDesc,
	D3D12_RESOURCE_STATES readState)
{
	std::lock_guard lock(gTextureCopyReuseMutex);
	// Drop stale-generation entries opportunistically.
	std::erase_if(gTextureCopyReusePool, [generation](const TextureCopyReuseEntry &e) {
		return e.generation != generation;
	});
	const UINT64 currentPresent = static_cast<UINT64>(static_cast<uint32_t>(DX12RuntimeState::GetPresentCount()));
	for (auto &entry : gTextureCopyReusePool) {
		if (entry.device != device || !entry.view || !entry.view->resource)
			continue;
		if (entry.srvFormat != viewDesc.Format || entry.viewDimension != viewDesc.ViewDimension ||
			entry.readState != readState || !TextureCopyDescMatches(entry.desc, desc))
			continue;
		// Reuse only when no named binding, pool slot, or unreset command list retains this allocation.
		if (entry.view.use_count() != 1)
			continue;
		entry.view->resource->AddRef();
		const ULONG comRefs = entry.view->resource->Release();
		if (comRefs != 1)
			continue;
		entry.lastUsedPresent = currentPresent;
		return entry.view;
	}
	gTextureCopyReuseNonEmpty.store(!gTextureCopyReusePool.empty(), std::memory_order_release);
	return {};
}

void RememberReusableTextureCopy(ID3D12Device *device, UINT64 generation,
	const D3D12_RESOURCE_DESC &desc, const D3D12_SHADER_RESOURCE_VIEW_DESC &viewDesc,
	D3D12_RESOURCE_STATES readState, const std::shared_ptr<DX12TextureView> &view)
{
	if (!device || !view || !view->resource)
		return;
	std::lock_guard lock(gTextureCopyReuseMutex);
	std::erase_if(gTextureCopyReusePool, [generation](const TextureCopyReuseEntry &e) {
		return e.generation != generation;
	});
	if (gTextureCopyReusePool.size() >= kMaxTextureCopyReuseEntries) {
		auto evict = std::find_if(gTextureCopyReusePool.begin(), gTextureCopyReusePool.end(),
			[](const TextureCopyReuseEntry &e) { return !e.view || e.view.use_count() == 1; });
		if (evict != gTextureCopyReusePool.end())
			gTextureCopyReusePool.erase(evict);
		else
			gTextureCopyReusePool.erase(gTextureCopyReusePool.begin());
	}
	const UINT64 currentPresent = static_cast<UINT64>(static_cast<uint32_t>(DX12RuntimeState::GetPresentCount()));
	gTextureCopyReusePool.push_back(TextureCopyReuseEntry{
		generation, device, desc, viewDesc.Format, viewDesc.ViewDimension, readState, currentPresent, view
	});
	gTextureCopyReuseNonEmpty.store(true, std::memory_order_release);
}

void ApplyDestinationCopyOverrides(ID3D12Device *device, D3D12_RESOURCE_DESC &desc,
	DXGI_FORMAT &srvFormat, const std::wstring *destinationName)
{
	if (!device || !destinationName || destinationName->empty())
		return;
	Bunny::ResourceConfig cfg;
	bool found = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto it = gModResources.find(*destinationName);
	if (it == gModResources.end())
		it = gModResources.find(Bunny::IniDocumentText::ToLower(*destinationName));
	if (it != gModResources.end()) {
		cfg = it->second;
		found = true;
	}
	ReleaseSRWLockShared(&gModLock);
	if (!found)
		return;

	if (!cfg.format.empty()) {
		const DXGI_FORMAT parsed = ParseDx12ResourceFormat(cfg.format);
		if (parsed != DXGI_FORMAT_UNKNOWN) {
			const DXGI_FORMAT srcTypeless = DirectX::MakeTypeless(desc.Format);
			const DXGI_FORMAT dstTypeless = DirectX::MakeTypeless(parsed);
			if (parsed == desc.Format || (srcTypeless != DXGI_FORMAT_UNKNOWN && srcTypeless == dstTypeless))
				srvFormat = DirectX::IsDepthStencil(parsed) ? srvFormat : parsed;
		}
	}
	const bool isDepth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
		DirectX::IsDepthStencil(desc.Format);
	if (!isDepth) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ srvFormat != DXGI_FORMAT_UNKNOWN ? srvFormat : desc.Format };
		const bool hasSupport = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
		const bool wantRt = (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)) != 0;
		const bool wantUav = desc.SampleDesc.Count == 1 &&
			(cfg.modeUav || (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0);
		if (wantRt && (!hasSupport || (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)))
			desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		if (wantUav && hasSupport && (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW))
			desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
}
}

void DX12DrawTextureCaptureUtils::ClearCopyReusePool()
{
	std::lock_guard lock(gTextureCopyReuseMutex);
	gTextureCopyReusePool.clear();
	gTextureCopyReuseNonEmpty.store(false, std::memory_order_release);
}

void DX12EvictIdleTextureCopyReusePool(UINT64 currentPresent, bool underPressure)
{
	if (!gTextureCopyReuseNonEmpty.load(std::memory_order_relaxed))
		return;
	std::vector<std::shared_ptr<DX12TextureView>> evicted;
	{
		std::unique_lock lock(gTextureCopyReuseMutex, std::try_to_lock);
		if (!lock)
			return;
		const UINT64 maxIdle = underPressure ? 600ull : 3600ull;
		std::erase_if(gTextureCopyReusePool, [&](TextureCopyReuseEntry &entry) {
			if (!entry.view || !entry.view->resource) {
				if (entry.view)
					evicted.push_back(std::move(entry.view));
				return true;
			}
			const UINT64 idlePresents = currentPresent >= entry.lastUsedPresent
				? (currentPresent - entry.lastUsedPresent) : 0ull;
			if (idlePresents < maxIdle || entry.view.use_count() != 1)
				return false;
			evicted.push_back(std::move(entry.view));
			return true;
		});
		gTextureCopyReuseNonEmpty.store(!gTextureCopyReusePool.empty(), std::memory_order_release);
	}
}

static DXGI_FORMAT CopyDescDepthToSrvFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_TYPELESS:
		return DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_TYPELESS:
		return DXGI_FORMAT_R16_UNORM;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
		return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
		return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
	default:
		return format;
	}
}

static DXGI_FORMAT CopyDescDepthToTypeless(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
	case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_TYPELESS;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
	default:                               return format;
	}
}

static UINT ComputeCopyDescFullMipLevels(UINT64 width, UINT height, UINT depth)
{
	UINT64 maxDim = (std::max)(width, static_cast<UINT64>((std::max)(height, depth)));
	UINT mips = 1;
	while (maxDim > 1) {
		maxDim >>= 1;
		++mips;
	}
	return mips;
}

static DXGI_FORMAT LookupDestinationOverrideFormat(const std::wstring *destinationName)
{
	if (!destinationName || destinationName->empty())
		return DXGI_FORMAT_UNKNOWN;
	std::wstring formatStr;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto it = gModResources.find(*destinationName);
	if (it == gModResources.end())
		it = gModResources.find(Bunny::IniDocumentText::ToLower(*destinationName));
	if (it != gModResources.end())
		formatStr = it->second.format;
	ReleaseSRWLockShared(&gModLock);
	return formatStr.empty() ? DXGI_FORMAT_UNKNOWN : ParseDx12ResourceFormat(formatStr);
}

static bool ApplyDestinationTextureOverrides(D3D12_RESOURCE_DESC &desc, DXGI_FORMAT &srvFormat, const std::wstring *destinationName)
{
	if (!destinationName || destinationName->empty())
		return false;
	Bunny::ResourceConfig cfg;
	bool found = false;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	auto it = gModResources.find(*destinationName);
	if (it == gModResources.end())
		it = gModResources.find(Bunny::IniDocumentText::ToLower(*destinationName));
	if (it != gModResources.end()) {
		cfg = it->second;
		found = true;
	}
	ReleaseSRWLockShared(&gModLock);
	if (!found)
		return false;

	if (cfg.textureWidth != UINT32_MAX && cfg.textureWidth > 0)
		desc.Width = cfg.textureWidth;
	if (cfg.textureHeight != UINT32_MAX && cfg.textureHeight > 0 && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
		desc.Height = cfg.textureHeight;
	if (cfg.widthMultiply > 0.0f && cfg.widthMultiply != 1.0f)
		desc.Width = (std::max)(UINT64{1}, static_cast<UINT64>(double(desc.Width) * cfg.widthMultiply));
	if (cfg.heightMultiply > 0.0f && cfg.heightMultiply != 1.0f && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
		desc.Height = (std::max)(UINT{1}, static_cast<UINT>(double(desc.Height) * cfg.heightMultiply));
	const std::wstring lowerType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfg.type));
	const bool isExplicitCube = lowerType == L"texturecube" || lowerType == L"texturecubearray";
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && cfg.textureDepth != UINT32_MAX && cfg.textureDepth > 0)
		desc.DepthOrArraySize = static_cast<UINT16>(cfg.textureDepth);
	else if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && isExplicitCube)
		desc.DepthOrArraySize = static_cast<UINT16>((cfg.hasArraySize && cfg.arraySize > 0 ? cfg.arraySize : 1u) * 6u);
	else if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && cfg.hasArraySize && cfg.arraySize > 0)
		desc.DepthOrArraySize = static_cast<UINT16>(cfg.arraySize);
	if (cfg.textureMipLevels == 0u) {
		desc.MipLevels = static_cast<UINT16>(ComputeCopyDescFullMipLevels(
			desc.Width,
			desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1u : desc.Height,
			desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1u));
	} else if (cfg.textureMipLevels != UINT32_MAX) {
		desc.MipLevels = static_cast<UINT16>(cfg.textureMipLevels);
	}
	if (!cfg.format.empty()) {
		const DXGI_FORMAT parsed = ParseDx12ResourceFormat(cfg.format);
		if (parsed != DXGI_FORMAT_UNKNOWN) {
			desc.Format = parsed;
			srvFormat = CopyDescDepthToSrvFormat(parsed);
		}
	}
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		if (cfg.msaaCount > 0) {
			desc.SampleDesc.Count = static_cast<UINT>(cfg.msaaCount);
			desc.SampleDesc.Quality = cfg.msaaQuality >= 0 ? static_cast<UINT>(cfg.msaaQuality) : 0u;
		} else if (cfg.msaaQuality >= 0) {
			desc.SampleDesc.Quality = static_cast<UINT>(cfg.msaaQuality);
		}
	}
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
	if (cfg.bindFlagsMask) {
		if (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL)) {
			flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
			desc.Format = CopyDescDepthToTypeless(desc.Format);
			srvFormat = CopyDescDepthToSrvFormat(desc.Format);
		} else {
			if (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET))
				flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			if (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS))
				flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		}
		desc.Flags = flags;
	} else {
		if (cfg.modeUav && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && desc.SampleDesc.Count == 1)
			desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
	return true;
}

bool DX12BuildCopyDescSpecsForCallerRt0(
	ID3D12Resource *rt0Res, UINT rt0ViewFormat, const std::wstring &destinationName,
	D3D12_RESOURCE_DESC &outDesc, D3D12_SHADER_RESOURCE_VIEW_DESC &outSrvView)
{
	if (!rt0Res)
		return false;
	auto desc = rt0Res->GetDesc();
	auto srcSrvDesc = DX12DefaultTextureSrv(desc);
	if (rt0ViewFormat)
		srcSrvDesc.Format = static_cast<DXGI_FORMAT>(rt0ViewFormat);
	desc.Alignment = 0;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	const bool srcDepth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 || DirectX::IsDepthStencil(desc.Format);
	desc.Flags = srcDepth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL :
		(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
	if (srcDepth)
		desc.Format = CopyDescDepthToTypeless(desc.Format);
	else if (const DXGI_FORMAT typeless = DirectX::MakeTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
		desc.Format = typeless;
	DXGI_FORMAT srvFormat = srcDepth ? CopyDescDepthToSrvFormat(desc.Format) : srcSrvDesc.Format;
	ApplyDestinationTextureOverrides(desc, srvFormat, &destinationName);
	auto view = FullTextureView(desc, srcSrvDesc);
	if (srvFormat != DXGI_FORMAT_UNKNOWN)
		view.Format = srvFormat;
	outDesc = desc;
	outSrvView = view;
	return true;
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::Copy(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, const DX12TextureView &source, UINT64 generation,
	DX12GraphicsTextureSource::Operation operation, const std::wstring *destinationName)
{
	if (!device || source.device != device || !list)
		return {};
	const D3D12_COMMAND_LIST_TYPE listType = list->GetType();
	if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return {};
	if (operation != DX12GraphicsTextureSource::Operation::CopyDesc && !state->independentComputeAllowed)
		return {};
	const bool localStatesCurrent = state->computeBufferStateGeneration == generation;
	auto desc = source.resource->GetDesc();
	if (operation == DX12GraphicsTextureSource::Operation::CopyDesc) {
		desc.Alignment = 0;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		const bool srcDepth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 || DirectX::IsDepthStencil(desc.Format);
		desc.Flags = srcDepth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL :
			(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
		if (srcDepth)
			desc.Format = CopyDescDepthToTypeless(desc.Format);
		else if (const DXGI_FORMAT typeless = DirectX::MakeTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
			desc.Format = typeless;
		DXGI_FORMAT srvFormat = srcDepth ? CopyDescDepthToSrvFormat(desc.Format) : source.desc.Format;
		ApplyDestinationTextureOverrides(desc, srvFormat, destinationName);
		auto view = FullTextureView(desc, source.desc);
		if (srvFormat != DXGI_FORMAT_UNKNOWN)
			view.Format = srvFormat;
		if (destinationName && !destinationName->empty()) {
			if (auto pooled = DX12TryAcquireNamedCopyDescVariant(device, *destinationName, generation, desc, view)) {
				DX12RetainRecordedPipelineObject(list, state, pooled->resource.Get());
				return pooled;
			}
		}
		D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
		props.CreationNodeMask = props.VisibleNodeMask = 1;
		Microsoft::WRL::ComPtr<ID3D12Resource> texture;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		const bool colorMsaa = desc.SampleDesc.Count > 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		const auto readState = colorMsaa ? DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE : DX12ModTextureReadState;
		if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, readState,
			nullptr, IID_PPV_ARGS(&texture))) || !DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
			return {};
		device->CreateShaderResourceView(texture.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
		DX12RetainRecordedPipelineObject(list, state, texture.Get());
		auto created = std::make_shared<DX12TextureView>(device, texture.Get(), view, heap.Get(), 0);
		created->isCopyDescTexture = true;
		return created;
	}
	const bool resolve = operation == DX12GraphicsTextureSource::Operation::ResolveMsaa;
	const DXGI_FORMAT overrideResolveFmt = resolve ? LookupDestinationOverrideFormat(destinationName) : DXGI_FORMAT_UNKNOWN;
	const DXGI_FORMAT resolveFormat = overrideResolveFmt != DXGI_FORMAT_UNKNOWN ? overrideResolveFmt : source.desc.Format;
	if (resolve && (listType != D3D12_COMMAND_LIST_TYPE_DIRECT || !SupportsColorResolve(device, desc, resolveFormat)))
		return {};
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	if (!SourceBarriers(device, source, desc, state->capturedTextureStates, localStatesCurrent,
		resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE, barriers))
		return {};
	if (resolve) {
		desc.SampleDesc = {1, 0};
		desc.Format = resolveFormat;
	}
	desc.Alignment = 0;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = desc.SampleDesc.Count == 1 ? D3D12_RESOURCE_FLAG_NONE :
		desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	DXGI_FORMAT srvFormat = resolve ? resolveFormat : source.desc.Format;
	ApplyDestinationCopyOverrides(device, desc, srvFormat, destinationName);
	// An owned MSAA snapshot can be resolved and sampled by independent readers without changing its state.
	const bool colorMsaa = desc.SampleDesc.Count > 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	const D3D12_RESOURCE_STATES baseReadState = listType == D3D12_COMMAND_LIST_TYPE_COMPUTE ?
		(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE) : DX12ModTextureReadState;
	const auto readState = colorMsaa ? (baseReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE) : baseReadState;
	auto view = FullTextureView(desc, source.desc);
	if (srvFormat != DXGI_FORMAT_UNKNOWN)
		view.Format = srvFormat;

	std::shared_ptr<DX12TextureView> resultView = AcquireReusableTextureCopy(device, generation, desc, view, readState);
	if (!resultView) {
		D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
		props.CreationNodeMask = props.VisibleNodeMask = 1;
		Microsoft::WRL::ComPtr<ID3D12Resource> texture;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, readState,
			nullptr, IID_PPV_ARGS(&texture))) || !DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
			return {};
		device->CreateShaderResourceView(texture.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
		resultView = std::make_shared<DX12TextureView>(device, texture.Get(), view, heap.Get(), 0);
		RememberReusableTextureCopy(device, generation, desc, view, readState, resultView);
	}

	// A command list may be replayed after F10 or after the destination name is reassigned.
	// Both allocations outlive the recording and return to their initial states on each replay.
	DX12RetainRecordedPipelineObject(list, state, source.resource.Get());
	DX12RetainRecordedPipelineObject(list, state, resultView->resource.Get());
	barriers.push_back(Transition(resultView->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		readState, resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST));
	DX12InternalReplayScope replay;
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	if (resolve) {
		for (UINT slice = 0; slice < desc.DepthOrArraySize; ++slice)
			list->ResolveSubresource(resultView->resource.Get(), slice, source.resource.Get(), slice, desc.Format);
	} else {
		list->CopyResource(resultView->resource.Get(), source.resource.Get());
	}
	for (auto &barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	return resultView;
}

namespace {
DXGI_FORMAT DepthFormatToSrvFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_TYPELESS:
		return DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_TYPELESS:
		return DXGI_FORMAT_R16_UNORM;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
		return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
		return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
	default:
		return format;
	}
}

DXGI_FORMAT DepthFormatToTypelessBacking(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
	case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_TYPELESS;
	case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
	default:                               return format;
	}
}

std::shared_ptr<const DX12TextureView> UploadRgba8Texture2D(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	UINT width, UINT height, const std::vector<uint8_t> &rgba)
{
	if (!device || !width || !height || rgba.size() < size_t(width) * size_t(height) * 4u)
		return {};
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT numRows = 0;
	UINT64 rowSize = 0, totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);
	if (!totalBytes)
		return {};

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC upDesc{};
	upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	upDesc.Width = totalBytes;
	upDesc.Height = 1;
	upDesc.DepthOrArraySize = 1;
	upDesc.MipLevels = 1;
	upDesc.SampleDesc.Count = 1;
	upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	Microsoft::WRL::ComPtr<ID3D12Resource> texture, upload;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture))) ||
		FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};

	void *mapped = nullptr;
	D3D12_RANGE noRead{ 0, 0 };
	if (FAILED(upload->Map(0, &noRead, &mapped)) || !mapped)
		return {};
	auto *dst = static_cast<uint8_t *>(mapped) + footprint.Offset;
	for (UINT y = 0; y < height; ++y)
		std::memcpy(dst + size_t(y) * footprint.Footprint.RowPitch, rgba.data() + size_t(y) * width * 4u, size_t(width) * 4u);
	upload->Unmap(0, nullptr);

	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(texture.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());

	if (list && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
		auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
		DX12RetainRecordedPipelineObject(list, state, texture.Get());
		DX12RetainRecordedPipelineObject(list, state, upload.Get());
		D3D12_TEXTURE_COPY_LOCATION copyDst{ texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION copySrc{};
		copySrc.pResource = upload.Get();
		copySrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		copySrc.PlacedFootprint = footprint;
		DX12InternalReplayScope replay;
		list->CopyTextureRegion(&copyDst, 0, 0, 0, &copySrc, nullptr);
		const auto toRead = Transition(texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, DX12ModTextureReadState);
		list->ResourceBarrier(1, &toRead);
	} else {
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts{ footprint };
		if (!DX12DdsTextureLoadUtils::ExecuteTextureUpload(device, texture.Get(), upload.Get(), 1, layouts))
			return {};
	}
	auto result = std::make_shared<DX12TextureView>(device, texture.Get(), srv, heap.Get(), 0);
	result->fileUpload = upload;
	return result;
}
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::CaptureIniParams(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64)
{
	if (!device)
		return {};
	const auto params = SnapshotDx12ElementIniParams();
	const UINT texelCount = static_cast<UINT>(params.size() / 4u);
	const size_t byteSize = size_t(texelCount) * 4u * sizeof(float);

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	desc.Width = texelCount;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT numRows = 0;
	UINT64 rowSize = 0, totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);
	if (!totalBytes)
		return {};

	D3D12_HEAP_PROPERTIES defaultHeap{ D3D12_HEAP_TYPE_DEFAULT };
	defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
	D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD };
	uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC upDesc{};
	upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	upDesc.Width = totalBytes;
	upDesc.Height = 1;
	upDesc.DepthOrArraySize = 1;
	upDesc.MipLevels = 1;
	upDesc.SampleDesc.Count = 1;
	upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	Microsoft::WRL::ComPtr<ID3D12Resource> texture, upload;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture))) ||
		FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};

	void *mapped = nullptr;
	D3D12_RANGE noRead{ 0, 0 };
	if (FAILED(upload->Map(0, &noRead, &mapped)) || !mapped)
		return {};
	std::memset(mapped, 0, static_cast<size_t>(totalBytes));
	const size_t copyBytes = (std::min)(byteSize, params.size() * sizeof(float));
	if (copyBytes)
		std::memcpy(static_cast<uint8_t *>(mapped) + footprint.Offset, params.data(), copyBytes);
	upload->Unmap(0, nullptr);

	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture1D.MipLevels = 1;
	device->CreateShaderResourceView(texture.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());

	if (list && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
		auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
		DX12RetainRecordedPipelineObject(list, state, texture.Get());
		DX12RetainRecordedPipelineObject(list, state, upload.Get());
		D3D12_TEXTURE_COPY_LOCATION copyDst{ texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { 0 } };
		D3D12_TEXTURE_COPY_LOCATION copySrc{};
		copySrc.pResource = upload.Get();
		copySrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		copySrc.PlacedFootprint = footprint;
		DX12InternalReplayScope replay;
		list->CopyTextureRegion(&copyDst, 0, 0, 0, &copySrc, nullptr);
		const auto toRead = Transition(texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, DX12ModTextureReadState);
		list->ResourceBarrier(1, &toRead);
	} else {
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts{ footprint };
		if (!DX12DdsTextureLoadUtils::ExecuteTextureUpload(device, texture.Get(), upload.Get(), 1, layouts))
			return {};
	}
	auto result = std::make_shared<DX12TextureView>(device, texture.Get(), srv, heap.Get(), 0);
	result->fileUpload = upload;
	return result;
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::CaptureCursor(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, bool color)
{
	if (!device)
		return {};
	CURSORINFO ci{};
	ci.cbSize = sizeof(ci);
	HCURSOR cursor = nullptr;
	if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor)
		cursor = ci.hCursor;
	if (!cursor)
		cursor = LoadCursorW(nullptr, IDC_ARROW);
	if (!cursor)
		return {};
	ICONINFO ii{};
	if (!GetIconInfo(cursor, &ii))
		return {};
	HBITMAP bitmap = color ? ii.hbmColor : ii.hbmMask;
	std::shared_ptr<const DX12TextureView> result;
	if (bitmap) {
		BITMAP bm{};
		if (GetObjectW(bitmap, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
			const UINT width = static_cast<UINT>(bm.bmWidth);
			const UINT height = static_cast<UINT>(bm.bmHeight);
			BITMAPINFO bmi{};
			bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bmi.bmiHeader.biWidth = bm.bmWidth;
			bmi.bmiHeader.biHeight = -bm.bmHeight; // top-down
			bmi.bmiHeader.biPlanes = 1;
			bmi.bmiHeader.biBitCount = 32;
			bmi.bmiHeader.biCompression = BI_RGB;
			std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u, 0);
			HDC dc = GetDC(nullptr);
			if (dc) {
				if (GetDIBits(dc, bitmap, 0, height, pixels.data(), &bmi, DIB_RGB_COLORS)) {
					for (size_t i = 0; i + 3 < pixels.size(); i += 4)
						std::swap(pixels[i], pixels[i + 2]); // BGRA -> RGBA
					result = UploadRgba8Texture2D(device, list, width, height, pixels);
				}
				ReleaseDC(nullptr, dc);
			}
		}
	}
	if (ii.hbmColor)
		DeleteObject(ii.hbmColor);
	if (ii.hbmMask)
		DeleteObject(ii.hbmMask);
	return result;
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::ReadBackBuffer(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, UINT64, bool copy,
	DX12BackBufferSelect select, const std::wstring *destinationName)
{
	if (!device)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Resource> backBuffer;
	if (!DX12RuntimeState::AcquireCurrentBackBuffer(&backBuffer, select) || !backBuffer)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(backBuffer->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device)
		return {};
	auto desc = backBuffer->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		return {};
	if (!copy) {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
			return {};
		const auto view = DX12DefaultTextureSrv(desc);
		device->CreateShaderResourceView(backBuffer.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
		return std::make_shared<DX12TextureView>(device, backBuffer.Get(), view, heap.Get(), 0);
	}
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed)
		return {};
	D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_PRESENT;
	D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
	const UINT64 alloc = DX12TrackedResourceGeneration(backBuffer.Get(), dim);
	if (!alloc || !state->capturedTextureStates.Find(alloc, 0, before)) {
		// If the backbuffer is currently bound as an RTV on this recording, its state is RENDER_TARGET.
		if (const auto &meta = state->callerOutputs.Metadata()) {
			for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				if ((*meta)[i].tracked && (*meta)[i].retainedResource.get() == backBuffer.Get()) {
					before = D3D12_RESOURCE_STATE_RENDER_TARGET;
					break;
				}
			}
		}
	}
	desc.Alignment = 0;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	DXGI_FORMAT copySrvFormat = desc.Format;
	ApplyDestinationCopyOverrides(device, desc, copySrvFormat, destinationName);
	D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> copyTex;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copyTex))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(device, heap.GetAddressOf()))
		return {};
	auto view = DX12DefaultTextureSrv(desc);
	if (copySrvFormat != DXGI_FORMAT_UNKNOWN)
		view.Format = copySrvFormat;
	device->CreateShaderResourceView(copyTex.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
	DX12RetainRecordedPipelineObject(list, state, backBuffer.Get());
	DX12RetainRecordedPipelineObject(list, state, copyTex.Get());
	DX12InternalReplayScope replay;
	if (!(before & D3D12_RESOURCE_STATE_COPY_SOURCE)) {
		const auto toSrc = Transition(backBuffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->ResourceBarrier(1, &toSrc);
	}
	list->CopyResource(copyTex.Get(), backBuffer.Get());
	std::vector<D3D12_RESOURCE_BARRIER> afterBarriers;
	if (!(before & D3D12_RESOURCE_STATE_COPY_SOURCE))
		afterBarriers.push_back(Transition(backBuffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, before));
	const bool colorMsaa = desc.SampleDesc.Count > 1 && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	const auto copyReadState = colorMsaa ? (DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE) : DX12ModTextureReadState;
	afterBarriers.push_back(Transition(copyTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, copyReadState));
	list->ResourceBarrier(static_cast<UINT>(afterBarriers.size()), afterBarriers.data());
	return std::make_shared<DX12TextureView>(device, copyTex.Get(), view, heap.Get(), 0);
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::ReadOutputTarget(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, const DX12OutputDescriptor &output,
	bool isDepth, bool copy, UINT64, std::optional<D3D12_RESOURCE_STATES> explicitBeforeState,
	const std::wstring *destinationName)
{
	if (!device || !output.tracked || !output.retainedResource)
		return {};
	auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	ID3D12Resource *sourceRes = DX12WrapperRuntimeUtils::UnwrapResource(output.retainedResource.get());
	if (!rawDevice || !sourceRes)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(sourceRes->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != rawDevice)
		return {};
	auto srcDesc = sourceRes->GetDesc();
	if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		return {};
	const DXGI_FORMAT viewFormat = isDepth ? DepthFormatToSrvFormat(srcDesc.Format) :
		(output.descriptor.viewFormat ? static_cast<DXGI_FORMAT>(output.descriptor.viewFormat) : srcDesc.Format);
	auto makeSrv = [&](const D3D12_RESOURCE_DESC &d) {
		auto v = DX12DefaultTextureSrv(d);
		v.Format = viewFormat;
		return v;
	};
	if (!copy) {
		if (srcDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
			return {};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		if (!DX12DrawTextureSrvViewUtils::CreateSrvHeap(rawDevice, heap.GetAddressOf()))
			return {};
		const auto view = makeSrv(srcDesc);
		rawDevice->CreateShaderResourceView(sourceRes, &view, heap->GetCPUDescriptorHandleForHeapStart());
		D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		const UINT64 alloc = DX12TrackedResourceGeneration(sourceRes, dim);
		return std::make_shared<DX12TextureView>(rawDevice, sourceRes, view, heap.Get(), alloc);
	}
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed)
		return {};
	D3D12_RESOURCE_STATES before = explicitBeforeState.value_or(
		isDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
	const UINT64 alloc = DX12TrackedResourceGeneration(sourceRes, dim);
	if (alloc) {
		D3D12_RESOURCE_STATES tracked{};
		if (state->capturedTextureStates.Find(alloc, 0, tracked))
			before = tracked;
	}
	auto dstDesc = srcDesc;
	dstDesc.Alignment = 0;
	dstDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	if (isDepth) {
		dstDesc.Format = DepthFormatToTypelessBacking(srcDesc.Format);
		dstDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	} else {
		dstDesc.Flags = dstDesc.SampleDesc.Count == 1 ? D3D12_RESOURCE_FLAG_NONE :
			(dstDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	}
	DXGI_FORMAT copySrvFormat = viewFormat;
	ApplyDestinationCopyOverrides(rawDevice, dstDesc, copySrvFormat, destinationName);
	D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	Microsoft::WRL::ComPtr<ID3D12Resource> copyTex;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	if (FAILED(rawDevice->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &dstDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copyTex))) ||
		!DX12DrawTextureSrvViewUtils::CreateSrvHeap(rawDevice, heap.GetAddressOf()))
		return {};
	auto view = makeSrv(dstDesc);
	if (copySrvFormat != DXGI_FORMAT_UNKNOWN)
		view.Format = copySrvFormat;
	rawDevice->CreateShaderResourceView(copyTex.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
	DX12RetainRecordedPipelineObject(list, state, sourceRes);
	DX12RetainRecordedPipelineObject(list, state, copyTex.Get());
	DX12InternalReplayScope replay;
	if (!(before & D3D12_RESOURCE_STATE_COPY_SOURCE)) {
		const auto toSrc = Transition(sourceRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->ResourceBarrier(1, &toSrc);
	}
	list->CopyResource(copyTex.Get(), sourceRes);
	std::vector<D3D12_RESOURCE_BARRIER> afterBarriers;
	if (!(before & D3D12_RESOURCE_STATE_COPY_SOURCE))
		afterBarriers.push_back(Transition(sourceRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, before));
	const bool colorMsaa = !isDepth && dstDesc.SampleDesc.Count > 1 && !(dstDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	const auto copyReadState = colorMsaa ? (DX12ModTextureReadState | D3D12_RESOURCE_STATE_RESOLVE_SOURCE) : DX12ModTextureReadState;
	afterBarriers.push_back(Transition(copyTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, copyReadState));
	list->ResourceBarrier(static_cast<UINT>(afterBarriers.size()), afterBarriers.data());
	return std::make_shared<DX12TextureView>(rawDevice, copyTex.Get(), view, heap.Get(), 0);
}

std::shared_ptr<const DX12TextureView> DX12DrawTextureCaptureUtils::ReadDepthTargetReusable(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, const DX12OutputDescriptor &output,
	const std::wstring &destinationName, UINT64 generation)
{
	if (!device || !list || !output.tracked || !output.retainedResource)
		return {};
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return ReadOutputTarget(device, list, output, true, true, generation, std::nullopt, &destinationName);
	ID3D12Resource *sourceRes = output.retainedResource.get();
	const std::wstring destKey = Bunny::IniDocumentText::ToLower(destinationName);
	if (state->depthSnapshot.source == sourceRes &&
		state->depthSnapshot.destination == destKey &&
		state->depthSnapshot.depthVersion == state->depthWriteVersion &&
		state->depthSnapshot.view &&
		state->depthSnapshot.view->device == device) {
		bool stillResident = false;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto it = gLoadedResources.find(destinationName);
		if (it == gLoadedResources.end())
			it = gLoadedResources.find(destKey);
		if (it != gLoadedResources.end() && it->second.primaryTextureView == state->depthSnapshot.view)
			stillResident = true;
		ReleaseSRWLockShared(&gModLock);
		if (stillResident) {
			DX12RuntimeState::RecordDepthSnapshotReuseHit();
			return state->depthSnapshot.view;
		}
	}
	auto view = ReadOutputTarget(device, list, output, true, true, generation, std::nullopt, &destinationName);
	if (view) {
		state->depthSnapshot.source = sourceRes;
		state->depthSnapshot.destination = destKey;
		state->depthSnapshot.view = view;
		state->depthSnapshot.depthVersion = state->depthWriteVersion;
	} else {
		state->depthSnapshot = {};
	}
	return view;
}
