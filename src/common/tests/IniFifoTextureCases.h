#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace migoto::tests {

inline constexpr std::uint32_t fifoRed = 0xff0000ff, fifoGreen = 0xff00ff00, fifoBlue = 0xffff0000;

struct FifoTextureSample {
	const char *resource;
	std::uint32_t pixel;
};

inline constexpr FifoTextureSample fifoTextureSamples[]{
	{"ResourceBefore", fifoBlue}, {"ResourceKeep", fifoRed}, {"ResourceOther", fifoGreen},
	{"ResourceAfter", fifoBlue}, {"ResourceStillThere", fifoRed}, {"ResourceEvicted", fifoBlue},
	{"ResourceNew", 0}, {"ResourceMixed", fifoGreen}, {"ResourceOldContent", fifoGreen},
	{"ResourceNan", fifoRed}, {"ResourceNegativeNan", fifoGreen}, {"ResourceLimited", fifoRed},
};

inline std::string FifoTextureIni(const std::string &prefix)
{
	std::string ini = "[PoolPaint]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix + "blue.dds\n"
		"[PoolReadAllocates]\npool_index_type=fifo\npool_size=1\npool_allocate_slot_on_missing=2 > 1\nfilename=" + prefix + "blue.dds\n"
		"[PoolNan]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix + "blue.dds\n"
		"[ResourceGreen]\nfilename=" + prefix + "green.dds\n[ResourceRed]\nfilename=" + prefix + "red.dds\n[ResourceNull]\n";
	for (const auto &sample : fifoTextureSamples) {
		ini += std::string("[") + sample.resource + "]\n";
		if (std::string_view(sample.resource) == "ResourceLimited")
			ini += "max_copies_per_frame=1\n";
	}
	ini += "[CommandListProbe]\nlocal $a=0\nlocal $b=-0\n"
		"ResourceBefore=ref PoolPaint[inf]\nPoolPaint[$a]=ref ResourceRed\nPoolPaint[$b]=ref ResourceGreen\n"
		"ResourceKeep=ref PoolPaint[$a]\nResourceOther=ref PoolPaint[$b]\n"
		"ResourceLimited=ref PoolPaint[$a]\nResourceLimited=ref PoolPaint[$b]\n"
		"PoolPaint[37]=ref ResourceNull unless_null\nResourceAfter=ref PoolPaint[11]\n"
		"ResourceStillThere=ref PoolPaint[$a]\nPoolPaint[inf]=null unless_null\n"
		"ResourceEvicted=ref PoolPaint[$a]\nResourceNew=ref PoolPaint[inf]\nResourceMixed=ref PoolPaint[$b]\n"
		"PoolReadAllocates[1.5]=ref ResourceGreen\nResourceOldContent=ref PoolReadAllocates[2.5]\n"
		"PoolNan[nan]=ref ResourceRed\nPoolNan[-nan]=ref ResourceGreen\n"
		"ResourceNan=ref PoolNan[nan]\nResourceNegativeNan=ref PoolNan[-nan]\n";
	return ini;
}

}
