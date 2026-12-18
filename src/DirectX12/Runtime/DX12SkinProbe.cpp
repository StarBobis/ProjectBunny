#include "DX12Presentation.h"
#include "Runtime/DX12SkinProbe.h"
#include "Runtime/DX12Mcp.h"
#include "ShaderTools/DX12ShaderReflection.h"
#include "Resources/Dump/DX12TextureHashUtils.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace DX12Mcp
{
std::atomic<bool> SkinProbeActive{false};
}

namespace DX12SkinProbe
{
namespace
{
constexpr unsigned kMinFrames = 1;
constexpr unsigned kMaxFrames = 8;
constexpr size_t kMaxRawDispatches = 16384;
constexpr size_t kMaxRawDraws = 65536;
constexpr UINT kMaxUnreflectedRangeScan = 32;
constexpr UINT kMaxReflectedRangeScan = 64;
constexpr size_t kPageBudgetBytes = 44 * 1024;

struct CapturedBufferView
{
	UINT slot = 0;
	UINT space = 0;
	UINT64 gpuVa = 0;
	UINT64 bytes = 0;
	UINT stride = 0;
	UINT elements = 0;
	UINT format = 0;
	uint32_t hash = 0;
	bool root = false;
};

struct CapturedCbvView
{
	UINT slot = 0;
	UINT space = 0;
	UINT64 gpuVa = 0;
	UINT64 bytes = 0;
	bool root = false;
};

struct CapturedDispatch
{
	UINT64 seq = 0;
	unsigned frame = 0;
	ID3D12GraphicsCommandList *list = nullptr;
	uint64_t csHash = 0;
	std::string csModel;
	UINT gx = 0, gy = 0, gz = 0;
	std::vector<CapturedBufferView> uavs;
	std::vector<CapturedBufferView> srvs;
	std::vector<CapturedCbvView> cbvs;
};

struct CapturedVb
{
	UINT slot = 0;
	UINT64 gpuVa = 0;
	UINT64 bytes = 0;
	UINT stride = 0;
	uint32_t hash = 0;
	std::vector<uint32_t> dx11Hashes;
};

struct CapturedTextureSrv
{
	UINT slot = 0;
	UINT space = 0;
	ID3D12Resource *resource = nullptr;
	UINT64 resourceGeneration = 0;
	UINT viewFormat = 0;
	UINT width = 0;
	UINT height = 0;
	UINT mipLevels = 0;
	std::vector<uint32_t> dx11Hashes;
};

struct CapturedDraw
{
	UINT64 seq = 0;
	unsigned frame = 0;
	ID3D12GraphicsCommandList *list = nullptr;
	uint32_t ibHash = 0;
	UINT64 ibGpuVa = 0;
	UINT ibFormat = 0;
	UINT64 ibViewBytes = 0;
	UINT firstIndex = 0;
	UINT indexCount = 0;
	UINT instanceCount = 0;
	INT baseVertex = 0;
	UINT64 psoIndex = 0;
	uint64_t psHash = 0;
	std::string psModel;
	uint64_t vsHash = 0;
	std::vector<CapturedVb> vbs;
	std::vector<CapturedTextureSrv> textures;
};

struct MergedSrv
{
	UINT slot = 0;
	UINT space = 0;
	uint32_t hash = 0;
	UINT64 gpuVa = 0;
	UINT64 bytes = 0;
	UINT stride = 0;
	UINT elements = 0;
	bool root = false;
	bool dynamic = false;
};

struct MergedPaletteProducer
{
	bool valid = false;
	uint64_t csHash = 0;
	UINT gx = 0, gy = 0, gz = 0;
	UINT uavSlot = 0;
};

struct MergedPreSkin
{
	unsigned id = 0;
	uint64_t csHash = 0;
	std::string csModel;
	UINT gx = 0, gy = 0, gz = 0;
	CapturedBufferView uav;
	std::vector<MergedSrv> srvs;
	std::vector<CapturedCbvView> cbvs;
	int positionSlot = -1;
	int blendSlot = -1;
	UINT blendStride = 0;
	int paletteSlot = -1;
	std::string recommendedShader;
	MergedPaletteProducer paletteProducer;
	std::vector<uint32_t> dx11VlrHashes;
	std::vector<uint32_t> dx11BlendHashes;
	std::vector<uint32_t> dx11PositionHashes;
	unsigned hits = 0;
};

struct IbLinkStats
{
	UINT maxIndexCount = 0;
	bool allFirstIndexZero = true;
	bool allQuadMultiples = true;
	UINT64 firstVb0GpuVa = 0;
	bool hasMultipleVb0 = false;
};

struct MergedDraw
{
	uint32_t ibHash = 0;
	UINT64 ibGpuVa = 0;
	UINT ibFormat = 0;
	UINT64 ibViewBytes = 0;
	UINT firstIndex = 0;
	UINT indexCount = 0;
	UINT instanceCount = 0;
	INT baseVertex = 0;
	UINT64 psoIndex = 0;
	uint64_t psHash = 0;
	std::string psModel;
	uint64_t vsHash = 0;
	std::vector<CapturedVb> vbs;
	std::vector<CapturedTextureSrv> textures;
	std::vector<uint32_t> dx11IbHashes;
	std::vector<uint32_t> dx11Vb1Hashes;
	int preskinId = -1;
	UINT64 vb0OffsetInUav = 0;
	unsigned hits = 0;
	unsigned framesMask = 0;
};

struct ShaderLayoutItem
{
	uint64_t hash = 0;
	std::string stage;
	std::shared_ptr<const dx12_shader_reflection::ShaderResourceLayout> layout;
};

enum class ProbeState
{
	Idle,
	Armed,
	Processing,
	Ready
};

std::mutex gLock;
ProbeState gState = ProbeState::Idle;
UINT64 gProbeId = 0;
unsigned gFramesRequested = 0;
unsigned gFramesCaptured = 0;
unsigned gCurrentFrame = 0;
std::atomic<UINT64> gSeq{0};
UINT64 gFrameBoundary = 0;
size_t gDroppedDispatches = 0;
size_t gDroppedDraws = 0;
size_t gRawDispatchesCount = 0;
size_t gRawDrawsCount = 0;
size_t gLinkedDrawCount = 0;

std::vector<CapturedDispatch> gRawDispatches;
std::vector<CapturedDraw> gRawDraws;

std::vector<MergedPreSkin> gPreskins;
std::vector<MergedDraw> gDraws;
std::vector<ShaderLayoutItem> gShaderLayouts;

std::string Hex32(uint32_t v)
{
	char buf[16];
	sprintf_s(buf, "%08x", v);
	return buf;
}

std::string Hex64(uint64_t v)
{
	char buf[24];
	sprintf_s(buf, "%016llx", static_cast<unsigned long long>(v));
	return buf;
}

std::string HexVa(uint64_t v)
{
	char buf[24];
	sprintf_s(buf, "0x%llx", static_cast<unsigned long long>(v));
	return buf;
}

const char *IndexFormatName(UINT fmt)
{
	switch (static_cast<DXGI_FORMAT>(fmt)) {
	case DXGI_FORMAT_R16_UINT: return "DXGI_FORMAT_R16_UINT";
	case DXGI_FORMAT_R32_UINT: return "DXGI_FORMAT_R32_UINT";
	default:                   return "DXGI_FORMAT_UNKNOWN";
	}
}

UINT64 ComputeDescriptorViewBytes(const DX12DescriptorSummary &desc)
{
	if (desc.bufferViewBytes)
		return desc.bufferViewBytes;
	if (desc.viewSize)
		return desc.viewSize;
	if (desc.structureByteStride && desc.numElements)
		return static_cast<UINT64>(desc.structureByteStride) * static_cast<UINT64>(desc.numElements);
	if (desc.hasResourceDesc && desc.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		const UINT64 off = desc.resourceOffset ? desc.resourceOffset : desc.bufferViewOffset;
		if (desc.resourceDesc.Width > off)
			return desc.resourceDesc.Width - off;
	}
	return 0;
}

UINT64 ComputeDescriptorGpuVa(const DX12DescriptorSummary &desc)
{
	if (!desc.gpuVirtualAddress)
		return 0;
	const UINT64 off = desc.resourceOffset ? desc.resourceOffset : desc.bufferViewOffset;
	return desc.gpuVirtualAddress + off;
}

bool ResolveHeapForTable(
	const DX12SimulateContext &runtime,
	const RootTableState &table,
	DX12DescriptorHeapSummary *heapOut)
{
	if (!heapOut || !table.valid || !table.baseDescriptor.ptr)
		return false;

	if (table.runtimeHeapResolved && table.runtimeHeap && table.runtimeHeapIncrement &&
		table.runtimeHeapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
		table.baseDescriptor.ptr >= table.runtimeHeapGpuStart) {
		const UINT64 slot = (table.baseDescriptor.ptr - table.runtimeHeapGpuStart) / table.runtimeHeapIncrement;
		if (slot < table.runtimeHeapNumDescriptors) {
			heapOut->heap = table.runtimeHeap;
			heapOut->type = table.runtimeHeapType;
			heapOut->numDescriptors = table.runtimeHeapNumDescriptors;
			heapOut->cpuStart = table.runtimeHeapCpuStart;
			heapOut->gpuStart = table.runtimeHeapGpuStart;
			heapOut->increment = table.runtimeHeapIncrement;
			return true;
		}
	}

	if (runtime.runtimeCbvSrvUavHeapResolved && runtime.runtimeCbvSrvUavHeap.increment &&
		table.baseDescriptor.ptr >= runtime.runtimeCbvSrvUavHeap.gpuStart) {
		const UINT64 slot = (table.baseDescriptor.ptr - runtime.runtimeCbvSrvUavHeap.gpuStart) /
			runtime.runtimeCbvSrvUavHeap.increment;
		if (slot < runtime.runtimeCbvSrvUavHeap.numDescriptors) {
			*heapOut = runtime.runtimeCbvSrvUavHeap;
			return true;
		}
	}

	DX12DescriptorHeapSummary bound{};
	if (runtime.cbvSrvUavHeap && DX12FindDescriptorHeapByPtr(runtime.cbvSrvUavHeap, &bound) &&
		bound.type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && bound.increment &&
		table.baseDescriptor.ptr >= bound.gpuStart) {
		const UINT64 slot = (table.baseDescriptor.ptr - bound.gpuStart) / bound.increment;
		if (slot < bound.numDescriptors) {
			*heapOut = bound;
			return true;
		}
	}

	return DX12FindDescriptorHeapByGpuHandle(
		table.baseDescriptor, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, heapOut) &&
		heapOut->increment != 0;
}

void AppendTableRangeOffsets(
	const DX12RootDescriptorRangeSummary &range,
	UINT availableCount,
	dx12_shader_reflection::BindingClass expectedClass,
	const dx12_shader_reflection::ShaderResourceLayout *csLayout,
	std::vector<UINT> &offsetsOut)
{
	offsetsOut.clear();
	if (!availableCount)
		return;

	if (range.numDescriptors != UINT_MAX && availableCount <= kMaxUnreflectedRangeScan) {
		offsetsOut.reserve(availableCount);
		for (UINT i = 0; i < availableCount; ++i)
			offsetsOut.push_back(i);
		return;
	}

	// Wide or unbounded bindless table: scan only slots declared by the CS via static reflection,
	// falling back to the first kMaxUnreflectedRangeScan slots if reflection is unavailable.
	if (csLayout) {
		for (const auto &b : csLayout->bindings) {
			if (b.bindingClass != expectedClass || b.space != range.registerSpace)
				continue;
			const uint32_t bCount = b.count == 0 ? 16u : (std::min<uint32_t>)(b.count, 32u);
			for (uint32_t i = 0; i < bCount; ++i) {
				const uint32_t reg = b.reg + i;
				if (reg < range.baseShaderRegister)
					continue;
				const UINT off = reg - range.baseShaderRegister;
				if (off < availableCount && offsetsOut.size() < kMaxReflectedRangeScan)
					offsetsOut.push_back(off);
			}
		}
		if (!offsetsOut.empty()) {
			std::sort(offsetsOut.begin(), offsetsOut.end());
			offsetsOut.erase(std::unique(offsetsOut.begin(), offsetsOut.end()), offsetsOut.end());
			return;
		}
	}

	const UINT cap = (std::min<UINT>)(availableCount, kMaxUnreflectedRangeScan);
	offsetsOut.reserve(cap);
	for (UINT i = 0; i < cap; ++i)
		offsetsOut.push_back(i);
}

void InferPreSkinSlots(MergedPreSkin &ps)
{
	const UINT64 uavBytes = ps.uav.bytes;
	const UINT64 vertexCount = ps.uav.elements ? ps.uav.elements :
		(ps.uav.stride ? uavBytes / ps.uav.stride : 0);

	auto effectiveStride = [&](const MergedSrv &s) -> UINT {
		if (s.stride)
			return s.stride;
		if (vertexCount && s.bytes && (s.bytes % vertexCount) == 0)
			return static_cast<UINT>(s.bytes / vertexCount);
		return 0;
	};

	// 1. Position slot: static buffer matching UAV byte size or vertex count with vertex-like stride.
	int bestPosIdx = -1;
	int bestPosScore = -1;
	for (size_t i = 0; i < ps.srvs.size(); ++i) {
		const auto &s = ps.srvs[i];
		if (s.space != 0)
			continue;
		int score = 0;
		const UINT st = effectiveStride(s);
		if (uavBytes && s.bytes == uavBytes)
			score += 6;
		if (vertexCount && s.elements == vertexCount)
			score += 4;
		if (ps.uav.stride && st == ps.uav.stride)
			score += 3;
		else if (st == 40 || st == 36 || st == 44 || st == 48)
			score += 2;
		if (!s.dynamic)
			score += 2;
		if (s.slot == 0)
			score += 2;
		if (score > bestPosScore && (score >= 6)) {
			bestPosScore = score;
			bestPosIdx = static_cast<int>(i);
		}
	}
	if (bestPosIdx >= 0)
		ps.positionSlot = static_cast<int>(ps.srvs[bestPosIdx].slot);

	// 2. Blend slot: static buffer (distinct from position) with 4B (1-bone) or 32B (4-bone) stride.
	int bestBlendIdx = -1;
	int bestBlendScore = -1;
	UINT bestBlendStride = 0;
	for (size_t i = 0; i < ps.srvs.size(); ++i) {
		if (static_cast<int>(i) == bestPosIdx)
			continue;
		const auto &s = ps.srvs[i];
		if (s.space != 0)
			continue;
		const UINT st = effectiveStride(s);
		int score = 0;
		if (st == 32 || st == 4)
			score += 6;
		else if (st == 16 || st == 8)
			score += 3;
		if (vertexCount && (s.elements == vertexCount ||
			(st && s.bytes == vertexCount * st)))
			score += 4;
		if (!s.dynamic)
			score += 2;
		if (s.slot == 1)
			score += 2;
		if (score > bestBlendScore && score >= 6) {
			bestBlendScore = score;
			bestBlendIdx = static_cast<int>(i);
			bestBlendStride = st;
		}
	}
	if (bestBlendIdx >= 0) {
		ps.blendSlot = static_cast<int>(ps.srvs[bestBlendIdx].slot);
		ps.blendStride = bestBlendStride;
		if (bestBlendStride == 4)
			ps.recommendedShader = "generic_1bone_skin_dx12.cso";
		else if (bestBlendStride == 32)
			ps.recommendedShader = "generic_lbs_skin_dx12.cso";
	}

	// 3. Palette slot: bone matrix buffer (dynamic across frames and/or 48B/64B/16B stride).
	int bestPalIdx = -1;
	int bestPalScore = 0;
	for (size_t i = 0; i < ps.srvs.size(); ++i) {
		if (static_cast<int>(i) == bestPosIdx || static_cast<int>(i) == bestBlendIdx)
			continue;
		const auto &s = ps.srvs[i];
		if (s.space != 0)
			continue;
		int score = 0;
		if (s.dynamic)
			score += 4;
		if (s.stride == 64 || s.stride == 48 || s.stride == 16)
			score += 3;
		if (s.bytes > 0 && s.bytes <= 256 * 1024 && (!vertexCount || s.elements != vertexCount))
			score += 2;
		if (s.slot == 2)
			score += 1;
		if (score > bestPalScore) {
			bestPalScore = score;
			bestPalIdx = static_cast<int>(i);
		}
	}
	if (bestPalIdx >= 0)
		ps.paletteSlot = static_cast<int>(ps.srvs[bestPalIdx].slot);
}

struct DispatchMatch
{
	size_t dispatchIdx = SIZE_MAX;
	size_t uavIdx = SIZE_MAX;
	UINT64 offsetInUav = 0;
};

DispatchMatch FindProducerDispatch(
	UINT64 targetGpuVa,
	unsigned targetFrame,
	ID3D12GraphicsCommandList *targetList,
	UINT64 targetSeq,
	const std::vector<size_t> &frameDispatchIndices,
	const std::vector<size_t> *prevFrameDispatchIndices)
{
	auto searchList = [&](const std::vector<size_t> &indices, bool allowAfterSeq) -> DispatchMatch {
		DispatchMatch bestSameListBefore{};
		DispatchMatch bestAnyBefore{};
		DispatchMatch bestAnyAfter{};
		UINT64 bestSameListSeq = 0;
		UINT64 bestAnyBeforeSeq = 0;
		UINT64 bestAfterSpan = UINT64_MAX;

		for (size_t idx : indices) {
			const auto &d = gRawDispatches[idx];
			for (size_t u = 0; u < d.uavs.size(); ++u) {
				const auto &uav = d.uavs[u];
				if (!uav.gpuVa || !uav.bytes)
					continue;
				if (targetGpuVa < uav.gpuVa || targetGpuVa - uav.gpuVa >= uav.bytes)
					continue;
				const UINT64 off = targetGpuVa - uav.gpuVa;
				if (d.seq < targetSeq) {
					if (targetList && d.list == targetList && d.seq >= bestSameListSeq) {
						bestSameListSeq = d.seq;
						bestSameListBefore = {idx, u, off};
					}
					if (d.seq >= bestAnyBeforeSeq) {
						bestAnyBeforeSeq = d.seq;
						bestAnyBefore = {idx, u, off};
					}
				} else if (allowAfterSeq && d.list != targetList) {
					// Parallel job threads can record compute and graphics lists out of wall-clock
					// order before queue submission. Prefer exact base match or tightest interval.
					const UINT64 spanKey = (off == 0 ? 0ull : (1ull << 62)) + uav.bytes;
					if (spanKey < bestAfterSpan) {
						bestAfterSpan = spanKey;
						bestAnyAfter = {idx, u, off};
					}
				}
			}
		}

		if (bestSameListBefore.dispatchIdx != SIZE_MAX)
			return bestSameListBefore;
		if (bestAnyBefore.dispatchIdx != SIZE_MAX)
			return bestAnyBefore;
		return bestAnyAfter;
	};

	DispatchMatch m = searchList(frameDispatchIndices, true);
	if (m.dispatchIdx != SIZE_MAX)
		return m;
	if (prevFrameDispatchIndices && targetFrame > 0)
		return searchList(*prevFrameDispatchIndices, true);
	return {};
}

struct PreSkinAccumulator
{
	MergedPreSkin merged;
	std::map<std::pair<UINT, UINT>, std::set<UINT64>> srvGpuVas;
	std::map<std::pair<UINT, UINT>, std::set<uint32_t>> srvHashes;
	std::map<std::pair<UINT, UINT>, CapturedBufferView> srvRepresentative;
	std::vector<size_t> memberDispatchIndices;
};

void FinalizeAnalysisLocked()
{
	gPreskins.clear();
	gDraws.clear();
	gShaderLayouts.clear();
	gRawDispatchesCount = gRawDispatches.size();
	gRawDrawsCount = gRawDraws.size();
	gLinkedDrawCount = 0;

	// Index dispatches by frame.
	unsigned maxFrame = 0;
	for (const auto &d : gRawDispatches)
		maxFrame = (std::max)(maxFrame, d.frame);
	for (const auto &d : gRawDraws)
		maxFrame = (std::max)(maxFrame, d.frame);

	std::vector<std::vector<size_t>> dispatchesByFrame(maxFrame + 1);
	for (size_t i = 0; i < gRawDispatches.size(); ++i)
		dispatchesByFrame[gRawDispatches[i].frame].push_back(i);

	// Step 1: Link each Draw's VB0 against same-frame (or previous-frame) Dispatch UAV intervals.
	// Guard against engine-wide shared dynamic quad IndexBuffers (large pool drawn with
	// firstIndex=0, indexCount<=6) used by Bloom/blur/UI post-processing passes that leave the
	// previous skinned character's VB0 bound as stale IA state. Distinguishes shared quad pools
	// (either only <=6 indices, all firstIndex=0 quad multiples, or shared across multiple VB0s)
	// from real character meshes without relying on any game-specific IB hash.
	constexpr UINT64 kSharedDynamicQuadPoolMinBytes = 65536;
	std::unordered_map<uint32_t, IbLinkStats> ibStats;
	ibStats.reserve(256);
	for (const auto &draw : gRawDraws) {
		if (!draw.ibHash)
			continue;
		auto &st = ibStats[draw.ibHash];
		if (draw.indexCount > st.maxIndexCount)
			st.maxIndexCount = draw.indexCount;
		if (draw.firstIndex != 0)
			st.allFirstIndexZero = false;
		if (draw.indexCount == 0 || (draw.indexCount > 6 && (draw.indexCount % 6) != 0))
			st.allQuadMultiples = false;
		for (const auto &vb : draw.vbs) {
			if (vb.slot == 0 && vb.gpuVa) {
				if (st.firstVb0GpuVa == 0)
					st.firstVb0GpuVa = vb.gpuVa;
				else if (st.firstVb0GpuVa != vb.gpuVa)
					st.hasMultipleVb0 = true;
				break;
			}
		}
	}

	std::vector<DispatchMatch> drawLinks(gRawDraws.size());

	for (size_t i = 0; i < gRawDraws.size(); ++i) {
		const auto &draw = gRawDraws[i];
		if (draw.firstIndex == 0 && draw.indexCount <= 6 && draw.ibHash != 0 &&
			draw.ibViewBytes >= kSharedDynamicQuadPoolMinBytes) {
			const auto &st = ibStats[draw.ibHash];
			if (st.maxIndexCount <= 6 || (st.allFirstIndexZero && st.allQuadMultiples) || st.hasMultipleVb0)
				continue;
		}
		const CapturedVb *vb0 = nullptr;
		for (const auto &vb : draw.vbs) {
			if (vb.slot == 0) {
				vb0 = &vb;
				break;
			}
		}
		if (!vb0 || !vb0->gpuVa)
			continue;
		const auto *prevFrame = draw.frame > 0 ? &dispatchesByFrame[draw.frame - 1] : nullptr;
		const DispatchMatch match = FindProducerDispatch(
			vb0->gpuVa, draw.frame, draw.list, draw.seq,
			dispatchesByFrame[draw.frame], prevFrame);
		if (match.dispatchIdx != SIZE_MAX)
			drawLinks[i] = {match.dispatchIdx, match.uavIdx, match.offsetInUav};
	}

	// Step 2: Merge linked (dispatchIdx, uavIdx) instances across frames into canonical MergedPreSkins.
	std::vector<PreSkinAccumulator> accumulators;

	// Cache dispatchIdx+uavIdx -> preskinId.
	std::map<std::pair<size_t, size_t>, int> dispatchToPreskinId;

	auto matchesAccumulator = [](const PreSkinAccumulator &acc, const CapturedDispatch &d, const CapturedBufferView &uav) -> bool {
		const auto &m = acc.merged;
		if (m.csHash != d.csHash || m.gx != d.gx || m.gy != d.gy || m.gz != d.gz)
			return false;
		if (m.uav.slot != uav.slot || m.uav.space != uav.space ||
			m.uav.bytes != uav.bytes || m.uav.stride != uav.stride || m.uav.elements != uav.elements)
			return false;

		// Require static geometry inputs to match: if >= 2 SRVs exist, at least 2 (slot, space, hash)
		// pairs must match (allowing a 3rd dynamic palette slot to rotate GPUVA/offset per frame).
		// If fewer than 2 SRVs exist, require all SRV hashes (or UAV hash if 0 SRVs) to match.
		const size_t minSrvCount = (std::min)(acc.srvRepresentative.size(), d.srvs.size());
		if (minSrvCount == 0)
			return m.uav.hash == uav.hash;

		size_t matchingStatic = 0;
		for (const auto &s : d.srvs) {
			const auto it = acc.srvRepresentative.find({s.space, s.slot});
			if (it != acc.srvRepresentative.end() && it->second.hash == s.hash &&
				it->second.bytes == s.bytes && it->second.stride == s.stride)
				++matchingStatic;
		}
		const size_t required = minSrvCount >= 2 ? 2u : 1u;
		return matchingStatic >= required;
	};

	for (size_t i = 0; i < gRawDraws.size(); ++i) {
		const auto &link = drawLinks[i];
		if (link.dispatchIdx == SIZE_MAX)
			continue;
		const std::pair<size_t, size_t> key{link.dispatchIdx, link.uavIdx};
		if (dispatchToPreskinId.count(key))
			continue;

		const auto &d = gRawDispatches[link.dispatchIdx];
		const auto &uav = d.uavs[link.uavIdx];

		int foundId = -1;
		for (size_t a = 0; a < accumulators.size(); ++a) {
			if (matchesAccumulator(accumulators[a], d, uav)) {
				foundId = static_cast<int>(a);
				break;
			}
		}

		if (foundId < 0) {
			foundId = static_cast<int>(accumulators.size());
			PreSkinAccumulator acc;
			acc.merged.id = static_cast<unsigned>(foundId);
			acc.merged.csHash = d.csHash;
			acc.merged.csModel = d.csModel;
			acc.merged.gx = d.gx;
			acc.merged.gy = d.gy;
			acc.merged.gz = d.gz;
			acc.merged.uav = uav;
			acc.merged.cbvs = d.cbvs;
			accumulators.push_back(std::move(acc));
		}

		auto &acc = accumulators[foundId];
		acc.merged.hits++;
		acc.memberDispatchIndices.push_back(link.dispatchIdx);
		for (const auto &s : d.srvs) {
			const std::pair<UINT, UINT> sk{s.space, s.slot};
			acc.srvGpuVas[sk].insert(s.gpuVa);
			acc.srvHashes[sk].insert(s.hash);
			if (!acc.srvRepresentative.count(sk))
				acc.srvRepresentative[sk] = s;
		}
		dispatchToPreskinId[key] = foundId;
	}

	gPreskins.reserve(accumulators.size());
	for (auto &acc : accumulators) {
		for (const auto &[sk, rep] : acc.srvRepresentative) {
			MergedSrv ms{};
			ms.slot = rep.slot;
			ms.space = rep.space;
			ms.hash = rep.hash;
			ms.gpuVa = rep.gpuVa;
			ms.bytes = rep.bytes;
			ms.stride = rep.stride;
			ms.elements = rep.elements;
			ms.root = rep.root;
			ms.dynamic = acc.srvGpuVas[sk].size() > 1 || acc.srvHashes[sk].size() > 1;
			acc.merged.srvs.push_back(ms);
		}
		std::sort(acc.merged.srvs.begin(), acc.merged.srvs.end(),
			[](const MergedSrv &a, const MergedSrv &b) {
				return std::tie(a.space, a.slot) < std::tie(b.space, b.slot);
			});
		InferPreSkinSlots(acc.merged);

		// Check if the inferred palette SRV was itself produced by an earlier Compute Dispatch
		// (e.g. a skirt-physics / bone-solver CS writing live bone matrices to palette_slot).
		if (acc.merged.paletteSlot >= 0) {
			for (size_t dIdx : acc.memberDispatchIndices) {
				const auto &d = gRawDispatches[dIdx];
				const CapturedBufferView *palSrv = nullptr;
				for (const auto &s : d.srvs) {
					if (static_cast<int>(s.slot) == acc.merged.paletteSlot && s.space == 0) {
						palSrv = &s;
						break;
					}
				}
				if (!palSrv || !palSrv->gpuVa)
					continue;
				const auto *prevFrame = d.frame > 0 ? &dispatchesByFrame[d.frame - 1] : nullptr;
				const DispatchMatch palProd = FindProducerDispatch(
					palSrv->gpuVa, d.frame, d.list, d.seq,
					dispatchesByFrame[d.frame], prevFrame);
				if (palProd.dispatchIdx != SIZE_MAX && palProd.dispatchIdx != dIdx) {
					const auto &pd = gRawDispatches[palProd.dispatchIdx];
					acc.merged.paletteProducer.valid = true;
					acc.merged.paletteProducer.csHash = pd.csHash;
					acc.merged.paletteProducer.gx = pd.gx;
					acc.merged.paletteProducer.gy = pd.gy;
					acc.merged.paletteProducer.gz = pd.gz;
					acc.merged.paletteProducer.uavSlot = pd.uavs[palProd.uavIdx].slot;
					break;
				}
			}
		}

		gPreskins.push_back(std::move(acc.merged));
	}

	// Step 3: Deduplicate Draws across frames.
	using DrawDedupKey = std::tuple<
		uint32_t, UINT, UINT64, UINT, UINT, UINT, INT,
		uint64_t, uint64_t, UINT, uint32_t, UINT, uint32_t, UINT, int>;
	std::map<DrawDedupKey, size_t> drawIndex;

	for (size_t i = 0; i < gRawDraws.size(); ++i) {
		const auto &raw = gRawDraws[i];
		const auto &link = drawLinks[i];
		int preskinId = -1;
		UINT64 vb0Off = 0;
		if (link.dispatchIdx != SIZE_MAX) {
			const auto it = dispatchToPreskinId.find({link.dispatchIdx, link.uavIdx});
			if (it != dispatchToPreskinId.end()) {
				preskinId = it->second;
				vb0Off = link.offsetInUav;
			}
		}

		if (preskinId < 0 && !raw.ibHash)
			continue;

		UINT vb0Stride = 0, vb1Stride = 0, vb2Stride = 0;
		uint32_t vb1Hash = 0, vb2Hash = 0;
		for (const auto &vb : raw.vbs) {
			if (vb.slot == 0) {
				vb0Stride = vb.stride;
			} else if (vb.slot == 1) {
				vb1Hash = vb.hash;
				vb1Stride = vb.stride;
			} else if (vb.slot == 2) {
				vb2Hash = vb.hash;
				vb2Stride = vb.stride;
			}
		}

		const DrawDedupKey key{
			raw.ibHash, raw.ibFormat, raw.ibViewBytes,
			raw.firstIndex, raw.indexCount, raw.instanceCount, raw.baseVertex,
			raw.psHash, raw.vsHash, vb0Stride, vb1Hash, vb1Stride, vb2Hash, vb2Stride,
			preskinId
		};
		const auto it = drawIndex.find(key);
		if (it == drawIndex.end()) {
			MergedDraw md{};
			md.ibHash = raw.ibHash;
			md.ibGpuVa = raw.ibGpuVa;
			md.ibFormat = raw.ibFormat;
			md.ibViewBytes = raw.ibViewBytes;
			md.firstIndex = raw.firstIndex;
			md.indexCount = raw.indexCount;
			md.instanceCount = raw.instanceCount;
			md.baseVertex = raw.baseVertex;
			md.psoIndex = raw.psoIndex;
			md.psHash = raw.psHash;
			md.psModel = raw.psModel;
			md.vsHash = raw.vsHash;
			md.vbs = raw.vbs;
			md.textures = raw.textures;
			md.preskinId = preskinId;
			md.vb0OffsetInUav = vb0Off;
			md.hits = 1;
			md.framesMask = raw.frame < 32 ? (1u << raw.frame) : 0u;
			drawIndex.emplace(key, gDraws.size());
			gDraws.push_back(std::move(md));
		} else {
			auto &md = gDraws[it->second];
			md.hits++;
			if (raw.frame < 32)
				md.framesMask |= (1u << raw.frame);
			if (!md.ibGpuVa && raw.ibGpuVa)
				md.ibGpuVa = raw.ibGpuVa;
			if (md.textures.empty() && !raw.textures.empty())
				md.textures = raw.textures;
		}
	}

	// Sort draws: linked draws first (by preskinId, IB, first, count), then unlinked draws.
	std::sort(gDraws.begin(), gDraws.end(), [](const MergedDraw &a, const MergedDraw &b) {
		const bool aLinked = a.preskinId >= 0;
		const bool bLinked = b.preskinId >= 0;
		if (aLinked != bLinked)
			return aLinked;
		if (a.preskinId != b.preskinId)
			return a.preskinId < b.preskinId;
		return std::tie(a.ibHash, a.firstIndex, a.indexCount, a.psHash) <
			std::tie(b.ibHash, b.firstIndex, b.indexCount, b.psHash);
	});

	for (const auto &d : gDraws) {
		if (d.preskinId >= 0)
			++gLinkedDrawCount;
	}

	// Step 4: Collect Phase 2 static DXIL/DXBC reflection layouts for all observed PS and CS shaders.
	std::map<uint64_t, std::string> shadersToReflect;
	for (const auto &d : gDraws) {
		if (d.psHash)
			shadersToReflect.emplace(d.psHash, "ps");
	}
	for (const auto &p : gPreskins) {
		if (p.csHash)
			shadersToReflect.emplace(p.csHash, "cs");
		if (p.paletteProducer.valid && p.paletteProducer.csHash)
			shadersToReflect.emplace(p.paletteProducer.csHash, "cs");
	}

	gShaderLayouts.reserve(shadersToReflect.size());
	for (const auto &[hash, stage] : shadersToReflect) {
		auto layout = DX12GetShaderResourceLayout(hash);
		if (!layout)
			continue;
		gShaderLayouts.push_back({hash, stage, std::move(layout)});
	}

	// Release raw capture buffers now that canonical results are built.
	gRawDispatches.clear();
	gRawDispatches.shrink_to_fit();
	gRawDraws.clear();
	gRawDraws.shrink_to_fit();
}

void PushUniqueHash(std::vector<uint32_t> &vec, uint32_t h)
{
	if (!h)
		return;
	if (std::find(vec.begin(), vec.end(), h) == vec.end())
		vec.push_back(h);
}

uint32_t CalcDx11BufferDescHash(uint32_t dataHash, UINT byteWidth, UINT bindFlags, UINT miscFlags = 0, UINT structureByteStride = 0)
{
	if (!byteWidth)
		return 0;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = byteWidth;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bindFlags;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = miscFlags;
	desc.StructureByteStride = structureByteStride;
	return crc32c_append(dataHash, reinterpret_cast<const uint8_t *>(&desc), sizeof(desc));
}

DXGI_FORMAT MakeBcOrRgbaTypelessFormat(DXGI_FORMAT fmt, bool includeRgba)
{
	switch (fmt) {
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
		return DXGI_FORMAT_BC1_TYPELESS;
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
		return DXGI_FORMAT_BC2_TYPELESS;
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
		return DXGI_FORMAT_BC3_TYPELESS;
	case DXGI_FORMAT_BC4_UNORM:
	case DXGI_FORMAT_BC4_SNORM:
		return DXGI_FORMAT_BC4_TYPELESS;
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC5_SNORM:
		return DXGI_FORMAT_BC5_TYPELESS;
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC6H_SF16:
		return DXGI_FORMAT_BC6H_TYPELESS;
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return DXGI_FORMAT_BC7_TYPELESS;
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return includeRgba ? DXGI_FORMAT_R8G8B8A8_TYPELESS : fmt;
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return includeRgba ? DXGI_FORMAT_B8G8R8A8_TYPELESS : fmt;
	default:
		return fmt;
	}
}

uint32_t HashTightTextureRowsCapped(
	const uint8_t *base,
	UINT64 rowPitch,
	UINT64 rowBytes,
	UINT rowCount,
	UINT64 maxBytes)
{
	uint32_t crc = 0;
	UINT64 remaining = maxBytes;
	for (UINT r = 0; r < rowCount && remaining > 0; ++r) {
		const size_t chunk = static_cast<size_t>((std::min)(rowBytes, remaining));
		crc = crc32c_append(crc, base + static_cast<size_t>(r) * rowPitch, chunk);
		remaining -= chunk;
	}
	return crc;
}

void AppendVbDx11HashesForBytes(
	const uint8_t *data,
	size_t availableBytes,
	UINT stride,
	UINT64 uavVertexCount,
	UINT64 ibReachVertexCount,
	std::vector<uint32_t> &out)
{
	if (!data || !availableBytes || availableBytes > UINT_MAX)
		return;

	std::vector<size_t> candidateLengths;
	auto addLen = [&](UINT64 len) {
		if (!len || len > availableBytes || len > UINT_MAX)
			return;
		const size_t sz = static_cast<size_t>(len);
		if (std::find(candidateLengths.begin(), candidateLengths.end(), sz) == candidateLengths.end())
			candidateLengths.push_back(sz);
	};

	if (ibReachVertexCount && stride)
		addLen(ibReachVertexCount * static_cast<UINT64>(stride));
	if (uavVertexCount && stride)
		addLen(uavVertexCount * static_cast<UINT64>(stride));
	addLen(availableBytes);

	for (size_t len : candidateLengths) {
		const uint32_t dataHash = crc32c_append(0, data, len);
		PushUniqueHash(out, CalcDx11BufferDescHash(dataHash, static_cast<UINT>(len), D3D11_BIND_VERTEX_BUFFER));
		PushUniqueHash(out, CalcDx11BufferDescHash(dataHash, static_cast<UINT>(len), D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE));
		if (stride) {
			PushUniqueHash(out, CalcDx11BufferDescHash(
				dataHash, static_cast<UINT>(len), D3D11_BIND_SHADER_RESOURCE,
				D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride));
		}
	}
}

struct BufferTask
{
	ID3D12Resource *source = nullptr;
	UINT64 sourceOffset = 0;
	UINT64 copyBytes = 0;
	UINT64 readbackOffset = 0;
	bool valid = false;
};

struct TextureTask
{
	ID3D12Resource *source = nullptr;
	D3D12_RESOURCE_DESC desc{};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT numRows = 0;
	UINT64 rowSizeInBytes = 0;
	UINT64 copyBytes = 0;
	D3D12_RESOURCE_STATES beforeState = D3D12_RESOURCE_STATE_COMMON;
	bool needsBarrier = false;
	std::vector<DXGI_FORMAT> viewFormats;
	std::vector<uint32_t> computedHashes;
	bool valid = false;
};

struct IbAnalysis
{
	std::vector<uint32_t> dx11Hashes;
	UINT64 maxVertexPlusOne = 0;
};

void PopulateDx11HashBridge(std::vector<MergedPreSkin> &preskins, std::vector<MergedDraw> &draws)
{
	using Microsoft::WRL::ComPtr;

	constexpr UINT64 kMaxSingleReadbackBytes = 16ull << 20;
	constexpr UINT64 kMaxTotalReadbackBytes = 64ull << 20;
	constexpr UINT64 kPlacementAlign = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

	// 1. Analytical DX11 VertexLimitRaise hashes (zero GPU readback required).
	for (auto &p : preskins) {
		const UINT64 vertexCount = p.uav.elements ? p.uav.elements :
			(p.uav.stride ? p.uav.bytes / p.uav.stride : 0);
		if (!vertexCount || vertexCount > (16ull << 20))
			continue;
		const UINT uavStride = p.uav.stride ? p.uav.stride : 40u;
		const UINT64 byteWidth64 = vertexCount * static_cast<UINT64>(uavStride);
		if (byteWidth64 <= UINT_MAX) {
			const UINT bw = static_cast<UINT>(byteWidth64);
			PushUniqueHash(p.dx11VlrHashes, CalcDx11BufferDescHash(
				0, bw, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_STREAM_OUTPUT));
			PushUniqueHash(p.dx11VlrHashes, CalcDx11BufferDescHash(
				0, bw, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS));
		}
		if (uavStride != 40u && vertexCount * 40ull <= UINT_MAX) {
			const UINT bw40 = static_cast<UINT>(vertexCount * 40ull);
			PushUniqueHash(p.dx11VlrHashes, CalcDx11BufferDescHash(
				0, bw40, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_STREAM_OUTPUT));
		}
	}

	if (preskins.empty() && draws.empty())
		return;

	std::unordered_set<uint32_t> skinnedIbHashes;
	for (const auto &d : draws) {
		if (d.preskinId >= 0 && d.ibHash)
			skinnedIbHashes.insert(d.ibHash);
	}
	const bool readbackAllDraws = preskins.empty() && draws.size() <= 32;

	ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12CommandQueueState::Acquire());
	if (!queue)
		return;
	ComPtr<ID3D12Device> device;
	if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device || FAILED(device->GetDeviceRemovedReason()))
		return;



	std::map<std::pair<UINT64, UINT64>, size_t> bufferTaskIndex;
	std::vector<BufferTask> bufferTasks;
	std::map<std::pair<ID3D12Resource *, UINT64>, size_t> textureTaskIndex;
	std::vector<TextureTask> textureTasks;
	std::vector<ID3D12Resource *> retainedResources;

	auto releaseRetained = [&]() {
		for (ID3D12Resource *res : retainedResources) {
			if (res)
				DX12ReleaseRetainedResource(res);
		}
		retainedResources.clear();
	};

	UINT64 totalReadbackBytes = 0;
	auto alignUp = [](UINT64 v, UINT64 a) -> UINT64 {
		return (v + a - 1) & ~(a - 1);
	};

	auto enqueueBuffer = [&](UINT64 gpuVa, UINT64 bytes) -> void {
		if (!gpuVa || !bytes || bytes > kMaxSingleReadbackBytes)
			return;
		const std::pair<UINT64, UINT64> key{gpuVa, bytes};
		if (bufferTaskIndex.count(key))
			return;
		DX12BufferResourceSummary summary{};
		ComPtr<ID3D12Resource> source;
		source.Attach(DX12AcquireUniqueBufferAllocation(gpuVa, summary, bytes));
		if (!source || !summary.hasResourceDesc || summary.resourceOffset >= summary.resourceDesc.Width)
			return;
		const UINT64 avail = summary.resourceDesc.Width - summary.resourceOffset;
		const UINT64 copyBytes = (std::min)(bytes, avail);
		if (!copyBytes)
			return;
		D3D12_HEAP_PROPERTIES heap{};
		D3D12_HEAP_FLAGS heapFlags{};
		if (FAILED(summary.resource->GetHeapProperties(&heap, &heapFlags)) ||
			(heapFlags & (D3D12_HEAP_FLAG_HARDWARE_PROTECTED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)) ||
			(heap.Type != D3D12_HEAP_TYPE_DEFAULT &&
				heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
				heap.Type != D3D12_HEAP_TYPE_GPU_UPLOAD))
			return;
		ComPtr<ID3D12Device> resDev;
		if (FAILED(summary.resource->GetDevice(IID_PPV_ARGS(&resDev))) || resDev.Get() != device.Get())
			return;
		const UINT64 alignedOff = alignUp(totalReadbackBytes, kPlacementAlign);
		if (alignedOff + copyBytes > kMaxTotalReadbackBytes)
			return;
		retainedResources.push_back(source.Detach());

		BufferTask task{};
		task.source = summary.resource;
		task.sourceOffset = summary.resourceOffset;
		task.copyBytes = copyBytes;
		task.readbackOffset = alignedOff;
		task.valid = true;
		totalReadbackBytes = alignedOff + copyBytes;
		bufferTaskIndex.emplace(key, bufferTasks.size());
		bufferTasks.push_back(task);
	};

	auto enqueueTexture = [&](const CapturedTextureSrv &tex) -> void {
		if (!tex.resource || !tex.resourceGeneration)
			return;
		const std::pair<ID3D12Resource *, UINT64> key{tex.resource, tex.resourceGeneration};
		auto existing = textureTaskIndex.find(key);
		if (existing != textureTaskIndex.end()) {
			auto &t = textureTasks[existing->second];
			const DXGI_FORMAT vf = static_cast<DXGI_FORMAT>(tex.viewFormat);
			if (vf != DXGI_FORMAT_UNKNOWN &&
				std::find(t.viewFormats.begin(), t.viewFormats.end(), vf) == t.viewFormats.end())
				t.viewFormats.push_back(vf);
			return;
		}

		// A descriptor can outlive its allocation. Pin its exact generation before calling COM.
		ComPtr<ID3D12Resource> source;
		source.Attach(DX12AcquireTrackedViewResource(tex.resource, tex.resourceGeneration));
		if (!source || DX12SubmittedTextureLayouts::HasTextureHistory(source.Get()))
			return;
		const auto desc = source->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			desc.SampleDesc.Count != 1 ||
			desc.Width == 0 || desc.Width > 8192 ||
			desc.Height == 0 || desc.Height > 8192 ||
			(desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
				D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
				D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
			return;
		if (!DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, static_cast<UINT>(desc.Width)) ||
			!DX12TextureHashUtils::Texture2DTopMipRowCount(desc.Format, desc.Height))
			return;

		D3D12_HEAP_PROPERTIES heap{};
		D3D12_HEAP_FLAGS heapFlags{};
		if (FAILED(source->GetHeapProperties(&heap, &heapFlags)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT ||
			(heapFlags & (D3D12_HEAP_FLAG_HARDWARE_PROTECTED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)))
			return;
		ComPtr<ID3D12Device> resDev;
		if (FAILED(tex.resource->GetDevice(IID_PPV_ARGS(&resDev))) || resDev.Get() != device.Get())
			return;

		const UINT64 alignedOff = alignUp(totalReadbackBytes, kPlacementAlign);
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
		UINT numRows = 0;
		UINT64 rowSize = 0;
		UINT64 copyTotal = 0;
		device->GetCopyableFootprints(&desc, 0, 1, alignedOff, &fp, &numRows, &rowSize, &copyTotal);
		if (!copyTotal || copyTotal == UINT64_MAX || copyTotal > kMaxSingleReadbackBytes ||
			alignedOff + copyTotal > kMaxTotalReadbackBytes)
			return;

		D3D12_RESOURCE_STATES sub0State{};
		// Never guess the state for a split, unobserved or still-uploading texture.
		if (!DX12GetTextureSubresource0State(source.Get(), &sub0State) ||
			(sub0State & D3D12_RESOURCE_STATE_COPY_DEST))
			return;
		const bool needsBarrier = sub0State != D3D12_RESOURCE_STATE_COMMON &&
			!(sub0State & D3D12_RESOURCE_STATE_COPY_SOURCE);
		retainedResources.push_back(source.Detach());

		TextureTask task{};
		task.source = tex.resource;
		task.desc = desc;
		task.footprint = fp;
		task.numRows = numRows;
		task.rowSizeInBytes = rowSize;
		task.copyBytes = copyTotal;
		task.beforeState = sub0State;
		task.needsBarrier = needsBarrier;
		if (tex.viewFormat != 0)
			task.viewFormats.push_back(static_cast<DXGI_FORMAT>(tex.viewFormat));
		task.valid = true;
		totalReadbackBytes = alignedOff + copyTotal;
		textureTaskIndex.emplace(key, textureTasks.size());
		textureTasks.push_back(std::move(task));
	};

	for (const auto &p : preskins) {
		for (const auto &s : p.srvs) {
			if (s.space == 0 &&
				(static_cast<int>(s.slot) == p.blendSlot || static_cast<int>(s.slot) == p.positionSlot)) {
				enqueueBuffer(s.gpuVa, s.bytes);
			}
		}
	}

	for (const auto &d : draws) {
		const bool eligible = d.preskinId >= 0 ||
			(d.ibHash && skinnedIbHashes.count(d.ibHash) > 0) ||
			readbackAllDraws;
		if (!eligible)
			continue;
		enqueueBuffer(d.ibGpuVa, d.ibViewBytes);
		for (const auto &vb : d.vbs) {
			if (vb.slot >= 1 || d.preskinId < 0)
				enqueueBuffer(vb.gpuVa, vb.bytes);
		}
		for (const auto &tex : d.textures)
			enqueueTexture(tex);
	}

	if (!totalReadbackBytes || (bufferTasks.empty() && textureTasks.empty())) {
		releaseRetained();
		return;
	}

	D3D12_HEAP_PROPERTIES rbHeap{};
	rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = alignUp(totalReadbackBytes, 256);
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> readbackBuffer;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> cmdList;
	ComPtr<ID3D12Fence> fence;
	if (FAILED(device->CreateCommittedResource(
			&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readbackBuffer))) ||
		FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
		FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&cmdList))) ||
		FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
		releaseRetained();
		return;
	}

	std::vector<D3D12_RESOURCE_BARRIER> beforeBarriers;
	std::vector<D3D12_RESOURCE_BARRIER> afterBarriers;
	beforeBarriers.reserve(textureTasks.size());
	afterBarriers.reserve(textureTasks.size());

	for (const auto &t : textureTasks) {
		if (!t.valid || !t.needsBarrier)
			continue;
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = t.source;
		b.Transition.Subresource = 0;
		b.Transition.StateBefore = t.beforeState;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		beforeBarriers.push_back(b);

		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		b.Transition.StateAfter = t.beforeState;
		afterBarriers.push_back(b);
	}

	if (!beforeBarriers.empty())
		cmdList->ResourceBarrier(static_cast<UINT>(beforeBarriers.size()), beforeBarriers.data());

	for (const auto &b : bufferTasks) {
		if (!b.valid)
			continue;
		cmdList->CopyBufferRegion(readbackBuffer.Get(), b.readbackOffset, b.source, b.sourceOffset, b.copyBytes);
	}

	for (const auto &t : textureTasks) {
		if (!t.valid)
			continue;
		D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
		src.pResource = t.source;
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = 0;
		dst.pResource = readbackBuffer.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = t.footprint;
		cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	}

	if (!afterBarriers.empty())
		cmdList->ResourceBarrier(static_cast<UINT>(afterBarriers.size()), afterBarriers.data());

	if (FAILED(cmdList->Close())) {
		releaseRetained();
		return;
	}

	HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!eventHandle) {
		releaseRetained();
		return;
	}

	ID3D12CommandList *execLists[]{cmdList.Get()};
	queue->ExecuteCommandLists(1, execLists);
	const HRESULT signal = queue->Signal(fence.Get(), 1);
	if (SUCCEEDED(signal) && fence->GetCompletedValue() == 0 && SUCCEEDED(fence->SetEventOnCompletion(1, eventHandle)))
		WaitForSingleObject(eventHandle, DX12ResourceDumpGpuCopy::CopyFenceTimeoutMs());
	const UINT64 completed = fence->GetCompletedValue();
	if (completed == 0 && SUCCEEDED(device->GetDeviceRemovedReason())) {
		// The queue may still be reading the sources. Retire the entire submission together.
		DX12ResourceDumpGpuCopy::RetiredCopy pending;
		pending.fence = fence.Detach();
		pending.eventHandle = eventHandle;
		pending.device = device.Detach();
		pending.commandList = cmdList.Detach();
		pending.allocator = allocator.Detach();
		pending.sources = std::move(retainedResources);
		pending.readbacks.push_back(readbackBuffer.Detach());
		DX12ResourceDumpGpuCopy::Retire(std::move(pending));
		return;
	}
	CloseHandle(eventHandle);
	if (completed == UINT64_MAX || !completed || FAILED(signal)) {
		releaseRetained();
		return;
	}

	const D3D12_RANGE readRange{0, static_cast<SIZE_T>(totalReadbackBytes)};
	void *mappedPtr = nullptr;
	if (FAILED(readbackBuffer->Map(0, &readRange, &mappedPtr)) || !mappedPtr) {
		releaseRetained();
		return;
	}
	const auto *mappedBytes = static_cast<const uint8_t *>(mappedPtr);

	// Compute texture DX11 hashes once per unique TextureTask.
	for (auto &t : textureTasks) {
		if (!t.valid)
			continue;
		uint32_t cachedHash = 0;
		if (DX12TryGetTextureHash(t.source, &cachedHash) && cachedHash)
			PushUniqueHash(t.computedHashes, cachedHash);

		const UINT width = static_cast<UINT>(t.desc.Width);
		const UINT rowCount = DX12TextureHashUtils::Texture2DTopMipRowCount(t.desc.Format, t.desc.Height);
		const UINT64 rowBytes = DX12TextureHashUtils::Texture2DTopMipRowBytes(t.desc.Format, width);
		const UINT64 rowPitch = t.footprint.Footprint.RowPitch;
		if (!rowCount || !rowBytes || rowPitch < rowBytes ||
			t.footprint.Offset + static_cast<UINT64>(rowCount - 1) * rowPitch + rowBytes > totalReadbackBytes)
			continue;

		const uint8_t *texBase = mappedBytes + t.footprint.Offset;
		const UINT64 fullTightBytes = rowBytes * static_cast<UINT64>(rowCount);
		const uint32_t dataHashFull = HashTightTextureRowsCapped(
			texBase, rowPitch, rowBytes, rowCount, fullTightBytes);

		std::vector<uint32_t> dataHashes{dataHashFull};
		const UINT64 legacyLimit = static_cast<UINT64>(t.desc.Width) *
			static_cast<UINT64>(t.desc.Height) *
			static_cast<UINT64>(t.desc.DepthOrArraySize ? t.desc.DepthOrArraySize : 1);
		if (legacyLimit > 0 && legacyLimit < fullTightBytes) {
			const uint32_t dataHashLegacy = HashTightTextureRowsCapped(
				texBase, rowPitch, rowBytes, rowCount, legacyLimit);
			if (dataHashLegacy != dataHashFull)
				dataHashes.push_back(dataHashLegacy);
		}

		std::vector<DXGI_FORMAT> candidateFormats;
		auto addFmt = [&](DXGI_FORMAT f) {
			if (f == DXGI_FORMAT_UNKNOWN)
				return;
			if (std::find(candidateFormats.begin(), candidateFormats.end(), f) == candidateFormats.end())
				candidateFormats.push_back(f);
		};
		addFmt(t.desc.Format);
		for (DXGI_FORMAT vf : t.viewFormats)
			addFmt(vf);
		addFmt(MakeBcOrRgbaTypelessFormat(t.desc.Format, false));
		addFmt(MakeBcOrRgbaTypelessFormat(t.desc.Format, true));

		for (uint32_t dh : dataHashes) {
			for (DXGI_FORMAT fmt : candidateFormats) {
				D3D12_RESOURCE_DESC variant = t.desc;
				variant.Format = fmt;
				PushUniqueHash(t.computedHashes, DX12TextureHashUtils::Dx11StyleTexture2DDescHash(variant, dh));
			}
		}
	}

	// Compute IB DX11 hashes + max vertex reach per IB view & per PreSkin.
	std::map<std::pair<UINT64, UINT64>, IbAnalysis> ibResults;
	std::unordered_map<int, UINT64> preskinMaxReach;

	auto getBufferSlice = [&](UINT64 gpuVa, UINT64 bytes, size_t *lenOut) -> const uint8_t * {
		const auto it = bufferTaskIndex.find({gpuVa, bytes});
		if (it == bufferTaskIndex.end())
			return nullptr;
		const auto &task = bufferTasks[it->second];
		if (!task.valid || task.readbackOffset + task.copyBytes > totalReadbackBytes)
			return nullptr;
		*lenOut = static_cast<size_t>(task.copyBytes);
		return mappedBytes + task.readbackOffset;
	};

	for (auto &d : draws) {
		size_t ibLen = 0;
		const uint8_t *ibPtr = getBufferSlice(d.ibGpuVa, d.ibViewBytes, &ibLen);
		if (ibPtr && ibLen && ibLen <= UINT_MAX) {
			const std::pair<UINT64, UINT64> ibKey{d.ibGpuVa, d.ibViewBytes};
			auto &analysis = ibResults[ibKey];
			if (analysis.dx11Hashes.empty()) {
				const uint32_t dataHash = crc32c_append(0, ibPtr, ibLen);
				PushUniqueHash(analysis.dx11Hashes, CalcDx11BufferDescHash(
					dataHash, static_cast<UINT>(ibLen), D3D11_BIND_INDEX_BUFFER));
				PushUniqueHash(analysis.dx11Hashes, CalcDx11BufferDescHash(
					dataHash, static_cast<UINT>(ibLen), D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE));

				if (static_cast<DXGI_FORMAT>(d.ibFormat) == DXGI_FORMAT_R16_UINT && (ibLen % 2) == 0) {
					const size_t count16 = ibLen / 2;
					const auto *idx16 = reinterpret_cast<const uint16_t *>(ibPtr);
					uint32_t maxIdx = 0;
					bool any = false;
					for (size_t k = 0; k < count16; ++k) {
						if (idx16[k] != 0xFFFFu) {
							maxIdx = (std::max<uint32_t>)(maxIdx, idx16[k]);
							any = true;
						}
					}
					if (any)
						analysis.maxVertexPlusOne = static_cast<UINT64>(maxIdx) + 1;
					if (count16 <= 262144) {
						std::vector<uint32_t> widened(count16);
						for (size_t k = 0; k < count16; ++k)
							widened[k] = idx16[k];
						const UINT wideBytes = static_cast<UINT>(count16 * sizeof(uint32_t));
						const uint32_t wideData = crc32c_append(
							0, reinterpret_cast<const uint8_t *>(widened.data()), wideBytes);
						PushUniqueHash(analysis.dx11Hashes, CalcDx11BufferDescHash(
							wideData, wideBytes, D3D11_BIND_INDEX_BUFFER));
					}
				} else if (static_cast<DXGI_FORMAT>(d.ibFormat) == DXGI_FORMAT_R32_UINT && (ibLen % 4) == 0) {
					const size_t count32 = ibLen / 4;
					const auto *idx32 = reinterpret_cast<const uint32_t *>(ibPtr);
					uint32_t maxIdx = 0;
					bool any = false;
					for (size_t k = 0; k < count32; ++k) {
						if (idx32[k] != 0xFFFFFFFFu) {
							maxIdx = (std::max<uint32_t>)(maxIdx, idx32[k]);
							any = true;
						}
					}
					if (any)
						analysis.maxVertexPlusOne = static_cast<UINT64>(maxIdx) + 1;
				}
			}
			d.dx11IbHashes = analysis.dx11Hashes;
			if (d.preskinId >= 0 && analysis.maxVertexPlusOne) {
				auto &reach = preskinMaxReach[d.preskinId];
				reach = (std::max)(reach, analysis.maxVertexPlusOne);
			}
		}

		for (auto &tex : d.textures) {
			const auto it = textureTaskIndex.find({tex.resource, tex.resourceGeneration});
			if (it != textureTaskIndex.end())
				tex.dx11Hashes = textureTasks[it->second].computedHashes;
		}
	}

	// Compute PreSkin Blend & Position DX11 hashes.
	for (auto &p : preskins) {
		const UINT64 uavVerts = p.uav.elements ? p.uav.elements :
			(p.uav.stride ? p.uav.bytes / p.uav.stride : 0);
		const auto reachIt = preskinMaxReach.find(static_cast<int>(p.id));
		const UINT64 ibReach = reachIt != preskinMaxReach.end() ? reachIt->second : 0;

		for (const auto &s : p.srvs) {
			if (s.space != 0)
				continue;
			const bool isBlend = static_cast<int>(s.slot) == p.blendSlot;
			const bool isPos = static_cast<int>(s.slot) == p.positionSlot;
			if (!isBlend && !isPos)
				continue;
			size_t len = 0;
			const uint8_t *ptr = getBufferSlice(s.gpuVa, s.bytes, &len);
			if (!ptr || !len)
				continue;
			const UINT effStride = isBlend && p.blendStride ? p.blendStride :
				(s.stride ? s.stride : (uavVerts && (s.bytes % uavVerts) == 0 ? static_cast<UINT>(s.bytes / uavVerts) : 0));
			AppendVbDx11HashesForBytes(
				ptr, len, effStride, uavVerts, ibReach,
				isBlend ? p.dx11BlendHashes : p.dx11PositionHashes);
		}
	}

	// Compute Draw VB (vb1/vb2 texcoord/color) DX11 hashes.
	for (auto &d : draws) {
		UINT64 uavVerts = 0;
		if (d.preskinId >= 0 && static_cast<size_t>(d.preskinId) < preskins.size()) {
			const auto &p = preskins[static_cast<size_t>(d.preskinId)];
			uavVerts = p.uav.elements ? p.uav.elements : (p.uav.stride ? p.uav.bytes / p.uav.stride : 0);
		}
		UINT64 ibReach = 0;
		const auto ibIt = ibResults.find({d.ibGpuVa, d.ibViewBytes});
		if (ibIt != ibResults.end())
			ibReach = ibIt->second.maxVertexPlusOne;

		for (auto &vb : d.vbs) {
			if (vb.slot == 0 && d.preskinId >= 0)
				continue;
			size_t len = 0;
			const uint8_t *ptr = getBufferSlice(vb.gpuVa, vb.bytes, &len);
			if (!ptr || !len)
				continue;
			AppendVbDx11HashesForBytes(ptr, len, vb.stride, uavVerts, ibReach, vb.dx11Hashes);
			if (vb.slot == 1) {
				for (uint32_t h : vb.dx11Hashes)
					PushUniqueHash(d.dx11Vb1Hashes, h);
			}
		}
	}

	const D3D12_RANGE noWrites{0, 0};
	readbackBuffer->Unmap(0, &noWrites);
	releaseRetained();
}

void AppendHashListJson(std::string &out, const std::vector<uint32_t> &hashes)
{
	out += '[';
	for (size_t i = 0; i < hashes.size(); ++i) {
		if (i)
			out += ',';
		out += DX12Mcp::Quote(Hex32(hashes[i]));
	}
	out += ']';
}

void AppendSlotArray(std::string &out, uint64_t mask)
{
	out += '[';
	bool first = true;
	for (uint32_t i = 0; i < 64; ++i) {
		if ((mask & (uint64_t{1} << i)) == 0)
			continue;
		if (!first)
			out += ',';
		first = false;
		out += std::to_string(i);
	}
	out += ']';
}

std::string SerializePreSkin(const MergedPreSkin &p)
{
	std::string s;
	s.reserve(768);
	s += "{\"id\":" + std::to_string(p.id);
	s += ",\"cs\":" + DX12Mcp::Quote(Hex64(p.csHash));
	s += ",\"cs_model\":" + DX12Mcp::Quote(p.csModel);
	s += ",\"groups\":[" + std::to_string(p.gx) + "," + std::to_string(p.gy) + "," + std::to_string(p.gz) + "]";
	s += ",\"hits\":" + std::to_string(p.hits);
	s += ",\"uav\":{\"slot\":" + std::to_string(p.uav.slot) +
		",\"space\":" + std::to_string(p.uav.space) +
		",\"hash\":" + DX12Mcp::Quote(Hex32(p.uav.hash)) +
		",\"gpu_va\":" + DX12Mcp::Quote(HexVa(p.uav.gpuVa)) +
		",\"bytes\":" + std::to_string(p.uav.bytes) +
		",\"stride\":" + std::to_string(p.uav.stride) +
		",\"elements\":" + std::to_string(p.uav.elements) +
		",\"root\":" + (p.uav.root ? "true" : "false") + "}";

	s += ",\"srvs\":[";
	for (size_t i = 0; i < p.srvs.size(); ++i) {
		if (i)
			s += ',';
		const auto &v = p.srvs[i];
		s += "{\"slot\":" + std::to_string(v.slot) +
			",\"space\":" + std::to_string(v.space) +
			",\"hash\":" + DX12Mcp::Quote(Hex32(v.hash)) +
			",\"gpu_va\":" + DX12Mcp::Quote(HexVa(v.gpuVa)) +
			",\"bytes\":" + std::to_string(v.bytes) +
			",\"stride\":" + std::to_string(v.stride) +
			",\"elements\":" + std::to_string(v.elements) +
			",\"dynamic\":" + (v.dynamic ? "true" : "false") +
			",\"root\":" + (v.root ? "true" : "false") + "}";
	}
	s += "]";

	s += ",\"cbvs\":[";
	for (size_t i = 0; i < p.cbvs.size(); ++i) {
		if (i)
			s += ',';
		const auto &c = p.cbvs[i];
		s += "{\"slot\":" + std::to_string(c.slot) +
			",\"space\":" + std::to_string(c.space) +
			",\"gpu_va\":" + DX12Mcp::Quote(HexVa(c.gpuVa)) +
			",\"bytes\":" + std::to_string(c.bytes) +
			",\"root\":" + (c.root ? "true" : "false") + "}";
	}
	s += "]";

	s += ",\"inferred\":{\"position_slot\":";
	s += p.positionSlot >= 0 ? std::to_string(p.positionSlot) : "null";
	s += ",\"blend_slot\":";
	s += p.blendSlot >= 0 ? std::to_string(p.blendSlot) : "null";
	s += ",\"blend_stride\":" + std::to_string(p.blendStride);
	s += ",\"palette_slot\":";
	s += p.paletteSlot >= 0 ? std::to_string(p.paletteSlot) : "null";
	s += ",\"recommended_shader\":" + DX12Mcp::Quote(p.recommendedShader) + "}";

	if (p.paletteProducer.valid) {
		s += ",\"palette_producer\":{\"cs\":" + DX12Mcp::Quote(Hex64(p.paletteProducer.csHash)) +
			",\"groups\":[" + std::to_string(p.paletteProducer.gx) + "," +
			std::to_string(p.paletteProducer.gy) + "," +
			std::to_string(p.paletteProducer.gz) + "]" +
			",\"uav_slot\":" + std::to_string(p.paletteProducer.uavSlot) + "}";
	}
	s += ",\"dx11_hashes\":{\"vlr\":";
	AppendHashListJson(s, p.dx11VlrHashes);
	s += ",\"blend\":";
	AppendHashListJson(s, p.dx11BlendHashes);
	s += ",\"position\":";
	AppendHashListJson(s, p.dx11PositionHashes);
	s += "}}";
	return s;
}

std::string SerializeDraw(const MergedDraw &d)
{
	std::string s;
	s.reserve(768);
	s += "{\"ib\":{\"hash\":" + DX12Mcp::Quote(Hex32(d.ibHash)) +
		",\"fmt\":" + DX12Mcp::Quote(IndexFormatName(d.ibFormat)) +
		",\"view_bytes\":" + std::to_string(d.ibViewBytes) + "}";
	s += ",\"first\":" + std::to_string(d.firstIndex);
	s += ",\"count\":" + std::to_string(d.indexCount);
	s += ",\"instances\":" + std::to_string(d.instanceCount);
	s += ",\"base_vertex\":" + std::to_string(d.baseVertex);
	s += ",\"pso\":" + std::to_string(d.psoIndex);
	s += ",\"ps\":" + DX12Mcp::Quote(d.psHash ? Hex64(d.psHash) : std::string{});
	s += ",\"ps_model\":" + DX12Mcp::Quote(d.psModel);
	s += ",\"vs\":" + DX12Mcp::Quote(d.vsHash ? Hex64(d.vsHash) : std::string{});
	s += ",\"hits\":" + std::to_string(d.hits);
	s += ",\"preskin_id\":" + (d.preskinId >= 0 ? std::to_string(d.preskinId) : std::string("null"));
	if (d.preskinId >= 0)
		s += ",\"vb0_offset_in_uav\":" + std::to_string(d.vb0OffsetInUav);
	s += ",\"vbs\":[";
	for (size_t i = 0; i < d.vbs.size(); ++i) {
		if (i)
			s += ',';
		const auto &vb = d.vbs[i];
		s += "{\"slot\":" + std::to_string(vb.slot) +
			",\"hash\":" + DX12Mcp::Quote(Hex32(vb.hash)) +
			",\"gpu_va\":" + DX12Mcp::Quote(HexVa(vb.gpuVa)) +
			",\"bytes\":" + std::to_string(vb.bytes) +
			",\"stride\":" + std::to_string(vb.stride);
		if (!vb.dx11Hashes.empty()) {
			s += ",\"dx11_hashes\":";
			AppendHashListJson(s, vb.dx11Hashes);
		}
		s += "}";
	}
	s += "]";
	if (!d.dx11IbHashes.empty()) {
		s += ",\"dx11_ib_hashes\":";
		AppendHashListJson(s, d.dx11IbHashes);
	}
	if (!d.dx11Vb1Hashes.empty()) {
		s += ",\"dx11_vb1_hashes\":";
		AppendHashListJson(s, d.dx11Vb1Hashes);
	}
	if (!d.textures.empty()) {
		s += ",\"dx11_textures\":[";
		bool firstTex = true;
		for (const auto &tex : d.textures) {
			if (tex.dx11Hashes.empty())
				continue;
			if (!firstTex)
				s += ',';
			firstTex = false;
			s += "{\"slot\":" + std::to_string(tex.slot) +
				",\"space\":" + std::to_string(tex.space) +
				",\"fmt\":" + std::to_string(tex.viewFormat) +
				",\"width\":" + std::to_string(tex.width) +
				",\"height\":" + std::to_string(tex.height) +
				",\"mips\":" + std::to_string(tex.mipLevels) +
				",\"hashes\":";
			AppendHashListJson(s, tex.dx11Hashes);
			s += "}";
		}
		s += "]";
	}
	s += "}";
	return s;
}

std::string SerializeShaderLayout(const ShaderLayoutItem &item)
{
	std::string s;
	s.reserve(512);
	const auto &L = *item.layout;
	s += "{\"hash\":" + DX12Mcp::Quote(Hex64(item.hash));
	s += ",\"stage\":" + DX12Mcp::Quote(item.stage);
	s += ",\"source\":" + DX12Mcp::Quote(L.source);
	s += ",\"srv_texture2d_slots\":";
	AppendSlotArray(s, L.srvTexture2dMask);
	s += ",\"srv_texture_slots\":";
	AppendSlotArray(s, L.srvTextureMask);
	s += ",\"srv_buffer_slots\":";
	AppendSlotArray(s, L.srvBufferMask);
	s += ",\"uav_buffer_slots\":";
	AppendSlotArray(s, L.uavBufferMask);
	s += ",\"cbv_slots\":";
	AppendSlotArray(s, L.cbvMask);
	s += ",\"bindings\":[";
	for (size_t i = 0; i < L.bindings.size(); ++i) {
		if (i)
			s += ',';
		const auto &b = L.bindings[i];
		s += "{\"class\":" + DX12Mcp::Quote(dx12_shader_reflection::BindingClassName(b.bindingClass)) +
			",\"kind\":" + DX12Mcp::Quote(dx12_shader_reflection::ResourceKindName(b.kind)) +
			",\"reg\":" + std::to_string(b.reg) +
			",\"space\":" + std::to_string(b.space) +
			",\"count\":" + std::to_string(b.count) + "}";
	}
	s += "]}";
	return s;
}

const char *StateName(ProbeState state)
{
	switch (state) {
	case ProbeState::Armed: return "armed";
	case ProbeState::Processing: return "processing";
	case ProbeState::Ready: return "ready";
	default:                return "idle";
	}
}

} // namespace

void ObserveDispatch(
	ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime,
	UINT groupsX,
	UINT groupsY,
	UINT groupsZ)
{
	if (!groupsX || !groupsY || !groupsZ)
		return;
	const UINT64 seq = gSeq.fetch_add(1, std::memory_order_relaxed) + 1;
	if (!DX12Mcp::SkinProbeActive.load(std::memory_order_acquire))
		return;

	ID3D12PipelineState *pso = runtime.boundGamePipeline ? runtime.boundGamePipeline : runtime.pipelineState;
	DX12PsoShaderInfo psoInfo{};
	if (pso)
		DX12GetPipelineStateShaderInfo(pso, &psoInfo);
	const uint64_t csHash = psoInfo.hasCS ? psoInfo.cs :
		(runtime.cachedCsHashValid ? runtime.cachedCsHash : 0);

	ID3D12RootSignature *sig = runtime.computeRootSignature;
	if (!sig && psoInfo.psoIndex)
		DX12GetPsoRootSignature(psoInfo.psoIndex, &sig);
	if (!sig)
		return;

	DX12RootSignatureSummary rsSummary{};
	if (!DX12GetRootSignatureSummary(sig, &rsSummary) || !rsSummary.parsed)
		return;

	const auto csLayout = csHash ? DX12GetShaderResourceLayout(csHash) : nullptr;

	CapturedDispatch rec{};
	rec.seq = seq;
	rec.list = list;
	rec.csHash = csHash;
	rec.csModel = psoInfo.csModel;
	rec.gx = groupsX;
	rec.gy = groupsY;
	rec.gz = groupsZ;

	std::vector<UINT> offsets;
	for (const auto &param : rsSummary.parameters) {
		const UINT root = param.rootParameterIndex;
		if (root >= MaxRootParameters)
			continue;

		if (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			const auto &table = runtime.computeRootTables[root];
			if (!table.valid)
				continue;
			DX12DescriptorHeapSummary heap{};
			if (!ResolveHeapForTable(runtime, table, &heap))
				continue;
			const UINT64 base = (table.baseDescriptor.ptr - heap.gpuStart) / heap.increment;

			for (const auto &range : param.ranges) {
				if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
					continue;
				if (base + range.effectiveOffset >= heap.numDescriptors)
					continue;
				const UINT maxInHeap = static_cast<UINT>(heap.numDescriptors - (base + range.effectiveOffset));
				const UINT available = range.numDescriptors == UINT_MAX ?
					maxInHeap : (std::min<UINT>)(range.numDescriptors, maxInHeap);
				if (!available)
					continue;

				dx12_shader_reflection::BindingClass expectedClass = dx12_shader_reflection::BindingClass::Unknown;
				if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
					expectedClass = dx12_shader_reflection::BindingClass::UAV;
				else if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
					expectedClass = dx12_shader_reflection::BindingClass::SRV;
				else if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
					expectedClass = dx12_shader_reflection::BindingClass::CBV;
				else
					continue;

				AppendTableRangeOffsets(range, available, expectedClass, csLayout.get(), offsets);
				for (UINT off : offsets) {
					const SIZE_T cpuHandle = heap.cpuStart +
						static_cast<SIZE_T>(base + range.effectiveOffset + off) * heap.increment;
					DX12DescriptorSummary desc{};
					if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
						if (!DX12FindDescriptorSummaryByCpuHandle(cpuHandle, &desc) ||
							desc.kind != DescriptorKind::CBV)
							continue;
						CapturedCbvView cbv{};
						cbv.slot = range.baseShaderRegister + off;
						cbv.space = range.registerSpace;
						cbv.gpuVa = desc.gpuVirtualAddress;
						cbv.bytes = desc.cbvSize ? desc.cbvSize : desc.viewSize;
						cbv.root = false;
						rec.cbvs.push_back(cbv);
						continue;
					}

					if (!DX12FindNativePaletteView(cpuHandle, &desc))
						continue;
					if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
						if (desc.kind != DescriptorKind::UAV ||
							desc.viewDimension != D3D12_UAV_DIMENSION_BUFFER)
							continue;
						const UINT64 gpuVa = ComputeDescriptorGpuVa(desc);
						const UINT64 bytes = ComputeDescriptorViewBytes(desc);
						CapturedBufferView view{};
						view.slot = range.baseShaderRegister + off;
						view.space = range.registerSpace;
						view.gpuVa = gpuVa;
						view.bytes = bytes;
						view.stride = desc.structureByteStride;
						view.elements = desc.numElements;
						view.format = desc.viewFormat;
						view.hash = DX12HashDescriptorBufferView(&desc, gpuVa, bytes);
						view.root = false;
						rec.uavs.push_back(view);
					} else if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
						if (desc.kind != DescriptorKind::SRV ||
							desc.viewDimension != D3D12_SRV_DIMENSION_BUFFER)
							continue;
						const UINT64 gpuVa = ComputeDescriptorGpuVa(desc);
						const UINT64 bytes = ComputeDescriptorViewBytes(desc);
						CapturedBufferView view{};
						view.slot = range.baseShaderRegister + off;
						view.space = range.registerSpace;
						view.gpuVa = gpuVa;
						view.bytes = bytes;
						view.stride = desc.structureByteStride;
						view.elements = desc.numElements;
						view.format = desc.viewFormat;
						view.hash = DX12HashDescriptorBufferView(&desc, gpuVa, bytes);
						view.root = false;
						rec.srvs.push_back(view);
					}
				}
			}
		} else if (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
			param.parameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
			param.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
			const auto &rd = runtime.computeRootDescriptors[root];
			if (!rd.valid || !rd.address)
				continue;
			DX12BufferResourceSummary buf{};
			UINT64 bytes = 0;
			if (DX12ResolveBufferResourceByGpuVa(rd.address, 1, &buf) &&
				buf.hasResourceDesc && buf.resourceDesc.Width > buf.resourceOffset) {
				bytes = buf.resourceDesc.Width - buf.resourceOffset;
			}
			if (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
				CapturedCbvView cbv{};
				cbv.slot = param.shaderRegister;
				cbv.space = param.registerSpace;
				cbv.gpuVa = rd.address;
				cbv.bytes = bytes;
				cbv.root = true;
				rec.cbvs.push_back(cbv);
			} else {
				CapturedBufferView view{};
				view.slot = param.shaderRegister;
				view.space = param.registerSpace;
				view.gpuVa = rd.address;
				view.bytes = bytes;
				view.hash = DX12HashDescriptorBufferView(nullptr, rd.address, bytes);
				view.root = true;
				if (param.parameterType == D3D12_ROOT_PARAMETER_TYPE_UAV)
					rec.uavs.push_back(view);
				else
					rec.srvs.push_back(view);
			}
		}
	}

	if (rec.uavs.empty())
		return;

	std::lock_guard lock(gLock);
	if (gState != ProbeState::Armed || rec.seq <= gFrameBoundary)
		return;
	if (gRawDispatches.size() >= kMaxRawDispatches) {
		++gDroppedDispatches;
		return;
	}
	rec.frame = gCurrentFrame;
	gRawDispatches.push_back(std::move(rec));
}

void ObserveDrawIndexed(
	ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &runtime,
	UINT indexCount,
	UINT instanceCount,
	UINT firstIndex,
	INT baseVertex,
	UINT firstInstance)
{
	(void)firstInstance;
	if (!indexCount || !instanceCount)
		return;
	const UINT64 seq = gSeq.fetch_add(1, std::memory_order_relaxed) + 1;
	if (!DX12Mcp::SkinProbeActive.load(std::memory_order_acquire))
		return;

	const auto &ia = runtime.ia;
	if (!ia.hasIndexBuffer || !ia.indexBuffer.BufferLocation || !ia.indexBuffer.SizeInBytes)
		return;

	CapturedDraw rec{};
	rec.seq = seq;
	rec.list = list;
	rec.ibGpuVa = ia.indexBuffer.BufferLocation;
	rec.ibFormat = static_cast<UINT>(ia.indexBuffer.Format);
	rec.ibViewBytes = ia.indexBuffer.SizeInBytes;
	rec.ibHash = DX12HashIaBufferContentView(
		ia.indexBuffer.BufferLocation, ia.indexBuffer.SizeInBytes, 0, rec.ibFormat, 0);
	rec.firstIndex = firstIndex;
	rec.indexCount = indexCount;
	rec.instanceCount = instanceCount;
	rec.baseVertex = baseVertex;

	ID3D12PipelineState *pso = runtime.boundGamePipeline ? runtime.boundGamePipeline : runtime.pipelineState;
	if (pso) {
		DX12PsoShaderInfo psoInfo{};
		if (DX12GetPipelineStateShaderInfo(pso, &psoInfo)) {
			rec.psoIndex = psoInfo.psoIndex;
			if (psoInfo.hasPS) {
				rec.psHash = psoInfo.ps;
				rec.psModel = psoInfo.psModel;
			}
			if (psoInfo.hasVS)
				rec.vsHash = psoInfo.vs;
		}
	}

	for (UINT slot = 0; slot < MaxVertexBufferSlots; ++slot) {
		if (!ia.hasVertexBuffer[slot])
			continue;
		const auto &vb = ia.vertexBuffers[slot];
		if (!vb.BufferLocation || !vb.SizeInBytes)
			continue;
		CapturedVb item{};
		item.slot = slot;
		item.gpuVa = vb.BufferLocation;
		item.bytes = vb.SizeInBytes;
		item.stride = vb.StrideInBytes;
		item.hash = DX12HashIaBufferContentView(
			vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes, 0, slot);
		rec.vbs.push_back(item);
	}

	// Capture PS 2D texture bindings (t0..t11, space0) for the one-shot DX11 texture hash bridge.
	ID3D12RootSignature *gfxSig = runtime.graphicsRootSignature;
	if (!gfxSig && rec.psoIndex)
		DX12GetPsoRootSignature(rec.psoIndex, &gfxSig);
	if (gfxSig) {
		DX12RootSignatureSummary rsSummary{};
		if (DX12GetRootSignatureSummary(gfxSig, &rsSummary) && rsSummary.parsed) {
			const auto psLayout = rec.psHash ? DX12GetShaderResourceLayout(rec.psHash) : nullptr;
			constexpr UINT kMaxPsTexSlot = 12;
			uint32_t seenSlotsMask = 0;
			for (const auto &param : rsSummary.parameters) {
				if (param.rootParameterIndex >= MaxRootParameters ||
					param.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
					continue;
				if (param.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
					param.shaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL)
					continue;
				const auto &table = runtime.graphicsRootTables[param.rootParameterIndex];
				if (!table.valid)
					continue;
				DX12DescriptorHeapSummary heap{};
				if (!ResolveHeapForTable(runtime, table, &heap))
					continue;
				const UINT64 base = (table.baseDescriptor.ptr - heap.gpuStart) / heap.increment;
				for (const auto &range : param.ranges) {
					if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.registerSpace != 0)
						continue;
					if (range.baseShaderRegister >= kMaxPsTexSlot)
						continue;
					if (base + range.effectiveOffset >= heap.numDescriptors)
						continue;
					const UINT maxInHeap = static_cast<UINT>(heap.numDescriptors - (base + range.effectiveOffset));
					const UINT avail = range.numDescriptors == UINT_MAX ?
						maxInHeap : (std::min<UINT>)(range.numDescriptors, maxInHeap);
					const UINT maxOff = (std::min<UINT>)(avail, kMaxPsTexSlot - range.baseShaderRegister);
					for (UINT off = 0; off < maxOff; ++off) {
						const UINT slot = range.baseShaderRegister + off;
						if (seenSlotsMask & (1u << slot))
							continue;
						if (psLayout && !psLayout->HasSrvTexture2d(slot)) {
							// Old PSV records identify typed SRVs but omit their dimension.
							const auto *binding = psLayout->FindBinding(dx12_shader_reflection::BindingClass::SRV, slot);
							if (!binding || binding->kind != dx12_shader_reflection::ResourceKind::Unknown)
								continue;
						}
						const SIZE_T cpuHandle = heap.cpuStart +
							static_cast<SIZE_T>(base + range.effectiveOffset + off) * heap.increment;
						DX12DescriptorSummary desc{};
						if (!DX12FindNativeTexture2DSrv(cpuHandle, &desc) ||
							!desc.resource || !desc.viewResourceGeneration || !desc.hasResourceDesc ||
							desc.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
							desc.resourceDesc.SampleDesc.Count != 1 ||
							(desc.resourceDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
								D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
								D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
							continue;
						seenSlotsMask |= (1u << slot);
						CapturedTextureSrv tex{};
						tex.slot = slot;
						tex.space = 0;
						tex.resource = desc.resource;
						tex.resourceGeneration = desc.viewResourceGeneration;
						tex.viewFormat = desc.viewFormat;
						tex.width = static_cast<UINT>(desc.resourceDesc.Width);
						tex.height = desc.resourceDesc.Height;
						tex.mipLevels = desc.resourceDesc.MipLevels;
						rec.textures.push_back(tex);
					}
				}
			}
		}
	}

	std::lock_guard lock(gLock);
	if (gState != ProbeState::Armed || rec.seq <= gFrameBoundary)
		return;
	if (gRawDraws.size() >= kMaxRawDraws) {
		++gDroppedDraws;
		return;
	}
	rec.frame = gCurrentFrame;
	gRawDraws.push_back(std::move(rec));
}

void TickPresent()
{
	if (!DX12Mcp::SkinProbeActive.load(std::memory_order_acquire))
		return;

	bool finished = false;
	UINT64 finishedProbeId = 0;
	std::vector<MergedPreSkin> localPreskins;
	std::vector<MergedDraw> localDraws;
	{
		std::lock_guard lock(gLock);
		if (gState != ProbeState::Armed) {
			DX12Mcp::SkinProbeActive.store(false, std::memory_order_release);
			return;
		}
		gFrameBoundary = gSeq.load(std::memory_order_relaxed);
		++gFramesCaptured;
		if (gFramesCaptured >= gFramesRequested) {
			DX12Mcp::SkinProbeActive.store(false, std::memory_order_release);
			gState = ProbeState::Processing;
			FinalizeAnalysisLocked();
			finishedProbeId = gProbeId;
			localPreskins = std::move(gPreskins);
			localDraws = std::move(gDraws);
			finished = true;
		} else {
			++gCurrentFrame;
		}
	}

	if (finished) {
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
		PopulateDx11HashBridge(localPreskins, localDraws);
		std::lock_guard lock(gLock);
		if (gProbeId == finishedProbeId && gState == ProbeState::Processing) {
			gPreskins = std::move(localPreskins);
			gDraws = std::move(localDraws);
			gState = ProbeState::Ready;
		}
	}
}

void Clear()
{
	bool wasActive;
	{
		std::lock_guard lock(gLock);
		wasActive = DX12Mcp::SkinProbeActive.exchange(false, std::memory_order_acq_rel);
		gState = ProbeState::Idle;
		gFramesRequested = 0;
		gFramesCaptured = 0;
		gCurrentFrame = 0;
		gDroppedDispatches = 0;
		gDroppedDraws = 0;
		gRawDispatchesCount = 0;
		gRawDrawsCount = 0;
		gLinkedDrawCount = 0;
		gRawDispatches.clear();
		gRawDispatches.shrink_to_fit();
		gRawDraws.clear();
		gRawDraws.shrink_to_fit();
		gPreskins.clear();
		gPreskins.shrink_to_fit();
		gDraws.clear();
		gDraws.shrink_to_fit();
		gShaderLayouts.clear();
		gShaderLayouts.shrink_to_fit();
	}
	if (wasActive) {
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
	}
}

std::string Arm(unsigned frames)
{
	if (frames < kMinFrames || frames > kMaxFrames)
		return DX12Mcp::Error("SKIN_PROBE_ARM frames must be between 1 and 8.");

	{
		std::lock_guard lock(gLock);
		++gProbeId;
		gFrameBoundary = gSeq.load(std::memory_order_relaxed);
		gState = ProbeState::Armed;
		gFramesRequested = frames;
		gFramesCaptured = 0;
		gCurrentFrame = 0;
		gDroppedDispatches = 0;
		gDroppedDraws = 0;
		gRawDispatchesCount = 0;
		gRawDrawsCount = 0;
		gLinkedDrawCount = 0;
		gRawDispatches.clear();
		gRawDraws.clear();
		gPreskins.clear();
		gDraws.clear();
		gShaderLayouts.clear();
		DX12Mcp::SkinProbeActive.store(true, std::memory_order_release);
	}

	DX12HotPathState::Update();
	DX12CommandListRuntime::BumpTrackingGeneration();
	return Status();
}

std::string Status()
{
	std::lock_guard lock(gLock);
	const size_t rawDisp = gState == ProbeState::Armed ? gRawDispatches.size() : gRawDispatchesCount;
	const size_t rawDrw = gState == ProbeState::Armed ? gRawDraws.size() : gRawDrawsCount;
	return "{\"probe_id\":" + std::to_string(gProbeId) +
		",\"state\":" + DX12Mcp::Quote(StateName(gState)) +
		",\"frames_requested\":" + std::to_string(gFramesRequested) +
		",\"frames_captured\":" + std::to_string(gFramesCaptured) +
		",\"raw_dispatches\":" + std::to_string(rawDisp) +
		",\"raw_draws\":" + std::to_string(rawDrw) +
		",\"dropped_dispatches\":" + std::to_string(gDroppedDispatches) +
		",\"dropped_draws\":" + std::to_string(gDroppedDraws) +
		",\"preskin_count\":" + std::to_string(gPreskins.size()) +
		",\"draw_count\":" + std::to_string(gDraws.size()) +
		",\"linked_draw_count\":" + std::to_string(gLinkedDrawCount) +
		",\"shader_layout_count\":" + std::to_string(gShaderLayouts.size()) +
		",\"native_palette_views\":" +
		(DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) ? "true" : "false") + "}";
}

std::string Results(UINT64 probeId, std::string_view section, unsigned offset)
{
	std::lock_guard lock(gLock);
	if (gState != ProbeState::Ready)
		return DX12Mcp::Error("No completed skin probe results available.");
	if (probeId != 0 && probeId != gProbeId)
		return DX12Mcp::Error("Skin probe ID does not match the current completed probe.");

	size_t total = 0;
	if (section == "preskins")
		total = gPreskins.size();
	else if (section == "draws")
		total = gDraws.size();
	else if (section == "shaders")
		total = gShaderLayouts.size();
	else
		return DX12Mcp::Error("Unknown skin probe section (expected preskins, draws, or shaders).");

	std::string items = "[";
	size_t next = (std::min<size_t>)(offset, total);
	for (; next < total; ++next) {
		std::string elem;
		if (section == "preskins")
			elem = SerializePreSkin(gPreskins[next]);
		else if (section == "draws")
			elem = SerializeDraw(gDraws[next]);
		else
			elem = SerializeShaderLayout(gShaderLayouts[next]);

		if (next > offset && items.size() + elem.size() + 256 > kPageBudgetBytes)
			break;
		if (next > offset)
			items += ',';
		items += elem;
	}
	items += ']';

	return "{\"probe_id\":" + std::to_string(gProbeId) +
		",\"section\":" + DX12Mcp::Quote(section) +
		",\"offset\":" + std::to_string(offset) +
		",\"total\":" + std::to_string(total) +
		",\"next_offset\":" + std::to_string(next) +
		",\"items\":" + items + "}";
}

} // namespace DX12SkinProbe
