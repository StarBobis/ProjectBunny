#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace migoto::tests {

inline constexpr std::uint32_t fifoRed = 0xff0000ff, fifoGreen = 0xff00ff00, fifoBlue = 0xffff0000;

inline constexpr char poolSizeNamespace[] = "namespace=Pool Scope.ini\n[PoolCapacity]\npool_size=7\n"
	"[CommandListSizes]\n$scoped = #PoolCapacity\n$fallback = PoolFixed->Size\n";

// Both runtimes load the same empty pools and execute these Constants and Present commands.
inline std::string PoolCapacityIni(unsigned size)
{
	return "global $capacity=0\nglobal $fixed=0\nglobal $fifo=0\nglobal $scoped=0\n"
		"global $fallback=0\nglobal $qualified=0\nglobal $guard=37\nglobal $fromkey=0\n"
		"$capacity=PoolCapacity->Size\n$fixed=#PoolFixed\n$fifo=#PoolQueue\n"
		"$guard=1 || #PoolMissing\n$guard=PoolEmpty->Size\n"
		"[PoolCapacity]\npool_size=" + std::to_string(size) +
		"\n[PoolFixed]\npool_index_type=static\npool_size=5\n"
		"[PoolQueue]\npool_index_type=fifo\npool_size=4\npool_allocate_slot_on_missing=1\n"
		"[PoolEmpty]\npool_size=0\n"
		"[Present]\nrun=CommandList\\Pool Scope.ini\\Sizes\npost $qualified=#Pool\\Pool Scope.ini\\Capacity + 2\n"
		"[KeyCapacity]\nkey=XB2_A\ntype=hold\ncondition=#PoolCapacity == 0\nrun=CommandListKeyCapacity\n"
		"[CommandListKeyCapacity]\n$fromkey=PoolQueue->Size\n";
}

struct FifoTextureSample {
	const char *resource;
	std::uint32_t pixel;
};

inline constexpr FifoTextureSample fifoTextureSamples[]{
	{"ResourceBefore", fifoBlue}, {"ResourceKeep", fifoRed}, {"ResourceOther", fifoGreen},
	{"ResourceAfter", fifoBlue}, {"ResourceStillThere", fifoRed}, {"ResourceEvicted", fifoBlue},
	{"ResourceNew", 0}, {"ResourceMixed", fifoGreen}, {"ResourceOldContent", fifoGreen},
	{"ResourceNan", fifoRed}, {"ResourceNegativeNan", fifoGreen}, {"ResourceLimited", fifoRed},
	{"ResourceResetSnapshot", fifoRed}, {"ResourceResetFixedRead", fifoBlue}, {"ResourceResetFixedMarked", 0},
	{"ResourceResetFixed", 0}, {"ResourceResetFixedRewritten", fifoGreen}, {"ResourceResetLazy", fifoBlue},
	{"ResourceResetMixedRewritten", 0},
	{"ResourceResetRingRead", fifoBlue}, {"ResourceResetRing", 0}, {"ResourceResetRingAgain", 0},
	{"ResourceResetFifo", 0}, {"ResourceResetFifoMissing", fifoBlue}, {"ResourceResetFifoOwner", fifoGreen},
};

inline std::string FifoTextureIni(const std::string &prefix)
{
	std::string ini = "[PoolPaint]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix + "blue.dds\n"
		"[PoolReadAllocates]\npool_index_type=fifo\npool_size=1\npool_allocate_slot_on_missing=2 > 1\nfilename=" + prefix + "blue.dds\n"
		"[PoolNan]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix + "blue.dds\n"
		"[PoolResetFixed]\npool_index_type=static\npool_size=4\nfilename=" + prefix + "blue.dds\n"
		"[PoolResetMixed]\npool_index_type=static\npool_element_type_switch_reset=0\nfilename=" + prefix + "blue.dds\n"
		"[PoolResetRing]\npool_index_type=ring\npool_size=2\nfilename=" + prefix + "blue.dds\n"
		"[PoolResetFifo]\npool_index_type=fifo\npool_size=2\nfilename=" + prefix + "blue.dds\n"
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
		"ResourceNan=ref PoolNan[nan]\nResourceNegativeNan=ref PoolNan[-nan]\n"
		"ResourceResetFixedRead=ref PoolResetFixed[0]\nResourceResetFixedMarked=ref PoolResetFixed[1]\n"
		"if 0\nPoolResetFixed[1]=ref ResourceRed\nPoolResetFixed[3]=ref ResourceRed\nendif\n"
		"PoolResetFixed[2]=ref ResourceRed\nResourceResetSnapshot=ref PoolResetFixed[2]\n"
		"PoolResetFixed[*]=null unless_null\nResourceResetFixedRead=ref PoolResetFixed[0]\n"
		"ResourceResetFixedMarked=ref PoolResetFixed[1]\nResourceResetFixed=ref PoolResetFixed[2]\n"
		"ResourceResetLazy=ref PoolResetFixed[3]\nPoolResetFixed[2]=ref ResourceGreen\n"
		"PoolResetFixed[*]=null\nResourceResetFixedRewritten=ref PoolResetFixed[2]\n"
		"PoolResetMixed[0]=ref ResourceRed\nPoolResetMixed[*]=null\nPoolResetMixed[0]=ref ResourceGreen\n"
		"PoolResetMixed[*]=null\nResourceResetMixedRewritten=ref PoolResetMixed[0]\n"
		"ResourceResetRingRead=ref PoolResetRing[1]\nPoolResetRing[0]=ref ResourceRed\n"
		"PoolResetRing[*]=null\nResourceResetRingRead=ref PoolResetRing[1]\nResourceResetRing=ref PoolResetRing[0]\n"
		"PoolResetRing[0]=ref ResourceGreen\nPoolResetRing[*]=null\nResourceResetRingAgain=ref PoolResetRing[0]\n"
		"PoolResetFifo[11]=ref ResourceGreen\nPoolResetFifo[22]=ref ResourceRed\nPoolResetFifo[*]=null\n"
		"ResourceResetFifo=ref PoolResetFifo[22]\nResourceResetFifoMissing=ref PoolResetFifo[33]\n"
		"PoolResetFifo[22]=ref ResourceGreen\nPoolResetFifo[33]=ref ResourceRed\nResourceResetFifoOwner=ref PoolResetFifo[22]\n";
	return ini;
}

inline constexpr FifoTextureSample poolRangeSamples[]{
	{"ResourceBroadcast", fifoRed}, {"ResourceWrapped", fifoGreen}, {"ResourceSkipped", fifoRed},
	{"ResourceShiftRight", fifoGreen}, {"ResourceShiftLeft", 0}, {"ResourceUnchanged", fifoGreen},
	{"ResourcePhysical", fifoGreen}, {"ResourceMissingKey", fifoGreen}, {"ResourceOwner", fifoRed},
	{"ResourceCleared", 0}, {"ResourceCold", fifoGreen}, {"ResourceWarm", 0}
};

inline std::string TexturePoolRangeIni(const std::string &green, const std::string &red)
{
	std::string ini = "[PoolRangeA]\npool_size=4\nfilename=" + green +
		"\n[PoolRangeB]\npool_index_type=static\npool_size=4\nfilename=" + green +
		"\n[PoolRangeF]\npool_index_type=fifo\npool_size=2\nfilename=" + green +
		"\n[PoolRangeEmpty]\npool_size=2\nfilename=" + green +
		"\n[ResourceRangeGreen]\nfilename=" + green + "\n[ResourceRangeRed]\nfilename=" + red + "\n[ResourceRangeNull]\n";
	for (const auto &sample : poolRangeSamples)
		ini += std::string("[") + sample.resource + "]\n";
	return ini + "[CommandListRanges]\nlocal $last=2.7\nPoolRangeA[*]=ref ResourceRangeRed\n"
		"ResourceBroadcast=ref PoolRangeA[3]\nPoolRangeA[1]=ref ResourceRangeGreen\nPoolRangeA[2]=null\n"
		"PoolRangeB[*]=ref ResourceRangeRed\nPoolRangeB[0:$last]=ref PoolRangeA[-3:-1] unless_null\n"
		"ResourceWrapped=ref PoolRangeB[0]\nResourceSkipped=ref PoolRangeB[1]\n"
		"PoolRangeA[1:3]=ref PoolRangeA[0:2]\nResourceShiftRight=ref PoolRangeA[2]\n"
		"PoolRangeA[0:2]=ref PoolRangeA[1:3]\nResourceShiftLeft=ref PoolRangeA[2]\n"
		"PoolRangeA[2:4]=ref PoolRangeA[0:2]\nPoolRangeA[0:3]=ref PoolRangeB[1:2]\n"
		"PoolRangeA[1:1]=ref PoolRangeB[nan:0]\nPoolRangeA[1:1]=ref PoolRangeB[0.9:0.5]\n"
		"ResourceUnchanged=ref PoolRangeA[1]\nPoolRangeF[10]=ref ResourceRangeGreen\n"
		"PoolRangeF[*]=ref ResourceRangeRed\nPoolRangeF[1:1]=ref PoolRangeA[1:1]\n"
		"PoolRangeB[3:3]=ref PoolRangeF[1:1]\nResourcePhysical=ref PoolRangeB[3]\n"
		"ResourceMissingKey=ref PoolRangeF[55]\nPoolRangeF[22]=ref ResourceRangeGreen\nResourceOwner=ref PoolRangeF[10]\n"
		"PoolRangeB[*]=null\nResourceCleared=ref PoolRangeB[3]\n"
		"ResourceWarm=ref PoolRangeEmpty[0]\nPoolRangeEmpty[*]=ref ResourceRangeNull\n"
		"ResourceWarm=ref PoolRangeEmpty[0]\nResourceCold=ref PoolRangeEmpty[1]\n";
}

}
