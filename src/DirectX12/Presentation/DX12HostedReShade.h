#pragma once

// Hosted ReShade effect runtime for D3D12 (parity with DX11 GimiHostedReShadeRuntime).
// Activated only when both GIMI_HOSTED_RESHADE_DLL and GIMI_HOSTED_RESHADE_CONFIG
// environment variables are configured by the launcher/host (e.g. SSMT4).

#include "DX12SwapChainQueues.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class DX12HostedReShadeRuntime
{
public:
	using CreateEffectRuntimeFn = bool (*)(uint32_t api, void *opaqueDevice,
		void *opaqueCommandQueue, void *opaqueSwapChain, const char *configPath,
		void **outRuntime);
	using DestroyEffectRuntimeFn = void (*)(void *runtime);
	using UpdateAndPresentEffectRuntimeFn = void (*)(void *runtime);

	static constexpr uint32_t kReShadeD3D12Api = 0xc000;
	static constexpr GUID kReShadeSwapChainColorSpaceKey =
		{ 0x18b57e4, 0x1493, 0x4953, { 0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5 } };

	static DX12HostedReShadeRuntime &Instance()
	{
		static DX12HostedReShadeRuntime runtime;
		return runtime;
	}

	static bool Enabled()
	{
		if (sOverrideHooks.create != nullptr)
			return true;
		return GetEnvironmentVariableW(L"GIMI_HOSTED_RESHADE_DLL", nullptr, 0) > 1 &&
			GetEnvironmentVariableW(L"GIMI_HOSTED_RESHADE_CONFIG", nullptr, 0) > 1;
	}

	struct TestHooks
	{
		CreateEffectRuntimeFn create = nullptr;
		DestroyEffectRuntimeFn destroy = nullptr;
		UpdateAndPresentEffectRuntimeFn updateAndPresent = nullptr;
		std::string configPath;
	};

	static void SetTestHooks(const TestHooks *hooks)
	{
		DX12HostedReShadeRuntime &inst = Instance();
		std::lock_guard<std::mutex> lock(inst.mMutex);
		inst.ResetLocked();
		if (hooks)
			sOverrideHooks = *hooks;
		else
			sOverrideHooks = TestHooks{};
	}

	void Present(IDXGISwapChain *swapChain)
	{
		if (!swapChain || !Enabled())
			return;
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSwapChain != nullptr && mSwapChain != swapChain)
			ResetLocked();
		mSwapChain = swapChain;
		if (mRuntime == nullptr && !mInitializationFailed)
			InitializeLocked(swapChain);
		if (mRuntime != nullptr && mUpdateAndPresent != nullptr)
			mUpdateAndPresent(mRuntime);
	}

	void Reset()
	{
		std::lock_guard<std::mutex> lock(mMutex);
		ResetLocked();
	}

	void ResetIfSwapChain(IDXGISwapChain *swapChain)
	{
		if (!swapChain)
			return;
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSwapChain == swapChain)
			ResetLocked();
	}

	bool IsActiveForSwapChain(IDXGISwapChain *swapChain)
	{
		std::lock_guard<std::mutex> lock(mMutex);
		return swapChain && mSwapChain == swapChain && mRuntime != nullptr;
	}

private:
	static std::wstring GetEnvValue(const wchar_t *name)
	{
		const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
		if (required == 0)
			return std::wstring();
		std::vector<wchar_t> value(required);
		const DWORD copied = GetEnvironmentVariableW(name, value.data(), required);
		if (copied == 0 || copied >= required)
			return std::wstring();
		return std::wstring(value.data(), copied);
	}

	static std::string ToUtf8(const std::wstring &value)
	{
		if (value.empty())
			return std::string();
		const int required = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
			nullptr, 0, nullptr, nullptr);
		if (required <= 1)
			return std::string();
		std::string result(static_cast<size_t>(required), '\0');
		WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, result.data(), required,
			nullptr, nullptr);
		result.resize(static_cast<size_t>(required - 1));
		return result;
	}

	void InitializeLocked(IDXGISwapChain *swapChain)
	{
		CreateEffectRuntimeFn create = nullptr;
		std::string utf8Config;
		if (sOverrideHooks.create != nullptr) {
			create = sOverrideHooks.create;
			mDestroy = sOverrideHooks.destroy;
			mUpdateAndPresent = sOverrideHooks.updateAndPresent;
			utf8Config = sOverrideHooks.configPath;
		} else {
			const std::wstring dllPath = GetEnvValue(L"GIMI_HOSTED_RESHADE_DLL");
			const std::wstring configPath = GetEnvValue(L"GIMI_HOSTED_RESHADE_CONFIG");
			if (dllPath.empty() || configPath.empty()) {
				mInitializationFailed = true;
				return;
			}
			SetEnvironmentVariableW(L"RESHADE_DISABLE_GRAPHICS_HOOK", L"1");
			if (mModule == nullptr)
				mModule = LoadLibraryW(dllPath.c_str());
			if (mModule == nullptr) {
				mInitializationFailed = true;
				DX12_LOG_WARNING("DX12HostedReShade",
					"\"event\":\"load_failed\",\"dll\":\"%s\",\"error\":%lu",
					ToUtf8(dllPath).c_str(), GetLastError());
				return;
			}
			create = reinterpret_cast<CreateEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeCreateEffectRuntime"));
			mDestroy = reinterpret_cast<DestroyEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeDestroyEffectRuntime"));
			mUpdateAndPresent = reinterpret_cast<UpdateAndPresentEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeUpdateAndPresentEffectRuntime"));
			utf8Config = ToUtf8(configPath);
		}
		if (create == nullptr || mDestroy == nullptr || mUpdateAndPresent == nullptr) {
			mInitializationFailed = true;
			DX12_LOG_WARNING("DX12HostedReShade", "\"event\":\"missing_exports\"");
			return;
		}

		ID3D12Device *device = nullptr;
		const HRESULT deviceHr = swapChain->GetDevice(IID_PPV_ARGS(&device));
		if (FAILED(deviceHr) || device == nullptr) {
			mInitializationFailed = true;
			DX12_LOG_WARNING("DX12HostedReShade",
				"\"event\":\"get_device_failed\",\"hr\":\"0x%lx\"",
				static_cast<unsigned long>(deviceHr));
			return;
		}
		ID3D12CommandQueue *queue = DX12SwapChainQueues::Acquire(swapChain);
		if (queue == nullptr) {
			device->Release();
			mInitializationFailed = true;
			DX12_LOG_WARNING("DX12HostedReShade", "\"event\":\"missing_command_queue\"");
			return;
		}

		DXGI_SWAP_CHAIN_DESC swapDesc = {};
		if (SUCCEEDED(swapChain->GetDesc(&swapDesc)) &&
			swapDesc.BufferDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
			const DXGI_COLOR_SPACE_TYPE colorSpace =
				DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			const HRESULT csHr = swapChain->SetPrivateData(
				kReShadeSwapChainColorSpaceKey, sizeof(colorSpace), &colorSpace);
			DX12_LOG("DX12HostedReShade",
				"\"event\":\"hdr10_metadata\",\"ok\":%s,\"hr\":\"0x%lx\"",
				SUCCEEDED(csHr) ? "true" : "false", static_cast<unsigned long>(csHr));
		}

		const bool created = create(
			kReShadeD3D12Api, device, queue, swapChain, utf8Config.c_str(), &mRuntime);
		queue->Release();
		device->Release();
		if (!created || mRuntime == nullptr) {
			mRuntime = nullptr;
			mInitializationFailed = true;
			DX12_LOG_WARNING("DX12HostedReShade",
				"\"event\":\"init_failed\",\"config\":\"%s\"", utf8Config.c_str());
			return;
		}
		DX12_LOG("DX12HostedReShade",
			"\"event\":\"initialized\",\"swapchain\":\"%p\",\"config\":\"%s\"",
			swapChain, utf8Config.c_str());
	}

	void ResetLocked()
	{
		if (mRuntime != nullptr && mDestroy != nullptr)
			mDestroy(mRuntime);
		mRuntime = nullptr;
		mSwapChain = nullptr;
		mInitializationFailed = false;
	}

	inline static TestHooks sOverrideHooks;
	std::mutex mMutex;
	HMODULE mModule = nullptr;
	IDXGISwapChain *mSwapChain = nullptr;
	void *mRuntime = nullptr;
	DestroyEffectRuntimeFn mDestroy = nullptr;
	UpdateAndPresentEffectRuntimeFn mUpdateAndPresent = nullptr;
	bool mInitializationFailed = false;
};
