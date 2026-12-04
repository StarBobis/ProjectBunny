#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

struct DX12GpuPaletteRecording
{
	std::atomic<bool> submitted{false};
};

struct DX12NativeDrawPaletteUpload
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	UINT64 resourceOffset = 0;
	UINT byteWidth = 0;
	UINT stride = 0;
	std::shared_ptr<const DX12GpuPaletteRecording> gpuRecording;
	ID3D12Device *device = nullptr;
	Microsoft::WRL::ComPtr<IUnknown> gpuSlot;
};

// Observed uploads for this command-list recording.
class DX12NativePaletteUploads
{
public:
	void Invalidate(uint64_t destination) { mCopies.erase(destination); }

	bool Copy(uint64_t destination, uint32_t role, size_t rows,
		size_t stride, std::vector<unsigned char> &result, DX12NativeDrawPaletteUpload *gpuResult = nullptr) const
	{
		const auto found = mCopies.find(destination);
		if (found == mCopies.end() || found->second.role != role || !stride ||
			found->second.stride != stride)
			return false;
		if (gpuResult) {
			const auto &gpu = found->second.gpu;
			if (!gpu.resource || !gpu.gpuRecording || gpu.byteWidth != rows * stride)
				return false;
			*gpuResult = gpu;
			return true;
		}
		if (found->second.bytes.size() != rows * stride)
			return false;
		result = found->second.bytes;
		return true;
	}

	void Record(uint64_t destination, uint32_t role, size_t stride, std::vector<unsigned char> data)
	{
		if (mCopies.size() >= 256 && !mCopies.contains(destination))
			mCopies.clear();
		mCopies.insert_or_assign(destination, Upload{role, stride, std::move(data)});
	}

	void RecordGpu(uint64_t destination, uint32_t role, DX12NativeDrawPaletteUpload upload)
	{
		if (mCopies.size() >= 256 && !mCopies.contains(destination))
			mCopies.clear();
		mCopies.insert_or_assign(destination, Upload{role, upload.stride, {}, std::move(upload)});
	}

private:
	struct Upload
	{
		uint32_t role;
		size_t stride;
		std::vector<unsigned char> bytes;
		DX12NativeDrawPaletteUpload gpu;
	};

	std::unordered_map<uint64_t, Upload> mCopies;
};
