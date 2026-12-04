#pragma once

#include "DX12CustomCompute.h"
#include <compare>

struct DX12FrameBufferSource
{
	UINT64 allocation = 0;
	UINT64 byteOffset = 0;
	auto operator<=>(const DX12FrameBufferSource &) const = default;
};

// An immutable CPU upload can be read on any list from the same device.
// GPU-written buffers need a submission dependency before cross-list use.
void DX12PublishFrameBuffer(ID3D12Device *device, UINT64 reloadGeneration, LONG present,
	DX12FrameBufferSource source, const std::wstring &name, const std::wstring &previousName,
	const DX12ComputeBufferSnapshot &snapshot);
void DX12ClearFrameBufferSnapshots();
