#pragma once

#include "IniInputScope.h"
#include "IniXInput.h"
#include <bitset>
#include <optional>

struct DX12KeyboardSample {
	std::bitset<256> down;
	ULONGLONG tick = 0;
};

// The UI toggle takes effect for the remaining bindings of this same frame.
struct DX12FrameInput {
	migoto::XInputSnapshot controllers;
	UINT64 generation;
	migoto::InputDisableScope blocked = migoto::InputDisableScope::NONE;
	std::optional<DX12KeyboardSample> keyboard;
};
