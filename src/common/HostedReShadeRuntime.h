#pragma once

// Shared non-virtual hosted ReShade effect runtime lifecycle for DX11 & DX12.
// Activated only when both GIMI_HOSTED_RESHADE_DLL and GIMI_HOSTED_RESHADE_CONFIG
// environment variables are configured (or explicit TestHooks are installed).

#include <dxgi1_4.h>
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

namespace migoto {

using ReShadeCreateEffectRuntimeFn = bool (*)(std::uint32_t api, void *opaqueDevice,
	void *opaqueCommandQueue, void *opaqueSwapChain, const char *configPath,
	void **outRuntime);
using ReShadeDestroyEffectRuntimeFn = void (*)(void *runtime);
using ReShadeUpdateAndPresentEffectRuntimeFn = void (*)(void *runtime);

inline constexpr std::uint32_t kReShadeD3D11Api = 0xb000u;
inline constexpr std::uint32_t kReShadeD3D12Api = 0xc000u;
inline constexpr GUID kReShadeSwapChainColorSpaceKey =
	{ 0x18b57e4, 0x1493, 0x4953, { 0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5 } };

struct HostedReShadeTestHooks
{
	ReShadeCreateEffectRuntimeFn create = nullptr;
	ReShadeDestroyEffectRuntimeFn destroy = nullptr;
	ReShadeUpdateAndPresentEffectRuntimeFn updateAndPresent = nullptr;
	std::string configPath;
};

inline bool HostedReShadeEnvConfigured() noexcept
{
	return GetEnvironmentVariableW(L"GIMI_HOSTED_RESHADE_DLL", nullptr, 0) > 1 &&
		GetEnvironmentVariableW(L"GIMI_HOSTED_RESHADE_CONFIG", nullptr, 0) > 1;
}

// Cached fast path for Present callers when launcher env vars are static for
// the lifetime of the process (zero syscalls on Present when disabled).
inline bool HostedReShadeEnvConfiguredCached() noexcept
{
	static const bool enabled = HostedReShadeEnvConfigured();
	return enabled;
}

inline std::wstring ReadHostedReShadeEnv(const wchar_t *name)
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

inline std::string HostedReShadeWideToUtf8(const std::wstring &value)
{
	if (value.empty())
		return std::string();
	const int required = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
		nullptr, 0, nullptr, nullptr);
	if (required <= 1)
		return std::string();
	std::string result(static_cast<std::size_t>(required), '\0');
	WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, result.data(), required,
		nullptr, nullptr);
	result.resize(static_cast<std::size_t>(required - 1));
	return result;
}

template <typename Backend>
class HostedReShadeHost
{
public:
	using SwapChainType = typename Backend::SwapChainType;
	using ContextType = typename Backend::ContextType;

	void Present(SwapChainType *swapChain, ContextType context)
	{
		if (swapChain == nullptr)
			return;
		if constexpr (!std::is_same_v<ContextType, std::nullptr_t>) {
			if (context == nullptr)
				return;
		}
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSwapChain != nullptr && mSwapChain != swapChain)
			ResetLocked();
		mSwapChain = swapChain;
		if (mRuntime == nullptr && !mInitializationFailed)
			InitializeLocked(swapChain, context);
		if (mRuntime != nullptr && mUpdateAndPresent != nullptr)
			mUpdateAndPresent(mRuntime);
	}

	void Reset()
	{
		std::lock_guard<std::mutex> lock(mMutex);
		ResetLocked();
	}

	void ResetIfSwapChain(SwapChainType *swapChain)
	{
		if (swapChain == nullptr)
			return;
		std::lock_guard<std::mutex> lock(mMutex);
		if (mSwapChain == swapChain)
			ResetLocked();
	}

	bool IsActiveForSwapChain(SwapChainType *swapChain)
	{
		std::lock_guard<std::mutex> lock(mMutex);
		return swapChain != nullptr && mSwapChain == swapChain && mRuntime != nullptr;
	}

	void SetTestHooks(const HostedReShadeTestHooks *hooks)
	{
		std::lock_guard<std::mutex> lock(mMutex);
		ResetLocked();
		if (hooks != nullptr) {
			mTestHooks = *hooks;
			mHasTestHooks.store(hooks->create != nullptr, std::memory_order_release);
		} else {
			mTestHooks = HostedReShadeTestHooks{};
			mHasTestHooks.store(false, std::memory_order_release);
		}
	}

	bool HasTestHooks() const noexcept
	{
		return mHasTestHooks.load(std::memory_order_acquire);
	}

private:
	void InitializeLocked(SwapChainType *swapChain, ContextType context)
	{
		ReShadeCreateEffectRuntimeFn create = nullptr;
		std::wstring dllPath;
		std::string utf8Config;
		if (mTestHooks.create != nullptr) {
			create = mTestHooks.create;
			mDestroy = mTestHooks.destroy;
			mUpdateAndPresent = mTestHooks.updateAndPresent;
			utf8Config = mTestHooks.configPath;
		} else {
			dllPath = ReadHostedReShadeEnv(L"GIMI_HOSTED_RESHADE_DLL");
			const std::wstring configPath = ReadHostedReShadeEnv(L"GIMI_HOSTED_RESHADE_CONFIG");
			if (dllPath.empty() || configPath.empty()) {
				mInitializationFailed = true;
				return;
			}
			SetEnvironmentVariableW(L"RESHADE_DISABLE_GRAPHICS_HOOK", L"1");
			// Reuse the already-loaded HMODULE across ResizeBuffers resets.
			if (mModule == nullptr) {
				mModule = LoadLibraryW(dllPath.c_str());
				if (mModule == nullptr) {
					const DWORD loadError = GetLastError();
					mInitializationFailed = true;
					Backend::OnLoadFailed(HostedReShadeWideToUtf8(dllPath), loadError);
					return;
				}
			}
			create = reinterpret_cast<ReShadeCreateEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeCreateEffectRuntime"));
			mDestroy = reinterpret_cast<ReShadeDestroyEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeDestroyEffectRuntime"));
			mUpdateAndPresent = reinterpret_cast<ReShadeUpdateAndPresentEffectRuntimeFn>(
				GetProcAddress(mModule, "ReShadeUpdateAndPresentEffectRuntime"));
			utf8Config = HostedReShadeWideToUtf8(configPath);
		}
		if (create == nullptr || mDestroy == nullptr || mUpdateAndPresent == nullptr) {
			mInitializationFailed = true;
			Backend::OnMissingExports(HostedReShadeWideToUtf8(dllPath));
			return;
		}

		void *opaqueDevice = nullptr;
		void *opaqueQueue = nullptr;
		if (!Backend::AcquireResources(swapChain, context, &opaqueDevice, &opaqueQueue)) {
			mInitializationFailed = true;
			return;
		}

		DXGI_SWAP_CHAIN_DESC swapDesc{};
		if (SUCCEEDED(swapChain->GetDesc(&swapDesc)) &&
			swapDesc.BufferDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
			const DXGI_COLOR_SPACE_TYPE colorSpace =
				DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			const HRESULT colorSpaceHr = swapChain->SetPrivateData(
				kReShadeSwapChainColorSpaceKey, sizeof(colorSpace), &colorSpace);
			Backend::OnHdr10Metadata(colorSpaceHr);
		}

		const bool created = create(Backend::kReShadeApi, opaqueDevice, opaqueQueue,
			swapChain, utf8Config.c_str(), &mRuntime);
		Backend::ReleaseResources(opaqueDevice, opaqueQueue);
		if (!created || mRuntime == nullptr) {
			mRuntime = nullptr;
			mInitializationFailed = true;
			Backend::OnInitFailed(utf8Config);
			return;
		}
		Backend::OnInitialized(swapChain, utf8Config);
	}

	void ResetLocked()
	{
		if (mRuntime != nullptr && mDestroy != nullptr)
			mDestroy(mRuntime);
		mRuntime = nullptr;
		mSwapChain = nullptr;
		mInitializationFailed = false;
	}

	std::mutex mMutex;
	HostedReShadeTestHooks mTestHooks{};
	std::atomic<bool> mHasTestHooks{false};
	HMODULE mModule = nullptr;
	SwapChainType *mSwapChain = nullptr;
	void *mRuntime = nullptr;
	ReShadeDestroyEffectRuntimeFn mDestroy = nullptr;
	ReShadeUpdateAndPresentEffectRuntimeFn mUpdateAndPresent = nullptr;
	bool mInitializationFailed = false;
};

} // namespace migoto
