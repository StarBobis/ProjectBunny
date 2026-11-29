#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

// Plain copies of observed uploads for this command-list recording.
class DX12NativePaletteUploads
{
public:
	void Invalidate(uint64_t destination) { mCopies.erase(destination); }

	bool Copy(uint64_t destination, uint32_t role, size_t rows,
		size_t stride, std::vector<unsigned char> &result) const
	{
		const auto found = mCopies.find(destination);
		if (found == mCopies.end() || found->second.role != role || !stride ||
			found->second.stride != stride || found->second.bytes.size() % stride ||
			found->second.bytes.size() / stride != rows)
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

private:
	struct Upload
	{
		uint32_t role;
		size_t stride;
		std::vector<unsigned char> bytes;
	};

	std::unordered_map<uint64_t, Upload> mCopies;
};
