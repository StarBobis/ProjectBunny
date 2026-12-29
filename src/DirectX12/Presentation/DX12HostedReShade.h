#pragma once

// Hosted ReShade effect runtime for D3D12 (shared lifecycle with DX11).
// Activated only when both GIMI_HOSTED_RESHADE_DLL and GIMI_HOSTED_RESHADE_CONFIG
// environment variables are configured by the launcher/host (e.g. SSMT4).

#include "DX12SwapChainQueues.h"
#include "HostedReShadeRuntime.h"

#include <d3d12.h>
#include <cstddef>
#include <string>

struct DX12HostedReShadeBackend
{
	using SwapChainType = IDXGISwapChain;
	using ContextType = std::nullptr_t;
	static constexpr uint32_t kReShadeApi = migoto::kReShadeD3D12Api;

	static bool AcquireResources(IDXGISwapChain *swapChain, std::nullptr_t,
		void **outDevice, void **outQueue)
	{
		ID3D12Device *device = nullptr;
		const HRESULT deviceHr = swapChain->GetDevice(IID_PPV_ARGS(&device));
		if (FAILED(deviceHr) || device == nullptr) {
			DX12_LOG_WARNING("DX12HostedReShade",
				"\"event\":\"get_device_failed\",\"hr\":\"0x%lx\"",
				static_cast<unsigned long>(deviceHr));
			return false;
		}
		ID3D12CommandQueue *queue = DX12SwapChainQueues::Acquire(swapChain);
		if (queue == nullptr) {
			device->Release();
			DX12_LOG_WARNING("DX12HostedReShade", "\"event\":\"missing_command_queue\"");
			return false;
		}
		*outDevice = device;
		*outQueue = queue;
		return true;
	}

	static void ReleaseResources(void *opaqueDevice, void *opaqueQueue) noexcept
	{
		if (opaqueQueue != nullptr)
			static_cast<ID3D12CommandQueue *>(opaqueQueue)->Release();
		if (opaqueDevice != nullptr)
			static_cast<ID3D12Device *>(opaqueDevice)->Release();
	}

	static void OnLoadFailed(const std::string &dllUtf8, DWORD error)
	{
		DX12_LOG_WARNING("DX12HostedReShade",
			"\"event\":\"load_failed\",\"dll\":\"%s\",\"error\":%lu",
			dllUtf8.c_str(), error);
	}

	static void OnMissingExports(const std::string &)
	{
		DX12_LOG_WARNING("DX12HostedReShade", "\"event\":\"missing_exports\"");
	}

	static void OnHdr10Metadata(HRESULT csHr)
	{
		DX12_LOG("DX12HostedReShade",
			"\"event\":\"hdr10_metadata\",\"ok\":%s,\"hr\":\"0x%lx\"",
			SUCCEEDED(csHr) ? "true" : "false", static_cast<unsigned long>(csHr));
	}

	static void OnInitFailed(const std::string &configUtf8)
	{
		DX12_LOG_WARNING("DX12HostedReShade",
			"\"event\":\"init_failed\",\"config\":\"%s\"", configUtf8.c_str());
	}

	static void OnInitialized(IDXGISwapChain *swapChain, const std::string &configUtf8)
	{
		DX12_LOG("DX12HostedReShade",
			"\"event\":\"initialized\",\"swapchain\":\"%p\",\"config\":\"%s\"",
			swapChain, configUtf8.c_str());
	}
};

class DX12HostedReShadeRuntime
{
public:
	using CreateEffectRuntimeFn = migoto::ReShadeCreateEffectRuntimeFn;
	using DestroyEffectRuntimeFn = migoto::ReShadeDestroyEffectRuntimeFn;
	using UpdateAndPresentEffectRuntimeFn = migoto::ReShadeUpdateAndPresentEffectRuntimeFn;
	using TestHooks = migoto::HostedReShadeTestHooks;

	static constexpr uint32_t kReShadeD3D12Api = migoto::kReShadeD3D12Api;
	static constexpr GUID kReShadeSwapChainColorSpaceKey = migoto::kReShadeSwapChainColorSpaceKey;

	static DX12HostedReShadeRuntime &Instance()
	{
		static DX12HostedReShadeRuntime runtime;
		return runtime;
	}

	static bool Enabled()
	{
		if (Instance().mHost.HasTestHooks())
			return true;
		return migoto::HostedReShadeEnvConfigured();
	}

	static void SetTestHooks(const TestHooks *hooks)
	{
		Instance().mHost.SetTestHooks(hooks);
	}

	void Present(IDXGISwapChain *swapChain)
	{
		if (!swapChain || !Enabled())
			return;
		mHost.Present(swapChain, nullptr);
	}

	void Reset()
	{
		mHost.Reset();
	}

	void ResetIfSwapChain(IDXGISwapChain *swapChain)
	{
		mHost.ResetIfSwapChain(swapChain);
	}

	bool IsActiveForSwapChain(IDXGISwapChain *swapChain)
	{
		return mHost.IsActiveForSwapChain(swapChain);
	}

private:
	migoto::HostedReShadeHost<DX12HostedReShadeBackend> mHost;
};
