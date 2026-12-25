// DX12ShaderHunt: hunt state, simultaneous multi-target navigation, marking modes/actions and show_original.
// Split from DX12ShaderTools.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "IniHuntingMode.h"
#include "Config/DX12ShaderDirectory.h"
#include "crc32c.h"
#include <mutex>
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <map>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kCatVS = 1u << 0;
constexpr uint32_t kCatPS = 1u << 1;
constexpr uint32_t kCatCS = 1u << 2;
constexpr uint32_t kCatGS = 1u << 3;
constexpr uint32_t kCatDS = 1u << 4;
constexpr uint32_t kCatHS = 1u << 5;
constexpr uint32_t kCatIB = 1u << 6;
constexpr uint32_t kCatVB = 1u << 7;
constexpr uint32_t kCatRT = 1u << 8;

constexpr uint32_t kCatGraphicsShaders = kCatVS | kCatPS | kCatGS | kCatDS | kCatHS;
constexpr uint32_t kCatGraphicsAny = kCatGraphicsShaders | kCatIB | kCatVB | kCatRT;
constexpr uint32_t kCatAllShaders = kCatGraphicsShaders | kCatCS;

struct StageSelection
{
	std::set<UINT64> visited;
	UINT64 selectedHash = 0;
	size_t selected = 0;
	bool armed = false;
	int pendingDirection = 0;
};

struct IaVisit
{
	uint32_t viewHash = 0;
	UINT64 lastSubmittedPresent = 0;
	UINT lastIndexCount = 0;
	UINT lastFirstIndex = 0;
	UINT lastVertexCount = 0;
	UINT lastFirstVertex = 0;
	uint32_t slotMask = 0;
};

struct IaSelection
{
	std::map<uint32_t, IaVisit> active;
	uint32_t selectedHash = 0;
	uint32_t lastExpiredSelectedHash = 0;
	size_t selectedPosition = 0;
	int pendingDirection = 0;
};

struct RtVisit
{
	uint32_t displayHash = 0;
	UINT64 lastSubmittedPresent = 0;
};

struct RtSelection
{
	// Keyed by unwrapped ID3D12Resource* identity (never dereferenced) so two
	// render targets with identical descriptions remain individually selectable.
	std::map<uintptr_t, RtVisit> active;
	uintptr_t selectedKey = 0;
	uintptr_t lastExpiredSelectedKey = 0;
	size_t selectedPosition = 0;
	int pendingDirection = 0;
};

struct HuntIaVisitRecord
{
	uint32_t viewHash = 0;
	UINT indexCount = 0;
	UINT firstIndex = 0;
	UINT vertexCount = 0;
	UINT firstVertex = 0;
	uint32_t slotMask = 0;
};

struct HuntVbDrawVisit
{
	uint32_t selection = 0;
	uint32_t hash = 0;
	UINT slot = 0;
};

struct ShaderInfoCacheKey
{
	std::string stage;
	UINT64 hash = 0;

	bool operator==(const ShaderInfoCacheKey &other) const
	{
		return hash == other.hash && stage == other.stage;
	}
};

struct ShaderInfoCacheKeyHash
{
	size_t operator()(const ShaderInfoCacheKey &key) const
	{
		return std::hash<UINT64>()(key.hash) ^ (std::hash<std::string>()(key.stage) << 1);
	}
};

struct HuntIaBuffer
{
	const char *role = "";
	D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
	UINT size = 0;
	UINT stride = 0;
	UINT slot = 0;
	UINT format = 0;
	bool valid = false;
};

struct HuntDrawCoOccurrence
{
	UINT64 vs = 0;
	UINT64 ps = 0;
	UINT64 gs = 0;
	UINT64 ds = 0;
	UINT64 hs = 0;
	uint32_t ib = 0;
	std::vector<uint32_t> vbs;
	std::vector<uint32_t> rts;
};

struct HuntTargetAssociations
{
	std::set<UINT64> peerShaders;
	std::set<UINT64> vs;
	std::set<UINT64> ps;
	std::set<uint32_t> ibs;
	std::set<uint32_t> vbs;
	std::set<uint32_t> rts;
};

struct HuntCommandListVisits
{
	std::set<UINT64> vs;
	std::set<UINT64> ps;
	std::set<UINT64> cs;
	std::set<UINT64> gs;
	std::set<UINT64> ds;
	std::set<UINT64> hs;
	std::map<uint32_t, HuntIaVisitRecord> ib;
	std::map<uint32_t, HuntIaVisitRecord> vb;
	uint32_t vbSlotMask = 0;
	std::map<uintptr_t, uint32_t> rt;
	std::vector<HuntDrawCoOccurrence> coOccurrences;
};

struct PendingMarkSnapshot
{
	UINT64 hash = 0;
	const char *shortType = "";
	bool is64Bit = true;
};

struct RtDescHashPayload
{
	UINT dimension = 0;
	UINT64 width = 0;
	UINT height = 0;
	UINT16 depthOrArray = 0;
	UINT16 mipLevels = 0;
	UINT format = 0;
	UINT sampleCount = 0;
	UINT sampleQuality = 0;
	UINT flags = 0;
};

static constexpr size_t kHuntVisitsShardCount = 64;
struct HuntVisitsShard
{
	SRWLOCK lock = SRWLOCK_INIT;
	std::unordered_map<ID3D12GraphicsCommandList *, HuntCommandListVisits> entries;
};

SRWLOCK gHuntLock = SRWLOCK_INIT;
std::atomic<unsigned> gHuntingMode{ HUNTING_MODE_DISABLED };
std::mutex gHuntingModeMutex;
bool gHuntingKeysEnabled = true; // protected by gHuntingModeMutex
HuntVisitsShard gHuntVisitsShards[kHuntVisitsShardCount];

StageSelection gVS;
StageSelection gPS;
StageSelection gCS;
StageSelection gGS;
StageSelection gDS;
StageSelection gHS;
IaSelection gIB;
IaSelection gVB;
RtSelection gRT;
int gSelectedVbSlot = -1; // -1 = all slots, 0..31 = filtered single VB slot
uint32_t gObservedVbSlotMask = 0;
std::atomic<uint32_t> gActiveCategories{ 0 };
UINT64 gPresentFrames = 0;
int gBufferHashLifetime = -1;
UINT64 gLastOverlayStatsFrame = 0;
std::atomic<bool> gVerboseOverlay{ false };
std::atomic<bool> gTuneEnabled{ false };
float gTuneStep = 1.0f;
float gTuneValues[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

std::atomic<uint32_t> gMarkingMode{ static_cast<uint32_t>(DX12HuntMarkingMode::Skip) };
std::optional<DX12HuntMarkingMode> gLastConfiguredMarkingMode; // protected by gHuntingModeMutex
std::atomic<uint32_t> gMarkingActions{ DX12HuntMarkingAction::Default };
std::atomic<bool> gShowOriginal{ false };

std::wstring gLastMarkedHash; // protected by gHuntLock
std::string gLastMarkLog; // protected by gHuntLock
std::unordered_map<UINT64, HuntTargetAssociations> gShaderCoOccurrences; // protected by gHuntLock
std::unordered_map<uint32_t, HuntTargetAssociations> gIbCoOccurrences; // protected by gHuntLock
std::unordered_map<uint32_t, HuntTargetAssociations> gVbCoOccurrences; // protected by gHuntLock
std::unordered_map<uint32_t, HuntTargetAssociations> gRtCoOccurrences; // protected by gHuntLock
ULONGLONG gLastHuntingInputTick = 0; // protected by gHuntLock
constexpr ULONGLONG kHuntingBufferTimeoutMs = 60000ULL;
std::optional<PendingMarkSnapshot> gPendingMarkSnapshot; // protected by gHuntLock
std::atomic<bool> gHasPendingMarkSnapshot{ false };

std::mutex gShaderInfoCacheMutex;
std::wstring gShaderInfoCacheDir;
std::unordered_map<ShaderInfoCacheKey, std::wstring, ShaderInfoCacheKeyHash> gShaderInfoCache;

std::wstring LookupShaderFixInfoText(const char *stage, UINT64 hash)
{
	if (!stage || !*stage || !hash)
		return {};
	const std::wstring dir = DX12GetShaderFixesDirectory();

	std::lock_guard<std::mutex> lock(gShaderInfoCacheMutex);
	if (gShaderInfoCacheDir != dir) {
		gShaderInfoCacheDir = dir;
		gShaderInfoCache.clear();
	}
	const ShaderInfoCacheKey key{ stage, hash };
	if (const auto it = gShaderInfoCache.find(key); it != gShaderInfoCache.end())
		return it->second;

	std::wstring result;
	if (!dir.empty()) {
		wchar_t fileName[64];
		const wchar_t *suffixes[] = { L"_replace.txt", L".txt" };
		for (const wchar_t *suffix : suffixes) {
			swprintf_s(fileName, L"%016llx-%S%ls", static_cast<unsigned long long>(hash), stage, suffix);
			const std::wstring fullPath = (std::filesystem::path(dir) / fileName).native();
			FILE *file = _wfsopen(fullPath.c_str(), L"rb", _SH_DENYNO);
			if (!file)
				continue;
			char line[512] = {};
			const bool gotLine = fgets(line, static_cast<int>(sizeof(line)), file) != nullptr;
			fclose(file);
			if (!gotLine)
				break;
			const char *p = line;
			if (static_cast<unsigned char>(p[0]) == 0xEF &&
				static_cast<unsigned char>(p[1]) == 0xBB &&
				static_cast<unsigned char>(p[2]) == 0xBF) {
				p += 3;
			}
			while (*p == ' ' || *p == '\t')
				++p;
			if (p[0] == '/' && p[1] == '/') {
				p += 2;
				while (*p == ' ' || *p == '\t')
					++p;
			}
			size_t len = strlen(p);
			while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ' || p[len - 1] == '\t'))
				--len;
			if (len > 0) {
				int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, static_cast<int>(len), nullptr, 0);
				UINT cp = CP_UTF8;
				if (wlen <= 0) {
					cp = CP_ACP;
					wlen = MultiByteToWideChar(CP_ACP, 0, p, static_cast<int>(len), nullptr, 0);
				}
				if (wlen > 0) {
					result.resize(static_cast<size_t>(wlen));
					MultiByteToWideChar(cp, 0, p, static_cast<int>(len), &result[0], wlen);
				}
			}
			break;
		}
	}
	if (result.empty())
		DX12ModLookupShaderRegexInfoText(hash, &result);
	gShaderInfoCache.emplace(key, result);
	return result;
}

void TouchHuntingInputLocked()
{
	gLastHuntingInputTick = GetTickCount64();
}

void TimeoutHuntingBuffersLocked()
{
	auto clearStageVisited = [](StageSelection &stage) {
		stage.visited.clear();
		stage.selected = 0;
	};
	clearStageVisited(gVS);
	clearStageVisited(gPS);
	clearStageVisited(gCS);
	clearStageVisited(gGS);
	clearStageVisited(gDS);
	clearStageVisited(gHS);
	gIB.active.clear();
	gIB.selectedPosition = 0;
	gVB.active.clear();
	gVB.selectedPosition = 0;
	gRT.active.clear();
	gRT.selectedPosition = 0;
	gShaderCoOccurrences.clear();
	gIbCoOccurrences.clear();
	gVbCoOccurrences.clear();
	gRtCoOccurrences.clear();
}

HuntVisitsShard &HuntVisitsShardFor(ID3D12GraphicsCommandList *commandList)
{
	const UINT_PTR key = reinterpret_cast<UINT_PTR>(commandList);
	return gHuntVisitsShards[(key >> 4) % kHuntVisitsShardCount];
}

HuntIaBuffer MakeIaView(
	const char *role, UINT slot, UINT64 gpuVa, UINT size, UINT stride, UINT format)
{
	HuntIaBuffer buffer;
	buffer.role = role ? role : "";
	buffer.slot = slot;
	if (!gpuVa || !size)
		return buffer;
	buffer.gpuVa = gpuVa;
	buffer.size = size;
	buffer.stride = stride;
	buffer.format = format;
	buffer.valid = true;
	return buffer;
}

uint32_t ComputeRtDisplayHash(const DX12OutputDescriptor &out)
{
	if (out.descriptor.huntHash)
		return out.descriptor.huntHash;
	if (out.descriptor.hasResourceDesc) {
		const auto &d = out.descriptor.resourceDesc;
		const RtDescHashPayload payload{
			static_cast<UINT>(d.Dimension), d.Width, d.Height, d.DepthOrArraySize,
			d.MipLevels, static_cast<UINT>(d.Format), d.SampleDesc.Count,
			d.SampleDesc.Quality, static_cast<UINT>(d.Flags)
		};
		const uint32_t h = crc32c_append(0u, reinterpret_cast<const uint8_t *>(&payload), sizeof(payload));
		if (h)
			return h;
	}
	const uintptr_t ptr = reinterpret_cast<uintptr_t>(out.descriptor.resource);
	const uint32_t h = crc32c_append(0u, reinterpret_cast<const uint8_t *>(&ptr), sizeof(ptr));
	return h ? h : 1u;
}

UINT64 SelectedHashLocked(const StageSelection &stage)
{
	return stage.selectedHash;
}

void AddVisitedLocked(StageSelection &stage, UINT64 hash)
{
	if (!hash)
		return;
	const bool inserted = stage.visited.insert(hash).second;
	if (inserted && stage.armed && hash < stage.selectedHash)
		++stage.selected;
	DX12_PROF_COUNT("Rm.HuntVisitedWrite");
}

uint32_t IaSelectionHash(const HuntIaBuffer &buffer, uint32_t *viewHash = nullptr)
{
	DX12BufferResourceSummary summary;
	if (!buffer.valid || !DX12ResolveBufferResourceByGpuVa(buffer.gpuVa, buffer.size, &summary))
		return 0;
	const uint32_t selectionHash = DX12HashIaBufferContentView(summary.gpuVirtualAddress,
		buffer.size, buffer.stride, buffer.format, 0);
	if (viewHash && selectionHash) {
		*viewHash = summary.gpuVirtualAddress == buffer.gpuVa && buffer.slot == 0 ?
			selectionHash : DX12HashIaBufferContentView(
				buffer.gpuVa, buffer.size, buffer.stride, buffer.format, buffer.slot);
	}
	return selectionHash;
}

void ExpireInactiveIaLocked(IaSelection &selection)
{
	const UINT64 retained = static_cast<UINT64>(gBufferHashLifetime) + 1;
	const size_t removed = std::erase_if(selection.active, [retained](const auto &entry) {
		return gPresentFrames - entry.second.lastSubmittedPresent > retained;
	});
	if (!removed || !selection.selectedPosition)
		return;
	const auto selected = selection.active.find(selection.selectedHash);
	if (selected == selection.active.end()) {
		selection.lastExpiredSelectedHash = selection.selectedHash;
		selection.selectedHash = 0;
		selection.selectedPosition = 0;
	} else {
		selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), selected)) + 1;
	}
}

void ExpireInactiveRtLocked(RtSelection &selection)
{
	const UINT64 retained = static_cast<UINT64>(gBufferHashLifetime) + 1;
	const size_t removed = std::erase_if(selection.active, [retained](const auto &entry) {
		return gPresentFrames - entry.second.lastSubmittedPresent > retained;
	});
	if (!removed || !selection.selectedPosition)
		return;
	const auto selected = selection.active.find(selection.selectedKey);
	if (selected == selection.active.end()) {
		selection.lastExpiredSelectedKey = selection.selectedKey;
		selection.selectedKey = 0;
		selection.selectedPosition = 0;
	} else {
		selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), selected)) + 1;
	}
}

void PublishIaVisitsLocked(IaSelection &selection, const std::map<uint32_t, HuntIaVisitRecord> &visits)
{
	for (const auto &[selectionHash, record] : visits) {
		const auto [item, inserted] = selection.active.try_emplace(selectionHash, IaVisit{
			record.viewHash, gPresentFrames,
			record.indexCount, record.firstIndex, record.vertexCount, record.firstVertex, record.slotMask
		});
		item->second.lastSubmittedPresent = gPresentFrames;
		item->second.slotMask |= record.slotMask;
		if (record.indexCount) {
			item->second.lastIndexCount = record.indexCount;
			item->second.lastFirstIndex = record.firstIndex;
		}
		if (record.vertexCount) {
			item->second.lastVertexCount = record.vertexCount;
			item->second.lastFirstVertex = record.firstVertex;
		}
		if (inserted && selection.selectedHash) {
			if (selectionHash == selection.selectedHash) {
				selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), item)) + 1;
			} else if (selection.selectedPosition && selectionHash < selection.selectedHash) {
				++selection.selectedPosition;
			}
		}
		DX12_PROF_COUNT("Rm.HuntVisitedWrite");
	}
}

void PublishRtVisitsLocked(RtSelection &selection, const std::map<uintptr_t, uint32_t> &visits)
{
	for (const auto &[key, displayHash] : visits) {
		const auto [item, inserted] = selection.active.try_emplace(key, RtVisit{ displayHash, gPresentFrames });
		item->second.lastSubmittedPresent = gPresentFrames;
		if (inserted && selection.selectedKey) {
			if (key == selection.selectedKey) {
				selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), item)) + 1;
			} else if (selection.selectedPosition && key < selection.selectedKey) {
				++selection.selectedPosition;
			}
		}
		DX12_PROF_COUNT("Rm.HuntVisitedWrite");
	}
}

void ClearAllSelectionsLocked()
{
	gVS = StageSelection();
	gPS = StageSelection();
	gCS = StageSelection();
	gGS = StageSelection();
	gDS = StageSelection();
	gHS = StageSelection();
	gIB = IaSelection();
	gVB = IaSelection();
	gRT = RtSelection();
	gSelectedVbSlot = -1;
	gObservedVbSlotMask = 0;
	gShaderCoOccurrences.clear();
	gIbCoOccurrences.clear();
	gVbCoOccurrences.clear();
	gRtCoOccurrences.clear();
	gActiveCategories.store(0, std::memory_order_release);
}

size_t DisplayIndexLocked(const StageSelection &stage)
{
	return stage.armed && !stage.visited.empty() ? stage.selected + 1 : 0;
}

size_t DisplayIndexLocked(const IaSelection &selection)
{
	return selection.selectedPosition;
}

size_t DisplayIndexLocked(const RtSelection &selection)
{
	return selection.selectedPosition;
}

uint32_t SelectedIaHashLocked(const IaSelection &selection)
{
	auto it = selection.active.find(selection.selectedHash);
	return it != selection.active.end() ? it->second.viewHash : 0;
}

uint32_t SelectedRtHashLocked(const RtSelection &selection)
{
	auto it = selection.active.find(selection.selectedKey);
	return it != selection.active.end() ? it->second.displayHash : 0;
}

void ActivateCategoryLocked(uint32_t categoryBit)
{
	const uint32_t prev = gActiveCategories.load(std::memory_order_relaxed);
	if (!(prev & categoryBit))
		gActiveCategories.store(prev | categoryBit, std::memory_order_release);
}

void AdvanceStage(StageSelection &stage, uint32_t categoryBit, const char *stageName, int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	UINT64 hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	ActivateCategoryLocked(categoryBit);
	TouchHuntingInputLocked();
	if (!stage.visited.empty()) {
		const size_t size = stage.visited.size();
		auto current = stage.visited.find(stage.selectedHash);
		if (!stage.armed || current == stage.visited.end()) {
			stage.selected = delta < 0 ? size - 1 : 0;
			current = delta < 0 ? std::prev(stage.visited.end()) : stage.visited.begin();
		} else if (delta < 0) {
			stage.selected = (stage.selected + size - 1) % size;
			current = current == stage.visited.begin() ?
				std::prev(stage.visited.end()) : std::prev(current);
		} else {
			stage.selected = (stage.selected + 1) % size;
			if (++current == stage.visited.end())
				current = stage.visited.begin();
		}
		stage.selectedHash = *current;
		stage.armed = true;
		stage.pendingDirection = 0;
	} else {
		stage.pendingDirection = delta;
	}
	selected = DisplayIndexLocked(stage);
	count = stage.visited.size();
	hash = SelectedHashLocked(stage);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%016llx",
		stageName, selected, count, static_cast<unsigned long long>(hash));
}

void AdvanceIa(IaSelection &selection, uint32_t categoryBit, const char *stageName, int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	uint32_t hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	ActivateCategoryLocked(categoryBit);
	TouchHuntingInputLocked();
	if (!selection.active.empty()) {
		auto it = selection.active.find(selection.selectedHash);
		if (it == selection.active.end()) {
			if (gBufferHashLifetime >= 0 && selection.lastExpiredSelectedHash) {
				it = selection.active.lower_bound(selection.lastExpiredSelectedHash);
				if (delta < 0) {
					it = it == selection.active.begin() ? std::prev(selection.active.end()) : std::prev(it);
				} else if (it == selection.active.end()) {
					it = selection.active.begin();
				}
			} else {
				it = delta < 0 ? std::prev(selection.active.end()) : selection.active.begin();
			}
		} else if (delta < 0) {
			it = it == selection.active.begin() ? std::prev(selection.active.end()) : std::prev(it);
		} else {
			++it;
			if (it == selection.active.end())
				it = selection.active.begin();
		}
		selection.selectedHash = it->first;
		selection.lastExpiredSelectedHash = 0;
		selection.selectedPosition = static_cast<size_t>(std::distance(selection.active.begin(), it)) + 1;
		selection.pendingDirection = 0;
	} else {
		selection.pendingDirection = delta;
	}
	selected = DisplayIndexLocked(selection);
	count = selection.active.size();
	hash = SelectedIaHashLocked(selection);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%08x",
		stageName, selected, count, hash);
}

void AdvanceRt(int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	uint32_t hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	ActivateCategoryLocked(kCatRT);
	TouchHuntingInputLocked();
	if (!gRT.active.empty()) {
		auto it = gRT.active.find(gRT.selectedKey);
		if (it == gRT.active.end()) {
			if (gBufferHashLifetime >= 0 && gRT.lastExpiredSelectedKey) {
				it = gRT.active.lower_bound(gRT.lastExpiredSelectedKey);
				if (delta < 0) {
					it = it == gRT.active.begin() ? std::prev(gRT.active.end()) : std::prev(it);
				} else if (it == gRT.active.end()) {
					it = gRT.active.begin();
				}
			} else {
				it = delta < 0 ? std::prev(gRT.active.end()) : gRT.active.begin();
			}
		} else if (delta < 0) {
			it = it == gRT.active.begin() ? std::prev(gRT.active.end()) : std::prev(it);
		} else {
			++it;
			if (it == gRT.active.end())
				it = gRT.active.begin();
		}
		gRT.selectedKey = it->first;
		gRT.lastExpiredSelectedKey = 0;
		gRT.selectedPosition = static_cast<size_t>(std::distance(gRT.active.begin(), it)) + 1;
		gRT.pendingDirection = 0;
	} else {
		gRT.pendingDirection = delta;
	}
	selected = DisplayIndexLocked(gRT);
	count = gRT.active.size();
	hash = SelectedRtHashLocked(gRT);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=RT,selected=%zu,count=%zu,hash=%08x",
		selected, count, hash);
}

void AdvanceVbSlot(int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	int nextSlot = -1;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	ActivateCategoryLocked(kCatVB);
	TouchHuntingInputLocked();
	std::vector<int> slots;
	slots.push_back(-1);
	if (gObservedVbSlotMask) {
		for (int s = 0; s < 32; ++s) {
			if (gObservedVbSlotMask & (1u << s))
				slots.push_back(s);
		}
	} else {
		for (int s = 0; s < 32; ++s)
			slots.push_back(s);
	}
	auto it = std::find(slots.begin(), slots.end(), gSelectedVbSlot);
	size_t idx = it == slots.end() ? 0 : static_cast<size_t>(it - slots.begin());
	if (delta < 0)
		idx = (idx + slots.size() - 1) % slots.size();
	else
		idx = (idx + 1) % slots.size();
	gSelectedVbSlot = slots[idx];
	nextSlot = gSelectedVbSlot;
	// Reset VB candidate list so the new slot filter repopulates cleanly.
	gVB = IaSelection();
	ReleaseSRWLockExclusive(&gHuntLock);

	wchar_t status[64];
	if (nextSlot < 0)
		swprintf_s(status, L"VB slot filter: all");
	else
		swprintf_s(status, L"VB slot filter: vb%d", nextSlot);
	DX12OverlayStatusState::SetTemporary(status, 2000);
	DX12_LOG("DX12HuntVbSlot", "slot=%d", nextSlot);
}

HuntIaBuffer HuntIndexView(const DX12ActiveIaState &ia)
{
	if (!ia.hasIndexBuffer)
		return {};
	const auto &view = ia.indexBuffer;
	return MakeIaView("IB", 0, view.BufferLocation, view.SizeInBytes, 0,
		static_cast<UINT>(view.Format));
}

HuntIaBuffer HuntVertexView(const DX12ActiveIaState &ia, UINT slot)
{
	if (!ia.hasVertexBuffer[slot])
		return {};
	const auto &view = ia.vertexBuffers[slot];
	return MakeIaView("VB", slot, view.BufferLocation, view.SizeInBytes, view.StrideInBytes, 0);
}

void FinishPendingHuntSelection(StageSelection &stage)
{
	if (!stage.pendingDirection || stage.visited.empty())
		return;
	stage.selected = stage.pendingDirection < 0 ? stage.visited.size() - 1 : 0;
	stage.selectedHash = stage.pendingDirection < 0 ? *stage.visited.rbegin() : *stage.visited.begin();
	stage.armed = true;
	stage.pendingDirection = 0;
}

void FinishPendingHuntSelection(IaSelection &selection)
{
	if (!selection.pendingDirection || selection.active.empty())
		return;
	const auto it = selection.pendingDirection < 0 ? std::prev(selection.active.end()) : selection.active.begin();
	selection.selectedHash = it->first;
	selection.selectedPosition = selection.pendingDirection < 0 ? selection.active.size() : 1;
	selection.pendingDirection = 0;
}

void FinishPendingHuntSelection(RtSelection &selection)
{
	if (!selection.pendingDirection || selection.active.empty())
		return;
	const auto it = selection.pendingDirection < 0 ? std::prev(selection.active.end()) : selection.active.begin();
	selection.selectedKey = it->first;
	selection.selectedPosition = selection.pendingDirection < 0 ? selection.active.size() : 1;
	selection.pendingDirection = 0;
}

DX12HuntDrawAction ModeToDrawAction(DX12HuntMarkingMode mode, bool isDispatch)
{
	switch (mode) {
	case DX12HuntMarkingMode::Skip:
		return DX12HuntDrawAction::Skip;
	case DX12HuntMarkingMode::Original:
		return DX12HuntDrawAction::Original;
	case DX12HuntMarkingMode::Pink:
		return isDispatch ? DX12HuntDrawAction::Normal : DX12HuntDrawAction::Pink;
	case DX12HuntMarkingMode::Zero:
		return isDispatch ? DX12HuntDrawAction::Normal : DX12HuntDrawAction::Zero;
	case DX12HuntMarkingMode::Mono:
	default:
		return DX12HuntDrawAction::Normal;
	}
}

bool CopyWideTextToClipboard(const wchar_t *text)
{
	if (!text || !text[0])
		return false;
	if (!OpenClipboard(nullptr))
		return false;
	EmptyClipboard();
	const size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!memory) {
		CloseClipboard();
		return false;
	}
	void *locked = GlobalLock(memory);
	if (!locked) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	memcpy(locked, text, bytes);
	GlobalUnlock(memory);
	if (!SetClipboardData(CF_UNICODETEXT, memory)) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	CloseClipboard();
	return true;
}

const wchar_t *CopyTargetDisplayName(HuntCopyTarget target)
{
	switch (target) {
	case HuntCopyTarget::VS: return L"VS";
	case HuntCopyTarget::PS: return L"PS";
	case HuntCopyTarget::CS: return L"CS";
	case HuntCopyTarget::GS: return L"GS";
	case HuntCopyTarget::DS: return L"DS";
	case HuntCopyTarget::HS: return L"HS";
	case HuntCopyTarget::IB: return L"IB";
	case HuntCopyTarget::VB: return L"VB";
	case HuntCopyTarget::RT: return L"RT";
	default: return L"";
	}
}

const char *CopyTargetShortName(HuntCopyTarget target)
{
	switch (target) {
	case HuntCopyTarget::VS: return "vs";
	case HuntCopyTarget::PS: return "ps";
	case HuntCopyTarget::CS: return "cs";
	case HuntCopyTarget::GS: return "gs";
	case HuntCopyTarget::DS: return "ds";
	case HuntCopyTarget::HS: return "hs";
	case HuntCopyTarget::IB: return "ib";
	case HuntCopyTarget::VB: return "vb";
	case HuntCopyTarget::RT: return "rt";
	default: return "";
	}
}

bool IsShaderCopyTarget(HuntCopyTarget target)
{
	return target == HuntCopyTarget::VS || target == HuntCopyTarget::PS ||
		target == HuntCopyTarget::CS || target == HuntCopyTarget::GS ||
		target == HuntCopyTarget::DS || target == HuntCopyTarget::HS;
}

void SetHuntingModeLocked(unsigned next)
{
	const bool enabled = next == HUNTING_MODE_ENABLED;
	if (enabled == DX12HuntIsEnabled()) {
		gHuntingMode.store(next, std::memory_order_release);
		return;
	}
	size_t oldIa = 0;
	size_t oldIB = 0;
	size_t oldVB = 0;

	if (enabled) {
		for (HuntVisitsShard &visitsShard : gHuntVisitsShards) {
			AcquireSRWLockExclusive(&visitsShard.lock);
			oldIa += visitsShard.entries.size();
			visitsShard.entries.clear();
			ReleaseSRWLockExclusive(&visitsShard.lock);
		}
		AcquireSRWLockExclusive(&gHuntLock);
		oldIB = gIB.active.size();
		oldVB = gVB.active.size();
		ClearAllSelectionsLocked();
		gLastOverlayStatsFrame = gPresentFrames;
		TouchHuntingInputLocked();
		ReleaseSRWLockExclusive(&gHuntLock);
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Hunting);
	} else {
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Mod);
	}

	DX12_LOG("DX12HuntToggle",
		"stage=state,enabled=%s,oldIa=%zu,oldIb=%zu,oldVb=%zu",
		enabled ? "true" : "false", oldIa, oldIB, oldVB);
	DX12HotPathState::Update();
	DX12_LOG("DX12HuntToggle",
		"stage=hotpath_update,enabled=%s",
		enabled ? "true" : "false");
	if (enabled) {
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12_LOG("DX12HuntToggle", "stage=bump_generation,enabled=true");
	}
	DX12_LOG_TEXT("DX12 hunting toggled %s\n", enabled ? "on" : "off");
}

} // namespace

void DX12HuntResetCommandList(ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState)
{
	if (!DX12HuntIsEnabled() || !commandList)
		return;

	(void)pipelineState;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&shard.lock);
		return;
	}
	shard.entries.erase(commandList);
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12HuntUnregisterCommandList(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	bool removed = false;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end()) {
		shard.entries.erase(it);
		removed = true;
	}
	ReleaseSRWLockExclusive(&shard.lock);

	if (removed) {
		DX12_LOG("DX12ShaderHunt",
			"stage=unregister_command_list,commandList=%p",
			commandList);
	}
}

void DX12HuntObservePipelineState(ID3D12PipelineState *pipelineState)
{
	const uint32_t cats = gActiveCategories.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !(cats & kCatAllShaders))
		return;
	DX12PsoShaderInfo info = {};
	if (!pipelineState || !DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return;
	AcquireSRWLockExclusive(&gHuntLock);
	const uint32_t activeCats = gActiveCategories.load(std::memory_order_relaxed);
	if (DX12HuntIsEnabled() && (activeCats & kCatAllShaders)) {
		if ((activeCats & kCatVS) && info.hasVS) AddVisitedLocked(gVS, info.vs);
		if ((activeCats & kCatPS) && info.hasPS) AddVisitedLocked(gPS, info.ps);
		if ((activeCats & kCatCS) && info.hasCS) AddVisitedLocked(gCS, info.cs);
		if (info.extraGraphics) {
			if ((activeCats & kCatGS) && info.extraGraphics->geometry.hash)
				AddVisitedLocked(gGS, info.extraGraphics->geometry.hash);
			if ((activeCats & kCatDS) && info.extraGraphics->domain.hash)
				AddVisitedLocked(gDS, info.extraGraphics->domain.hash);
			if ((activeCats & kCatHS) && info.extraGraphics->hull.hash)
				AddVisitedLocked(gHS, info.extraGraphics->hull.hash);
		}
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex)
{
	(void)baseVertex;
	const uint32_t cats = gActiveCategories.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList || !(cats & kCatGraphicsAny))
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return;

	UINT64 vsHash = 0, psHash = 0, gsHash = 0, dsHash = 0, hsHash = 0;
	UINT64 drawVS = 0, drawPS = 0, drawGS = 0, drawDS = 0, drawHS = 0;
	if (runtimeState->pipelineState) {
		DX12PsoShaderInfo info = {};
		if (DX12GetPipelineStateShaderInfo(runtimeState->pipelineState, &info)) {
			if (info.hasVS) drawVS = info.vs;
			if (info.hasPS) drawPS = info.ps;
			if (info.extraGraphics) {
				if (info.extraGraphics->geometry.hash) drawGS = info.extraGraphics->geometry.hash;
				if (info.extraGraphics->domain.hash) drawDS = info.extraGraphics->domain.hash;
				if (info.extraGraphics->hull.hash) drawHS = info.extraGraphics->hull.hash;
			}
			if (cats & kCatVS) vsHash = drawVS;
			if (cats & kCatPS) psHash = drawPS;
			if (cats & kCatGS) gsHash = drawGS;
			if (cats & kCatDS) dsHash = drawDS;
			if (cats & kCatHS) hsHash = drawHS;
		}
	}

	uint32_t ibSelection = 0;
	uint32_t ibHash = 0;
	uint32_t drawIbHash = 0;
	if (indexed) {
		const uint32_t sel = IaSelectionHash(HuntIndexView(runtimeState->ia), &drawIbHash);
		if (cats & kCatIB) {
			ibSelection = sel;
			ibHash = drawIbHash;
		}
	}

	std::array<HuntVbDrawVisit, ARRAYSIZE(runtimeState->ia.vertexBuffers)> vbHashes;
	std::array<uint32_t, ARRAYSIZE(runtimeState->ia.vertexBuffers)> drawVbHashes;
	UINT vbCount = 0;
	UINT drawVbCount = 0;
	uint32_t observedSlotMask = 0;
	int filterSlot = -1;
	if (cats & kCatVB) {
		AcquireSRWLockShared(&gHuntLock);
		filterSlot = gSelectedVbSlot;
		ReleaseSRWLockShared(&gHuntLock);
	}
	for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
		if (!runtimeState->ia.hasVertexBuffer[slot])
			continue;
		if (cats & kCatVB)
			observedSlotMask |= (1u << slot);
		uint32_t hash = 0;
		const uint32_t selection = IaSelectionHash(HuntVertexView(runtimeState->ia, slot), &hash);
		if (hash) {
			drawVbHashes[drawVbCount++] = hash;
			if ((cats & kCatVB) && (filterSlot < 0 || static_cast<int>(slot) == filterSlot))
				vbHashes[vbCount++] = HuntVbDrawVisit{ selection, hash, slot };
		}
	}

	std::array<std::pair<uintptr_t, uint32_t>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtVisits;
	std::array<uint32_t, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> drawRtHashes;
	UINT rtCount = 0;
	UINT drawRtCount = 0;
	if (const auto &meta = runtimeState->callerOutputs.Metadata()) {
		for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			const auto &entry = (*meta)[i];
			if (!entry.tracked || !entry.descriptor.resource)
				continue;
			const uintptr_t key = reinterpret_cast<uintptr_t>(
				DX12WrapperRuntimeUtils::UnwrapResource(entry.descriptor.resource));
			if (!key)
				continue;
			const uint32_t rtHash = ComputeRtDisplayHash(entry);
			if (rtHash)
				drawRtHashes[drawRtCount++] = rtHash;
			if (cats & kCatRT)
				rtVisits[rtCount++] = { key, rtHash };
		}
	}

	if (!vsHash && !psHash && !gsHash && !dsHash && !hsHash && !ibHash && !vbCount && !observedSlotMask && !rtCount)
		return;

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && (gActiveCategories.load(std::memory_order_acquire) & kCatGraphicsAny)) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		if (vsHash) visits.vs.insert(vsHash);
		if (psHash) visits.ps.insert(psHash);
		if (gsHash) visits.gs.insert(gsHash);
		if (dsHash) visits.ds.insert(dsHash);
		if (hsHash) visits.hs.insert(hsHash);
		if (ibHash) {
			auto [it, inserted] = visits.ib.try_emplace(ibSelection, HuntIaVisitRecord{
				ibHash, indexCount, firstIndex, vertexCount, firstVertex, 0u
			});
			if (!inserted && indexCount) {
				it->second.indexCount = indexCount;
				it->second.firstIndex = firstIndex;
			}
		}
		visits.vbSlotMask |= observedSlotMask;
		for (UINT i = 0; i < vbCount; ++i) {
			const auto &entry = vbHashes[i];
			const uint32_t slotBit = entry.slot < 32 ? (1u << entry.slot) : 0u;
			auto [it, inserted] = visits.vb.try_emplace(entry.selection, HuntIaVisitRecord{
				entry.hash, indexed ? indexCount : 0u, indexed ? firstIndex : 0u,
				indexed ? 0u : vertexCount, indexed ? 0u : firstVertex, slotBit
			});
			if (!inserted) {
				it->second.slotMask |= slotBit;
				if (indexed && indexCount) {
					it->second.indexCount = indexCount;
					it->second.firstIndex = firstIndex;
				} else if (!indexed && vertexCount) {
					it->second.vertexCount = vertexCount;
					it->second.firstVertex = firstVertex;
				}
			}
		}
		for (UINT i = 0; i < rtCount; ++i) {
			const auto &[key, hash] = rtVisits[i];
			visits.rt.try_emplace(key, hash);
		}
		// Record draw-level co-occurrences (capped per CL to bound memory).
		if (visits.coOccurrences.size() < 512 &&
			(drawVS || drawPS || drawGS || drawDS || drawHS || drawIbHash || drawVbCount || drawRtCount)) {
			HuntDrawCoOccurrence co;
			co.vs = drawVS;
			co.ps = drawPS;
			co.gs = drawGS;
			co.ds = drawDS;
			co.hs = drawHS;
			co.ib = drawIbHash;
			co.vbs.assign(drawVbHashes.begin(), drawVbHashes.begin() + drawVbCount);
			co.rts.assign(drawRtHashes.begin(), drawRtHashes.begin() + drawRtCount);
			visits.coOccurrences.push_back(std::move(co));
		}
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12HuntPublishCommandList(ID3D12GraphicsCommandList *commandList)
{
	const uint32_t cats = gActiveCategories.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList || !cats)
		return;

	HuntCommandListVisits visits;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end())
		visits = it->second;
	ReleaseSRWLockShared(&shard.lock);

	AcquireSRWLockExclusive(&gHuntLock);
	const uint32_t activeCats = gActiveCategories.load(std::memory_order_relaxed);
	if (DX12HuntIsEnabled() && activeCats) {
		if (activeCats & kCatVS) for (UINT64 h : visits.vs) AddVisitedLocked(gVS, h);
		if (activeCats & kCatPS) for (UINT64 h : visits.ps) AddVisitedLocked(gPS, h);
		if (activeCats & kCatCS) for (UINT64 h : visits.cs) AddVisitedLocked(gCS, h);
		if (activeCats & kCatGS) for (UINT64 h : visits.gs) AddVisitedLocked(gGS, h);
		if (activeCats & kCatDS) for (UINT64 h : visits.ds) AddVisitedLocked(gDS, h);
		if (activeCats & kCatHS) for (UINT64 h : visits.hs) AddVisitedLocked(gHS, h);
		if (activeCats & kCatIB) PublishIaVisitsLocked(gIB, visits.ib);
		if (activeCats & kCatVB) {
			gObservedVbSlotMask |= visits.vbSlotMask;
			PublishIaVisitsLocked(gVB, visits.vb);
		}
		if (activeCats & kCatRT) PublishRtVisitsLocked(gRT, visits.rt);
		// Publish draw-correlated co-occurrences for Mark* logging.
		for (const HuntDrawCoOccurrence &co : visits.coOccurrences) {
			const UINT64 shaders[] = { co.vs, co.ps, co.gs, co.ds, co.hs };
			for (UINT64 sh : shaders) {
				if (!sh)
					continue;
				auto &assoc = gShaderCoOccurrences[sh];
				for (UINT64 other : shaders) {
					if (other && other != sh)
						assoc.peerShaders.insert(other);
				}
				if (co.ib) assoc.ibs.insert(co.ib);
				for (uint32_t vb : co.vbs) assoc.vbs.insert(vb);
				for (uint32_t rt : co.rts) assoc.rts.insert(rt);
			}
			if (co.ib) {
				auto &assoc = gIbCoOccurrences[co.ib];
				if (co.vs) assoc.vs.insert(co.vs);
				if (co.ps) assoc.ps.insert(co.ps);
				for (uint32_t vb : co.vbs) assoc.vbs.insert(vb);
				for (uint32_t rt : co.rts) assoc.rts.insert(rt);
			}
			for (uint32_t vb : co.vbs) {
				auto &assoc = gVbCoOccurrences[vb];
				if (co.vs) assoc.vs.insert(co.vs);
				if (co.ps) assoc.ps.insert(co.ps);
				if (co.ib) assoc.ibs.insert(co.ib);
				for (uint32_t rt : co.rts) assoc.rts.insert(rt);
			}
			for (uint32_t rt : co.rts) {
				auto &assoc = gRtCoOccurrences[rt];
				if (co.vs) assoc.vs.insert(co.vs);
				if (co.ps) assoc.ps.insert(co.ps);
				if (co.ib) assoc.ibs.insert(co.ib);
				for (uint32_t vb : co.vbs) assoc.vbs.insert(vb);
			}
		}
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDispatch(ID3D12GraphicsCommandList *commandList)
{
	if (!DX12HuntIsEnabled() || !commandList ||
		!(gActiveCategories.load(std::memory_order_acquire) & kCatCS))
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12PipelineState *pipelineState = runtimeState ? runtimeState->pipelineState : nullptr;
	DX12PsoShaderInfo info = {};
	const bool hasInfo = pipelineState &&
		DX12GetPipelineStateShaderInfo(pipelineState, &info);
	if (!hasInfo || !info.hasCS)
		return;

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && (gActiveCategories.load(std::memory_order_acquire) & kCatCS)) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		visits.cs.insert(info.cs);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

DX12HuntDrawAction DX12HuntGetDrawAction(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex)
{
	(void)vertexCount;
	(void)indexCount;
	(void)firstVertex;
	(void)firstIndex;
	(void)baseVertex;
	if (gShowOriginal.load(std::memory_order_acquire))
		return DX12HuntDrawAction::Original;
	const uint32_t cats = gActiveCategories.load(std::memory_order_acquire);
	if (!commandList || !DX12HuntIsEnabled() || !(cats & kCatGraphicsAny))
		return DX12HuntDrawAction::Normal;

	UINT64 selVS = 0, selPS = 0, selGS = 0, selDS = 0, selHS = 0;
	uint32_t selIB = 0, selVB = 0;
	uintptr_t selRT = 0;
	int filterVbSlot = -1;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled()) {
		if ((cats & kCatVS) && gVS.armed) selVS = SelectedHashLocked(gVS);
		if ((cats & kCatPS) && gPS.armed) selPS = SelectedHashLocked(gPS);
		if ((cats & kCatGS) && gGS.armed) selGS = SelectedHashLocked(gGS);
		if ((cats & kCatDS) && gDS.armed) selDS = SelectedHashLocked(gDS);
		if ((cats & kCatHS) && gHS.armed) selHS = SelectedHashLocked(gHS);
		if ((cats & kCatIB) && indexed) selIB = gIB.selectedHash;
		if (cats & kCatVB) {
			selVB = gVB.selectedHash;
			filterVbSlot = gSelectedVbSlot;
		}
		if (cats & kCatRT) selRT = gRT.selectedKey;
	}
	ReleaseSRWLockShared(&gHuntLock);

	if (!selVS && !selPS && !selGS && !selDS && !selHS && !selIB && !selVB && !selRT)
		return DX12HuntDrawAction::Normal;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return DX12HuntDrawAction::Normal;

	bool matched = false;
	if ((selVS || selPS || selGS || selDS || selHS) && runtimeState->pipelineState) {
		DX12PsoShaderInfo info = {};
		if (DX12GetPipelineStateShaderInfo(runtimeState->pipelineState, &info)) {
			if ((selVS && info.hasVS && info.vs == selVS) ||
				(selPS && info.hasPS && info.ps == selPS)) {
				matched = true;
			} else if (info.extraGraphics) {
				if ((selGS && info.extraGraphics->geometry.hash == selGS) ||
					(selDS && info.extraGraphics->domain.hash == selDS) ||
					(selHS && info.extraGraphics->hull.hash == selHS)) {
					matched = true;
				}
			}
		}
	}
	if (!matched && selIB && indexed)
		matched = (IaSelectionHash(HuntIndexView(runtimeState->ia)) == selIB);
	if (!matched && selVB) {
		for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
			if (!runtimeState->ia.hasVertexBuffer[slot])
				continue;
			if (filterVbSlot >= 0 && static_cast<int>(slot) != filterVbSlot)
				continue;
			if (IaSelectionHash(HuntVertexView(runtimeState->ia, slot)) == selVB) {
				matched = true;
				break;
			}
		}
	}
	if (!matched && selRT) {
		if (const auto &meta = runtimeState->callerOutputs.Metadata()) {
			for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				const auto &entry = (*meta)[i];
				if (!entry.tracked || !entry.descriptor.resource)
					continue;
				const uintptr_t key = reinterpret_cast<uintptr_t>(
					DX12WrapperRuntimeUtils::UnwrapResource(entry.descriptor.resource));
				if (key == selRT) {
					matched = true;
					break;
				}
			}
		}
	}
	if (!matched)
		return DX12HuntDrawAction::Normal;

	return ModeToDrawAction(DX12HuntGetMarkingMode(), false);
}

bool DX12HuntShouldSkipDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex)
{
	return DX12HuntGetDrawAction(commandList, indexed, vertexCount, indexCount,
		firstVertex, firstIndex, baseVertex) == DX12HuntDrawAction::Skip;
}

DX12HuntDrawAction DX12HuntGetDispatchAction(ID3D12GraphicsCommandList *commandList)
{
	if (gShowOriginal.load(std::memory_order_acquire))
		return DX12HuntDrawAction::Original;
	if (!commandList || !DX12HuntIsEnabled() ||
		!(gActiveCategories.load(std::memory_order_acquire) & kCatCS))
		return DX12HuntDrawAction::Normal;

	UINT64 selectedCS = 0;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled() && gCS.armed)
		selectedCS = SelectedHashLocked(gCS);
	ReleaseSRWLockShared(&gHuntLock);
	if (!selectedCS)
		return DX12HuntDrawAction::Normal;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState || !runtimeState->pipelineState)
		return DX12HuntDrawAction::Normal;
	DX12PsoShaderInfo info = {};
	if (!DX12GetPipelineStateShaderInfo(runtimeState->pipelineState, &info) ||
		!info.hasCS || info.cs != selectedCS)
		return DX12HuntDrawAction::Normal;

	return ModeToDrawAction(DX12HuntGetMarkingMode(), true);
}

bool DX12HuntShouldSkipDispatch(ID3D12GraphicsCommandList *commandList)
{
	return DX12HuntGetDispatchAction(commandList) == DX12HuntDrawAction::Skip;
}

unsigned DX12HuntGetMode()
{
	return gHuntingMode.load(std::memory_order_acquire);
}

bool DX12HuntIsEnabled()
{
	return DX12HuntGetMode() == HUNTING_MODE_ENABLED;
}

bool DX12HuntNeedsHotPath()
{
	return DX12HuntIsEnabled() || gShowOriginal.load(std::memory_order_acquire);
}

bool DX12HuntTracksRenderTargets()
{
	return DX12HuntIsEnabled() &&
		(gActiveCategories.load(std::memory_order_relaxed) & kCatRT) != 0;
}

void DX12HuntToggle()
{
	std::lock_guard lock(gHuntingModeMutex);
	if (gHuntingKeysEnabled)
		SetHuntingModeLocked(migoto::ToggledHuntingMode(DX12HuntGetMode()));
}

void DX12HuntApplyConfiguration(
	std::optional<unsigned> configured, int bufferHashLifetime,
	bool verboseOverlay, bool tuneEnable, float tuneStep,
	std::optional<DX12HuntMarkingMode> markingMode,
	uint32_t markingActions)
{
	std::lock_guard lock(gHuntingModeMutex);
	AcquireSRWLockExclusive(&gHuntLock);
	gBufferHashLifetime = bufferHashLifetime;
	gTuneStep = std::isfinite(tuneStep) ? tuneStep : 1.0f;
	ReleaseSRWLockExclusive(&gHuntLock);
	gVerboseOverlay.store(verboseOverlay, std::memory_order_relaxed);
	gTuneEnabled.store(tuneEnable, std::memory_order_relaxed);
	gMarkingActions.store(markingActions, std::memory_order_release);
	// Match DX11: preserve runtime next_marking_mode cycling across reloads
	// unless marking_mode in the INI actually changed.
	if (markingMode.has_value() && markingMode != gLastConfiguredMarkingMode) {
		gLastConfiguredMarkingMode = markingMode;
		gMarkingMode.store(static_cast<uint32_t>(*markingMode), std::memory_order_release);
	}
	gHuntingKeysEnabled = !configured || *configured != HUNTING_MODE_DISABLED;
	if (!gHuntingKeysEnabled && gShowOriginal.exchange(false, std::memory_order_acq_rel)) {
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
	}
	SetHuntingModeLocked(migoto::LoadedHuntingMode(configured.value_or(DX12HuntGetMode())));
}

bool DX12HuntVerboseOverlay()
{
	return gVerboseOverlay.load(std::memory_order_relaxed);
}

bool DX12HuntTuneEnabled()
{
	return gTuneEnabled.load(std::memory_order_relaxed);
}

float DX12HuntGetTuneValue(unsigned index)
{
	if (index >= 4)
		return 0.0f;
	AcquireSRWLockShared(&gHuntLock);
	const float value = gTuneValues[index];
	ReleaseSRWLockShared(&gHuntLock);
	return value;
}

void DX12HuntTuneAdjust(unsigned index, int delta)
{
	if (index >= 4 || !DX12HuntIsEnabled() || !gTuneEnabled.load(std::memory_order_relaxed))
		return;
	AcquireSRWLockExclusive(&gHuntLock);
	TouchHuntingInputLocked();
	gTuneValues[index] += static_cast<float>(delta) * gTuneStep;
	const float updated = gTuneValues[index];
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntTune", "index=%u,value=%.6f", index + 1, updated);
	wchar_t status[96];
	swprintf_s(status, L"Value %u tuned to %.4g", index + 1, updated);
	DX12OverlayStatusState::SetStatus(status);
}

DX12HuntMarkingMode DX12HuntGetMarkingMode()
{
	const uint32_t raw = gMarkingMode.load(std::memory_order_acquire);
	return raw < static_cast<uint32_t>(DX12HuntMarkingMode::Count) ?
		static_cast<DX12HuntMarkingMode>(raw) : DX12HuntMarkingMode::Skip;
}

void DX12HuntSetMarkingMode(DX12HuntMarkingMode mode)
{
	if (static_cast<uint32_t>(mode) >= static_cast<uint32_t>(DX12HuntMarkingMode::Count))
		mode = DX12HuntMarkingMode::Skip;
	gMarkingMode.store(static_cast<uint32_t>(mode), std::memory_order_release);
}

const wchar_t *DX12HuntMarkingModeName(DX12HuntMarkingMode mode)
{
	switch (mode) {
	case DX12HuntMarkingMode::Skip: return L"skip";
	case DX12HuntMarkingMode::Original: return L"original";
	case DX12HuntMarkingMode::Pink: return L"pink";
	case DX12HuntMarkingMode::Mono: return L"mono";
	case DX12HuntMarkingMode::Zero: return L"zero";
	default: return L"skip";
	}
}

void DX12HuntNextMarkingMode()
{
	if (!DX12HuntIsEnabled())
		return;
	const uint32_t cur = static_cast<uint32_t>(DX12HuntGetMarkingMode());
	const auto next = static_cast<DX12HuntMarkingMode>((cur + 1u) % static_cast<uint32_t>(DX12HuntMarkingMode::Count));
	gMarkingMode.store(static_cast<uint32_t>(next), std::memory_order_release);
	AcquireSRWLockExclusive(&gHuntLock);
	TouchHuntingInputLocked();
	ReleaseSRWLockExclusive(&gHuntLock);
	wchar_t status[64];
	swprintf_s(status, L"Marking mode: %ls", DX12HuntMarkingModeName(next));
	DX12OverlayStatusState::SetTemporary(status, 2000);
	DX12_LOG("DX12HuntMarkingMode", "mode=%S", DX12HuntMarkingModeName(next));
}

uint32_t DX12HuntGetMarkingActions()
{
	return gMarkingActions.load(std::memory_order_acquire);
}

void DX12HuntSetMarkingActions(uint32_t actions)
{
	gMarkingActions.store(actions, std::memory_order_release);
}

void DX12HuntSetShowOriginal(bool showOriginal)
{
	const bool prev = gShowOriginal.exchange(showOriginal, std::memory_order_acq_rel);
	if (prev == showOriginal)
		return;
	DX12HotPathState::Update();
	DX12CommandListRuntime::BumpTrackingGeneration();
	DX12_LOG("DX12HuntShowOriginal", "active=%s", showOriginal ? "true" : "false");
	DX12OverlayStatusState::SetTemporary(
		showOriginal ? L"Showing original shaders/resources" : L"Restored modded shaders/resources", 1500);
}

bool DX12HuntIsShowingOriginal()
{
	return gShowOriginal.load(std::memory_order_acquire);
}

bool DX12HuntCheckBufferTimeout(ULONGLONG nowTick)
{
	if (!DX12HuntIsEnabled())
		return false;
	const ULONGLONG now = nowTick ? nowTick : GetTickCount64();
	bool timedOut = false;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!gLastHuntingInputTick) {
		gLastHuntingInputTick = now;
	} else if (now > gLastHuntingInputTick && (now - gLastHuntingInputTick) > kHuntingBufferTimeoutMs) {
		TimeoutHuntingBuffersLocked();
		gLastHuntingInputTick = now;
		timedOut = true;
	}
	ReleaseSRWLockExclusive(&gHuntLock);
	if (timedOut)
		DX12_LOG("DX12HuntTimeout", "cleared_visited=true");
	return timedOut;
}

void DX12HuntOnPresent()
{
	if (!DX12HuntIsEnabled())
		return;

	DX12HuntCheckBufferTimeout(0);

	size_t ibCount = 0;
	size_t vbCount = 0;
	bool shouldLog = false;
	AcquireSRWLockExclusive(&gHuntLock);
	gPresentFrames++;
	if (gBufferHashLifetime >= 0) {
		ExpireInactiveIaLocked(gIB);
		ExpireInactiveIaLocked(gVB);
		ExpireInactiveRtLocked(gRT);
	}
	FinishPendingHuntSelection(gVS);
	FinishPendingHuntSelection(gPS);
	FinishPendingHuntSelection(gCS);
	FinishPendingHuntSelection(gGS);
	FinishPendingHuntSelection(gDS);
	FinishPendingHuntSelection(gHS);
	FinishPendingHuntSelection(gIB);
	FinishPendingHuntSelection(gVB);
	FinishPendingHuntSelection(gRT);
	ibCount = gIB.active.size();
	vbCount = gVB.active.size();
	if (gPresentFrames - gLastOverlayStatsFrame >= 120) {
		gLastOverlayStatsFrame = gPresentFrames;
		shouldLog = true;
	}
	ReleaseSRWLockExclusive(&gHuntLock);

	if (shouldLog)
		DX12_LOG("DX12HuntIaStats",
			"frame=%llu,ib=%zu,vb=%zu",
			static_cast<unsigned long long>(gPresentFrames), ibCount, vbCount);
}

void DX12HuntCapturePendingSnapshot(IDXGISwapChain *swapChain)
{
	if (!swapChain || !gHasPendingMarkSnapshot.load(std::memory_order_acquire))
		return;
	std::optional<PendingMarkSnapshot> snap;
	AcquireSRWLockExclusive(&gHuntLock);
	if (gPendingMarkSnapshot) {
		snap = *gPendingMarkSnapshot;
		gPendingMarkSnapshot.reset();
	}
	gHasPendingMarkSnapshot.store(false, std::memory_order_release);
	ReleaseSRWLockExclusive(&gHuntLock);
	if (!snap)
		return;

	const std::wstring dir = DX12GetShaderFixesDirectory();
	if (dir.empty()) {
		DX12OverlayStatusState::SetWarning(L"marking_actions=mono_snapshot skipped: override_directory is empty");
		return;
	}
	wchar_t filename[64];
	if (snap->is64Bit)
		swprintf_s(filename, L"%016llx-%S.jpg", static_cast<unsigned long long>(snap->hash), snap->shortType);
	else
		swprintf_s(filename, L"%08x-%S.jpg", static_cast<unsigned>(snap->hash), snap->shortType);
	const std::wstring fullPath = (std::filesystem::path(dir) / filename).native();
	const bool ok = DX12HuntWriteSnapshotJpeg(swapChain, fullPath);
	DX12_LOG("DX12HuntSnapshot", "path=%S,ok=%s", fullPath.c_str(), ok ? "true" : "false");
	if (ok) {
		wchar_t status[160];
		swprintf_s(status, L"Saved snapshot %ls", filename);
		DX12OverlayStatusState::SetTemporary(status, 2500);
	}
}

void DX12HuntPreviousVS() { AdvanceStage(gVS, kCatVS, "VS", -1); }
void DX12HuntNextVS() { AdvanceStage(gVS, kCatVS, "VS", 1); }
void DX12HuntPreviousPS() { AdvanceStage(gPS, kCatPS, "PS", -1); }
void DX12HuntNextPS() { AdvanceStage(gPS, kCatPS, "PS", 1); }
void DX12HuntPreviousCS() { AdvanceStage(gCS, kCatCS, "CS", -1); }
void DX12HuntNextCS() { AdvanceStage(gCS, kCatCS, "CS", 1); }
void DX12HuntPreviousGS() { AdvanceStage(gGS, kCatGS, "GS", -1); }
void DX12HuntNextGS() { AdvanceStage(gGS, kCatGS, "GS", 1); }
void DX12HuntPreviousDS() { AdvanceStage(gDS, kCatDS, "DS", -1); }
void DX12HuntNextDS() { AdvanceStage(gDS, kCatDS, "DS", 1); }
void DX12HuntPreviousHS() { AdvanceStage(gHS, kCatHS, "HS", -1); }
void DX12HuntNextHS() { AdvanceStage(gHS, kCatHS, "HS", 1); }
void DX12HuntPreviousIB() { AdvanceIa(gIB, kCatIB, "IB", -1); }
void DX12HuntNextIB() { AdvanceIa(gIB, kCatIB, "IB", 1); }
void DX12HuntPreviousVB() { AdvanceIa(gVB, kCatVB, "VB", -1); }
void DX12HuntNextVB() { AdvanceIa(gVB, kCatVB, "VB", 1); }
void DX12HuntPreviousVBSlot() { AdvanceVbSlot(-1); }
void DX12HuntNextVBSlot() { AdvanceVbSlot(1); }
void DX12HuntPreviousRT() { AdvanceRt(-1); }
void DX12HuntNextRT() { AdvanceRt(1); }

int DX12HuntGetSelectedVBSlot()
{
	AcquireSRWLockShared(&gHuntLock);
	const int slot = gSelectedVbSlot;
	ReleaseSRWLockShared(&gHuntLock);
	return slot;
}

void DX12HuntCopySelectedHash(HuntCopyTarget target)
{
	if (!DX12HuntIsEnabled())
		return;

	UINT64 hash64 = 0;
	bool is64Bit = true;
	wchar_t text[32] = {};

	std::vector<UINT64> visitedVS, visitedPS;
	std::vector<uint32_t> visitedIB, visitedVB, visitedRT;
	AcquireSRWLockExclusive(&gHuntLock);
	TouchHuntingInputLocked();
	switch (target) {
	case HuntCopyTarget::VS:
		if (gVS.armed) hash64 = SelectedHashLocked(gVS);
		break;
	case HuntCopyTarget::PS:
		if (gPS.armed) hash64 = SelectedHashLocked(gPS);
		break;
	case HuntCopyTarget::CS:
		if (gCS.armed) hash64 = SelectedHashLocked(gCS);
		break;
	case HuntCopyTarget::GS:
		if (gGS.armed) hash64 = SelectedHashLocked(gGS);
		break;
	case HuntCopyTarget::DS:
		if (gDS.armed) hash64 = SelectedHashLocked(gDS);
		break;
	case HuntCopyTarget::HS:
		if (gHS.armed) hash64 = SelectedHashLocked(gHS);
		break;
	case HuntCopyTarget::IB:
		is64Bit = false;
		if (gIB.selectedHash) hash64 = SelectedIaHashLocked(gIB);
		break;
	case HuntCopyTarget::VB:
		is64Bit = false;
		if (gVB.selectedHash) hash64 = SelectedIaHashLocked(gVB);
		break;
	case HuntCopyTarget::RT:
		is64Bit = false;
		if (gRT.selectedKey) hash64 = SelectedRtHashLocked(gRT);
		break;
	default:
		break;
	}
	std::vector<UINT64> coPeerShaders;
	if (hash64) {
		if (IsShaderCopyTarget(target)) {
			if (const auto it = gShaderCoOccurrences.find(hash64); it != gShaderCoOccurrences.end()) {
				coPeerShaders.assign(it->second.peerShaders.begin(), it->second.peerShaders.end());
				visitedIB.assign(it->second.ibs.begin(), it->second.ibs.end());
				visitedVB.assign(it->second.vbs.begin(), it->second.vbs.end());
				visitedRT.assign(it->second.rts.begin(), it->second.rts.end());
			}
		} else if (target == HuntCopyTarget::IB) {
			if (const auto it = gIbCoOccurrences.find(static_cast<uint32_t>(hash64)); it != gIbCoOccurrences.end()) {
				visitedVS.assign(it->second.vs.begin(), it->second.vs.end());
				visitedPS.assign(it->second.ps.begin(), it->second.ps.end());
				visitedVB.assign(it->second.vbs.begin(), it->second.vbs.end());
				visitedRT.assign(it->second.rts.begin(), it->second.rts.end());
			}
		} else if (target == HuntCopyTarget::VB) {
			if (const auto it = gVbCoOccurrences.find(static_cast<uint32_t>(hash64)); it != gVbCoOccurrences.end()) {
				visitedVS.assign(it->second.vs.begin(), it->second.vs.end());
				visitedPS.assign(it->second.ps.begin(), it->second.ps.end());
				visitedIB.assign(it->second.ibs.begin(), it->second.ibs.end());
				visitedRT.assign(it->second.rts.begin(), it->second.rts.end());
			}
		} else if (target == HuntCopyTarget::RT) {
			if (const auto it = gRtCoOccurrences.find(static_cast<uint32_t>(hash64)); it != gRtCoOccurrences.end()) {
				visitedVS.assign(it->second.vs.begin(), it->second.vs.end());
				visitedPS.assign(it->second.ps.begin(), it->second.ps.end());
				visitedIB.assign(it->second.ibs.begin(), it->second.ibs.end());
				visitedVB.assign(it->second.vbs.begin(), it->second.vbs.end());
			}
			visitedRT.push_back(static_cast<uint32_t>(hash64));
		}
		// Fallback to frame-visited sets only when no draw co-occurrence was captured
		// (e.g. a PSO-observed shader or a test that didn't bind companion targets).
		if (visitedVS.empty() && !IsShaderCopyTarget(target))
			visitedVS.assign(gVS.visited.begin(), gVS.visited.end());
		if (visitedPS.empty() && !IsShaderCopyTarget(target))
			visitedPS.assign(gPS.visited.begin(), gPS.visited.end());
		if (visitedIB.empty() && IsShaderCopyTarget(target))
			for (const auto &entry : gIB.active) visitedIB.push_back(entry.second.viewHash);
		if (visitedVB.empty() && IsShaderCopyTarget(target))
			for (const auto &entry : gVB.active) visitedVB.push_back(entry.second.viewHash);
		if (visitedRT.empty())
			for (const auto &entry : gRT.active) visitedRT.push_back(entry.second.displayHash);
	}
	ReleaseSRWLockExclusive(&gHuntLock);

	if (hash64) {
		if (is64Bit)
			swprintf_s(text, L"%016llx", static_cast<unsigned long long>(hash64));
		else
			swprintf_s(text, L"%08x", static_cast<unsigned>(hash64));
	}

	if (!text[0] || wcspbrk(text, L"123456789abcdefABCDEF") == nullptr) {
		DX12OverlayStatusState::SetWarning(L"DX12 hunting: no selected hash to copy");
		return;
	}

	// DX11 Mark* parity: log peer shaders + visited VB/IB/RT/shader associations and update ShaderUsage.txt.
	std::string markLog;
	char hdrBuf[96];
	if (is64Bit)
		snprintf(hdrBuf, sizeof(hdrBuf), "target=%s,hash=%016llx", CopyTargetShortName(target), static_cast<unsigned long long>(hash64));
	else
		snprintf(hdrBuf, sizeof(hdrBuf), "target=%s,hash=%08x", CopyTargetShortName(target), static_cast<unsigned>(hash64));
	markLog = hdrBuf;
	auto appendHex64 = [&](const char *label, const std::vector<UINT64> &vals) {
		if (vals.empty())
			return;
		markLog += ",";
		markLog += label;
		markLog += "=[";
		for (size_t i = 0; i < vals.size(); ++i) {
			char b[24];
			snprintf(b, sizeof(b), "%s%016llx", i ? "," : "", static_cast<unsigned long long>(vals[i]));
			markLog += b;
		}
		markLog += "]";
	};
	auto appendHex32 = [&](const char *label, const std::vector<uint32_t> &vals) {
		if (vals.empty())
			return;
		markLog += ",";
		markLog += label;
		markLog += "=[";
		for (size_t i = 0; i < vals.size(); ++i) {
			char b[16];
			snprintf(b, sizeof(b), "%s%08x", i ? "," : "", static_cast<unsigned>(vals[i]));
			markLog += b;
		}
		markLog += "]";
	};
	if (IsShaderCopyTarget(target)) {
		const auto peers = !coPeerShaders.empty() ? coPeerShaders : DX12GetShaderPeerHashes(CopyTargetShortName(target), hash64);
		appendHex64("peer_shaders", peers);
		appendHex32("visited_ib", visitedIB);
		appendHex32("visited_vb", visitedVB);
		appendHex32("visited_rt", visitedRT);
	} else if (target == HuntCopyTarget::IB || target == HuntCopyTarget::VB) {
		appendHex64("visited_vs", visitedVS);
		appendHex64("visited_ps", visitedPS);
		appendHex32("visited_ib", visitedIB);
		appendHex32("visited_vb", visitedVB);
		appendHex32("visited_rt", visitedRT);
	} else if (target == HuntCopyTarget::RT) {
		appendHex64("visited_vs", visitedVS);
		appendHex64("visited_ps", visitedPS);
		appendHex32("visited_ib", visitedIB);
		appendHex32("visited_vb", visitedVB);
		appendHex32("visited_rt", visitedRT);
	}
	AcquireSRWLockExclusive(&gHuntLock);
	gLastMarkLog = markLog;
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntMark", "%s", markLog.c_str());
	// DX11 MarkShaderEnd parity: clear stale overlay notices from previous marks/dumps.
	DX12OverlayStatusState::ClearNoticesOncePerFrame();
	DX12DumpShaderUsageIfEnabled();

	const uint32_t actions = gMarkingActions.load(std::memory_order_acquire);
	std::wstring status;
	if (actions & DX12HuntMarkingAction::Clipboard) {
		AcquireSRWLockExclusive(&gHuntLock);
		gLastMarkedHash = text;
		ReleaseSRWLockExclusive(&gHuntLock);
		const bool copied = CopyWideTextToClipboard(text);
		wchar_t clipBuf[128];
		if (copied)
			swprintf_s(clipBuf, L"Copied %ls hash %ls", CopyTargetDisplayName(target), text);
		else
			swprintf_s(clipBuf, L"Marked %ls hash %ls", CopyTargetDisplayName(target), text);
		status = clipBuf;
	} else {
		wchar_t markBuf[128];
		swprintf_s(markBuf, L"Marked %ls hash %ls", CopyTargetDisplayName(target), text);
		status = markBuf;
	}

	if (IsShaderCopyTarget(target)) {
		std::wstring dumpSummary;
		if (actions & DX12HuntMarkingAction::DumpMask) {
			if (DX12HuntDumpMarkedShader(CopyTargetShortName(target), hash64, actions, &dumpSummary) && !dumpSummary.empty()) {
				status += L" (";
				status += dumpSummary;
				status += L")";
			}
		} else if (DX12HuntCheckShaderAlreadyDumped(CopyTargetShortName(target), hash64, &dumpSummary) && !dumpSummary.empty()) {
			// DX11 parity: touch existing .txt mtime & warn on conflicts even for clipboard-only marks.
			status += L" (";
			status += dumpSummary;
			status += L")";
		}
	}

	if (actions & DX12HuntMarkingAction::MonoSnapshot) {
		const bool gatedByPink = (actions & DX12HuntMarkingAction::SnapshotIfPink) != 0;
		if (!gatedByPink || DX12HuntGetMarkingMode() == DX12HuntMarkingMode::Pink) {
			AcquireSRWLockExclusive(&gHuntLock);
			gPendingMarkSnapshot = PendingMarkSnapshot{ hash64, CopyTargetShortName(target), is64Bit };
			gHasPendingMarkSnapshot.store(true, std::memory_order_release);
			ReleaseSRWLockExclusive(&gHuntLock);
		}
	}

	DX12OverlayStatusState::SetStatus(status.c_str());
}

std::wstring DX12HuntGetLastMarkedHash()
{
	AcquireSRWLockShared(&gHuntLock);
	const std::wstring value = gLastMarkedHash;
	ReleaseSRWLockShared(&gHuntLock);
	return value;
}

std::string DX12HuntGetLastMarkLog()
{
	AcquireSRWLockShared(&gHuntLock);
	const std::string value = gLastMarkLog;
	ReleaseSRWLockShared(&gHuntLock);
	return value;
}

void DX12HuntClearShaderInfoCache()
{
	std::lock_guard<std::mutex> lock(gShaderInfoCacheMutex);
	gShaderInfoCache.clear();
}

bool DX12HuntHasPendingSnapshot()
{
	return gHasPendingMarkSnapshot.load(std::memory_order_acquire);
}

void DX12HuntResetSelection()
{
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockExclusive(&gHuntLock);
	ClearAllSelectionsLocked();
	TouchHuntingInputLocked();
	ReleaseSRWLockExclusive(&gHuntLock);

	DX12OverlayStatusState::SetStatus(L"DX12 hunting selection reset");
}

void DX12HuntComposeOverlayText(wchar_t *buffer, size_t bufferCount)
{
	if (!buffer || !bufferCount)
		return;
	buffer[0] = 0;
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockShared(&gHuntLock);
	const UINT64 vs = SelectedHashLocked(gVS);
	const UINT64 ps = SelectedHashLocked(gPS);
	const UINT64 cs = SelectedHashLocked(gCS);
	const UINT64 gs = SelectedHashLocked(gGS);
	const UINT64 ds = SelectedHashLocked(gDS);
	const UINT64 hs = SelectedHashLocked(gHS);
	const uint32_t ib = SelectedIaHashLocked(gIB);
	const uint32_t vb = SelectedIaHashLocked(gVB);
	const uint32_t rt = SelectedRtHashLocked(gRT);
	const uint32_t cats = gActiveCategories.load(std::memory_order_relaxed);
	const int vbSlot = gSelectedVbSlot;

	// Line 1: per-category position/total (DX11 top line).
	size_t offset = 0;
	offset += swprintf_s(buffer + offset, bufferCount - offset,
		L"VS:%zu/%zu  PS:%zu/%zu  CS:%zu/%zu  IB:%zu/%zu  VB:%zu/%zu",
		DisplayIndexLocked(gVS), gVS.visited.size(),
		DisplayIndexLocked(gPS), gPS.visited.size(),
		DisplayIndexLocked(gCS), gCS.visited.size(),
		DisplayIndexLocked(gIB), gIB.active.size(),
		DisplayIndexLocked(gVB), gVB.active.size());
	if (vbSlot >= 0 && offset + 16 < bufferCount)
		offset += swprintf_s(buffer + offset, bufferCount - offset, L"[slot%d]", vbSlot);
	if (((cats & (kCatGS | kCatDS | kCatHS | kCatRT)) ||
			!gGS.visited.empty() || !gDS.visited.empty() || !gHS.visited.empty() || !gRT.active.empty()) &&
		offset + 48 < bufferCount) {
		offset += swprintf_s(buffer + offset, bufferCount - offset,
			L"  GS:%zu/%zu  DS:%zu/%zu  HS:%zu/%zu  RT:%zu/%zu",
			DisplayIndexLocked(gGS), gGS.visited.size(),
			DisplayIndexLocked(gDS), gDS.visited.size(),
			DisplayIndexLocked(gHS), gHS.visited.size(),
			DisplayIndexLocked(gRT), gRT.active.size());
	}

	const bool verbose = gVerboseOverlay.load(std::memory_order_relaxed);
	UINT ibIndexCount = 0, ibFirstIndex = 0;
	UINT vbIndexCount = 0, vbFirstIndex = 0, vbVertexCount = 0, vbFirstVertex = 0;
	uint32_t vbSlotsMask = 0;
	if (verbose) {
		if (const auto it = gIB.active.find(gIB.selectedHash); it != gIB.active.end()) {
			ibIndexCount = it->second.lastIndexCount;
			ibFirstIndex = it->second.lastFirstIndex;
		}
		if (const auto it = gVB.active.find(gVB.selectedHash); it != gVB.active.end()) {
			vbIndexCount = it->second.lastIndexCount;
			vbFirstIndex = it->second.lastFirstIndex;
			vbVertexCount = it->second.lastVertexCount;
			vbFirstVertex = it->second.lastFirstVertex;
			vbSlotsMask = it->second.slotMask;
		}
	}

	// Line 2: all armed selections with their hashes (multi-target DX11 info lines).
	const bool anyArmed = gVS.armed || gPS.armed || gCS.armed || gGS.armed || gDS.armed || gHS.armed ||
		gIB.selectedHash || gVB.selectedHash || gRT.selectedKey;
	if (anyArmed && offset + 2 < bufferCount) {
		offset += swprintf_s(buffer + offset, bufferCount - offset, L"\n");
		bool first = true;
		auto appendSep = [&]() {
			if (!first && offset + 4 < bufferCount)
				offset += swprintf_s(buffer + offset, bufferCount - offset, L"   ");
			first = false;
		};
		if (gVS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"VS %016llx", static_cast<unsigned long long>(vs));
		}
		if (gPS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"PS %016llx", static_cast<unsigned long long>(ps));
		}
		if (gCS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"CS %016llx", static_cast<unsigned long long>(cs));
		}
		if (gGS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"GS %016llx", static_cast<unsigned long long>(gs));
		}
		if (gDS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"DS %016llx", static_cast<unsigned long long>(ds));
		}
		if (gHS.armed && offset + 24 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"HS %016llx", static_cast<unsigned long long>(hs));
		}
		if (gIB.selectedHash && offset + 16 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"IB %08x", ib);
		}
		if (gVB.selectedHash && offset + 16 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"VB %08x", vb);
			if (verbose && vbSlotsMask && offset + 32 < bufferCount) {
				std::wstring slotsText;
				for (UINT s = 0; s < 32; ++s) {
					if (vbSlotsMask & (1u << s)) {
						if (!slotsText.empty())
							slotsText.push_back(L'/');
						slotsText += std::to_wstring(s);
					}
				}
				if (!slotsText.empty() && offset + slotsText.size() + 10 < bufferCount) {
					offset += swprintf_s(buffer + offset, bufferCount - offset,
						L"[slots:%ls]", slotsText.c_str());
				}
			}
		}
		if (gRT.selectedKey && offset + 16 < bufferCount) {
			appendSep();
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"RT %08x", rt);
		}
	}
	const bool vsArmed = gVS.armed, psArmed = gPS.armed, csArmed = gCS.armed;
	const bool gsArmed = gGS.armed, dsArmed = gDS.armed, hsArmed = gHS.armed;
	if (verbose && offset + 2 < bufferCount) {
		offset += swprintf_s(buffer + offset, bufferCount - offset,
			L"\nMode: %ls  Frame:%llu",
			DX12HuntMarkingModeName(DX12HuntGetMarkingMode()),
			static_cast<unsigned long long>(gPresentFrames));
		if (ibIndexCount && offset + 48 < bufferCount) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"  IB(IndexCount:%u,FirstIndex:%u)", ibIndexCount, ibFirstIndex);
		}
		if (vbVertexCount && offset + 48 < bufferCount) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"  VB(VertexCount:%u,FirstVertex:%u)", vbVertexCount, vbFirstVertex);
		} else if (vbIndexCount && offset + 48 < bufferCount) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"  VB(IndexCount:%u,FirstIndex:%u)", vbIndexCount, vbFirstIndex);
		}
		if (gShowOriginal.load(std::memory_order_relaxed) && offset + 20 < bufferCount)
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"  [ShowOriginal]");
		if (gTuneEnabled.load(std::memory_order_relaxed) && offset + 2 < bufferCount) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"  Tune:[%.3g, %.3g, %.3g, %.3g]",
				gTuneValues[0], gTuneValues[1], gTuneValues[2], gTuneValues[3]);
		}
	}
	ReleaseSRWLockShared(&gHuntLock);

	auto appendInfoText = [&](const char *stage, const wchar_t *label, bool armed, UINT64 hash) {
		if (!armed || !hash || offset + 16 >= bufferCount)
			return;
		const std::wstring info = LookupShaderFixInfoText(stage, hash);
		if (!info.empty() && offset + info.size() + 12 < bufferCount)
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"\n%ls: %ls", label, info.c_str());
	};
	appendInfoText("vs", L"VS", vsArmed, vs);
	appendInfoText("ps", L"PS", psArmed, ps);
	appendInfoText("cs", L"CS", csArmed, cs);
	appendInfoText("gs", L"GS", gsArmed, gs);
	appendInfoText("ds", L"DS", dsArmed, ds);
	appendInfoText("hs", L"HS", hsArmed, hs);
}

std::string DX12HuntQueryTargetJson(std::string_view target, unsigned offset)
{
	std::string lower;
	lower.reserve(target.size());
	for (char c : target)
		lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? (c + ('a' - 'A')) : c));

	std::vector<std::string> hashes;
	int selectedIndex = -1;
	std::string selectedHash;
	bool validTarget = true;

	AcquireSRWLockShared(&gHuntLock);
	auto collectStage = [&](const StageSelection &stage) {
		hashes.reserve(stage.visited.size());
		size_t idx = 0;
		for (UINT64 h : stage.visited) {
			char buf[20];
			snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
			if (stage.armed && h == stage.selectedHash) {
				selectedIndex = static_cast<int>(idx);
				selectedHash = buf;
			}
			hashes.emplace_back(buf);
			++idx;
		}
	};
	auto collectIa = [&](const IaSelection &sel) {
		hashes.reserve(sel.active.size());
		size_t idx = 0;
		for (const auto &[selKey, rec] : sel.active) {
			char buf[16];
			snprintf(buf, sizeof(buf), "%08x", rec.viewHash);
			if (sel.selectedPosition > 0 && selKey == sel.selectedHash) {
				selectedIndex = static_cast<int>(idx);
				selectedHash = buf;
			}
			hashes.emplace_back(buf);
			++idx;
		}
	};
	if (lower == "vs") collectStage(gVS);
	else if (lower == "ps") collectStage(gPS);
	else if (lower == "cs") collectStage(gCS);
	else if (lower == "gs") collectStage(gGS);
	else if (lower == "ds") collectStage(gDS);
	else if (lower == "hs") collectStage(gHS);
	else if (lower == "ib") collectIa(gIB);
	else if (lower == "vb") collectIa(gVB);
	else if (lower == "rt") {
		hashes.reserve(gRT.active.size());
		size_t idx = 0;
		for (const auto &[key, rec] : gRT.active) {
			char buf[16];
			snprintf(buf, sizeof(buf), "%08x", rec.displayHash);
			if (gRT.selectedPosition > 0 && key == gRT.selectedKey) {
				selectedIndex = static_cast<int>(idx);
				selectedHash = buf;
			}
			hashes.emplace_back(buf);
			++idx;
		}
	} else {
		validTarget = false;
	}
	const bool huntingActive = DX12HuntIsEnabled();
	const wchar_t *modeNameW = DX12HuntMarkingModeName(DX12HuntGetMarkingMode());
	ReleaseSRWLockShared(&gHuntLock);

	if (!validTarget)
		return "{\"error\":\"Unknown hunting target. Expected ib, vb, vs, ps, cs, gs, hs, ds or rt.\"}";

	std::string modeName;
	if (modeNameW) {
		for (const wchar_t *p = modeNameW; *p; ++p)
			modeName.push_back(static_cast<char>(*p < 128 ? *p : '?'));
	}
	const size_t total = hashes.size();
	size_t end = (std::min)(static_cast<size_t>(offset), total);
	std::string out = "{\"target\":\"" + lower +
		"\",\"hunting\":" + (huntingActive ? "true" : "false") +
		",\"marking_mode\":\"" + modeName +
		"\",\"total\":" + std::to_string(total) +
		",\"selected_index\":" + std::to_string(selectedIndex) +
		",\"selected_hash\":" + (selectedHash.empty() ? std::string("null") : ("\"" + selectedHash + "\"")) +
		",\"items\":[";
	for (const size_t limit = (std::min)(total, end + 64); end < limit; ++end) {
		if (end != offset)
			out += ',';
		const bool isSel = (static_cast<int>(end) == selectedIndex);
		out += "{\"index\":" + std::to_string(end) +
			",\"hash\":\"" + hashes[end] +
			"\",\"selected\":" + (isSel ? "true" : "false") + "}";
	}
	out += "],\"next_offset\":" + std::to_string(end) + "}";
	return out;
}
