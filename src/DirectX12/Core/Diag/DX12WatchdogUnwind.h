#pragma once

#include <Windows.h>

#if defined(_M_X64)
struct DX12WatchdogUnwindStep
{
	bool advanced = false;
	DWORD exception = 0;
};

inline DX12WatchdogUnwindStep DX12TryUnwindWatchdogFrame(CONTEXT &context) noexcept
{
	// The sampled thread may have unusable stack or frame pointers. Keep
	// the platform unwinder's fault inside the optional diagnostic walk.
	__try {
		DWORD64 imageBase = 0;
		const auto function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
		if (!function)
			return {};
		void *handlerData = nullptr;
		DWORD64 establisherFrame = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function,
			&context, &handlerData, &establisherFrame, nullptr);
		return { true, 0 };
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return { false, GetExceptionCode() };
	}
}
#endif
