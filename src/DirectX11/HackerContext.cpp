// Wrapper for the ID3D11DeviceContext1.
//
// Object				OS				D3D11 version	Feature level
// ID3D11DeviceContext	Win7			11.0			11.0
// ID3D11DeviceContext1	Platform update	11.1			11.1
// ID3D11DeviceContext2	Win8.1			11.2
// ID3D11DeviceContext3					11.3

// This gives us access to every D3D11 call for a Context, and override the pieces needed.
// Hierarchy:
//  HackerContext <- ID3D11DeviceContext1 <- ID3D11DeviceContext <- ID3D11DeviceChild <- IUnknown

#include <algorithm>
#include <type_traits>
#include "../common/GraphicsShaderStages.h"

#include "Hunting.h"

#include "HookedContext.h"

#include "log.h"
#include "Globals.h"

#include "HackerDevice.h"
#include "McpAgent.h"
#include "McpProvenance.h"
#include "D3D11Wrapper.h"
//#include "ResourceHash.h"
//#include "Override.h"
#include "ShaderRegex.h"
#include "FrameAnalysis.h"
#include "profiling.h"

// -----------------------------------------------------------------------------------------------

HackerContext* HackerContextFactory(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1)
{
	// We can either create a straight HackerContext, or a souped up
	// FrameAnalysisContext that provides more functionality, at the cost
	// of a slight performance penalty that may marginally (1fps) reduces
	// the framerate in CPU bound games. We can't change this decision
	// later, so we need to decide here and now which it will be, and a
	// game restart will be required to change this.
	//
	// FrameAnalysisContext provides two similar, but separate features -
	// it provides the frame analysis log activated with the F8 key, and
	// can log all calls on the context to the debug log. Therefore, if
	// debug logging is enabled we clearly need the FrameAnalysisContext.
	//
	// Without the debug log we use hunting to decide whether to use the
	// FrameAnalysisContext or not - generally speaking we aim to allow
	// most of the d3dx.ini options to be changed live (where possible) if
	// hunting is enabled (=1 or 2), and that includes enabling and
	// disabling frame analysis on the fly, so if we keyed this off
	// analyse_frame instead of hunting we would be preventing that for no
	// good reason.
	//
	// It's also worth remembering that the frame_analysis key binding only
	// works when hunting=1 (partially as a safety measure, partially
	// because frame analysis resource dumping still has some dependencies
	// on stat collection), so G->hunting is already a pre-requisite for
	// frame analysis:
	if (G->hunting || gLogDebug) {
		LogInfo("  Creating FrameAnalysisContext\n");
		return new FrameAnalysisContext(pDevice1, pContext1);
	}

	LogInfo("  Creating HackerContext - frame analysis log will not be available\n");
	return new HackerContext(pDevice1, pContext1);
}

void HackerContext::FrameAnalysisLog(const char *fmt, ...)
{
	if (!mFrameAnalysisLogObserver && !mFrameAnalysisContext)
		return;
	va_list ap;
	va_start(ap, fmt);
	if (mFrameAnalysisLogObserver) {
		va_list observer_ap;
		va_copy(observer_ap, ap);
		try {
			mFrameAnalysisLogObserver(this, fmt, observer_ap);
		} catch (...) {
			va_end(observer_ap);
			va_end(ap);
			throw;
		}
		va_end(observer_ap);
	}
	if (mFrameAnalysisContext)
		mFrameAnalysisContext->vFrameAnalysisLog(fmt, ap);
	va_end(ap);
}

void HackerContext::FrameAnalysisTrigger(FrameAnalysisOptions new_options)
{
	if (mFrameAnalysisContext)
		mFrameAnalysisContext->FrameAnalysisTrigger(new_options);
}

void HackerContext::FrameAnalysisDumpIndexedIndirectArgs(ID3D11Buffer *buffer, UINT offset)
{
	if (mFrameAnalysisContext)
		mFrameAnalysisContext->FrameAnalysisDumpIndexedIndirectArgs(buffer, offset);
}

void HackerContext::FrameAnalysisDump(ID3D11Resource *resource, FrameAnalysisOptions options,
	const wchar_t *target, DXGI_FORMAT format, UINT stride, UINT offset)
{
	if (mFrameAnalysisContext)
		mFrameAnalysisContext->FrameAnalysisDump(resource, options, target, format, stride, offset);
}

HackerContext::HackerContext(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1)
{
	mOrigDevice1 = pDevice1;
	mOrigContext1 = pContext1;
	mRealOrigContext1 = pContext1;
	if (pContext1) {
		if (SUCCEEDED(pContext1->QueryInterface(IID_PPV_ARGS(&mExtendedContext2)))) mExtendedContext2->Release();
		if (SUCCEEDED(pContext1->QueryInterface(IID_PPV_ARGS(&mExtendedContext3)))) mExtendedContext3->Release();
		if (SUCCEEDED(pContext1->QueryInterface(IID_PPV_ARGS(&mExtendedContext4)))) mExtendedContext4->Release();
	}
	mHackerDevice = NULL;

	memset(mCurrentVertexBuffers, 0, sizeof(mCurrentVertexBuffers));
	mCurrentIndexBuffer = 0;
	memset(mCurrentVertexBuffersBindings, 0, sizeof(mCurrentVertexBuffersBindings));
	memset(&mCurrentIndexBufferBinding, 0, sizeof(mCurrentIndexBufferBinding));
	ResetTrackedShaders();
	mCurrentDepthTarget = NULL;
	mCurrentPSUAVStartSlot = 0;
	mCurrentPSNumUAVs = 0;
	mCurrentInputLayout = nullptr;
	if (pContext1 && pContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
		mDHasher.Initialize(pDevice1);
}

void HackerContext::ResetTrackedShaders()
{
	mCurrentVertexShader = 0;
	mCurrentVertexShaderHandle = NULL;
	mCurrentPixelShader = 0;
	mCurrentPixelShaderHandle = NULL;
	mCurrentComputeShader = 0;
	mCurrentComputeShaderHandle = NULL;
	mCurrentGeometryShader = 0;
	mCurrentGeometryShaderHandle = NULL;
	mCurrentDomainShader = 0;
	mCurrentDomainShaderHandle = NULL;
	mCurrentHullShader = 0;
	mCurrentHullShaderHandle = NULL;
}


HRESULT HackerContext::ComputeDHash(ID3D11Texture2D* texture, UINT mipLevel, DXGI_FORMAT format, uint64_t& outHash)
{
    outHash = 0;
    ID3D11DeviceContext1* context = GetPassThroughOrigContext1();
    if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return E_INVALIDARG;
    if (!mDHasher.IsInitialized()) {
        const HRESULT hr = mDHasher.Initialize(mOrigDevice1);
        if (FAILED(hr)) return hr;
    }
    return mDHasher.ComputeHash(context, texture, mipLevel, format, outHash);
}

HackerContext::~HackerContext()
{
	Dx11Mcp::OnContextDestroyed(this);
    textureOverrideCache.Clear();
	ResetTrackedInputLayout();
    for (auto& resource : mMappedResources)
        for (auto& subresource : resource.second)
            if (subresource.second.orig_pData) free(subresource.second.map.pData);
	mReadbackBuffers.for_each([](UINT, ID3D11Buffer* buffer) {
		if (buffer)
			buffer->Release();
	});
}

ID3D11Buffer* HackerContext::GetReadbackBuffer(UINT size)
{
	// A larger input cannot be rounded up to a representable UINT bucket.
	// Leave resource-size/feature-level limits to CreateBuffer without caching
	// its failures, so a later allocation can retry.
	if (!size || size > (UINT{1} << 31) || !mOrigDevice1)
		return nullptr;

	UINT bucket = size - 1;
	bucket |= bucket >> 1;
	bucket |= bucket >> 2;
	bucket |= bucket >> 4;
	bucket |= bucket >> 8;
	bucket |= bucket >> 16;
	++bucket;
	if (auto* existing = mReadbackBuffers.find_ptr(bucket))
		return *existing;

	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = bucket;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Buffer* buffer = nullptr;
	LockResourceCreationMode();
	const HRESULT result = mOrigDevice1->CreateBuffer(&desc, nullptr, &buffer);
	UnlockResourceCreationMode();
	if (FAILED(result)) {
		LogInfo("GetReadbackBuffer: CreateBuffer(size=%u bucket=%u) failed hr=0x%08X\n",
			size, bucket, static_cast<unsigned>(result));
		return nullptr;
	}
	mReadbackBuffers.insert(bucket, buffer);
	return buffer;
}

void HackerContext::ResetTrackedInputLayout()
{
	if (mOriginalInputLayout)
		mOriginalInputLayout->Release();
	mOriginalInputLayout = nullptr;
	if (mOverrideInputLayout)
		mOverrideInputLayout->Release();
	mOverrideInputLayout = nullptr;
	mInputLayoutOverrideActive = false;
    if (mCurrentInputLayout)
        mCurrentInputLayout->Release();
	mCurrentInputLayout = nullptr;
}


// Save the corresponding HackerDevice, as we need to use it periodically to get
// access to the StereoParams.

void HackerContext::SetHackerDevice(HackerDevice *pDevice)
{
	mHackerDevice = pDevice;
}

HackerDevice* HackerContext::GetHackerDevice()
{
	return mHackerDevice;
}

// Returns the "real" DirectX object. Note that if hooking is enabled calls
// through this object will go back into 3DMigoto, which would then subject
// them to extra logging and any processing 3DMigoto applies, which may be
// undesirable in some cases. This used to cause a crash if a command list
// issued a draw call, since that would then trigger the command list and
// recurse until the stack ran out:
ID3D11DeviceContext1* HackerContext::GetPossiblyHookedOrigContext1(void)
{
	return mRealOrigContext1;
}

// Use this one when you specifically don't want calls through this object to
// ever go back into 3DMigoto. If hooking is disabled this is identical to the
// above, but when hooking this will be the trampoline object instead:
ID3D11DeviceContext1* HackerContext::GetPassThroughOrigContext1(void)
{
	return mOrigContext1;
}

void HackerContext::HookContext()
{
	// This will install hooks in the original context (if they have not
	// already been installed from a prior context) which will call the
	// equivalent function in this HackerContext. It returns a trampoline
	// interface which we use in place of mOrigContext1 to call the real
	// original context, thereby side stepping the problem that calling the
	// old mOrigContext1 would be hooked and call back into us endlessly:
	mOrigContext1 = hook_context(mOrigContext1, this);
}

void HackerContext::InvalidateDrawOverrideBindings()
{
	if (mOrigContext1 == mRealOrigContext1)
		return;
	const DWORD thread = GetCurrentThreadId();
	DWORD owner = draw_override_binding_thread.load(std::memory_order_relaxed);
	if (!owner && draw_override_binding_thread.compare_exchange_strong(owner, thread))
		owner = thread;
	if (owner != thread)
		draw_override_tracking_lost.store(true, std::memory_order_release);
	draw_override_binding_version.fetch_add(1, std::memory_order_release);
}

uint64_t HackerContext::DrawOverrideBindingVersion()
{
	// Only a detoured context observes application calls through the
	// original interface as well as explicit writes made by the loader.
	if (mOrigContext1 == mRealOrigContext1 || draw_override_tracking_lost.load(std::memory_order_acquire) ||
		mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return 0;
	const DWORD thread = GetCurrentThreadId();
	DWORD owner = draw_override_binding_thread.load(std::memory_order_relaxed);
	if (!owner && draw_override_binding_thread.compare_exchange_strong(owner, thread))
		owner = thread;
	if (owner != thread)
		return 0;
	return draw_override_binding_version.load(std::memory_order_acquire);
}

// -----------------------------------------------------------------------------


// Records the hash of this shader resource view for later lookup. Returns the
// handle to the resource, but be aware that it no longer has a reference and
// should only be used for map lookups.
ID3D11Resource* HackerContext::RecordResourceViewStats(ID3D11View *view, std::set<uint32_t> *resource_info)
{
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	if (!view)
		return NULL;

	view->GetResource(&resource);
	if (!resource)
		return NULL;

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash(resource);

		resource->Release();

		if (orig_hash)
			resource_info->insert(orig_hash);

	LeaveCriticalSection(&G->mCriticalSection);

	return resource;
}

static ResourceSnapshot SnapshotResource(ID3D11Resource *handle)
{
	uint32_t hash = 0, orig_hash = 0;

	ResourceHandleInfo *info = GetResourceHandleInfo(handle);
	if (info) {
		hash = info->hash;
		orig_hash = info->orig_hash;
	}

	return ResourceSnapshot(handle, hash, orig_hash);
}

void HackerContext::_RecordShaderResourceUsage(ShaderInfoData *shader_info, ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT])
{
	ID3D11Resource *resource;
	int i;

	for (i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++) {
		if (views[i]) {
			resource = RecordResourceViewStats(views[i], &G->mShaderResourceInfo);
			if (resource)
				shader_info->ResourceRegisters[i].insert(SnapshotResource(resource));
			views[i]->Release();
		}
	}
}

void HackerContext::RecordPeerShaders(std::set<UINT64> *PeerShaders, UINT64 this_shader_hash)
{
	if (mCurrentVertexShader && mCurrentVertexShader != this_shader_hash)
		PeerShaders->insert(mCurrentVertexShader);

	if (mCurrentHullShader && mCurrentHullShader != this_shader_hash)
		PeerShaders->insert(mCurrentHullShader);

	if (mCurrentDomainShader && mCurrentDomainShader != this_shader_hash)
		PeerShaders->insert(mCurrentDomainShader);

	if (mCurrentGeometryShader && mCurrentGeometryShader != this_shader_hash)
		PeerShaders->insert(mCurrentGeometryShader);

	if (mCurrentPixelShader && mCurrentPixelShader != this_shader_hash)
		PeerShaders->insert(mCurrentPixelShader);
}


template <void (__stdcall ID3D11DeviceContext::*GetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView **ppShaderResourceViews)>
void HackerContext::RecordShaderResourceUsage(std::map<UINT64, ShaderInfoData> &ShaderInfo, UINT64 currentShader)
{
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	ShaderInfoData *info;

	(mOrigContext1->*GetShaderResources)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		info = &ShaderInfo[currentShader];
		_RecordShaderResourceUsage(info, views);
		RecordPeerShaders(&info->PeerShaders, currentShader);

	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordGraphicsShaderStats()
{
	ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT]; // DX11: 8, DX11.1: 64
	UINT selectedRenderTargetPos;
	ShaderInfoData *info;
	ID3D11Resource *resource;
	UINT i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (mCurrentVertexShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::VSGetShaderResources>
			(G->mVertexShaderInfo, mCurrentVertexShader);
	}

	if (mCurrentHullShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::HSGetShaderResources>
			(G->mHullShaderInfo, mCurrentHullShader);
	}

	if (mCurrentDomainShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::DSGetShaderResources>
			(G->mDomainShaderInfo, mCurrentDomainShader);
	}

	if (mCurrentGeometryShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::GSGetShaderResources>
			(G->mGeometryShaderInfo, mCurrentGeometryShader);
	}

	if (mCurrentPixelShader) {
		// This API is poorly designed, because we have to know the
		// current UAV start slot.
		OMGetRenderTargetsAndUnorderedAccessViews(0, NULL, NULL, mCurrentPSUAVStartSlot, mCurrentPSNumUAVs, uavs);

		RecordShaderResourceUsage<&ID3D11DeviceContext::PSGetShaderResources>
			(G->mPixelShaderInfo, mCurrentPixelShader);

		EnterCriticalSectionPretty(&G->mCriticalSection);
			info = &G->mPixelShaderInfo[mCurrentPixelShader];

			for (selectedRenderTargetPos = 0; selectedRenderTargetPos < mCurrentRenderTargets.size(); ++selectedRenderTargetPos) {
				if (selectedRenderTargetPos >= info->RenderTargets.size())
					info->RenderTargets.push_back(std::set<ResourceSnapshot>());

				info->RenderTargets[selectedRenderTargetPos].insert(SnapshotResource(mCurrentRenderTargets[selectedRenderTargetPos]));
			}

			if (mCurrentDepthTarget)
				info->DepthTargets.insert(SnapshotResource(mCurrentDepthTarget));

			if (mCurrentPSNumUAVs) {
				for (i = 0; i < mCurrentPSNumUAVs; i++) {
					if (uavs[i]) {
						resource = RecordResourceViewStats(uavs[i], &G->mUnorderedAccessInfo);
						if (resource)
							info->UAVs[i + mCurrentPSUAVStartSlot].insert(SnapshotResource(resource));

						uavs[i]->Release();
					}
				}
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::stat_overhead);
}

void HackerContext::RecordComputeShaderStats()
{
	ID3D11ShaderResourceView *srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT]; // DX11: 8, DX11.1: 64
	ShaderInfoData *info;
	D3D_FEATURE_LEVEL level = mOrigDevice1->GetFeatureLevel();
	UINT num_uavs = (level >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT);
	ID3D11Resource *resource;
	UINT i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	mOrigContext1->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
	mOrigContext1->CSGetUnorderedAccessViews(0, num_uavs, uavs);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		info = &G->mComputeShaderInfo[mCurrentComputeShader];
		_RecordShaderResourceUsage(info, srvs);

		for (i = 0; i < num_uavs; i++) {
			if (uavs[i]) {
				resource = RecordResourceViewStats(uavs[i], &G->mUnorderedAccessInfo);
				if (resource)
					info->UAVs[i].insert(SnapshotResource(resource));

				uavs[i]->Release();
			}
		}

		if (Profiling::mode == Profiling::Mode::SUMMARY)
			Profiling::end(&profiling_state, &Profiling::stat_overhead);

	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordRenderTargetInfo(ID3D11RenderTargetView *target, UINT view_num)
{
	D3D11_RENDER_TARGET_VIEW_DESC desc;
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	target->GetDesc(&desc);

	LogDebug("  View #%d, Format = %d, Is2D = %d\n",
		view_num, desc.Format, D3D11_RTV_DIMENSION_TEXTURE2D == desc.ViewDimension);

	target->GetResource(&resource);
	if (!resource)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash((ID3D11Texture2D *)resource);

		resource->Release();

		if (!resource)
			goto out_unlock;

		mCurrentRenderTargets.push_back(resource);
		G->mVisitedRenderTargets.insert(resource);
		G->mRenderTargetInfo.insert(orig_hash);

out_unlock:
	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordDepthStencil(ID3D11DepthStencilView *target)
{
	D3D11_DEPTH_STENCIL_VIEW_DESC desc;
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	if (!target)
		return;

	target->GetResource(&resource);
	if (!resource)
		return;

	target->GetDesc(&desc);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash(resource);

		resource->Release();

		mCurrentDepthTarget = resource;
		G->mDepthTargetInfo.insert(orig_hash);

	LeaveCriticalSection(&G->mCriticalSection);
}

ID3D11VertexShader* HackerContext::SwitchVSShader(ID3D11VertexShader *shader)
{

	ID3D11VertexShader *pVertexShader;
	ID3D11ClassInstance *pClassInstances;
	UINT NumClassInstances = 0, i;

	// We can possibly save the need to get the current shader by saving the ClassInstances
	mOrigContext1->VSGetShader(&pVertexShader, &pClassInstances, &NumClassInstances);
	mOrigContext1->VSSetShader(shader, &pClassInstances, NumClassInstances);

	for (i = 0; i < NumClassInstances; i++)
		pClassInstances[i].Release();

	return pVertexShader;
}

ID3D11PixelShader* HackerContext::SwitchPSShader(ID3D11PixelShader *shader)
{

	ID3D11PixelShader *pPixelShader;
	ID3D11ClassInstance *pClassInstances;
	UINT NumClassInstances = 0, i;

	// We can possibly save the need to get the current shader by saving the ClassInstances
	mOrigContext1->PSGetShader(&pPixelShader, &pClassInstances, &NumClassInstances);
	mOrigContext1->PSSetShader(shader, &pClassInstances, NumClassInstances);

	for (i = 0; i < NumClassInstances; i++)
		pClassInstances[i].Release();

	return pPixelShader;
}

#define ENABLE_LEGACY_FILTERS 1
void HackerContext::ProcessShaderOverride(ShaderOverride *shaderOverride, bool isPixelShader, DrawContext *data)
{
	bool use_orig = false;

	LogDebug("  override found for shader\n");

	// We really want to start deprecating all the old filters and switch
	// to using the command list for much greater flexibility. This if()
	// will be optimised out by the compiler, but is here to remind anyone
	// looking at this that we don't want to extend this code further.
	if (ENABLE_LEGACY_FILTERS) {
		// Deprecated: The texture filtering support in the command
		// list can match oD for the depth buffer, which will return
		// negative zero -0.0 if no depth buffer is assigned.
		if (shaderOverride->depth_filter != DepthBufferFilter::NONE) {
			ID3D11DepthStencilView *pDepthStencilView = NULL;

			mOrigContext1->OMGetRenderTargets(0, NULL, &pDepthStencilView);

			// Remember - we are NOT switching to the original shader when the condition is true
			if (shaderOverride->depth_filter == DepthBufferFilter::DEPTH_ACTIVE && !pDepthStencilView) {
				use_orig = true;
			}
			else if (shaderOverride->depth_filter == DepthBufferFilter::DEPTH_INACTIVE && pDepthStencilView) {
				use_orig = true;
			}

			if (pDepthStencilView)
				pDepthStencilView->Release();

			// TODO: Add alternate filter type where the depth
			// buffer state is passed as an input to the shader
		}
	}

	RunCommandListInScope(mHackerDevice, this, &shaderOverride->command_list, &data->call_info, false, data->slot_cache);

	if (ENABLE_LEGACY_FILTERS) {
		// Deprecated since the logic can be moved into the shaders with far more flexibility
		if (use_orig) {
			if (isPixelShader) {
				ShaderReplacementMap::iterator i = lookup_original_shader(mCurrentPixelShaderHandle);
				if (i != G->mOriginalShaders.end())
					data->oldPixelShader = SwitchPSShader((ID3D11PixelShader*)i->second);
			}
			else {
				ShaderReplacementMap::iterator i = lookup_original_shader(mCurrentVertexShaderHandle);
				if (i != G->mOriginalShaders.end())
					data->oldVertexShader = SwitchVSShader((ID3D11VertexShader*)i->second);
			}
		}
	}
}

// This function will run the ShaderRegex engine to automatically patch shaders
// on the fly and/or insert command lists on the fly. This may seem like a
// slightly unusual place to run this, but the reason is because of another
// upcoming feature that may decide to patch shaders at the last possible
// moment once the pipeline state is known, and this is the best point to do
// that. Later we can look into running the ShaderRegex engine earlier (at
// least on initial load when not hunting), but for now to keep things simpler
// we will do all the auto patching from one place.
//
// We do want to avoid replacing a shader that has already been replaced from
// ShaderFixes, either at shader creation time, or dynamically by the
// mReloadedShaders map - user replaced shaders should always take priority
// over automatically replaced shaders.
template <class ID3D11Shader,
	void (__stdcall ID3D11DeviceContext::*GetShaderVS2013BUGWORKAROUND)(ID3D11Shader**, ID3D11ClassInstance**, UINT*),
	void (__stdcall ID3D11DeviceContext::*SetShaderVS2013BUGWORKAROUND)(ID3D11Shader*, ID3D11ClassInstance*const*, UINT),
	HRESULT (__stdcall ID3D11Device::*CreateShader)(const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11Shader**)
>
void HackerContext::DeferredShaderReplacement(ID3D11DeviceChild *shader, UINT64 hash, const wchar_t *shader_type,
		ShaderRegexCheck& check, uint64_t generation)
{
	if (check.processed_shader == shader && check.generation == generation && G->ModRuntimeOptimizationsEnabled())
		return;

	ID3D11Shader *orig_shader = NULL, *patched_shader = NULL;
	ID3D11ClassInstance *class_instances[256];
	ShaderReloadMap::iterator orig_info_i;
	OriginalShaderInfo *orig_info = NULL;
	UINT num_instances = 0;
	string asm_text;
	bool patch_regex = false;
	HRESULT hr;
	unsigned i;
	wstring tagline(L"//");
	vector<byte_t> patched_bytecode;
	vector<char> asm_vector;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	// Faster than catching an out_of_range exception from .at():
	orig_info_i = lookup_reloaded_shader(shader);
	if (orig_info_i == G->mReloadedShaders.end())
		goto out_drop;
	orig_info = &orig_info_i->second;

	if (!orig_info->deferred_replacement_candidate)
		goto out_drop;
	check = {shader, generation};
	if (orig_info->deferred_replacement_processed)
		goto out_drop;

	// Remember that we have analysed this one so we don't check it again
	// (until config reload) regardless of whether we patch it or not:
	orig_info->deferred_replacement_processed = true;

	switch (load_shader_regex_cache(hash, shader_type, &patched_bytecode, &tagline)) {
	case ShaderRegexCache::NO_MATCH:
		LogInfo("%S %016I64x has cached ShaderRegex miss\n", shader_type, hash);
		goto out_drop;
	case ShaderRegexCache::MATCH:
		LogInfo("Loaded %S %016I64x command list from ShaderRegex cache\n", shader_type, hash);
		goto out_drop;
	case ShaderRegexCache::PATCH:
		LogInfo("Loaded %S %016I64x bytecode from ShaderRegex cache\n", shader_type, hash);
		break;
	case ShaderRegexCache::NO_CACHE:
		LogInfo("Performing deferred shader analysis on %S %016I64x...\n", shader_type, hash);

		// Detect shader model
		auto it = G->mShaderModelCache.find(hash);
		if (it != G->mShaderModelCache.end()) {
			orig_info->shaderModel = it->second.shaderModel;
			LogInfo("%S %016I64x shader model %s is loaded from cache.\n", shader_type, hash, orig_info->shaderModel.c_str());
		} else {
			if (orig_info->shaderModel == "bin") {
				// Get shader model from bytecode.
				if (!get_shader_model_from_bytecode(orig_info->byteCode->GetBufferPointer(), orig_info->byteCode->GetBufferSize(), &orig_info->shaderModel)) {
					LogInfo("%S %016I64x shader model detection from bytecode failed.\n", shader_type, hash);
					goto out_drop;
				}
				// Store shader modeli in cache.
				G->mShaderModelCache.emplace(hash, ShaderModelCacheEntry{ orig_info->shaderModel });
				LogInfo("%S %016I64x shader model %s detected from bytecode.\n", shader_type, hash, orig_info->shaderModel.c_str());
			}
		}

		bool decompilation_required = false;

		// Process ShaderRegex sections that don't require bytecode decompilation.
		link_shader_regex_groups_without_patterns(shader_type, &orig_info->shaderModel, hash, &decompilation_required);

		// Skip disassemble entirely if there are no matching ShaderRegex with Patterns found.
		if (!decompilation_required) {
			LogInfo("%S %016I64x disassembly skipped: no matching ShaderRegex with Patterns found for %s.\n", shader_type, hash, orig_info->shaderModel.c_str());
			goto out_drop;
		}

		// Disassemble shader bytecode.
		asm_text = BinaryToAsmText(
			orig_info->byteCode->GetBufferPointer(),
			orig_info->byteCode->GetBufferSize(),
			G->patch_cb_offsets,
			G->disassemble_undecipherable_custom_data);

		if (asm_text.empty())
			goto out_drop;

		// Apply patches from ShaderRegex with Patterns (and Templates).
		try {
			patch_regex = apply_shader_regex_groups(&asm_text, shader_type, &orig_info->shaderModel, hash, &tagline);
		} catch (...) {
			LogInfo("    *** Exception while patching shader\n");
			goto out_drop;
		}

		if (!patch_regex) {
			LogInfo("Patch did not apply\n");
			goto out_drop;
		}

		// No longer logging this since we can output to ShaderFixes
		// via hunting if marking_actions = regex, or it could be
		// disassembled from the regex cache with cmd_Decompiler
		// LogInfo("Patched Shader:\n%s\n", asm_text.c_str());

		asm_vector.assign(asm_text.begin(), asm_text.end());

		try {
			vector<AssemblerParseError> parse_errors;
			hr = AssembleFluganWithSignatureParsing(&asm_vector, &patched_bytecode, &parse_errors);
			if (FAILED(hr)) {
				LogInfo("    *** Assembling patched shader failed\n");
				goto out_drop;
			}
			// Parse errors are currently being treated as non-fatal on
			// creation time replacement and ShaderRegex for backwards
			// compatibility (live shader reload is fatal).
			for (auto &parse_error : parse_errors)
				LogOverlayW(LOG_NOTICE, L"%016I64x-%ls %ls: %S\n",
						hash, shader_type, tagline.c_str(), parse_error.what());
		} catch (const exception &e) {
			LogOverlayW(LOG_WARNING, L"Error assembling ShaderRegex patched %016I64x-%ls\n%ls\n%S\n",
					hash, shader_type, tagline.c_str(), e.what());
			goto out_drop;
		}

		save_shader_regex_cache_bin(hash, shader_type, &patched_bytecode);
	}

	hr = (mOrigDevice1->*CreateShader)(patched_bytecode.data(), patched_bytecode.size(),
			orig_info->linkage, &patched_shader);
	CleanupShaderMaps(patched_shader);
	if (FAILED(hr)) {
		LogInfo("    *** Creating replacement shader failed\n");
		goto out_drop;
	}

	// Update replacement map so we don't have to repeat this process.
	// Not updating the bytecode in the replaced shader map - we do that
	// elsewhere, but I think that is a bug. Need to untangle that first.
	if (orig_info->replacement)
		orig_info->replacement->Release();
	orig_info->replacement = patched_shader;
	orig_info->infoText = tagline;

	// Now that we've finished updating our data structures we can drop the
	// critical section before calling into DirectX to bind the replacement
	// shader. This was necessary to avoid a deadlock with the resource
	// release tracker, but that now uses a different lock.
	LeaveCriticalSection(&G->mCriticalSection);

	// And bind the replaced shader in time for this draw call:
	// VSBUGWORKAROUND: VS2013 toolchain has a bug that mistakes a member
	// pointer called "SetShader" for the SetShader we have in
	// HackerContext, even though the member pointer we were passed very
	// clearly points to a member function of ID3D11DeviceContext. VS2015
	// toolchain does not suffer from this bug.
	(mOrigContext1->*GetShaderVS2013BUGWORKAROUND)(&orig_shader, class_instances, &num_instances);
	(mOrigContext1->*SetShaderVS2013BUGWORKAROUND)(patched_shader, class_instances, num_instances);
	if (orig_shader)
		orig_shader->Release();
	for (i = 0; i < num_instances; i++) {
		if (class_instances[i])
			class_instances[i]->Release();
	}
	return;

out_drop:
	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::DeferredShaderReplacementBeforeDraw()
{
	Profiling::State profiling_state;

	if (shader_regex_groups.empty())
		return;
	const auto generation = G->shader_regex_generation.load(std::memory_order_acquire);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (mCurrentVertexShaderHandle) {
		DeferredShaderReplacement<ID3D11VertexShader,
			&ID3D11DeviceContext::VSGetShader,
			&ID3D11DeviceContext::VSSetShader,
			&ID3D11Device::CreateVertexShader>
			(mCurrentVertexShaderHandle, mCurrentVertexShader, L"vs", vertex_regex, generation);
	}
	if (mCurrentHullShaderHandle) {
		DeferredShaderReplacement<ID3D11HullShader,
			&ID3D11DeviceContext::HSGetShader,
			&ID3D11DeviceContext::HSSetShader,
			&ID3D11Device::CreateHullShader>
			(mCurrentHullShaderHandle, mCurrentHullShader, L"hs", hull_regex, generation);
	}
	if (mCurrentDomainShaderHandle) {
		DeferredShaderReplacement<ID3D11DomainShader,
			&ID3D11DeviceContext::DSGetShader,
			&ID3D11DeviceContext::DSSetShader,
			&ID3D11Device::CreateDomainShader>
			(mCurrentDomainShaderHandle, mCurrentDomainShader, L"ds", domain_regex, generation);
	}
	if (mCurrentGeometryShaderHandle) {
		DeferredShaderReplacement<ID3D11GeometryShader,
			&ID3D11DeviceContext::GSGetShader,
			&ID3D11DeviceContext::GSSetShader,
			&ID3D11Device::CreateGeometryShader>
			(mCurrentGeometryShaderHandle, mCurrentGeometryShader, L"gs", geometry_regex, generation);
	}
	if (mCurrentPixelShaderHandle) {
		DeferredShaderReplacement<ID3D11PixelShader,
			&ID3D11DeviceContext::PSGetShader,
			&ID3D11DeviceContext::PSSetShader,
			&ID3D11Device::CreatePixelShader>
			(mCurrentPixelShaderHandle, mCurrentPixelShader, L"ps", pixel_regex, generation);
	}

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::shaderregex_overhead);
}

void HackerContext::DeferredShaderReplacementBeforeDispatch()
{
	if (shader_regex_groups.empty())
		return;

	if (!mCurrentComputeShaderHandle)
		return;
	const auto generation = G->shader_regex_generation.load(std::memory_order_acquire);

	DeferredShaderReplacement<ID3D11ComputeShader,
		&ID3D11DeviceContext::CSGetShader,
		&ID3D11DeviceContext::CSSetShader,
		&ID3D11Device::CreateComputeShader>
		(mCurrentComputeShaderHandle, mCurrentComputeShader, L"cs", compute_regex, generation);
}


void HackerContext::DeferInputLayoutOverride(HackerInputLayout* pInputLayout)
{
	// Ownership is transferred, matching the command-list CreateInputLayout call.
	HackerInputLayout* previous = mOverrideInputLayout;
	mOverrideInputLayout = pInputLayout;
	if (previous)
		previous->Release();
}

void HackerContext::OverrideInputLayout()
{
	if (!mOverrideInputLayout)
		return;
	if (!mInputLayoutOverrideActive) {
		// Query actual IA state: it may be native, null, or changed by a command list.
		IAGetInputLayout(&mOriginalInputLayout);
		mInputLayoutOverrideActive = true;
	}
	IASetInputLayout(mOverrideInputLayout);
}

void HackerContext::RestoreInputLayout()
{
	if (mInputLayoutOverrideActive)
		IASetInputLayout(mOriginalInputLayout);
	if (mOriginalInputLayout)
		mOriginalInputLayout->Release();
	mOriginalInputLayout = nullptr;
	mInputLayoutOverrideActive = false;
	if (mOverrideInputLayout)
		mOverrideInputLayout->Release();
	mOverrideInputLayout = nullptr;
}

ShaderOverride* HackerContext::FindDrawShaderOverride(uint64_t hash, ShaderOverrideMiss& miss)
{
	const bool cache_enabled = G->ModRuntimeOptimizationsEnabled();
	const auto generation = cache_enabled ? G->shader_override_generation.load(std::memory_order_acquire) : 0;
	if (cache_enabled && miss.hash == hash && miss.generation == generation)
		return nullptr;
	auto override = lookup_shaderoverride(hash);
	if (override != G->mShaderOverrideMap.end())
		return &override->second;
	if (cache_enabled)
		miss = {hash, generation};
	return nullptr;
}

void HackerContext::BeforeDraw(DrawContext &data)
{
	SlotCacheRunScope cache_scope(mOrigContext1, &data.slot_cache);
	AdvanceTextureMatchCall();
	MarkFrameCommands();
	draw_number++;

	if (!G->auto_check_texture_slots.empty()) {
		auto_check_texture_scopes.emplace_back();
		auto_check_texture_scopes.back().call_info = &data.call_info;
		auto_check_texture_scopes.back().original_call_info = data.call_info;
	}

	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	// Register index buffer if it wasn't explicitly set in current indexed draw call.
	// Required for CheckTextureOverride to work for indexed draw calls that are re-using previously set IB.
	if (G->track_implicit_index_buffers)
	{
		IndexBufferBinding& b = mCurrentIndexBufferBinding;
		if (!b.is_explicit && b.buffer && data.call_info.IndexCount) {
			InvalidateDrawOverrideBindings();
			mOrigContext1->IASetIndexBuffer(b.buffer, b.format, b.offset);
		}
		b.is_explicit = false;
	}

	if (Dx11Mcp::texture_dhash_armed.load(std::memory_order_relaxed))
		Dx11Mcp::OnOriginalDraw(this, data.call_info);

	// If we are not hunting shaders, we should skip all of this shader management for a performance bump.
	if (G->hunting == HUNTING_MODE_ENABLED)
	{
		// Register currently set index and vertex buffers for browsing in Shader Hunting Mode overlay.
		if (G->track_region_hashes) 
		{
			// Register Index Buffer hash.
			if (G->mSelectedIndexBuffer != 0 && G->mSelectedIndexBuffer != UINT32_MAX || G->mSelectedIndexBufferPos == INT_MAX) {
				IndexBufferBinding& b = mCurrentIndexBufferBinding;
				if (b.buffer && b.offset) {
					UINT region_offset = GetIndexBufferRegionOffset(b.format, &data.call_info, b.offset);
					UINT region_size = GetIndexBufferRegionSize(b.format, &data.call_info);
					mCurrentIndexBuffer = GetRegionHash(this, b.buffer, region_offset, region_size);
					RegisterVisitedIndexBuffer(mCurrentIndexBuffer);
				}
			}
			// Update Vertex Buffers hashes.
			if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX || G->mSelectedVertexBufferPos == INT_MAX) {
				UINT start_pos = 0, end_pos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
				if (G->gSelectedVertexBufferSlotId >= 0) {
					start_pos = G->gSelectedVertexBufferSlotId;
					end_pos = G->gSelectedVertexBufferSlotId + 1;
				}
				for (UINT i = start_pos; i < end_pos; i++) {
					VertexBufferBinding& b = mCurrentVertexBuffersBindings[i];
					if (b.buffer && b.stride) {
						UINT region_offset = GetVertexBufferRegionOffset(b.stride, &data.call_info, b.offset);
						UINT region_size = GetVertexBufferRegionSize(b.stride, &data.call_info);
						mCurrentVertexBuffers[i] = GetRegionHash(this, b.buffer, region_offset, region_size);
					}
				}
				// Register Vertex Buffers hashes under the same lock.
				EnterCriticalSectionPretty(&G->mCriticalSection);
				for (UINT i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
					RegisterVisitedVertexBufferNoLock(mCurrentVertexBuffers[i], i);
				}
				LeaveCriticalSection(&G->mCriticalSection);
			}
		}

		UINT selectedVertexBufferPos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
		UINT selectedRenderTargetPos;
		UINT i;

		// In some cases stat collection can have a significant
		// performance impact or may result in a runaway memory leak,
		// so only do it if dump_usage is enabled.
		if (G->DumpUsage)
			RecordGraphicsShaderStats();

		EnterCriticalSectionPretty(&G->mCriticalSection);
		{
			// Selection
			if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX) {
				for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++i) {
					if (mCurrentVertexBuffers[i] == G->mSelectedVertexBuffer) {
						G->gVisitedVertexBufferSlotIds.insert(i);
						if (G->gSelectedVertexBufferSlotId == -1 || i == G->gSelectedVertexBufferSlotId) {
							G->gSelectedVertexBufferDrawInfo = data.call_info;
							selectedVertexBufferPos = i;
						}
					}
				}
			}
			for (selectedRenderTargetPos = 0; selectedRenderTargetPos < mCurrentRenderTargets.size(); ++selectedRenderTargetPos) {
				if (mCurrentRenderTargets[selectedRenderTargetPos] == G->mSelectedRenderTarget)
					break;
			}
			if (mCurrentIndexBuffer == G->mSelectedIndexBuffer ||
				mCurrentVertexShader == G->mSelectedVertexShader ||
				mCurrentPixelShader == G->mSelectedPixelShader ||
				mCurrentGeometryShader == G->mSelectedGeometryShader ||
				mCurrentDomainShader == G->mSelectedDomainShader ||
				mCurrentHullShader == G->mSelectedHullShader ||
				selectedVertexBufferPos < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
				selectedRenderTargetPos < mCurrentRenderTargets.size())
			{
				LogDebug("  Skipping selected operation. CurrentIndexBuffer = %08lx, CurrentVertexShader = %016I64x, CurrentPixelShader = %016I64x\n",
					mCurrentIndexBuffer, mCurrentVertexShader, mCurrentPixelShader);

				// Snapshot render target list.
				if (G->mSelectedRenderTargetSnapshot != G->mSelectedRenderTarget)
				{
					G->mSelectedRenderTargetSnapshotList.clear();
					G->mSelectedRenderTargetSnapshot = G->mSelectedRenderTarget;
				}
				G->mSelectedRenderTargetSnapshotList.insert(mCurrentRenderTargets.begin(), mCurrentRenderTargets.end());
				// Snapshot info.
				if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX) {
					UINT start_pos = 0, end_pos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
					if (G->gSelectedVertexBufferSlotId >= 0) {
						start_pos = G->gSelectedVertexBufferSlotId;
						end_pos = G->gSelectedVertexBufferSlotId + 1;
					}
					for (i = start_pos; i < end_pos; i++) {
						if (mCurrentVertexBuffers[i] == G->mSelectedVertexBuffer) {
							G->mSelectedVertexBuffer_VertexShader.insert(mCurrentVertexShader);
							G->mSelectedVertexBuffer_PixelShader.insert(mCurrentPixelShader);
						}
					}
				}
				if (G->mSelectedIndexBuffer != 0 && G->mSelectedIndexBuffer != UINT32_MAX) {
					if (mCurrentIndexBuffer == G->mSelectedIndexBuffer) {
						G->gSelectedIndexBufferDrawInfo = data.call_info;
						G->mSelectedIndexBuffer_VertexShader.insert(mCurrentVertexShader);
						G->mSelectedIndexBuffer_PixelShader.insert(mCurrentPixelShader);
					}
				}
				if (mCurrentVertexShader == G->mSelectedVertexShader) {
					for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
						if (mCurrentVertexBuffers[i])
							G->mSelectedVertexShader_VertexBuffer.insert(mCurrentVertexBuffers[i]);
					}
					if (mCurrentIndexBuffer)
						G->mSelectedVertexShader_IndexBuffer.insert(mCurrentIndexBuffer);
				}
				if (mCurrentPixelShader == G->mSelectedPixelShader) {
					for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
						if (mCurrentVertexBuffers[i])
							G->mSelectedPixelShader_VertexBuffer.insert(mCurrentVertexBuffers[i]);
					}
					if (mCurrentIndexBuffer)
						G->mSelectedPixelShader_IndexBuffer.insert(mCurrentIndexBuffer);
				}
				if (G->marking_mode == MarkingMode::SKIP)
				{
					data.call_info.skip = true;

					// If we have transferred the draw call to a custom shader via "handling =
					// skip" and "draw = from_caller" we still want a way to skip it for hunting.
					// We can't reuse call_info.skip for that, as that is also set by
					// "handling=skip", which may happen before the "draw=from_caller", so we
					// use a second skip flag specifically for hunting:
					data.call_info.hunting_skip = true;
				}
				else if (G->marking_mode == MarkingMode::PINK)
				{
					if (G->mPinkingShader)
						data.oldPixelShader = SwitchPSShader(G->mPinkingShader);
				}
			}
		}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	if (!G->fix_enabled)
		goto out_profile;

	EnsureIniParams();
	DeferredShaderReplacementBeforeDraw();

	// Override settings?
	if (!G->mShaderOverrideMap.empty()) {
		ShaderOverrideMiss *const misses[] = { &vertex_override_miss, &hull_override_miss,
			&domain_override_miss, &geometry_override_miss, &pixel_override_miss };
		migoto::VisitDrawShaderHashes(mCurrentVertexShader, mCurrentHullShader, mCurrentDomainShader,
			mCurrentGeometryShader, mCurrentPixelShader, [&](migoto::GraphicsShaderStage stage, uint64_t hash) {
				const auto slot = static_cast<unsigned>(stage);
				if (auto* rule = FindDrawShaderOverride(hash, *misses[slot])) {
					data.post_commands[slot] = &rule->post_command_list;
					ProcessShaderOverride(rule, stage == migoto::GraphicsShaderStage::Pixel, &data);
				}
			});
	}

	// Replacement-mode pass for configured slots that have no
	// checktextureoverride in the loaded command lists. Existing checks keep
	// their original positions and gate; this only covers the gaps.
	if (!G->auto_check_texture_slots.empty() && !data.call_info.skip)
		AutoCheckTextureOverridesIndependent(data);

	if (data.slot_cache)
		data.slot_cache->Barrier();
	OverrideInputLayout();

out_profile:
	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::draw_overhead);
}

void HackerContext::AutoCheckTextureOverridesIndependent(DrawContext& data)
{
	if (G->auto_check_texture_slots.empty() || !mHackerDevice || !mOrigContext1)
		return;
	if (G->auto_check_texture_slot_has_check.size() != G->auto_check_texture_slots.size())
		return;

	CommandListState state;
	state.mHackerDevice = mHackerDevice;
	state.mHackerContext = this;
	state.mOrigDevice1 = mHackerDevice->GetPassThroughOrigDevice1();
	state.mOrigContext1 = mOrigContext1;
	state.call_info = &data.call_info;
	state.resource = data.call_info.indirect_buffer ?
		reinterpret_cast<ID3D11Resource**>(data.call_info.indirect_buffer) : nullptr;
	state.post = false;
	::AutoCheckTextureOverridesIndependent(&state, false, &data.slot_cache);
}

void HackerContext::AutoCheckTextureOverridesIndependent(DispatchContext* context)
{
	if (!context || G->auto_check_texture_slots.empty() || !mHackerDevice || !mOrigContext1)
		return;
	if (G->auto_check_texture_slot_has_check.size() != G->auto_check_texture_slots.size())
		return;

	CommandListState state;
	state.mHackerDevice = mHackerDevice;
	state.mHackerContext = this;
	state.mOrigDevice1 = mHackerDevice->GetPassThroughOrigDevice1();
	state.mOrigContext1 = mOrigContext1;
	state.call_info = &context->call_info;
	state.resource = context->call_info.indirect_buffer ?
		reinterpret_cast<ID3D11Resource**>(context->call_info.indirect_buffer) : nullptr;
	state.post = false;
	::AutoCheckTextureOverridesIndependent(&state, true, &context->slot_cache);
}

void HackerContext::AfterDraw(DrawContext &data)
{
	SlotCacheRunScope cache_scope(mOrigContext1, &data.slot_cache);
	int i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (data.call_info.skip)
		Profiling::skipped_draw_calls++;

	for (i = 0; i < 5; i++) {
		if (data.post_commands[i]) {
			RunCommandListInScope(mHackerDevice, this, data.post_commands[i], &data.call_info, true, data.slot_cache);
		}
	}

	if (data.slot_cache)
		data.slot_cache->Barrier();
	data.slot_cache.reset();
	if (data.oldVertexShader) {
		ID3D11VertexShader *ret;
		ret = SwitchVSShader(data.oldVertexShader);
		data.oldVertexShader->Release();
		if (ret)
			ret->Release();
	}
	if (data.oldPixelShader) {
		ID3D11PixelShader *ret;
		ret = SwitchPSShader(data.oldPixelShader);
		data.oldPixelShader->Release();
		if (ret)
			ret->Release();
	}

	RestoreInputLayout();
    textureOverrideCache.Clear();

	if (!auto_check_texture_scopes.empty() &&
	    auto_check_texture_scopes.back().call_info == &data.call_info)
		auto_check_texture_scopes.pop_back();

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::draw_overhead);
}

// -----------------------------------------------------------------------------------------------

ULONG STDMETHODCALLTYPE HackerContext::AddRef(void)
{
	return mOrigContext1->AddRef();
}


// Must set the reference that the HackerDevice uses to null, because otherwise
// we see that dead reference reused in GetImmediateContext, in FC4.

STDMETHODIMP_(ULONG) HackerContext::Release(THIS)
{
	ULONG ulRef = mOrigContext1->Release();
	LogDebug("HackerContext::Release counter=%d, this=%p\n", ulRef, this);

	if (ulRef <= 0)
	{
		LogInfo("  deleting self\n");

		// The map entry is owned by this wrapper. Drop it after the original
		// context is known dead and before the wrapper address can be reused.
		unregister_hooked_context(mRealOrigContext1, this);

		if (mHackerDevice != nullptr) {
			if (mHackerDevice->GetHackerContext() == this) {
				LogInfo("  clearing mHackerDevice->mHackerContext\n");
				mHackerDevice->SetHackerContext(nullptr);
			}
		} else
			LogInfo("HackerContext::Release - mHackerDevice is NULL\n");

		delete this;
		return 0L;
	}
	return ulRef;
}

// In a strange case, Mafia 3 calls this hacky interface with the request for
// the ID3D11DeviceContext.  That's right, it calls to get the exact
// same object that it is using to call.  I swear.

HRESULT STDMETHODCALLTYPE HackerContext::QueryInterface(
	/* [in] */ REFIID riid,
	/* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR *__RPC_FAR *ppvObject)
{
	LogDebug("HackerContext::QueryInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());
	if (!ppvObject)
		return E_POINTER;
	if (!G->enable_platform_update && (riid == __uuidof(ID3D11DeviceContext1) ||
		riid == __uuidof(ID3D11DeviceContext2) || riid == __uuidof(ID3D11DeviceContext3) ||
		riid == __uuidof(ID3D11DeviceContext4))) {
		*ppvObject = nullptr;
		return E_NOINTERFACE;
	}
	if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
		(riid == __uuidof(ID3D11DeviceContext2) && mExtendedContext2) ||
		(riid == __uuidof(ID3D11DeviceContext3) && mExtendedContext3) ||
		(riid == __uuidof(ID3D11DeviceContext4) && mExtendedContext4)) {
		AddRef();
		*ppvObject = static_cast<ID3D11DeviceContext4*>(this);
		return S_OK;
	}

	if (ppvObject && IsEqualIID(riid, IID_HackerContext)) {
		// This is a special case - only 3DMigoto itself should know
		// this IID, so this is us checking if it has a HackerContext.
		// There's no need to call through to DX for this one.
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	if (ppvObject && IsEqualIID(riid, IID_GimiPassThroughContext)) {
		mOrigContext1->AddRef();
		*ppvObject = mOrigContext1;
		LogInfo("  return GIMI pass-through context %p for private interop\n", mOrigContext1);
		return S_OK;
	}

	HRESULT hr = mOrigContext1->QueryInterface(riid, ppvObject);
	if (FAILED(hr))
	{
		LogDebug("  failed result = %x for %p\n", hr, ppvObject);
		return hr;
	}

	// To avoid letting the game bypass our hooked object, we need to return the 
	// HackerContext/this in this case.
	if (riid == __uuidof(ID3D11DeviceContext))
	{
		*ppvObject = this;
		LogDebug("  return HackerContext(%s@%p) wrapper of %p\n", type_name(this), this, mOrigContext1);
	}
	else if (riid == __uuidof(ID3D11DeviceContext1))
	{
		if (!G->enable_platform_update) 
		{
			LogInfo("***  returns E_NOINTERFACE as error for ID3D11DeviceContext1 (try allow_platform_update=1 if the game refuses to run).\n");
            static_cast<IUnknown*>(*ppvObject)->Release();
			*ppvObject = NULL;
			return E_NOINTERFACE;
		}

		// For Batman: TellTale games, they call this to fetch the DeviceContext1.
		// We need to return a hooked version as part of fleshing it out for games like this
		// that require the evil-update to run.

		// In this case, we are already an ID3D11DeviceContext1, so just return self.
		*ppvObject = this;
		LogDebug("  return HackerContext(%s@%p) wrapper of %p\n", type_name(this), this, ppvObject);
	}
	else
		draw_override_tracking_lost.store(true, std::memory_order_release);

	LogDebug("  returns result = %x for %p\n", hr, ppvObject);
	return hr;
}

// -----------------------------------------------------------------------------------------------

// ******************* ID3D11DeviceChild interface

// Returns our subclassed version of the Device.
// But the method signature cannot be altered.
// Since we can't alter what the object has stored, this returns just
// the superclass call.  If the object was created correctly, that should
// be a HackerDevice object.
// The previous version of this call would fetch the HackerDevice from a list
// and thus this new approach may be broken.

STDMETHODIMP_(void) HackerContext::GetDevice(THIS_
	/* [annotation] */
	__out  ID3D11Device **ppDevice)
{
	LogDebug("HackerContext::GetDevice(%s@%p) returns %p\n", type_name(this), this, mHackerDevice);

	// Fix ref counting bug that slowly eats away at the device until we
	// crash. In FC4 this can happen after about 10 minutes, or when
	// running in windowed mode during launch.
	
	// Follow our rule of always calling the original call first to ensure that
	// any side-effects (including ref counting) are activated.
	mOrigContext1->GetDevice(ppDevice);

	// Return our wrapped device though.
	if (!(G->enable_hooks & EnableHooks::DEVICE))
		*ppDevice = mHackerDevice;
    else
        *ppDevice = mHackerDevice->GetPossiblyHookedOrigDevice1();
}

STDMETHODIMP HackerContext::GetPrivateData(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__inout  UINT *pDataSize,
	/* [annotation] */
	__out_bcount_opt(*pDataSize)  void *pData)
{
	LogDebug("HackerContext::GetPrivateData(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());

	HRESULT hr = mOrigContext1->GetPrivateData(guid, pDataSize, pData);
	LogDebug("  returns result = %x, DataSize = %d\n", hr, *pDataSize);

	return hr;
}

STDMETHODIMP HackerContext::SetPrivateData(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__in  UINT DataSize,
	/* [annotation] */
	__in_bcount_opt(DataSize)  const void *pData)
{
	LogInfo("HackerContext::SetPrivateData(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());
	LogInfo("  DataSize = %d\n", DataSize);

	HRESULT hr = mOrigContext1->SetPrivateData(guid, DataSize, pData);
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

STDMETHODIMP HackerContext::SetPrivateDataInterface(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__in_opt  const IUnknown *pData)
{
	LogInfo("HackerContext::SetPrivateDataInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());

	HRESULT hr = mOrigContext1->SetPrivateDataInterface(guid, pData);
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

// -----------------------------------------------------------------------------------------------

// ******************* ID3D11DeviceContext interface

// These first routines all the boilerplate ones that just pass through to the original context.
// They need to be here in order to pass along the calls, since there is no proper object where
// it would normally go to the superclass. 

STDMETHODIMP_(void) HackerContext::VSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	mOrigContext1->VSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

bool HackerContext::MapDenyCPURead(
	ID3D11Resource *pResource,
	UINT Subresource,
	D3D11_MAP MapType,
	UINT MapFlags,
	D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	// Currently only replacing first subresource to simplify map type, and
	// only on read access as it is unclear how to handle a read/write access.
	if (Subresource != 0)
		return false;

	// The whole config lookup is performed under G and only the bool escapes.
	// Reload clears mTextureOverrideMap under the same lock; keeping an
	// iterator or TextureOverride* past this scope would race with reload.
	bool deny_cpu_read = false;
	{
		CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);

		if (G->mTextureOverrideMap.empty())
			return false;

		const uint32_t hash = GetResourceHash(pResource);
		auto i = lookup_textureoverride(hash);
		if (i != G->mTextureOverrideMap.end() && !i->second.empty())
			deny_cpu_read = i->second.begin()->deny_cpu_read;
	}

	return deny_cpu_read;
}

// Checks resource for being an index or vertex buffer.
bool HackerContext::MapTrackRegionHashes(ID3D11Resource* pResource, D3D11_MAP MapType, D3D11_RESOURCE_DIMENSION* dim)
{
	if (!mOrigContext1 || mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        MapType == D3D11_MAP_READ || *dim != D3D11_RESOURCE_DIMENSION_BUFFER)
		return false;
	ID3D11Buffer* buf = (ID3D11Buffer*)pResource;
	D3D11_BUFFER_DESC buf_desc;
	buf->GetDesc(&buf_desc);
	return (buf_desc.BindFlags & static_cast<UINT>(G->cache_resource_data.load(std::memory_order_relaxed))) != 0;
}

void HackerContext::TrackAndDivertMap(HRESULT map_hr, ID3D11Resource *pResource,
		UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
		D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	D3D11_RESOURCE_DIMENSION dim;
	ID3D11Buffer *buf = NULL;
	ID3D11Texture1D *tex1d = NULL;
	ID3D11Texture2D *tex2d = NULL;
	ID3D11Texture3D *tex3d = NULL;
	D3D11_BUFFER_DESC buf_desc;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;
	MappedResourceInfo *map_info = NULL;
	void *replace = NULL;
	bool divertable = false, divert = false, track = false;
	bool write = false, read = false, deny = false;
    bool track_texture_state = false;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (FAILED(map_hr) || !pResource || !pMappedResource || !pMappedResource->pData)
		goto out_profile;

	switch (MapType) {
		case D3D11_MAP_READ_WRITE:
			read = true;
			// Fall through
		case D3D11_MAP_WRITE_DISCARD:
			divertable = true;
			// Fall through
		case D3D11_MAP_WRITE:
		case D3D11_MAP_WRITE_NO_OVERWRITE:
			write = true;
			// We can't divert these last two since we have no way
			// to know which addresses the application wrote to,
			// and trying anyway crashes FC4. We still need the
			// hash tracking code to run on these though (necessary
			// for FC4), so we still go ahead and track the
			// mapping. We might actually be able to get rid of
			// diverting altogether for all these and only use
			// tracking - seems like it might be safe to read from
			// all these IO mapped addresses, but not sure about
			// performance or if there might be any unintended
			// consequences like uninitialised data:
			divert = track = MapTrackResourceHashUpdate(pResource, Subresource);
			break;

		case D3D11_MAP_READ:
			read = divertable = true;
			divert = deny = MapDenyCPURead(pResource, Subresource, MapType, MapFlags, pMappedResource);
			break;
	}

	pResource->GetType(&dim);
	if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
		// The mapping belongs to the context and resource, even when MCP is
		// disabled. Retain its identity through Unmap or context destruction.
		Microsoft::WRL::ComPtr<ID3D11Resource> mapped(pResource);
		std::lock_guard lock(mMappedBufferLock);
		try {
			mMappedBuffers.push_back(std::move(mapped));
		} catch (const std::bad_alloc&) {
			mBufferMapTrackingIncomplete = true;
		}
	}
    if (write && dim == D3D11_RESOURCE_DIMENSION_BUFFER &&
        G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        ClearResourceRegionHashCache(pResource);

	// Divert IB or VB buffer for use in region hashes system cache.
	// Data will be copied during TrackAndDivertUnmap from allocated replacement.
    if (!divert && G->cache_resource_data != DataCacheBindFlags::INVALID)
        divert = MapTrackRegionHashes(pResource, MapType, &dim);

    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D && write) {
        D3D11_TEXTURE2D_DESC desc{};
        static_cast<ID3D11Texture2D*>(pResource)->GetDesc(&desc);
        track_texture_state = uint64_t(Subresource) < uint64_t(desc.MipLevels) * desc.ArraySize;
    }
	if (!track && !divert && !track_texture_state)
		goto out_profile;

    try { map_info = &mMappedResources[pResource][Subresource]; }
    catch (...) { mTextureUploads.Forget(mOrigContext1); goto out_profile; }
    map_info->map_type = MapType;
    map_info->tracks_texture_subresource = track_texture_state;
	map_info->mapped_writable = write;
	memcpy(&map_info->map, pMappedResource, sizeof(D3D11_MAPPED_SUBRESOURCE));

	if (!divertable || !divert)
		goto out_profile;

	switch (dim) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			buf = (ID3D11Buffer*)pResource;
			buf->GetDesc(&buf_desc);
			map_info->size = buf_desc.ByteWidth;
			map_info->bind_flags = buf_desc.BindFlags;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)pResource;
			tex1d->GetDesc(&tex1d_desc);
			map_info->size = dxgi_format_size(tex1d_desc.Format) * tex1d_desc.Width;
			map_info->bind_flags = tex1d_desc.BindFlags;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)pResource;
			tex2d->GetDesc(&tex2d_desc);
			map_info->size = pMappedResource->RowPitch * tex2d_desc.Height;
			map_info->bind_flags = tex2d_desc.BindFlags;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)pResource;
			tex3d->GetDesc(&tex3d_desc);
			map_info->size = pMappedResource->DepthPitch * tex3d_desc.Depth;
			map_info->bind_flags = tex3d_desc.BindFlags;
			break;
		default:
			goto out_profile;
	}

	replace = malloc(map_info->size);
	if (!replace) {
		LogInfo("TrackAndDivertMap out of memory\n");
		goto out_profile;
	}

	if (read && !deny)
		memcpy(replace, pMappedResource->pData, map_info->size);

	map_info->orig_pData = pMappedResource->pData;
	map_info->map.pData = replace;
	pMappedResource->pData = replace;

out_profile:
	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::map_overhead);
}

void UpdateResourceDataCacheFromMap(ID3D11Resource* pResource, void* data, size_t size, bool* deallocate_diverted_memory)
{
	if (!data || !size)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	ResourceHandleInfo* info = GetResourceHandleInfo(pResource);

	if (!info) {
		LeaveCriticalSection(&G->mCriticalSection);
		return;
	}

	//LogInfo("UpdateResourceDataCacheFromMap size=%d, pResource=%p\n", size, pResource);
	info->SetDataCache(data, size);

	if (deallocate_diverted_memory)
		*deallocate_diverted_memory = false;

	LeaveCriticalSection(&G->mCriticalSection);

	//LogInfo("Unmap CacheBufferData size=%d, hash=%08lx, data_hash=%08lx, pResource=0x%p\n", size, info->hash, info->cached_data_hash, pResource);
}

bool HackerContext::TrackAndDivertUnmap(ID3D11Resource* resource, UINT subresource, bool* discard)
{
    Profiling::State profiling_state;
    if (Profiling::mode == Profiling::Mode::SUMMARY) Profiling::start(&profiling_state);
    bool texture_upload = false;
    const auto resource_it = mMappedResources.find(resource);
    if (resource_it != mMappedResources.end()) {
        const auto subresource_it = resource_it->second.find(subresource);
        if (subresource_it != resource_it->second.end()) {
            auto& info = subresource_it->second;
            bool deallocate_diverted_memory = true;
            if (mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE &&
                (info.bind_flags & static_cast<UINT>(G->cache_resource_data.load(std::memory_order_relaxed))))
                UpdateResourceDataCacheFromMap(resource, info.map.pData, info.size, &deallocate_diverted_memory);
            if (G->track_texture_updates == 1 && subresource == 0 && info.mapped_writable)
                UpdateResourceHashFromCPU(resource, info.map.pData, info.map.RowPitch, info.map.DepthPitch);
            if (info.orig_pData) {
                if (info.mapped_writable) memcpy(info.orig_pData, info.map.pData, info.size);
                if (deallocate_diverted_memory) free(info.map.pData);
            }
            texture_upload = info.tracks_texture_subresource && info.mapped_writable;
            if (discard) *discard = info.map_type == D3D11_MAP_WRITE_DISCARD;
            resource_it->second.erase(subresource_it);
            if (resource_it->second.empty()) mMappedResources.erase(resource_it);
        }
    }
    if (Profiling::mode == Profiling::Mode::SUMMARY) Profiling::end(&profiling_state, &Profiling::map_overhead);
    return texture_upload;
}

STDMETHODIMP HackerContext::Map(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource,
	/* [annotation] */
	__in  UINT Subresource,
	/* [annotation] */
	__in  D3D11_MAP MapType,
	/* [annotation] */
	__in  UINT MapFlags,
	/* [annotation] */
	__out D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	HRESULT hr;

	hr = mOrigContext1->Map(pResource, Subresource, MapType, MapFlags, pMappedResource);
	TrackAndDivertMap(hr, pResource, Subresource, MapType, MapFlags, pMappedResource);
	if (hr == S_OK && pMappedResource && Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Map(this, pResource, Subresource, MapType, *pMappedResource);

	return hr;
}

STDMETHODIMP_(void) HackerContext::Unmap(THIS_
	/* [annotation] */
	__in ID3D11Resource *pResource,
	/* [annotation] */
	__in  UINT Subresource)
{
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Unmap(this, pResource, Subresource);
    bool discard = false;
    const bool upload = TrackAndDivertUnmap(pResource, Subresource, &discard);
	mOrigContext1->Unmap(pResource, Subresource);
	Microsoft::WRL::ComPtr<ID3D11Resource> unmapped;
	{
		std::lock_guard lock(mMappedBufferLock);
		const auto entry = std::find_if(mMappedBuffers.begin(), mMappedBuffers.end(),
			[pResource](const auto& mapped) { return mapped.Get() == pResource; });
		if (entry != mMappedBuffers.end()) {
			unmapped = std::move(*entry);
			mMappedBuffers.erase(entry);
		}
	}
    if (upload) mTextureUploads.Update(mOrigContext1, pResource, Subresource, nullptr, discard);
}

bool HackerContext::IsBufferMapped(const ID3D11Resource* buffer) const
{
	std::lock_guard lock(mMappedBufferLock);
	return mBufferMapTrackingIncomplete || std::any_of(mMappedBuffers.begin(), mMappedBuffers.end(),
		[buffer](const auto& mapped) { return mapped.Get() == buffer; });
}

STDMETHODIMP_(void) HackerContext::PSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->PSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::IASetInputLayout(THIS_
	/* [annotation] */
	__in_opt ID3D11InputLayout *pInputLayout)
{
    HackerInputLayout* wrapped = nullptr;
    if (pInputLayout)
        pInputLayout->QueryInterface(__uuidof(HackerInputLayout), reinterpret_cast<void**>(&wrapped));
    // QueryInterface acquired the new reference before releasing the previous
    // one, so rebinding the same layout cannot delete it prematurely.
    if (mCurrentInputLayout)
        mCurrentInputLayout->Release();
    mCurrentInputLayout = wrapped;
    mOrigContext1->IASetInputLayout(wrapped ? wrapped->GetOrigInputLayout() : pInputLayout);
}

STDMETHODIMP_(void) HackerContext::IASetVertexBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppVertexBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  const UINT *pStrides,
	/* [annotation] */
	__in_ecount(NumBuffers)  const UINT *pOffsets)
{
	 InvalidateDrawOverrideBindings();
	 mOrigContext1->IASetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
	 if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		 Dx11Mcp::Provenance::DeferredVertex(this, StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);

	 // Register hashes of vertex buffers for browsing in Shader Hunting Mode.
	 if (G->hunting == HUNTING_MODE_ENABLED) {
		 EnterCriticalSectionPretty(&G->mCriticalSection);
		 for (UINT i = StartSlot; (i < StartSlot + NumBuffers) && (i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); i++) {
			 UINT idx = i - StartSlot;
			 if (ppVertexBuffers && ppVertexBuffers[idx]) {
				 mCurrentVertexBuffers[i] = GetResourceHash(ppVertexBuffers[idx]);
				 // When hunting, save this hash as a visited vertex buffer to cycle through.
				 RegisterVisitedVertexBufferNoLock(mCurrentVertexBuffers[i], i);
			 } else {
				 mCurrentVertexBuffers[i] = 0;
			 }
		 }
		 LeaveCriticalSection(&G->mCriticalSection);
	 }

	 // Store raw binding for current vertex buffers. Usage:
	 // 1. For vertex buffer region hashes support in Shader Hunting Mode (to calculate region hash in BeforeDraw, with its draw context).
	 if (G->track_region_hashes) {
		 for (UINT i = StartSlot; (i < StartSlot + NumBuffers) && (i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); i++) {
			UINT idx = i - StartSlot;
			if (ppVertexBuffers && ppVertexBuffers[idx]) {
				mCurrentVertexBuffersBindings[i].buffer = ppVertexBuffers[idx];
				mCurrentVertexBuffersBindings[i].offset = pOffsets ? pOffsets[idx] : 0;
				mCurrentVertexBuffersBindings[i].stride = pStrides ? pStrides[idx] : 0;
			}
		 }
	 }
}

STDMETHODIMP_(void) HackerContext::GSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->GSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::GSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11GeometryShader *pShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11GeometryShader, &ID3D11DeviceContext::GSSetShader>
		(pShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedGeometryShaders,
		 G->mSelectedGeometryShader,
		 &mCurrentGeometryShader,
		 &mCurrentGeometryShaderHandle);
}

STDMETHODIMP_(void) HackerContext::IASetPrimitiveTopology(THIS_
	/* [annotation] */
	__in D3D11_PRIMITIVE_TOPOLOGY Topology)
{
	 mOrigContext1->IASetPrimitiveTopology(Topology);
}

STDMETHODIMP_(void) HackerContext::VSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->VSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::PSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	mOrigContext1->PSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::Begin(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync)
{
	mOrigContext1->Begin(pAsync);
}

STDMETHODIMP_(void) HackerContext::End(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync)
{
	 mOrigContext1->End(pAsync);
}

STDMETHODIMP HackerContext::GetData(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync,
	/* [annotation] */
	__out_bcount_opt(DataSize)  void *pData,
	/* [annotation] */
	__in  UINT DataSize,
	/* [annotation] */
	__in  UINT GetDataFlags)
{
	return mOrigContext1->GetData(pAsync, pData, DataSize, GetDataFlags);
}

STDMETHODIMP_(void) HackerContext::SetPredication(THIS_
	/* [annotation] */
	__in_opt ID3D11Predicate *pPredicate,
	/* [annotation] */
	__in  BOOL PredicateValue)
{
	return mOrigContext1->SetPredication(pPredicate, PredicateValue);
}

STDMETHODIMP_(void) HackerContext::GSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::GSSetShaderResources>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::GSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->GSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::OMSetBlendState(THIS_
	/* [annotation] */
	__in_opt  ID3D11BlendState *pBlendState,
	/* [annotation] */
	__in_opt  const FLOAT BlendFactor[4],
	/* [annotation] */
	__in  UINT SampleMask)
{
	 mOrigContext1->OMSetBlendState(pBlendState, BlendFactor, SampleMask);
}

STDMETHODIMP_(void) HackerContext::OMSetDepthStencilState(THIS_
	/* [annotation] */
	__in_opt  ID3D11DepthStencilState *pDepthStencilState,
	/* [annotation] */
	__in  UINT StencilRef)
{
	 mOrigContext1->OMSetDepthStencilState(pDepthStencilState, StencilRef);
}

STDMETHODIMP_(void) HackerContext::SOSetTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount_opt(NumBuffers)  ID3D11Buffer *const *ppSOTargets,
	/* [annotation] */
	__in_ecount_opt(NumBuffers)  const UINT *pOffsets)
{
	 mOrigContext1->SOSetTargets(NumBuffers, ppSOTargets, pOffsets);
}

bool HackerContext::BeforeDispatch(DispatchContext *context)
{
	SlotCacheRunScope cache_scope(mOrigContext1, &context->slot_cache);
	AdvanceTextureMatchCall();
	MarkFrameCommands();
	dispatch_number++;

	if (!G->auto_check_texture_slots.empty()) {
		auto_check_texture_scopes.emplace_back();
		auto_check_texture_scopes.back().call_info = &context->call_info;
		auto_check_texture_scopes.back().original_call_info = context->call_info;
	}

	if (G->hunting == HUNTING_MODE_ENABLED) {
		if (G->DumpUsage)
			RecordComputeShaderStats();

		if (mCurrentComputeShader == G->mSelectedComputeShader) {
			if (G->marking_mode == MarkingMode::SKIP)
				return false;
		}
	}

	if (!G->fix_enabled)
		return true;

	EnsureIniParams();
	DeferredShaderReplacementBeforeDispatch();

	// Override settings?
	if (!G->mShaderOverrideMap.empty()) {
		if (auto* rule = FindDrawShaderOverride(mCurrentComputeShader, compute_override_miss)) {
			context->post_commands = &rule->post_command_list;
			// XXX: Not using ProcessShaderOverride() as a
			// lot of it's logic doesn't really apply to
			// compute shaders. The main thing we care
			// about is the command list, so just run that:
			RunCommandListInScope(mHackerDevice, this, &rule->command_list, &context->call_info, false, context->slot_cache);
		}
	}

	// Replacement-mode pass for cs-tN slots with no check command.
	if (!G->auto_check_texture_slots.empty() && !context->call_info.skip)
		AutoCheckTextureOverridesIndependent(context);

	if (context->slot_cache)
		context->slot_cache->Barrier();
	return !context->call_info.skip;
}

void HackerContext::AfterDispatch(DispatchContext *context)
{
	SlotCacheRunScope cache_scope(mOrigContext1, &context->slot_cache);
	if (context->post_commands)
		RunCommandListInScope(mHackerDevice, this, context->post_commands, &context->call_info, true, context->slot_cache);
	if (context->slot_cache)
		context->slot_cache->Barrier();
	context->slot_cache.reset();
    textureOverrideCache.Clear();

	if (!auto_check_texture_scopes.empty() &&
	    auto_check_texture_scopes.back().call_info == &context->call_info)
		auto_check_texture_scopes.pop_back();
}

STDMETHODIMP_(void) HackerContext::Dispatch(THIS_
	/* [annotation] */
	__in  UINT ThreadGroupCountX,
	/* [annotation] */
	__in  UINT ThreadGroupCountY,
	/* [annotation] */
	__in  UINT ThreadGroupCountZ)
{
	DispatchContext context{ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ};

	if (BeforeDispatch(&context)) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, context.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, true);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(this, context.call_info);
		mOrigContext1->Dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, context.call_info, false, true);
    }
	else
		Profiling::skipped_draw_calls++;

	AfterDispatch(&context);
}

STDMETHODIMP_(void) HackerContext::DispatchIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DispatchContext context{&pBufferForArgs, AlignedByteOffsetForArgs};

	if (BeforeDispatch(&context)) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, context.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, true);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(this, context.call_info);
		mOrigContext1->DispatchIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, context.call_info, false, true);
    }
	else
		Profiling::skipped_draw_calls++;

	AfterDispatch(&context);
}

STDMETHODIMP_(void) HackerContext::RSSetState(THIS_
	/* [annotation] */
	__in_opt  ID3D11RasterizerState *pRasterizerState)
{
	 mOrigContext1->RSSetState(pRasterizerState);
}

STDMETHODIMP_(void) HackerContext::RSSetViewports(THIS_
	/* [annotation] */
	__in_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumViewports,
	/* [annotation] */
	__in_ecount_opt(NumViewports)  const D3D11_VIEWPORT *pViewports)
{
	 mOrigContext1->RSSetViewports(NumViewports, pViewports);
}

STDMETHODIMP_(void) HackerContext::RSSetScissorRects(THIS_
	/* [annotation] */
	__in_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumRects,
	/* [annotation] */
	__in_ecount_opt(NumRects)  const D3D11_RECT *pRects)
{
	 mOrigContext1->RSSetScissorRects(NumRects, pRects);
}

/*
 * Used for CryEngine games like Lichdom that copy a 2D rectangle from the
 * colour render target to a texture as an input for transparent refraction
 * effects. Expands the rectange to the full width.
 */
bool HackerContext::ExpandRegionCopy(ID3D11Resource *pDstResource, UINT DstX,
		UINT DstY, ID3D11Resource *pSrcResource, const D3D11_BOX *pSrcBox,
		UINT *replaceDstX, D3D11_BOX *replaceBox)
{
	ID3D11Texture2D *srcTex = (ID3D11Texture2D*)pSrcResource;
	ID3D11Texture2D *dstTex = (ID3D11Texture2D*)pDstResource;
	D3D11_TEXTURE2D_DESC srcDesc, dstDesc;
	D3D11_RESOURCE_DIMENSION srcDim, dstDim;
	uint32_t srcHash, dstHash;
	bool expand_region_copy = false;

	if (!pSrcResource || !pDstResource || !pSrcBox)
		return false;

	pSrcResource->GetType(&srcDim);
	pDstResource->GetType(&dstDim);
	if (srcDim != dstDim || srcDim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return false;

	srcTex->GetDesc(&srcDesc);
	dstTex->GetDesc(&dstDesc);
	{
		CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
		srcHash = GetResourceHash(srcTex);
		dstHash = GetResourceHash(dstTex);
		// Snapshot only the bool while G protects the config map. Reload
		// clears mTextureOverrideMap under this same lock, so an iterator
		// must not escape this block.
		auto i = lookup_textureoverride(dstHash);
		if (i != G->mTextureOverrideMap.end() && !i->second.empty())
			expand_region_copy = i->second.begin()->expand_region_copy;
	}

	LogDebug("CopySubresourceRegion %08lx (%u:%u x %u:%u / %u x %u) -> %08lx (%u x %u / %u x %u)\n",
			srcHash, pSrcBox->left, pSrcBox->right, pSrcBox->top, pSrcBox->bottom, srcDesc.Width, srcDesc.Height, 
			dstHash, DstX, DstY, dstDesc.Width, dstDesc.Height);

	if (!expand_region_copy)
		return false;

	memcpy(replaceBox, pSrcBox, sizeof(D3D11_BOX));
	*replaceDstX = 0;
	replaceBox->left = 0;
	replaceBox->right = dstDesc.Width;

	return true;
}

// Replicate current region copy on cached data for region hash tracking system.
// Useful when game constructs semi-static buffer out of multiple resources that are set via Map().
static void CopySubresourceRegionCache(ID3D11DeviceContext* context, ID3D11Resource* source, ID3D11Resource* destination,
    UINT destination_offset, const D3D11_BOX* box)
{
    if (!source || !destination ||
        G->cache_resource_data.load(std::memory_order_relaxed) == DataCacheBindFlags::INVALID ||
        !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    Microsoft::WRL::ComPtr<ID3D11Resource> source_lifetime(source), destination_lifetime(destination);
    D3D11_RESOURCE_DIMENSION source_type, destination_type;
    source->GetType(&source_type); destination->GetType(&destination_type);
    if (destination_type != D3D11_RESOURCE_DIMENSION_BUFFER) return;
    if (source_type != D3D11_RESOURCE_DIMENSION_BUFFER) {
        ClearResourceRegionHashCache(destination); return;
    }
    D3D11_BUFFER_DESC source_desc{}, destination_desc{};
    static_cast<ID3D11Buffer*>(source)->GetDesc(&source_desc);
    static_cast<ID3D11Buffer*>(destination)->GetDesc(&destination_desc);
    const UINT start = box ? box->left : 0;
    const UINT end = box ? box->right : source_desc.ByteWidth;
    CriticalSectionLockGuard lock(&G->mCriticalSection, __FUNCTION__, __LINE__);
    ClearRegionHashesGlobalCache();
    auto* dst = GetResourceHandleInfo(destination);
    if (!dst) return;
    auto* src = GetResourceHandleInfo(source);
    if (!(destination_desc.BindFlags & static_cast<UINT>(G->cache_resource_data.load(std::memory_order_relaxed))) ||
        !src || !src->cached_data || start > end || end > source_desc.ByteWidth ||
        (box && (box->top || box->front || box->bottom != 1 || box->back != 1)) ||
        start > src->cached_data_size || end - start > src->cached_data_size - start ||
        destination_offset > destination_desc.ByteWidth || end - start > destination_desc.ByteWidth - destination_offset ||
        source == destination) {
        dst->ClearDataCache(); return;
    }
    const size_t length = end - start;
    if (!length) return;
    // A partial write cannot fabricate the untouched bytes of an unknown snapshot.
    if (!dst->cached_data || dst->cached_data_size != destination_desc.ByteWidth) {
        if (destination_offset || length != destination_desc.ByteWidth) {
            dst->ClearDataCache(); return;
        }
        dst->InitializeDataCache(destination_desc.ByteWidth);
    }
    dst->SetDataCacheRegion(src->GetCachedData() + start, length, destination_offset);
}

STDMETHODIMP_(void) HackerContext::CopySubresourceRegion(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in  UINT DstX,
	/* [annotation] */
	__in  UINT DstY,
	/* [annotation] */
	__in  UINT DstZ,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource,
	/* [annotation] */
	__in  UINT SrcSubresource,
	/* [annotation] */
	__in_opt  const D3D11_BOX *pSrcBox)
{
	D3D11_BOX replaceSrcBox;
	UINT replaceDstX = DstX;

	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, DstSubresource, pSrcResource, SrcSubresource, 'S', DstX, DstY, DstZ, pSrcBox);
	}

	if (ExpandRegionCopy(pDstResource, DstX, DstY, pSrcResource, pSrcBox, &replaceDstX, &replaceSrcBox))
		pSrcBox = &replaceSrcBox;

	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Copy(this, pDstResource, DstSubresource, replaceDstX, DstY, DstZ,
			pSrcResource, SrcSubresource, pSrcBox, "CopySubresourceRegion");
	 mOrigContext1->CopySubresourceRegion(pDstResource, DstSubresource, replaceDstX, DstY, DstZ,
		pSrcResource, SrcSubresource, pSrcBox);
    mTextureUploads.CopyRegion(mOrigContext1, pDstResource, DstSubresource, replaceDstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);

	// We only update the destination resource hash when the entire
	// subresource 0 is updated and pSrcBox is NULL. We could check if the
	// pSrcBox fills the entire resource, but if the game is using pSrcBox
	// it stands to reason that it won't always fill the entire resource
	// and the hashes might be less predictable. Possibly something to
	// enable as an option in the future if there is a proven need.
	if (G->track_texture_updates == 1 && DstSubresource == 0 && DstX == 0 && DstY == 0 && DstZ == 0 && pSrcBox == NULL)
		PropagateResourceHash(pDstResource, pSrcResource);

    CopySubresourceRegionCache(mOrigContext1, pSrcResource, pDstResource, DstX, pSrcBox);
}

STDMETHODIMP_(void) HackerContext::CopyResource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource)
{
	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, 0, pSrcResource, 0, 'C', 0, 0, 0, NULL);
	}

    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pDstResource);

    int override_byte_width = -1;
    {
        CriticalSectionLockGuard override_lifetime(&G->mCriticalSection, __FUNCTION__, __LINE__);
        TextureOverrideMatches matches;
        find_texture_overrides_for_resource(pDstResource, &matches, NULL);
        for (auto* texture_override : matches)
            if (texture_override->override_byte_width > override_byte_width)
                override_byte_width = texture_override->override_byte_width;
    }
    if (override_byte_width != -1) {
        if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
            Dx11Mcp::Provenance::Copy(this, pDstResource, 0, 0, 0, 0, pSrcResource, 0, nullptr, "CopyResource_region_override");
        mOrigContext1->CopySubresourceRegion(
            pDstResource,           // pDstResource
            0,                      // DstSubresource (0 for buffers)
            0,                      // DstX (byte offset into destination buffer)
            0, 0,                   // DstY, DstZ (must be 0 for buffer)
            pSrcResource,           // pSrcResource
            0,                      // SrcSubresource (0 for buffers)
            NULL                    // pSrcBox (can be NULL to copy whole buffer)
        );

        mTextureUploads.CopyRegion(mOrigContext1, pDstResource, 0, 0, 0, 0, pSrcResource, 0, nullptr);
        if (G->track_texture_updates == 1)
            PropagateResourceHash(pDstResource, pSrcResource);

        return;
    }

	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Copy(this, pDstResource, 0, 0, 0, 0, pSrcResource, 0, nullptr, "CopyResource");
	mOrigContext1->CopyResource(pDstResource, pSrcResource);
    mTextureUploads.Copy(mOrigContext1, pDstResource, pSrcResource);

	if (G->track_texture_updates == 1)
		PropagateResourceHash(pDstResource, pSrcResource);
}

STDMETHODIMP_(void) HackerContext::UpdateSubresource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in_opt  const D3D11_BOX *pDstBox,
	/* [annotation] */
	__in  const void *pSrcData,
	/* [annotation] */
	__in  UINT SrcRowPitch,
	/* [annotation] */
	__in  UINT SrcDepthPitch)
{
	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, DstSubresource, NULL, 0, 'U', 0, 0, 0, NULL);
	}

    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pDstResource);

	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Update(this, pDstResource, DstSubresource, pDstBox, pSrcData, false);
	 mOrigContext1->UpdateSubresource(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch,
		SrcDepthPitch);
    if (pSrcData) mTextureUploads.Update(mOrigContext1, pDstResource, DstSubresource, pDstBox);

	// We only update the destination resource hash when the entire
	// subresource 0 is updated and pDstBox is NULL. We could check if the
	// pDstBox fills the entire resource, but if the game is using pDstBox
	// it stands to reason that it won't always fill the entire resource
	// and the hashes might be less predictable. Possibly something to
	// enable as an option in the future if there is a proven need.
	if (G->track_texture_updates == 1 && DstSubresource == 0 && pDstBox == NULL)
		UpdateResourceHashFromCPU(pDstResource, pSrcData, SrcRowPitch, SrcDepthPitch);
}

STDMETHODIMP_(void) HackerContext::CopyStructureCount(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pDstBuffer,
	/* [annotation] */
	__in  UINT DstAlignedByteOffset,
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pSrcView)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pDstBuffer);
	 mOrigContext1->CopyStructureCount(pDstBuffer, DstAlignedByteOffset, pSrcView);
	 if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		 Dx11Mcp::Provenance::CopyCount(this, pDstBuffer, DstAlignedByteOffset, pSrcView);
}

STDMETHODIMP_(void) HackerContext::ClearUnorderedAccessViewUint(THIS_
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pUnorderedAccessView,
	/* [annotation] */
	__in  const UINT Values[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_uav_uint_command_list, pUnorderedAccessView, false);
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateViewResourceDataCacheForWrite(pUnorderedAccessView);
	mOrigContext1->ClearUnorderedAccessViewUint(pUnorderedAccessView, Values);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ClearUav(this, pUnorderedAccessView, "ClearUnorderedAccessViewUint");
	RunViewCommandList(mHackerDevice, this, &G->post_clear_uav_uint_command_list, pUnorderedAccessView, true);
}

STDMETHODIMP_(void) HackerContext::ClearUnorderedAccessViewFloat(THIS_
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pUnorderedAccessView,
	/* [annotation] */
	__in  const FLOAT Values[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_uav_float_command_list, pUnorderedAccessView, false);
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateViewResourceDataCacheForWrite(pUnorderedAccessView);
	mOrigContext1->ClearUnorderedAccessViewFloat(pUnorderedAccessView, Values);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ClearUav(this, pUnorderedAccessView, "ClearUnorderedAccessViewFloat");
	RunViewCommandList(mHackerDevice, this, &G->post_clear_uav_float_command_list, pUnorderedAccessView, true);
}

STDMETHODIMP_(void) HackerContext::ClearDepthStencilView(THIS_
	/* [annotation] */
	__in  ID3D11DepthStencilView *pDepthStencilView,
	/* [annotation] */
	__in  UINT ClearFlags,
	/* [annotation] */
	__in  FLOAT Depth,
	/* [annotation] */
	__in  UINT8 Stencil)
{
	RunViewCommandList(mHackerDevice, this, &G->clear_dsv_command_list, pDepthStencilView, false);
	mOrigContext1->ClearDepthStencilView(pDepthStencilView, ClearFlags, Depth, Stencil);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_dsv_command_list, pDepthStencilView, true);
}

STDMETHODIMP_(void) HackerContext::GenerateMips(THIS_
	/* [annotation] */
	__in  ID3D11ShaderResourceView *pShaderResourceView)
{
	 mOrigContext1->GenerateMips(pShaderResourceView);
    mTextureUploads.Generate(mOrigContext1, pShaderResourceView);
}

STDMETHODIMP_(void) HackerContext::SetResourceMinLOD(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource,
	FLOAT MinLOD)
{
	 mOrigContext1->SetResourceMinLOD(pResource, MinLOD);
}

STDMETHODIMP_(FLOAT) HackerContext::GetResourceMinLOD(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource)
{
	FLOAT ret = mOrigContext1->GetResourceMinLOD(pResource);

	return ret;
}

STDMETHODIMP_(void) HackerContext::ResolveSubresource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource,
	/* [annotation] */
	__in  UINT SrcSubresource,
	/* [annotation] */
	__in  DXGI_FORMAT Format)
{
	 mOrigContext1->ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource,
		Format);
    mTextureUploads.Resolve(mOrigContext1, pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
}

STDMETHODIMP_(void) HackerContext::ExecuteCommandList(THIS_
	/* [annotation] */
	__in  ID3D11CommandList *pCommandList,
	BOOL RestoreContextState)
{
	InvalidateDrawOverrideBindings();
	if (G->deferred_contexts_enabled) {
        // Deferred Get methods cannot reveal the command list write set.
        // Invalidate conservatively at actual submission, not while recording.
        if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
            mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
            InvalidateResourceDataCaches();
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Execute(this, pCommandList);
		mOrigContext1->ExecuteCommandList(pCommandList, RestoreContextState);
		MarkFrameCommands();
		command_list_number++;
		if (!RestoreContextState && pCommandList)
			ResetTrackedShaders();
        mTextureUploads.Execute(mOrigContext1, pCommandList);
    }

	if (!RestoreContextState) {
		ResetTrackedInputLayout();
		// This is equivalent to calling ClearState() afterwards, so we
		// need to rebind the 3DMigoto resources now. See also
		// FinishCommandList's RestoreDeferredContextState:
		Bind3DMigotoResources();
	}
}

STDMETHODIMP_(void) HackerContext::HSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::HSSetShaderResources>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::HSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11HullShader *pHullShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11HullShader, &ID3D11DeviceContext::HSSetShader>
		(pHullShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedHullShaders,
		 G->mSelectedHullShader,
		 &mCurrentHullShader,
		 &mCurrentHullShaderHandle);
}

STDMETHODIMP_(void) HackerContext::HSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->HSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::HSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->HSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::DSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::DSSetShaderResources>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::DSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11DomainShader *pDomainShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11DomainShader, &ID3D11DeviceContext::DSSetShader>
		(pDomainShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedDomainShaders,
		 G->mSelectedDomainShader,
		 &mCurrentDomainShader,
		 &mCurrentDomainShaderHandle);
}

STDMETHODIMP_(void) HackerContext::DSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->DSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::DSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->DSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::CSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::CSSetShaderResources, true>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::CSSetUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - StartSlot)  UINT NumUAVs,
	/* [annotation] */
	__in_ecount(NumUAVs)  ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
	/* [annotation] */
	__in_ecount(NumUAVs)  const UINT *pUAVInitialCounts)
{
	if (ppUnorderedAccessViews) {
		// TODO: Record stats on unordered access view usage
		for (UINT i = 0; i < NumUAVs; ++i) {
			if (!ppUnorderedAccessViews[i])
				continue;
			// TODO: Record stats
		}
	}

	mOrigContext1->CSSetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::DeferredUavs(this, StartSlot, NumUAVs, ppUnorderedAccessViews);
}


// C++ function template of common code shared by all XXSetShader functions:
template <class ID3D11Shader,
	 void (__stdcall ID3D11DeviceContext::*OrigSetShader)(THIS_
			 ID3D11Shader *pShader,
			 ID3D11ClassInstance *const *ppClassInstances,
			 UINT NumClassInstances)
	 >
STDMETHODIMP_(void) HackerContext::SetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11Shader *pShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances,
	std::set<UINT64> *visitedShaders,
	UINT64 selectedShader,
	UINT64 *currentShaderHash,
	ID3D11Shader **currentShaderHandle)
{
	ID3D11Shader *repl_shader = pShader;

	// Always update the current shader handle no matter what so we can
	// reliably check if a shader of a given type is bound and for certain
	// types of old style filtering:
	*currentShaderHandle = pShader;

	if (pShader) {
		// Store as current shader. Need to do this even while
		// not hunting for ShaderOverride section in BeforeDraw
		// We also set the current shader hash, but as an optimization,
		// we skip the lookup if there are no ShaderOverride The
		// lookup/find takes measurable amounts of CPU time.
		//
		// grumble grumble this optimisation caught me out *TWICE* grumble grumble -DSS
		if (!G->mShaderOverrideMap.empty() || !shader_regex_groups.empty() || (G->hunting == HUNTING_MODE_ENABLED)) {
			ShaderMap::iterator i = lookup_shader_hash(pShader);
			if (i != G->mShaders.end()) {
				*currentShaderHash = i->second;
				LogDebug("  shader found: handle = %p, hash = %016I64x\n", *currentShaderHandle, *currentShaderHash);

				if ((G->hunting == HUNTING_MODE_ENABLED) && visitedShaders) {
					EnterCriticalSectionPretty(&G->mCriticalSection);
					visitedShaders->insert(i->second);
					LeaveCriticalSection(&G->mCriticalSection);
				}
			}
			else {
				*currentShaderHash = 0;
				LogDebug("  shader %p not found\n", pShader);
			}
		} else {
			// Not accurate, but if we have a bug where we
			// reference this at least make sure we don't use the
			// *wrong* hash
			*currentShaderHash = 0;
		}

		// If the shader has been live reloaded from ShaderFixes, use the new one
		// No longer conditional on G->hunting now that hunting may be soft enabled via key binding
		ShaderReloadMap::iterator it = lookup_reloaded_shader(pShader);
		if (it != G->mReloadedShaders.end() && it->second.replacement != NULL) {
			LogDebug("  shader replaced by: %p\n", it->second.replacement);

			// It might make sense to Release() the original shader, to recover memory on GPU
			//   -Bo3b
			// No - we're already not incrementing the refcount since we don't bind it, and if we
			// released the original it would mean the game has an invalid pointer and can crash.
			// I wouldn't worry too much about GPU memory usage beyond leaks - the driver has a
			// full virtual memory system and can swap rarely used resources out to system memory.
			// If we did want to do better here we could return a wrapper object when the game
			// creates the original shader, and manage original/replaced/reverted/etc from there.
			//   -DSS
			repl_shader = (ID3D11Shader*)it->second.replacement;
		}

		if (G->hunting == HUNTING_MODE_ENABLED) {
			// Replacement map.
			if (G->marking_mode == MarkingMode::ORIGINAL || !G->fix_enabled) {
				ShaderReplacementMap::iterator j = lookup_original_shader(pShader);
				if ((selectedShader == *currentShaderHash || !G->fix_enabled) && j != G->mOriginalShaders.end()) {
					repl_shader = (ID3D11Shader*)j->second;
				}
			}
		}

	} else {
		*currentShaderHash = 0;
	}

	// Call through to original XXSetShader, but pShader may have been replaced.
	(mOrigContext1->*OrigSetShader)(repl_shader, ppClassInstances, NumClassInstances);
}

STDMETHODIMP_(void) HackerContext::CSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11ComputeShader *pComputeShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11ComputeShader, &ID3D11DeviceContext::CSSetShader>
		(pComputeShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedComputeShaders,
		 G->mSelectedComputeShader,
		 &mCurrentComputeShader,
		 &mCurrentComputeShaderHandle);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::DeferredShader(this, pComputeShader);
}

STDMETHODIMP_(void) HackerContext::CSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->CSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::CSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->CSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::VSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->VSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::PSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->PSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::PSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11PixelShader **ppPixelShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->PSGetShader(ppPixelShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::PSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->PSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::VSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11VertexShader **ppVertexShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->VSGetShader(ppVertexShader, ppClassInstances, pNumClassInstances);

	// Todo: At GetShader, we need to return the original shader if it's been reloaded.
}

STDMETHODIMP_(void) HackerContext::PSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->PSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::IAGetInputLayout(THIS_
	/* [annotation] */
	__out  ID3D11InputLayout **ppInputLayout)
{
    if (!ppInputLayout)
        return;
    ID3D11InputLayout* original = nullptr;
    mOrigContext1->IAGetInputLayout(&original);
    if (mCurrentInputLayout && mCurrentInputLayout->GetOrigInputLayout() == original) {
        if (original)
            original->Release();
        mCurrentInputLayout->AddRef();
        *ppInputLayout = mCurrentInputLayout;
        return;
    }
    if (mCurrentInputLayout) {
        mCurrentInputLayout->Release();
        mCurrentInputLayout = nullptr;
    }
    *ppInputLayout = original;
}

STDMETHODIMP_(void) HackerContext::IAGetVertexBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  ID3D11Buffer **ppVertexBuffers,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  UINT *pStrides,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  UINT *pOffsets)
{
	 mOrigContext1->IAGetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
}

STDMETHODIMP_(void) HackerContext::IAGetIndexBuffer(THIS_
	/* [annotation] */
	__out_opt  ID3D11Buffer **pIndexBuffer,
	/* [annotation] */
	__out_opt  DXGI_FORMAT *Format,
	/* [annotation] */
	__out_opt  UINT *Offset)
{
	 mOrigContext1->IAGetIndexBuffer(pIndexBuffer, Format, Offset);
}

STDMETHODIMP_(void) HackerContext::GSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->GSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::GSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11GeometryShader **ppGeometryShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->GSGetShader(ppGeometryShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::IAGetPrimitiveTopology(THIS_
	/* [annotation] */
	__out  D3D11_PRIMITIVE_TOPOLOGY *pTopology)
{
	 mOrigContext1->IAGetPrimitiveTopology(pTopology);
}

STDMETHODIMP_(void) HackerContext::VSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->VSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::VSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->VSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::GetPredication(THIS_
	/* [annotation] */
	__out_opt  ID3D11Predicate **ppPredicate,
	/* [annotation] */
	__out_opt  BOOL *pPredicateValue)
{
	 mOrigContext1->GetPredication(ppPredicate, pPredicateValue);
}

STDMETHODIMP_(void) HackerContext::GSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->GSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::GSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->GSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::OMGetRenderTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
	/* [annotation] */
	__out_ecount_opt(NumViews)  ID3D11RenderTargetView **ppRenderTargetViews,
	/* [annotation] */
	__out_opt  ID3D11DepthStencilView **ppDepthStencilView)
{
	 mOrigContext1->OMGetRenderTargets(NumViews, ppRenderTargetViews, ppDepthStencilView);
}

STDMETHODIMP_(void) HackerContext::OMGetRenderTargetsAndUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumRTVs,
	/* [annotation] */
	__out_ecount_opt(NumRTVs)  ID3D11RenderTargetView **ppRenderTargetViews,
	/* [annotation] */
	__out_opt  ID3D11DepthStencilView **ppDepthStencilView,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT UAVStartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - UAVStartSlot)  UINT NumUAVs,
	/* [annotation] */
	__out_ecount_opt(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	 mOrigContext1->OMGetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, ppDepthStencilView,
		UAVStartSlot, NumUAVs, ppUnorderedAccessViews);
}

STDMETHODIMP_(void) HackerContext::OMGetBlendState(THIS_
	/* [annotation] */
	__out_opt  ID3D11BlendState **ppBlendState,
	/* [annotation] */
	__out_opt  FLOAT BlendFactor[4],
	/* [annotation] */
	__out_opt  UINT *pSampleMask)
{
	 mOrigContext1->OMGetBlendState(ppBlendState, BlendFactor, pSampleMask);
}

STDMETHODIMP_(void) HackerContext::OMGetDepthStencilState(THIS_
	/* [annotation] */
	__out_opt  ID3D11DepthStencilState **ppDepthStencilState,
	/* [annotation] */
	__out_opt  UINT *pStencilRef)
{
	 mOrigContext1->OMGetDepthStencilState(ppDepthStencilState, pStencilRef);
}

STDMETHODIMP_(void) HackerContext::SOGetTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppSOTargets)
{
	 mOrigContext1->SOGetTargets(NumBuffers, ppSOTargets);
}

STDMETHODIMP_(void) HackerContext::RSGetState(THIS_
	/* [annotation] */
	__out  ID3D11RasterizerState **ppRasterizerState)
{
	 mOrigContext1->RSGetState(ppRasterizerState);
}

STDMETHODIMP_(void) HackerContext::RSGetViewports(THIS_
	/* [annotation] */
	__inout /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumViewports,
	/* [annotation] */
	__out_ecount_opt(*pNumViewports)  D3D11_VIEWPORT *pViewports)
{
	 mOrigContext1->RSGetViewports(pNumViewports, pViewports);
}

STDMETHODIMP_(void) HackerContext::RSGetScissorRects(THIS_
	/* [annotation] */
	__inout /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumRects,
	/* [annotation] */
	__out_ecount_opt(*pNumRects)  D3D11_RECT *pRects)
{
	 mOrigContext1->RSGetScissorRects(pNumRects, pRects);
}

STDMETHODIMP_(void) HackerContext::HSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->HSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::HSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11HullShader **ppHullShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->HSGetShader(ppHullShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::HSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->HSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::HSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->HSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::DSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->DSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::DSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11DomainShader **ppDomainShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->DSGetShader(ppDomainShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::DSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->DSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::DSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->DSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::CSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->CSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::CSGetUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - StartSlot)  UINT NumUAVs,
	/* [annotation] */
	__out_ecount(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	 mOrigContext1->CSGetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews);
}

STDMETHODIMP_(void) HackerContext::CSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11ComputeShader **ppComputeShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->CSGetShader(ppComputeShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::CSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->CSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::CSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->CSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::ClearState(THIS)
{
	InvalidateDrawOverrideBindings();
	ResetTrackedShaders();
    AdvanceTextureMatchCall();
	ResetTrackedInputLayout();
	 mOrigContext1->ClearState();
	 if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		 Dx11Mcp::Provenance::DeferredClear(this);

	 // ClearState() will unbind StereoParams and IniParams, so we need to
	 // rebind them now:
	 Bind3DMigotoResources();
}

STDMETHODIMP_(void) HackerContext::Flush(THIS)
{
	 mOrigContext1->Flush();
}

STDMETHODIMP_(D3D11_DEVICE_CONTEXT_TYPE) HackerContext::GetType(THIS)
{
	return mOrigContext1->GetType();
}

STDMETHODIMP_(UINT) HackerContext::GetContextFlags(THIS)
{
	return mOrigContext1->GetContextFlags();
}

STDMETHODIMP HackerContext::FinishCommandList(THIS_
	BOOL RestoreDeferredContextState,
	/* [annotation] */
	__out_opt  ID3D11CommandList **ppCommandList)
{
	HRESULT ret = mOrigContext1->FinishCommandList(RestoreDeferredContextState, ppCommandList);
	if (SUCCEEDED(ret) && Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Finish(this, ppCommandList ? *ppCommandList : nullptr, RestoreDeferredContextState != FALSE);
    if (SUCCEEDED(ret)) mTextureUploads.Finish(ppCommandList ? *ppCommandList : nullptr);

	if (SUCCEEDED(ret) && !RestoreDeferredContextState) {
		ResetTrackedShaders();
		ResetTrackedInputLayout();
		// This is equivalent to calling ClearState() afterwards, so we
		// need to rebind the 3DMigoto resources now. See also
		// ExecuteCommandList's RestoreContextState:
		Bind3DMigotoResources();
	}

	return ret;
}


// -----------------------------------------------------------------------------------------------

template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews)>
void HackerContext::BindResources()
{
	if (!mHackerDevice) {
		LogInfo("  error querying device. Can't set INI parameters texture.\n");
		return;
	}

	// Clear a slot we previously bound if IniParams were removed or moved to another register.
	ID3D11ShaderResourceView *nullSrv = nullptr;
	if (mBoundIniParamsReg >= 0 &&
		(!mHackerDevice->mIniResourceView || mBoundIniParamsReg != G->IniParamsReg)) {
		(mOrigContext1->*OrigSetShaderResources)(mBoundIniParamsReg, 1, &nullSrv);
	}

	// Set constants from ini file if they exist
	if (mHackerDevice->mIniResourceView && G->IniParamsReg >= 0) {
		LogDebug("  adding ini constants as texture to shader resources in slot %i.\n", G->IniParamsReg);

		(mOrigContext1->*OrigSetShaderResources)(G->IniParamsReg, 1, &mHackerDevice->mIniResourceView);
	}
}

void HackerContext::Bind3DMigotoResources()
{
	const bool willBind = mHackerDevice && mHackerDevice->mIniResourceView && G->IniParamsReg >= 0;
	const bool willUnbind = mBoundIniParamsReg >= 0 && (!willBind || mBoundIniParamsReg != G->IniParamsReg);
	if (willBind || willUnbind) {
		InvalidateDrawOverrideBindings();
		// Third generation of binding the stereo resources. We used to do this
		// in the SetShader calls, but that was problematic in certain games
		// like Akiba's Trip that would unbind all resources between then and
		// the following draw call. We then did this in the draw/dispatch
		// calls, which was very succesful, but cost a few percent CPU time
		// which can add up to a significant drop in framerate in CPU bound
		// games.
		//
		// Our new strategy is to bind them when the context is created, then
		// make sure that they stay bound in the SetShaderResource() calls. We
		// do this after the SetHackerDevice call because we need mHackerDevice
		BindResources<&ID3D11DeviceContext::VSSetShaderResources>();
		BindResources<&ID3D11DeviceContext::HSSetShaderResources>();
		BindResources<&ID3D11DeviceContext::DSSetShaderResources>();
		BindResources<&ID3D11DeviceContext::GSSetShaderResources>();
		BindResources<&ID3D11DeviceContext::PSSetShaderResources>();
		BindResources<&ID3D11DeviceContext::CSSetShaderResources>();
	}
	if (mHackerDevice) {
		mBoundIniParamsGeneration = mHackerDevice->mIniParamsGeneration;
		mBoundIniParamsReg = willBind ? G->IniParamsReg : -1;
	}
}

void HackerContext::EnsureIniParams()
{
	if (!mHackerDevice)
		return;
	const uint64_t currentGen = G->iniParamsGeneration.load(std::memory_order_acquire);
	if (mBoundIniParamsGeneration == currentGen)
		return;

	CriticalSectionGuard(&G->mCriticalSection);
	const uint64_t lockedGen = G->iniParamsGeneration.load(std::memory_order_acquire);
	if (mHackerDevice->mIniParamsGeneration != lockedGen)
		mHackerDevice->CreateIniParamResources();
	if (mBoundIniParamsGeneration != mHackerDevice->mIniParamsGeneration)
		Bind3DMigotoResources();
}

void HackerContext::InitIniParams()
{
	D3D11_MAPPED_SUBRESOURCE mappedResource;
	HRESULT hr;

	// Only the immediate context is allowed to perform [Constants]
	// initialisation, as otherwise creating a deferred context could
	// clobber any changes since then. The only exception I can think of is
	// if a deferred context is created before the immediate context, but
	// an immediate context will have to be created before the frame ends
	// to execute that deferred context, so the worst case is that a
	// deferred context may run for one frame without the constants command
	// list being run. This situation is unlikely, and even if it does
	// happen is unlikely to cause any issues in practice, so let's not try
	// to do anything heroic to deal with it.
	if (mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
		LogInfo("BUG: InitIniParams called on a deferred context\n");
		DoubleBeepExit();
	}

	// The command list only changes ini params that are defined, but for
	// consistency we want all other ini params to be initialised as well:
	memset(G->iniParams.data(), 0, sizeof(DirectX::XMFLOAT4) * G->iniParams.size());

	// Update the IniParams resource on the GPU before executing the
	// [Constants] command list. This ensures that it does get updated,
	// even if the [Constants] command list doesn't initialise any IniParam
	// (to non-zero), and we do this first in case [Constants] runs any
	// custom shaders that may check IniParams. This is a bit wasteful
	// since in most cases we will update the resource twice in a row, and
	// the alternative is setting a flag to force update_params in the
	// [Constants] command list, but this is a cold path so a little extra
	// overhead won't matter and I don't want to forget about this if
	// further command list optimisations cause [Constants] to bail out
	// early and not consider update_params at all.
	if (mHackerDevice->mIniTexture) {
		hr = mOrigContext1->Map(mHackerDevice->mIniTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			memcpy(mappedResource.pData, G->iniParams.data(), sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
			mOrigContext1->Unmap(mHackerDevice->mIniTexture, 0);
			Profiling::iniparams_updates++;
		} else {
			LogInfo("InitIniParams: Map failed\n");
		}
	}

	// The command list will take care of initialising any non-zero values:
	RunCommandList(mHackerDevice, this, &G->constants_command_list, NULL, false);
	// We don't consider persistent globals set in the [Constants] pre
	// command list as making the user config file dirty, because this
	// command list includes the user config file's [Constants] itself.
	// We clear only the low bit here, so that this may be overridden if
	// an invalid value is found that is scheduled to be removed:
	G->user_config_dirty &= ~1;
	RunCommandList(mHackerDevice, this, &G->post_constants_command_list, NULL, true);

	// Only want to run [Constants] on initial load and config reload. In
	// some games we see additional DirectX devices & contexts being
	// created (e.g. this happens in DOAXVV when displaying any news) and
	// we don't want to re-run Constants at that time since it may reset
	// variables and resources back to default.
	//
	// This may also happen in some game's init paths if they create some
	// throwaway devices (e.g. to probe the system's capabilities) or
	// potentially due to some overlays or other 3rd party tools. In most
	// of those cases running [Constants] once at launch still should be
	// the preferred option so that variables don't get reset unexpectedly,
	// though it is conceivable that in some cases we might want to reinit
	// custom resources, shaders, discard caches and re-run [Constants] at
	// that time. That could simplify cases where we create a custom
	// resource on one device and later need it on another (which we now do
	// through on-demand inter-device transfers - which has some
	// limitations), but I might wait until we have a proven need for that.
	G->constants_run = true;
}

// This function makes sure that the StereoParams and IniParams resources
// remain pinned whenever the game assigns shader resources:
template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews), bool ComputeStage>
void HackerContext::SetShaderResources(UINT StartSlot, UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	InvalidateDrawOverrideBindings();
	ID3D11ShaderResourceView **override_srvs = NULL;

	if (!mHackerDevice)
		return;

	if (mHackerDevice->mIniResourceView && G->IniParamsReg >= 0) {
		if (NumViews > G->IniParamsReg - StartSlot) {
			LogDebug("  Game attempted to unbind IniParams, pinning in slot %i\n", G->IniParamsReg);
			if (!override_srvs) {
				override_srvs = new ID3D11ShaderResourceView*[NumViews];
				memcpy(override_srvs, ppShaderResourceViews, sizeof(ID3D11ShaderResourceView*) * NumViews);
			}
			override_srvs[G->IniParamsReg - StartSlot] = mHackerDevice->mIniResourceView;
		}
	}

	auto* views = override_srvs ? override_srvs : ppShaderResourceViews;
	(mOrigContext1->*OrigSetShaderResources)(StartSlot, NumViews, views);
	if constexpr (ComputeStage) {
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::DeferredSrvs(this, StartSlot, NumViews, views);
	}
	delete [] override_srvs;
}

// The rest of these methods are all the primary code for the tool, Direct3D calls that we override
// in order to replace or modify shaders.

STDMETHODIMP_(void) HackerContext::VSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11VertexShader *pVertexShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11VertexShader, &ID3D11DeviceContext::VSSetShader>
		(pVertexShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedVertexShaders,
		 G->mSelectedVertexShader,
		 &mCurrentVertexShader,
		 &mCurrentVertexShaderHandle);
}

STDMETHODIMP_(void) HackerContext::PSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::PSSetShaderResources>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::PSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11PixelShader *pPixelShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11PixelShader, &ID3D11DeviceContext::PSSetShader>
		(pPixelShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedPixelShaders,
		 G->mSelectedPixelShader,
		 &mCurrentPixelShader,
		 &mCurrentPixelShaderHandle);

	if (pPixelShader) {
		// Set custom depth texture. HackerDevice retains a reference, so the
		// captured value stays valid until it is replaced or the device is
		// released (F-112 A).
		if (mHackerDevice->mZBufferResourceView)
		{
			LogDebug("  adding Z buffer to shader resources in slot 126.\n");

			InvalidateDrawOverrideBindings();
			mOrigContext1->PSSetShaderResources(126, 1, &mHackerDevice->mZBufferResourceView);
		}
	}
}

STDMETHODIMP_(void) HackerContext::DrawIndexed(THIS_
	/* [annotation] */
	__in  UINT IndexCount,
	/* [annotation] */
	__in  UINT StartIndexLocation,
	/* [annotation] */
	__in  INT BaseVertexLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexed, 0, IndexCount, 0, BaseVertexLocation, StartIndexLocation, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(this, c.call_info);
		 mOrigContext1->DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::Draw(THIS_
	/* [annotation] */
	__in  UINT VertexCount,
	/* [annotation] */
	__in  UINT StartVertexLocation)
{
	DrawContext c = DrawContext(DrawCall::Draw, VertexCount, 0, 0, StartVertexLocation, 0, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		 mOrigContext1->Draw(VertexCount, StartVertexLocation);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::IASetIndexBuffer(THIS_
	/* [annotation] */
	__in_opt ID3D11Buffer *pIndexBuffer,
	/* [annotation] */
	__in DXGI_FORMAT Format,
	/* [annotation] */
	__in  UINT Offset)
{
	InvalidateDrawOverrideBindings();
	mOrigContext1->IASetIndexBuffer(pIndexBuffer, Format, Offset);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::DeferredIndex(this, pIndexBuffer, Format, Offset);

	// Register hash of index buffer for browsing in Shader Hunting Mode.
	if (G->hunting == HUNTING_MODE_ENABLED) {
		if (pIndexBuffer) {
			mCurrentIndexBuffer = GetResourceHash(pIndexBuffer);
			// When hunting, save this hash as a visited index buffer to cycle through.
			RegisterVisitedIndexBuffer(mCurrentIndexBuffer);
		} else {
			mCurrentIndexBuffer = 0;
		}
	}

	// Store raw binding for current index buffer. Usage:
	// 1. For index buffer region hashes support in Shader Hunting Mode (to calculate region hash in BeforeDraw, with its draw context).
	// 2. For implicit index buffer tracking (to call IASetIndexBuffer in BeforeDraw of next draws without IB explicitly set).
	if (G->track_region_hashes || G->track_implicit_index_buffers) {
		mCurrentIndexBufferBinding.buffer = pIndexBuffer;
		mCurrentIndexBufferBinding.format = Format;
		mCurrentIndexBufferBinding.offset = Offset;
		mCurrentIndexBufferBinding.is_explicit = true;
	}
}

STDMETHODIMP_(void) HackerContext::DrawIndexedInstanced(THIS_
	/* [annotation] */
	__in  UINT IndexCountPerInstance,
	/* [annotation] */
	__in  UINT InstanceCount,
	/* [annotation] */
	__in  UINT StartIndexLocation,
	/* [annotation] */
	__in  INT BaseVertexLocation,
	/* [annotation] */
	__in  UINT StartInstanceLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexedInstanced, 0, IndexCountPerInstance, InstanceCount, BaseVertexLocation, StartIndexLocation, StartInstanceLocation, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(this, c.call_info);
		mOrigContext1->DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation,
		BaseVertexLocation, StartInstanceLocation);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawInstanced(THIS_
	/* [annotation] */
	__in  UINT VertexCountPerInstance,
	/* [annotation] */
	__in  UINT InstanceCount,
	/* [annotation] */
	__in  UINT StartVertexLocation,
	/* [annotation] */
	__in  UINT StartInstanceLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawInstanced, VertexCountPerInstance, 0, InstanceCount, StartVertexLocation, 0, StartInstanceLocation, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		mOrigContext1->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::VSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	SetShaderResources<&ID3D11DeviceContext::VSSetShaderResources>(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::OMSetRenderTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
	/* [annotation] */
	__in_ecount_opt(NumViews) ID3D11RenderTargetView *const *ppRenderTargetViews,
	/* [annotation] */
	__in_opt ID3D11DepthStencilView *pDepthStencilView)
{
	Profiling::State profiling_state;

	if (G->hunting == HUNTING_MODE_ENABLED) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
			mCurrentRenderTargets.clear();
			mCurrentDepthTarget = NULL;
			mCurrentPSNumUAVs = 0;
		LeaveCriticalSection(&G->mCriticalSection);

		if (G->DumpUsage) {
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				Profiling::start(&profiling_state);

			if (ppRenderTargetViews) {
				for (UINT i = 0; i < NumViews; ++i) {
					if (!ppRenderTargetViews[i])
						continue;
					RecordRenderTargetInfo(ppRenderTargetViews[i], i);
				}
			}

			RecordDepthStencil(pDepthStencilView);

			if (Profiling::mode == Profiling::Mode::SUMMARY)
				Profiling::end(&profiling_state, &Profiling::stat_overhead);
		}
	}

	mOrigContext1->OMSetRenderTargets(NumViews, ppRenderTargetViews, pDepthStencilView);
}

STDMETHODIMP_(void) HackerContext::OMSetRenderTargetsAndUnorderedAccessViews(THIS_
	/* [annotation] */
	__in  UINT NumRTVs,
	/* [annotation] */
	__in_ecount_opt(NumRTVs) ID3D11RenderTargetView *const *ppRenderTargetViews,
	/* [annotation] */
	__in_opt ID3D11DepthStencilView *pDepthStencilView,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT UAVStartSlot,
	/* [annotation] */
	__in  UINT NumUAVs,
	/* [annotation] */
	__in_ecount_opt(NumUAVs) ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
	/* [annotation] */
	__in_ecount_opt(NumUAVs)  const UINT *pUAVInitialCounts)
{
	Profiling::State profiling_state;

	if (G->hunting == HUNTING_MODE_ENABLED) {
		EnterCriticalSectionPretty(&G->mCriticalSection);

		if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
			mCurrentRenderTargets.clear();
			mCurrentDepthTarget = NULL;
			if (G->DumpUsage) {
				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::start(&profiling_state);

				if (ppRenderTargetViews) {
					for (UINT i = 0; i < NumRTVs; ++i) {
						if (ppRenderTargetViews[i])
							RecordRenderTargetInfo(ppRenderTargetViews[i], i);
					}
				}
				RecordDepthStencil(pDepthStencilView);

				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::end(&profiling_state, &Profiling::stat_overhead);
			}
		}

		if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) {
			mCurrentPSUAVStartSlot = UAVStartSlot;
			mCurrentPSNumUAVs = NumUAVs;
			// TODO: Record UAV stats
		}

		LeaveCriticalSection(&G->mCriticalSection);
	}

	mOrigContext1->OMSetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, pDepthStencilView,
		UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
}

STDMETHODIMP_(void) HackerContext::DrawAuto(THIS)
{
	DrawContext c = DrawContext(DrawCall::DrawAuto, 0, 0, 0, 0, 0, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		mOrigContext1->DrawAuto();
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawIndexedInstancedIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexedInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs, AlignedByteOffsetForArgs);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		if (G->analyse_frame)
			FrameAnalysisDumpIndexedIndirectArgs(pBufferForArgs, AlignedByteOffsetForArgs);
		if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
			Dx11Mcp::Provenance::Draw(this, c.call_info);
		mOrigContext1->DrawIndexedInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawInstancedIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DrawContext c = DrawContext(DrawCall::DrawInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs, AlignedByteOffsetForArgs);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info);
        InvalidatePipelineResourceDataCaches(mOrigContext1, false);
		mOrigContext1->DrawInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
		if (Dx11Mcp::capture_armed.load(std::memory_order_relaxed))
			Dx11Mcp::OnDraw(this, c.call_info, false, true);
    }
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::ClearRenderTargetView(THIS_
	/* [annotation] */
	__in  ID3D11RenderTargetView *pRenderTargetView,
	/* [annotation] */
	__in  const FLOAT ColorRGBA[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_rtv_command_list, pRenderTargetView, false);
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateViewResourceDataCacheForWrite(pRenderTargetView);
	mOrigContext1->ClearRenderTargetView(pRenderTargetView, ColorRGBA);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ViewWrite(this, pRenderTargetView, nullptr, 0, "ClearRenderTargetView", false);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_rtv_command_list, pRenderTargetView, true);
}


// -----------------------------------------------------------------------------
// Sort of HackerContext1
//	Requires Win7 Platform Update

// Hierarchy:
//  HackerContext <- ID3D11DeviceContext1 <- ID3D11DeviceContext <- ID3D11DeviceChild <- IUnknown


void STDMETHODCALLTYPE HackerContext::CopySubresourceRegion1(
	/* [annotation] */
	_In_  ID3D11Resource *pDstResource,
	/* [annotation] */
	_In_  UINT DstSubresource,
	/* [annotation] */
	_In_  UINT DstX,
	/* [annotation] */
	_In_  UINT DstY,
	/* [annotation] */
	_In_  UINT DstZ,
	/* [annotation] */
	_In_  ID3D11Resource *pSrcResource,
	/* [annotation] */
	_In_  UINT SrcSubresource,
	/* [annotation] */
	_In_opt_  const D3D11_BOX *pSrcBox,
	/* [annotation] */
	_In_  UINT CopyFlags)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pDstResource);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Copy(this, pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource,
			SrcSubresource, pSrcBox, "CopySubresourceRegion1", CopyFlags);
	mOrigContext1->CopySubresourceRegion1(pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox, CopyFlags);
    mTextureUploads.CopyRegion(mOrigContext1, pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox, CopyFlags, true);
}

void STDMETHODCALLTYPE HackerContext::UpdateSubresource1(
	/* [annotation] */
	_In_  ID3D11Resource *pDstResource,
	/* [annotation] */
	_In_  UINT DstSubresource,
	/* [annotation] */
	_In_opt_  const D3D11_BOX *pDstBox,
	/* [annotation] */
	_In_  const void *pSrcData,
	/* [annotation] */
	_In_  UINT SrcRowPitch,
	/* [annotation] */
	_In_  UINT SrcDepthPitch,
	/* [annotation] */
	_In_  UINT CopyFlags)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pDstResource);

	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Update(this, pDstResource, DstSubresource, pDstBox, pSrcData, true, CopyFlags);
	mOrigContext1->UpdateSubresource1(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
    if (pSrcData) mTextureUploads.Update(mOrigContext1, pDstResource, DstSubresource, pDstBox, (CopyFlags & D3D11_COPY_DISCARD) != 0);

	// TODO: Track resource hash updates
}


void STDMETHODCALLTYPE HackerContext::DiscardResource(
	/* [annotation] */
	_In_  ID3D11Resource *pResource)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateResourceDataCacheForWrite(pResource);
	mOrigContext1->DiscardResource(pResource);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::Discard(this, pResource);
}

void STDMETHODCALLTYPE HackerContext::DiscardView(
	/* [annotation] */
	_In_  ID3D11View *pResourceView)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateViewResourceDataCacheForWrite(pResourceView);
	mOrigContext1->DiscardView(pResourceView);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ViewWrite(this, pResourceView, nullptr, 0, "DiscardView", true);
}


void STDMETHODCALLTYPE HackerContext::VSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->VSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::HSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->HSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::DSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->DSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::GSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->GSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::PSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->PSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::CSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->CSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::VSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->VSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::HSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->HSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::DSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->DSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::GSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->GSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::PSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->PSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::CSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->CSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


namespace {
// A state object owns its native shader bindings. The game shader may be a
// different object when ShaderRegex, live reload or hunting substituted it.
// Save just those aliases on the state itself. The pointers are registry keys,
// never owning references, and are checked again against the restored binding.
constexpr GUID contextShaderAliasesId = {0xaf78016e, 0x8de1, 0x48a1, {0x9d, 0xb3, 0x7f, 0xe1, 0xd4, 0xd8, 0x8d, 0x83}};
struct ContextShaderAlias {
	ID3D11DeviceChild *native;
	ID3D11DeviceChild *game;
	UINT64 hash;

	static ContextShaderAlias Capture(ID3D11DeviceChild *native, ID3D11DeviceChild *game)
	{
		if (!game || !native || native == game)
			return {};
		CriticalSectionGuard(&G->mCriticalSection);
		const auto registered = G->mShaders.find(game);
		if (registered == G->mShaders.end())
			return {};
		const auto replacement = G->mReloadedShaders.find(game);
		const auto original = G->mOriginalShaders.find(game);
		if ((replacement != G->mReloadedShaders.end() && replacement->second.replacement == native) ||
			(original != G->mOriginalShaders.end() && original->second == native))
			return {native, game, registered->second};
		return {};
	}

	template<typename Shader>
	void Restore(Shader *bound, Shader *&logical, UINT64& logicalHash) const
	{
		logical = bound;
		logicalHash = 0;
		if (!bound)
			return;
		CriticalSectionGuard(&G->mCriticalSection);
		if (bound == native) {
			const auto original = G->mShaders.find(game);
			if (original != G->mShaders.end() && original->second == hash) {
				logical = static_cast<Shader*>(game);
				logicalHash = hash;
				return;
			}
		}
		const auto registered = G->mShaders.find(bound);
		if (registered != G->mShaders.end())
			logicalHash = registered->second;
	}
};
}

void STDMETHODCALLTYPE HackerContext::SwapDeviceContextState(
	/* [annotation] */
	_In_  ID3DDeviceContextState *pState,
	/* [annotation] */
	_Out_opt_  ID3DDeviceContextState **ppPreviousState)
{
	if (!pState || mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
		mOrigContext1->SwapDeviceContextState(pState, ppPreviousState);
		return;
	}

	auto visitShaders = [&](auto visit) {
		size_t index = 0;
		auto stage = [&](auto get, auto& game, UINT64& hash) {
			using Shader = std::remove_pointer_t<std::decay_t<decltype(game)>>;
			auto readBinding = [&] {
				Microsoft::WRL::ComPtr<Shader> native;
				(mOrigContext1->*get)(native.GetAddressOf(), nullptr, nullptr);
				return native;
			};
			visit(index++, readBinding, game, hash);
		};
		stage(&ID3D11DeviceContext::VSGetShader, mCurrentVertexShaderHandle, mCurrentVertexShader);
		stage(&ID3D11DeviceContext::HSGetShader, mCurrentHullShaderHandle, mCurrentHullShader);
		stage(&ID3D11DeviceContext::DSGetShader, mCurrentDomainShaderHandle, mCurrentDomainShader);
		stage(&ID3D11DeviceContext::GSGetShader, mCurrentGeometryShaderHandle, mCurrentGeometryShader);
		stage(&ID3D11DeviceContext::PSGetShader, mCurrentPixelShaderHandle, mCurrentPixelShader);
		stage(&ID3D11DeviceContext::CSGetShader, mCurrentComputeShaderHandle, mCurrentComputeShader);
	};
	ContextShaderAlias outgoing[6]{};
	bool hasAliases = false;
	visitShaders([&](size_t i, auto readBinding, auto* game, UINT64) {
		if (game) {
			outgoing[i] = ContextShaderAlias::Capture(readBinding().Get(), game);
			hasAliases |= outgoing[i].game != nullptr;
		}
	});

	Microsoft::WRL::ComPtr<ID3DDeviceContextState> previous;
	mOrigContext1->SwapDeviceContextState(pState, previous.GetAddressOf());
	if (ppPreviousState)
		*ppPreviousState = nullptr;
	if (!previous)
		return;
	HRESULT hr = previous->SetPrivateData(contextShaderAliasesId, hasAliases ? sizeof(outgoing) : 0,
		hasAliases ? outgoing : nullptr);
	if (FAILED(hr) && hasAliases) {
		previous->SetPrivateData(contextShaderAliasesId, 0, nullptr);
		LogInfo("Could not save shader identities on D3D11 context state: 0x%08x\n", hr);
	}
	if (ppPreviousState)
		*ppPreviousState = previous.Detach();

	ContextShaderAlias incoming[6]{};
	UINT size = sizeof(incoming);
	if (FAILED(pState->GetPrivateData(contextShaderAliasesId, &size, incoming)) || size != sizeof(incoming))
		memset(incoming, 0, sizeof(incoming));
	visitShaders([&](size_t i, auto readBinding, auto& game, UINT64& hash) {
		incoming[i].Restore(readBinding().Get(), game, hash);
	});
	InvalidateDrawOverrideBindings();
	AdvanceTextureMatchCall();

	// If a game or overlay creates separate context state objects we won't
	// have had a chance to bind the 3DMigoto resources when it was
	// first created, so do so now:
	mBoundIniParamsReg = -1;
	Bind3DMigotoResources();
}


void STDMETHODCALLTYPE HackerContext::ClearView(
	/* [annotation] */
	_In_  ID3D11View *pView,
	/* [annotation] */
	_In_  const FLOAT Color[4],
	/* [annotation] */
	_In_reads_opt_(NumRects)  const D3D11_RECT *pRect,
	UINT NumRects)
{
	// TODO: Add a command list here, but we probably actualy want to call
	// the existing RTV / DSV / UAV clear command lists instead for
	// compatibility with engines that might use this if the feature level
	// is high enough, and the others if it is not.
	mOrigContext1->ClearView(pView, Color, pRect, NumRects);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ViewWrite(this, pView, pRect, NumRects, "ClearView", false);
}


void STDMETHODCALLTYPE HackerContext::DiscardView1(
	/* [annotation] */
	_In_  ID3D11View *pResourceView,
	/* [annotation] */
	_In_reads_opt_(NumRects)  const D3D11_RECT *pRects,
	UINT NumRects)
{
    if (G->cache_resource_data.load(std::memory_order_relaxed) != DataCacheBindFlags::INVALID &&
        mOrigContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        InvalidateViewResourceDataCacheForWrite(pResourceView);
	mOrigContext1->DiscardView1(pResourceView, pRects, NumRects);
	if (Dx11Mcp::Provenance::Armed.load(std::memory_order_relaxed))
		Dx11Mcp::Provenance::ViewWrite(this, pResourceView, pRects, NumRects, "DiscardView1", true);
}

#include "SSMTContextExtensions.inl"
