#pragma once

#include <cstdint>

namespace DX12McpMonitor
{
enum class Kind : unsigned { Warning = 1, Info = 2, Debug = 3, Phase = 10, Present = 11,
	Attach = 12, Detach = 13, Failure = 14, Identity = 15, Module = 16 };

void Attach() noexcept;
void Detach() noexcept;
void Present(unsigned frame) noexcept;
void Emit(Kind kind, const char *text, uint32_t detail = 0) noexcept;
bool WantsLog() noexcept;
bool WantsDebugLog() noexcept;
void Log(const char *function, const char *fields, bool important) noexcept;
}

