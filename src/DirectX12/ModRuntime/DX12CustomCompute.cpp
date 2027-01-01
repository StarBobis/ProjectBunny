#include "DX12ModRuntimeInternal.h"
#include "DX12CustomCompute.h"
#include "DX12DHashGpu.h"
#include "Tracking/DX12CommandBufferReadback.h"
#include "../Core/Models/DX12ShaderStageAccess.h"
#include "DX12FrameBufferSnapshots.h"
#include "Runtime/DX12IndirectCommand.h"
#include "Runtime/DX12GpuTimeline.h"
#include "Core/DX12RecordingVariants.h"
#include "DX12ComputeDescriptorTables.h"
#include "IniStoreIndex.h"
#include "IniSpatialPool.h"
#include "IaBufferElementCount.h"
#include "util.h"
#include "DX12DispatchConstantBuffer.h"
#include "DX12InheritedComputeViews.h"
#include "DX12CustomShaderCompile.h"
#include "DX12DirectDrawSrv.h"
#include "DX12UploadPageAllocator.h"
#include "Resources/Dump/DX12PsoInputLayoutUtils.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <compare>
#include <d3dcompiler.h>
#include <shared_mutex>

std::mutex gDX12ComputeBindingMutex;

DX12ComputeResourceRef DX12ComputeResourceRef::Capture(const std::wstring &value)
{
	auto view = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(value);
	auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(view) : view;
	return {std::move(view), std::move(name)};
}

class DX12RecordingBufferSnapshots
{
public:
	struct IaSampleKey
	{
		D3D12_GPU_VIRTUAL_ADDRESS address;
		UINT64 bytes;
		UINT stride;
		DXGI_FORMAT format;
		bool typedIndex;
		auto operator<=>(const IaSampleKey &) const = default;
	};

	struct IaSample
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> source;
		UINT64 allocationGeneration;
		UINT64 resolveGeneration;
		DX12ComputeBufferSnapshot snapshot;
	};

	// The owner of this store resets it whenever the native list is rerecorded.
	UINT64 reloadGeneration = 0;
	std::map<std::wstring, DX12ComputeBufferSnapshot> buffers;
	std::map<IaSampleKey, IaSample> iaSamples;
	std::unordered_map<ID3D12Resource *, D3D12_RESOURCE_STATES> copyBufferStates;
};

struct DX12RecordingComputeTexture
{
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
	D3D_SRV_DIMENSION dimension = D3D_SRV_DIMENSION_UNKNOWN;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT slices = 0;
};

class DX12RecordingComputeResources
{
public:
	using Key = std::pair<UINT64, std::wstring>;
	std::map<Key, std::shared_ptr<DX12RecordingComputeBuffer>> buffers;
	std::map<Key, std::shared_ptr<DX12RecordingComputeTexture>> textures;
	Microsoft::WRL::ComPtr<ID3D12Resource> indirectArguments;
	DX12GpuDrawArgumentPage drawArguments, indexedDrawArguments;
	std::shared_ptr<const DX12IndexedDrawBounds> indexedDrawBounds;
	std::shared_ptr<const DX12DrawAutoBuilder> drawAutoBuilder;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> drawSignature, indexedDrawSignature;
};

namespace {
using Microsoft::WRL::ComPtr;

struct FrameBufferEntry
{
	DX12FrameBufferSource source;
	IUnknown *device = nullptr;
	DX12ComputeBufferSnapshot view;
};

class FrameBufferSnapshots
{
public:
	std::atomic<LONG> publishedPresent{-1};
	std::shared_mutex mutex;
	UINT64 reloadGeneration = 0;
	std::map<std::wstring, FrameBufferEntry> named;
	std::map<DX12FrameBufferSource, FrameBufferEntry> current;
	std::map<DX12FrameBufferSource, FrameBufferEntry> previous;
};

FrameBufferSnapshots frameBuffers;

struct PersistentCopySnapshotEntry
{
	IUnknown *device = nullptr;
	UINT64 reloadGeneration = 0;
	DX12ComputeBufferSnapshot view;
	bool submitted = false;
	const void *dirtyOnList = nullptr;
};

class PersistentCopySnapshots
{
public:
	std::shared_mutex mutex;
	std::atomic<size_t> count{0};
	std::unordered_map<std::wstring, PersistentCopySnapshotEntry> named;
	std::unordered_map<const void *, std::vector<std::wstring>> pendingByList;
	std::atomic<size_t> pendingListCount{0};
};

PersistentCopySnapshots persistentCopySnapshots;

bool FindPersistentCopySnapshot(ID3D12Device *device, const std::wstring &key,
	const void *currentListId, bool requireCleanOnList, DX12ComputeBufferSnapshot &outSnapshot,
	bool onlySameListDirty = false)
{
	if (persistentCopySnapshots.count.load(std::memory_order_acquire) == 0)
		return false;
	std::shared_lock lock(persistentCopySnapshots.mutex);
	const auto it = persistentCopySnapshots.named.find(key);
	if (it == persistentCopySnapshots.named.end())
		return false;
	const auto &entry = it->second;
	if (entry.reloadGeneration != DX12ModGetReloadGenerationFast())
		return false;
	if (device && entry.device != DX12Wrapper::Unwrap(device))
		return false;
	if (onlySameListDirty) {
		if (!currentListId || entry.dirtyOnList != currentListId)
			return false;
	} else {
		if (!entry.submitted && (!currentListId || entry.dirtyOnList != currentListId))
			return false;
		if (requireCleanOnList && currentListId && entry.dirtyOnList == currentListId)
			return false;
	}
	outSnapshot = entry.view;
	return true;
}

void ClearPersistentCopySnapshots()
{
	std::unique_lock lock(persistentCopySnapshots.mutex);
	persistentCopySnapshots.named.clear();
	persistentCopySnapshots.pendingByList.clear();
	persistentCopySnapshots.count.store(0, std::memory_order_release);
	persistentCopySnapshots.pendingListCount.store(0, std::memory_order_release);
}

struct PooledCopyBufferEntry
{
	ComPtr<ID3D12Resource> resource;
	IUnknown *device = nullptr;
	UINT64 byteWidth = 0;
	bool allowUav = false;
	bool uavStateInitialized = false;
	ID3D12GraphicsCommandList *lastList = nullptr;
	LONG lastUsedPresent = -1;
};

class PersistentBufferCopyPool
{
public:
	static constexpr size_t kMaxEntriesPerKey = 4;

	bool Acquire(ID3D12Device *device, ID3D12GraphicsCommandList *list, const std::wstring &key,
		UINT64 byteWidth, bool allowUav, ID3D12Resource *avoidSource,
		ComPtr<ID3D12Resource> &outResource, bool *outUavInitialized = nullptr)
	{
		if (!device || !byteWidth)
			return false;
		IUnknown *rawDevice = DX12Wrapper::Unwrap(device);
		ID3D12Resource *rawAvoid = avoidSource ? DX12WrapperRuntimeUtils::UnwrapResource(avoidSource) : nullptr;
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		const LONG present = DX12RuntimeState::GetPresentCount();
		std::lock_guard lock(mMutex);
		if (mReloadGeneration != generation) {
			mBuckets.clear();
			mReloadGeneration = generation;
			return false;
		}
		auto bucketIt = mBuckets.find(key);
		if (bucketIt == mBuckets.end())
			return false;
		auto &entries = bucketIt->second;
		// Prefer an entry already bound to this command list or from an earlier frame.
		PooledCopyBufferEntry *best = nullptr;
		for (auto &entry : entries) {
			if (!entry.resource || entry.device != rawDevice || entry.byteWidth != byteWidth ||
				entry.allowUav != allowUav)
				continue;
			if (rawAvoid && DX12WrapperRuntimeUtils::UnwrapResource(entry.resource.Get()) == rawAvoid)
				continue;
			if (entry.lastList == list || entry.lastUsedPresent != present) {
				best = &entry;
				break;
			}
		}
		if (!best && entries.size() >= kMaxEntriesPerKey) {
			// Cap per-key growth: reuse a closed command list's slot if available.
			for (auto &entry : entries) {
				if (!entry.resource || entry.device != rawDevice || entry.byteWidth != byteWidth ||
					entry.allowUav != allowUav)
					continue;
				if (rawAvoid && DX12WrapperRuntimeUtils::UnwrapResource(entry.resource.Get()) == rawAvoid)
					continue;
				const auto *otherState = entry.lastList ? DX12CommandListRuntime::GetStatePtrFast(entry.lastList) : nullptr;
				if (!otherState || otherState->recordingClosed) {
					best = &entry;
					break;
				}
			}
		}
		if (!best)
			return false;
		best->lastList = list;
		best->lastUsedPresent = present;
		outResource = best->resource;
		if (outUavInitialized)
			*outUavInitialized = best->uavStateInitialized;
		return true;
	}

	void Register(ID3D12Device *device, ID3D12GraphicsCommandList *list, const std::wstring &key,
		UINT64 byteWidth, bool allowUav, bool uavStateInitialized, ID3D12Resource *resource)
	{
		if (!device || !resource || !byteWidth)
			return;
		IUnknown *rawDevice = DX12Wrapper::Unwrap(device);
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		const LONG present = DX12RuntimeState::GetPresentCount();
		std::lock_guard lock(mMutex);
		if (mReloadGeneration != generation) {
			mBuckets.clear();
			mReloadGeneration = generation;
		}
		auto &entries = mBuckets[key];
		// Evict stale mismatched-size entries from previous frames on the same device.
		std::erase_if(entries, [&](const PooledCopyBufferEntry &entry) {
			return entry.device == rawDevice && entry.allowUav == allowUav &&
				entry.byteWidth != byteWidth && entry.lastUsedPresent != present;
		});
		if (entries.size() >= kMaxEntriesPerKey)
			entries.erase(entries.begin());
		PooledCopyBufferEntry entry;
		entry.resource = resource;
		entry.device = rawDevice;
		entry.byteWidth = byteWidth;
		entry.allowUav = allowUav;
		entry.uavStateInitialized = uavStateInitialized;
		entry.lastList = list;
		entry.lastUsedPresent = present;
		entries.push_back(std::move(entry));
	}

	void EvictIdle(UINT64 currentPresent, UINT64 maxIdlePresents = 10800)
	{
		std::vector<ComPtr<ID3D12Resource>> released;
		{
			std::lock_guard lock(mMutex);
			if (mBuckets.empty())
				return;
			const UINT64 generation = DX12ModGetReloadGenerationFast();
			if (mReloadGeneration != generation) {
				for (auto &[key, entries] : mBuckets) {
					for (auto &entry : entries) {
						if (entry.resource)
							released.push_back(std::move(entry.resource));
					}
				}
				mBuckets.clear();
				mReloadGeneration = generation;
				return;
			}
			for (auto it = mBuckets.begin(); it != mBuckets.end();) {
				auto &entries = it->second;
				std::erase_if(entries, [&](PooledCopyBufferEntry &entry) {
					if (entry.lastUsedPresent < 0)
						return false;
					const UINT64 lastUsed = static_cast<UINT64>(entry.lastUsedPresent);
					const bool expired = currentPresent > lastUsed && (currentPresent - lastUsed) >= maxIdlePresents;
					if (expired && entry.resource)
						released.push_back(std::move(entry.resource));
					return expired;
				});
				if (entries.empty())
					it = mBuckets.erase(it);
				else
					++it;
			}
		}
	}

	void Clear()
	{
		std::lock_guard lock(mMutex);
		mBuckets.clear();
		mReloadGeneration = DX12ModGetReloadGenerationFast();
	}

private:
	std::mutex mMutex;
	UINT64 mReloadGeneration = 0;
	std::unordered_map<std::wstring, std::vector<PooledCopyBufferEntry>> mBuckets;
};

PersistentBufferCopyPool persistentCopyBuffers;

struct ComputeBinding
{
	D3D12_DESCRIPTOR_RANGE_TYPE type;
	UINT slot;
	bool parameters;
	bool structured;
	D3D_SRV_DIMENSION dimension;
	bool raw = false;
	UINT constantWindow = 0;
	UINT64 usedInlineWords = ~UINT64{0};
	DX12ComputeViewLayout layout{};
	bool nativeTable = false;
	bool nativeVertexInput = false;
	bool recordingContext = false;
	bool sharedUav = false;
};

struct ComputeProgram
{
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> pipeline;
	std::vector<ComputeBinding> bindings;
	std::vector<DX12ComputeSamplerSlot> samplers;
	std::optional<DX12DynamicSamplerBinding> dynamicSampler;
	bool usesDynamicResourceHeap = false;
	bool usesDynamicSamplerHeap = false;
	bool directNativeTables = false;
	bool hasNativeBindings = false;
	bool hasNativeVertexBindings = false;
	bool readsNativeUav = false;
	bool hasRecordingContext = false;
	bool renderedRecordingContext = false;
};

struct ComputeParameterBuffer
{
	ComPtr<ID3D12Resource> resource;
	UINT64 firstElement = 0;
};

std::mutex programLock;
UINT64 programGeneration = 0;
std::map<std::pair<ID3D12Device *, std::wstring>, std::shared_ptr<const ComputeProgram>> programs;
std::mutex uploadLock;
DX12UploadPageAllocator uploads;

struct DxilCbLoad {
	UINT row = 0;
	bool is64Bit = false;
};

// Reflection marks whole used variables. Refine to vector-component level via
// DXIL or DXBC disassembly when all constant buffer accesses use static rows.
UINT64 RefineUsedInlineWordsDxil(std::string_view listing, UINT slot, UINT rangeId, UINT64 fallback)
{
	// Collect SSA handles belonging to this cbuffer (class 2 = CBV).
	std::unordered_set<std::string> cbHandles;
	std::unordered_map<std::string, DxilCbLoad> cbLoads;
	UINT64 mask = 0;
	bool sawAnyLoad = false;

	auto parseUint = [](std::string_view s, UINT &out) -> bool {
		if (s.empty())
			return false;
		const auto res = std::from_chars(s.data(), s.data() + s.size(), out);
		return res.ec == std::errc();
	};
	auto trimToken = [](std::string_view s) -> std::string_view {
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
			s.remove_prefix(1);
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
			s.remove_suffix(1);
		return s;
	};

	// Pass 1: find handles and loads.
	std::string_view rest = listing;
	while (!rest.empty()) {
		const size_t nl = rest.find('\n');
		std::string_view line = trimToken(rest.substr(0, nl));
		rest.remove_prefix(nl == rest.npos ? rest.size() : nl + 1);
		if (line.empty() || line.starts_with(";") || line.starts_with("declare "))
			continue;
		const size_t eq = line.find(" = ");
		if (eq != line.npos && line.front() == '%') {
			const std::string lhs(trimToken(line.substr(0, eq)));
			const std::string_view rhs = line.substr(eq + 3);
			if (rhs.find("@dx.op.createHandle(i32 57, i8 2, i32 ") != rhs.npos) {
				const auto p = rhs.find("i8 2, i32 ") + 10;
				UINT id = 0;
				if (parseUint(rhs.substr(p), id) && id == rangeId)
					cbHandles.insert(lhs);
			} else if (rhs.find("@dx.op.createHandleFromBinding(i32 217,") != rhs.npos &&
				rhs.find("i8 2") != rhs.npos) {
				const auto p = rhs.find("{ i32 ");
				UINT lower = 0;
				if (p != rhs.npos && parseUint(rhs.substr(p + 6), lower) && lower == slot)
					cbHandles.insert(lhs);
			} else if (rhs.find("@dx.op.annotateHandle(i32 216,") != rhs.npos) {
				for (const auto &h : cbHandles) {
					if (rhs.find(h + ",") != rhs.npos) {
						cbHandles.insert(lhs);
						break;
					}
				}
			} else if (rhs.find("@dx.op.cbufferLoadLegacy") != rhs.npos) {
				bool ours = false;
				for (const auto &h : cbHandles) {
					if (rhs.find(h + ", ") != rhs.npos) {
						ours = true;
						break;
					}
				}
				if (ours) {
					sawAnyLoad = true;
					const auto lastComma = rhs.rfind(", i32 ");
					UINT row = 0;
					if (lastComma == rhs.npos || !parseUint(rhs.substr(lastComma + 6), row))
						return fallback; // dynamic row index
					const bool is64 = rhs.find(".f64(") != rhs.npos || rhs.find(".i64(") != rhs.npos;
					cbLoads.emplace(lhs, DxilCbLoad{ row, is64 });
				}
			} else if (rhs.find("@dx.op.cbufferLoad(") != rhs.npos) {
				for (const auto &h : cbHandles) {
					if (rhs.find(h + ", ") != rhs.npos)
						return fallback;
				}
			}
		}
	}
	if (!sawAnyLoad || cbLoads.empty())
		return fallback;

	// Pass 2: collect extractvalue component indices for each load result.
	rest = listing;
	while (!rest.empty()) {
		const size_t nl = rest.find('\n');
		std::string_view line = trimToken(rest.substr(0, nl));
		rest.remove_prefix(nl == rest.npos ? rest.size() : nl + 1);
		const auto extPos = line.find("extractvalue ");
		if (extPos == line.npos)
			continue;
		const auto comma = line.rfind(", ");
		if (comma == line.npos)
			continue;
		UINT comp = 0;
		if (!parseUint(line.substr(comma + 2), comp))
			continue;
		const auto pct = line.rfind('%', comma);
		if (pct == line.npos)
			continue;
		const std::string val(trimToken(line.substr(pct, comma - pct)));
		const auto it = cbLoads.find(val);
		if (it == cbLoads.end())
			continue;
		if (it->second.is64Bit) {
			const UINT w0 = it->second.row * 4u + comp * 2u;
			if (w0 < 64) mask |= UINT64{1} << w0;
			if (w0 + 1 < 64) mask |= UINT64{1} << (w0 + 1);
		} else {
			const UINT w = it->second.row * 4u + comp;
			if (w < 64)
				mask |= UINT64{1} << w;
		}
	}
	return mask ? (mask & fallback) : fallback;
}

UINT64 RefineUsedInlineWordsDxbc(const void *bytes, SIZE_T size, UINT slot, UINT64 fallback)
{
	ComPtr<ID3DBlob> disasm;
	if (FAILED(D3DDisassemble(bytes, size, D3D_DISASM_ENABLE_DEFAULT_VALUE_PRINTS, nullptr, &disasm)) || !disasm)
		return fallback;
	std::string_view text(static_cast<const char *>(disasm->GetBufferPointer()), disasm->GetBufferSize());
	const std::string prefix = "cb" + std::to_string(slot) + "[";
	UINT64 mask = 0;
	bool sawAny = false;
	size_t pos = 0;
	while ((pos = text.find(prefix, pos)) != text.npos) {
		if (pos > 0 && (std::isalnum(static_cast<unsigned char>(text[pos - 1])) || text[pos - 1] == '_')) {
			pos += prefix.size();
			continue;
		}
		// Skip comment lines (e.g., "//" header).
		const size_t lineStart = text.rfind('\n', pos);
		const std::string_view lineHead = text.substr(lineStart == text.npos ? 0 : lineStart + 1,
			pos - (lineStart == text.npos ? 0 : lineStart + 1));
		if (lineHead.find("//") != lineHead.npos) {
			pos += prefix.size();
			continue;
		}
		const size_t numStart = pos + prefix.size();
		const size_t closeBracket = text.find(']', numStart);
		if (closeBracket == text.npos)
			return fallback;
		UINT row = 0;
		const std::string_view idxText = text.substr(numStart, closeBracket - numStart);
		const auto res = std::from_chars(idxText.data(), idxText.data() + idxText.size(), row);
		if (res.ec != std::errc() || res.ptr != idxText.data() + idxText.size())
			return fallback; // dynamic index like cb0[r0.x + 0]
		sawAny = true;
		pos = closeBracket + 1;
		if (pos < text.size() && text[pos] == '.') {
			++pos;
			bool anySwizzle = false;
			while (pos < text.size()) {
				const char c = text[pos];
				UINT comp = 4;
				if (c == 'x') comp = 0;
				else if (c == 'y') comp = 1;
				else if (c == 'z') comp = 2;
				else if (c == 'w') comp = 3;
				else break;
				anySwizzle = true;
				const UINT w = row * 4u + comp;
				if (w < 64)
					mask |= UINT64{1} << w;
				++pos;
			}
			if (!anySwizzle)
				return fallback;
		} else {
			for (UINT comp = 0; comp < 4; ++comp) {
				const UINT w = row * 4u + comp;
				if (w < 64)
					mask |= UINT64{1} << w;
			}
		}
	}
	return (sawAny && mask) ? (mask & fallback) : fallback;
}

UINT64 UsedInlineWords(ID3D12ShaderReflectionConstantBuffer *block, UINT variables,
	const void *bytes, SIZE_T size, UINT slot, UINT rangeId, std::string_view *cachedDxilDisasm = nullptr)
{
	UINT64 mask = 0;
	bool anyUsed = false;
	for (UINT i = 0; i < variables; ++i) {
		auto *variable = block->GetVariableByIndex(i);
		D3D12_SHADER_VARIABLE_DESC desc{};
		if (!variable || FAILED(variable->GetDesc(&desc)))
			return ~UINT64{0};
		if (!(desc.uFlags & D3D_SVF_USED))
			continue;
		anyUsed = true;
		const UINT first = desc.StartOffset / sizeof(UINT);
		const UINT64 endByte = UINT64(desc.StartOffset) + desc.Size;
		const UINT last = static_cast<UINT>((std::min)(UINT64{64}, (endByte + sizeof(UINT) - 1) / sizeof(UINT)));
		if (first < last)
			mask |= (~UINT64{0} >> (64 - (last - first))) << first;
	}
	const UINT64 fallback = anyUsed ? mask : ~UINT64{0};
	if (!anyUsed || !bytes || !size)
		return fallback;
	if (Bunny::DX12CustomShaderCompile::IsDxilContainer(bytes, size)) {
		if (cachedDxilDisasm && !cachedDxilDisasm->empty())
			return RefineUsedInlineWordsDxil(*cachedDxilDisasm, slot, rangeId, fallback);
		if (const auto listing = DX12DisassembleDxil({ static_cast<const uint8_t *>(bytes), size }))
			return RefineUsedInlineWordsDxil({ listing->GetStringPointer(), listing->GetStringLength() },
				slot, rangeId, fallback);
		return fallback;
	}
	return RefineUsedInlineWordsDxbc(bytes, size, slot, fallback);
}

using NativeComputeSlots = std::map<std::pair<D3D12_DESCRIPTOR_RANGE_TYPE, UINT>, bool>;

std::optional<NativeComputeSlots> ComputeTableSlots(
	const Bunny::DX12CustomShaderElementSpec &spec, std::wstring_view option, bool sharedUavOnly = false)
{
	NativeComputeSlots slots;
	for (const auto &[key, value] : spec.stateLines) {
		if (key != option)
			continue;
		slots.clear();
		for (size_t begin = 0;;) {
			const auto end = value.find(L',', begin);
			Bunny::CommandListTarget target;
			const auto name = Bunny::IniDocumentText::Trim(value.substr(begin, end == std::wstring::npos ? end : end - begin));
			if (!Bunny::MigotoCommandListParser::ParseTarget(name, &target))
				return {};
			using Kind = Bunny::CommandListTargetKind;
			using Stage = Bunny::CommandListShaderStage;
			const bool vertex = target.stage == Stage::Vertex && target.kind == Kind::ConstantBuffer;
			if (target.stage != Stage::Compute && !vertex)
				return {};
			if (sharedUavOnly && target.kind != Kind::UnorderedAccessView)
				return {};
			if (target.kind != Kind::ConstantBuffer && target.kind != Kind::ShaderResource &&
				target.kind != Kind::UnorderedAccessView)
				return {};
			const auto type = target.kind == Kind::ConstantBuffer ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
				target.kind == Kind::ShaderResource ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			if (!slots.emplace(std::pair{type, target.slot}, vertex).second)
				return {};
			if (end == std::wstring::npos)
				break;
			begin = end + 1;
		}
	}
	return slots;
}

std::shared_ptr<const ComputeProgram> LoadProgram(ID3D12Device *device,
	const Bunny::DX12CustomShaderElementSpec &spec)
{
	const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(spec.stageFiles[5],
		spec.sourceDir, L"");
	if (path.empty())
		return {};
	Bunny::DX12CustomShaderBytecode compiled;
	std::vector<unsigned char> file;
	if (!Bunny::DX12CustomShaderCompile::IsCompiledShaderBinaryFile(path)) {
		std::wstring errors;
		compiled = Bunny::DX12CustomShaderCompile::CompileStage(path, 5, &errors, spec.compileFlags);
		if (!compiled) {
			DX12_LOG("DX12CustomCompute", "status=compile_failed,section=%S,error=%S",
				spec.section.c_str(), errors.c_str());
			return {};
		}
	} else if (!ReadFileBytes(path.c_str(), &file)) {
		return {};
	}
	const void *bytes = compiled ? compiled.data : file.data();
	const SIZE_T size = compiled ? compiled.size : file.size();
	ComPtr<ID3D12ShaderReflection> reflection;
	if (FAILED(Bunny::DX12CustomShaderCompile::Reflect(bytes, size, &reflection)))
		return {};
	D3D12_SHADER_DESC shader{};
	constexpr UINT maxBindings = 160;
	if (FAILED(reflection->GetDesc(&shader)) || shader.BoundResources > maxBindings)
		return {};

	auto program = std::make_shared<ComputeProgram>();
	const UINT64 requiresFlags = reflection->GetRequiresFlags();
	program->usesDynamicResourceHeap = (requiresFlags & D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING) != 0;
	program->usesDynamicSamplerHeap = (requiresFlags & D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING) != 0;
	auto nativeInputs = ComputeTableSlots(spec, L"compute_native_inputs");
	auto sharedUavs = ComputeTableSlots(spec, L"compute_shared_uavs", true);
	if (!nativeInputs || !sharedUavs)
		return {};
	std::optional<UINT> recordingContextSlot;
	for (const auto &[key, value] : spec.stateLines) {
		if (key != L"compute_recording_context")
			continue;
		Bunny::CommandListTarget target;
		const auto comma = value.find(L',');
		const auto slot = Bunny::IniDocumentText::Trim(value.substr(0, comma));
		if (!Bunny::MigotoCommandListParser::ParseTarget(slot, &target) ||
			target.stage != Bunny::CommandListShaderStage::Compute ||
			target.kind != Bunny::CommandListTargetKind::ConstantBuffer || recordingContextSlot)
			return {};
		if (comma != std::wstring::npos) {
			const auto clock = Bunny::IniDocumentText::Trim(value.substr(comma + 1));
			if (_wcsicmp(clock.c_str(), L"rendered") != 0)
				return {};
			program->renderedRecordingContext = true;
		}
		recordingContextSlot = target.slot;
	}
	program->hasNativeBindings = !nativeInputs->empty();
	program->directNativeTables = program->hasNativeBindings || !sharedUavs->empty() || recordingContextSlot.has_value();
	std::vector<D3D12_DESCRIPTOR_RANGE> ranges, samplerRanges;
	std::optional<D3D12_SHADER_INPUT_BIND_DESC> unboundedSampler;
	for (UINT index = 0; index < shader.BoundResources; ++index) {
		D3D12_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDesc(index, &binding)) || binding.Space)
			return {};
		if (binding.Type == D3D_SIT_SAMPLER && (!binding.BindCount || binding.BindCount == UINT_MAX)) {
			if (program->directNativeTables || unboundedSampler ||
				D3D12_SHVER_GET_MAJOR(shader.Version) != 6)
				return {};
			unboundedSampler = binding;
			continue;
		}
		if (!binding.BindCount || binding.BindCount - 1 > UINT_MAX - binding.BindPoint)
			return {};
		if (binding.Type == D3D_SIT_SAMPLER) {
			if (program->directNativeTables)
				return {};
			if (binding.BindCount > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE - program->samplers.size())
				return {};
			samplerRanges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, binding.BindCount, binding.BindPoint,
				0, static_cast<UINT>(program->samplers.size())});
			for (UINT i = 0; i < binding.BindCount; ++i)
				program->samplers.push_back({binding.BindPoint + i, (binding.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0});
			continue;
		}
		if (binding.BindCount > maxBindings - program->bindings.size())
			return {};
		const bool iniParamsType = binding.Type == D3D_SIT_TEXTURE && binding.ReturnType == D3D_RETURN_TYPE_FLOAT &&
			(binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1D ||
				(binding.Dimension == D3D_SRV_DIMENSION_BUFFER && binding.BindCount == 1 &&
					binding.Name && !_stricmp(binding.Name, "IniParams")));
		const bool hasIniParamsRegister = iniParamsType && spec.iniParamsRegister >= 0 &&
			static_cast<UINT>(spec.iniParamsRegister) >= binding.BindPoint &&
			static_cast<UINT>(spec.iniParamsRegister) - binding.BindPoint < binding.BindCount;
		const bool buffer = binding.Dimension == D3D_SRV_DIMENSION_BUFFER;
		const bool texture = binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY ||
			binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D || binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
			binding.Dimension == D3D_SRV_DIMENSION_TEXTURE3D;
		const bool raw = binding.Type == D3D_SIT_BYTEADDRESS || binding.Type == D3D_SIT_UAV_RWBYTEADDRESS;
		const bool counter = binding.Type == D3D_SIT_UAV_APPEND_STRUCTURED || binding.Type == D3D_SIT_UAV_CONSUME_STRUCTURED ||
			binding.Type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
		const bool srv = (binding.Type == D3D_SIT_TEXTURE && binding.Dimension >= D3D_SRV_DIMENSION_BUFFER &&
			binding.Dimension <= D3D_SRV_DIMENSION_TEXTURECUBEARRAY) || (buffer && (binding.Type == D3D_SIT_BYTEADDRESS || binding.Type == D3D_SIT_STRUCTURED));
		const bool uav = ((buffer || texture) && binding.Type == D3D_SIT_UAV_RWTYPED) ||
			(buffer && (counter || binding.Type == D3D_SIT_UAV_RWSTRUCTURED || binding.Type == D3D_SIT_UAV_RWBYTEADDRESS));
		const bool cbv = binding.Type == D3D_SIT_CBUFFER;
		if (!cbv && !srv && !uav)
			return {};
		const auto type = cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			srv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges.push_back({type, binding.BindCount, binding.BindPoint, 0, static_cast<UINT>(program->bindings.size())});
		const bool structured = counter || binding.Type == D3D_SIT_STRUCTURED ||
			binding.Type == D3D_SIT_UAV_RWSTRUCTURED;
		const auto nativeSource = nativeInputs->extract({type, binding.BindPoint});
		const bool nativeTable = !nativeSource.empty();
		const bool nativeVertexInput = nativeTable && nativeSource.mapped();
		program->hasNativeVertexBindings |= nativeVertexInput;
		const bool recordingContext = cbv && recordingContextSlot == binding.BindPoint;
		const bool sharedUav = sharedUavs->erase({type, binding.BindPoint}) != 0;
		if (((recordingContext || sharedUav) && nativeTable) || (nativeTable && uav && (!structured || counter)))
			return {};
		if (program->directNativeTables && (hasIniParamsRegister || binding.BindCount != 1 ||
			(!recordingContext && (nativeTable ? (!cbv && !buffer) : (!buffer || (!raw && !structured) || counter)))))
			return {};
		UINT constantWindow = 0;
		UINT64 usedInlineWords = ~UINT64{0};
		if (cbv) {
			constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
			constexpr UINT limit = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
			auto *block = reflection->GetConstantBufferByName(binding.Name);
			D3D12_SHADER_BUFFER_DESC desc{};
			constantWindow = limit;
			if (block && SUCCEEDED(block->GetDesc(&desc)) && desc.Size && desc.Size <= limit) {
				constantWindow = (desc.Size + alignment - 1) / alignment * alignment;
				usedInlineWords = UsedInlineWords(block, desc.Variables, bytes, size, binding.BindPoint, binding.uID);
			}
			if (recordingContext && desc.Size != sizeof(UINT) * 4)
				return {};
		}
		program->hasRecordingContext |= recordingContext;
		program->readsNativeUav |= nativeTable && uav;
		const auto layout = srv || uav ? DX12ComputeViewLayout::FromReflection(binding, structured, raw, counter) : DX12ComputeViewLayout{};
		for (UINT element = 0; element < binding.BindCount; ++element) {
			const UINT slot = binding.BindPoint + element;
			const bool params = hasIniParamsRegister && slot == static_cast<UINT>(spec.iniParamsRegister);
			program->bindings.push_back({type, slot, params, structured, binding.Dimension, raw,
				constantWindow, usedInlineWords, layout, nativeTable, nativeVertexInput, recordingContext, sharedUav});
		}
	}
	if (unboundedSampler) {
		const auto samplerRes = DX12AppendStaticSamplerIndices({static_cast<const uint8_t *>(bytes), size},
			*unboundedSampler, samplerRanges, program->samplers);
		if (samplerRes == DX12UnboundedSamplerResult::Failed)
			return {};
		if (samplerRes == DX12UnboundedSamplerResult::DynamicTable) {
			if (!program->samplers.empty())
				return {};
			program->dynamicSampler = DX12DynamicSamplerBinding{
				unboundedSampler->BindPoint, (unboundedSampler->uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0 };
		}
	}
	if (!nativeInputs->empty() || !sharedUavs->empty() || (recordingContextSlot && !program->hasRecordingContext))
		return {};
	std::array<D3D12_ROOT_PARAMETER, 2> tables{};
	UINT tableCount = 0;
	for (const auto *layout : {&ranges, &samplerRanges}) {
		if (layout->empty())
			continue;
		auto &table = tables[tableCount++];
		table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		table.DescriptorTable = {static_cast<UINT>(layout->size()), layout->data()};
	}
	std::vector<D3D12_ROOT_PARAMETER> direct;
	if (program->directNativeTables) {
		if (2 * program->bindings.size() + (program->hasRecordingContext ? 2 : 0) > D3D12_MAX_ROOT_COST)
			return {};
		direct.resize(program->bindings.size());
		for (size_t i = 0; i < direct.size(); ++i) {
			const auto &binding = program->bindings[i];
			auto &root = direct[i];
			if (binding.recordingContext) {
				root.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
				root.Constants = {binding.slot, 0, 4};
			} else if (binding.nativeTable) {
				ranges[i].OffsetInDescriptorsFromTableStart = 0;
				root.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				root.DescriptorTable = {1, &ranges[i]};
			} else {
				root.ParameterType = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ?
					D3D12_ROOT_PARAMETER_TYPE_SRV : D3D12_ROOT_PARAMETER_TYPE_UAV;
				root.Descriptor = {binding.slot, 0};
			}
		}
	}
	D3D12_ROOT_SIGNATURE_FLAGS rsFlags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	if (program->usesDynamicResourceHeap)
		rsFlags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	if (program->usesDynamicSamplerHeap)
		rsFlags |= D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{program->directNativeTables ? static_cast<UINT>(direct.size()) : tableCount,
		program->directNativeTables ? direct.data() : tables.data(), 0, nullptr, rsFlags};
	ComPtr<ID3DBlob> serialized;
	if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr)) ||
		FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
			IID_PPV_ARGS(&program->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
	pipeline.CS = {bytes, size};
	pipeline.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(program->root.Get());
	if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->pipeline))))
		return {};
	if (program->renderedRecordingContext)
		DX12RuntimeState::EnableRenderedRecordingClock();
	return program;
}

struct ComputeProgramLookup
{
	ID3D12Device *device = nullptr;
	UINT64 generation = 0;
	std::wstring section;
	std::weak_ptr<const ComputeProgram> program;
};

std::shared_ptr<const ComputeProgram> ProgramFor(ID3D12Device *device,
	const Bunny::DX12CustomShaderElementSpec &spec, UINT64 generation)
{
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	static thread_local std::array<ComputeProgramLookup, 128> lookups;
	auto &lookup = lookups[std::hash<std::wstring_view>{}(spec.section) % lookups.size()];
	if (lookup.device == device && lookup.generation == generation && lookup.section == spec.section)
		if (auto program = lookup.program.lock())
			return program;

	std::lock_guard lock(programLock);
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	if (programGeneration != generation) {
		programs.clear();
		programGeneration = generation;
	}
	const auto [entry, inserted] = programs.try_emplace({device, spec.section});
	if (inserted)
		entry->second = LoadProgram(device, spec);
	if (entry->second)
		lookup = {device, generation, spec.section, entry->second};
	return entry->second;
}

struct ResolvedBinding
{
	ComPtr<ID3D12Resource> resource;
	ComPtr<ID3D12Resource> counter;
	ComPtr<ID3D12DescriptorHeap> descriptorHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
	UINT elements = 0;
	UINT slices = 0;
	UINT64 firstElement = 0;
	bool workingRead = false;
	bool workingWrite = false;
	bool restoreInitialAfterWrite = false;
	D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	std::shared_ptr<DX12RecordingComputeBuffer> recordingBuffer;
	std::shared_ptr<DX12RecordingComputeTexture> recordingTexture;
	std::wstring recordingName;
	UINT sharedPreSkinStride = 0;

	D3D12_RESOURCE_STATES *RecordingState() const
	{
		if (recordingBuffer)
			return &recordingBuffer->state;
		return recordingTexture ? &recordingTexture->state : nullptr;
	}
};

struct ComputeBufferLayout
{
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
};

struct WorkingResourceUse
{
	bool write;
	D3D12_RESOURCE_STATES initialState, readState;
	bool restoreInitialAfterWrite = false;
};

std::wstring SnapshotKey(const std::wstring &name)
{
	return Bunny::IniDocumentText::ToLower(name);
}

DX12RecordingBufferSnapshots *RecordingSnapshots(ID3D12GraphicsCommandList *list, bool create)
{
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return nullptr;
	auto &recording = state->recordingBufferSnapshots;
	if (!recording && !create)
		return nullptr;
	const auto generation = DX12ModGetReloadGenerationFast();
	if (recording && recording->reloadGeneration == generation)
		return recording.get();
	if (!create)
		return nullptr;
	recording = std::make_shared<DX12RecordingBufferSnapshots>();
	recording->reloadGeneration = generation;
	return recording.get();
}

std::shared_ptr<const DX12RecordingBufferSnapshots> CurrentRecordingSnapshots(const DX12SimulateContext *state)
{
	const auto recording = state ? state->recordingBufferSnapshots : nullptr;
	return recording && recording->reloadGeneration == DX12ModGetReloadGenerationFast() ? recording : nullptr;
}

const DX12ComputeBufferSnapshot *FindBufferSnapshot(const DX12RecordingBufferSnapshots *recording,
	const std::wstring &key, const DX12CustomComputeSession *session)
{
	if (session) {
		const auto local = session->snapshots.find(key);
		if (local != session->snapshots.end())
			return &local->second;
	}
	if (recording) {
		const auto found = recording->buffers.find(key);
		if (found != recording->buffers.end())
			return &found->second;
	}
	return nullptr;
}

const DX12ComputeBufferSnapshot *FindInputBufferSnapshot(ID3D12Device *device,
	const DX12RecordingBufferSnapshots *recording, const std::wstring &key, const DX12CustomComputeSession *session,
	DX12ComputeBufferSnapshot &frameSnapshot)
{
	if (const auto *copy = FindBufferSnapshot(recording, key, session))
		return copy;
	const LONG published = frameBuffers.publishedPresent.load(std::memory_order_acquire);
	if (published >= 0 && published == DX12RuntimeState::GetPresentCount()) {
		std::shared_lock lock(frameBuffers.mutex);
		if (published == frameBuffers.publishedPresent.load(std::memory_order_relaxed) &&
			frameBuffers.reloadGeneration == DX12ModGetReloadGenerationFast()) {
			const auto found = frameBuffers.named.find(key);
			if (found != frameBuffers.named.end()) {
				if (!device || found->second.device == DX12Wrapper::Unwrap(device))
					frameSnapshot = found->second.view;
				return &frameSnapshot;
			}
		}
	}
	if (FindPersistentCopySnapshot(device, key, nullptr, false, frameSnapshot))
		return &frameSnapshot;
	return nullptr;
}

UINT UploadBufferElementSize(const DX12LoadedResource &resource)
{
	if (resource.format != DXGI_FORMAT_UNKNOWN)
		return DX12PsoInputLayoutUtils::FormatSize(resource.format);
	return resource.stride ? resource.stride : 4;
}

ComputeBufferLayout DeclaredLayout(const std::wstring &name, ComputeBufferLayout fallback, UINT *copyStructureStride = nullptr)
{
	AcquireSRWLockShared(&gModLock);
	const auto entry = gModResources.find(name);
	if (entry != gModResources.end()) {
		const auto &config = entry->second;
		if (!config.format.empty()) {
			fallback.format = ParseDx12ResourceFormat(config.format);
			fallback.stride = DX12PsoInputLayoutUtils::FormatSize(fallback.format);
		} else if (config.hasStride) {
			fallback = {DXGI_FORMAT_UNKNOWN, config.stride};
		}
		if (copyStructureStride && (*copyStructureStride || IsStructuredBufferType(config.type))) {
			if (config.hasStride)
				*copyStructureStride = config.stride;
			else if (!config.format.empty() || !*copyStructureStride)
				*copyStructureStride = fallback.stride;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return fallback;
}

bool SetView(ResolvedBinding &resolved, const ComputeBinding &binding,
	ComputeBufferLayout layout, UINT64 bytes, bool allowPartialTypedElement = false)
{
	if (binding.raw)
		layout = {DXGI_FORMAT_R32_TYPELESS, 4};
	if ((!binding.raw && binding.structured != (layout.format == DXGI_FORMAT_UNKNOWN)) ||
		!layout.stride || bytes < layout.stride || bytes / layout.stride > UINT_MAX ||
		(bytes % layout.stride && !(allowPartialTypedElement && !binding.raw && !binding.structured)))
		return false;
	resolved.format = layout.format;
	resolved.stride = layout.stride;
	resolved.elements = static_cast<UINT>(bytes / layout.stride);
	return true;
}

static bool RecordingBufferLayout(const std::wstring &name, bool write, DX12ComputeBufferSnapshot &view,
	bool &publishToLaterDraws, bool &fullWrite)
{
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto entry = gModResources.find(name);
	const bool scoped = entry != gModResources.end() && entry->second.recordingComputeResource;
	if (scoped) {
		const auto &config = entry->second;
		// A denied recording stays scoped. Its empty layout prevents allocation or reuse.
		if ((!write || config.bufferUavBinding.value_or(true)) && ResourceConfigLooksLikeBuffer(config) &&
			config.filename.empty() && config.data.empty()) {
			const auto layout = ResolveModBufferLayout(config, 0);
			view.format = layout.format;
			view.stride = config.format.empty() ? layout.stride : DX12PsoInputLayoutUtils::FormatSize(view.format);
			view.byteWidth = layout.byteWidth;
			view.structureStride = layout.structureStride;
			publishToLaterDraws = config.publishRecordingComputeBuffer;
			fullWrite = config.fullWriteComputeBuffer;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return scoped;
}

static std::shared_ptr<DX12RecordingComputeBuffer> CreateRecordingComputeBuffer(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12ComputeBufferSnapshot view, bool fullWrite)
{
	if (view.format != DXGI_FORMAT_UNKNOWN && !SupportsModBufferView(device, view.format, true))
		return {};
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = view.byteWidth;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (fullWrite)
		view.resource = DX12AcquireRecordedComputeBuffer(device, list, view.byteWidth);
	if (!view.resource && FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&view.resource))))
		return {};
	auto buffer = std::make_shared<DX12RecordingComputeBuffer>();
	buffer->view = std::move(view);
	return buffer;
}

static DX12RecordingComputeResources *RecordingResources(ID3D12GraphicsCommandList *list)
{
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return nullptr;
	auto &recording = state->recordingComputeResources;
	if (!recording)
		recording = std::make_shared<DX12RecordingComputeResources>();
	return recording.get();
}

static std::atomic<uint64_t> gTlsDirectPreSkinBufferClearEpoch{1};
thread_local std::shared_ptr<DX12RecordingComputeBuffer> tlsDirectPreSkinBuffer;
thread_local uint64_t tlsDirectPreSkinBufferClearEpoch = 0;
void ClearDirectPreSkinPlans();

static const std::shared_ptr<DX12RecordingComputeBuffer> *FindPublishedRecordingBuffer(
	const DX12RecordingComputeResources &recording, const std::wstring &key)
{
	const auto &buffers = recording.buffers;
	const auto found = buffers.find({DX12ModGetReloadGenerationFast(), key});
	if (found == buffers.end() || !found->second || !found->second->publishToLaterDraws || !found->second->unconditionalWrite)
		return nullptr;
	return &found->second;
}

static bool ResolveRecordingBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const ComputeBinding &binding, const std::wstring &name, const DX12ComputeBufferSnapshot &view,
	ComputeBufferLayout descriptorLayout, bool publishToLaterDraws, bool fullWrite, const DX12CustomComputeSession &session,
	ResolvedBinding &resolved)
{
	if (!SetView(resolved, binding, descriptorLayout, view.byteWidth))
		return false;
	auto key = SnapshotKey(name);
	const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	if (descriptorLayout.format != view.format && !SupportsModBufferView(device, descriptorLayout.format, write))
		return false;
	if (write) {
		auto *preSkin = session.preSkin;
		const bool directPreSkinOutput =
			preSkin && preSkin->directOutputDevice && preSkin->directOutputOriginal &&
			key == preSkin->outputName && !publishToLaterDraws && view.resourceOffset == 0 &&
			view.stride && view.byteWidth && (view.byteWidth % view.stride) == 0 &&
			(view.byteWidth / view.stride) <= UINT_MAX &&
			(view.format == DXGI_FORMAT_UNKNOWN || SupportsModBufferView(device, view.format, true));
		if (directPreSkinOutput) {
			ID3D12Resource *resizedUav = nullptr;
			ID3D12Resource *resizedVertex = nullptr;
			ID3D12DescriptorHeap *resizedHeap = nullptr;
			D3D12_CPU_DESCRIPTOR_HANDLE resizedCpu = {};
			if (AcquirePreSkinOutputResizeCacheEntry(
					preSkin->directOutputDevice, list, preSkin->directOutputOriginal,
					view.byteWidth, view.stride, static_cast<UINT>(view.byteWidth / view.stride),
					preSkin->directOutputOriginalByteWidth,
					&resizedUav, &resizedVertex, &resizedHeap, &resizedCpu,
					nullptr, nullptr)) {
				const uint64_t curDirectPreSkinEpoch =
					gTlsDirectPreSkinBufferClearEpoch.load(std::memory_order_acquire);
				if (tlsDirectPreSkinBufferClearEpoch != curDirectPreSkinEpoch) {
					if (tlsDirectPreSkinBuffer && tlsDirectPreSkinBuffer.use_count() == 1)
						tlsDirectPreSkinBuffer->view = {};
					tlsDirectPreSkinBuffer.reset();
					tlsDirectPreSkinBufferClearEpoch = curDirectPreSkinEpoch;
				}
				std::shared_ptr<DX12RecordingComputeBuffer> buffer;
				if (tlsDirectPreSkinBuffer && tlsDirectPreSkinBuffer.use_count() == 1) {
					buffer = tlsDirectPreSkinBuffer;
					*buffer = DX12RecordingComputeBuffer{};
				} else {
					buffer = std::make_shared<DX12RecordingComputeBuffer>();
					if (!tlsDirectPreSkinBuffer)
						tlsDirectPreSkinBuffer = buffer;
				}
				buffer->view = view;
				buffer->view.resource.Attach(resizedVertex);
				buffer->state = D3D12_RESOURCE_STATE_COMMON;
				buffer->publishToLaterDraws = false;
				if (resizedUav)
					resizedUav->Release();
				if (!binding.raw && descriptorLayout.format == DXGI_FORMAT_UNKNOWN &&
					descriptorLayout.stride == view.stride && resizedHeap && resizedCpu.ptr) {
					resolved.descriptorHeap.Attach(resizedHeap);
					resolved.cpu = resizedCpu;
					resizedHeap = nullptr;
				}
				if (resizedHeap)
					resizedHeap->Release();
				preSkin->directOutputResource = buffer->view.resource;
				preSkin->directOutputByteWidth = view.byteWidth;
				preSkin->directOutputStride = view.stride;
				resolved.recordingBuffer = std::move(buffer);
				resolved.initialState = D3D12_RESOURCE_STATE_COMMON;
				resolved.restoreInitialAfterWrite = true;
			}
		}
		if (!resolved.recordingBuffer) {
			auto *recording = RecordingResources(list);
			if (!recording)
				return false;
			auto &buffer = recording->buffers[{DX12ModGetReloadGenerationFast(), key}];
			if (!buffer) {
				buffer = CreateRecordingComputeBuffer(device, list, view, fullWrite);
				if (buffer)
					buffer->publishToLaterDraws = publishToLaterDraws;
			}
			if (buffer && buffer->state == D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER &&
				DX12FindWrittenComputeBuffer(&session, name) == buffer.get())
				return false;
			resolved.recordingBuffer = buffer;
		}
	} else {
		const auto found = session.writtenBuffers.find(key);
		if (found != session.writtenBuffers.end())
			resolved.recordingBuffer = found->second;
		else if (publishToLaterDraws) {
			const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
			if (state && state->recordingComputeResources)
				if (const auto *buffer = FindPublishedRecordingBuffer(*state->recordingComputeResources, key))
					resolved.recordingBuffer = *buffer;
		}
	}
	if (!resolved.recordingBuffer)
		return false;
	resolved.recordingName = std::move(key);
	resolved.resource = resolved.recordingBuffer->view.resource;
	resolved.workingWrite = write;
	resolved.workingRead = !write;
	return true;
}

bool ResolveBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const ComputeBinding &binding, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession &session, const DX12RecordingBufferSnapshots *recording,
	ResolvedBinding &resolved, bool recordingWriteOnly = false, bool markPendingWrite = true)
{
	if (reference.texture)
		return false;
	const auto resolveSnapshot = [&](const DX12ComputeBufferSnapshot &copy, const std::wstring &requestedView) {
		const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		if (!copy.resource || (write && !copy.writableRegionRef))
			return false;
		ComputeBinding effectiveBinding = binding;
		if (reference.rawView || copy.rawView)
			effectiveBinding.raw = true;
		const bool partialTypedView = copy.format != DXGI_FORMAT_UNKNOWN && copy.stride && copy.byteWidth % copy.stride;
		const auto layout = requestedView.empty() ?
			ComputeBufferLayout{copy.format, copy.stride} :
			DeclaredLayout(requestedView, {copy.format, copy.stride});
		if (!SetView(resolved, effectiveBinding, layout, copy.byteWidth, partialTypedView) ||
			copy.resourceOffset % resolved.stride)
			return false;
		resolved.resource = copy.resource;
		resolved.workingWrite = write;
		resolved.workingRead = !write;
		resolved.initialState = copy.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : copy.readState;
		resolved.firstElement = copy.resourceOffset / resolved.stride;
		return true;
	};
	if (reference.directRegion)
		return resolveSnapshot(*reference.directRegion, {});
	const auto &requested = reference.view;
	const auto &resolvedName = reference.name;
	std::optional<std::wstring> loweredSnapshotKey;
	const auto getSnapshotKey = [&]() -> const std::wstring & {
		if (!loweredSnapshotKey) {
			bool hasUpper = false;
			for (wchar_t ch : resolvedName) {
				if (ch >= L'A' && ch <= L'Z') {
					hasUpper = true;
					break;
				}
			}
			if (!hasUpper)
				return resolvedName;
			loweredSnapshotKey = SnapshotKey(resolvedName);
		}
		return *loweredSnapshotKey;
	};
	DX12ComputeBufferSnapshot frameSnapshot;
	if (const auto *copy = FindInputBufferSnapshot(device, recording, getSnapshotKey(), &session, frameSnapshot))
		return resolveSnapshot(*copy, requested);
	DX12ComputeBufferSnapshot localView;
	bool publishToLaterDraws = false;
	bool fullWrite = false;
	if (RecordingBufferLayout(resolvedName, binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV, localView,
		publishToLaterDraws, fullWrite)) {
		const ComputeBufferLayout layout{localView.format, localView.stride};
		ComputeBinding effectiveBinding = binding;
		if (reference.rawView)
			effectiveBinding.raw = true;
		return ResolveRecordingBuffer(device, list, effectiveBinding, resolvedName, localView,
			requested == resolvedName ? layout : DeclaredLayout(requested, layout), publishToLaterDraws, fullWrite, session, resolved);
	}
	if (recordingWriteOnly && binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
		return false;
	const auto resource = EnsureLoadedResourceForPreSkin(device, resolvedName);
	if (!resource)
		return false;
	ComputeBinding effectiveBinding = binding;
	if (reference.rawView || resource->allowRawBuffer)
		effectiveBinding.raw = true;
	if (effectiveBinding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
		if (binding.layout.requiresCounter)
			resource->isAppendConsumeUav = true;
		if (!EnsureResourceUavLocked(device, list, resource.Get(), resource->stride, 0, true,
			nullptr, resource->format, effectiveBinding.raw) ||
			resource->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			return false;
		resolved.resource = resource->uavResource;
		resolved.counter = resource->uavCounterResource;
		resolved.workingWrite = true;
		if (markPendingWrite)
			DX12MarkLoadedUavWritePending(list, resource->uavResource);
		if (session.preSkin && session.preSkin->outputName == getSnapshotKey())
			resolved.sharedPreSkinStride = resource->uavStride;
		const ComputeBufferLayout current{resource->uavFormat, resource->uavStride};
		const auto view = requested == resolvedName ? current : DeclaredLayout(requested, current);
		if (!SetView(resolved, effectiveBinding, view, resource->uavByteWidth))
			return false;
		if (!effectiveBinding.raw && view.format == current.format && view.stride == current.stride) {
			resolved.descriptorHeap = resource->uavHeap;
			resolved.cpu = resource->uavCpu;
		}
		return true;
	}
	if (resource->uavResource) {
		if (resource->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			return false;
		resolved.resource = resource->uavResource;
		resolved.workingRead = true;
		return SetView(resolved, effectiveBinding,
			DeclaredLayout(requested, {resource->uavFormat, resource->uavStride}), resource->uavByteWidth);
	}
	const auto layout = DeclaredLayout(requested, {resource->format, UploadBufferElementSize(*resource)});
	if (!SetView(resolved, effectiveBinding, layout, resource->byteWidth))
		return false;
	if (effectiveBinding.raw) {
		resolved.resource = resource->resource;
		return true;
	}
	// Pre-skinning can rebuild the same SRV for another stride on a different recording thread.
	// Pin its heap, backing resource and CPU handle together while the view lock is held.
	DX12LoadedSrvView view;
	if (!EnsureResourceSrvLocked(device, resource.Get(), layout.stride, 0, layout.format, &view, effectiveBinding.raw))
		return false;
	resolved.resource = std::move(view.resource);
	resolved.descriptorHeap = std::move(view.heap);
	resolved.cpu = view.cpu;
	return true;
}

static std::shared_ptr<DX12RecordingComputeTexture> CreateRecordingTexture(
	ID3D12Device *device, const std::wstring &name, D3D_SRV_DIMENSION dimension)
{
	D3D12_RESOURCE_DESC desc{};
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto entry = gModResources.find(name);
	if (entry != gModResources.end()) {
		const auto &config = entry->second;
		const bool array = dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY;
		const auto type = array ? L"RWTexture2DArray" : L"RWTexture2D";
		const UINT slices = config.hasArraySize ? config.arraySize : 1;
		if (config.recordingComputeResource && !_wcsicmp(config.type.c_str(), type) &&
			config.filename.empty() && config.data.empty() &&
			config.textureWidth && config.textureWidth <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			config.textureHeight && config.textureHeight <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			slices && slices <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION && (array || slices == 1)) {
			desc.Width = config.textureWidth;
			desc.Height = config.textureHeight;
			desc.DepthOrArraySize = static_cast<UINT16>(slices);
			desc.Format = ParseDx12ResourceFormat(config.format);
		}
	}
	ReleaseSRWLockShared(&gModLock);
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
	constexpr auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
	if (desc.Format == DXGI_FORMAT_UNKNOWN ||
		FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
		(support.Support1 & required) != required || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
		return {};

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	auto texture = std::make_shared<DX12RecordingComputeTexture>();
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			texture->state, nullptr, IID_PPV_ARGS(&texture->resource))))
		return {};
	texture->dimension = dimension;
	texture->format = desc.Format;
	texture->slices = desc.DepthOrArraySize;
	return texture;
}

static bool ResolveTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, const ComputeBinding &binding, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession *session, UINT64 generation, DX12CapturedTextureReads &reads, ResolvedBinding &resolved)
{
	if (const auto &view = reference.texture) {
		if (view->device != device || !view->resource || binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
			view->desc.ViewDimension != static_cast<D3D12_SRV_DIMENSION>(binding.dimension))
			return false;
		const auto desc = view->resource->GetDesc();
		if (binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN &&
			(!binding.layout.Matches(view->desc.ViewDimension, view->desc.Format, 0, false) ||
			(binding.layout.sampleCount && desc.SampleDesc.Count != binding.layout.sampleCount)))
			return false;
		if (view->gameAllocation) {
			DX12CapturedTextureRange range;
			std::optional<D3D12_RESOURCE_STATES> fallbackState;
			D3D12_RESOURCE_STATES tracked{};
			bool known = false, barrierTracked = false;
			constexpr UINT safeRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
				D3D12_RESOURCE_STATE_GENERIC_READ;
			if (DX12GetResourceCurrentState(view->resource.Get(), &tracked, &known, &barrierTracked) && known &&
				(tracked == D3D12_RESOURCE_STATE_COMMON || (UINT(tracked) & safeRead) != 0)) {
				fallbackState = tracked;
			}
			const bool observedFresh = state.computeBufferStateGeneration == generation;
			static const DX12TextureTransitions kEmptyTransitions;
			const DX12TextureTransitions &observedStates = observedFresh ? state.capturedTextureStates : kEmptyTransitions;
			if ((!observedFresh && !fallbackState) || !range.Set(desc, view->desc, view->gameAllocation) ||
				!reads.Add(observedStates, view->resource.Get(), range, list->GetType(), fallbackState))
				return false;
		} else if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
			// Include the underlying allocation in alias checks even through a named SRV.
			resolved.workingRead = true;
			resolved.initialState = DX12ModTextureReadState;
		}
		resolved.resource = view->resource;
		resolved.descriptorHeap = view->heap;
		resolved.cpu = view->cpu;
		resolved.format = view->desc.Format;
		return true;
	}
	const auto &name = reference.name;
	const auto key = SnapshotKey(name);
	const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	if (write) {
		if (binding.dimension != D3D_SRV_DIMENSION_TEXTURE1D &&
			binding.dimension != D3D_SRV_DIMENSION_TEXTURE1DARRAY &&
			binding.dimension != D3D_SRV_DIMENSION_TEXTURE2D &&
			binding.dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY &&
			binding.dimension != D3D_SRV_DIMENSION_TEXTURE3D)
			return false;
		bool isPersistentRw = false;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto cfgIt = gModResources.find(name);
		if (cfgIt != gModResources.end())
			isPersistentRw = IsPersistentRwTextureConfig(cfgIt->second);
		ReleaseSRWLockShared(&gModLock);
		if (isPersistentRw) {
			if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
				return false;
			std::shared_ptr<const DX12TextureView> persistentView;
			EnsurePersistentRwTexture(device, name, &persistentView);
			if (!persistentView || persistentView->device != device || !persistentView->resource ||
				!(persistentView->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
				persistentView->desc.ViewDimension != static_cast<D3D12_SRV_DIMENSION>(binding.dimension) ||
				(binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN &&
					!binding.layout.Matches(persistentView->desc.ViewDimension, persistentView->desc.Format, 0, false)))
				return false;
			resolved.resource = persistentView->resource;
			resolved.format = persistentView->desc.Format;
			if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY)
				resolved.slices = persistentView->desc.Texture1DArray.ArraySize;
			else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY)
				resolved.slices = persistentView->desc.Texture2DArray.ArraySize;
			else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE3D)
				resolved.slices = persistentView->resource->GetDesc().DepthOrArraySize;
			else
				resolved.slices = 1;
			resolved.workingWrite = true;
			resolved.initialState = DX12ModTextureReadState;
			resolved.restoreInitialAfterWrite = true;
			return true;
		}
		if (binding.dimension != D3D_SRV_DIMENSION_TEXTURE2D && binding.dimension != D3D_SRV_DIMENSION_TEXTURE2DARRAY)
			return false;
		auto *recording = RecordingResources(list);
		if (!recording)
			return false;
		auto &texture = recording->textures[{generation, key}];
		if (!texture)
			texture = CreateRecordingTexture(device, name, binding.dimension);
		resolved.recordingTexture = texture;
	} else {
		if (!session)
			return false;
		const auto previous = session->writtenTextures.find(key);
		if (previous == session->writtenTextures.end())
			return false;
		if (!state.recordingComputeResources)
			return false;
		const auto &textures = state.recordingComputeResources->textures;
		const auto owned = textures.find({generation, key});
		if (owned == textures.end() || owned->second != previous->second)
			return false;
		resolved.recordingTexture = previous->second;
	}
	const auto &texture = resolved.recordingTexture;
	if (!texture || texture->dimension != binding.dimension)
		return false;
	resolved.resource = texture->resource;
	resolved.format = texture->format;
	resolved.slices = texture->slices;
	resolved.recordingName = key;
	resolved.workingWrite = write;
	resolved.workingRead = !write;
	return true;
}

static void WriteComputeDescriptor(ID3D12Device *device, const ComputeBinding &binding,
	const ResolvedBinding &slot, D3D12_CPU_DESCRIPTOR_HANDLE cpu)
{
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
		device->CreateConstantBufferView(slot.resource ? &slot.cbv : nullptr, cpu);
		return;
	}
	if (!slot.resource && binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
		const auto null = binding.layout.NullUav();
		device->CreateUnorderedAccessView(nullptr, nullptr, &null, cpu);
		return;
	}
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && !slot.resource && binding.layout.dimension != D3D12_SRV_DIMENSION_UNKNOWN) {
		const auto null = binding.layout.NullView();
		device->CreateShaderResourceView(nullptr, &null, cpu);
		return;
	}
	if (slot.cpu.ptr) {
		device->CopyDescriptorsSimple(1, cpu, slot.cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		return;
	}
	if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = slot.format;
		if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE1D) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
		} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
			view.Texture1DArray.ArraySize = slot.slices;
		} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			view.Texture2DArray.ArraySize = slot.slices;
		} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE3D) {
			view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
			view.Texture3D.WSize = slot.slices;
		} else {
			view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			view.Buffer.FirstElement = slot.firstElement;
			view.Buffer.NumElements = slot.elements;
			view.Buffer.CounterOffsetInBytes = 0;
			view.Buffer.Flags = (binding.raw || slot.format == DXGI_FORMAT_R32_TYPELESS) ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
			view.Buffer.StructureByteStride = (view.Buffer.Flags == D3D12_BUFFER_UAV_FLAG_NONE && slot.format == DXGI_FORMAT_UNKNOWN) ? slot.stride : 0;
		}
		ID3D12Resource *counterRes = (view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
			view.Buffer.StructureByteStride != 0) ? slot.counter.Get() : nullptr;
		device->CreateUnorderedAccessView(slot.resource.Get(), counterRes, &view, cpu);
		return;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Format = slot.format;
	if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE1D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
		view.Texture1D.MipLevels = 1;
	} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
		view.Texture1DArray.MipLevels = 1;
		view.Texture1DArray.ArraySize = slot.slices;
	} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
	} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray.MipLevels = 1;
		view.Texture2DArray.ArraySize = slot.slices;
	} else if (binding.dimension == D3D_SRV_DIMENSION_TEXTURE3D) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		view.Texture3D.MipLevels = 1;
	} else {
		view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		view.Buffer.Flags = (binding.raw || slot.format == DXGI_FORMAT_R32_TYPELESS) ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
		view.Buffer.FirstElement = slot.firstElement;
		view.Buffer.NumElements = slot.elements;
		view.Buffer.StructureByteStride = (view.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE && slot.format == DXGI_FORMAT_UNKNOWN) ? slot.stride : 0;
	}
	device->CreateShaderResourceView(slot.resource.Get(), &view, cpu);
}

void Retain(ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session, IUnknown *object)
{
	if (object && session.retained.insert(object).second)
		DX12RetainRecordedPipelineObject(list, DX12CommandListRuntime::GetStatePtrFast(list), object);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *resource,
	D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return barrier;
}

bool PrepareParameters(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12CustomComputeSession &session, const float *localIniParams, ComputeParameterBuffer *buffer)
{
	static_assert(Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count == 512);
	float stackGlobalValues[Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count * 4]{};
	std::vector<float> globalValues;
	const float *values = localIniParams;
	UINT slotCount = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
	if (!values) {
		using Registers = Bunny::DX12CustomShaderRegisters;
		if (slotCount <= Registers::kIniParamsFloat4Count) {
			if (slotCount == 0)
				slotCount = Registers::kIniParamsFloat4Count;
			MigotoCommandVmUtils::CopyFastIniParams(stackGlobalValues, size_t(slotCount) * 4u);
			values = stackGlobalValues;
		} else {
			using Store = MigotoCommandVmUtils::VariableStore;
			std::lock_guard lock(Store::globalsMutex);
			slotCount = Registers::RequiredSlotCountForGlobals(Store::current.values);
			globalValues.assign(size_t(slotCount) * 4u, 0.f);
			Registers::WriteGlobals(Store::current.values, globalValues);
			values = globalValues.data();
		}
	}
	const size_t valueBytes = size_t(slotCount) * 4u * sizeof(float);
	if (buffer) {
		// Each table points to an immutable upload slice for the lifetime of its recording.
		static thread_local DX12UploadPageAllocator parameterUploads;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
		constexpr size_t elementBytes = 4 * sizeof(float);
		if (!parameterUploads.Allocate(device, values, static_cast<UINT>(valueBytes), &buffer->resource,
				&address, static_cast<UINT>(elementBytes), 2 * 1024 * 1024))
			return false;
		buffer->firstElement = (address - buffer->resource->GetGPUVirtualAddress()) / elementBytes;
		Retain(list, session, buffer->resource.Get());
		return true;
	}
	if (session.parametersWritten && session.parametersWidth >= slotCount &&
		session.parameterValues.size() >= size_t(slotCount) * 4u &&
		memcmp(values, session.parameterValues.data(), valueBytes) == 0)
		return true;
	if (!session.parameters || session.parametersWidth < slotCount) {
		if (session.parameters)
			Retain(list, session, session.parameters.Get());
		session.parameters.Reset();
		session.parametersWritten = false;
		session.parametersWidth = 0;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		desc.Width = slotCount;
		desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&session.parameters))))
			return false;
		session.parametersWidth = slotCount;
	}
	const D3D12_RESOURCE_DESC texDesc = session.parameters->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT64 totalBytes = 0;
	device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
	const size_t uploadSize = static_cast<size_t>((std::max)(totalBytes, UINT64(valueBytes)));
	std::vector<uint8_t> padded;
	const void *uploadSrc = values;
	if (uploadSize > valueBytes) {
		padded.assign(uploadSize, 0);
		memcpy(padded.data(), values, valueBytes);
		uploadSrc = padded.data();
	}
	ComPtr<ID3D12Resource> upload;
	D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	{
		std::lock_guard lock(uploadLock);
		if (!uploads.Allocate(device, uploadSrc, static_cast<UINT>(uploadSize), &upload, &address,
			D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, 2 * 1024 * 1024))
			return false;
	}
	constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	constexpr auto copy = D3D12_RESOURCE_STATE_COPY_DEST;
	if (session.parametersWritten) {
		const auto barrier = Transition(session.parameters.Get(), read, copy);
		list->ResourceBarrier(1, &barrier);
	}
	D3D12_TEXTURE_COPY_LOCATION source{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	source.PlacedFootprint = fp;
	source.PlacedFootprint.Offset = address - upload->GetGPUVirtualAddress();
	D3D12_TEXTURE_COPY_LOCATION dest{session.parameters.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	list->CopyTextureRegion(&dest, 0, 0, 0, &source, nullptr);
	const auto barrier = Transition(session.parameters.Get(), copy, read);
	list->ResourceBarrier(1, &barrier);
	Retain(list, session, upload.Get());
	Retain(list, session, session.parameters.Get());
	session.parameterValues.assign(values, values + size_t(slotCount) * 4u);
	session.parametersWritten = true;
	return true;
}

class SavedComputeBindings
{
public:
	enum class Scope { ComputePipelineAndHeaps, ComputePipeline, DescriptorHeaps };

	explicit SavedComputeBindings(const DX12SimulateContext &state, Scope scope = Scope::ComputePipelineAndHeaps)
		: scope(scope), pipeline(state.BoundPipeline()), root(state.computeRootSignature),
		  resourceHeap(state.cbvSrvUavHeap), samplerHeap(state.samplerHeap)
	{
		if (ChangesHeaps()) {
			for (UINT i = 0; i < std::size(state.graphicsRootTables); ++i) {
				if (state.graphicsRootTables[i].valid)
					graphics[graphicsCount++] = {
						state.graphicsRootTables[i].rootParameterIndex,
						state.graphicsRootTables[i].baseDescriptor};
			}
		}
		for (UINT i = 0; i < std::size(state.computeRootTables); ++i) {
			if (state.computeRootTables[i].valid)
				compute[computeCount++] = {
					state.computeRootTables[i].rootParameterIndex,
					state.computeRootTables[i].baseDescriptor};
		}
		if (scope == Scope::DescriptorHeaps)
			return;
		for (UINT i = 0; i < std::size(state.computeRootDescriptors); ++i) {
			if (state.computeRootDescriptors[i].valid)
				descriptors[descriptorCount++] = {
					state.computeRootDescriptors[i].rootParameterIndex,
					state.computeRootDescriptors[i].type,
					state.computeRootDescriptors[i].address};
		}
		for (UINT i = 0; i < std::size(state.computeRootConstants); ++i) {
			const auto &c = state.computeRootConstants[i];
			if (!c.valid)
				continue;
			const UINT maxSet = (std::min)(c.maxSet, static_cast<UINT>(std::size(c.values)));
			for (UINT w = 0; w < maxSet; ++w) {
				if (!c.valueValid[w])
					continue;
				const SavedConstantWord word{c.rootParameterIndex, w, c.values[w]};
				if (inlineConstantCount < inlineConstants.size())
					inlineConstants[inlineConstantCount++] = word;
				else
					overflowConstants.push_back(word);
			}
		}
	}

	void Restore(ID3D12GraphicsCommandList *list) const
	{
		if (ChangesHeaps()) {
			std::array<ID3D12DescriptorHeap *, 2> heaps{};
			UINT count = 0;
			if (resourceHeap)
				heaps[count++] = resourceHeap;
			if (samplerHeap)
				heaps[count++] = samplerHeap;
			list->SetDescriptorHeaps(count, heaps.data());
		}
		if (scope != Scope::DescriptorHeaps && root)
			list->SetComputeRootSignature(root);
		for (UINT i = 0; i < graphicsCount; ++i)
			list->SetGraphicsRootDescriptorTable(graphics[i].rootParameterIndex, graphics[i].baseDescriptor);
		for (UINT i = 0; i < computeCount; ++i)
			list->SetComputeRootDescriptorTable(compute[i].rootParameterIndex, compute[i].baseDescriptor);
		if (scope == Scope::DescriptorHeaps)
			return;
		for (UINT i = 0; i < descriptorCount; ++i) {
			const auto &descriptor = descriptors[i];
			if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
				list->SetComputeRootConstantBufferView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
				list->SetComputeRootShaderResourceView(descriptor.rootParameterIndex, descriptor.address);
			else if (descriptor.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
				list->SetComputeRootUnorderedAccessView(descriptor.rootParameterIndex, descriptor.address);
		}
		for (UINT i = 0; i < inlineConstantCount; ++i)
			list->SetComputeRoot32BitConstant(
				inlineConstants[i].rootParameterIndex, inlineConstants[i].value, inlineConstants[i].wordIndex);
		for (const auto &constant : overflowConstants)
			list->SetComputeRoot32BitConstant(
				constant.rootParameterIndex, constant.value, constant.wordIndex);
		if (pipeline)
			list->SetPipelineState(pipeline);
	}

private:
	struct SavedTable
	{
		UINT rootParameterIndex = 0;
		D3D12_GPU_DESCRIPTOR_HANDLE baseDescriptor{};
	};

	struct SavedDescriptor
	{
		UINT rootParameterIndex = 0;
		D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
	};

	struct SavedConstantWord
	{
		UINT rootParameterIndex = 0;
		UINT wordIndex = 0;
		UINT value = 0;
	};

	bool ChangesHeaps() const
	{
		return scope != Scope::ComputePipeline;
	}

	const Scope scope;
	ID3D12PipelineState *pipeline;
	ID3D12RootSignature *root;
	ID3D12DescriptorHeap *resourceHeap;
	ID3D12DescriptorHeap *samplerHeap;
	UINT graphicsCount = 0;
	UINT computeCount = 0;
	UINT descriptorCount = 0;
	UINT inlineConstantCount = 0;
	std::array<SavedTable, MaxRootParameters> graphics{};
	std::array<SavedTable, MaxRootParameters> compute{};
	std::array<SavedDescriptor, MaxRootParameters> descriptors{};
	std::array<SavedConstantWord, 64> inlineConstants{};
	std::vector<SavedConstantWord> overflowConstants;
};
}

static ID3D12GraphicsCommandList *FindBufferCopyList(ID3D12GraphicsCommandList *commandList)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed ||
		(list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
		return nullptr;
	return list;
}

// DX11's integer clear copies channel bits even for a floating-point view.
// Use the corresponding unsigned view on DX12. Structured buffers take the
// first word for every DWORD and cannot be cleared through a structured UAV.
static DXGI_FORMAT UintClearFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_UNKNOWN:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32_UINT:
	case DXGI_FORMAT_R32_SINT:
		return DXGI_FORMAT_R32_UINT;
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32G32_SINT:
		return DXGI_FORMAT_R32G32_UINT;
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32A32_SINT:
		return DXGI_FORMAT_R32G32B32A32_UINT;
	default:
		return DXGI_FORMAT_UNKNOWN;
	}
}

static bool DepthFormatHasStencil(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		return true;
	default:
		return false;
	}
}

static D3D12_CLEAR_FLAGS ComputeDsvClearFlags(DXGI_FORMAT format, bool reqDepth, bool reqStencil)
{
	const bool hasStencil = DepthFormatHasStencil(format);
	if (!reqDepth && !reqStencil)
		return static_cast<D3D12_CLEAR_FLAGS>(D3D12_CLEAR_FLAG_DEPTH | (hasStencil ? D3D12_CLEAR_FLAG_STENCIL : 0u));
	UINT flags = 0;
	if (reqDepth)
		flags |= D3D12_CLEAR_FLAG_DEPTH;
	if (reqStencil && hasStencil)
		flags |= D3D12_CLEAR_FLAG_STENCIL;
	return static_cast<D3D12_CLEAR_FLAGS>(flags);
}

static bool IsFloatClearableUavFormat(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_R8_SNORM:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16_SNORM:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		return true;
	default:
		return false;
	}
}

static DXGI_FORMAT UavClearFormatForTexture(DXGI_FORMAT resourceFormat, bool useInteger)
{
	switch (resourceFormat) {
	case DXGI_FORMAT_R32_TYPELESS:           return useInteger ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_R32G32_TYPELESS:        return useInteger ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32_FLOAT;
	case DXGI_FORMAT_R32G32B32A32_TYPELESS:  return useInteger ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT;
	case DXGI_FORMAT_R16_TYPELESS:           return useInteger ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R16_FLOAT;
	case DXGI_FORMAT_R16G16_TYPELESS:        return useInteger ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R16G16_FLOAT;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:  return useInteger ? DXGI_FORMAT_R16G16B16A16_UINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R8_TYPELESS:            return useInteger ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R8_UNORM;
	case DXGI_FORMAT_R8G8_TYPELESS:          return useInteger ? DXGI_FORMAT_R8G8_UINT : DXGI_FORMAT_R8G8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:      return useInteger ? DXGI_FORMAT_R8G8B8A8_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:      return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:    return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:    return DXGI_FORMAT_B8G8R8A8_UNORM;
	default:                                 return resourceFormat;
	}
}

static bool BuildTextureUavDesc(const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT uavFormat, D3D12_UNORDERED_ACCESS_VIEW_DESC &out)
{
	if (uavFormat == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count > 1)
		return false;
	out = {};
	out.Format = uavFormat;
	switch (desc.Dimension) {
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
			out.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
		}
		return true;
	case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			out.Texture2DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		}
		return true;
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
		out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
		out.Texture3D.WSize = desc.DepthOrArraySize;
		return true;
	default:
		return false;
	}
}

static bool ExecuteUavClearOnResource(ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	DX12CustomComputeSession &session, ID3D12Resource *resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC &uavDesc,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES restoreState,
	const migoto::UavClearValues &values, bool asFloat)
{
	if (!device || !list || !state || !resource)
		return false;
	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_CPU_DESCRIPTOR_HANDLE visible{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	ID3D12DescriptorHeap *heap = nullptr;
	UINT increment = 0;
	ComPtr<ID3D12DescriptorHeap> cpuHeap;
	{
		std::lock_guard lock(gDX12ComputeBindingMutex);
		const D3D12_DESCRIPTOR_HEAP_DESC hd{heapType, 1};
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpuHeap))))
			return false;
		if (!DX12AllocateInheritedComputeTable(device, heapType, 1, visible, gpu, increment, heap))
			return false;
		cpu = cpuHeap->GetCPUDescriptorHandleForHeapStart();
		device->CreateUnorderedAccessView(resource, nullptr, &uavDesc, cpu);
		device->CopyDescriptorsSimple(1, visible, cpu, heapType);
		Retain(list, session, cpuHeap.Get());
		Retain(list, session, heap);
		Retain(list, session, resource);
	}
	DX12ModFlushDrawSrvReplacement(list);
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::DescriptorHeaps);
	DX12InternalReplayScope replay;
	constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	D3D12_RESOURCE_BARRIER order{};
	order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	order.UAV.pResource = resource;
	const auto before = beforeState != uavState ? Transition(resource, beforeState, uavState) : order;
	list->ResourceBarrier(1, &before);
	list->SetDescriptorHeaps(1, &heap);
	if (asFloat)
		list->ClearUnorderedAccessViewFloat(gpu, cpu, resource, values.floating, 0, nullptr);
	else
		list->ClearUnorderedAccessViewUint(gpu, cpu, resource, values.integer, 0, nullptr);
	list->ResourceBarrier(1, &order);
	if (restoreState != uavState) {
		const auto after = Transition(resource, uavState, restoreState);
		list->ResourceBarrier(1, &after);
	}
	saved.Restore(list);
	DX12BumpResourceContentGeneration(resource);
	return true;
}

bool DX12ClearNamedComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList, const std::wstring &name,
	const migoto::UavClearValues &values, DX12CustomComputeSession &session, UINT64 generation,
	const migoto::BufferRegion *region)
{
	auto *list = FindBufferCopyList(commandList);
	if (!list || !device || !DX12StageGates::Enabled(DX12StageGates::Gate::ModCustomCompute))
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	std::unique_lock lock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	const auto reference = DX12ComputeResourceRef::Capture(name);
	// Support clearing a writable buffer Region reference stored in session/recording snapshots.
	{
		DX12ComputeBufferSnapshot frameSnap;
		const auto snapshots = CurrentRecordingSnapshots(state);
		if (const auto *copy = FindInputBufferSnapshot(device, snapshots.get(), SnapshotKey(reference.name), &session, frameSnap);
			copy && copy->resource && copy->writableRegionRef && copy->byteWidth) {
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(copy->resource.Get());
			const auto uintFmt = UintClearFormat(copy->format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_UNKNOWN : copy->format);
			if (uintFmt != DXGI_FORMAT_UNKNOWN) {
				const bool asFloat = !values.useInteger && (copy->format == DXGI_FORMAT_R32_FLOAT ||
					copy->format == DXGI_FORMAT_R32G32_FLOAT || copy->format == DXGI_FORMAT_R32G32B32A32_FLOAT);
				const auto format = asFloat ? copy->format : uintFmt;
				const UINT elemBytes = DX12PsoInputLayoutUtils::FormatSize(format);
				UINT64 clearOff = copy->resourceOffset;
				UINT64 clearLen = copy->byteWidth;
				if (region) {
					if (region->offset >= clearLen)
						return false;
					clearOff += region->offset;
					clearLen = (std::min)(clearLen - region->offset, static_cast<UINT64>(region->length));
				}
				if (elemBytes && clearOff % elemBytes == 0 && clearLen >= elemBytes && clearLen % elemBytes == 0 &&
					clearLen / elemBytes <= UINT_MAX && SupportsModBufferView(device, format, true)) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
					uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
					uavDesc.Format = format;
					uavDesc.Buffer.FirstElement = clearOff / elemBytes;
					uavDesc.Buffer.NumElements = static_cast<UINT>(clearLen / elemBytes);
					const D3D12_RESOURCE_STATES copyState = copy->readState;
					DX12MarkLoadedUavWritePending(list, rawRes);
					lock.unlock();
					return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
						copyState, copyState, values, asFloat);
				}
			}
		}
	}
	AcquireSRWLockShared(&gModLock);
	const auto config = gModResources.find(reference.name);
	const auto lowerType = config != gModResources.end() ?
		Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(config->second.type)) : std::wstring{};
	const bool isRawBufferType = lowerType == L"rwbyteaddressbuffer" || lowerType == L"byteaddressbuffer" ||
		(config != gModResources.end() &&
			(config->second.miscFlagsMask & static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews)) != 0);
	const bool defaultWritable = lowerType == L"rwbuffer" || lowerType == L"rwstructuredbuffer" ||
		lowerType == L"rwbyteaddressbuffer" || lowerType == L"appendstructuredbuffer" ||
		lowerType == L"consumestructuredbuffer";
	const bool writable = config != gModResources.end() &&
		config->second.bufferUavBinding.value_or(defaultWritable);
	ReleaseSRWLockShared(&gModLock);
	if (!writable)
		return false;
	auto layout = DeclaredLayout(reference.name, {});
	if (reference.name != reference.view)
		layout = DeclaredLayout(reference.view, layout);
	if (isRawBufferType && !layout.stride && layout.format == DXGI_FORMAT_UNKNOWN)
		layout.stride = 4;
	const auto uintFormat = UintClearFormat(layout.format);
	if (uintFormat == DXGI_FORMAT_UNKNOWN || !layout.stride || (layout.format == DXGI_FORMAT_UNKNOWN &&
		(layout.stride % sizeof(UINT) || layout.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)))
		return false;
	const bool asFloat = !values.useInteger && (layout.format == DXGI_FORMAT_R32_FLOAT ||
		layout.format == DXGI_FORMAT_R32G32_FLOAT || layout.format == DXGI_FORMAT_R32G32B32A32_FLOAT);
	const auto format = asFloat ? layout.format : uintFormat;
	if (!SupportsModBufferView(device, format, true))
		return false;
	const ComputeBinding binding{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, isRawBufferType,
		!isRawBufferType && layout.format == DXGI_FORMAT_UNKNOWN, D3D_SRV_DIMENSION_BUFFER};
	ResolvedBinding output;
	const auto snapshots = CurrentRecordingSnapshots(state);
	if (!ResolveBuffer(device, list, binding, reference, session, snapshots.get(), output))
		return false;
	auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(output.resource.Get());
	if (!output.recordingBuffer) {
		ComPtr<ID3D12Device> owner;
		if (FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
			return false;
	}
	UINT64 clearOffset = 0;
	UINT64 bytes = UINT64(output.elements) * output.stride;
	if (region) {
		if (region->offset >= bytes)
			return false;
		clearOffset = region->offset;
		bytes = (std::min)(bytes - region->offset, static_cast<UINT64>(region->length));
	}
	const UINT elementBytes = DX12PsoInputLayoutUtils::FormatSize(format);
	if (!elementBytes || clearOffset % elementBytes || bytes < elementBytes || bytes % elementBytes ||
		bytes / elementBytes > UINT_MAX || output.firstElement)
		return false;
	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	if (!session.clearCpuHeap) {
		const D3D12_DESCRIPTOR_HEAP_DESC desc{heapType, 1};
		if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&session.clearCpuHeap))))
			return false;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE visible{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	ID3D12DescriptorHeap *heap = nullptr;
	UINT increment = 0;
	if (!DX12AllocateInheritedComputeTable(device, heapType, 1, visible, gpu, increment, heap))
		return false;
	const auto cpu = session.clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
	desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	desc.Format = format;
	desc.Buffer.FirstElement = clearOffset / elementBytes;
	desc.Buffer.NumElements = static_cast<UINT>(bytes / elementBytes);
	device->CreateUnorderedAccessView(resource, nullptr, &desc, cpu);
	device->CopyDescriptorsSimple(1, visible, cpu, heapType);
	Retain(list, session, heap);
	Retain(list, session, resource);
	lock.unlock();

	DX12ModFlushDrawSrvReplacement(list);
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::DescriptorHeaps);
	DX12InternalReplayScope replay;
	constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	D3D12_RESOURCE_BARRIER order{};
	order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	order.UAV.pResource = resource;
	const auto before = output.recordingBuffer && output.recordingBuffer->state != uavState ?
		Transition(resource, output.recordingBuffer->state, uavState) : order;
	list->ResourceBarrier(1, &before);
	list->SetDescriptorHeaps(1, &heap);
	if (asFloat)
		list->ClearUnorderedAccessViewFloat(gpu, cpu, resource, values.floating, 0, nullptr);
	else
		list->ClearUnorderedAccessViewUint(gpu, cpu, resource, values.integer, 0, nullptr);
	list->ResourceBarrier(1, &order);
	saved.Restore(list);
	if (output.recordingBuffer) {
		output.recordingBuffer->state = uavState;
		output.recordingBuffer->unconditionalWrite = true;
		session.writtenBuffers.insert_or_assign(output.recordingName, output.recordingBuffer);
	} else {
		DX12MarkLoadedUavWritePending(list, resource);
		DX12BumpResourceContentGeneration(resource);
	}
	return true;
}

static DXGI_FORMAT TypedDsvFormatForClear(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_D32_FLOAT:
		return DXGI_FORMAT_D32_FLOAT;
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_R16_UNORM:
	case DXGI_FORMAT_D16_UNORM:
		return DXGI_FORMAT_D16_UNORM;
	case DXGI_FORMAT_R24G8_TYPELESS:
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
	case DXGI_FORMAT_D24_UNORM_S8_UINT:
		return DXGI_FORMAT_D24_UNORM_S8_UINT;
	case DXGI_FORMAT_R32G8X24_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	default:
		return fmt;
	}
}

static void FillTypedDsvDescForClear(const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT dsvFmt, D3D12_DEPTH_STENCIL_VIEW_DESC &out)
{
	out = {};
	out.Format = dsvFmt;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			out.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
		}
	} else if (desc.SampleDesc.Count > 1) {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
			out.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
		}
	} else {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			out.Texture2DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		}
	}
}

static bool FillTypedRtvDescForClear(const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT viewFormat, D3D12_RENDER_TARGET_VIEW_DESC &out)
{
	DXGI_FORMAT fmt = (viewFormat != DXGI_FORMAT_UNKNOWN && !DirectX::IsTypeless(viewFormat)) ? viewFormat : desc.Format;
	if (DirectX::IsTypeless(fmt))
		fmt = DirectX::MakeTypelessUNORM(fmt);
	if (fmt == DXGI_FORMAT_UNKNOWN || DirectX::IsTypeless(fmt))
		return false;
	out = {};
	out.Format = fmt;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
			out.Texture1DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
		}
	} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
		out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
		out.Texture3D.WSize = desc.DepthOrArraySize;
	} else if (desc.SampleDesc.Count > 1) {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
			out.Texture2DMSArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
		}
	} else {
		if (desc.DepthOrArraySize > 1) {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			out.Texture2DArray.ArraySize = desc.DepthOrArraySize;
		} else {
			out.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		}
	}
	return true;
}

static bool ClearDirectResourceTarget(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext *state, DX12CustomComputeSession &session,
	ID3D12Resource *resource, DXGI_FORMAT viewFormat, UINT structureStride,
	UINT64 baseOffset, UINT64 viewBytes,
	D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState,
	const Bunny::ClearCommandSpec &spec, const migoto::BufferRegion *region)
{
	if (!device || !list || !state || !resource)
		return false;
	auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	const auto desc = rawRes->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			return false;
		const DXGI_FORMAT baseFmt = (structureStride > 0 || viewFormat == DXGI_FORMAT_R32_TYPELESS) ? DXGI_FORMAT_UNKNOWN : viewFormat;
		const DXGI_FORMAT uintFmt = UintClearFormat(baseFmt);
		if (uintFmt == DXGI_FORMAT_UNKNOWN)
			return false;
		const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(baseFmt);
		const DXGI_FORMAT clearFmt = asFloat ? baseFmt : uintFmt;
		const UINT elemBytes = DX12PsoInputLayoutUtils::FormatSize(clearFmt);
		if (!elemBytes)
			return false;
		UINT64 off = baseOffset;
		UINT64 len = viewBytes ? (std::min)(desc.Width - (std::min)(off, desc.Width), viewBytes) :
			(off < desc.Width ? desc.Width - off : 0);
		if (region) {
			if (region->offset >= len)
				return false;
			off += region->offset;
			len = (std::min)(len - region->offset, static_cast<UINT64>(region->length));
		}
		if (off % elemBytes != 0 || len < elemBytes || len % elemBytes != 0 || len / elemBytes > UINT_MAX)
			return false;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uavDesc.Format = clearFmt;
		uavDesc.Buffer.FirstElement = off / elemBytes;
		uavDesc.Buffer.NumElements = static_cast<UINT>(len / elemBytes);
		return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
			beforeState, afterState, spec.values, asFloat);
	}
	if (region)
		return false;

	auto tryClearDsv = [&]() -> bool {
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return false;
		const DXGI_FORMAT dsvFmt = TypedDsvFormatForClear(viewFormat != DXGI_FORMAT_UNKNOWN ? viewFormat : desc.Format);
		const auto flags = ComputeDsvClearFlags(dsvFmt, spec.clearDepth, spec.clearStencil);
		const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		if (!flags || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap))))
			return false;
		const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		const bool needsExplicitDesc = DirectX::IsTypeless(desc.Format) || dsvFmt != desc.Format;
		if (needsExplicitDesc)
			FillTypedDsvDescForClear(desc, dsvFmt, dsvDesc);
		device->CreateDepthStencilView(rawRes, needsExplicitDesc ? &dsvDesc : nullptr, dsv);
		Retain(list, session, rawRes);
		Retain(list, session, dsvHeap.Get());
		DX12InternalReplayScope replay;
		if (beforeState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
			const auto toDs = Transition(rawRes, beforeState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
			list->ResourceBarrier(1, &toDs);
		}
		list->ClearDepthStencilView(dsv, flags, spec.dsvDepth, spec.dsvStencil, 0, nullptr);
		if (afterState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
			const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, afterState);
			list->ResourceBarrier(1, &back);
		}
		++state->depthWriteVersion;
		DX12BumpResourceContentGeneration(rawRes);
		return true;
	};

	auto tryClearUav = [&]() -> bool {
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			return false;
		const DXGI_FORMAT rawFmt = viewFormat != DXGI_FORMAT_UNKNOWN ? viewFormat : desc.Format;
		const DXGI_FORMAT uavFmt = UavClearFormatForTexture(rawFmt, spec.values.useInteger);
		const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(uavFmt);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		if (!BuildTextureUavDesc(desc, uavFmt, uavDesc))
			return false;
		return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
			beforeState, afterState, spec.values, asFloat);
	};

	auto tryClearRtv = [&]() -> bool {
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
			spec.clearDepth || spec.clearStencil || spec.values.useInteger ||
			list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return false;
		const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))))
			return false;
		const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
		const bool needsExplicitDesc = DirectX::IsTypeless(desc.Format) ||
			(viewFormat != DXGI_FORMAT_UNKNOWN && viewFormat != desc.Format);
		if (needsExplicitDesc) {
			if (!FillTypedRtvDescForClear(desc, viewFormat, rtvDesc))
				return false;
		}
		device->CreateRenderTargetView(rawRes, needsExplicitDesc ? &rtvDesc : nullptr, rtv);
		Retain(list, session, rawRes);
		Retain(list, session, rtvHeap.Get());
		DX12InternalReplayScope replay;
		if (beforeState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			const auto toRt = Transition(rawRes, beforeState, D3D12_RESOURCE_STATE_RENDER_TARGET);
			list->ResourceBarrier(1, &toRt);
		}
		list->ClearRenderTargetView(rtv, spec.values.floating, 0, nullptr);
		if (afterState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_RENDER_TARGET, afterState);
			list->ResourceBarrier(1, &back);
		}
		DX12BumpResourceContentGeneration(rawRes);
		return true;
	};

	if (spec.clearDepth || spec.clearStencil)
		return tryClearDsv();
	if (spec.values.useInteger)
		return tryClearUav();
	return tryClearDsv() || tryClearRtv() || tryClearUav();
}

static bool ClearNamedResourceTarget(ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12SimulateContext *state,
	const std::wstring &name, const Bunny::ClearCommandSpec &spec, DX12CustomComputeSession &session, UINT64 generation,
	const migoto::BufferRegion *region = nullptr)
{
	if (!device || !list || !state || name.empty() || MigotoIniCommandListUtils::EqualsI(name, L"null"))
		return false;
	if (region)
		return DX12ClearNamedComputeBuffer(device, list, name, spec.values, session, generation, region);
	const std::wstring resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
	const bool isDirect = list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;

	// Classify the named resource: RTV -> DSV -> UAV Texture -> UAV Buffer (matching DX11 create_best_view priority).
	bool isRt = false;
	bool isDs = false;
	bool isPersistentRwTex = false;
	std::shared_ptr<const DX12TextureView> existingTexView;
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		if (const auto lit = gLoadedResources.find(resolved); lit != gLoadedResources.end()) {
			const auto &rec = lit->second;
			if (rec.rtvHeap && rec.rtvCpu.ptr && rec.drawSrvTextureResource)
				isRt = true;
			else if (rec.dsvHeap && rec.dsvCpu.ptr && rec.drawSrvTextureResource)
				isDs = true;
			existingTexView = rec.primaryTextureView;
			if (!isRt && !isDs && existingTexView && existingTexView->resource) {
				const auto d = existingTexView->resource->GetDesc();
				if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
					isRt = true;
				else if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
					isDs = true;
			}
		}
		if (const auto cit = gModResources.find(resolved); cit != gModResources.end()) {
			const auto &cfg = cit->second;
			if (!isRt && !isDs) {
				if (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET))
					isRt = true;
				else if (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL))
					isDs = true;
			}
			isPersistentRwTex = IsPersistentRwTextureConfig(cfg);
		}
		ReleaseSRWLockShared(&gModLock);
	}

	if (isRt && isDirect && !spec.clearDepth && !spec.clearStencil && !spec.values.useInteger) {
		ComPtr<ID3D12Resource> res;
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
		D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
		if (DX12EnsureNamedRenderTargetView(device, resolved, res, rtv, rtvHeap, restoreState) && res && rtv.ptr) {
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(res.Get());
			Retain(list, session, rawRes);
			Retain(list, session, rtvHeap.Get());
			DX12InternalReplayScope replay;
			if (restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
				const auto toRt = Transition(rawRes, restoreState, D3D12_RESOURCE_STATE_RENDER_TARGET);
				list->ResourceBarrier(1, &toRt);
			}
			list->ClearRenderTargetView(rtv, spec.values.floating, 0, nullptr);
			if (restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
				const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_RENDER_TARGET, restoreState);
				list->ResourceBarrier(1, &back);
			}
			DX12BumpResourceContentGeneration(rawRes);
			return true;
		}
	}

	if (isDs && isDirect) {
		ComPtr<ID3D12Resource> res;
		ComPtr<ID3D12DescriptorHeap> dsvHeap;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
		if (DX12EnsureNamedDepthStencilView(device, resolved, res, dsv, dsvHeap, restoreState) && res && dsv.ptr) {
			const auto flags = ComputeDsvClearFlags(TypedDsvFormatForClear(res->GetDesc().Format), spec.clearDepth, spec.clearStencil);
			if (!flags)
				return false;
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(res.Get());
			Retain(list, session, rawRes);
			Retain(list, session, dsvHeap.Get());
			DX12InternalReplayScope replay;
			if (restoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
				const auto toDs = Transition(rawRes, restoreState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				list->ResourceBarrier(1, &toDs);
			}
			list->ClearDepthStencilView(dsv, flags, spec.dsvDepth, spec.dsvStencil, 0, nullptr);
			if (restoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
				const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, restoreState);
				list->ResourceBarrier(1, &back);
			}
			DX12BumpResourceContentGeneration(rawRes);
			return true;
		}
	}

	// If an RT+UAV or general UAV texture was cleared with int/hex values, clear via UAV directly.
	if (existingTexView && existingTexView->resource && existingTexView->device == device) {
		auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(existingTexView->resource.Get());
		const auto desc = rawRes->GetDesc();
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
			const DXGI_FORMAT rawFmt = existingTexView->desc.Format != DXGI_FORMAT_UNKNOWN ?
				existingTexView->desc.Format : desc.Format;
			const DXGI_FORMAT uavFmt = UavClearFormatForTexture(rawFmt, spec.values.useInteger);
			const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(uavFmt);
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			if (BuildTextureUavDesc(desc, uavFmt, uavDesc)) {
				return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
					DX12ModTextureReadState, DX12ModTextureReadState, spec.values, asFloat);
			}
		}
	}

	// Persistent RW texture (RWTexture1D/2D/2DArray/3D or mode=uav)
	if (isPersistentRwTex) {
		std::shared_ptr<const DX12TextureView> persistentView;
		EnsurePersistentRwTexture(device, resolved, &persistentView);
		if (persistentView && persistentView->resource && persistentView->device == device) {
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(persistentView->resource.Get());
			const auto desc = rawRes->GetDesc();
			if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
				const DXGI_FORMAT uavFmt = UavClearFormatForTexture(
					persistentView->desc.Format != DXGI_FORMAT_UNKNOWN ? persistentView->desc.Format : desc.Format,
					spec.values.useInteger);
				const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(uavFmt);
				D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				if (BuildTextureUavDesc(desc, uavFmt, uavDesc)) {
					return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
						DX12ModTextureReadState, DX12ModTextureReadState, spec.values, asFloat);
				}
			}
		}
	}

	// Recording compute texture (compute_scope = recording)
	if (state->recordingComputeResources) {
		const auto key = SnapshotKey(resolved);
		const auto it = state->recordingComputeResources->textures.find({generation, key});
		if (it != state->recordingComputeResources->textures.end() && it->second && it->second->resource) {
			auto &tex = *it->second;
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(tex.resource.Get());
			const auto desc = rawRes->GetDesc();
			const DXGI_FORMAT uavFmt = UavClearFormatForTexture(tex.format != DXGI_FORMAT_UNKNOWN ? tex.format : desc.Format,
				spec.values.useInteger);
			const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(uavFmt);
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			if (BuildTextureUavDesc(desc, uavFmt, uavDesc) &&
				ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
					tex.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, spec.values, asFloat)) {
				tex.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				session.writtenTextures.insert_or_assign(key, it->second);
				return true;
			}
		}
	}

	// Captured/copy_desc texture with ALLOW_UNORDERED_ACCESS
	if (existingTexView && existingTexView->resource && existingTexView->device == device) {
		auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(existingTexView->resource.Get());
		const auto desc = rawRes->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
			const DXGI_FORMAT uavFmt = UavClearFormatForTexture(
				existingTexView->desc.Format != DXGI_FORMAT_UNKNOWN ? existingTexView->desc.Format : desc.Format,
				spec.values.useInteger);
			const bool asFloat = !spec.values.useInteger && IsFloatClearableUavFormat(uavFmt);
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			if (BuildTextureUavDesc(desc, uavFmt, uavDesc)) {
				return ExecuteUavClearOnResource(device, list, state, session, rawRes, uavDesc,
					DX12ModTextureReadState, DX12ModTextureReadState, spec.values, asFloat);
			}
		}
	}

	return DX12ClearNamedComputeBuffer(device, list, name, spec.values, session, generation);
}

bool DX12ClearCommandTarget(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListAction &action, MigotoCommandVmUtils::State &vm,
	DX12CustomComputeSession &session, UINT64 generation,
	const DX12ModIaReplacement::OutputOverrideState *activeOutputOverride,
	const DX12DispatchSlotMap *activeComputeResources,
	const DX12ThisTargetInfo *thisInfo,
	const DX12ModIaReplacement *activeReplacement,
	const DX12ModIaReplacement::StreamOutputOverrideState *activeSoOverride)
{
	if (!device || !commandList)
		return false;
	Bunny::ClearCommandSpec spec;
	if (action.clearSpec)
		spec = *action.clearSpec;
	else if (action.clearValues)
		spec.values = *action.clearValues;
	else
		return false;

	auto *list = FindBufferCopyList(commandList);
	if (!list)
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state)
		return false;

	std::optional<migoto::BufferRegion> region;
	if (spec.hasRegion) {
		auto ctx = vm.Context(action.iniNamespace);
		ctx.requireDeclaredVariables = true;
		using Parser = MigotoCommandVmUtils::ExpressionParser;
		Parser offP(spec.regionOffsetExpr, ctx, Parser::Mode::Validated);
		Parser lenP(spec.regionSizeExpr, ctx, Parser::Mode::Validated);
		const double offV = offP.Parse();
		const double lenV = lenP.Parse();
		region = migoto::ReadBufferRegion(offV, lenV);
		if (!region || !offP.ok || !lenP.ok)
			return false;
	}
	const migoto::BufferRegion *regionPtr = region ? &*region : nullptr;

	if (!action.resource.empty())
		return ClearNamedResourceTarget(device, list, state, action.resource, spec, session, generation, regionPtr);
	if (action.poolReference && !action.poolReference->destination.scopedPool.empty()) {
		std::wstring slotName;
		if (!DX12ResolveGeneralPoolSlotName(action.poolReference->destination, action.iniNamespace,
				vm, generation, true, false, slotName))
			return false;
		return ClearNamedResourceTarget(device, list, state, slotName, spec, session, generation, regionPtr);
	}

	const auto &target = action.target;
	if (target.kind == Bunny::CommandListTargetKind::This) {
		if (!thisInfo || !thisInfo->resource)
			return false;
		D3D12_RESOURCE_STATES beforeState = thisInfo->hasFallbackState ? thisInfo->fallbackState : D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		const UINT64 alloc = DX12TrackedResourceGeneration(thisInfo->resource, dim);
		if (alloc) {
			D3D12_RESOURCE_STATES tracked{};
			if (state->capturedTextureStates.Find(alloc, 0, tracked))
				beforeState = tracked;
		}
		return ClearDirectResourceTarget(device, list, state, session,
			thisInfo->resource, thisInfo->viewFormat, thisInfo->structureStride,
			thisInfo->bufferOffset, thisInfo->bufferBytes, beforeState, beforeState, spec, regionPtr);
	}
	if (target.kind == Bunny::CommandListTargetKind::RenderTarget) {
		if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return false;
		uint32_t slot = target.slot;
		if (target.IsDynamicSlot() && !DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &slot))
			return false;
		if (slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
			return false;
		if (activeOutputOverride && (activeOutputOverride->rtMask & (1u << slot))) {
			if (!activeOutputOverride->rtResources[slot] || !activeOutputOverride->rts[slot].ptr)
				return false;
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(activeOutputOverride->rtResources[slot].Get());
			const auto restoreState = activeOutputOverride->rtRestoreStates[slot];
			Retain(list, session, rawRes);
			for (const auto &h : activeOutputOverride->retainedHeaps)
				if (h) Retain(list, session, h.Get());
			DX12InternalReplayScope replay;
			if (restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
				const auto toRt = Transition(rawRes, restoreState, D3D12_RESOURCE_STATE_RENDER_TARGET);
				list->ResourceBarrier(1, &toRt);
			}
			list->ClearRenderTargetView(activeOutputOverride->rts[slot], spec.values.floating, 0, nullptr);
			if (restoreState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
				const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_RENDER_TARGET, restoreState);
				list->ResourceBarrier(1, &back);
			}
			DX12BumpResourceContentGeneration(rawRes);
			return true;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle{};
		if (const auto *savedViews = state->callerOutputs.RestorableViews(generation);
			savedViews && slot < savedViews->colorCount && savedViews->colors[slot].ptr) {
			rtvHandle = savedViews->colors[slot];
		} else if (const auto meta = state->callerOutputs.Metadata();
			meta && slot < meta->size() && (*meta)[slot].tracked && (*meta)[slot].source.ptr) {
			rtvHandle = (*meta)[slot].source;
		}
		if (!rtvHandle.ptr)
			return false;
		DX12InternalReplayScope replay;
		list->ClearRenderTargetView(rtvHandle, spec.values.floating, 0, nullptr);
		return true;
	}

	if (target.kind == Bunny::CommandListTargetKind::DepthStencil) {
		if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return false;
		if (activeOutputOverride && activeOutputOverride->hasDepth) {
			if (!activeOutputOverride->dsvResource || !activeOutputOverride->dsv.ptr)
				return false;
			const auto flags = ComputeDsvClearFlags(activeOutputOverride->dsvResource->GetDesc().Format,
				spec.clearDepth, spec.clearStencil);
			if (!flags)
				return false;
			auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(activeOutputOverride->dsvResource.Get());
			const auto restoreState = activeOutputOverride->dsvRestoreState;
			Retain(list, session, rawRes);
			for (const auto &h : activeOutputOverride->retainedHeaps)
				if (h) Retain(list, session, h.Get());
			DX12InternalReplayScope replay;
			if (restoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
				const auto toDs = Transition(rawRes, restoreState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				list->ResourceBarrier(1, &toDs);
			}
			list->ClearDepthStencilView(activeOutputOverride->dsv, flags, spec.dsvDepth, spec.dsvStencil, 0, nullptr);
			if (restoreState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
				const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_DEPTH_WRITE, restoreState);
				list->ResourceBarrier(1, &back);
			}
			++state->depthWriteVersion;
			DX12BumpResourceContentGeneration(rawRes);
			return true;
		}
		const auto meta = state->callerOutputs.Metadata();
		constexpr size_t dsvIdx = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
		D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle{};
		if (const auto *savedViews = state->callerOutputs.RestorableViews(generation);
			savedViews && savedViews->depth.ptr) {
			dsvHandle = savedViews->depth;
		} else if (meta && dsvIdx < meta->size() && (*meta)[dsvIdx].tracked && (*meta)[dsvIdx].source.ptr) {
			dsvHandle = (*meta)[dsvIdx].source;
		}
		if (!dsvHandle.ptr)
			return false;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		if (meta && dsvIdx < meta->size() && (*meta)[dsvIdx].tracked) {
			fmt = static_cast<DXGI_FORMAT>((*meta)[dsvIdx].descriptor.viewFormat);
			if (fmt == DXGI_FORMAT_UNKNOWN && (*meta)[dsvIdx].retainedResource)
				fmt = (*meta)[dsvIdx].retainedResource->GetDesc().Format;
		}
		const auto flags = ComputeDsvClearFlags(fmt, spec.clearDepth, spec.clearStencil);
		if (!flags)
			return false;
		DX12InternalReplayScope replay;
		list->ClearDepthStencilView(dsvHandle, flags, spec.dsvDepth, spec.dsvStencil, 0, nullptr);
		++state->depthWriteVersion;
		return true;
	}

	if (target.kind == Bunny::CommandListTargetKind::BackBuffer) {
		if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || regionPtr)
			return false;
		ComPtr<ID3D12Resource> bb;
		const auto bbSelect = static_cast<DX12BackBufferSelect>(target.slot);
		if (!DX12RuntimeState::AcquireCurrentBackBuffer(&bb, bbSelect) || !bb)
			return false;
		ComPtr<ID3D12Device> owner;
		if (FAILED(bb->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
			return false;
		const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
		ComPtr<ID3D12DescriptorHeap> rtvHeap;
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap))))
			return false;
		const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		device->CreateRenderTargetView(bb.Get(), nullptr, rtv);
		D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_PRESENT;
		D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		const UINT64 alloc = DX12TrackedResourceGeneration(bb.Get(), dim);
		if (!alloc || !state->capturedTextureStates.Find(alloc, 0, before)) {
			if (const auto meta = state->callerOutputs.Metadata()) {
				for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
					if ((*meta)[i].tracked && (*meta)[i].retainedResource.get() == bb.Get()) {
						before = D3D12_RESOURCE_STATE_RENDER_TARGET;
						break;
					}
				}
			}
		}
		Retain(list, session, bb.Get());
		Retain(list, session, rtvHeap.Get());
		DX12InternalReplayScope replay;
		if (before != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			const auto toRt = Transition(bb.Get(), before, D3D12_RESOURCE_STATE_RENDER_TARGET);
			list->ResourceBarrier(1, &toRt);
		}
		list->ClearRenderTargetView(rtv, spec.values.floating, 0, nullptr);
		if (before != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			const auto back = Transition(bb.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, before);
			list->ResourceBarrier(1, &back);
		}
		return true;
	}

	if (target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ||
		target.kind == Bunny::CommandListTargetKind::ShaderResource) {
		uint32_t slot = target.slot;
		if (target.IsDynamicSlot() && !DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &slot))
			return false;
		const bool isUav = target.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
		const bool isCompute = target.stage == Bunny::CommandListShaderStage::Compute;
		const auto rangeType = isUav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		if (isCompute && activeComputeResources) {
			if (const auto it = activeComputeResources->find({ rangeType, slot });
				it != activeComputeResources->end() && !it->second.name.empty()) {
				return ClearNamedResourceTarget(device, list, state, it->second.name, spec, session, generation, regionPtr);
			}
		}
		const auto [visibility, denyAccess] = isCompute ?
			std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
			DX12ShaderStageAccess(target.stage);
		const D3D12_RESOURCE_STATES fallbackState = isUav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
			(isCompute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE :
			(target.stage == Bunny::CommandListShaderStage::Pixel ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE :
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				list, isCompute, rangeType, slot, 0, &bindings, denyAccess))
			return false;
		for (const auto &b : bindings) {
			if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != visibility)
				continue;
			if (b.rootDescriptor && b.gpuVirtualAddress) {
				DX12BufferResourceSummary summary;
				if (!DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) || !summary.resource)
					continue;
				const D3D12_RESOURCE_STATES curState = summary.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(summary.currentState) : fallbackState;
				if (ClearDirectResourceTarget(device, list, state, session, summary.resource,
						DXGI_FORMAT_UNKNOWN, 0, summary.resourceOffset, 0, curState, curState, spec, regionPtr))
					return true;
				continue;
			}
			if (!b.hasDescriptor || !b.descriptor.resource)
				continue;
			const auto desc = b.descriptor.resource->GetDesc();
			D3D12_RESOURCE_STATES curState = b.descriptor.hasCurrentState ?
				static_cast<D3D12_RESOURCE_STATES>(b.descriptor.currentState) : fallbackState;
			if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
				D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
				const UINT64 alloc = DX12TrackedResourceGeneration(b.descriptor.resource, dim);
				if (alloc)
					state->capturedTextureStates.Find(alloc, 0, curState);
			}
			UINT64 byteOffset = 0;
			UINT64 byteLen = 0;
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && b.descriptor.numElements > 0) {
				const DXGI_FORMAT viewFmt = static_cast<DXGI_FORMAT>(b.descriptor.viewFormat);
				const UINT viewStride = b.descriptor.structureByteStride ? b.descriptor.structureByteStride :
					(viewFmt != DXGI_FORMAT_UNKNOWN ? DX12PsoInputLayoutUtils::FormatSize(viewFmt) : 4u);
				if (viewStride) {
					byteOffset = b.descriptor.firstElement * UINT64(viewStride);
					byteLen = UINT64(b.descriptor.numElements) * UINT64(viewStride);
				}
			}
			if (ClearDirectResourceTarget(device, list, state, session, b.descriptor.resource,
					static_cast<DXGI_FORMAT>(b.descriptor.viewFormat), b.descriptor.structureByteStride,
					byteOffset, byteLen, curState, curState, spec, regionPtr))
				return true;
		}
		return false;
	}

	auto resolveBufferClearState = [&](ID3D12Resource *res, UINT64 resGen, D3D12_RESOURCE_STATES fallbackState) {
		if (!res)
			return fallbackState;
		auto *raw = DX12WrapperRuntimeUtils::UnwrapResource(res);
		if (state->computeBufferStateGeneration == generation) {
			if (const auto it = state->computeBufferStates.find(raw);
				it != state->computeBufferStates.end() && (!resGen || it->second.resourceGeneration == resGen)) {
				return it->second.state;
			}
		}
		D3D12_RESOURCE_STATES tracked = fallbackState;
		bool known = false, barrierTracked = false;
		if (DX12GetResourceCurrentState(raw, &tracked, &known, &barrierTracked) && known && barrierTracked)
			return tracked;
		return fallbackState;
	};

	auto clearBufferByGpuVa = [&](D3D12_GPU_VIRTUAL_ADDRESS gpuVa, UINT64 viewBytes,
		D3D12_RESOURCE_STATES fallbackState) -> bool {
		if (!gpuVa)
			return false;
		DX12BufferResourceSummary summary{};
		const UINT querySize = viewBytes ? static_cast<UINT>((std::min)(viewBytes, UINT64{ UINT_MAX })) : 1u;
		if (DX12ResolveTrackedBufferResourceByGpuVa(gpuVa, querySize, &summary) && summary.resource) {
			const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : summary.resource->GetDesc().Width;
			const UINT64 avail = summary.resourceOffset < totalW ? (totalW - summary.resourceOffset) : 0;
			const UINT64 len = viewBytes ? (std::min)(avail, viewBytes) : avail;
			const D3D12_RESOURCE_STATES curState = resolveBufferClearState(
				summary.resource, summary.resourceGeneration, fallbackState);
			return ClearDirectResourceTarget(device, list, state, session, summary.resource,
				DXGI_FORMAT_UNKNOWN, 0, summary.resourceOffset, len, curState, curState, spec, regionPtr);
		}
		auto tryModBuffer = [&](ID3D12Resource *cand, UINT64 capBytes, D3D12_RESOURCE_STATES candState) -> bool {
			if (!cand)
				return false;
			const auto d = cand->GetDesc();
			if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
				!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
				return false;
			const UINT64 base = cand->GetGPUVirtualAddress();
			const UINT64 totalW = capBytes ? (std::min)(d.Width, capBytes) : d.Width;
			if (!base || gpuVa < base || gpuVa >= base + totalW)
				return false;
			const UINT64 off = gpuVa - base;
			const UINT64 avail = totalW - off;
			const UINT64 len = viewBytes ? (std::min)(avail, viewBytes) : avail;
			return ClearDirectResourceTarget(device, list, state, session, cand,
				DXGI_FORMAT_UNKNOWN, 0, off, len, candState, candState, spec, regionPtr);
		};
		for (const auto &[k, written] : session.writtenBuffers) {
			if (written && tryModBuffer(written->view.resource.Get(), 0, written->state))
				return true;
		}
		ComPtr<ID3D12Resource> modRes;
		UINT64 modCap = 0;
		D3D12_RESOURCE_STATES modState = fallbackState;
		{
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			for (const auto &[k, rec] : gLoadedResources) {
				auto matchRec = [&](ID3D12Resource *cand, UINT64 cap, D3D12_RESOURCE_STATES st) -> bool {
					if (!cand)
						return false;
					const auto d = cand->GetDesc();
					if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
						!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
						return false;
					const UINT64 base = cand->GetGPUVirtualAddress();
					const UINT64 totalW = cap ? (std::min)(d.Width, cap) : d.Width;
					if (!base || gpuVa < base || gpuVa >= base + totalW)
						return false;
					modRes = cand;
					modCap = totalW;
					modState = st;
					return true;
				};
				if (matchRec(rec.uavResource, rec.uavByteWidth, rec.uavState) ||
					matchRec(rec.soBuffer, rec.soByteWidth, D3D12_RESOURCE_STATE_STREAM_OUT) ||
					matchRec(rec.resource, rec.byteWidth, fallbackState))
					break;
			}
			ReleaseSRWLockShared(&gModLock);
		}
		if (modRes)
			return tryModBuffer(modRes.Get(), modCap, modState);
		return false;
	};

	if (target.kind == Bunny::CommandListTargetKind::VertexBuffer) {
		uint32_t slot = target.slot;
		if (target.IsDynamicSlot() && !DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &slot))
			return false;
		if (slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
			return false;
		if (activeReplacement) {
			if (activeReplacement->nullVertexBufferMask & (1u << slot))
				return false;
			if (!activeReplacement->vertexBuffers.empty() &&
				slot >= activeReplacement->vertexBufferStartSlot &&
				slot < activeReplacement->vertexBufferStartSlot + activeReplacement->vertexBuffers.size()) {
				const auto &vb = activeReplacement->vertexBuffers[slot - activeReplacement->vertexBufferStartSlot];
				if (vb.BufferLocation && vb.SizeInBytes)
					return clearBufferByGpuVa(vb.BufferLocation, vb.SizeInBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
		}
		if (state->ia.hasVertexBuffer[slot]) {
			const auto &vb = state->ia.vertexBuffers[slot];
			return clearBufferByGpuVa(vb.BufferLocation, vb.SizeInBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		}
		return false;
	}

	if (target.kind == Bunny::CommandListTargetKind::IndexBuffer) {
		if (activeReplacement && activeReplacement->hasIndexBuffer) {
			const auto &ib = activeReplacement->indexBuffer;
			if (!ib.BufferLocation || !ib.SizeInBytes)
				return false;
			return clearBufferByGpuVa(ib.BufferLocation, ib.SizeInBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		}
		if (state->ia.hasIndexBuffer) {
			const auto &ib = state->ia.indexBuffer;
			return clearBufferByGpuVa(ib.BufferLocation, ib.SizeInBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		}
		return false;
	}

	if (target.kind == Bunny::CommandListTargetKind::StreamOutput) {
		uint32_t slot = target.slot;
		if (target.IsDynamicSlot() && !DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &slot))
			return false;
		if (slot >= D3D12_SO_BUFFER_SLOT_COUNT)
			return false;
		if (activeSoOverride && (activeSoOverride->slotMask & (1u << slot))) {
			if (!activeSoOverride->resources[slot] || !activeSoOverride->views[slot].BufferLocation)
				return false;
			const auto &v = activeSoOverride->views[slot];
			const UINT64 base = activeSoOverride->resources[slot]->GetGPUVirtualAddress();
			const UINT64 off = v.BufferLocation >= base ? (v.BufferLocation - base) : 0;
			const D3D12_RESOURCE_STATES st = activeSoOverride->restoreStates[slot];
			return ClearDirectResourceTarget(device, list, state, session, activeSoOverride->resources[slot].Get(),
				DXGI_FORMAT_UNKNOWN, 0, off, v.SizeInBytes, st, st, spec, regionPtr);
		}
		const auto &so = state->streamOutputViews[slot];
		if (so.BufferLocation && so.SizeInBytes)
			return clearBufferByGpuVa(so.BufferLocation, so.SizeInBytes, D3D12_RESOURCE_STATE_STREAM_OUT);
		return false;
	}

	if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
		uint32_t slot = target.slot;
		if (target.IsDynamicSlot() && !DX12ResolveDynamicSlot(vm, target, action.iniNamespace, &slot))
			return false;
		const bool isCompute = target.stage == Bunny::CommandListShaderStage::Compute;
		if (isCompute && activeComputeResources) {
			if (const auto it = activeComputeResources->find({ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot });
				it != activeComputeResources->end()) {
				if (it->second.directRegion && it->second.directRegion->resource) {
					const auto &dr = *it->second.directRegion;
					const D3D12_RESOURCE_STATES st = dr.immutableUpload ?
						D3D12_RESOURCE_STATE_GENERIC_READ : dr.readState;
					return ClearDirectResourceTarget(device, list, state, session, dr.resource.Get(),
						DXGI_FORMAT_UNKNOWN, 0, dr.resourceOffset, dr.byteWidth, st, st, spec, regionPtr);
				}
				if (!it->second.name.empty())
					return ClearNamedResourceTarget(device, list, state, it->second.name, spec, session, generation, regionPtr);
				return false;
			}
		}
		const auto [visibility, denyAccess] = isCompute ?
			std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
			DX12ShaderStageAccess(target.stage);
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				list, isCompute, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot, 0, &bindings, denyAccess))
			return false;
		for (const auto &b : bindings) {
			if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != visibility)
				continue;
			if (b.rootDescriptor && b.gpuVirtualAddress) {
				if (clearBufferByGpuVa(b.gpuVirtualAddress, 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))
					return true;
				continue;
			}
			if (b.hasDescriptor && b.descriptor.gpuVirtualAddress && b.descriptor.cbvSize) {
				if (clearBufferByGpuVa(b.descriptor.gpuVirtualAddress, b.descriptor.cbvSize,
						D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))
					return true;
			}
		}
		return false;
	}
	return false;
}

static bool IsCompatibleClearUavState(D3D12_RESOURCE_STATES state)
{
	return state == D3D12_RESOURCE_STATE_COMMON ||
		(state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0;
}

void DX12FrameAnalysisClearBoundTargets(
	ID3D12GraphicsCommandList *commandList, DX12SimulateContext *runtimeState, bool isCompute)
{
	if (!commandList || DX12InternalReplayState::IsActive() || !DX12FrameAnalysisState::IsCapturing())
		return;
	if (!(DX12AnalysisOptions::CurrentCallOptionsFast() & DX12AnalysisOptions::ClearRt))
		return;
	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list)
		return;
	const D3D12_COMMAND_LIST_TYPE listType = list->GetType();
	if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE)
		return;
	DX12SimulateContext *state = runtimeState ? runtimeState :
		DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || state->inRenderPass)
		return;

	if (!isCompute && listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
		const float zeroColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if (const auto &meta = state->callerOutputs.Metadata()) {
			for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				const auto &entry = (*meta)[i];
				if (!entry.tracked || !entry.source.ptr || !entry.descriptor.resource)
					continue;
				ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(entry.descriptor.resource);
				if (rawRes && DX12FrameAnalysisState::TryMarkClearRtSeen(rawRes)) {
					DX12InternalReplayScope replay;
					list->ClearRenderTargetView(entry.source, zeroColor, 0, nullptr);
				}
			}
		} else if (state->omColorTargetCount > 0) {
			const UINT rtCount = (std::min<UINT>)(state->omColorTargetCount, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
			for (UINT i = 0; i < rtCount; ++i) {
				const D3D12_CPU_DESCRIPTOR_HANDLE rtv = state->omRtvs[i];
				if (!rtv.ptr)
					continue;
				DX12DescriptorSummary summary;
				if (!DX12FindDescriptorSummaryByCpuHandle(rtv.ptr, &summary) || !summary.resource)
					continue;
				ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(summary.resource);
				if (rawRes && DX12FrameAnalysisState::TryMarkClearRtSeen(rawRes)) {
					DX12InternalReplayScope replay;
					list->ClearRenderTargetView(rtv, zeroColor, 0, nullptr);
				}
			}
		}
	}

	std::vector<DX12CurrentShaderResourceBinding> uavBindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindings(
			list, isCompute, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, &uavBindings) || uavBindings.empty()) {
		return;
	}

	ComPtr<ID3D12Device> device;
	if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return;
	IUnknown *rawDevice = DX12Wrapper::Unwrap(device.Get());
	DX12CustomComputeSession session;
	migoto::UavClearValues zeroValues{};
	constexpr D3D12_RESOURCE_STATES uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

	for (const auto &b : uavBindings) {
		if (!b.rootDescriptor && b.tableCopyCount > 64)
			continue;
		ID3D12Resource *rawRes = nullptr;
		DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
		UINT structureStride = 0;
		UINT64 byteOffset = 0;
		UINT64 byteLen = 0;
		bool hasKnownState = false;
		D3D12_RESOURCE_STATES knownState = uavState;

		if (b.rootDescriptor && b.gpuVirtualAddress) {
			DX12BufferResourceSummary summary;
			if (!DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) || !summary.resource)
				continue;
			rawRes = DX12WrapperRuntimeUtils::UnwrapResource(summary.resource);
			byteOffset = summary.resourceOffset;
		} else if (b.hasDescriptor && b.descriptor.resource) {
			rawRes = DX12WrapperRuntimeUtils::UnwrapResource(b.descriptor.resource);
			viewFormat = static_cast<DXGI_FORMAT>(b.descriptor.viewFormat);
			structureStride = b.descriptor.structureByteStride;
		}
		if (!rawRes)
			continue;
		ComPtr<ID3D12Device> owner;
		if (FAILED(rawRes->GetDevice(IID_PPV_ARGS(&owner))) || DX12Wrapper::Unwrap(owner.Get()) != rawDevice)
			continue;
		const D3D12_RESOURCE_DESC desc = rawRes->GetDesc();
		if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
			continue;

		// Only skip when this command list itself observed a live non-UAV state
		// transition for a texture (stale creation-time state tracked before F8
		// must not prevent clearing UAVs that are already in UNORDERED_ACCESS).
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
			D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
			const UINT64 alloc = DX12TrackedResourceGeneration(rawRes, dim);
			D3D12_RESOURCE_STATES texState = uavState;
			if (alloc && state->capturedTextureStates.Find(alloc, 0, texState)) {
				hasKnownState = true;
				knownState = texState;
			}
		}
		if (hasKnownState && !IsCompatibleClearUavState(knownState))
			continue;

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		bool asFloat = false;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			if (!b.rootDescriptor && b.hasDescriptor && b.descriptor.numElements > 0) {
				const UINT viewStride = structureStride ? structureStride :
					(viewFormat != DXGI_FORMAT_UNKNOWN ? DX12PsoInputLayoutUtils::FormatSize(viewFormat) : 4u);
				if (viewStride) {
					byteOffset = b.descriptor.firstElement * UINT64(viewStride);
					byteLen = UINT64(b.descriptor.numElements) * UINT64(viewStride);
				}
			}
			const DXGI_FORMAT baseFmt = (structureStride > 0 || viewFormat == DXGI_FORMAT_R32_TYPELESS) ?
				DXGI_FORMAT_UNKNOWN : viewFormat;
			DXGI_FORMAT clearFmt = DXGI_FORMAT_UNKNOWN;
			if (IsFloatClearableUavFormat(baseFmt)) {
				clearFmt = baseFmt;
				asFloat = true;
			} else {
				clearFmt = UintClearFormat(baseFmt);
				if (clearFmt == DXGI_FORMAT_UNKNOWN)
					clearFmt = DXGI_FORMAT_R32_UINT;
				asFloat = false;
			}
			const UINT elemBytes = DX12PsoInputLayoutUtils::FormatSize(clearFmt);
			if (!elemBytes || byteOffset >= desc.Width)
				continue;
			const UINT64 remaining = desc.Width - byteOffset;
			const UINT64 len = byteLen ? (std::min)(remaining, byteLen) : remaining;
			if (byteOffset % elemBytes != 0 || len < elemBytes || len % elemBytes != 0 ||
				len / elemBytes > UINT_MAX)
				continue;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			uavDesc.Format = clearFmt;
			uavDesc.Buffer.FirstElement = byteOffset / elemBytes;
			uavDesc.Buffer.NumElements = static_cast<UINT>(len / elemBytes);
		} else {
			const DXGI_FORMAT rawFmt = viewFormat != DXGI_FORMAT_UNKNOWN ? viewFormat : desc.Format;
			const DXGI_FORMAT uavFmt = UavClearFormatForTexture(rawFmt, false);
			asFloat = IsFloatClearableUavFormat(uavFmt);
			if (!BuildTextureUavDesc(desc, uavFmt, uavDesc))
				continue;
		}

		if (!DX12FrameAnalysisState::TryMarkClearRtSeen(rawRes))
			continue;
		zeroValues.useInteger = !asFloat;
		ExecuteUavClearOnResource(device.Get(), list, state, session, rawRes, uavDesc,
			uavState, uavState, zeroValues, asFloat);
	}
}

static bool RecordBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const std::wstring &destination, const DX12ComputeBufferSnapshot &input, UINT64 inputOffset,
	D3D12_RESOURCE_STATES inputState, ComputeBufferLayout layout, DX12CustomComputeSession &session,
	bool publish = false, Bunny::ResourceCopyAdmission *admission = nullptr, UINT64 destinationBytes = 0,
	bool copyDesc = false)
{
	if (!input.resource || !input.byteWidth)
		return false;
	const auto properties = DX12MatchFormatSnapshot();
	const auto sourceDesc = input.resource->GetDesc();
	if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || inputOffset > sourceDesc.Width ||
		input.byteWidth > sourceDesc.Width - inputOffset)
		return false;

	const UINT64 allocationBytes = destinationBytes ? destinationBytes : input.byteWidth;
	if (admission && !admission->Enter())
		return false;
	const auto key = SnapshotKey(destination);
	UINT structureStride = input.structureStride;
	layout = DeclaredLayout(destination, layout, &structureStride);
	if (!layout.stride || (!destinationBytes && allocationBytes % layout.stride) ||
		(destinationBytes && structureStride && (structureStride % 4 || allocationBytes % structureStride ||
			structureStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)))
		return false;
	auto *recording = publish ? RecordingSnapshots(list, true) : nullptr;
	if (publish && !recording)
		return false;
	if (const auto *previous = FindBufferSnapshot(recording, key, nullptr))
		session.snapshots.try_emplace(key, *previous);
	const auto existing = session.snapshots.find(key);
	DX12ComputeBufferSnapshot copy;
	const bool reuseFromSession = !copyDesc && existing != session.snapshots.end() &&
		existing->second.ownsCopy && !existing->second.writableRegionRef &&
		existing->second.resource != input.resource &&
		existing->second.byteWidth == allocationBytes;
	bool pooledHit = false;
	D3D12_RESOURCE_STATES previousState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (reuseFromSession) {
		copy = existing->second;
		previousState = copy.readState;
	} else if (!copyDesc && persistentCopyBuffers.Acquire(device, list, key, allocationBytes, false,
			input.resource.Get(), copy.resource)) {
		pooledHit = true;
		previousState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	} else {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = allocationBytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (copyDesc) {
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			if (const auto cfgIt = gModResources.find(destination); cfgIt != gModResources.end()) {
				const auto &cfg = cfgIt->second;
				if (cfg.bufferUavBinding.value_or(false) ||
					(cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)))
					desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			}
			ReleaseSRWLockShared(&gModLock);
		}
		const auto initState = copyDesc ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			initState, nullptr, IID_PPV_ARGS(&copy.resource))))
			return false;
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
			copy.writableRegionRef = true;
		if (!copyDesc)
			persistentCopyBuffers.Register(device, list, key, allocationBytes, false, false, copy.resource.Get());
	}
	copy.byteWidth = allocationBytes;
	copy.stride = layout.stride;
	copy.format = layout.format;
	copy.structureStride = structureStride;
	copy.sourceStride = input.sourceStride ? input.sourceStride : input.stride;
	copy.matchFormat = input.matchFormat.value_or(UINT32_MAX);
	copy.ownsCopy = true;
	copy.readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (!copyDesc) {
		auto *from = DX12WrapperRuntimeUtils::UnwrapResource(input.resource.Get());
		auto *to = DX12WrapperRuntimeUtils::UnwrapResource(copy.resource.Get());
		auto *recTrack = recording ? recording : RecordingSnapshots(list, true);
		bool needsPreCopyBarrier = reuseFromSession || pooledHit;
		if (recTrack) {
			const auto stateIt = recTrack->copyBufferStates.find(to);
			if (stateIt != recTrack->copyBufferStates.end()) {
				needsPreCopyBarrier = true;
				previousState = stateIt->second;
			}
		}

		DX12InternalReplayScope internalReplay;
		const bool transitionSource = !(inputState & D3D12_RESOURCE_STATE_COPY_SOURCE);
		if (transitionSource) {
			const auto barrier = Transition(from, inputState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &barrier);
		}
		constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		if (needsPreCopyBarrier && previousState != D3D12_RESOURCE_STATE_COPY_DEST) {
			const auto barrier = Transition(to, previousState, D3D12_RESOURCE_STATE_COPY_DEST);
			list->ResourceBarrier(1, &barrier);
		}
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::CopyBuffer, list, to, from, 0, inputOffset, input.byteWidth);
		list->CopyBufferRegion(to, 0, from, inputOffset, input.byteWidth);
		if (DX12GetDataCacheBindFlags() != DX12DataCacheBindFlags::None)
			DX12CopyBufferContentRange(to, 0, from, inputOffset, input.byteWidth);
		std::array barriers{
			Transition(to, D3D12_RESOURCE_STATE_COPY_DEST, read),
			Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, inputState)
		};
		list->ResourceBarrier(transitionSource ? 2 : 1, barriers.data());
		if (recTrack)
			recTrack->copyBufferStates[to] = read;
		Retain(list, session, input.resource.Get());
	}
	DX12BumpResourceContentGeneration(copy.resource.Get());
	Retain(list, session, copy.resource.Get());
	if (recording) {
		recording->buffers.insert_or_assign(key, copy);
		if (persistentCopySnapshots.count.load(std::memory_order_acquire) != 0) {
			std::unique_lock lock(persistentCopySnapshots.mutex);
			persistentCopySnapshots.named.erase(key);
			persistentCopySnapshots.count.store(persistentCopySnapshots.named.size(), std::memory_order_release);
		}
	} else {
		const void *clId = PreSkinCommandListIdentity(list);
		PersistentCopySnapshotEntry entry;
		entry.device = DX12Wrapper::Unwrap(device);
		entry.reloadGeneration = DX12ModGetReloadGenerationFast();
		entry.view = copy;
		entry.submitted = copyDesc;
		entry.dirtyOnList = copyDesc ? nullptr : clId;
		std::unique_lock lock(persistentCopySnapshots.mutex);
		persistentCopySnapshots.named.insert_or_assign(key, std::move(entry));
		persistentCopySnapshots.count.store(persistentCopySnapshots.named.size(), std::memory_order_release);
		if (!copyDesc && clId) {
			auto &pendingKeys = persistentCopySnapshots.pendingByList[clId];
			if (std::find(pendingKeys.begin(), pendingKeys.end(), key) == pendingKeys.end())
				pendingKeys.push_back(key);
			persistentCopySnapshots.pendingListCount.store(
				persistentCopySnapshots.pendingByList.size(), std::memory_order_release);
		}
	}
	session.snapshots.insert_or_assign(key, std::move(copy));
	if (properties)
		properties->SetMatchFormat(destination, input.matchFormat.value_or(UINT32_MAX));
	gResourceAliases.Remove(destination);
	return true;
}

static DX12StoreCbv::Recording &StoreRecording(DX12SimulateContext &state)
{
	const auto generation = DX12ModGetReloadGenerationFast();
	auto &record = state.storeCbv;
	if (!record || record->generation != generation) {
		record = std::make_shared<DX12StoreCbv::Recording>();
		record->generation = generation;
	}
	return *record;
}

void DX12StoreCbv::ObserveHeap(DX12SimulateContext &state, ID3D12DescriptorHeap *heap)
{
	if (!state.recordingClosed)
		StoreRecording(state).heap = heap;
}

void DX12StoreCbv::Observe(DX12SimulateContext &state, bool graphics, UINT rootIndex, UINT64 identity)
{
	if (state.recordingClosed || rootIndex >= MaxRootParameters)
		return;
	auto &record = StoreRecording(state);
	(graphics ? record.graphics : record.compute)[rootIndex] = identity;
}

static ComPtr<ID3D12Resource> BoundStoreBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, UINT64 generation, UINT64 &bytes, bool &isUpload, D3D12_RESOURCE_STATES &stateOut)
{
	isUpload = false;
	stateOut = D3D12_RESOURCE_STATE_COMMON;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || state->recordingClosed || !state->storeCbv || state->storeCbv->generation != generation)
		return {};
	const bool graphics = target.stage != Bunny::CommandListShaderStage::Compute;
	const auto [visibility, denyAccess] = DX12ShaderStageAccess(target.stage);
	const auto &observed = graphics ? state->storeCbv->graphics : state->storeCbv->compute;
	DX12RootSignatureSummary root;
	if (!DX12GetRootSignatureSummary(graphics ? state->graphicsRootSignature : state->computeRootSignature, &root) || !root.parsed ||
		(root.flags & denyAccess))
		return {};
	UINT64 address = 0, identity = 0;
	UINT required = 1;
	for (const auto &parameter : root.parameters) {
		const auto index = parameter.rootParameterIndex;
		if (index >= observed.size() || !observed[index] ||
			(parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && parameter.shaderVisibility != visibility))
			continue;
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && parameter.shaderRegister == target.slot && !parameter.registerSpace) {
			const auto &binding = graphics ? state->graphicsRootDescriptors[index] : state->computeRootDescriptors[index];
			if (identity || observed[index] == DX12StoreCbv::Table || !binding.valid || binding.type != D3D12_ROOT_PARAMETER_TYPE_CBV)
				return {};
			address = binding.address;
			identity = observed[index];
			continue;
		}
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || observed[index] != DX12StoreCbv::Table)
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.registerSpace || target.slot < range.baseShaderRegister ||
				target.slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			DescriptorRecord descriptor;
			if (identity || !state->storeCbv->heap || state->storeCbv->heap.Get() != state->cbvSrvUavHeap ||
				!DX12BoundTableSource(device, *state, range, target.slot, cpu, graphics) ||
				!DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(cpu.ptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, &descriptor) ||
				descriptor.kindId != DescriptorKind::CBV_ID || !descriptor.viewResourceGeneration ||
				!DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(descriptor.cbv))
				return {};
			address = descriptor.cbv.BufferLocation;
			required = descriptor.cbv.SizeInBytes;
			identity = descriptor.viewResourceGeneration;
		}
	}
	if (!identity || !address || address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
		return {};
	// DX11 Store indexes the underlying allocation from byte zero, even when a
	// CBV begins later or covers only part of the resource.
	return DX12StoreCbv::AcquireBuffer(address, required, identity, bytes, isUpload, stateOut);
}

static bool FailedBufferWithoutAllocation(const std::wstring &name, UINT64 generation)
{
	AcquireSRWLockShared(&gModLock);
	const auto loaded = gLoadedResources.find(name);
	const bool empty = generation == gReloadGeneration && loaded != gLoadedResources.end() && loaded->second.failed &&
		!loaded->second.resource && !loaded->second.uavResource && !loaded->second.srvResource && !loaded->second.primaryTextureView;
	ReleaseSRWLockShared(&gModLock);
	return empty;
}

static DX12ComputeBufferSnapshot ResolveNamedReadOnlyUploadLocked(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const DX12ComputeResourceRef &reference,
	std::shared_ptr<const DX12TextureView> *texture = nullptr, bool requireReadOnlyDeclaration = false, bool *nullSource = nullptr)
{
	if (nullSource)
		*nullSource = false;
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto name = SnapshotKey(reference.name);
	if (const auto *copy = FindBufferSnapshot(RecordingSnapshots(list, false), name, session)) {
		if (nullSource)
			*nullSource = !copy->resource;
		return {};
	}
	if (session && (session->writtenBuffers.contains(name) || session->writtenTextures.contains(name)))
		return {};

	// A GPU-owned working resource supersedes its initialization upload. Only
	// pin authoritative immutable bytes, never wait for this recording to execute.
	std::shared_ptr<const DX12TextureView> view;
	if (texture || nullSource) {
		// Recording/session overrides were checked above. A file view can also
		// be the pinned value of a reference whose source name has since changed.
		const auto result = DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, reference.name, view);
		if (nullSource) {
			*nullSource = result == DX12NamedTextureResult::MissingFile || (result == DX12NamedTextureResult::Resolved && !view);
			if (result != DX12NamedTextureResult::OtherResource)
				return {}; // A live texture cannot provide an IA buffer view.
		}
		if (result != DX12NamedTextureResult::OtherResource &&
			(result != DX12NamedTextureResult::Resolved || !view || !view->resource))
			return {};
	}
	if (!view && !EnsureLoadedResourceForCommandList(device, reference.name)) {
		if (nullSource)
			*nullSource = FailedBufferWithoutAllocation(reference.name, generation);
		return {};
	}
	DX12ComputeBufferSnapshot upload;
	AcquireSRWLockShared(&gModLock);
	const auto config = gModResources.find(reference.name);
	const auto loaded = gLoadedResources.find(reference.name);
	if (generation == gReloadGeneration && config != gModResources.end() && !config->second.recordingComputeResource &&
		(!requireReadOnlyDeclaration || !MigotoIniCommandListUtils::StartsWithI(config->second.type, L"RW")) &&
		loaded != gLoadedResources.end() && !loaded->second.uavResource) {
		if (texture && view && view == loaded->second.primaryTextureView)
			*texture = std::move(view);
		else if (!view && !loaded->second.primaryTextureView) {
			upload = {loaded->second.resource, loaded->second.byteWidth, loaded->second.stride, loaded->second.format};
			upload.structureStride = loaded->second.structureStride;
			upload.immutableUpload = true;
			upload.immutableCpuBytes = loaded->second.immutableCpuBytes;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	ComPtr<ID3D12Device> owner;
	if (!upload.resource || !upload.byteWidth || upload.resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		FAILED(upload.resource->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return {};
	return upload;
}

std::optional<DX12ComputeBufferSnapshot> DX12CaptureGameIaBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action)
{
	if (!_wcsicmp(action.resource.c_str(), L"null"))
		return DX12ComputeBufferSnapshot{};
	std::lock_guard bindings(gDX12ComputeBindingMutex);
	const auto reference = DX12ComputeResourceRef::Capture(action.resource);
	if (!_wcsicmp(reference.name.c_str(), L"null"))
		return DX12ComputeBufferSnapshot{};
	const bool vertex = action.kind == Bunny::CommandListActionKind::SetVertexBuffer;
	bool nullSource = false;
	auto buffer = ResolveNamedReadOnlyUploadLocked(device, list, session, generation, reference, nullptr, vertex,
		action.preserveIaOnNull ? &nullSource : nullptr);
	if (nullSource)
		return DX12ComputeBufferSnapshot{};
	if (!buffer.resource || buffer.byteWidth > UINT_MAX)
		return std::nullopt;
	if (vertex) {
		buffer.stride = migoto::BufferBindingStride(buffer.stride, buffer.format, static_cast<UINT>(buffer.byteWidth));
		if (!buffer.stride || buffer.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
			return std::nullopt;
	} else {
		const UINT indexBytes = buffer.format == DXGI_FORMAT_R16_UINT ? 2 : buffer.format == DXGI_FORMAT_R32_UINT ? 4 : 0;
		if (!indexBytes || buffer.byteWidth % indexBytes)
			return std::nullopt;
	}
	return buffer;
}

static const char *TexturePixelDumpSkipReason(const DX12TextureView &view, const D3D12_RESOURCE_DESC &desc)
{
	if ((desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
		desc.SampleDesc.Count != 1)
		return "unsupported_texture_dimension";
	DX12CapturedTextureRange range;
	if (!range.Set(desc, view.desc, view.gameAllocation) || range.firstSubresource ||
		range.mipCount != desc.MipLevels || range.sliceCount != desc.DepthOrArraySize || view.desc.Format != desc.Format)
		return "partial_or_reinterpreted_view";
	if ((!view.fileUpload && !view.isFileTexture) || view.gameAllocation || desc.Flags != D3D12_RESOURCE_FLAG_NONE)
		return "no_immutable_texture_upload";
	return nullptr;
}

static DX12ComputeBufferSnapshot WrittenBufferForDump(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const DX12ComputeResourceRef &reference, D3D12_RESOURCE_STATES &resourceState)
{
	if (!session || session->writtenBuffers.empty() || generation != DX12ModGetReloadGenerationFast())
		return {};
	const auto key = SnapshotKey(reference.name);
	const auto written = session->writtenBuffers.find(key);
	if (written == session->writtenBuffers.end())
		return {};
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *copies = RecordingSnapshots(list, false);
	if (FindBufferSnapshot(copies, key, session) ||
		(reference.view != reference.name && FindBufferSnapshot(copies, SnapshotKey(reference.view), session)))
		return {};
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->recordingComputeResources)
		return {};
	// A session can only describe the allocation published by this recording and configuration.
	const auto &buffers = state->recordingComputeResources->buffers;
	const auto allocation = buffers.find({generation, key});
	if (allocation == buffers.end() || allocation->second != written->second)
		return {};
	const auto &view = written->second->view;
	ComPtr<ID3D12Device> owner;
	if (!view.resource || FAILED(view.resource->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return {};
	resourceState = written->second->state;
	return view;
}

static bool IsUploadHeap(D3D12_HEAP_TYPE type);

static bool EvaluateDumpRegionExpr(MigotoCommandVmUtils::State &vm, const std::wstring &iniNamespace,
	const Bunny::NamedResourceDump &dump, migoto::BufferRegion &outRegion)
{
	auto context = vm.Context(iniNamespace);
	context.requireDeclaredVariables = true;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	Parser start(dump.regionOffsetExpr, context, Parser::Mode::Validated);
	Parser length(dump.regionSizeExpr, context, Parser::Mode::Validated);
	const double offsetBytes = start.Parse();
	const double lengthBytes = length.Parse();
	if (!start.ok || !length.ok)
		return false;
	const auto region = migoto::ReadBufferRegion(offsetBytes, lengthBytes);
	if (!region || !region->length)
		return false;
	outRegion = *region;
	return true;
}

static bool ResourceBelongsToDevice(ID3D12Device *device, ID3D12Resource *resource)
{
	if (!device || !resource)
		return false;
	ComPtr<ID3D12Device> owner;
	return SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&owner))) &&
		DX12Wrapper::Unwrap(owner.Get()) == DX12Wrapper::Unwrap(device);
}

static void DumpResolvedBufferTarget(ID3D12Device *device, ID3D12GraphicsCommandList *rawList,
	const wchar_t *directory, UINT64 number, UINT64 captureId, UINT64 generation,
	const std::wstring &label, unsigned formats, ID3D12Resource *resource,
	UINT64 baseOffset, UINT64 byteWidth, UINT stride, bool isUpload, D3D12_RESOURCE_STATES state,
	const migoto::BufferRegion *region, const std::vector<unsigned char> *immutableCpuBytes = nullptr,
	std::optional<UINT> descriptionStride = std::nullopt)
{
	if (!ResourceBelongsToDevice(device, resource)) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "resource_not_found", captureId);
		return;
	}
	D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || baseOffset >= desc.Width) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "resource_not_found", captureId);
		return;
	}
	const UINT64 avail = (std::min)(byteWidth, desc.Width - baseOffset);
	UINT64 dumpOffset = baseOffset;
	UINT64 dumpBytes = avail;
	if (region) {
		if (region->offset >= avail) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "region_out_of_bounds", captureId);
			return;
		}
		dumpOffset = baseOffset + region->offset;
		dumpBytes = (std::min)(UINT64{region->length}, avail - region->offset);
	}
	if (!dumpBytes || dumpBytes > SIZE_MAX) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "empty_buffer", captureId);
		return;
	}
	if (formats & DX12AnalysisOptions::Description) {
		D3D12_RESOURCE_DESC described = desc;
		if (region)
			described.Width = dumpBytes;
		const UINT descStride = descriptionStride.value_or(stride);
		if (!DX12FrameAnalysis::WriteCommandDescription(directory, number, label, described, descStride, captureId, generation))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "description_write_failed", captureId);
	}
	if (!(formats & DX12AnalysisOptions::BothFormats))
		return;
	if (immutableCpuBytes && dumpOffset <= immutableCpuBytes->size() &&
		dumpBytes <= immutableCpuBytes->size() - static_cast<size_t>(dumpOffset)) {
		const auto *src = immutableCpuBytes->data() + static_cast<size_t>(dumpOffset);
		if (!DX12FrameAnalysis::WriteCommandBuffer(directory, number, label,
				formats, src, dumpBytes, stride, captureId, generation))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "buffer_write_failed", captureId);
		return;
	}
	if (isUpload) {
		const D3D12_RANGE readRange{ static_cast<SIZE_T>(dumpOffset), static_cast<SIZE_T>(dumpOffset + dumpBytes) };
		const D3D12_RANGE noWrite{};
		void *mapped = nullptr;
		if (FAILED(resource->Map(0, &readRange, &mapped))) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "map_failed", captureId);
			return;
		}
		const auto *src = static_cast<const uint8_t *>(mapped) + dumpOffset;
		const bool written = DX12FrameAnalysis::WriteCommandBuffer(directory, number, label,
			formats, src, dumpBytes, stride, captureId, generation);
		resource->Unmap(0, &noWrite);
		if (!written)
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "buffer_write_failed", captureId);
		return;
	}
	auto job = std::make_shared<DX12CommandBufferReadback>();
	job->label = label;
	job->generation = generation;
	job->formats = formats;
	job->stride = stride;
	job->occurrence = number;
	if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(captureId, dumpBytes, job)) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, reason, captureId);
		return;
	}
	DX12InternalReplayScope replay;
	DX12RecordCommandBufferReadback(rawList, DX12WrapperRuntimeUtils::UnwrapResource(resource),
		state, dumpOffset, dumpBytes, job);
}

static void DumpResolvedTextureTarget(ID3D12Device *device, ID3D12GraphicsCommandList *rawList,
	const wchar_t *directory, UINT64 number, UINT64 captureId, UINT64 generation,
	const std::wstring &label, unsigned formats, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES state, const std::shared_ptr<const DX12TextureView> &fileView,
	bool hasRegion)
{
	if (hasRegion) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "region_not_supported_for_texture", captureId);
		return;
	}
	if (!ResourceBelongsToDevice(device, resource)) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "resource_not_found", captureId);
		return;
	}
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (formats & DX12AnalysisOptions::Description) {
		if (!DX12FrameAnalysis::WriteCommandDescription(directory, number, label, desc, 0, captureId, generation))
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "description_write_failed", captureId);
	}
	if (!(formats & DX12AnalysisOptions::NamedTextureFormats))
		return;
	if (fileView) {
		const char *skipReason = TexturePixelDumpSkipReason(*fileView, desc);
		if (!skipReason) {
			if (!DX12FrameAnalysis::WriteCommandTexture(directory, number, label, formats, *fileView, captureId, generation))
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "texture_write_failed", captureId);
			return;
		}
		if (std::strcmp(skipReason, "unsupported_texture_dimension") == 0) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, skipReason, captureId);
			return;
		}
		if (std::strcmp(skipReason, "partial_or_reinterpreted_view") == 0) {
			DX12CapturedTextureRange range;
			const bool fullRangeTypeless = DirectX::IsTypeless(desc.Format) &&
				range.Set(desc, fileView->desc, fileView->gameAllocation) &&
				!range.firstSubresource && range.mipCount == desc.MipLevels && range.sliceCount == desc.DepthOrArraySize;
			if (!fullRangeTypeless) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, skipReason, captureId);
				return;
			}
		}
	}
	if ((desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
		 desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
		desc.SampleDesc.Count != 1) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "unsupported_texture_dimension", captureId);
		return;
	}
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
	UINT rows = 0;
	UINT64 rowBytes = 0, totalBytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &totalBytes);
	if (!totalBytes || totalBytes == UINT64_MAX) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "unsupported_texture_layout", captureId);
		return;
	}
	auto job = std::make_shared<DX12CommandBufferReadback>();
	job->label = label;
	job->generation = generation;
	job->formats = formats;
	job->occurrence = number;
	job->isTexture = true;
	if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(captureId, totalBytes, job)) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, reason, captureId);
		return;
	}
	DX12InternalReplayScope replay;
	DX12RecordCommandTextureReadback(rawList, DX12WrapperRuntimeUtils::UnwrapResource(resource), state, 0, job);
}

static void DumpNamedTargetExtended(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	ID3D12GraphicsCommandList *rawList, const DX12CustomComputeSession *session, UINT64 generation,
	const std::wstring &resourceName, const std::wstring &label, unsigned formats,
	const wchar_t *directory, UINT64 number, UINT64 captureId,
	const migoto::BufferRegion *region, bool allowGpuTextureReadback)
{
	DX12ComputeBufferSnapshot buffer;
	bool gpuWritten = false;
	D3D12_RESOURCE_STATES resourceState = D3D12_RESOURCE_STATE_COMMON;
	std::shared_ptr<const DX12TextureView> texture;
	{
		std::lock_guard bindings(gDX12ComputeBindingMutex);
		const auto reference = DX12ComputeResourceRef::Capture(resourceName);
		if (formats & (DX12AnalysisOptions::Description | DX12AnalysisOptions::BothFormats)) {
			buffer = WrittenBufferForDump(device, commandList, session, generation, reference, resourceState);
			gpuWritten = buffer.resource != nullptr;
		}
		if (!gpuWritten)
			buffer = ResolveNamedReadOnlyUploadLocked(device, commandList, session, generation, reference, &texture);
		if (!gpuWritten && !buffer.resource && !texture) {
			const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(reference.name) : reference.name;
			const auto snapKey = SnapshotKey(resolved);
			const auto *recording = RecordingSnapshots(rawList, false);
			DX12ComputeBufferSnapshot frameSnap;
			if (const auto *snap = FindInputBufferSnapshot(device, recording, snapKey, session, frameSnap);
				snap && snap->resource && snap->byteWidth) {
				buffer = *snap;
				gpuWritten = !snap->immutableUpload;
				resourceState = snap->readState;
			} else if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolved)) {
				if (loaded->uavResource && loaded->uavByteWidth) {
					buffer.resource = loaded->uavResource;
					buffer.byteWidth = loaded->uavByteWidth;
					buffer.stride = loaded->stride;
					buffer.format = loaded->format;
					gpuWritten = true;
					resourceState = loaded->uavState;
				} else if (loaded->soBuffer && loaded->soByteWidth) {
					buffer.resource = loaded->soBuffer;
					buffer.byteWidth = loaded->soByteWidth;
					buffer.stride = loaded->stride;
					buffer.format = loaded->format;
					gpuWritten = true;
					resourceState = D3D12_RESOURCE_STATE_STREAM_OUT;
				} else if (loaded->primaryTextureView && loaded->primaryTextureView->resource) {
					texture = loaded->primaryTextureView;
				} else if (loaded->drawSrvTextureResource) {
					const auto texDesc = loaded->drawSrvTextureResource->GetDesc();
					texture = std::make_shared<DX12TextureView>(
						device, loaded->drawSrvTextureResource, DX12DefaultTextureSrv(texDesc), nullptr, 0);
				}
			}
		}
	}
	if (texture && texture->resource) {
		if (!allowGpuTextureReadback) {
			const auto desc = texture->resource->GetDesc();
			if (region) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "region_not_supported_for_texture", captureId);
				return;
			}
			const char *pixelSkip = TexturePixelDumpSkipReason(*texture, desc);
			if (pixelSkip) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, pixelSkip, captureId);
				return;
			}
		}
		D3D12_RESOURCE_STATES texState = DX12ModTextureReadState;
		bool texStateKnown = (texture->gameAllocation == 0);
		if (const auto *state = DX12CommandListRuntime::GetStatePtrFast(rawList)) {
			D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
			const UINT64 alloc = DX12TrackedResourceGeneration(texture->resource.Get(), dim);
			D3D12_RESOURCE_STATES tracked{};
			if (alloc && state->capturedTextureStates.Find(alloc, 0, tracked)) {
				texState = tracked;
				texStateKnown = true;
			}
		}
		if (!texStateKnown) {
			D3D12_RESOURCE_STATES liveState{};
			bool liveKnown = false;
			ID3D12Resource *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(texture->resource.Get());
			if (DX12GetTextureSubresource0State(rawRes, &liveState)) {
				texState = liveState;
				texStateKnown = true;
			} else if (DX12GetResourceCurrentState(rawRes, &liveState, &liveKnown, nullptr) && liveKnown) {
				texState = liveState;
				texStateKnown = true;
			}
		}
		if (!texStateKnown) {
			const auto desc = texture->resource->GetDesc();
			if (formats & DX12AnalysisOptions::Description) {
				if (!DX12FrameAnalysis::WriteCommandDescription(directory, number, label, desc, 0, captureId, generation))
					DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "description_write_failed", captureId);
			}
			if (formats & DX12AnalysisOptions::NamedTextureFormats) {
				const char *skipReason = TexturePixelDumpSkipReason(*texture, desc);
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label,
					skipReason ? skipReason : "no_immutable_texture_upload", captureId);
			}
			return;
		}
		DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
			label, formats, texture->resource.Get(), texState, texture, region != nullptr);
		return;
	}
	if (!buffer.resource) {
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "no_immutable_upload", captureId);
		return;
	}
	const bool cpuReadableUpload = !gpuWritten && !buffer.immutableCpuBytes && DX12CanReadImmutableBufferBytes(buffer);
	if (!gpuWritten && !buffer.immutableCpuBytes && !cpuReadableUpload)
		resourceState = D3D12_RESOURCE_STATE_GENERIC_READ;
	DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
		label, formats, buffer.resource.Get(), buffer.resourceOffset, buffer.byteWidth,
		buffer.stride, cpuReadableUpload, resourceState, region, buffer.immutableCpuBytes.get(),
		gpuWritten ? buffer.structureStride : buffer.stride);
}

static bool EvaluateSlotIndexExpr(MigotoCommandVmUtils::State &vm, const std::wstring &iniNamespace,
	const std::wstring &expr, uint32_t &outSlot)
{
	auto context = vm.Context(iniNamespace);
	context.requireDeclaredVariables = true;
	using Parser = MigotoCommandVmUtils::ExpressionParser;
	Parser parser(expr, context, Parser::Mode::Validated);
	const double val = parser.Parse();
	if (!parser.ok || !std::isfinite(val) || val < 0.0 || val > 65535.0)
		return false;
	outSlot = static_cast<uint32_t>(val);
	return true;
}

static D3D12_RESOURCE_STATES ResolveLiveBoundResourceState(
	ID3D12GraphicsCommandList *rawList, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES hintedState, bool hasHint,
	D3D12_RESOURCE_STATES requiredMask, D3D12_RESOURCE_STATES fallbackState)
{
	if (rawList && resource) {
		if (const auto *state = DX12CommandListRuntime::GetStatePtrFast(rawList)) {
			D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
			const UINT64 alloc = DX12TrackedResourceGeneration(resource, dim);
			D3D12_RESOURCE_STATES tracked{};
			if (alloc && state->capturedTextureStates.Find(alloc, 0, tracked) &&
				(tracked & requiredMask) != 0)
				return tracked;
			if (alloc) {
				if (const auto *bit = state->computeBufferStates.Find(DX12WrapperRuntimeUtils::UnwrapResource(resource));
					bit && bit->resourceGeneration == alloc &&
					(bit->state & requiredMask) != 0)
					return bit->state;
			}
		}
		D3D12_RESOURCE_STATES liveState{};
		bool stateKnown = false;
		DX12GetResourceCurrentState(DX12WrapperRuntimeUtils::UnwrapResource(resource), &liveState, &stateKnown, nullptr);
		if (stateKnown && (liveState & requiredMask) != 0)
			return liveState;
	}
	if (hasHint && (hintedState & requiredMask) != 0)
		return hintedState;
	return fallbackState;
}

static void DumpSinglePipelineSlot(ID3D12Device *device, ID3D12GraphicsCommandList *rawList,
	UINT64 generation, const Bunny::CommandListTarget &resolved, const std::wstring &label,
	unsigned formats, const migoto::BufferRegion *region, bool hasRegion)
{
	wchar_t directory[MAX_PATH];
	UINT64 number = 0, captureId = 0;
	if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
		return;

	if (resolved.kind == Bunny::CommandListTargetKind::IniParams) {
		const auto params = SnapshotDx12ElementIniParams();
		const UINT64 totalBytes = static_cast<UINT64>(params.size()) * sizeof(float);
		UINT64 relOffset = 0;
		UINT64 sliceBytes = totalBytes;
		if (region) {
			if (region->offset >= totalBytes) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "region_out_of_bounds", captureId);
				return;
			}
			relOffset = region->offset;
			sliceBytes = (std::min)(UINT64{region->length}, totalBytes - relOffset);
		}
		if (!sliceBytes) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "empty_buffer", captureId);
			return;
		}
		if (formats & DX12AnalysisOptions::Description) {
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = sliceBytes;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			DX12FrameAnalysis::WriteCommandDescription(directory, number, label, desc, 16, captureId, generation);
		}
		if (formats & DX12AnalysisOptions::BothFormats) {
			const auto *bytes = reinterpret_cast<const uint8_t *>(params.data()) + relOffset;
			if (!DX12FrameAnalysis::WriteCommandBuffer(directory, number, label, formats, bytes, sliceBytes, 16, captureId, generation))
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "buffer_write_failed", captureId);
		}
		return;
	}

	if (resolved.kind == Bunny::CommandListTargetKind::VertexBuffer ||
		resolved.kind == Bunny::CommandListTargetKind::IndexBuffer ||
		resolved.kind == Bunny::CommandListTargetKind::StreamOutput) {
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(rawList);
		UINT64 gpuVa = 0;
		UINT64 viewBytes = 0;
		UINT stride = 0;
		D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		if (runtime) {
			if (resolved.kind == Bunny::CommandListTargetKind::VertexBuffer &&
				resolved.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
				runtime->ia.hasVertexBuffer[resolved.slot]) {
				gpuVa = runtime->ia.vertexBuffers[resolved.slot].BufferLocation;
				viewBytes = runtime->ia.vertexBuffers[resolved.slot].SizeInBytes;
				stride = runtime->ia.vertexBuffers[resolved.slot].StrideInBytes;
				fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			} else if (resolved.kind == Bunny::CommandListTargetKind::IndexBuffer && runtime->ia.hasIndexBuffer) {
				gpuVa = runtime->ia.indexBuffer.BufferLocation;
				viewBytes = runtime->ia.indexBuffer.SizeInBytes;
				stride = runtime->ia.indexBuffer.Format == DXGI_FORMAT_R32_UINT ? 4u : 2u;
				fallbackState = D3D12_RESOURCE_STATE_INDEX_BUFFER;
			} else if (resolved.kind == Bunny::CommandListTargetKind::StreamOutput &&
				resolved.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
				gpuVa = runtime->streamOutputViews[resolved.slot].BufferLocation;
				viewBytes = runtime->streamOutputViews[resolved.slot].SizeInBytes;
				fallbackState = D3D12_RESOURCE_STATE_STREAM_OUT;
			}
		}
		DX12BufferResourceSummary summary;
		if (!gpuVa || !DX12ResolveTrackedBufferResourceByGpuVa(gpuVa,
				viewBytes ? static_cast<UINT>((std::min)(viewBytes, UINT64{UINT_MAX})) : 1u, &summary) ||
			!summary.resource) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
			return;
		}
		const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : summary.resource->GetDesc().Width;
		const UINT64 avail = summary.resourceOffset < totalW ? totalW - summary.resourceOffset : 0;
		const UINT64 bytes = viewBytes ? (std::min)(avail, viewBytes) : avail;
		const D3D12_RESOURCE_STATES srcState = ResolveLiveBoundResourceState(
			rawList, summary.resource, static_cast<D3D12_RESOURCE_STATES>(summary.currentState),
			summary.hasCurrentState, fallbackState, fallbackState);
		const bool isUpload = summary.hasResourceHeapType &&
			IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
		DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
			label, formats, summary.resource, summary.resourceOffset, bytes, stride, isUpload, srcState, region);
		return;
	}

	if (resolved.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
		const bool isCompute = resolved.stage == Bunny::CommandListShaderStage::Compute;
		const auto [vis, deny] = isCompute ?
			std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
			DX12ShaderStageAccess(resolved.stage);
		ComPtr<ID3D12Resource> srcBuffer;
		UINT64 baseOffset = 0, bytes = 0;
		D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		bool isUpload = false;
		std::vector<DX12CurrentShaderResourceBinding> slotBindings;
		if (DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				rawList, isCompute, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, resolved.slot, 0, &slotBindings, deny)) {
			for (const auto &b : slotBindings) {
				if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != vis)
					continue;
				if (b.rootDescriptor && b.gpuVirtualAddress) {
					DX12BufferResourceSummary summary;
					if (DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) && summary.resource) {
						srcBuffer = summary.resource;
						baseOffset = summary.resourceOffset;
						const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : srcBuffer->GetDesc().Width;
						bytes = baseOffset < totalW ? totalW - baseOffset : 0;
						srcState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) : srcState;
						isUpload = summary.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
						break;
					}
				} else if (b.hasDescriptor) {
					if (b.descriptor.resource) {
						srcBuffer = b.descriptor.resource;
						baseOffset = b.descriptor.resourceOffset;
						const UINT64 totalW = b.descriptor.hasResourceDesc ? b.descriptor.resourceDesc.Width : srcBuffer->GetDesc().Width;
						const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
						bytes = b.descriptor.cbvSize ? (std::min)(avail, UINT64{b.descriptor.cbvSize}) :
							(b.descriptor.viewSize ? (std::min)(avail, b.descriptor.viewSize) : avail);
						srcState = b.descriptor.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(b.descriptor.currentState) : srcState;
						isUpload = b.descriptor.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(b.descriptor.resourceHeapType));
						break;
					} else if (b.descriptor.gpuVirtualAddress) {
						DX12BufferResourceSummary summary;
						const UINT req = b.descriptor.cbvSize ? b.descriptor.cbvSize : 1u;
						if (DX12ResolveTrackedBufferResourceByGpuVa(b.descriptor.gpuVirtualAddress, req, &summary) && summary.resource) {
							srcBuffer = summary.resource;
							baseOffset = summary.resourceOffset;
							const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : srcBuffer->GetDesc().Width;
							const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
							bytes = b.descriptor.cbvSize ? (std::min)(avail, UINT64{b.descriptor.cbvSize}) : avail;
							srcState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) : srcState;
							isUpload = summary.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
							break;
						}
					}
				}
			}
		}
		if (!srcBuffer)
			srcBuffer = BoundStoreBuffer(device, rawList, resolved, generation, bytes, isUpload, srcState);
		if (!srcBuffer) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
			return;
		}
		srcState = ResolveLiveBoundResourceState(
			rawList, srcBuffer.Get(), srcState, true,
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
			label, formats, srcBuffer.Get(), baseOffset, bytes, 16, isUpload, srcState, region);
		return;
	}

	if (resolved.kind == Bunny::CommandListTargetKind::ShaderResource ||
		resolved.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		const bool isCompute = resolved.stage == Bunny::CommandListShaderStage::Compute;
		const bool isUav = resolved.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
		const auto rangeType = isUav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		const auto [vis, deny] = isCompute ?
			std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
			DX12ShaderStageAccess(resolved.stage);
		const D3D12_RESOURCE_STATES fallbackState = isUav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
			(isCompute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE :
			(resolved.stage == Bunny::CommandListShaderStage::Pixel ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE :
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
		std::vector<DX12CurrentShaderResourceBinding> slotBindings;
		if (DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
				rawList, isCompute, rangeType, resolved.slot, 0, &slotBindings, deny)) {
			for (const auto &b : slotBindings) {
				if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != vis)
					continue;
				if (b.rootDescriptor && b.gpuVirtualAddress) {
					DX12BufferResourceSummary summary;
					if (DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) && summary.resource) {
						const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : summary.resource->GetDesc().Width;
						const UINT64 bytes = summary.resourceOffset < totalW ? totalW - summary.resourceOffset : 0;
						const D3D12_RESOURCE_STATES srcState = ResolveLiveBoundResourceState(
							rawList, summary.resource, static_cast<D3D12_RESOURCE_STATES>(summary.currentState),
							summary.hasCurrentState, fallbackState, fallbackState);
						const bool isUpload = summary.hasResourceHeapType &&
							IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
						DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
							label, formats, summary.resource, summary.resourceOffset, bytes, 0, isUpload, srcState, region);
						return;
					}
				} else if (b.hasDescriptor && b.descriptor.resource) {
					const auto d = b.descriptor.resource->GetDesc();
					const D3D12_RESOURCE_STATES srcState = ResolveLiveBoundResourceState(
						rawList, b.descriptor.resource, static_cast<D3D12_RESOURCE_STATES>(b.descriptor.currentState),
						b.descriptor.hasCurrentState, fallbackState, fallbackState);
					if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
						UINT stride = b.descriptor.structureByteStride;
						if (!stride && b.descriptor.viewFormat)
							stride = DX12PsoInputLayoutUtils::FormatSize(static_cast<DXGI_FORMAT>(b.descriptor.viewFormat));
						if (!stride) stride = 4u;
						const UINT64 baseOffset = b.descriptor.firstElement * UINT64(stride);
						const UINT64 avail = baseOffset < d.Width ? d.Width - baseOffset : 0;
						const UINT64 bytes = b.descriptor.numElements ?
							(std::min)(avail, UINT64(b.descriptor.numElements) * UINT64(stride)) : avail;
						const bool isUpload = b.descriptor.hasResourceHeapType &&
							IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(b.descriptor.resourceHeapType));
						DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
							label, formats, b.descriptor.resource, baseOffset, bytes, stride, isUpload, srcState, region);
						return;
					}
					DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
						label, formats, b.descriptor.resource, srcState, nullptr, hasRegion);
					return;
				}
			}
		}
		DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
		return;
	}

	if (resolved.kind == Bunny::CommandListTargetKind::RenderTarget ||
		resolved.kind == Bunny::CommandListTargetKind::DepthStencil) {
		const auto *state = DX12CommandListRuntime::GetStatePtrFast(rawList);
		const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
		const bool isDepth = resolved.kind == Bunny::CommandListTargetKind::DepthStencil;
		const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(resolved.slot);
		if (!meta || idx >= meta->size() || !(*meta)[idx].tracked) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
			return;
		}
		ID3D12Resource *res = (*meta)[idx].retainedResource ? (*meta)[idx].retainedResource.get() : (*meta)[idx].descriptor.resource;
		if (!res) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
			return;
		}
		D3D12_RESOURCE_STATES srcState = isDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
		if (isDepth && (*meta)[idx].descriptor.hasCurrentState) {
			const auto cur = static_cast<D3D12_RESOURCE_STATES>((*meta)[idx].descriptor.currentState);
			if (cur & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ))
				srcState = cur;
		}
		D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		const UINT64 alloc = DX12TrackedResourceGeneration(res, dim);
		D3D12_RESOURCE_STATES tracked{};
		if (alloc && state->capturedTextureStates.Find(alloc, 0, tracked))
			srcState = tracked;
		DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
			label, formats, res, srcState, nullptr, hasRegion);
		return;
	}

	if (resolved.kind == Bunny::CommandListTargetKind::BackBuffer) {
		ComPtr<ID3D12Resource> bb;
		const auto bbSelect = static_cast<DX12BackBufferSelect>(resolved.slot);
		if (!DX12RuntimeState::AcquireCurrentBackBuffer(&bb, bbSelect) || !bb) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "slot_unbound", captureId);
			return;
		}
		D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_PRESENT;
		if (const auto *state = DX12CommandListRuntime::GetStatePtrFast(rawList)) {
			D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
			const UINT64 alloc = DX12TrackedResourceGeneration(bb.Get(), dim);
			if (!alloc || !state->capturedTextureStates.Find(alloc, 0, srcState)) {
				if (const auto meta = state->callerOutputs.Metadata()) {
					for (UINT i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
						if ((*meta)[i].tracked && (*meta)[i].retainedResource.get() == bb.Get()) {
							srcState = D3D12_RESOURCE_STATE_RENDER_TARGET;
							break;
						}
					}
				}
			}
		}
		DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
			label, formats, bb.Get(), srcState, nullptr, hasRegion);
		return;
	}

	DX12FrameAnalysis::LogCommandDumpSkip(directory, number, label, "unsupported_target", captureId);
}

void DX12DumpNamedResource(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, const Bunny::CommandListAction &action,
	MigotoCommandVmUtils::State *vm, const DX12ThisTargetInfo *thisInfo)
{
	if (!device || !commandList || !action.dump || !DX12FrameAnalysisState::IsCapturing())
		return;

	const auto &dump = *action.dump;
	const unsigned formats = dump.formats;
	auto *rawList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));

	// Fast/compatibility path: plain named Resource* without ->Region preserves
	// exact existing F8 semantics (including immutable texture skip logging).
	MigotoCommandVmUtils::State fallbackVm;
	MigotoCommandVmUtils::State &activeVm = vm ? *vm : fallbackVm;

	migoto::BufferRegion regionStorage{};
	const migoto::BufferRegion *regionPtr = nullptr;
	if (dump.hasRegion) {
		if (!EvaluateDumpRegionExpr(activeVm, action.iniNamespace, dump, regionStorage)) {
			wchar_t directory[MAX_PATH];
			UINT64 number = 0, captureId = 0;
			if (DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "invalid_region", captureId);
			return;
		}
		regionPtr = &regionStorage;
	}

	if (dump.targetKind == Bunny::DumpTargetKind::NamedResource) {
		wchar_t directory[MAX_PATH];
		UINT64 number = 0, captureId = 0;
		if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
			return;
		DumpNamedTargetExtended(device, commandList, rawList, session, generation,
			action.resource, dump.label, formats, directory, number, captureId, regionPtr, true);
		return;
	}

	if (dump.targetKind == Bunny::DumpTargetKind::PoolSlot) {
		const auto &poolOp = dump.poolOperand;
		const bool isRange = !poolOp.rangeEnd.empty();
		if (isRange) {
			if (DX12IsGeneralResourcePool(poolOp, generation)) {
				std::vector<std::wstring> slotResourceNames;
				std::vector<size_t> physicalSlots;
				if (!DX12ResolveGeneralPoolRangeNames(poolOp, action.iniNamespace, activeVm, generation, false,
						slotResourceNames, nullptr, &physicalSlots) ||
					slotResourceNames.empty()) {
					wchar_t directory[MAX_PATH];
					UINT64 number = 0, captureId = 0;
					if (DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
						DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "invalid_pool_range", captureId);
					return;
				}
				for (size_t i = 0; i < slotResourceNames.size(); ++i) {
					wchar_t directory[MAX_PATH];
					UINT64 number = 0, captureId = 0;
					if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
						return;
					const size_t slotIdx = i < physicalSlots.size() ? physicalSlots[i] : i;
					const std::wstring slotLabel = Bunny::SanitizeDumpLabel(
						L"[" + dump.sectionName + L"]-" + poolOp.name + L"[" + std::to_wstring(slotIdx) + L"]");
					DumpNamedTargetExtended(device, commandList, rawList, session, generation,
						slotResourceNames[i], slotLabel, formats, directory, number, captureId, regionPtr, true);
				}
				return;
			}
			std::vector<std::shared_ptr<const DX12TextureView>> views;
			std::vector<size_t> physicalSlots;
			if (!DX12ResolveFilePoolRangeForDump(device, commandList, session, poolOp, action.iniNamespace,
					activeVm, generation, views, &physicalSlots) || views.empty()) {
				wchar_t directory[MAX_PATH];
				UINT64 number = 0, captureId = 0;
				if (DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
					DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "invalid_pool_range", captureId);
				return;
			}
			for (size_t i = 0; i < views.size(); ++i) {
				wchar_t directory[MAX_PATH];
				UINT64 number = 0, captureId = 0;
				if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
					return;
				const size_t slotIdx = i < physicalSlots.size() ? physicalSlots[i] : i;
				const std::wstring slotLabel = Bunny::SanitizeDumpLabel(
					L"[" + dump.sectionName + L"]-" + poolOp.name + L"[" + std::to_wstring(slotIdx) + L"]");
				if (!views[i] || !views[i]->resource) {
					DX12FrameAnalysis::LogCommandDumpSkip(directory, number, slotLabel, "pool_slot_not_found", captureId);
					continue;
				}
				DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
					slotLabel, formats, views[i]->resource.Get(), DX12ModTextureReadState, views[i], dump.hasRegion);
			}
			return;
		}

		// Single pool slot: evaluate key/expression via real pool SelectSlot (supports FIFO/Spatial/Ring/negative/float keys).
		wchar_t directory[MAX_PATH];
		UINT64 number = 0, captureId = 0;
		if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
			return;
		if (DX12IsGeneralResourcePool(poolOp, generation)) {
			std::wstring slotResourceName;
			if (!DX12ResolveGeneralPoolSlotName(poolOp, action.iniNamespace, activeVm, generation, false, false, slotResourceName)) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "pool_slot_not_found", captureId);
				return;
			}
			DumpNamedTargetExtended(device, commandList, rawList, session, generation,
				slotResourceName, dump.label, formats, directory, number, captureId, regionPtr, true);
			return;
		}
		std::shared_ptr<const DX12TextureView> view;
		if (!DX12ResolveFilePoolSingleForDump(device, commandList, session, poolOp, action.iniNamespace,
				activeVm, generation, view) || !view || !view->resource) {
			DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "pool_slot_not_found", captureId);
			return;
		}
		DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
			dump.label, formats, view->resource.Get(), DX12ModTextureReadState, view, dump.hasRegion);
		return;
	}

	if (dump.targetKind == Bunny::DumpTargetKind::PipelineSlot) {
		const auto &target = dump.slotTarget;
		if (target.IsRange()) {
			uint32_t startSlot = 0, endSlot = 0;
			const uint32_t maxSlots = target.MaxSlotCount();
			if (!EvaluateSlotIndexExpr(activeVm, action.iniNamespace, target.rangeStartExpression, startSlot) ||
				!EvaluateSlotIndexExpr(activeVm, action.iniNamespace, target.rangeEndExpression, endSlot) ||
				endSlot < startSlot || (maxSlots && endSlot >= maxSlots)) {
				wchar_t directory[MAX_PATH];
				UINT64 number = 0, captureId = 0;
				if (DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
					DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "invalid_slot_range", captureId);
				return;
			}
			for (uint32_t s = startSlot; s <= endSlot; ++s) {
				Bunny::CommandListTarget resolved = target;
				resolved.slot = s;
				resolved.slotExpression.clear();
				resolved.rangeStartExpression.clear();
				resolved.rangeEndExpression.clear();
				const std::wstring slotLabel = Bunny::SanitizeDumpLabel(dump.label + L"_slot" + std::to_wstring(s));
				DumpSinglePipelineSlot(device, rawList, generation, resolved, slotLabel, formats, regionPtr, dump.hasRegion);
			}
			return;
		}

		Bunny::CommandListTarget resolved = target;
		if (resolved.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(activeVm, resolved, action.iniNamespace, &dynSlot)) {
				wchar_t directory[MAX_PATH];
				UINT64 number = 0, captureId = 0;
				if (DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
					DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "invalid_dynamic_slot", captureId);
				return;
			}
			resolved.slot = dynSlot;
			resolved.slotExpression.clear();
		}
		if (resolved.kind == Bunny::CommandListTargetKind::This) {
			wchar_t directory[MAX_PATH];
			UINT64 number = 0, captureId = 0;
			if (!DX12FrameAnalysisState::ReserveCommandDump(directory, number, captureId))
				return;
			if (!thisInfo || !thisInfo->resource) {
				DX12FrameAnalysis::LogCommandDumpSkip(directory, number, dump.label, "slot_unbound", captureId);
				return;
			}
			const auto d = thisInfo->resource->GetDesc();
			D3D12_RESOURCE_STATES srcState = thisInfo->hasFallbackState ?
				thisInfo->fallbackState : D3D12_RESOURCE_STATE_COMMON;
			if (const auto *st = DX12CommandListRuntime::GetStatePtrFast(rawList)) {
				D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
				const UINT64 alloc = DX12TrackedResourceGeneration(thisInfo->resource, dim);
				if (alloc)
					st->capturedTextureStates.Find(alloc, 0, srcState);
			}
			if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				D3D12_HEAP_PROPERTIES props{};
				D3D12_HEAP_FLAGS flags{};
				const bool isUpload = SUCCEEDED(thisInfo->resource->GetHeapProperties(&props, &flags)) &&
					IsUploadHeap(props.Type);
				const UINT64 off = thisInfo->bufferOffset;
				const UINT64 bytes = thisInfo->bufferBytes ?
					(std::min)(d.Width - (std::min)(off, d.Width), thisInfo->bufferBytes) :
					(off < d.Width ? d.Width - off : 0);
				DumpResolvedBufferTarget(device, rawList, directory, number, captureId, generation,
					dump.label, formats, thisInfo->resource, off, bytes, thisInfo->structureStride,
					isUpload, srcState, regionPtr);
			} else {
				DumpResolvedTextureTarget(device, rawList, directory, number, captureId, generation,
					dump.label, formats, thisInfo->resource, srcState, nullptr, dump.hasRegion);
			}
			return;
		}
		DumpSinglePipelineSlot(device, rawList, generation, resolved, dump.label, formats, regionPtr, dump.hasRegion);
	}
}

static std::mutex gPendingUavWritesMutex;
static std::unordered_map<const void *, std::vector<ID3D12Resource *>> gPendingUavWritesByList;
static std::atomic<size_t> gPendingUavWriteListCount{0};

bool DX12HasPendingUavWrites()
{
	return gPendingUavWriteListCount.load(std::memory_order_acquire) != 0 ||
		persistentCopySnapshots.pendingListCount.load(std::memory_order_acquire) != 0;
}

void DX12ClearPendingUavWrites()
{
	{
		std::lock_guard lock(gPendingUavWritesMutex);
		gPendingUavWritesByList.clear();
		gPendingUavWriteListCount.store(0, std::memory_order_release);
	}
	ClearPersistentCopySnapshots();
}

void DX12MarkLoadedUavWritePending(ID3D12GraphicsCommandList *commandList, ID3D12Resource *uavResource)
{
	if (!commandList || !uavResource)
		return;
	const void *clId = PreSkinCommandListIdentity(commandList);
	auto *rawUav = DX12WrapperRuntimeUtils::UnwrapResource(uavResource);
	{
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		for (auto &[key, rec] : gLoadedResources) {
			if (rec.uavResource && DX12WrapperRuntimeUtils::UnwrapResource(rec.uavResource) == rawUav)
				std::atomic_ref(rec.uavDirtyOnList).store(clId, std::memory_order_release);
		}
		ReleaseSRWLockShared(&gModLock);
	}
	std::lock_guard lock(gPendingUavWritesMutex);
	auto &vec = gPendingUavWritesByList[clId];
	if (std::find(vec.begin(), vec.end(), rawUav) == vec.end())
		vec.push_back(rawUav);
	gPendingUavWriteListCount.store(gPendingUavWritesByList.size(), std::memory_order_release);
}

void DX12ForgetPendingPersistentCopySnapshotsForCommandList(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList || persistentCopySnapshots.pendingListCount.load(std::memory_order_acquire) == 0)
		return;
	const void *clId = PreSkinCommandListIdentity(commandList);
	if (!clId)
		return;
	std::unique_lock lock(persistentCopySnapshots.mutex);
	const auto it = persistentCopySnapshots.pendingByList.find(clId);
	if (it == persistentCopySnapshots.pendingByList.end())
		return;
	for (const auto &key : it->second) {
		if (auto namedIt = persistentCopySnapshots.named.find(key);
			namedIt != persistentCopySnapshots.named.end() &&
			!namedIt->second.submitted && namedIt->second.dirtyOnList == clId) {
			persistentCopySnapshots.named.erase(namedIt);
		}
	}
	persistentCopySnapshots.pendingByList.erase(it);
	persistentCopySnapshots.count.store(persistentCopySnapshots.named.size(), std::memory_order_release);
	persistentCopySnapshots.pendingListCount.store(
		persistentCopySnapshots.pendingByList.size(), std::memory_order_release);
}

void DX12NotifyLoadedUavWritesSubmitted(UINT numCommandLists, ID3D12CommandList *const *commandLists)
{
	if (!numCommandLists || !commandLists)
		return;
	if (persistentCopySnapshots.pendingListCount.load(std::memory_order_acquire) != 0) {
		std::unique_lock lock(persistentCopySnapshots.mutex);
		for (UINT i = 0; i < numCommandLists; ++i) {
			const void *clId = PreSkinCommandListIdentity(commandLists[i]);
			const auto it = persistentCopySnapshots.pendingByList.find(clId);
			if (it == persistentCopySnapshots.pendingByList.end())
				continue;
			for (const auto &key : it->second) {
				if (auto namedIt = persistentCopySnapshots.named.find(key); namedIt != persistentCopySnapshots.named.end()) {
					namedIt->second.submitted = true;
					if (namedIt->second.dirtyOnList == clId)
						namedIt->second.dirtyOnList = nullptr;
				}
			}
			persistentCopySnapshots.pendingByList.erase(it);
		}
		persistentCopySnapshots.pendingListCount.store(
			persistentCopySnapshots.pendingByList.size(), std::memory_order_release);
	}
	if (gPendingUavWriteListCount.load(std::memory_order_acquire) == 0)
		return;
	std::vector<std::pair<const void *, std::vector<ID3D12Resource *>>> completed;
	{
		std::lock_guard lock(gPendingUavWritesMutex);
		if (gPendingUavWritesByList.empty()) {
			gPendingUavWriteListCount.store(0, std::memory_order_release);
			return;
		}
		for (UINT i = 0; i < numCommandLists; ++i) {
			const void *clId = PreSkinCommandListIdentity(commandLists[i]);
			const auto it = gPendingUavWritesByList.find(clId);
			if (it != gPendingUavWritesByList.end()) {
				completed.emplace_back(clId, std::move(it->second));
				gPendingUavWritesByList.erase(it);
			}
		}
		gPendingUavWriteListCount.store(gPendingUavWritesByList.size(), std::memory_order_release);
	}
	if (completed.empty())
		return;
	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	for (auto &[key, rec] : gLoadedResources) {
		if (!rec.uavResource)
			continue;
		auto *rawUav = DX12WrapperRuntimeUtils::UnwrapResource(rec.uavResource);
		for (const auto &[clId, resources] : completed) {
			if (std::find(resources.begin(), resources.end(), rawUav) != resources.end()) {
				std::atomic_ref(rec.uavGpuSubmitted).store(1u, std::memory_order_release);
				const void *expected = clId;
				std::atomic_ref(rec.uavDirtyOnList).compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
			}
		}
	}
	ReleaseSRWLockShared(&gModLock);
}

static bool IsUploadHeap(D3D12_HEAP_TYPE type)
{
	return type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_GPU_UPLOAD;
}

static bool ResolveComputeBufferSource(ID3D12Device *device, const std::wstring &name,
	const DX12RecordingBufferSnapshots *recording, const DX12CustomComputeSession &session, DX12ComputeBufferSource &result)
{
	auto &input = result.view;
	auto &inputState = result.state;
	DX12ComputeBufferSnapshot frameSnapshot;
	if (const auto *previous = FindInputBufferSnapshot(device, recording, SnapshotKey(name), &session, frameSnapshot)) {
		input = *previous;
		inputState = input.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : input.readState;
	} else if (const auto *buffer = DX12FindWrittenComputeBuffer(&session, name)) {
		input = buffer->view;
		inputState = buffer->state;
	} else {
		const auto loaded = EnsureLoadedResourceForPreSkin(device, name);
		if (!loaded)
			return false;
		if (loaded->uavResource) {
			if (loaded->uavState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				return false;
			input = {loaded->uavResource, loaded->uavByteWidth, loaded->uavStride, loaded->uavFormat};
			inputState = loaded->uavState;
		} else {
			input = {loaded->resource, loaded->byteWidth, UploadBufferElementSize(*loaded), loaded->format};
			input.immutableUpload = true;
			input.immutableCpuBytes = loaded->immutableCpuBytes;
			D3D12_HEAP_PROPERTIES properties{};
			D3D12_HEAP_FLAGS flags{};
			if (!input.resource || FAILED(input.resource->GetHeapProperties(&properties, &flags)) ||
				(properties.Type != D3D12_HEAP_TYPE_DEFAULT && !IsUploadHeap(properties.Type)))
				return false;
			inputState = D3D12_RESOURCE_STATE_GENERIC_READ;
			result.residentUpload = (loaded->immutableCpuBytes != nullptr) || IsUploadHeap(properties.Type);
		}
		input.structureStride = loaded->structureStride;
	}
	return input.resource && input.byteWidth;
}

static bool DX12SyncReadDefaultBufferBytes(ID3D12Device *device, ID3D12Resource *resource,
	UINT64 byteOffset, UINT byteCount, D3D12_RESOURCE_STATES restingState, void *outData)
{
	if (!device || !resource || !byteCount || !outData)
		return false;
	auto *rawDevice = static_cast<ID3D12Device *>(DX12Wrapper::Unwrap(device));
	auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	if (!rawDevice || !rawRes || FAILED(rawDevice->GetDeviceRemovedReason()))
		return false;
	const auto desc = rawRes->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		byteOffset > desc.Width || byteCount > desc.Width - byteOffset)
		return false;

	D3D12_HEAP_PROPERTIES heapProps{};
	D3D12_HEAP_FLAGS heapFlags{};
	if (SUCCEEDED(rawRes->GetHeapProperties(&heapProps, &heapFlags)) &&
		(heapProps.Type == D3D12_HEAP_TYPE_UPLOAD || heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
		 heapProps.Type == D3D12_HEAP_TYPE_READBACK))
		return DX12ReadUploadBytes(rawRes, byteOffset, byteCount, outData);

	ComPtr<ID3D12CommandQueue> queue;
	queue.Attach(DX12CommandQueueState::Acquire());
	if (queue) {
		ComPtr<ID3D12Device> qDev;
		if (FAILED(queue->GetDevice(IID_PPV_ARGS(&qDev))) || DX12Wrapper::Unwrap(qDev.Get()) != rawDevice)
			queue.Reset();
	}
	if (!queue) {
		D3D12_COMMAND_QUEUE_DESC qd{};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(rawDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))))
			return false;
	}

	D3D12_HEAP_PROPERTIES rbProps{ D3D12_HEAP_TYPE_READBACK };
	rbProps.CreationNodeMask = rbProps.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC rbDesc{};
	rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rbDesc.Width = (std::max)(UINT64{256}, UINT64{byteCount});
	rbDesc.Height = 1;
	rbDesc.DepthOrArraySize = 1;
	rbDesc.MipLevels = 1;
	rbDesc.SampleDesc.Count = 1;
	rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> readback;
	ComPtr<ID3D12CommandAllocator> alloc;
	ComPtr<ID3D12GraphicsCommandList> copyList;
	ComPtr<ID3D12Fence> fence;
	if (FAILED(rawDevice->CreateCommittedResource(&rbProps, D3D12_HEAP_FLAG_NONE, &rbDesc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
		FAILED(rawDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
		FAILED(rawDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&copyList))) ||
		FAILED(rawDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
		return false;

	HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!ev)
		return false;

	// Per D3D12 implicit state decay rules, buffers in any pure read-only state
	// (subset of GENERIC_READ, including COMMON) decay to COMMON between ExecuteCommandLists
	// and implicitly promote COMMON -> COPY_SOURCE on CopyBufferRegion. Only write states
	// (UNORDERED_ACCESS, COPY_DEST, STREAM_OUT, etc.) persist and require explicit barriers.
	const bool needsBarrier = (restingState & ~D3D12_RESOURCE_STATE_GENERIC_READ) != 0;
	{
		DX12InternalReplayScope replay;
		if (needsBarrier) {
			const auto toSrc = Transition(rawRes, restingState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			copyList->ResourceBarrier(1, &toSrc);
		}
		copyList->CopyBufferRegion(readback.Get(), 0, rawRes, byteOffset, byteCount);
		if (needsBarrier) {
			const auto back = Transition(rawRes, D3D12_RESOURCE_STATE_COPY_SOURCE, restingState);
			copyList->ResourceBarrier(1, &back);
		}
		if (FAILED(copyList->Close())) {
			CloseHandle(ev);
			return false;
		}
		ID3D12CommandList *lists[] = { copyList.Get() };
		DX12UploadChannelWaitOnQueue(queue.Get());
		queue->ExecuteCommandLists(1, lists);
		if (FAILED(queue->Signal(fence.Get(), 1))) {
			CloseHandle(ev);
			return false;
		}
	}

	bool completed = fence->GetCompletedValue() >= 1 && fence->GetCompletedValue() != UINT64_MAX;
	if (!completed) {
		if (SUCCEEDED(fence->SetEventOnCompletion(1, ev))) {
			WaitForSingleObject(ev, 2000);
			const UINT64 v = fence->GetCompletedValue();
			completed = (v != UINT64_MAX && v >= 1);
		}
	}
	CloseHandle(ev);
	if (!completed)
		return false;

	void *mapped = nullptr;
	const D3D12_RANGE readRange{ 0, byteCount };
	const D3D12_RANGE noWrite{ 0, 0 };
	if (FAILED(readback->Map(0, &readRange, &mapped)) || !mapped)
		return false;
	std::memcpy(outData, mapped, byteCount);
	readback->Unmap(0, &noWrite);
	return true;
}

static bool ValidateStoreExpressionVariables(const MigotoCommandVmUtils::ExpressionContext &context, const std::wstring &expr)
{
	for (auto pos = expr.find(L'$'); pos != std::wstring::npos; pos = expr.find(L'$', pos)) {
		if (pos + 5 <= expr.size() && !_wcsnicmp(expr.data() + pos + 1, L"pool", 4)) {
			size_t probe = pos + 1;
			migoto::NamespaceScanner scope;
			for (; probe < expr.size(); ++probe) {
				const wchar_t ch = expr[probe];
				if (scope.Consume(ch, expr, probe))
					continue;
				if (iswspace(ch) || wcschr(L"[]()+*/%=<>!&|^~$@#,", ch))
					break;
			}
			if (probe > pos + 5 && probe < expr.size() && expr[probe] == L'[') {
				pos = probe + 1;
				continue;
			}
		}
		const auto end = migoto::VariableTokenEnd(expr, pos + 1, true);
		bool missing = false;
		MigotoCommandVmUtils::LookupVariable(context, expr.substr(pos, end - pos), nullptr, &missing);
		if (missing)
			return false;
		pos = end;
	}
	return true;
}

void DX12StoreBufferFloat(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, UINT64 generation, MigotoCommandVmUtils::State &vm,
	const Bunny::CommandListAction &action, const DX12ThisTargetInfo *thisInfo,
	const DX12DispatchSlotMap *computeResources, const DX12IaHashState *localIa,
	const DX12ModIaReplacement::StreamOutputOverrideState *localSo)
{
	if (!device)
		return;
	const auto context = vm.Context(action.iniNamespace);
	std::wstring destPoolName, destPoolIndexExpr;
	const bool isPoolDest = MigotoCommandVmUtils::ParsePoolVariableSyntax(action.key, destPoolName, destPoolIndexExpr);
	double *local = nullptr;
	if (isPoolDest) {
		if (!ValidateStoreExpressionVariables(context, destPoolIndexExpr))
			return;
	} else {
		local = MigotoCommandVmUtils::FindLocal(context, action.key);
		if (!local) {
			bool missing = false;
			MigotoCommandVmUtils::LookupVariable(context, action.key, nullptr, &missing);
			if (missing || MigotoCommandVmUtils::IsLockedGlobal(context, action.key))
				return;
		}
	}
	// DX11 binds every variable in the index before executing the command.
	// Validate names without evaluating an operand (which may sample random).
	if (!ValidateStoreExpressionVariables(context, action.value))
		return;
	float poolIndexValue = 0.0f;
	const MigotoCommandVmUtils::PoolBinding *boundPools = nullptr;
	if (isPoolDest) {
		MigotoCommandVmUtils::ExpressionParser poolIdxParser(destPoolIndexExpr, context);
		poolIndexValue = poolIdxParser.Parse();
		if (!poolIdxParser.ok)
			return;
		boundPools = poolIdxParser.BoundPools();
	}
	MigotoCommandVmUtils::ExpressionParser index(action.value, context);
	const auto offset = migoto::StoreByteOffset(index.Parse());
	if (!index.ok || !offset)
		return;
	if (!boundPools)
		boundPools = index.BoundPools();

	auto *list = commandList ?
		static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList)) : nullptr;
	ComPtr<ID3D12Resource> srcBuffer;
	std::shared_ptr<const std::vector<unsigned char>> srcCpuBytes;
	UINT64 baseOffset = 0;
	UINT64 bytes = 0;
	UINT structureStride = 0;
	D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
	bool isUpload = false;
	const auto isResourceUploadHeap = [](ID3D12Resource *res) -> bool {
		D3D12_HEAP_PROPERTIES props{};
		D3D12_HEAP_FLAGS flags{};
		return res && SUCCEEDED(res->GetHeapProperties(&props, &flags)) && IsUploadHeap(props.Type);
	};

	const auto resolveNamedBuffer = [&](const std::wstring &namedSource) {
		const auto reference = DX12ComputeResourceRef::Capture(namedSource);
		const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(reference.name) : reference.name;
		const auto snapKey = SnapshotKey(resolved);
		const auto *recording = list ? RecordingSnapshots(list, false) : nullptr;
		const void *clId = list ? PreSkinCommandListIdentity(list) : nullptr;
		const auto *localSnap = FindBufferSnapshot(recording, snapKey, session);
		DX12ComputeBufferSnapshot frameSnap;
		bool fromSubmittedPersistentCopy = false;
		const auto *snap = localSnap;
		if (!snap) {
			if (FindPersistentCopySnapshot(device, snapKey, clId, true, frameSnap)) {
				snap = &frameSnap;
				fromSubmittedPersistentCopy = true;
			} else {
				snap = FindInputBufferSnapshot(device, nullptr, snapKey, nullptr, frameSnap);
			}
		}
		const bool writtenInSession = session && (session->writtenBuffers.contains(snapKey) || session->writtenTextures.contains(snapKey));
		if (snap) {
			if (snap->resource && snap->byteWidth &&
				(fromSubmittedPersistentCopy || !snap->ownsCopy || snap->immutableCpuBytes || snap->immutableUpload)) {
				if (snap->immutableUpload || snap->immutableCpuBytes) {
					srcBuffer = snap->resource;
					srcCpuBytes = snap->immutableCpuBytes;
					baseOffset = snap->resourceOffset;
					bytes = snap->byteWidth;
					structureStride = snap->structureStride;
					isUpload = !srcCpuBytes && isResourceUploadHeap(srcBuffer.Get());
					srcState = D3D12_RESOURCE_STATE_GENERIC_READ;
				} else if (fromSubmittedPersistentCopy) {
					srcBuffer = snap->resource;
					srcCpuBytes = snap->immutableCpuBytes;
					baseOffset = snap->resourceOffset;
					bytes = snap->byteWidth;
					structureStride = snap->structureStride;
					isUpload = !srcCpuBytes && isResourceUploadHeap(srcBuffer.Get());
					srcState = snap->readState;
				} else if (snap->writableRegionRef) {
					auto *rawSnap = DX12WrapperRuntimeUtils::UnwrapResource(snap->resource.Get());
					bool submittedClean = false;
					DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
					for (const auto &[k, rec] : gLoadedResources) {
						if (rec.uavResource && DX12WrapperRuntimeUtils::UnwrapResource(rec.uavResource) == rawSnap) {
							submittedClean = std::atomic_ref(rec.uavGpuSubmitted).load(std::memory_order_acquire) != 0 &&
								(!clId || std::atomic_ref(rec.uavDirtyOnList).load(std::memory_order_acquire) != clId);
							break;
						}
					}
					ReleaseSRWLockShared(&gModLock);
					if (submittedClean) {
						srcBuffer = snap->resource;
						baseOffset = snap->resourceOffset;
						bytes = snap->byteWidth;
						structureStride = snap->structureStride;
						srcState = snap->readState;
					}
				}
			}
		} else if (!writtenInSession) {
			auto named = ResolveNamedReadOnlyUploadLocked(device, commandList, session, generation, reference);
			if (named.resource) {
				srcBuffer = std::move(named.resource);
				srcCpuBytes = std::move(named.immutableCpuBytes);
				baseOffset = named.resourceOffset;
				bytes = named.byteWidth;
				structureStride = named.structureStride;
				isUpload = !srcCpuBytes && isResourceUploadHeap(srcBuffer.Get());
				srcState = D3D12_RESOURCE_STATE_GENERIC_READ;
			} else if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolved)) {
				if (loaded->uavResource && loaded->uavByteWidth &&
					loaded->uavState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
					std::atomic_ref(loaded->uavGpuSubmitted).load(std::memory_order_acquire) != 0 &&
					(!clId || std::atomic_ref(loaded->uavDirtyOnList).load(std::memory_order_acquire) != clId)) {
					srcBuffer = loaded->uavResource;
					bytes = loaded->uavByteWidth;
					structureStride = loaded->structureStride;
					srcState = loaded->uavState;
				} else if (loaded->soBuffer && loaded->soByteWidth) {
					srcBuffer = loaded->soBuffer;
					bytes = loaded->soByteWidth;
					structureStride = loaded->structureStride;
					srcState = D3D12_RESOURCE_STATE_STREAM_OUT;
				}
			}
		}
	};

	{
		std::lock_guard bindings(gDX12ComputeBindingMutex);
		if (generation != DX12ModGetReloadGenerationFast())
			return;
		Bunny::CommandListTarget resolvedTarget = action.target;
		if (resolvedTarget.kind != Bunny::CommandListTargetKind::Unknown && resolvedTarget.IsDynamicSlot()) {
			uint32_t dynSlot = 0;
			if (!DX12ResolveDynamicSlot(vm, resolvedTarget, action.iniNamespace, &dynSlot))
				return;
			resolvedTarget.slot = dynSlot;
			resolvedTarget.slotExpression.clear();
		}

		if (resolvedTarget.kind == Bunny::CommandListTargetKind::Unknown) {
			std::wstring namedSource = action.resource;
			if (namedSource.empty() && action.poolReference && !action.poolReference->source.scopedPool.empty()) {
				if (!DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace,
						vm, generation, false, false, namedSource))
					return;
			}
			resolveNamedBuffer(namedSource);
		} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::This) {
			if (thisInfo && thisInfo->resource && thisInfo->resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				srcBuffer = thisInfo->resource;
				baseOffset = thisInfo->bufferOffset;
				const UINT64 totalW = srcBuffer->GetDesc().Width;
				const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
				bytes = thisInfo->bufferBytes ? (std::min)(avail, thisInfo->bufferBytes) : avail;
				structureStride = thisInfo->structureStride;
				srcState = thisInfo->hasFallbackState ? thisInfo->fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
				isUpload = isResourceUploadHeap(srcBuffer.Get());
			}
		} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
			bool handledLocal = false;
			if (resolvedTarget.stage == Bunny::CommandListShaderStage::Compute && computeResources) {
				const auto assigned = computeResources->find({ D3D12_DESCRIPTOR_RANGE_TYPE_CBV, resolvedTarget.slot });
				if (assigned != computeResources->end()) {
					handledLocal = true;
					if (assigned->second.directRegion && assigned->second.directRegion->resource) {
						const auto &s = *assigned->second.directRegion;
						srcBuffer = s.resource;
						srcCpuBytes = s.immutableCpuBytes;
						baseOffset = s.resourceOffset;
						bytes = s.byteWidth;
						structureStride = s.structureStride;
						srcState = s.readState;
						isUpload = !srcCpuBytes && (s.immutableUpload || isResourceUploadHeap(srcBuffer.Get()));
					} else if (_wcsicmp(assigned->second.name.c_str(), L"null") != 0) {
						resolveNamedBuffer(assigned->second.name);
					}
				}
			}
			if (!handledLocal && list)
				srcBuffer = BoundStoreBuffer(device, list, resolvedTarget, generation, bytes, isUpload, srcState);
		} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::ShaderResource ||
			resolvedTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
			const bool isCompute = resolvedTarget.stage == Bunny::CommandListShaderStage::Compute;
			const bool isUav = resolvedTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView;
			const auto rangeType = isUav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			bool handledLocal = false;
			if (isCompute && computeResources) {
				const auto assigned = computeResources->find({ rangeType, resolvedTarget.slot });
				if (assigned != computeResources->end()) {
					handledLocal = true;
					if (assigned->second.directRegion && assigned->second.directRegion->resource) {
						const auto &s = *assigned->second.directRegion;
						srcBuffer = s.resource;
						srcCpuBytes = s.immutableCpuBytes;
						baseOffset = s.resourceOffset;
						bytes = s.byteWidth;
						structureStride = s.structureStride;
						srcState = s.readState;
						isUpload = !srcCpuBytes && (s.immutableUpload || isResourceUploadHeap(srcBuffer.Get()));
					} else if (_wcsicmp(assigned->second.name.c_str(), L"null") != 0) {
						resolveNamedBuffer(assigned->second.name);
					}
				}
			}
			if (!handledLocal && list) {
				const auto [vis, deny] = isCompute ?
					std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
					DX12ShaderStageAccess(resolvedTarget.stage);
				std::vector<DX12CurrentShaderResourceBinding> slotBindings;
				if (DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(
						list, isCompute, rangeType, resolvedTarget.slot, 0, &slotBindings, deny)) {
					const D3D12_RESOURCE_STATES fallbackState = isUav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
						(isCompute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
					for (const auto &b : slotBindings) {
						if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != vis)
							continue;
						if (b.rootDescriptor && b.gpuVirtualAddress) {
							DX12BufferResourceSummary summary;
							if (DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) && summary.resource) {
								srcBuffer = summary.resource;
								baseOffset = summary.resourceOffset;
								const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : srcBuffer->GetDesc().Width;
								bytes = baseOffset < totalW ? totalW - baseOffset : 0;
								srcState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) : fallbackState;
								isUpload = summary.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
								break;
							}
						} else if (b.hasDescriptor && b.descriptor.resource) {
							const auto d = b.descriptor.resource->GetDesc();
							if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
								continue;
							srcBuffer = b.descriptor.resource;
							structureStride = b.descriptor.structureByteStride;
							UINT stride = b.descriptor.structureByteStride;
							if (!stride && b.descriptor.viewFormat)
								stride = DX12PsoInputLayoutUtils::FormatSize(static_cast<DXGI_FORMAT>(b.descriptor.viewFormat));
							if (!stride) stride = 4u;
							baseOffset = b.descriptor.firstElement * UINT64(stride);
							const UINT64 avail = baseOffset < d.Width ? d.Width - baseOffset : 0;
							bytes = b.descriptor.numElements ? (std::min)(avail, UINT64(b.descriptor.numElements) * UINT64(stride)) : avail;
							srcState = b.descriptor.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(b.descriptor.currentState) : fallbackState;
							isUpload = b.descriptor.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(b.descriptor.resourceHeapType));
							break;
						}
					}
				}
			}
		} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::VertexBuffer ||
			resolvedTarget.kind == Bunny::CommandListTargetKind::IndexBuffer ||
			resolvedTarget.kind == Bunny::CommandListTargetKind::StreamOutput) {
			const auto *runtime = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
			UINT64 gpuVa = 0;
			UINT64 viewBytes = 0;
			D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			bool resolvedLocalOverride = false;
			if (resolvedTarget.kind == Bunny::CommandListTargetKind::VertexBuffer && localIa) {
				for (const auto &vb : localIa->vertexBuffers) {
					if (vb.slot == resolvedTarget.slot && vb.vertexView.BufferLocation) {
						gpuVa = vb.vertexView.BufferLocation;
						viewBytes = vb.vertexView.SizeInBytes;
						fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
						break;
					}
				}
			} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::IndexBuffer && localIa &&
				localIa->hasIndexBuffer && localIa->indexView.BufferLocation) {
				gpuVa = localIa->indexView.BufferLocation;
				viewBytes = localIa->indexView.SizeInBytes;
				fallbackState = D3D12_RESOURCE_STATE_INDEX_BUFFER;
			} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::StreamOutput && localSo &&
				resolvedTarget.slot < D3D12_SO_BUFFER_SLOT_COUNT &&
				(localSo->slotMask & (1u << resolvedTarget.slot))) {
				resolvedLocalOverride = true;
				if (localSo->resources[resolvedTarget.slot] && localSo->views[resolvedTarget.slot].BufferLocation) {
					srcBuffer = localSo->resources[resolvedTarget.slot];
					const UINT64 base = srcBuffer->GetGPUVirtualAddress();
					const UINT64 loc = localSo->views[resolvedTarget.slot].BufferLocation;
					baseOffset = loc >= base ? (loc - base) : 0;
					const UINT64 totalW = srcBuffer->GetDesc().Width;
					const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
					bytes = localSo->views[resolvedTarget.slot].SizeInBytes ?
						(std::min)(avail, localSo->views[resolvedTarget.slot].SizeInBytes) : avail;
					srcState = localSo->restoreStates[resolvedTarget.slot];
					isUpload = isResourceUploadHeap(srcBuffer.Get());
				}
			}
			if (!resolvedLocalOverride && !gpuVa && runtime) {
				if (resolvedTarget.kind == Bunny::CommandListTargetKind::VertexBuffer &&
					resolvedTarget.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
					runtime->ia.hasVertexBuffer[resolvedTarget.slot]) {
					gpuVa = runtime->ia.vertexBuffers[resolvedTarget.slot].BufferLocation;
					viewBytes = runtime->ia.vertexBuffers[resolvedTarget.slot].SizeInBytes;
					fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
				} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::IndexBuffer && runtime->ia.hasIndexBuffer) {
					gpuVa = runtime->ia.indexBuffer.BufferLocation;
					viewBytes = runtime->ia.indexBuffer.SizeInBytes;
					fallbackState = D3D12_RESOURCE_STATE_INDEX_BUFFER;
				} else if (resolvedTarget.kind == Bunny::CommandListTargetKind::StreamOutput &&
					resolvedTarget.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
					gpuVa = runtime->streamOutputViews[resolvedTarget.slot].BufferLocation;
					viewBytes = runtime->streamOutputViews[resolvedTarget.slot].SizeInBytes;
					fallbackState = D3D12_RESOURCE_STATE_STREAM_OUT;
				}
			}
			if (!resolvedLocalOverride && gpuVa) {
				DX12BufferResourceSummary summary;
				if (DX12ResolveTrackedBufferResourceByGpuVa(gpuVa, viewBytes ? static_cast<UINT>((std::min)(viewBytes, UINT64{UINT_MAX})) : 1u, &summary) &&
					summary.resource) {
					srcBuffer = summary.resource;
					baseOffset = summary.resourceOffset;
					const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : srcBuffer->GetDesc().Width;
					const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
					bytes = viewBytes ? (std::min)(avail, viewBytes) : avail;
					srcState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) : fallbackState;
					isUpload = summary.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType));
				} else {
					auto tryMatchModBuffer = [&](ID3D12Resource *candidate, UINT64 capBytes, UINT candStride,
						D3D12_RESOURCE_STATES candState, const std::shared_ptr<const std::vector<unsigned char>> &cpuBytes) -> bool {
						if (!candidate)
							return false;
						const auto d = candidate->GetDesc();
						if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
							return false;
						const UINT64 base = candidate->GetGPUVirtualAddress();
						const UINT64 totalW = capBytes ? (std::min)(d.Width, capBytes) : d.Width;
						if (!base || gpuVa < base || gpuVa >= base + totalW)
							return false;
						srcBuffer = candidate;
						srcCpuBytes = cpuBytes;
						baseOffset = gpuVa - base;
						const UINT64 avail = totalW - baseOffset;
						bytes = viewBytes ? (std::min)(avail, viewBytes) : avail;
						structureStride = candStride;
						srcState = candState;
						isUpload = !srcCpuBytes && isResourceUploadHeap(candidate);
						return true;
					};
					bool matched = false;
					if (session) {
						for (const auto &[k, written] : session->writtenBuffers) {
							if (written && tryMatchModBuffer(written->view.resource.Get(), 0,
									written->view.structureStride, written->state, written->view.immutableCpuBytes)) {
								matched = true;
								break;
							}
						}
						if (!matched) {
							for (const auto &[k, snap] : session->snapshots) {
								if (tryMatchModBuffer(snap.resource.Get(), 0,
										snap.structureStride, snap.readState, snap.immutableCpuBytes)) {
									matched = true;
									break;
								}
							}
						}
					}
					if (!matched) {
						DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
						for (const auto &[k, rec] : gLoadedResources) {
							if (rec.resource && tryMatchModBuffer(rec.resource, rec.byteWidth,
									rec.structureStride, D3D12_RESOURCE_STATE_GENERIC_READ, rec.immutableCpuBytes)) {
								matched = true;
								break;
							}
							if (rec.uavResource && tryMatchModBuffer(rec.uavResource, rec.uavByteWidth,
									rec.structureStride, rec.uavState, nullptr)) {
								matched = true;
								break;
							}
							if (rec.soBuffer && tryMatchModBuffer(rec.soBuffer, rec.soByteWidth,
									rec.structureStride, D3D12_RESOURCE_STATE_STREAM_OUT, nullptr)) {
								matched = true;
								break;
							}
						}
						ReleaseSRWLockShared(&gModLock);
					}
				}
			}
		}
	}

	if (!srcBuffer)
		return;
	ComPtr<ID3D12Device> owner;
	if (srcBuffer->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		FAILED(srcBuffer->GetDevice(IID_PPV_ARGS(&owner))) ||
		DX12Wrapper::Unwrap(owner.Get()) != DX12Wrapper::Unwrap(device))
		return;

	float value = 0.0f;
	bool inBounds = (*offset + sizeof(value) <= bytes);
	if (inBounds && structureStride > 0) {
		const UINT64 copyOffset = (*offset / structureStride) * structureStride;
		const UINT64 copyEnd = ((*offset + sizeof(value) + structureStride - 1) / structureStride) * structureStride;
		if (copyEnd > bytes || copyEnd <= copyOffset)
			inBounds = false;
	}
	if (inBounds) {
		const UINT64 readOffset = baseOffset + *offset;
		bool ok = false;
		if (srcCpuBytes && readOffset <= srcCpuBytes->size() &&
			sizeof(value) <= srcCpuBytes->size() - static_cast<size_t>(readOffset)) {
			std::memcpy(&value, srcCpuBytes->data() + static_cast<size_t>(readOffset), sizeof(value));
			ok = true;
		} else {
			ok = isUpload ?
				DX12ReadUploadBytes(srcBuffer.Get(), readOffset, sizeof(value), &value) :
				DX12SyncReadDefaultBufferBytes(device, srcBuffer.Get(), readOffset, sizeof(value), srcState, &value);
		}
		if (!ok)
			value = 0.0f;
	}
	if (isPoolDest)
		MigotoCommandVmUtils::WritePoolVariable(context, destPoolName, poolIndexValue, value, boundPools);
	else if (local)
		*local = value;
	else
		MigotoCommandVmUtils::SetScopedGlobal(context, action.key, value, true, boundPools);
}

static UINT64 RegionDestinationSize(const std::wstring &destination, UINT64 selectedBytes, UINT sourceStructureStride)
{
	AcquireSRWLockShared(&gModLock);
	const auto found = gModResources.find(destination);
	UINT64 bytes = 0;
	if (found != gModResources.end() && ResourceConfigLooksLikeBuffer(found->second)) {
		const auto &config = found->second;
		bytes = selectedBytes;
		if (config.hasByteWidth)
			bytes = config.byteWidth;
		else if (config.hasArraySize) {
			const UINT stride = config.hasStride ? config.stride : config.format.empty() ?
				sourceStructureStride : DX12PsoInputLayoutUtils::FormatSize(ParseDx12ResourceFormat(config.format));
			bytes = config.negativeArraySize ? 0 : UINT64{stride} * config.arraySize;
		}
	}
	ReleaseSRWLockShared(&gModLock);
	return bytes <= UINT_MAX ? bytes : 0;
}

static bool RecordRegionSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *list, const std::wstring &destination,
	DX12ComputeBufferSnapshot input, D3D12_RESOURCE_STATES sourceState, ComputeBufferLayout layout,
	const migoto::BufferRegion &region, DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission,
	bool recording = false, bool copyDesc = false)
{
	// The origin is the physical allocation, including when IA binds only a later window.
	const UINT64 width = input.byteWidth;
	if (input.resourceOffset || width != input.resource->GetDesc().Width || width > UINT_MAX || region.offset >= width)
		return false;
	const UINT structureStride = input.structureStride;
	if (structureStride && (region.offset % structureStride || region.length % structureStride))
		return false;
	const UINT64 selectedBytes = (std::min)(UINT64{region.length}, width);
	const UINT64 destinationBytes = RegionDestinationSize(destination, selectedBytes, structureStride);
	input.byteWidth = region.ClippedCopyLength(width, destinationBytes);
	if (!input.byteWidth || (structureStride && input.byteWidth % structureStride))
		return false;
	return RecordBufferSnapshot(device, list, destination, input, region.offset, sourceState, layout,
		session, recording, admission, destinationBytes, copyDesc);
}

bool DX12LookupNamedBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session, DX12ComputeBufferSnapshot &outSnapshot)
{
	outSnapshot = {};
	if (!device || name.empty())
		return false;
	auto *native = commandList ?
		static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList)) : nullptr;
	DX12ComputeBufferSnapshot frame;
	const auto *found = FindInputBufferSnapshot(
		device, native ? RecordingSnapshots(native, false) : nullptr, SnapshotKey(name), session, frame);
	if (!found || !found->resource)
		return false;
	outSnapshot = *found;
	return true;
}

void DX12EvictIdlePersistentCopyBuffers(UINT64 currentPresent)
{
	persistentCopyBuffers.EvictIdle(currentPresent);
}

void DX12BumpTlsDirectPreSkinBufferClearEpoch()
{
	gTlsDirectPreSkinBufferClearEpoch.fetch_add(1, std::memory_order_release);
}

void DX12ReleaseTlsDirectPreSkinBufferResource()
{
	if (tlsDirectPreSkinBuffer && tlsDirectPreSkinBuffer.use_count() == 1)
		tlsDirectPreSkinBuffer->view = {};
}
void DX12ClearPersistentCopyBuffers()
{
	persistentCopyBuffers.Clear();
	ClearPersistentCopySnapshots();
	ClearDirectPreSkinPlans();
	gTlsDirectPreSkinBufferClearEpoch.fetch_add(1, std::memory_order_release);
	DX12ReleaseTlsDirectPreSkinBufferResource();
}

void DX12NoteCopyBufferStateOnList(ID3D12GraphicsCommandList *commandList, ID3D12Resource *resource,
	D3D12_RESOURCE_STATES state)
{
	if (!commandList || !resource)
		return;
	auto *list = FindBufferCopyList(commandList);
	auto *recTrack = list ? RecordingSnapshots(list, false) : nullptr;
	if (!recTrack)
		return;
	auto *raw = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	auto it = recTrack->copyBufferStates.find(raw);
	if (it != recTrack->copyBufferStates.end())
		it->second = state;
}

bool DX12PrepareComputeUavCopy(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	UINT slot, const std::wstring &source, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, bool copyDesc, bool rawView)
{
	outSnapshot = {};
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || source.empty())
		return false;
	const auto stripped = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(source);
	if (stripped.empty() || !_wcsicmp(stripped.c_str(), L"null"))
		return false;
	const auto resolvedName = gResourceAliases.HasAny() ? gResourceAliases.Resolve(stripped) : stripped;
	DX12ComputeBufferSource input;
	if (!ResolveComputeBufferSource(device, resolvedName, RecordingSnapshots(list, false), session, input) ||
		!input.view.resource || !input.view.byteWidth)
		return false;
	const auto sourceDesc = input.view.resource->GetDesc();
	if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		input.view.resourceOffset > sourceDesc.Width ||
		input.view.byteWidth > sourceDesc.Width - input.view.resourceOffset)
		return false;

	UINT structureStride = input.view.structureStride;
	const auto layout = DeclaredLayout(resolvedName, {input.view.format, input.view.stride}, &structureStride);
	const UINT64 byteWidth = input.view.byteWidth;
	const std::wstring poolKey = L"__uav_copy_slot_" + std::to_wstring(slot) + L"_" + SnapshotKey(resolvedName);

	ComPtr<ID3D12Resource> scratch;
	bool uavStateInitialized = false;
	const bool pooledHit = !copyDesc && persistentCopyBuffers.Acquire(device, list, poolKey, byteWidth, true,
		input.view.resource.Get(), scratch, &uavStateInitialized);
	if (!pooledHit) {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = byteWidth;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		const auto initState = copyDesc ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			initState, nullptr, IID_PPV_ARGS(&scratch))))
			return false;
		if (!copyDesc)
			persistentCopyBuffers.Register(device, list, poolKey, byteWidth, true, true, scratch.Get());
	}

	if (!copyDesc) {
		auto *from = DX12WrapperRuntimeUtils::UnwrapResource(input.view.resource.Get());
		auto *to = DX12WrapperRuntimeUtils::UnwrapResource(scratch.Get());
		DX12InternalReplayScope internalReplay;
		const bool transitionSource = !(input.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
		if (transitionSource) {
			const auto barrier = Transition(from, input.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &barrier);
		}
		if (pooledHit && uavStateInitialized) {
			const auto barrier = Transition(to, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
			list->ResourceBarrier(1, &barrier);
		}
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::CopyBuffer, list, to, from, 0, input.view.resourceOffset, byteWidth);
		list->CopyBufferRegion(to, 0, from, input.view.resourceOffset, byteWidth);
		if (DX12GetDataCacheBindFlags() != DX12DataCacheBindFlags::None)
			DX12CopyBufferContentRange(to, 0, from, input.view.resourceOffset, byteWidth);
		std::array barriers{
			Transition(to, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, input.state)
		};
		list->ResourceBarrier(transitionSource ? 2 : 1, barriers.data());
		Retain(list, session, input.view.resource.Get());
	}
	Retain(list, session, scratch.Get());

	outSnapshot.resource = std::move(scratch);
	outSnapshot.byteWidth = byteWidth;
	outSnapshot.stride = layout.stride ? layout.stride : (input.view.stride ? input.view.stride : 4);
	outSnapshot.format = layout.format;
	outSnapshot.structureStride = structureStride;
	outSnapshot.sourceStride = input.view.sourceStride ? input.view.sourceStride : outSnapshot.stride;
	outSnapshot.readState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	outSnapshot.writableRegionRef = true;
	outSnapshot.rawView = rawView || input.view.rawView;
	outSnapshot.matchFormat = DX12NamedMatchFormat(device, list, &session, source);
	return true;
}

bool DX12CopyCustomComputeSlot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const DX12ComputeResourceRef &slotRef,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission,
	bool recording, bool copyDesc)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty())
		return false;
	if (slotRef.directRegion) {
		const auto &snap = *slotRef.directRegion;
		if (!snap.resource || !snap.byteWidth)
			return false;
		const D3D12_RESOURCE_STATES state = snap.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : snap.readState;
		return RecordBufferSnapshot(device, list, destination, snap, snap.resourceOffset, state,
			{snap.format, snap.stride}, session, recording, admission, 0, copyDesc);
	}
	if (!slotRef.name.empty() && _wcsicmp(slotRef.name.c_str(), L"null") != 0)
		return DX12CopyCustomComputeBuffer(device, list, destination, slotRef.name, session, admission, nullptr, recording, copyDesc);
	return false;
}

bool DX12CopyCustomComputeBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const std::wstring &source, DX12CustomComputeSession &session,
	Bunny::ResourceCopyAdmission *admission, const migoto::BufferRegion *region, bool recording, bool copyDesc)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || source.empty())
		return false;
	const auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(source) : source;
	DX12ComputeBufferSource input;
	if (!ResolveComputeBufferSource(device, name, RecordingSnapshots(list, false), session, input))
		return false;
	input.view.matchFormat = DX12NamedMatchFormat(device, list, &session, source);
	const auto layout = DeclaredLayout(source, {input.view.format, input.view.stride});
	if (region)
		return RecordRegionSnapshot(device, list, destination, input.view, input.state, layout, *region, session, admission, recording, copyDesc);
	return RecordBufferSnapshot(device, list, destination, input.view, input.view.resourceOffset, input.state,
		layout, session, recording, admission, 0, copyDesc);
}

static bool GetBufferCopyState(ID3D12GraphicsCommandList *list,
	const DX12BufferResourceSummary &source, D3D12_RESOURCE_STATES &sourceState,
	D3D12_RESOURCE_STATES required = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, bool countIaReject = false)
{
	D3D12_HEAP_PROPERTIES properties{};
	D3D12_HEAP_FLAGS flags{};
	const bool upload = source.hasResourceHeapType ?
		IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(source.resourceHeapType)) :
		SUCCEEDED(source.resource->GetHeapProperties(&properties, &flags)) && IsUploadHeap(properties.Type);
	if (upload) {
		sourceState = D3D12_RESOURCE_STATE_GENERIC_READ;
		return (sourceState & required) == required;
	}
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	const bool index = required == D3D12_RESOURCE_STATE_INDEX_BUFFER;
	if (!runtime || runtime->computeBufferStateGeneration != DX12ModGetReloadGenerationFast()) {
		if (countIaReject)
			DX12_PROF_COUNT(index ? "Rm.DrawIndexBorrowMissingRecordingState" : "Rm.DrawVertexBorrowMissingRecordingState");
		return false;
	}
	const auto *known = runtime->computeBufferStates.Find(source.resource);
	// The GPU-VA wrapper cache carries the buffer range. The native
	// tracker supplies the allocation generation that guards reuse.
	if (!known) {
		if (countIaReject)
			DX12_PROF_COUNT(index ? "Rm.DrawIndexBorrowMissingLocalBarrier" : "Rm.DrawVertexBorrowMissingLocalBarrier");
		return false;
	}
	if (!(known->state & required)) {
		if (countIaReject)
			DX12_PROF_COUNT(index ? "Rm.DrawIndexBorrowIncompatibleAccess" : "Rm.DrawVertexBorrowIncompatibleAccess");
		return false;
	}
	if (known->resourceGeneration != DX12TrackedBufferGeneration(source.resource)) {
		if (countIaReject)
			DX12_PROF_COUNT(index ? "Rm.DrawIndexBorrowAllocationChanged" : "Rm.DrawVertexBorrowAllocationChanged");
		return false;
	}
	sourceState = known->state;
	return true;
}

bool DX12GetBufferSnapshotReadState(ID3D12GraphicsCommandList *list,
	const DX12BufferResourceSummary &source, D3D12_RESOURCE_STATES &sourceState)
{
	return GetBufferCopyState(list, source, sourceState);
}

static const DX12ComputeBufferSnapshot *FindRecordingIaSample(ID3D12GraphicsCommandList *list,
	const DX12RecordingBufferSnapshots::IaSampleKey &key)
{
	auto *recording = RecordingSnapshots(list, false);
	if (!recording)
		return nullptr;
	auto &samples = recording->iaSamples;
	const auto found = samples.find(key);
	if (found == samples.end())
		return nullptr;
	auto &sample = found->second;
	const UINT64 epoch = DX12GetIaHashResolveGeneration();
	if (sample.resolveGeneration != epoch) {
		DX12BufferResourceSummary source{};
		if (!DX12ResolveTrackedBufferResourceByGpuVa(key.address, key.bytes, &source) ||
			source.resource != sample.source.Get() || source.resourceGeneration != sample.allocationGeneration) {
			samples.erase(found);
			return nullptr;
		}
		sample.resolveGeneration = epoch;
	}
	return &sample.snapshot;
}

static void SaveRecordingIaSample(ID3D12GraphicsCommandList *list,
	const DX12RecordingBufferSnapshots::IaSampleKey &key, const DX12BufferResourceSummary &source,
	const DX12ComputeBufferSnapshot &snapshot)
{
	// A CPU-visible allocation could change between accesses without recording
	// a GPU write. Only memoize GPU materializations of default-heap inputs.
	if (!source.resource || !source.resourceGeneration || source.viewSize < key.bytes)
		return;
	D3D12_HEAP_PROPERTIES heap{};
	const bool gpuOnly = source.hasResourceHeapType ? source.resourceHeapType == D3D12_HEAP_TYPE_DEFAULT :
		SUCCEEDED(source.resource->GetHeapProperties(&heap, nullptr)) && heap.Type == D3D12_HEAP_TYPE_DEFAULT;
	if (!gpuOnly)
		return;
	Microsoft::WRL::ComPtr<ID3D12Resource> allocation;
	allocation.Attach(DX12AcquireTrackedViewResource(source.resource, source.resourceGeneration));
	if (!allocation)
		return;
	auto *recording = RecordingSnapshots(list, true);
	if (recording)
		recording->iaSamples.insert_or_assign(key, DX12RecordingBufferSnapshots::IaSample{
			std::move(allocation), source.resourceGeneration, DX12GetIaHashResolveGeneration(), snapshot});
}

void DX12InvalidateRecordingIaSamples(DX12SimulateContext &state, ID3D12Resource *resource)
{
	auto &recording = state.recordingBufferSnapshots;
	if (!recording || recording->iaSamples.empty())
		return;
	if (!resource) {
		recording->iaSamples.clear();
		return;
	}
	std::erase_if(recording->iaSamples, [resource](const auto &entry) { return entry.second.source.Get() == resource; });
}

void DX12InvalidateRecordingIaSamplesForBarriers(DX12SimulateContext &state, UINT count,
	const D3D12_RESOURCE_BARRIER *barriers)
{
	if (!state.recordingBufferSnapshots || state.recordingBufferSnapshots->iaSamples.empty())
		return;
	constexpr UINT writes = D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
		D3D12_RESOURCE_STATE_STREAM_OUT;
	for (UINT i = 0; i < count; ++i) {
		const auto &barrier = barriers[i];
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
			DX12InvalidateRecordingIaSamples(state);
			return;
		}
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
			((barrier.Transition.StateBefore | barrier.Transition.StateAfter) & writes))
			DX12InvalidateRecordingIaSamples(state, barrier.Transition.pResource);
	}
}

static bool CopyIaBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, D3D12_GPU_VIRTUAL_ADDRESS address, UINT viewBytes, ComputeBufferLayout layout,
	D3D12_RESOURCE_STATES required, DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission,
	const migoto::BufferRegion *region, ID3D12Resource *boundAllocation, bool copyDesc = false,
	D3D12_RESOURCE_STATES boundState = D3D12_RESOURCE_STATE_GENERIC_READ)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || !address || !viewBytes)
		return false;
	DX12BufferResourceSummary source;
	ComPtr<ID3D12Resource> allocation;
	if (boundAllocation) {
		source.resource = DX12WrapperRuntimeUtils::UnwrapResource(boundAllocation);
		source.resourceDesc = source.resource->GetDesc();
		source.hasResourceDesc = true;
		const UINT64 base = source.resource->GetGPUVirtualAddress();
		if (address < base || address - base >= source.resourceDesc.Width || viewBytes > source.resourceDesc.Width - (address - base))
			return false;
		source.resourceOffset = address - base;
	} else if (region) {
		allocation.Attach(DX12AcquireUniqueBufferAllocation(address, source, viewBytes));
		if (!allocation)
			return false;
	} else if (!DX12ResolveBufferResourceByGpuVa(address, viewBytes, &source) || !source.resource) {
		return false;
	}
	D3D12_RESOURCE_STATES sourceState{};
	if (!copyDesc) {
		if (boundAllocation) {
			sourceState = boundState;
		} else if (!GetBufferCopyState(list, source, sourceState, required)) {
			return false;
		}
	}
	DX12ComputeBufferSnapshot input{source.resource, viewBytes, layout.stride, layout.format};
	if (region) {
		input.byteWidth = source.hasResourceDesc ? source.resourceDesc.Width : source.resource->GetDesc().Width;
		return RecordRegionSnapshot(device, list, destination, input, sourceState, layout, *region, session, admission, false, copyDesc);
	}
	return RecordBufferSnapshot(device, list, destination, input, source.resourceOffset, sourceState, layout, session, false, admission, 0, copyDesc);
}

bool DX12CopyCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, const migoto::BufferRegion *region,
	ID3D12Resource *boundAllocation, bool copyDesc, D3D12_RESOURCE_STATES boundState)
{
	return CopyIaBuffer(device, commandList, destination, view.BufferLocation, view.SizeInBytes,
		{DXGI_FORMAT_UNKNOWN, view.StrideInBytes}, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, session, admission,
		region, boundAllocation, copyDesc, boundState);
}

bool DX12CopyCustomComputeIndexRegion(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_INDEX_BUFFER_VIEW &view, const migoto::BufferRegion &region,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, ID3D12Resource *boundAllocation,
	bool copyDesc, D3D12_RESOURCE_STATES boundState)
{
	if (view.Format != DXGI_FORMAT_R16_UINT && view.Format != DXGI_FORMAT_R32_UINT)
		return false;
	return CopyIaBuffer(device, commandList, destination, view.BufferLocation, view.SizeInBytes,
		{view.Format, migoto::DxgiFormatSize(view.Format)}, D3D12_RESOURCE_STATE_INDEX_BUFFER, session, admission,
		&region, boundAllocation, copyDesc, boundState);
}

bool DX12CopyCustomComputeIndexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_INDEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, ID3D12Resource *boundAllocation,
	bool copyDesc, D3D12_RESOURCE_STATES boundState)
{
	if (view.Format != DXGI_FORMAT_R16_UINT && view.Format != DXGI_FORMAT_R32_UINT)
		return false;
	return CopyIaBuffer(device, commandList, destination, view.BufferLocation, view.SizeInBytes,
		{view.Format, migoto::DxgiFormatSize(view.Format)}, D3D12_RESOURCE_STATE_INDEX_BUFFER, session, admission,
		nullptr, boundAllocation, copyDesc, boundState);
}

bool DX12CaptureBoundSlotBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::CommandListTarget &sourceTarget, const DX12DispatchSlotMap *computeResources,
	DX12CustomComputeSession &session, DX12ComputeBufferSnapshot &outSnapshot)
{
	outSnapshot = {};
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list)
		return false;
	if (sourceTarget.kind != Bunny::CommandListTargetKind::ConstantBuffer &&
		sourceTarget.kind != Bunny::CommandListTargetKind::ShaderResource &&
		sourceTarget.kind != Bunny::CommandListTargetKind::UnorderedAccessView)
		return false;

	const bool compute = sourceTarget.stage == Bunny::CommandListShaderStage::Compute;
	const auto rangeType = sourceTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
		(sourceTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);

	if (compute && computeResources) {
		if (const auto it = computeResources->find({ rangeType, sourceTarget.slot }); it != computeResources->end()) {
			const auto &ref = it->second;
			if (ref.directRegion && ref.directRegion->resource && ref.directRegion->byteWidth) {
				outSnapshot = *ref.directRegion;
				return true;
			}
			if (!ref.name.empty() && _wcsicmp(ref.name.c_str(), L"null") != 0) {
				const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(ref.name) : ref.name;
				if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
					if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolved);
						loaded && loaded->allowBufferUav && !loaded->uavResource) {
						EnsureResourceUavLocked(device, list, loaded.Get(), loaded->stride, 0, true,
							nullptr, loaded->format, ref.rawView || loaded->allowRawBuffer);
					}
				}
				DX12ComputeBufferSource bufSrc;
				if (ResolveComputeBufferSource(device, resolved, RecordingSnapshots(list, false), session, bufSrc) &&
					bufSrc.view.resource && bufSrc.view.byteWidth) {
					outSnapshot = bufSrc.view;
					outSnapshot.readState = bufSrc.state;
					outSnapshot.immutableUpload = bufSrc.residentUpload || bufSrc.view.immutableUpload;
					outSnapshot.rawView = ref.rawView || bufSrc.view.rawView;
					return true;
				}
			}
			return false;
		}
	}

	const auto visibility = compute ? D3D12_SHADER_VISIBILITY_ALL : DX12ShaderStageAccess(sourceTarget.stage).first;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindings(list, compute, rangeType, &bindings))
		return false;

	ComPtr<ID3D12Resource> srcResource;
	DX12BufferResourceSummary summary{};
	UINT64 offsetBytes = 0;
	UINT64 viewBytes = 0;
	UINT stride = 4;
	UINT structureStride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool isRaw = false;

	for (const auto &b : bindings) {
		if (b.shaderRegister != sourceTarget.slot || b.registerSpace != 0 ||
			(b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != visibility))
			continue;
		if (b.rootDescriptor && b.gpuVirtualAddress) {
			if (DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) && summary.resource) {
				srcResource = summary.resource;
				offsetBytes = summary.resourceOffset;
				const UINT64 width = summary.hasResourceDesc ? summary.resourceDesc.Width : srcResource->GetDesc().Width;
				viewBytes = offsetBytes < width ? (width - offsetBytes) : 0u;
				if (sourceTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
					viewBytes = (std::min)(viewBytes, UINT64{ D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16 });
					stride = 16;
					format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				}
				break;
			}
			continue;
		}
		if (!b.hasDescriptor)
			continue;
		const auto &d = b.descriptor;
		if (sourceTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer) {
			if (d.gpuVirtualAddress && d.cbvSize &&
				DX12ResolveTrackedBufferResourceByGpuVa(d.gpuVirtualAddress, d.cbvSize, &summary) && summary.resource) {
				srcResource = summary.resource;
				offsetBytes = summary.resourceOffset;
				viewBytes = (std::min)(UINT64{ d.cbvSize }, summary.viewSize);
				stride = 16;
				format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				break;
			}
			continue;
		}
		if (d.resource && d.hasResourceDesc && d.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			ComPtr<ID3D12Resource> tracked;
			tracked.Attach(DX12AcquireTrackedViewResource(d.resource, d.viewResourceGeneration));
			srcResource = tracked ? tracked : ComPtr<ID3D12Resource>(d.resource);
			summary.resource = srcResource.Get();
			summary.resourceDesc = d.resourceDesc;
			summary.hasResourceDesc = true;
			summary.resourceGeneration = d.viewResourceGeneration;
			const DXGI_FORMAT vf = static_cast<DXGI_FORMAT>(d.viewFormat);
			if (d.structureByteStride) {
				stride = d.structureByteStride;
				structureStride = d.structureByteStride;
			} else if (vf == DXGI_FORMAT_R32_TYPELESS) {
				stride = 4;
				format = DXGI_FORMAT_R32_TYPELESS;
				isRaw = true;
			} else if (vf != DXGI_FORMAT_UNKNOWN) {
				const UINT fs = migoto::DxgiFormatSize(vf);
				stride = fs ? fs : 4u;
				format = vf;
			}
			offsetBytes = d.bufferViewOffset;
			viewBytes = d.bufferViewBytes ? d.bufferViewBytes :
				(offsetBytes < d.resourceDesc.Width ? d.resourceDesc.Width - offsetBytes : 0u);
			break;
		}
	}
	if (!srcResource || !viewBytes)
		return false;

	const auto reqState = sourceTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ?
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER :
		(sourceTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView ?
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
			(compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
	D3D12_RESOURCE_STATES readState = reqState;
	if (!GetBufferCopyState(list, summary, readState, reqState)) {
		D3D12_HEAP_PROPERTIES hp{};
		if (SUCCEEDED(srcResource->GetHeapProperties(&hp, nullptr)) && IsUploadHeap(hp.Type)) {
			readState = D3D12_RESOURCE_STATE_GENERIC_READ;
		} else {
			const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
			if (runtime) {
				const auto *known = runtime->computeBufferStates.Find(srcResource.Get());
				readState = known ? known->state : reqState;
			} else {
				readState = reqState;
			}
		}
	}

	outSnapshot.resource = srcResource;
	outSnapshot.resourceOffset = offsetBytes;
	outSnapshot.byteWidth = viewBytes;
	outSnapshot.stride = stride;
	outSnapshot.structureStride = structureStride;
	outSnapshot.format = format;
	outSnapshot.readState = readState;
	outSnapshot.immutableUpload = (readState == D3D12_RESOURCE_STATE_GENERIC_READ);
	outSnapshot.rawView = isRaw;
	outSnapshot.writableRegionRef = !outSnapshot.immutableUpload &&
		(srcResource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
	Retain(list, session, srcResource.Get());
	return true;
}

bool DX12CopyBoundShaderSlotBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const Bunny::CommandListTarget &sourceTarget,
	const DX12DispatchSlotMap *computeResources, DX12CustomComputeSession &session,
	Bunny::ResourceCopyAdmission *admission, const migoto::BufferRegion *region,
	bool recording, bool copyDesc)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty())
		return false;
	DX12ComputeBufferSnapshot snap;
	if (!DX12CaptureBoundSlotBufferSnapshot(device, list, sourceTarget, computeResources, session, snap) ||
		!snap.resource || !snap.byteWidth)
		return false;
	const ComputeBufferLayout layout{ snap.format, snap.stride ? snap.stride : 4u };
	if (region) {
		DX12ComputeBufferSnapshot regionBase = snap;
		regionBase.byteWidth = snap.resource->GetDesc().Width;
		return RecordRegionSnapshot(device, list, destination, regionBase, snap.readState, layout,
			*region, session, admission, recording, copyDesc);
	}
	return RecordBufferSnapshot(device, list, destination, snap, snap.resourceOffset, snap.readState,
		layout, session, recording, admission, 0, copyDesc);
}

static bool ResolveBufferRefImpl(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &sourceName, const Bunny::CommandListTarget &sourceTarget, const migoto::BufferRegion *region,
	bool requireCbvAlignment, bool rawView, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, const D3D12_VERTEX_BUFFER_VIEW *vbView,
	const D3D12_INDEX_BUFFER_VIEW *ibView, ID3D12Resource *boundAllocation, D3D12_RESOURCE_STATES boundState,
	const DX12DispatchSlotMap *computeResources)
{
	outSnapshot = {};
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || (region && !region->length))
		return false;
	if (region && requireCbvAlignment && (region->offset % 256 != 0 || region->length % 256 != 0))
		return false;

	ComPtr<ID3D12Resource> srcResource;
	UINT64 baseOffset = 0;
	UINT64 totalWidth = 0;
	UINT stride = 4;
	UINT structureStride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_GENERIC_READ;
	bool immutableUpload = false;
	bool writableUav = false;
	bool srcRaw = rawView;
	std::optional<uint32_t> matchFormat;
	std::shared_ptr<const std::vector<unsigned char>> immutableCpuBytes;

	if (!sourceName.empty()) {
		const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(sourceName) : sourceName;
		// Ensure persistent RW buffers allocate their default-heap UAV backing before taking a Region reference
		// so subsequent cs-uN writes through the Region land in-place in the parent's UAV buffer.
		bool wantsUavBacking = false;
		{
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			if (const auto it = gModResources.find(resolved); it != gModResources.end()) {
				const auto &cfg = it->second;
				const auto lowerType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfg.type));
				wantsUavBacking = cfg.bufferUavBinding.value_or(true) &&
					(lowerType.starts_with(L"rw") || lowerType == L"appendstructuredbuffer" ||
					 lowerType == L"consumestructuredbuffer" || cfg.modeUav ||
					 (cfg.bindFlagsMask & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0);
			}
			ReleaseSRWLockShared(&gModLock);
		}
		if (wantsUavBacking) {
			if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolved); loaded && !loaded->uavResource) {
				EnsureResourceUavLocked(device, list, loaded.Get(), loaded->stride, 0, true,
					nullptr, loaded->format, loaded->allowRawBuffer);
			}
		}
		DX12ComputeBufferSource bufSrc;
		if (!ResolveComputeBufferSource(device, resolved, RecordingSnapshots(list, false), session, bufSrc) ||
			!bufSrc.view.resource)
			return false;
		srcResource = bufSrc.view.resource;
		const auto desc = srcResource->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		baseOffset = bufSrc.view.resourceOffset;
		totalWidth = desc.Width;
		stride = bufSrc.view.stride ? bufSrc.view.stride : 4;
		structureStride = bufSrc.view.structureStride;
		format = bufSrc.view.format;
		readState = bufSrc.state;
		immutableUpload = bufSrc.residentUpload || bufSrc.view.immutableUpload;
		immutableCpuBytes = bufSrc.view.immutableCpuBytes;
		writableUav = !immutableUpload && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
		srcRaw = rawView || bufSrc.view.rawView;
		matchFormat = DX12NamedMatchFormat(device, list, &session, sourceName);
	} else if (sourceTarget.kind == Bunny::CommandListTargetKind::This && boundAllocation) {
		srcResource = DX12WrapperRuntimeUtils::UnwrapResource(boundAllocation);
		const auto desc = srcResource->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		totalWidth = desc.Width;
		if (vbView && vbView->BufferLocation) {
			const UINT64 baseVa = srcResource->GetGPUVirtualAddress();
			if (vbView->BufferLocation >= baseVa)
				baseOffset = vbView->BufferLocation - baseVa;
			if (vbView->StrideInBytes)
				stride = vbView->StrideInBytes;
		}
		readState = boundState;
		D3D12_HEAP_PROPERTIES hp{};
		immutableUpload = SUCCEEDED(srcResource->GetHeapProperties(&hp, nullptr)) && IsUploadHeap(hp.Type);
		writableUav = !immutableUpload && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
	} else if (sourceTarget.kind == Bunny::CommandListTargetKind::VertexBuffer && vbView && vbView->BufferLocation) {
		DX12BufferResourceSummary summary;
		ComPtr<ID3D12Resource> alloc;
		if (boundAllocation) {
			summary.resource = DX12WrapperRuntimeUtils::UnwrapResource(boundAllocation);
			summary.resourceDesc = summary.resource->GetDesc();
			summary.hasResourceDesc = true;
		} else {
			alloc.Attach(DX12AcquireUniqueBufferAllocation(vbView->BufferLocation, summary, vbView->SizeInBytes ? vbView->SizeInBytes : 1u));
			if (!alloc)
				return false;
		}
		if (!summary.resource)
			return false;
		if (boundAllocation) {
			readState = boundState;
		} else if (!GetBufferCopyState(list, summary, readState, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) {
			return false;
		}
		srcResource = summary.resource;
		totalWidth = summary.hasResourceDesc ? summary.resourceDesc.Width : srcResource->GetDesc().Width;
		const UINT64 baseVa = srcResource->GetGPUVirtualAddress();
		if (vbView->BufferLocation >= baseVa)
			baseOffset = vbView->BufferLocation - baseVa;
		stride = vbView->StrideInBytes ? vbView->StrideInBytes : 4;
		immutableUpload = (readState == D3D12_RESOURCE_STATE_GENERIC_READ);
	} else if (sourceTarget.kind == Bunny::CommandListTargetKind::IndexBuffer && ibView && ibView->BufferLocation) {
		DX12BufferResourceSummary summary;
		ComPtr<ID3D12Resource> alloc;
		if (boundAllocation) {
			summary.resource = DX12WrapperRuntimeUtils::UnwrapResource(boundAllocation);
			summary.resourceDesc = summary.resource->GetDesc();
			summary.hasResourceDesc = true;
		} else {
			alloc.Attach(DX12AcquireUniqueBufferAllocation(ibView->BufferLocation, summary, ibView->SizeInBytes ? ibView->SizeInBytes : 1u));
			if (!alloc)
				return false;
		}
		if (!summary.resource)
			return false;
		if (boundAllocation) {
			readState = boundState;
		} else if (!GetBufferCopyState(list, summary, readState, D3D12_RESOURCE_STATE_INDEX_BUFFER)) {
			return false;
		}
		srcResource = summary.resource;
		totalWidth = summary.hasResourceDesc ? summary.resourceDesc.Width : srcResource->GetDesc().Width;
		const UINT64 baseVa = srcResource->GetGPUVirtualAddress();
		if (ibView->BufferLocation >= baseVa)
			baseOffset = ibView->BufferLocation - baseVa;
		format = ibView->Format;
		stride = migoto::DxgiFormatSize(format);
		if (!stride) stride = 4;
		immutableUpload = (readState == D3D12_RESOURCE_STATE_GENERIC_READ);
	} else if (sourceTarget.kind == Bunny::CommandListTargetKind::StreamOutput) {
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
		if (!runtime || sourceTarget.slot >= D3D12_SO_BUFFER_SLOT_COUNT || !runtime->streamOutputViews[sourceTarget.slot].BufferLocation)
			return false;
		const auto &soView = runtime->streamOutputViews[sourceTarget.slot];
		DX12BufferResourceSummary summary;
		ComPtr<ID3D12Resource> alloc;
		alloc.Attach(DX12AcquireUniqueBufferAllocation(soView.BufferLocation, summary,
			soView.SizeInBytes ? static_cast<UINT>((std::min)(soView.SizeInBytes, UINT64{UINT_MAX})) : 1u));
		if (!alloc || !summary.resource)
			return false;
		if (!GetBufferCopyState(list, summary, readState, D3D12_RESOURCE_STATE_STREAM_OUT))
			return false;
		srcResource = summary.resource;
		totalWidth = summary.hasResourceDesc ? summary.resourceDesc.Width : srcResource->GetDesc().Width;
		const UINT64 baseVa = srcResource->GetGPUVirtualAddress();
		if (soView.BufferLocation >= baseVa)
			baseOffset = soView.BufferLocation - baseVa;
		stride = 4;
	} else if (sourceTarget.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
		sourceTarget.kind == Bunny::CommandListTargetKind::ShaderResource ||
		sourceTarget.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		DX12ComputeBufferSnapshot slotSnap;
		if (!DX12CaptureBoundSlotBufferSnapshot(device, list, sourceTarget, computeResources, session, slotSnap) ||
			!slotSnap.resource)
			return false;
		srcResource = slotSnap.resource;
		baseOffset = slotSnap.resourceOffset;
		totalWidth = slotSnap.byteWidth ? (std::min)(srcResource->GetDesc().Width, baseOffset + slotSnap.byteWidth)
			: srcResource->GetDesc().Width;
		stride = slotSnap.stride ? slotSnap.stride : 4u;
		structureStride = slotSnap.structureStride;
		format = slotSnap.format;
		readState = slotSnap.readState;
		immutableUpload = slotSnap.immutableUpload;
		writableUav = slotSnap.writableRegionRef;
		srcRaw = rawView || slotSnap.rawView;
	} else {
		return false;
	}

	const UINT64 absOffset = baseOffset + (region ? region->offset : 0ull);
	if (absOffset >= totalWidth)
		return false;
	const UINT64 avail = totalWidth - absOffset;
	UINT64 resolvedLen = region ? static_cast<UINT64>(region->length) : avail;
	if (!region) {
		if ((sourceTarget.kind == Bunny::CommandListTargetKind::VertexBuffer ||
			 sourceTarget.kind == Bunny::CommandListTargetKind::This) && vbView && vbView->SizeInBytes)
			resolvedLen = (std::min)(avail, static_cast<UINT64>(vbView->SizeInBytes));
		else if (sourceTarget.kind == Bunny::CommandListTargetKind::IndexBuffer && ibView && ibView->SizeInBytes)
			resolvedLen = (std::min)(avail, static_cast<UINT64>(ibView->SizeInBytes));
		else if (sourceTarget.kind == Bunny::CommandListTargetKind::StreamOutput) {
			const auto *rt = DX12CommandListRuntime::GetStatePtrFast(list);
			if (rt && sourceTarget.slot < D3D12_SO_BUFFER_SLOT_COUNT && rt->streamOutputViews[sourceTarget.slot].SizeInBytes)
				resolvedLen = (std::min)(avail, rt->streamOutputViews[sourceTarget.slot].SizeInBytes);
		}
	}
	if (!resolvedLen || resolvedLen > avail)
		return false;

	outSnapshot.resource = srcResource;
	outSnapshot.resourceOffset = absOffset;
	outSnapshot.byteWidth = resolvedLen;
	outSnapshot.stride = srcRaw ? 4u : stride;
	outSnapshot.structureStride = srcRaw ? 0u : structureStride;
	outSnapshot.format = srcRaw ? DXGI_FORMAT_R32_TYPELESS : format;
	outSnapshot.immutableUpload = immutableUpload;
	outSnapshot.readState = readState;
	outSnapshot.sourceStride = stride;
	outSnapshot.ownsCopy = false;
	outSnapshot.writableRegionRef = writableUav;
	outSnapshot.rawView = srcRaw;
	outSnapshot.matchFormat = matchFormat;
	outSnapshot.immutableCpuBytes = std::move(immutableCpuBytes);
	Retain(list, session, srcResource.Get());
	return true;
}

bool DX12ResolveBufferRegionRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &sourceName, const Bunny::CommandListTarget &sourceTarget, const migoto::BufferRegion &region,
	bool requireCbvAlignment, bool rawView, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, const D3D12_VERTEX_BUFFER_VIEW *vbView,
	const D3D12_INDEX_BUFFER_VIEW *ibView, ID3D12Resource *boundAllocation, D3D12_RESOURCE_STATES boundState,
	const DX12DispatchSlotMap *computeResources)
{
	return ResolveBufferRefImpl(device, commandList, sourceName, sourceTarget, &region,
		requireCbvAlignment, rawView, session, outSnapshot, vbView, ibView, boundAllocation, boundState, computeResources);
}

bool DX12ResolveBufferFullRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &sourceName, const Bunny::CommandListTarget &sourceTarget,
	bool requireCbvAlignment, bool rawView, DX12CustomComputeSession &session,
	DX12ComputeBufferSnapshot &outSnapshot, const D3D12_VERTEX_BUFFER_VIEW *vbView,
	const D3D12_INDEX_BUFFER_VIEW *ibView, ID3D12Resource *boundAllocation, D3D12_RESOURCE_STATES boundState,
	const DX12DispatchSlotMap *computeResources)
{
	return ResolveBufferRefImpl(device, commandList, sourceName, sourceTarget, nullptr,
		requireCbvAlignment, rawView, session, outSnapshot, vbView, ibView, boundAllocation, boundState, computeResources);
}

bool DX12StoreBufferRegionRef(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const DX12ComputeBufferSnapshot &snapshot,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || !snapshot.resource || !snapshot.byteWidth)
		return false;
	if (admission && !admission->Enter())
		return false;
	const auto key = SnapshotKey(destination);
	session.snapshots.insert_or_assign(key, snapshot);
	if (auto *recording = RecordingSnapshots(list, true))
		recording->buffers.insert_or_assign(key, snapshot);
	{
		PersistentCopySnapshotEntry entry;
		entry.device = DX12Wrapper::Unwrap(device);
		entry.reloadGeneration = DX12ModGetReloadGenerationFast();
		entry.view = snapshot;
		entry.submitted = true;
		entry.dirtyOnList = nullptr;
		std::unique_lock lock(persistentCopySnapshots.mutex);
		persistentCopySnapshots.named.insert_or_assign(key, std::move(entry));
		persistentCopySnapshots.count.store(persistentCopySnapshots.named.size(), std::memory_order_release);
	}
	if (const auto properties = DX12MatchFormatSnapshot())
		properties->SetMatchFormat(destination, snapshot.matchFormat.value_or(UINT32_MAX));
	gResourceAliases.Remove(destination);
	Retain(list, session, snapshot.resource.Get());
	return true;
}

bool DX12SampleCustomComputeVertexBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, bool reuse)
{
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return false;
	if (!view.BufferLocation || !view.SizeInBytes || (admission && !admission->Enter()))
		return false;
	const auto layout = DeclaredLayout(destination, {DXGI_FORMAT_UNKNOWN, view.StrideInBytes});
	if (layout.stride != view.StrideInBytes || layout.format != DXGI_FORMAT_UNKNOWN)
		return false;
	const DX12RecordingBufferSnapshots::IaSampleKey key{view.BufferLocation, view.SizeInBytes,
		view.StrideInBytes, DXGI_FORMAT_UNKNOWN, false};
	DX12ComputeBufferSnapshot input;
	if (reuse) {
		if (const auto *cached = FindRecordingIaSample(list, key)) {
			input = *cached;
			DX12_PROF_COUNT("Rm.DrawVertexSampleReused");
		}
	}
	if (!input.resource) {
		DX12BufferResourceSummary source{};
		D3D12_RESOURCE_STATES readState{};
		if (reuse && view.StrideInBytes && !(view.BufferLocation % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) &&
			DX12ResolveTrackedBufferResourceByGpuVa(view.BufferLocation, view.SizeInBytes, &source) &&
			source.resource && source.viewSize >= view.SizeInBytes && !(source.resourceOffset % view.StrideInBytes) &&
			!(source.resourceDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
			GetBufferCopyState(list, source, readState, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, true)) {
			input.resource.Attach(DX12AcquireTrackedViewResource(source.resource, source.resourceGeneration));
			if (input.resource) {
				input.resourceOffset = source.resourceOffset;
				input.readState = readState;
				DX12_PROF_COUNT("Rm.DirectDrawVertexStreamsBound");
			}
		}
		input.byteWidth = view.SizeInBytes;
		input.stride = layout.stride;
		input.format = layout.format;
		if (!input.resource) {
			input.resource = DX12SampleDrawVertexRows(device, list, view);
			if (!input.resource)
				return false;
			if (reuse)
				SaveRecordingIaSample(list, key, source, input);
		}
		Retain(list, session, input.resource.Get());
	}
	gResourceAliases.Remove(destination);
	session.snapshots.insert_or_assign(SnapshotKey(destination), std::move(input));
	return true;
}

bool DX12CaptureCustomComputeIndices(ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, UINT firstIndex, UINT indexCount,
	DX12CustomComputeSession &session, Bunny::ResourceCopyAdmission *admission, bool typed, bool reuse)
{
	auto *list = commandList ? FindBufferCopyList(commandList) : nullptr;
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	if (!state || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !state->ia.hasIndexBuffer ||
		destination.empty() || !indexCount)
		return false;
	const auto &ib = state->ia.indexBuffer;
	const UINT indexBytes = ib.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
	const UINT available = migoto::IndexCount(ib.SizeInBytes, 0, ib.Format);
	if (!ib.BufferLocation || firstIndex > available || indexCount > available - firstIndex ||
		(admission && !admission->Enter()))
		return false;

	DX12ComputeBufferSnapshot input;
	const UINT64 firstByte = UINT64{firstIndex} * indexBytes;
	const UINT64 byteCount = UINT64{indexCount} * indexBytes;
	const DX12RecordingBufferSnapshots::IaSampleKey key{ib.BufferLocation + firstByte, byteCount, 0, ib.Format, typed};
	if (reuse) {
		if (const auto *cached = FindRecordingIaSample(list, key)) {
			gResourceAliases.Remove(destination);
			session.snapshots.insert_or_assign(SnapshotKey(destination), *cached);
			DX12_PROF_COUNT("Rm.DrawIndexSampleReused");
			return true;
		}
	}
	const UINT viewStride = typed ? indexBytes : sizeof(UINT);
	const UINT viewAlignment = typed ? indexBytes : D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
	input.stride = sizeof(UINT);
	input.format = typed ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_TYPELESS;
	DX12BufferResourceSummary source;
	D3D12_RESOURCE_STATES readState{};
	if (byteCount % viewStride || (ib.BufferLocation + firstByte) % viewAlignment) {
		DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedAlignment");
	} else if (!DX12ResolveTrackedBufferResourceByGpuVa(ib.BufferLocation + firstByte, byteCount, &source) ||
		!source.resource) {
		DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedAllocation");
	} else if (source.resourceOffset % viewAlignment) {
		DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedAlignment");
	} else if (source.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) {
		DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedFlags");
	} else if (!GetBufferCopyState(list, source, readState, D3D12_RESOURCE_STATE_INDEX_BUFFER, true)) {
		DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedState");
	} else {
		input.resource.Attach(DX12AcquireTrackedViewResource(source.resource, source.resourceGeneration));
		if (input.resource) {
			input.byteWidth = byteCount;
			input.resourceOffset = source.resourceOffset;
			input.readState = readState;
			if (typed) {
				input.stride = indexBytes;
				input.format = ib.Format;
			}
			DX12_PROF_COUNT("Rm.DrawIndexStreamsBound");
		} else {
			DX12_PROF_COUNT("Rm.DrawIndexBorrowRejectedLifetime");
		}
	}
	if (!input.resource) {
		Microsoft::WRL::ComPtr<ID3D12Device> device;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
			return false;
		input.resource = DX12SampleDrawIndices(device.Get(), list, firstIndex, indexCount);
		input.byteWidth = UINT64{indexCount} * sizeof(UINT);
		if (!input.resource)
			return false;
		if (reuse)
			SaveRecordingIaSample(list, key, source, input);
	}
	Retain(list, session, input.resource.Get());
	gResourceAliases.Remove(destination);
	session.snapshots.insert_or_assign(SnapshotKey(destination), std::move(input));
	return true;
}

bool DX12CopyCustomComputeNativePalette(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, const D3D12_VERTEX_BUFFER_VIEW &view,
	DX12CustomComputeSession &session, bool recording, bool previousFrame, Bunny::ResourceCopyAdmission *admission, bool peer)
{
	auto *list = FindBufferCopyList(commandList);
	const auto properties = DX12MatchFormatSnapshot();
	DX12NativeDrawPaletteUpload upload;
	if (!list || destination.empty() || !DX12AcquireNativeDrawPalette(device, view, &upload, previousFrame, list, peer))
		return false;
	const DX12ComputeBufferSnapshot input{upload.resource, upload.byteWidth, upload.stride, DXGI_FORMAT_UNKNOWN};
	if (admission && !admission->Enter())
		return false;
	const auto layout = DeclaredLayout(destination, {input.format, input.stride});
	if (!layout.stride || upload.byteWidth % layout.stride)
		return false;
	const auto readState = upload.gpuRecording ?
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE :
		D3D12_RESOURCE_STATE_GENERIC_READ;
	if (upload.gpuSlot)
		Retain(list, session, upload.gpuSlot.Get());
	if (upload.resourceOffset % layout.stride) {
		return RecordBufferSnapshot(device, list, destination, input, upload.resourceOffset,
			readState, layout, session, recording);
	}

	// Both the append-only upload slice and the GPU snapshot can be read directly.
	auto *snapshots = recording ? RecordingSnapshots(list, true) : nullptr;
	if (recording && !snapshots)
		return false;
	const auto key = SnapshotKey(destination);
	DX12ComputeBufferSnapshot slice{
		std::move(upload.resource), upload.byteWidth, layout.stride, layout.format, upload.resourceOffset,
		!upload.gpuRecording, readState, std::move(upload.gpuSlot)};
	slice.matchFormat = UINT32_MAX;
	Retain(list, session, slice.resource.Get());
	if (snapshots)
		snapshots->buffers.insert_or_assign(key, slice);
	session.snapshots.insert_or_assign(key, std::move(slice));
	if (properties)
		properties->SetMatchFormat(destination, UINT32_MAX);
	gResourceAliases.Remove(destination);
	DX12_PROF_COUNT("NativePaletteDirectView");
	return true;
}

void DX12PublishFrameBuffer(ID3D12Device *device, UINT64 reloadGeneration, LONG present,
	DX12FrameBufferSource source, const std::wstring &name, const std::wstring &previousName,
	const DX12ComputeBufferSnapshot &snapshot)
{
	if (name.empty() && previousName.empty())
		return;
	FrameBufferEntry entry{source, device ? DX12Wrapper::Unwrap(device) : nullptr, {}};
	if (source.allocation && entry.device && snapshot.immutableUpload && snapshot.resource && snapshot.byteWidth && snapshot.stride &&
		snapshot.byteWidth % snapshot.stride == 0) {
		const auto desc = snapshot.resource->GetDesc();
		D3D12_HEAP_PROPERTIES properties{};
		D3D12_HEAP_FLAGS flags{};
		ComPtr<ID3D12Device> owner;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && snapshot.resourceOffset <= desc.Width &&
			snapshot.byteWidth <= desc.Width - snapshot.resourceOffset &&
			SUCCEEDED(snapshot.resource->GetHeapProperties(&properties, &flags)) && IsUploadHeap(properties.Type) &&
			SUCCEEDED(snapshot.resource->GetDevice(IID_PPV_ARGS(&owner))) && DX12Wrapper::Unwrap(owner.Get()) == entry.device)
			entry.view = snapshot;
	}
	std::unique_lock lock(frameBuffers.mutex);
	if (present != DX12RuntimeState::GetPresentCount() || reloadGeneration != DX12ModGetReloadGenerationFast())
		return;
	const LONG lastPresent = frameBuffers.publishedPresent.load(std::memory_order_relaxed);
	if (present != lastPresent || reloadGeneration != frameBuffers.reloadGeneration) {
		frameBuffers.previous.clear();
		if (reloadGeneration == frameBuffers.reloadGeneration && static_cast<INT64>(lastPresent) + 1 == present)
			frameBuffers.previous.swap(frameBuffers.current);
		frameBuffers.current.clear();
		frameBuffers.named.clear();
		frameBuffers.reloadGeneration = reloadGeneration;
	}
	const auto set = [&](const std::wstring &destination, const FrameBufferEntry &input) {
		if (destination.empty())
			return;
		const auto [found, inserted] = frameBuffers.named.try_emplace(SnapshotKey(destination), input);
		if (!inserted) {
			// A name that received several different sources is ambiguous for this frame.
			if (found->second.source == input.source && found->second.device == input.device)
				found->second = input;
			else
				found->second = {};
		}
	};
	set(name, entry);
	if (!previousName.empty()) {
		FrameBufferEntry history{source, entry.device, {}};
		const auto last = frameBuffers.previous.find(source);
		if (entry.view.resource && last != frameBuffers.previous.end() && last->second.device == entry.device &&
			last->second.view.byteWidth == entry.view.byteWidth && last->second.view.stride == entry.view.stride &&
			last->second.view.format == entry.view.format)
			history.view = last->second.view;
		set(previousName, history);
		if (!entry.view.resource)
			frameBuffers.current.erase(source);
		else if (frameBuffers.current.size() < 512 || frameBuffers.current.contains(source))
			frameBuffers.current.insert_or_assign(source, std::move(entry));
	}
	frameBuffers.publishedPresent.store(present, std::memory_order_release);
}

void DX12ClearFrameBufferSnapshots()
{
	std::unique_lock lock(frameBuffers.mutex);
	frameBuffers.publishedPresent.store(-1, std::memory_order_release);
	frameBuffers.named.clear();
	frameBuffers.current.clear();
	frameBuffers.previous.clear();
}

bool DX12CopyCustomComputeConstantBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &destination, Bunny::CommandListShaderStage stage, UINT slot,
	DX12CustomComputeSession &session, bool recording, Bunny::ResourceCopyAdmission *admission,
	const migoto::BufferRegion *region, bool copyDesc)
{
	using Stage = Bunny::CommandListShaderStage;
	auto *list = FindBufferCopyList(commandList);
	if (!device || !list || destination.empty() || stage == Stage::Unknown)
		return false;
	const bool compute = stage == Stage::Compute;
	const auto visibility = compute ? D3D12_SHADER_VISIBILITY_ALL : DX12ShaderStageAccess(stage).first;
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	if (!DX12BindingTracker::GetCurrentShaderResourceBindings(
			list, compute, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, &bindings))
		return false;
	UINT64 address = 0;
	UINT size = 0;
	for (const auto &binding : bindings) {
		if (binding.shaderRegister != slot || binding.registerSpace != 0 ||
			(binding.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && binding.shaderVisibility != visibility))
			continue;
		if (binding.rootDescriptor && binding.gpuVirtualAddress) {
			DX12BufferResourceSummary rootSummary;
			if (!DX12ResolveTrackedBufferResourceByGpuVa(binding.gpuVirtualAddress, 1, &rootSummary) || !rootSummary.resource)
				return false;
			address = binding.gpuVirtualAddress;
			const UINT64 totalW = rootSummary.hasResourceDesc ? rootSummary.resourceDesc.Width : rootSummary.resource->GetDesc().Width;
			const UINT64 avail = rootSummary.resourceOffset < totalW ? (totalW - rootSummary.resourceOffset) : 0;
			size = static_cast<UINT>((std::min)(avail, UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16}));
			break;
		}
		const auto &descriptor = binding.descriptor;
		if (binding.rootDescriptor || !binding.hasDescriptor ||
			!descriptor.gpuVirtualAddress || !descriptor.cbvSize)
			return false;
		if (address && (address != descriptor.gpuVirtualAddress || size != descriptor.cbvSize))
			return false;
		address = descriptor.gpuVirtualAddress;
		size = descriptor.cbvSize;
	}
	DX12BufferResourceSummary source;
	D3D12_RESOURCE_STATES sourceState{};
	if (!address || !DX12ResolveTrackedBufferResourceByGpuVa(address, size, &source) ||
		!source.resource || source.viewSize < size || (!copyDesc && !GetBufferCopyState(list, source, sourceState)))
		return false;
	DX12ComputeBufferSnapshot input{source.resource, size, 16, DXGI_FORMAT_R32G32B32A32_FLOAT};
	if (region) {
		input.byteWidth = source.hasResourceDesc ? source.resourceDesc.Width : source.resource->GetDesc().Width;
		return RecordRegionSnapshot(device, list, destination, input, sourceState, {input.format, input.stride},
			*region, session, admission, recording, copyDesc);
	}
	return RecordBufferSnapshot(device, list, destination, input, source.resourceOffset,
		sourceState, {input.format, input.stride}, session, recording, admission, 0, copyDesc);
}

inline bool HasAnyBufferSnapshotsFast(const DX12RecordingBufferSnapshots *recording,
	const DX12CustomComputeSession *session) noexcept
{
	if (session && !session->snapshots.empty())
		return true;
	if (recording && !recording->buffers.empty())
		return true;
	if (persistentCopySnapshots.count.load(std::memory_order_acquire) != 0)
		return true;
	const LONG published = frameBuffers.publishedPresent.load(std::memory_order_acquire);
	return published >= 0 && published == DX12RuntimeState::GetPresentCount();
}

bool DX12ForgetRecordingBufferSnapshot(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, bool normalized)
{
	DX12RecordingBufferSnapshots *recording = nullptr;
	if (commandList) {
		auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
		recording = RecordingSnapshots(list, false);
	}
	const bool hasRec = recording && !recording->buffers.empty();
	const bool hasFrame = frameBuffers.publishedPresent.load(std::memory_order_acquire) >= 0;
	const bool hasPersist = persistentCopySnapshots.count.load(std::memory_order_acquire) != 0;
	if (!hasRec && !hasFrame && !hasPersist)
		return false;
	const std::wstring keyStorage = normalized ? std::wstring{} : SnapshotKey(name);
	const std::wstring &key = normalized ? name : keyStorage;
	bool erased = false;
	if (hasRec)
		erased |= recording->buffers.erase(key) != 0;
	if (hasFrame) {
		std::unique_lock lock(frameBuffers.mutex);
		erased |= frameBuffers.named.erase(key) != 0;
	}
	if (hasPersist) {
		std::unique_lock lock(persistentCopySnapshots.mutex);
		if (persistentCopySnapshots.named.erase(key) != 0) {
			erased = true;
			persistentCopySnapshots.count.store(persistentCopySnapshots.named.size(), std::memory_order_release);
		}
	}
	return erased;
}

bool DX12NamedBufferReferenceExists(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session, bool *nullSource)
{
	if (nullSource)
		*nullSource = false;
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *recording = RecordingSnapshots(list, false);
	const bool checkSnapshots = HasAnyBufferSnapshotsFast(recording, session);
	const bool checkWrittenTex = session && !session->writtenTextures.empty();
	std::wstring key;
	if (checkSnapshots || checkWrittenTex)
		key = SnapshotKey(name);
	if (checkSnapshots) {
		DX12ComputeBufferSnapshot frameSnapshot;
		if (const auto *snapshot = FindInputBufferSnapshot(device, recording, key, session, frameSnapshot)) {
			// A device mismatch leaves frameSnapshot empty. Only local or recorded copies publish null.
			if (nullSource)
				*nullSource = !snapshot->resource && snapshot != &frameSnapshot;
			return bool(snapshot->resource);
		}
	}
	if (DX12FindWrittenComputeBuffer(session, name) || (checkWrittenTex && session->writtenTextures.contains(key)) ||
		EnsureLoadedResourceForCommandList(device, name))
		return true;
	if (nullSource)
		*nullSource = FailedBufferWithoutAllocation(name, DX12ModGetReloadGenerationFast());
	return false;
}

bool DX12HasInputBufferSnapshot(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *recording = RecordingSnapshots(list, false);
	if (!HasAnyBufferSnapshotsFast(recording, session))
		return false;
	DX12ComputeBufferSnapshot frameSnapshot;
	// A null snapshot masks the resident resource just as a successful copy does.
	return FindInputBufferSnapshot(nullptr, recording, SnapshotKey(name), session, frameSnapshot) != nullptr;
}

bool DX12TryGetInputBufferSnapshot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session, DX12ComputeBufferSnapshot &outSnapshot,
	bool *nullMasked)
{
	if (nullMasked)
		*nullMasked = false;
	auto *list = commandList
		? static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList))
		: nullptr;
	const auto resolvedName = gResourceAliases.HasAny() ? gResourceAliases.Resolve(name) : name;
	if (MigotoIniCommandListUtils::EqualsI(resolvedName, L"null")) {
		if (nullMasked)
			*nullMasked = true;
		return false;
	}
	const auto *recording = RecordingSnapshots(list, false);
	if (!HasAnyBufferSnapshotsFast(recording, session))
		return false;
	const auto key = SnapshotKey(resolvedName);
	if (const auto *copy = FindBufferSnapshot(recording, key, session)) {
		if (copy->resource) {
			outSnapshot = *copy;
			return true;
		}
		if (nullMasked)
			*nullMasked = true;
		return false;
	}
	const void *clId = list ? PreSkinCommandListIdentity(list) : nullptr;
	if (clId && FindPersistentCopySnapshot(device, key, clId, false, outSnapshot, true) && outSnapshot.resource)
		return true;
	DX12ComputeBufferSnapshot frameSnapshot;
	if (const auto *copy = FindInputBufferSnapshot(device, nullptr, key, nullptr, frameSnapshot);
		copy && copy->resource) {
		outSnapshot = *copy;
		return true;
	}
	return false;
}

UINT64 DX12CustomComputeBufferSnapshotSize(ID3D12GraphicsCommandList *commandList,
	const std::wstring &name, const DX12CustomComputeSession *session)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *recording = RecordingSnapshots(list, false);
	if (HasAnyBufferSnapshotsFast(recording, session)) {
		DX12ComputeBufferSnapshot frameSnapshot;
		const auto *copy = FindInputBufferSnapshot(nullptr, recording, SnapshotKey(name), session, frameSnapshot);
		if (copy)
			return copy->resource ? copy->byteWidth : 0;
	}
	const auto *buffer = DX12FindComputeVertexBuffer(list, session, name);
	return buffer ? buffer->view.byteWidth : 0;
}

DX12RecordingComputeBuffer *DX12FindWrittenComputeBuffer(
	const DX12CustomComputeSession *session, const std::wstring &name)
{
	if (!session || session->writtenBuffers.empty())
		return nullptr;
	const auto resource = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
	const auto key = SnapshotKey(gResourceAliases.HasAny() ? gResourceAliases.Resolve(resource) : resource);
	const auto it = session->writtenBuffers.find(key);
	return it == session->writtenBuffers.end() ? nullptr : it->second.get();
}

DX12RecordingComputeBuffer *DX12FindComputeVertexBuffer(ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name)
{
	if (auto *written = DX12FindWrittenComputeBuffer(session, name))
		return written;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->recordingComputeResources || state->recordingComputeResources->buffers.empty())
		return nullptr;
	const auto resource = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(name);
	const auto key = SnapshotKey(gResourceAliases.HasAny() ? gResourceAliases.Resolve(resource) : resource);
	const auto *buffer = FindPublishedRecordingBuffer(*state->recordingComputeResources, key);
	return buffer ? buffer->get() : nullptr;
}

DX12GpuDrawGate DX12CaptureGpuDrawGate(ID3D12GraphicsCommandList *commandList,
	DX12CustomComputeSession &session, const std::wstring &name)
{
	auto *list = commandList ? FindBufferCopyList(commandList) : nullptr;
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	const auto key = SnapshotKey(DX12ComputeResourceRef::Capture(name).name);
	const auto entry = session.writtenBuffers.find(key);
	if (entry == session.writtenBuffers.end() || !entry->second->unconditionalWrite ||
		FindBufferSnapshot(RecordingSnapshots(list, false), key, &session))
		return {};
	const auto &written = entry->second;
	auto *storage = RecordingResources(list);
	if (!storage)
		return {};
	DX12InternalReplayScope replay;
	DX12ComputeBufferSource source{written->view, written->state};
	source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
	DX12IndirectCommand::Draw captured;
	// The argument page supplies aligned, fence-retained 16-byte windows in
	// INDIRECT_ARGUMENT, which shares the D3D12 PREDICATION state.
	{
		const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModGateCopy, name);
		if (!storage->drawArguments.Capture(list, std::move(source), 0, sizeof(D3D12_DRAW_ARGUMENTS), captured))
			return {};
	}
	Retain(list, session, written->view.resource.Get());
	Retain(list, session, captured.arguments.Get());
	return {std::move(captured.arguments), captured.offset};
}

static std::shared_ptr<const DX12IndirectCommand::Draw> CaptureIndirectDrawFromResolvedSource(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session,
	DX12ComputeBufferSource source, UINT byteOffset, bool indexed, std::optional<UINT> maxCount)
{
	const UINT stride = indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : sizeof(D3D12_DRAW_ARGUMENTS);
	const UINT countBytes = maxCount ? sizeof(UINT) : 0;
	const UINT count = maxCount.value_or(1);
	if (!count || count > (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - countBytes) / stride || !source.view.resource)
		return {};
	const UINT argumentBytes = stride * count;
	auto *storage = RecordingResources(list);
	if (!storage)
		return {};
	auto &signature = indexed ? storage->indexedDrawSignature : storage->drawSignature;
	if (!signature) {
		signature = DX12IndirectCommand::CreateSignature(device,
			indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, stride);
		if (!signature)
			return {};
	}
	auto draw = std::make_shared<DX12IndirectCommand::Draw>();
	draw->signature = signature;
	if (indexed && !storage->indexedDrawBounds) {
		ComPtr<ID3D12Device> native;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&native))))
			return {};
		storage->indexedDrawBounds = DX12IndexedDrawBounds::ForDevice(native.Get());
		if (!storage->indexedDrawBounds)
			return {};
	}
	if (indexed)
		draw->bounds = storage->indexedDrawBounds;
	DX12InternalReplayScope replay;
	ID3D12Resource *sourceRes = source.view.resource.Get();
	source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
	auto &page = indexed ? storage->indexedDrawArguments : storage->drawArguments;
	if (!page.Capture(list, std::move(source), byteOffset, argumentBytes + countBytes, *draw, indexed && !maxCount))
		return {};
	if (indexed) {
		Retain(list, session, draw->bounds->pipeline.Get());
		Retain(list, session, draw->bounds->root.Get());
	}
	draw->maxCount = count;
	if (maxCount)
		draw->countOffset = draw->offset + argumentBytes;
	Retain(list, session, sourceRes);
	Retain(list, session, draw->arguments.Get());
	Retain(list, session, draw->signature.Get());
	return draw;
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDrawFromSnapshot(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session, const DX12ComputeBufferSnapshot &sourceSnapshot,
	UINT byteOffset, bool indexed, std::optional<UINT> maxCount)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !sourceSnapshot.resource)
		return {};
	DX12ComputeBufferSource source{
		sourceSnapshot,
		sourceSnapshot.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : sourceSnapshot.readState
	};
	return CaptureIndirectDrawFromResolvedSource(device, list, session, std::move(source), byteOffset, indexed, maxCount);
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDraw(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session, const std::wstring &name,
	UINT byteOffset, bool indexed, std::optional<UINT> maxCount)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return {};
	const auto resolvedRef = DX12ComputeResourceRef::Capture(name);
	const auto key = SnapshotKey(resolvedRef.name);
	DX12ComputeBufferSource source{};
	const auto entry = session.writtenBuffers.find(key);
	if (entry != session.writtenBuffers.end()) {
		if (!entry->second->unconditionalWrite ||
			FindBufferSnapshot(RecordingSnapshots(list, false), key, &session))
			return {};
		source = { entry->second->view, entry->second->state };
	} else {
		DX12ComputeBufferSnapshot localView;
		bool publishToLaterDraws = false;
		bool fullWrite = false;
		if (RecordingBufferLayout(resolvedRef.name, true, localView, publishToLaterDraws, fullWrite)) {
			const auto *st = DX12CommandListRuntime::GetStatePtrFast(list);
			const auto *published = (publishToLaterDraws && st && st->recordingComputeResources) ?
				FindPublishedRecordingBuffer(*st->recordingComputeResources, key) : nullptr;
			if (!published || !*published)
				return {};
			source = { (*published)->view, (*published)->state };
		} else {
			if (!ResolveComputeBufferSource(device, resolvedRef.name, RecordingSnapshots(list, false), session, source) ||
				!source.view.resource)
				return {};
		}
	}
	return CaptureIndirectDrawFromResolvedSource(device, list, session, std::move(source), byteOffset, indexed, maxCount);
}

static std::shared_ptr<const DX12IndirectCommand::Draw> CaptureIndirectDispatchFromResolvedSource(
	ID3D12Device *device, ID3D12GraphicsCommandList *list, DX12CustomComputeSession &session,
	DX12ComputeBufferSource source, UINT byteOffset)
{
	if (!device || !list || !source.view.resource)
		return {};
	auto *storage = RecordingResources(list);
	if (!storage)
		return {};
	auto signature = DX12GetComputeDispatchSignature(device);
	if (!signature)
		return {};
	auto dispatch = std::make_shared<DX12IndirectCommand::Draw>();
	dispatch->signature = signature;
	DX12InternalReplayScope replay;
	ID3D12Resource *sourceRes = source.view.resource.Get();
	source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
	if (!storage->drawArguments.Capture(list, std::move(source), byteOffset, sizeof(D3D12_DISPATCH_ARGUMENTS), *dispatch, false))
		return {};
	dispatch->maxCount = 1;
	Retain(list, session, sourceRes);
	Retain(list, session, dispatch->arguments.Get());
	Retain(list, session, dispatch->signature.Get());
	return dispatch;
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDispatchFromSnapshot(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session, const DX12ComputeBufferSnapshot &sourceSnapshot,
	UINT byteOffset)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list || (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
		!sourceSnapshot.resource)
		return {};
	DX12ComputeBufferSource source{
		sourceSnapshot,
		sourceSnapshot.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : sourceSnapshot.readState
	};
	return CaptureIndirectDispatchFromResolvedSource(device, list, session, std::move(source), byteOffset);
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureIndirectDispatch(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session, const std::wstring &name,
	UINT byteOffset)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!list || (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
		return {};
	const auto resolvedRef = DX12ComputeResourceRef::Capture(name);
	const auto key = SnapshotKey(resolvedRef.name);
	DX12ComputeBufferSource source{};
	const auto entry = session.writtenBuffers.find(key);
	if (entry != session.writtenBuffers.end()) {
		if (!entry->second->unconditionalWrite ||
			FindBufferSnapshot(RecordingSnapshots(list, false), key, &session))
			return {};
		source = { entry->second->view, entry->second->state };
	} else {
		DX12ComputeBufferSnapshot localView;
		bool publishToLaterDraws = false;
		bool fullWrite = false;
		if (RecordingBufferLayout(resolvedRef.name, true, localView, publishToLaterDraws, fullWrite)) {
			const auto *st = DX12CommandListRuntime::GetStatePtrFast(list);
			const auto *published = (publishToLaterDraws && st && st->recordingComputeResources) ?
				FindPublishedRecordingBuffer(*st->recordingComputeResources, key) : nullptr;
			if (!published || !*published)
				return {};
			source = { (*published)->view, (*published)->state };
		} else {
			if (!ResolveComputeBufferSource(device, resolvedRef.name, RecordingSnapshots(list, false), session, source) ||
				!source.view.resource)
				return {};
		}
	}
	return CaptureIndirectDispatchFromResolvedSource(device, list, session, std::move(source), byteOffset);
}

std::shared_ptr<const DX12IndirectCommand::Draw> DX12CaptureDrawAuto(ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList, DX12CustomComputeSession &session,
	D3D12_GPU_VIRTUAL_ADDRESS vb0Va, UINT vb0Size, UINT vb0Stride)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!device || !list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !vb0Va || !vb0Stride || vb0Size < vb0Stride)
		return {};
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	ComPtr<ID3D12Resource> counterRes;
	UINT64 counterOffset = 0;
	D3D12_RESOURCE_STATES counterState = D3D12_RESOURCE_STATE_STREAM_OUT;
	if (state) {
		if (const auto it = state->soFilledSizeByBufferVa.find(vb0Va); it != state->soFilledSizeByBufferVa.end() && it->second) {
			DX12BufferResourceSummary summary{};
			if (DX12ResolveTrackedBufferResourceByGpuVa(it->second, sizeof(UINT64), &summary) && summary.resource) {
				counterRes = summary.resource;
				counterOffset = summary.resourceOffset;
				D3D12_RESOURCE_STATES trackedState = D3D12_RESOURCE_STATE_STREAM_OUT;
				bool stateKnown = false, barrierTracked = false;
				if (DX12GetResourceCurrentState(counterRes.Get(), &trackedState, &stateKnown, &barrierTracked) &&
					stateKnown && barrierTracked)
					counterState = trackedState;
			}
		}
	}
	if (!counterRes) {
		if (!DX12FindNamedStreamOutputCounter(vb0Va, counterRes, counterOffset))
			return {};
		counterState = D3D12_RESOURCE_STATE_STREAM_OUT;
	}
	auto *storage = RecordingResources(list);
	if (!storage)
		return {};
	if (!storage->drawSignature) {
		storage->drawSignature = DX12IndirectCommand::CreateSignature(device,
			D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS));
		if (!storage->drawSignature)
			return {};
	}
	if (!storage->drawAutoBuilder) {
		ComPtr<ID3D12Device> native;
		if (FAILED(list->GetDevice(IID_PPV_ARGS(&native))))
			return {};
		storage->drawAutoBuilder = DX12DrawAutoBuilder::ForDevice(native.Get());
		if (!storage->drawAutoBuilder)
			return {};
	}
	auto draw = std::make_shared<DX12IndirectCommand::Draw>();
	draw->signature = storage->drawSignature;
	draw->maxCount = 1;
	if (!storage->drawArguments.AllocateUav(list, sizeof(D3D12_DRAW_ARGUMENTS), *draw))
		return {};
	auto prep = std::make_shared<DX12IndirectCommand::DrawAutoPrepare>();
	prep->counterResource = counterRes;
	prep->counterOffset = counterOffset;
	prep->counterState = counterState;
	prep->stride = vb0Stride;
	prep->maxVertices = vb0Size / vb0Stride;
	prep->builder = storage->drawAutoBuilder;
	draw->drawAuto = std::move(prep);
	Retain(list, session, counterRes.Get());
	Retain(list, session, draw->arguments.Get());
	Retain(list, session, draw->signature.Get());
	Retain(list, session, storage->drawAutoBuilder->root.Get());
	Retain(list, session, storage->drawAutoBuilder->pipeline.Get());
	return draw;
}

bool DX12ResolveIndirectSourceSlot(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	const Bunny::CommandListTarget &target, const DX12ThisTargetInfo *thisInfo,
	DX12ComputeBufferSnapshot &outSnapshot)
{
	outSnapshot = {};
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!device || !list)
		return false;
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto isResourceUpload = [](ID3D12Resource *res) {
		D3D12_HEAP_PROPERTIES p{};
		D3D12_HEAP_FLAGS f{};
		return res && SUCCEEDED(res->GetHeapProperties(&p, &f)) && IsUploadHeap(p.Type);
	};
	if (target.kind == Bunny::CommandListTargetKind::This) {
		if (!thisInfo || !thisInfo->resource || thisInfo->resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			return false;
		const auto desc = thisInfo->resource->GetDesc();
		outSnapshot.resource = thisInfo->resource;
		outSnapshot.resourceOffset = thisInfo->bufferOffset;
		outSnapshot.byteWidth = thisInfo->bufferBytes ?
			(std::min)(desc.Width - (std::min)(thisInfo->bufferOffset, desc.Width), thisInfo->bufferBytes) :
			(thisInfo->bufferOffset < desc.Width ? desc.Width - thisInfo->bufferOffset : 0);
		if (thisInfo->structureStride) {
			outSnapshot.stride = thisInfo->structureStride;
			outSnapshot.structureStride = thisInfo->structureStride;
		} else if (thisInfo->viewFormat == DXGI_FORMAT_R32_TYPELESS) {
			outSnapshot.stride = 4;
			outSnapshot.format = DXGI_FORMAT_R32_TYPELESS;
			outSnapshot.rawView = true;
		} else if (thisInfo->viewFormat != DXGI_FORMAT_UNKNOWN) {
			const UINT fs = migoto::DxgiFormatSize(thisInfo->viewFormat);
			outSnapshot.stride = fs ? fs : 4u;
			outSnapshot.format = thisInfo->viewFormat;
		} else {
			outSnapshot.stride = 4;
		}
		outSnapshot.immutableUpload = isResourceUpload(thisInfo->resource);
		D3D12_RESOURCE_STATES readState = thisInfo->hasFallbackState ?
			thisInfo->fallbackState : D3D12_RESOURCE_STATE_GENERIC_READ;
		if (outSnapshot.immutableUpload) {
			readState = D3D12_RESOURCE_STATE_GENERIC_READ;
		} else {
			auto *nativeRes = DX12WrapperRuntimeUtils::UnwrapResource(thisInfo->resource);
			bool resolvedTrackedState = false;
			if (runtime) {
				if (const auto known = runtime->computeBufferStates.find(nativeRes);
					known != runtime->computeBufferStates.end()) {
					readState = known->second.state;
					resolvedTrackedState = true;
				}
			}
			if (!resolvedTrackedState && thisInfo->descriptorSummary && thisInfo->descriptorSummary->hasCurrentState) {
				readState = static_cast<D3D12_RESOURCE_STATES>(thisInfo->descriptorSummary->currentState);
			}
		}
		outSnapshot.readState = readState;
		outSnapshot.writableRegionRef = !outSnapshot.immutableUpload &&
			(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
		return outSnapshot.byteWidth > 0;
	}
	if (target.kind == Bunny::CommandListTargetKind::IndexBuffer ||
		target.kind == Bunny::CommandListTargetKind::VertexBuffer ||
		target.kind == Bunny::CommandListTargetKind::StreamOutput) {
		if (!runtime)
			return false;
		D3D12_GPU_VIRTUAL_ADDRESS va = 0;
		UINT64 viewBytes = 0;
		D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_GENERIC_READ;
		if (target.kind == Bunny::CommandListTargetKind::IndexBuffer && runtime->ia.hasIndexBuffer) {
			va = runtime->ia.indexBuffer.BufferLocation;
			viewBytes = runtime->ia.indexBuffer.SizeInBytes;
			fallbackState = D3D12_RESOURCE_STATE_INDEX_BUFFER;
		} else if (target.kind == Bunny::CommandListTargetKind::VertexBuffer &&
			target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && runtime->ia.hasVertexBuffer[target.slot]) {
			va = runtime->ia.vertexBuffers[target.slot].BufferLocation;
			viewBytes = runtime->ia.vertexBuffers[target.slot].SizeInBytes;
			fallbackState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		} else if (target.kind == Bunny::CommandListTargetKind::StreamOutput &&
			target.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
			va = runtime->streamOutputViews[target.slot].BufferLocation;
			viewBytes = runtime->streamOutputViews[target.slot].SizeInBytes;
			fallbackState = D3D12_RESOURCE_STATE_STREAM_OUT;
		}
		DX12BufferResourceSummary summary{};
		if (!va || !DX12ResolveTrackedBufferResourceByGpuVa(va, 1, &summary) || !summary.resource)
			return false;
		const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : summary.resource->GetDesc().Width;
		const UINT64 avail = summary.resourceOffset < totalW ? totalW - summary.resourceOffset : 0;
		outSnapshot.resource = summary.resource;
		outSnapshot.resourceOffset = summary.resourceOffset;
		outSnapshot.byteWidth = viewBytes ? (std::min)(avail, viewBytes) : avail;
		outSnapshot.immutableUpload = summary.hasResourceHeapType ?
			IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType)) : isResourceUpload(summary.resource);
		outSnapshot.readState = ResolveLiveBoundResourceState(
			list, summary.resource, static_cast<D3D12_RESOURCE_STATES>(summary.currentState),
			summary.hasCurrentState, fallbackState, fallbackState);
		return outSnapshot.byteWidth > 0;
	}
	if (target.kind == Bunny::CommandListTargetKind::ConstantBuffer ||
		target.kind == Bunny::CommandListTargetKind::ShaderResource ||
		target.kind == Bunny::CommandListTargetKind::UnorderedAccessView) {
		const bool isCompute = target.stage == Bunny::CommandListShaderStage::Compute;
		const auto rangeType = target.kind == Bunny::CommandListTargetKind::ConstantBuffer ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			(target.kind == Bunny::CommandListTargetKind::UnorderedAccessView ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
		if (isCompute && computeResources) {
			if (const auto it = computeResources->find({ rangeType, target.slot }); it != computeResources->end()) {
				if (it->second.directRegion && it->second.directRegion->resource) {
					outSnapshot = *it->second.directRegion;
					return true;
				}
				if (!it->second.name.empty() && _wcsicmp(it->second.name.c_str(), L"null") != 0) {
					DX12ComputeBufferSource src{};
					if (session && ResolveComputeBufferSource(device, it->second.name, RecordingSnapshots(list, false), *session, src) && src.view.resource) {
						outSnapshot = std::move(src.view);
						outSnapshot.readState = src.state;
						return true;
					}
					if (const auto loaded = EnsureLoadedResourceForPreSkin(device, it->second.name); loaded && loaded->resource) {
						outSnapshot.resource = loaded->uavResource ? loaded->uavResource : loaded->resource;
						outSnapshot.byteWidth = loaded->uavResource ? loaded->uavByteWidth : loaded->byteWidth;
						outSnapshot.immutableUpload = !loaded->uavResource && isResourceUpload(loaded->resource);
						outSnapshot.readState = loaded->uavResource ? loaded->uavState : D3D12_RESOURCE_STATE_GENERIC_READ;
						return outSnapshot.byteWidth > 0;
					}
				}
			}
		}
		const auto [vis, deny] = isCompute ?
			std::pair<D3D12_SHADER_VISIBILITY, D3D12_ROOT_SIGNATURE_FLAGS>{ D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE } :
			DX12ShaderStageAccess(target.stage);
		const D3D12_RESOURCE_STATES fallbackState = rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
			(rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER :
			(isCompute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		if (!DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(list, isCompute, rangeType, target.slot, 0, &bindings, deny))
			return false;
		for (const auto &b : bindings) {
			if (!isCompute && b.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL && b.shaderVisibility != vis)
				continue;
			if (b.rootDescriptor && b.gpuVirtualAddress) {
				DX12BufferResourceSummary summary{};
				if (DX12ResolveTrackedBufferResourceByGpuVa(b.gpuVirtualAddress, 1, &summary) && summary.resource) {
					const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : summary.resource->GetDesc().Width;
					outSnapshot.resource = summary.resource;
					outSnapshot.resourceOffset = summary.resourceOffset;
					outSnapshot.byteWidth = summary.resourceOffset < totalW ? totalW - summary.resourceOffset : 0;
					outSnapshot.immutableUpload = summary.hasResourceHeapType ?
						IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType)) : isResourceUpload(summary.resource);
					outSnapshot.readState = ResolveLiveBoundResourceState(
						list, summary.resource, static_cast<D3D12_RESOURCE_STATES>(summary.currentState),
						summary.hasCurrentState, fallbackState, fallbackState);
					return outSnapshot.byteWidth > 0;
				}
			} else if (b.hasDescriptor && b.descriptor.resource &&
				b.descriptor.resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				const auto d = b.descriptor.resource->GetDesc();
				UINT64 off = b.descriptor.bufferViewOffset;
				UINT64 len = b.descriptor.bufferViewBytes ? b.descriptor.bufferViewBytes : b.descriptor.viewSize;
				if (!off && !len && b.descriptor.numElements) {
					const UINT stride = b.descriptor.structureByteStride ? b.descriptor.structureByteStride :
						(b.descriptor.viewFormat ? DX12PsoInputLayoutUtils::FormatSize(static_cast<DXGI_FORMAT>(b.descriptor.viewFormat)) : 4u);
					off = b.descriptor.firstElement * UINT64(stride);
					len = UINT64(b.descriptor.numElements) * UINT64(stride);
				}
				const UINT64 avail = off < d.Width ? d.Width - off : 0;
				outSnapshot.resource = b.descriptor.resource;
				outSnapshot.resourceOffset = off;
				outSnapshot.byteWidth = len ? (std::min)(avail, len) : avail;
				outSnapshot.immutableUpload = b.descriptor.hasResourceHeapType ?
					IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(b.descriptor.resourceHeapType)) : isResourceUpload(b.descriptor.resource);
				outSnapshot.readState = ResolveLiveBoundResourceState(
					list, b.descriptor.resource, static_cast<D3D12_RESOURCE_STATES>(b.descriptor.currentState),
					b.descriptor.hasCurrentState, fallbackState, fallbackState);
				return outSnapshot.byteWidth > 0;
			}
		}
	}
	return false;
}

bool DX12ExecuteCallerDispatchIndirect(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	DX12CustomComputeSession &session, const DX12DispatchSlotMap *callerResources, UINT64 generation,
	const std::wstring &namedResource, const DX12ComputeBufferSnapshot *explicitSource, UINT byteOffset)
{
	auto *list = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	if (!device || !list || (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
		return false;
	DX12ComputeBufferSource source{};
	{
		std::lock_guard bindingLock(gDX12ComputeBindingMutex);
		if (explicitSource && explicitSource->resource) {
			source = { *explicitSource, explicitSource->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : explicitSource->readState };
		} else if (!namedResource.empty()) {
			const auto resolved = gResourceAliases.HasAny() ? gResourceAliases.Resolve(namedResource) : namedResource;
			if (!ResolveComputeBufferSource(device, resolved, RecordingSnapshots(list, false), session, source))
				return false;
		} else {
			return false;
		}
	}
	source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
	auto *storage = RecordingResources(list);
	DX12GpuDispatchArguments arguments;
	if (!storage || !arguments.Prepare(device, std::move(source), byteOffset, storage->indirectArguments))
		return false;
	arguments.signature = DX12GetComputeDispatchSignature(device);
	if (!arguments.signature)
		return false;
	Retain(list, session, arguments.signature.Get());
	Retain(list, session, arguments.buffer.Get());
	Retain(list, session, arguments.copy.view.resource.Get());
	const auto issueIndirect = [&]() {
		DX12InternalReplayScope replay;
		arguments.Record(list);
		list->ExecuteIndirect(DX12WrapperRuntimeUtils::UnwrapCommandSignature(arguments.signature.Get()), 1,
			DX12WrapperRuntimeUtils::UnwrapResource(arguments.buffer.Get()), arguments.offset, nullptr, 0);
		arguments.Restore(list);
	};
	if (callerResources && !callerResources->empty()) {
		return DX12DispatchWithResourceBindings(device, list, *callerResources, session, generation, { 1, 1, 1 },
			[&](ID3D12CommandSignature *, ID3D12Resource *) { issueIndirect(); });
	}
	issueIndirect();
	return true;
}

bool DX12IndirectCommand::Draw::ValidateIndexRange(ID3D12GraphicsCommandList *commandList, UINT capacity) const
{
	if (!bounds || !capacity)
		return false;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	if (!state || !state->BoundPipeline() || !state->independentComputeAllowed || state->unknownIndirectRoots)
		return false;
	// Ordered graphics patches can own the current heaps. The guard uses root
	// descriptors only, before this draw's caller PSO/graphics patches are bound.
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope replay;
	auto *buffer = DX12WrapperRuntimeUtils::UnwrapResource(arguments.Get());
	auto barrier = Transition(buffer, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	native->ResourceBarrier(1, &barrier);
	bounds->Record(native, buffer, offset, capacity, maxCount, countOffset);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	native->ResourceBarrier(1, &barrier);
	saved.Restore(native);
	return true;
}

bool DX12IndirectCommand::Draw::PrepareDrawAuto(ID3D12GraphicsCommandList *commandList) const
{
	if (!drawAuto || !drawAuto->builder || !drawAuto->counterResource || !arguments)
		return false;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	if (!state || state->inRenderPass || !state->independentComputeAllowed || state->unknownIndirectRoots)
		return false;
	SavedComputeBindings saved(*state, SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope replay;
	auto *rawCounter = DX12WrapperRuntimeUtils::UnwrapResource(drawAuto->counterResource.Get());
	auto *rawArgs = DX12WrapperRuntimeUtils::UnwrapResource(arguments.Get());
	D3D12_RESOURCE_BARRIER enter[2]{};
	UINT enterCount = 0;
	if (drawAuto->counterState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
		enter[enterCount++] = Transition(rawCounter, drawAuto->counterState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	enter[enterCount++] = Transition(rawArgs, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	native->ResourceBarrier(enterCount, enter);
	drawAuto->builder->Record(native, rawCounter, drawAuto->counterOffset, rawArgs, offset, drawAuto->stride, drawAuto->maxVertices);
	for (UINT i = 0; i < enterCount; ++i)
		std::swap(enter[i].Transition.StateBefore, enter[i].Transition.StateAfter);
	native->ResourceBarrier(enterCount, enter);
	saved.Restore(native);
	return true;
}

void DX12IndirectCommand::Draw::Execute(ID3D12GraphicsCommandList *commandList) const
{
	DX12InternalReplayScope replay;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *buffer = DX12WrapperRuntimeUtils::UnwrapResource(arguments.Get());
	const UINT64 counts = countOffset ? countOffset : bounds ? offset + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : 0;
	native->ExecuteIndirect(DX12WrapperRuntimeUtils::UnwrapCommandSignature(signature.Get()), maxCount,
		buffer, offset, counts ? buffer : nullptr, counts);
}

namespace {

struct PreSkinBufferSrvMemoEntry
{
	UINT64 generation = 0;
	std::wstring name;
};

} // namespace

std::optional<DX12ComputeResourceRef> DX12ComputeResourceRef::CaptureSlot(D3D12_DESCRIPTOR_RANGE_TYPE type,
	const std::wstring &value, ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, bool unlessNull)
{
	auto reference = Capture(value);
	if (type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || !_wcsicmp(reference.view.c_str(), L"null"))
		return reference; // DX11 processes an explicit EMPTY before checking unless_null.
	if (session && (!session->snapshots.empty() || !session->writtenBuffers.empty())) {
		const auto key = SnapshotKey(reference.name);
		if (const auto it = session->snapshots.find(key); it != session->snapshots.end()) {
			if (it->second.resource)
				return reference;
			if (unlessNull)
				return {};
		}
		if (session->writtenBuffers.contains(key))
			return reference;
	}
	if (unlessNull) {
		const auto key = SnapshotKey(reference.name);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		DX12ComputeBufferSnapshot frameSnapshot;
		if (const auto *copy = FindInputBufferSnapshot(device, RecordingSnapshots(native, false), key, session, frameSnapshot)) {
			if (!copy->resource)
				return {};
			return reference;
		}
	}
	if (!unlessNull && session && session->preSkin) {
		static constexpr size_t kPreSkinBufferSrvMemoSlots = 64;
		static thread_local std::array<PreSkinBufferSrvMemoEntry, kPreSkinBufferSrvMemoSlots> bufferSrvMemo{};
		const UINT64 generation = DX12ModGetReloadGenerationFast();
		const size_t memoSlot = std::hash<std::wstring_view>{}(reference.name) & (kPreSkinBufferSrvMemoSlots - 1);
		auto &memo = bufferSrvMemo[memoSlot];
		if (memo.generation == generation && memo.name == reference.name)
			return reference;
		const auto source = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, reference.name, reference.texture);
		if (source == DX12NamedTextureResult::Resolved && !reference.texture)
			reference.name = L"null";
		else if (source == DX12NamedTextureResult::OtherResource && !reference.texture) {
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			if (generation == gReloadGeneration) {
				const auto configIt = gModResources.find(reference.name);
				if (configIt != gModResources.end() &&
					ResourceConfigLooksLikeBuffer(configIt->second) &&
					(!configIt->second.filename.empty() || !configIt->second.data.empty() ||
					 configIt->second.recordingComputeResource)) {
					memo.generation = generation;
					memo.name = reference.name;
				}
			}
			ReleaseSRWLockShared(&gModLock);
		}
		return reference;
	}
	const auto source = DX12DrawTextureCaptureUtils::ReadNamedView(device, list, session, reference.name, reference.texture);
	if (source == DX12NamedTextureResult::Resolved && !reference.texture)
		reference.name = L"null";
	if (unlessNull && (!reference.texture || source != DX12NamedTextureResult::Resolved)) {
		if (source != DX12NamedTextureResult::OtherResource)
			return {};
		const auto key = SnapshotKey(reference.name);
		if (!(session && (session->writtenTextures.contains(key) || session->writtenBuffers.contains(key))) &&
			!EnsureLoadedResourceForCommandList(device, reference.name))
			return {};
	}
	return reference;
}

static auto FindResourceDeclaration(const DX12CommandExecutionRuntimeSnapshot &config,
	const std::wstring &name, std::wstring_view iniNamespace)
{
	const auto scoped = Bunny::MigotoCommandListParserText::ResolveResourceReference(name, std::wstring(iniNamespace));
	auto entry = config.resourceProperties.find(SnapshotKey(scoped));
	if (entry == config.resourceProperties.end() && scoped != name)
		entry = config.resourceProperties.find(SnapshotKey(name));
	return entry;
}

bool DX12NamedResourceDeclared(const void *, const std::wstring &name, std::wstring_view iniNamespace, bool)
{
	const auto *config = LoadCommandExecutionRuntimeSnapshot();
	return config && FindResourceDeclaration(*config, name, iniNamespace) != config->resourceProperties.end();
}

bool DX12CpuResourceMatchFormatDeclared(const void *context, const std::wstring &name, std::wstring_view ns, bool matchFormatOnly)
{
	return matchFormatOnly && DX12NamedResourceDeclared(context, name, ns, true);
}

static float MatchFormatResult(uint32_t value)
{
	return value == UINT32_MAX ? ResourcePropertyResult::UNKNOWN : static_cast<float>(value);
}

std::optional<float> DX12CpuResourceMatchFormat(const void *, const std::wstring &name,
	std::wstring_view iniNamespace, migoto::ResourceProperty property)
{
	const auto *config = LoadCommandExecutionRuntimeSnapshot();
	if (property != migoto::ResourceProperty::MatchFormat || !config)
		return {};
	const auto entry = FindResourceDeclaration(*config, name, iniNamespace);
	if (entry == config->resourceProperties.end())
		return {};
	return MatchFormatResult(std::atomic_ref(entry->second.matchFormat).load(std::memory_order_relaxed));
}

uint32_t DX12NamedMatchFormat(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name)
{
	const auto config = DX12MatchFormatSnapshot();
	if (!config)
		return UINT32_MAX;
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	const auto *recording = RecordingSnapshots(native, false);
	if (HasAnyBufferSnapshotsFast(recording, session)) {
		DX12ComputeBufferSnapshot frame;
		if (const auto *copy = FindInputBufferSnapshot(device, recording, SnapshotKey(name), session, frame);
			copy && copy->resource && copy->matchFormat)
			return *copy->matchFormat;
	}
	return config->MatchFormat(name);
}

static float ResourceFormatResult(DXGI_FORMAT format)
{
	return format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_FORCE_UINT
		? ResourcePropertyResult::UNKNOWN : static_cast<float>(format);
}

static float BufferViewProperty(const DX12BufferProperties &buffer, migoto::ResourceProperty property)
{
	switch (property) {
	case migoto::ResourceProperty::ByteSize: return ResourcePropertyResult::BufferSize(buffer.byteWidth);
	case migoto::ResourceProperty::Stride: return buffer.stride ? static_cast<float>(buffer.stride) : ResourcePropertyResult::UNKNOWN;
	case migoto::ResourceProperty::Format: return ResourceFormatResult(buffer.format);
	case migoto::ResourceProperty::Offset:
	case migoto::ResourceProperty::MatchFormat:
	case migoto::ResourceProperty::SourceStride:
		return ResourcePropertyResult::UNKNOWN;
	default: return ResourcePropertyResult::NOT_A_TEXTURE;
	}
}

static uint32_t InferD3D11BindFlagsFromDesc(const D3D12_RESOURCE_DESC &desc, uint32_t extraFlags = 0)
{
	uint32_t flags = extraFlags;
	if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
		flags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
	if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
		flags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
	if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
		flags |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
	if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
		flags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
	return flags;
}

uint32_t DX12InferD3D11BindFlags(ID3D12Resource *resource, uint32_t extraFlags)
{
	if (!resource)
		return extraFlags;
	return InferD3D11BindFlagsFromDesc(resource->GetDesc(), extraFlags);
}

static uint32_t InferNamedConfigBindFlags(const Bunny::ResourceConfig &cfg)
{
	if (cfg.bindFlagsMask)
		return cfg.bindFlagsMask;
	uint32_t flags = static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
	const auto lowerType = Bunny::IniDocumentText::ToLower(Bunny::IniDocumentText::Trim(cfg.type));
	if (lowerType.starts_with(L"rw") || lowerType == L"appendstructuredbuffer" ||
		lowerType == L"consumestructuredbuffer" || cfg.modeUav || cfg.bufferUavBinding.value_or(false))
		flags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
	return flags;
}

static float DX12ResourceDescProperty(const D3D12_RESOURCE_DESC &desc, DXGI_FORMAT viewFormat,
	migoto::ResourceProperty property, UINT structureStride = 0)
{
	// A typed view can interpret a typeless allocation. Dimensions always describe the allocation.
	if (property == migoto::ResourceProperty::Format && viewFormat != DXGI_FORMAT_UNKNOWN)
		return ResourceFormatResult(viewFormat);
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		return BufferViewProperty({viewFormat, desc.Width, structureStride}, property);
	switch (property) {
	case migoto::ResourceProperty::Width: return static_cast<float>(desc.Width);
	case migoto::ResourceProperty::Height: return static_cast<float>(desc.Height);
	case migoto::ResourceProperty::ArraySize:
		return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
			? ResourcePropertyResult::NOT_A_TEXTURE : static_cast<float>(desc.DepthOrArraySize);
	case migoto::ResourceProperty::MipLevels: {
		if (desc.MipLevels)
			return static_cast<float>(desc.MipLevels);
		const unsigned volumeDepth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1;
		const auto largest = (std::max)({static_cast<unsigned>(desc.Width), desc.Height, volumeDepth});
		return static_cast<float>(std::bit_width(largest));
	}
	case migoto::ResourceProperty::Format: return ResourceFormatResult(desc.Format);
	case migoto::ResourceProperty::ByteSize:
	case migoto::ResourceProperty::Stride:
	case migoto::ResourceProperty::Offset: return ResourcePropertyResult::NOT_A_BUFFER;
	default: break;
	}
	return ResourcePropertyResult::UNKNOWN;
}

float DX12ViewProperty(ID3D12Resource *resource, DXGI_FORMAT viewFormat, migoto::ResourceProperty property, UINT structureStride)
{
	if (!resource) {
		if (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity)
			return 0.0f;
		if (property == migoto::ResourceProperty::SourceStride || property == migoto::ResourceProperty::MatchFormat)
			return ResourcePropertyResult::UNKNOWN;
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	if (property == migoto::ResourceProperty::Identity)
		return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(resource));
	if (property == migoto::ResourceProperty::BindFlags)
		return static_cast<float>(DX12InferD3D11BindFlags(resource));
	if (property == migoto::ResourceProperty::SourceStride)
		return ResourcePropertyResult::UNKNOWN;
	return DX12ResourceDescProperty(resource->GetDesc(), viewFormat, property, structureStride);
}

static UINT64 RootBufferRemainingBytes(const DX12BufferResourceSummary &allocation)
{
	if (!allocation.hasResourceDesc || allocation.resourceOffset >= allocation.resourceDesc.Width)
		return 0;
	return allocation.resourceDesc.Width - allocation.resourceOffset;
}

static bool CoversRawRootWindow(UINT64 byteWidth, UINT64 originalWindow)
{
	constexpr UINT elementBytes = sizeof(UINT);
	return originalWindow && byteWidth >= originalWindow && byteWidth % elementBytes == 0 && byteWidth / elementBytes <= UINT_MAX;
}

static float GpuAddressSrvProperty(D3D12_GPU_VIRTUAL_ADDRESS address, migoto::ResourceProperty property,
	const std::optional<DX12BufferProperties> &assignedBuffer = std::nullopt, ID3D12GraphicsCommandList *rootList = nullptr)
{
	if (!address) {
		if (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity)
			return 0.0f;
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	if (property == migoto::ResourceProperty::SourceStride)
		return ResourcePropertyResult::UNKNOWN;
	if (property != migoto::ResourceProperty::ByteSize &&
		property != migoto::ResourceProperty::BindFlags &&
		property != migoto::ResourceProperty::Identity)
		return BufferViewProperty({DXGI_FORMAT_UNKNOWN, 0}, property);
	DX12BufferResourceSummary allocation{};
	ComPtr<ID3D12Resource> root;
	if (rootList) {
		root = DX12AcquireObservedBuffer(nullptr, rootList, address, allocation);
		if (!root)
			return (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
				0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	} else if (!DX12ResolveTrackedBufferResourceByGpuVa(address, 1, &allocation)) {
		return (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
			0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	ID3D12Resource *res = root ? root.Get() : allocation.resource;
	if (property == migoto::ResourceProperty::Identity)
		return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(res));
	if (property == migoto::ResourceProperty::BindFlags)
		return static_cast<float>(DX12InferD3D11BindFlags(res, static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE)));
	const UINT64 originalWindow = RootBufferRemainingBytes(allocation);
	if (!originalWindow)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (assignedBuffer && CoversRawRootWindow(assignedBuffer->byteWidth, originalWindow))
		return ResourcePropertyResult::BufferSize(assignedBuffer->byteWidth);
	return ResourcePropertyResult::BufferSize(allocation.resourceDesc.Width);
}

static bool CompatibleCallerTextureFormat(DXGI_FORMAT assigned, DXGI_FORMAT original, bool write)
{
	return assigned == original || (!write && DX12TextureHashUtils::FormatsDifferOnlyBySrgb(assigned, original));
}

struct CallerTextureSource
{
	ID3D12Device *device;
	const DX12ComputeResourceRef &reference;
	const DX12CustomComputeSession *session;

	std::optional<float> Property(ID3D12GraphicsCommandList *list, const DX12SimulateContext &state, UINT slot,
		DescriptorRecord &original, migoto::ResourceProperty property) const
	{
		if (!DX12ComputeDescriptorTables::DescribeCallerView(original))
			return {};
		const auto dimension = static_cast<D3D_SRV_DIMENSION>(original.srv.ViewDimension);
		const ComputeBinding binding{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, false, false, dimension};
		ResolvedBinding replacement;
		DX12CapturedTextureReads reads;
		if (dimension == D3D_SRV_DIMENSION_BUFFER ||
			!ResolveTexture(device, list, state, binding, reference, session, DX12ModGetReloadGenerationFast(), reads, replacement) ||
			!CompatibleCallerTextureFormat(replacement.format, original.srv.Format, false))
			return {};
		return DX12ViewProperty(replacement.resource.Get(), replacement.format, property);
	}
};

float DX12NativeTexture2DSrvSummaryProperty(const DX12DescriptorSummary &summary, migoto::ResourceProperty property)
{
	const DXGI_FORMAT fmt = summary.viewFormat != 0
		? static_cast<DXGI_FORMAT>(summary.viewFormat)
		: summary.resourceDesc.Format;
	if (property == migoto::ResourceProperty::Identity)
		return summary.resource ? migoto::EncodePointerIdentity(summary.resource) : 0.0f;
	if (property == migoto::ResourceProperty::BindFlags)
		return static_cast<float>(InferD3D11BindFlagsFromDesc(summary.resourceDesc));
	if (property == migoto::ResourceProperty::SourceStride)
		return ResourcePropertyResult::UNKNOWN;
	return DX12ResourceDescProperty(summary.resourceDesc, fmt, property);
}

bool DX12ResolveBoundGraphicsSrvTableSlot(ID3D12GraphicsCommandList *list, const DX12SimulateContext *state,
	Bunny::CommandListShaderStage stage, UINT slot, UINT *outRootParam, UINT *outDescriptorOffset)
{
	if (!list || !state || !outRootParam || !outDescriptorOffset || stage == Bunny::CommandListShaderStage::Compute)
		return false;
	static thread_local std::vector<DX12CurrentShaderResourceBinding> tlBindings;
	tlBindings.clear();
	const auto *current = DX12FindObservedBinding(list, stage, slot, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, state, tlBindings);
	if (!current || current->rootDescriptor || current->rootParameterIndex >= MaxRootParameters)
		return false;
	*outRootParam = current->rootParameterIndex;
	*outDescriptorOffset = current->descriptorOffset;
	return true;
}

static float CurrentSrvPropertyWithState(const DX12SimulateContext *state, ID3D12GraphicsCommandList *list,
	Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property,
	std::optional<DX12BufferProperties> assignedBuffer, const CallerTextureSource *texture = nullptr)
{
	const float missingValue = (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
		0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	static thread_local std::vector<DX12CurrentShaderResourceBinding> tlBindings;
	tlBindings.clear();
	if (!state && list)
		state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto *current = DX12FindObservedBinding(list, stage, slot, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, state, tlBindings);
	if (!current)
		return missingValue;
	const auto &binding = *current;
	if (binding.rootDescriptor)
		return GpuAddressSrvProperty(binding.gpuVirtualAddress, property, assignedBuffer, list);
	if (!binding.hasDescriptor)
		return missingValue;
	const bool logicalSrvEnabled = DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorSrv);
	const bool nativePaletteEnabled = DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews);
	DescriptorRecord record;
	if (!logicalSrvEnabled || !DX12DescriptorHeapShadowUtils::FindLatestDescriptor(binding.descriptor.cpuHandle, &record)) {
		if (nativePaletteEnabled) {
			if (binding.descriptor.hasResourceDesc &&
				binding.descriptor.viewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
				return DX12NativeTexture2DSrvSummaryProperty(binding.descriptor, property);
			}
			DX12DescriptorSummary nativeDesc{};
			if (DX12FindNativeTexture2DSrv(binding.descriptor.cpuHandle, &nativeDesc) &&
				nativeDesc.hasResourceDesc) {
				return DX12NativeTexture2DSrvSummaryProperty(nativeDesc, property);
			}
		}
		if (!logicalSrvEnabled && DX12DescriptorHeapShadowUtils::FindLatestDescriptor(binding.descriptor.cpuHandle, &record)) {
			// Fall through to tracked non-Texture2D/static record if one exists.
		} else {
			return missingValue;
		}
	}
	// The physical replacement and its SRV must come from the same descriptor write.
	float result = missingValue;
	if (record.kindId == DescriptorKind::SRV_ID) {
		const auto assigned = texture ? texture->Property(list, *state, slot, record, property) : std::nullopt;
		if (assigned) {
			ReleaseDescriptorRecordResources(&record);
			return *assigned;
		}
		ComPtr<ID3D12Resource> resource;
		DXGI_FORMAT format = record.hasDesc ? record.srv.Format : DXGI_FORMAT_UNKNOWN;
		if (record.staticReplacement) {
			resource = record.staticReplacement->resource;
			format = record.staticReplacement->desc.Format;
		} else {
			resource.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
		}
		const bool bufferView = record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && !record.staticReplacement;
		const UINT structureStride = bufferView ? record.srv.Buffer.StructureByteStride : 0;
		if (assignedBuffer && bufferView) {
			// The caller keeps its buffer SRV layout, including raw views and typed null templates.
			const DXGI_FORMAT replacement = record.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW
				? DXGI_FORMAT_R32_TYPELESS : assignedBuffer->format;
			if (replacement == format && (!structureStride || structureStride == assignedBuffer->stride))
				result = BufferViewProperty({replacement, assignedBuffer->byteWidth, structureStride}, property);
			else if (resource)
				result = DX12ViewProperty(resource.Get(), format, property, structureStride);
		} else if (resource)
			result = DX12ViewProperty(resource.Get(), format, property, structureStride);
		else if (record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
			record.srv.RaytracingAccelerationStructure.Location)
			result = GpuAddressSrvProperty(record.srv.RaytracingAccelerationStructure.Location, property);
	}
	ReleaseDescriptorRecordResources(&record);
	return result;
}

static float CurrentSrvProperty(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot,
	migoto::ResourceProperty property, std::optional<DX12BufferProperties> assignedBuffer, const CallerTextureSource *texture = nullptr)
{
	return CurrentSrvPropertyWithState(nullptr, list, stage, slot, property, assignedBuffer, texture);
}

float DX12BoundSrvProperty(ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property)
{
	return CurrentSrvPropertyWithState(nullptr, list, stage, slot, property, std::nullopt);
}

float DX12BoundSrvPropertyWithState(const DX12SimulateContext *state, ID3D12GraphicsCommandList *list,
	Bunny::CommandListShaderStage stage, UINT slot, migoto::ResourceProperty property)
{
	return CurrentSrvPropertyWithState(state, list, stage, slot, property, std::nullopt);
}

float DX12AssignedComputeSrvProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12ComputeResourceRef &reference, migoto::ResourceProperty property, UINT callerSlot)
{
	const auto readTexture = [&](ID3D12Resource *resource, DXGI_FORMAT format) {
		if (callerSlot == UINT_MAX)
			return DX12ViewProperty(resource, format, property);
		const CallerTextureSource texture{device, reference, session};
		return CurrentSrvProperty(list, Bunny::CommandListShaderStage::Compute, callerSlot, property, std::nullopt, &texture);
	};
	if (reference.texture && reference.texture->resource)
		return readTexture(reference.texture->resource.Get(), reference.texture->desc.Format);
	if (!_wcsicmp(reference.name.c_str(), L"null"))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto key = SnapshotKey(reference.name);
	const auto *copies = RecordingSnapshots(list, false);
	DX12ComputeBufferSnapshot frameSnapshot;
	const auto *buffer = FindInputBufferSnapshot(device, copies, key, session, frameSnapshot);
	DX12BufferProperties source;
	if (session && !buffer) {
		const auto texture = session->writtenTextures.find(key);
		if (texture != session->writtenTextures.end())
			return readTexture(texture->second->resource.Get(), texture->second->format);
		const auto written = session->writtenBuffers.find(key);
		if (written != session->writtenBuffers.end())
			buffer = &written->second->view;
	}
	if (buffer) {
		if (!buffer->resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		source = {buffer->format, buffer->byteWidth, buffer->stride};
	} else if (!EnsureLoadedResourceForCommandList(device, reference.name, &source)) {
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	const auto layout = DeclaredLayout(reference.view, {source.format, source.stride ? source.stride : 4});
	source.format = layout.format;
	source.stride = layout.format == DXGI_FORMAT_UNKNOWN ? layout.stride : 0;
	return callerSlot == UINT_MAX ? BufferViewProperty(source, property) :
		CurrentSrvProperty(list, Bunny::CommandListShaderStage::Compute, callerSlot, property, source);
}

static float ReadBufferProperty(const DX12ComputeBufferSnapshot &buffer, migoto::ResourceProperty property)
{
	if (property == migoto::ResourceProperty::SourceStride)
		return static_cast<float>(buffer.sourceStride);
	if (!buffer.resource)
		return (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
			0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::Identity)
		return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(buffer.resource.Get()));
	if (property == migoto::ResourceProperty::BindFlags)
		return static_cast<float>(DX12InferD3D11BindFlags(buffer.resource.Get()));
	return BufferViewProperty({buffer.format, buffer.byteWidth, buffer.stride}, property);
}

std::optional<float> DX12ReadNamedResourceProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const std::wstring &name, std::wstring_view iniNamespace, migoto::ResourceProperty property)
{
	const auto config = CommandExecutionRuntimeSnapshotTlsRef();
	if (!config)
		return {};
	const auto entry = FindResourceDeclaration(*config, name, iniNamespace);
	DX12NamedResourcePropertyConfig dynamicPoolSlot{};
	const DX12NamedResourcePropertyConfig *propCfg = nullptr;
	std::wstring entryKey;
	if (entry != config->resourceProperties.end()) {
		propCfg = &entry->second;
		entryKey = entry->first;
	} else if (!name.empty() && name.front() == L'\x1f') {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto it = gModResources.find(name);
		if (it != gModResources.end()) {
			const auto &c = it->second;
			dynamicPoolSlot = {name, c.textureWidth, c.textureHeight,
				c.hasArraySize ? c.arraySize : UINT32_MAX, c.textureMipLevels,
				c.hasStride ? c.stride : UINT32_MAX, ParseDx12ResourceFormat(c.format),
				c.matchFormat, c.bindFlagsMask};
			propCfg = &dynamicPoolSlot;
			entryKey = SnapshotKey(name);
		}
		ReleaseSRWLockShared(&gModLock);
		if (!propCfg) {
			if (property == migoto::ResourceProperty::Identity || property == migoto::ResourceProperty::BindFlags)
				return 0.0f;
			if (property == migoto::ResourceProperty::SourceStride)
				return 0.0f;
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		}
	} else {
		return {}; // DX11 rejects a resource section that was never declared.
	}
	if (property == migoto::ResourceProperty::MatchFormat)
		return MatchFormatResult(DX12NamedMatchFormat(device, list, session, propCfg->name));
	const uint32_t declared = propCfg->DeclaredProperty(property);
	if (declared != UINT32_MAX) {
		if (property == migoto::ResourceProperty::Format || property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(declared);
		return static_cast<float>(static_cast<int32_t>(declared));
	}

	// A failed recording-local buffer copy masks an older referent of the same name.
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	const auto *copies = RecordingSnapshots(native, false);
	DX12ComputeBufferSnapshot frameSnapshot;
	if (const auto *copy = FindInputBufferSnapshot(device, copies, entryKey, session, frameSnapshot))
		return ReadBufferProperty(*copy, property);
	auto resource = gResourceAliases.Resolve(propCfg->name);
	if (!_wcsicmp(resource.c_str(), L"null")) {
		if (property == migoto::ResourceProperty::Identity || property == migoto::ResourceProperty::BindFlags)
			return 0.0f;
		if (property == migoto::ResourceProperty::SourceStride)
			return 0.0f;
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	}
	const auto key = SnapshotKey(resource);
	if (resource != propCfg->name) {
		const auto target = config->resourceProperties.find(key);
		if (target != config->resourceProperties.end())
			resource = target->second.name;
		if (const auto *copy = FindInputBufferSnapshot(device, copies, key, session, frameSnapshot))
			return ReadBufferProperty(*copy, property);
	}
	if (session) {
		const auto buffer = session->writtenBuffers.find(key);
		if (buffer != session->writtenBuffers.end())
			return ReadBufferProperty(buffer->second->view, property);
		const auto texture = session->writtenTextures.find(key);
		if (texture != session->writtenTextures.end()) {
			if (property == migoto::ResourceProperty::SourceStride)
				return 0.0f;
			return DX12ViewProperty(texture->second->resource.Get(), texture->second->format, property);
		}
	}
	if (property == migoto::ResourceProperty::SourceStride)
		return 0.0f;
	std::shared_ptr<const DX12TextureView> view;
	const auto result = DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, resource, view);
	if (result == DX12NamedTextureResult::Resolved && view)
		return DX12ViewProperty(view->resource.Get(), view->desc.Format, property);
	if (property == migoto::ResourceProperty::Identity) {
		if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resource)) {
			ID3D12Resource *backing = loaded->uavResource ? loaded->uavResource :
				(loaded->drawSrvTextureResource ? loaded->drawSrvTextureResource :
					(loaded->soBuffer ? loaded->soBuffer : loaded->resource));
			if (!backing && loaded->primaryTextureView)
				backing = loaded->primaryTextureView->resource.Get();
			return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(backing));
		}
		return 0.0f;
	}
	if (property == migoto::ResourceProperty::BindFlags) {
		if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resource)) {
			ID3D12Resource *backing = loaded->uavResource ? loaded->uavResource :
				(loaded->drawSrvTextureResource ? loaded->drawSrvTextureResource :
					(loaded->soBuffer ? loaded->soBuffer : loaded->resource));
			uint32_t extra = 0;
			if (loaded->uavResource) extra |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
			if (loaded->soBuffer) extra |= static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT);
			if (loaded->rtvHeap) extra |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
			if (loaded->dsvHeap) extra |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
			if (backing)
				return static_cast<float>(DX12InferD3D11BindFlags(backing, extra));
		}
		uint32_t inferred = 0;
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		if (const auto it = gModResources.find(resource); it != gModResources.end())
			inferred = InferNamedConfigBindFlags(it->second);
		ReleaseSRWLockShared(&gModLock);
		return static_cast<float>(inferred);
	}
	DX12BufferProperties source;
	if (result != DX12NamedTextureResult::OtherResource || !EnsureLoadedResourceForCommandList(device, resource, &source))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::Stride && !source.stride && source.format != DXGI_FORMAT_UNKNOWN)
		source.stride = migoto::DxgiFormatSize(source.format);
	return BufferViewProperty(source, property);
}

void DX12FinishRecordingComputeResources(ID3D12GraphicsCommandList *list, DX12RecordingComputeResources &recording)
{
	std::vector<D3D12_RESOURCE_BARRIER> barriers;
	const auto finish = [&barriers](ID3D12Resource *resource, D3D12_RESOURCE_STATES &state) {
		if (state == D3D12_RESOURCE_STATE_COMMON)
			return;
		barriers.push_back(Transition(DX12WrapperRuntimeUtils::UnwrapResource(resource),
			state, D3D12_RESOURCE_STATE_COMMON));
		state = D3D12_RESOURCE_STATE_COMMON;
	};
	for (auto &[key, buffer] : recording.buffers) {
		if (buffer)
			finish(buffer->view.resource.Get(), buffer->state);
	}
	for (auto &[key, texture] : recording.textures) {
		if (texture)
			finish(texture->resource.Get(), texture->state);
	}
	if (!barriers.empty()) {
		DX12InternalReplayScope internalReplay;
		list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	}
}

using ComputeUses = std::unordered_map<ID3D12Resource *, WorkingResourceUse>;

static bool AddComputeUse(ComputeUses &working, const ResolvedBinding &slot)
{
	if (!slot.workingRead && !slot.workingWrite)
		return true;
	const auto current = slot.RecordingState() ? *slot.RecordingState() : slot.initialState;
	auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(slot.resource.Get());
	const auto [entry, inserted] = working.try_emplace(resource,
		WorkingResourceUse{slot.workingWrite, current, slot.readState, slot.restoreInitialAfterWrite});
	if (!inserted && (entry->second.write || slot.workingWrite || entry->second.initialState != current))
		return false;
	entry->second.readState |= slot.readState;
	if (slot.counter && slot.workingWrite) {
		auto *counterRes = DX12WrapperRuntimeUtils::UnwrapResource(slot.counter.Get());
		working.try_emplace(counterRes,
			WorkingResourceUse{true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false});
	}
	return true;
}

// Acquire the native resource while its wrapper registration is locked. Resources
// observed only by the native tracker must still match the recorded allocation generation.
static ComPtr<ID3D12Resource> AcquireRootBuffer(ID3D12Device *device, D3D12_GPU_VIRTUAL_ADDRESS address,
	DX12BufferResourceSummary &allocation)
{
	ComPtr<ID3D12Resource> resource;
	if (!DX12TryResolveFromGpuVaWrapper(address, 1, &allocation, resource.GetAddressOf())) {
		if (!DX12ResolveTrackedBufferResourceByGpuVa(address, 1, &allocation))
			return {};
		resource.Attach(DX12AcquireTrackedViewResource(allocation.resource, allocation.resourceGeneration));
	}
	ComPtr<ID3D12Device> owner;
	if (!resource || !allocation.hasResourceDesc || allocation.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
		allocation.resourceOffset >= allocation.resourceDesc.Width || allocation.resourceOffset > address ||
		address - allocation.resourceOffset != resource->GetGPUVirtualAddress() ||
		FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device)
		return {};
	return resource;
}

float DX12BoundCbvOrUavProperty(ID3D12Device *device, ID3D12GraphicsCommandList *list, Bunny::CommandListShaderStage stage,
	UINT slot, migoto::ResourceProperty property, migoto::BoundView kind, const DX12DispatchSlotMap &assignments,
	const DX12CustomComputeSession *session)
{
	const float missingValue = (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
		0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto type = kind == migoto::BoundView::Uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
	if (stage == Bunny::CommandListShaderStage::Compute) {
		const auto assigned = assignments.find({type, slot});
		if (assigned != assignments.end()) {
			const auto &ref = assigned->second;
			if (!ref.directRegion && !ref.texture && !_wcsicmp(ref.name.c_str(), L"null"))
				return missingValue;
			if (ref.directRegion && ref.directRegion->resource) {
				if (property == migoto::ResourceProperty::BindFlags) {
					const uint32_t extra = static_cast<uint32_t>(kind == migoto::BoundView::Uav ?
						CustomResourceBindFlags::UNORDERED_ACCESS : CustomResourceBindFlags::CONSTANT_BUFFER);
					return static_cast<float>(DX12InferD3D11BindFlags(ref.directRegion->resource.Get(), extra));
				}
				return ReadBufferProperty(*ref.directRegion, property);
			}
			if (ref.texture && ref.texture->resource) {
				if (property == migoto::ResourceProperty::BindFlags) {
					const uint32_t extra = static_cast<uint32_t>(kind == migoto::BoundView::Uav ?
						CustomResourceBindFlags::UNORDERED_ACCESS : CustomResourceBindFlags::CONSTANT_BUFFER);
					return static_cast<float>(DX12InferD3D11BindFlags(ref.texture->resource.Get(), extra));
				}
				return DX12ViewProperty(ref.texture->resource.Get(), ref.texture->desc.Format, property);
			}
			if (!ref.name.empty()) {
				if (kind == migoto::BoundView::Cbv && property == migoto::ResourceProperty::Offset) {
					const auto size = DX12ReadNamedResourceProperty(
						device, list, session, ref.name, {}, migoto::ResourceProperty::ByteSize);
					if (size && *size >= 0.0f)
						return 0.0f;
					return size.value_or(missingValue);
				}
				const auto named = DX12ReadNamedResourceProperty(device, list, session, ref.name, {}, property);
				if (named)
					return *named;
			}
			return missingValue;
		}
	}
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	const auto *binding = DX12FindObservedBinding(list, stage, slot, type, state, bindings);
	if (!binding)
		return missingValue;
	if (kind == migoto::BoundView::Uav) {
		if (binding->rootDescriptor) {
			DX12BufferResourceSummary allocation{};
			const auto resource = DX12AcquireObservedBuffer(device, list, binding->gpuVirtualAddress, allocation);
			if (property == migoto::ResourceProperty::BindFlags)
				return resource ? static_cast<float>(DX12InferD3D11BindFlags(resource.Get(),
					static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS))) : 0.0f;
			return DX12ViewProperty(resource.Get(), DXGI_FORMAT_UNKNOWN, property);
		}
		// The counter is independent of the data allocation. Use one descriptor write
		// for the identity, view format and structured stride, even after a heap copy.
		const auto &view = binding->descriptor;
		if (!binding->hasDescriptor || view.kind != DescriptorKind::UAV)
			return missingValue;
		ComPtr<ID3D12Resource> resource;
		resource.Attach(DX12AcquireTrackedViewResource(view.resource, view.viewResourceGeneration));
		if (property == migoto::ResourceProperty::BindFlags)
			return resource ? static_cast<float>(DX12InferD3D11BindFlags(resource.Get(),
				static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS))) : 0.0f;
		return DX12ViewProperty(resource.Get(), static_cast<DXGI_FORMAT>(view.viewFormat), property, view.structureByteStride);
	}

	auto address = binding->gpuVirtualAddress;
	UINT viewBytes = 0;
	if (!binding->rootDescriptor) {
		const auto &descriptor = binding->descriptor;
		const D3D12_CONSTANT_BUFFER_VIEW_DESC view{descriptor.gpuVirtualAddress, descriptor.cbvSize};
		if (!binding->hasDescriptor || !DX12DescriptorSlotArrayUtils::CanRecreateConstantBufferView(view))
			return missingValue;
		address = view.BufferLocation;
		viewBytes = view.SizeInBytes;
	}
	if (!device || !address || address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
		return missingValue;
	DX12BufferResourceSummary allocation;
	const auto resource = DX12AcquireObservedBuffer(device, list, address, allocation);
	if (!resource)
		return missingValue;
	if (property == migoto::ResourceProperty::Identity)
		return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(resource.Get()));
	if (property == migoto::ResourceProperty::BindFlags)
		return static_cast<float>(DX12InferD3D11BindFlags(resource.Get(),
			static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER)));
	const UINT64 available = RootBufferRemainingBytes(allocation);
	if (viewBytes > available)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::Offset)
		return static_cast<float>(allocation.resourceOffset);
	if (property != migoto::ResourceProperty::ByteSize)
		return BufferViewProperty({DXGI_FORMAT_UNKNOWN, viewBytes ? viewBytes : available,
			static_cast<UINT>(ResourcePropertyResult::ConstantBufferStride)}, property);
	// A root CBV carries no size. Only the remaining allocation, capped at the
	// shader's 4096 float4 constants, is addressable through this register.
	constexpr UINT64 maxWindow = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * ResourcePropertyResult::ConstantBufferStride;
	return ResourcePropertyResult::BufferSize(viewBytes ? viewBytes : (std::min)(available, maxWindow));
}

static bool ParseEncodedPoolSpec(std::wstring_view spec, std::wstring &outPoolName, size_t &outSlot, bool &outTemplate);

static bool ReadSpecialCursorDesc(bool color, D3D12_RESOURCE_DESC &outDesc, HCURSOR &outCursor)
{
	outDesc = {};
	outCursor = nullptr;
	CURSORINFO ci{};
	ci.cbSize = sizeof(ci);
	if (DX12DeviceWindowHooks::GetCursorInfoBypass(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor)
		outCursor = ci.hCursor;
	if (!outCursor)
		outCursor = LoadCursorW(nullptr, IDC_ARROW);
	if (!outCursor)
		return false;
	ICONINFO ii{};
	if (!GetIconInfo(outCursor, &ii))
		return false;
	HBITMAP bitmap = color ? ii.hbmColor : ii.hbmMask;
	bool ok = false;
	if (bitmap) {
		BITMAP bm{};
		if (GetObjectW(bitmap, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
			outDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			outDesc.Width = static_cast<UINT64>(bm.bmWidth);
			outDesc.Height = static_cast<UINT>(bm.bmHeight);
			outDesc.DepthOrArraySize = 1;
			outDesc.MipLevels = 1;
			outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			outDesc.SampleDesc.Count = 1;
			ok = true;
		}
	}
	if (ii.hbmColor)
		DeleteObject(ii.hbmColor);
	if (ii.hbmMask)
		DeleteObject(ii.hbmMask);
	return ok;
}

static bool ParseBackBufferSelect(std::wstring_view key, DX12BackBufferSelect &outSelect)
{
	if (key == L"bb") {
		outSelect = DX12BackBufferSelect::Active;
		return true;
	}
	if (key == L"r_bb") {
		outSelect = DX12BackBufferSelect::Real;
		return true;
	}
	if (key == L"f_bb") {
		outSelect = DX12BackBufferSelect::Fake;
		return true;
	}
	return false;
}

static std::optional<float> ParseInternalPoolSlotIndex(std::wstring_view name)
{
	if (name.empty() || name.front() != L'\x1f')
		return std::nullopt;
	const size_t open = name.rfind(L'[');
	if (open == std::wstring_view::npos || name.back() != L']' || open + 2 > name.size())
		return std::nullopt;
	const std::wstring_view inside = name.substr(open + 1, name.size() - open - 2);
	if (inside == L"template")
		return -1.0f;
	uint32_t slot = 0;
	const std::wstring slotStr(inside);
	if (MigotoIniCommandListUtils::ParseUnsignedSuffix(slotStr, 0, &slot))
		return static_cast<float>(slot);
	return std::nullopt;
}

float DX12ReadBoundRtDimension(ID3D12GraphicsCommandList *list, ID3D12Resource *overrideRt0, bool hasOverrideRt0, bool height)
{
	if (hasOverrideRt0) {
		if (!overrideRt0)
			return -1.0f;
		const auto desc = overrideRt0->GetDesc();
		if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
			return -1.0f;
		return static_cast<float>(height ? desc.Height : desc.Width);
	}
	if (!list)
		return -1.0f;
	const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	const auto meta = state ? state->callerOutputs.Metadata() : nullptr;
	if (!meta || meta->empty() || !(*meta)[0].tracked || !(*meta)[0].retainedResource)
		return -1.0f;
	const auto desc = (*meta)[0].retainedResource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		return -1.0f;
	return static_cast<float>(height ? desc.Height : desc.Width);
}

float DX12EvaluateTargetPoolIndex(const void *, std::wstring_view targetName, std::wstring_view iniNamespace)
{
	if (targetName.empty())
		return -3.0f;
	std::wstring poolName;
	size_t poolSlot = 0;
	bool poolTemplate = false;
	if (ParseEncodedPoolSpec(targetName, poolName, poolSlot, poolTemplate))
		return poolTemplate ? -1.0f : static_cast<float>(poolSlot);
	if (const auto directIdx = ParseInternalPoolSlotIndex(targetName))
		return *directIdx;
	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (!MigotoIniCommandListUtils::StartsWithI(key, L"resource"))
		return -3.0f;
	std::wstring resolvedName(targetName);
	bool declared = false;
	if (const auto config = CommandExecutionRuntimeSnapshotTlsRef()) {
		const auto entry = FindResourceDeclaration(*config, resolvedName, iniNamespace);
		if (entry != config->resourceProperties.end()) {
			resolvedName = entry->second.name;
			declared = true;
		}
	}
	if (gResourceAliases.HasAny()) {
		const auto aliased = gResourceAliases.Resolve(resolvedName);
		if (const auto poolIdx = ParseInternalPoolSlotIndex(aliased))
			return *poolIdx;
	}
	return declared ? -2.0f : -3.0f;
}

float DX12EvaluateOutputProperty(ID3D12GraphicsCommandList *list, std::wstring_view targetName, migoto::ResourceProperty property,
	const DX12ThisTargetInfo *thisTarget)
{
	const float missingValue = (property == migoto::ResourceProperty::BindFlags || property == migoto::ResourceProperty::Identity) ?
		0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (property == migoto::ResourceProperty::SourceStride)
		return ResourcePropertyResult::UNKNOWN;
	if (targetName.empty())
		return missingValue;
	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (key == L"this") {
		if (!thisTarget || !thisTarget->resource)
			return missingValue;
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(DX12InferD3D11BindFlags(thisTarget->resource, thisTarget->extraBindFlags));
		if (property == migoto::ResourceProperty::Offset) {
			const auto desc = thisTarget->resource->GetDesc();
			if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
				return ResourcePropertyResult::NOT_A_BUFFER;
			return thisTarget->hasBufferOffset ? static_cast<float>(thisTarget->bufferOffset) : ResourcePropertyResult::UNKNOWN;
		}
		return DX12ViewProperty(thisTarget->resource, thisTarget->viewFormat, property, thisTarget->structureStride);
	}
	DX12BackBufferSelect bbSelect = DX12BackBufferSelect::Active;
	if (ParseBackBufferSelect(key, bbSelect)) {
		ComPtr<ID3D12Resource> bb;
		if (!DX12RuntimeState::AcquireCurrentBackBuffer(&bb, bbSelect) || !bb)
			return missingValue;
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(DX12InferD3D11BindFlags(bb.Get(),
				static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET)));
		return DX12ViewProperty(bb.Get(), DXGI_FORMAT_UNKNOWN, property);
	}
	if (key == L"iniparams") {
		static const int kIniParamsIdentitySentinel = 0;
		if (property == migoto::ResourceProperty::Identity)
			return migoto::EncodePointerIdentity(&kIniParamsIdentitySentinel);
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE));
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		desc.Width = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.SampleDesc.Count = 1;
		return DX12ResourceDescProperty(desc, DXGI_FORMAT_R32G32B32A32_FLOAT, property);
	}
	if (key == L"cursor_mask" || key == L"cursor_color") {
		const bool isColor = key == L"cursor_color";
		D3D12_RESOURCE_DESC desc{};
		HCURSOR cursor = nullptr;
		if (!ReadSpecialCursorDesc(isColor, desc, cursor))
			return missingValue;
		if (property == migoto::ResourceProperty::Identity)
			return migoto::EncodePointerIdentity(reinterpret_cast<const void *>(
				reinterpret_cast<uintptr_t>(cursor) ^ (isColor ? 1u : 0u)));
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE));
		return DX12ResourceDescProperty(desc, DXGI_FORMAT_R8G8B8A8_UNORM, property);
	}
	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	if (!state)
		return missingValue;
	if (key == L"od" || (key.size() >= 2 && key[0] == L'o' && iswdigit(key[1]))) {
		const bool isDepth = key == L"od";
		uint32_t slot = 0;
		if (!isDepth && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 1, &slot) || slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT))
			return missingValue;
		const auto meta = state->callerOutputs.Metadata();
		const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(slot);
		if (!meta || idx >= meta->size() || !(*meta)[idx].tracked || !(*meta)[idx].retainedResource)
			return missingValue;
		ID3D12Resource *res = (*meta)[idx].retainedResource.get();
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(DX12InferD3D11BindFlags(res, static_cast<uint32_t>(
				isDepth ? CustomResourceBindFlags::DEPTH_STENCIL : CustomResourceBindFlags::RENDER_TARGET)));
		return DX12ViewProperty(res, static_cast<DXGI_FORMAT>((*meta)[idx].descriptor.viewFormat), property);
	}
	if (key.size() >= 3 && key.starts_with(L"so")) {
		uint32_t slot = 0;
		if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) || slot >= D3D12_SO_BUFFER_SLOT_COUNT)
			return missingValue;
		const auto &soView = state->streamOutputViews[slot];
		if (!soView.BufferLocation)
			return missingValue;
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveBufferResourceByGpuVa(soView.BufferLocation, 1, &summary) || !summary.resource)
			return missingValue;
		if (property == migoto::ResourceProperty::BindFlags)
			return static_cast<float>(DX12InferD3D11BindFlags(summary.resource,
				static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT)));
		return DX12ViewProperty(summary.resource, DXGI_FORMAT_UNKNOWN, property);
	}
	return missingValue;
}

float DX12EvaluateTargetIdentity(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace, const DX12ThisTargetInfo *thisTarget)
{
	if (targetName.empty())
		return 0.0f;
	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (key == L"null")
		return 0.0f;
	std::wstring poolName;
	size_t poolSlot = 0;
	bool poolTemplate = false;
	if (ParseEncodedPoolSpec(targetName, poolName, poolSlot, poolTemplate)) {
		if (poolTemplate)
			return 0.0f;
		std::shared_ptr<const DX12TextureView> view;
		std::wstring slotKey;
		const std::wstring scoped = iniNamespace.empty() ? poolName :
			Bunny::IniDocumentText::MakeNamespacedSectionName(poolName, std::wstring(iniNamespace));
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto it = gFileTexturePools.find(scoped);
		if (it == gFileTexturePools.end())
			it = gFileTexturePools.find(poolName);
		if (it != gFileTexturePools.end() && it->second) {
			auto *root = it->second->ResolveRoot();
			uint32_t mf = UINT32_MAX;
			if (const auto *published = root->ReadSlot(poolSlot, mf))
				view = *published;
			if (!view && poolSlot < root->size) {
				const std::wstring rootName = root->name.empty() ? it->first : root->name;
				slotKey = L"\x1f" + rootName + L"[" + std::to_wstring(poolSlot) + L"]";
			}
		}
		ReleaseSRWLockShared(&gModLock);
		if (view && view->resource)
			return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(view->resource.Get()));
		if (!slotKey.empty())
			return DX12ReadNamedResourceProperty(device, list, session, slotKey, {}, migoto::ResourceProperty::Identity).value_or(0.0f);
		return 0.0f;
	}
	if (MigotoIniCommandListUtils::StartsWithI(key, L"resource") || targetName.front() == L'\x1f') {
		return DX12ReadNamedResourceProperty(device, list, session, std::wstring(targetName), iniNamespace,
			migoto::ResourceProperty::Identity).value_or(0.0f);
	}
	if (key == L"ib" || (key.size() > 2 && key.starts_with(L"vb"))) {
		const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
		if (!state)
			return 0.0f;
		D3D12_GPU_VIRTUAL_ADDRESS addr = 0;
		if (key == L"ib") {
			if (state->ia.hasIndexBuffer)
				addr = state->ia.indexBuffer.BufferLocation;
		} else {
			uint32_t slot = 0;
			if (MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) &&
				slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT && state->ia.hasVertexBuffer[slot])
				addr = state->ia.vertexBuffers[slot].BufferLocation;
		}
		if (!addr)
			return 0.0f;
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveBufferResourceByGpuVa(addr, 1, &summary) || !summary.resource)
			return 0.0f;
		return migoto::EncodePointerIdentity(DX12WrapperRuntimeUtils::UnwrapResource(summary.resource));
	}
	if (key.size() > 4 && key[2] == L'-') {
		const bool cbv = key.compare(3, 2, L"cb") == 0;
		const bool uav = key[3] == L'u';
		const auto stage = Bunny::ShaderStageFromInitial(key[0]);
		uint32_t slot = 0;
		if (stage == Bunny::CommandListShaderStage::Unknown ||
			!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, cbv ? 5 : 4, &slot))
			return 0.0f;
		if (!cbv && !uav) {
			if (stage == Bunny::CommandListShaderStage::Compute && computeResources) {
				const auto found = computeResources->find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot});
				if (found != computeResources->end())
					return DX12AssignedComputeSrvProperty(device, list, session, found->second, migoto::ResourceProperty::Identity);
			}
			return DX12BoundSrvProperty(list, stage, slot, migoto::ResourceProperty::Identity);
		}
		static const DX12DispatchSlotMap emptySlots;
		return DX12BoundCbvOrUavProperty(device, list, stage, slot, migoto::ResourceProperty::Identity,
			cbv ? migoto::BoundView::Cbv : migoto::BoundView::Uav, computeResources ? *computeResources : emptySlots, session);
	}
	return DX12EvaluateOutputProperty(list, key, migoto::ResourceProperty::Identity, thisTarget);
}

static bool ReadBufferBytesForHash(ID3D12Device *device, ID3D12Resource *resource,
	UINT64 offset, size_t size, D3D12_RESOURCE_STATES restingState, bool isUpload, void *outData,
	const std::vector<unsigned char> *immutableCpuBytes = nullptr)
{
	if (!resource || !size || !outData)
		return false;
	if (immutableCpuBytes && offset <= immutableCpuBytes->size() &&
		size <= immutableCpuBytes->size() - static_cast<size_t>(offset)) {
		std::memcpy(outData, immutableCpuBytes->data() + static_cast<size_t>(offset), size);
		return true;
	}
	auto *rawRes = DX12WrapperRuntimeUtils::UnwrapResource(resource);
	if (DX12ReadCachedBufferBytes(rawRes, offset, size, outData))
		return true;
	if (isUpload) {
		if (size > UINT_MAX || !DX12ReadUploadBytes(rawRes, offset, static_cast<UINT>(size), outData))
			return false;
		DX12CacheBufferContentRange(rawRes, offset, outData, size);
		return true;
	}
	if (!device)
		return false;
	// Cache the whole small buffer (up to 1 MiB) once so repeated HashRegion / SpatialHash calls avoid extra sync readbacks.
	const auto desc = rawRes->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width <= 1024u * 1024u &&
		offset <= desc.Width && size <= desc.Width - offset) {
		std::vector<uint8_t> full(static_cast<size_t>(desc.Width));
		if (DX12SyncReadDefaultBufferBytes(device, rawRes, 0, static_cast<UINT>(desc.Width), restingState, full.data())) {
			DX12CacheBufferContentRange(rawRes, 0, full.data(), full.size());
			std::memcpy(outData, full.data() + static_cast<size_t>(offset), size);
			return true;
		}
	}
	if (size <= UINT_MAX && DX12SyncReadDefaultBufferBytes(device, rawRes, offset, static_cast<UINT>(size), restingState, outData)) {
		DX12CacheBufferContentRange(rawRes, offset, outData, size);
		return true;
	}
	return false;
}

float DX12EvaluateBufferRegionOrSpatialHash(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace,
	const migoto::BufferHashQuery &query, const DrawCallParameters *call, const DX12ThisTargetInfo *thisTarget)
{
	if (targetName.empty())
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (key == L"null")
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	ComPtr<ID3D12Resource> buffer;
	std::shared_ptr<const std::vector<unsigned char>> cpuBytes;
	UINT64 baseOffset = 0;
	UINT64 availableBytes = 0;
	D3D12_RESOURCE_STATES restingState = D3D12_RESOURCE_STATE_COMMON;
	bool isUpload = false;
	uint32_t requiredCacheFlag = 0;
	bool notABuffer = false;

	const auto inspectHeap = [](ID3D12Resource *res) {
		D3D12_HEAP_PROPERTIES props{};
		D3D12_HEAP_FLAGS flags{};
		return res && SUCCEEDED(res->GetHeapProperties(&props, &flags)) &&
			(props.Type == D3D12_HEAP_TYPE_UPLOAD || props.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
			 props.Type == D3D12_HEAP_TYPE_READBACK);
	};

	std::wstring resolvedTargetName(targetName);
	std::wstring encodedPoolName;
	size_t encodedPoolSlot = 0;
	bool encodedPoolTemplate = false;
	if (ParseEncodedPoolSpec(targetName, encodedPoolName, encodedPoolSlot, encodedPoolTemplate)) {
		if (encodedPoolTemplate)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const std::wstring scoped = iniNamespace.empty() ? encodedPoolName :
			Bunny::IniDocumentText::MakeNamespacedSectionName(encodedPoolName, std::wstring(iniNamespace));
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto it = gFileTexturePools.find(scoped);
		if (it == gFileTexturePools.end())
			it = gFileTexturePools.find(encodedPoolName);
		if (it != gFileTexturePools.end() && it->second) {
			auto *root = it->second->ResolveRoot();
			if (encodedPoolSlot < root->size) {
				const std::wstring rootName = root->name.empty() ? it->first : root->name;
				resolvedTargetName = L"\x1f" + rootName + L"[" + std::to_wstring(encodedPoolSlot) + L"]";
			}
		}
		ReleaseSRWLockShared(&gModLock);
	}

	if (key == L"this") {
		if (!thisTarget || !thisTarget->resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto d = thisTarget->resource->GetDesc();
		if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
			notABuffer = true;
		} else {
			buffer = thisTarget->resource;
			baseOffset = thisTarget->hasBufferOffset ? thisTarget->bufferOffset : 0;
			const UINT64 rem = baseOffset < d.Width ? d.Width - baseOffset : 0;
			availableBytes = thisTarget->bufferBytes ? (std::min)(rem, thisTarget->bufferBytes) : rem;
			restingState = thisTarget->hasFallbackState ? thisTarget->fallbackState : D3D12_RESOURCE_STATE_COMMON;
			isUpload = inspectHeap(buffer.Get());
		}
	} else if (MigotoIniCommandListUtils::StartsWithI(key, L"resource") || MigotoIniCommandListUtils::StartsWithI(key, L"pool") ||
		(!resolvedTargetName.empty() && resolvedTargetName.front() == L'\x1f')) {
		const auto config = CommandExecutionRuntimeSnapshotTlsRef();
		std::wstring resolvedName = resolvedTargetName;
		if (config && !resolvedName.empty() && resolvedName.front() != L'\x1f') {
			const auto entry = FindResourceDeclaration(*config, resolvedName, iniNamespace);
			if (entry != config->resourceProperties.end())
				resolvedName = entry->second.name;
		}
		if (gResourceAliases.HasAny())
			resolvedName = gResourceAliases.Resolve(resolvedName);
		if (!_wcsicmp(resolvedName.c_str(), L"null"))
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto snapKey = SnapshotKey(resolvedName);
		auto *nativeList = list ? static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list)) : nullptr;
		const auto *copies = nativeList ? RecordingSnapshots(nativeList, false) : nullptr;
		DX12ComputeBufferSnapshot frameSnap;
		if (const auto *snap = FindInputBufferSnapshot(device, copies, snapKey, session, frameSnap)) {
			if (!snap->resource || !snap->byteWidth)
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			buffer = snap->resource;
			cpuBytes = snap->immutableCpuBytes;
			baseOffset = snap->resourceOffset;
			availableBytes = snap->byteWidth;
			restingState = snap->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : snap->readState;
			isUpload = !cpuBytes && inspectHeap(buffer.Get());
		} else if (session && session->writtenBuffers.contains(snapKey)) {
			const auto &wb = session->writtenBuffers.at(snapKey);
			if (wb && wb->view.resource) {
				buffer = wb->view.resource;
				baseOffset = wb->view.resourceOffset;
				availableBytes = wb->view.byteWidth;
				restingState = wb->state;
				isUpload = inspectHeap(buffer.Get());
			}
		} else if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolvedName)) {
			if (loaded->drawSrvTextureResource || loaded->primaryTextureView) {
				notABuffer = true;
			} else if (loaded->uavResource && loaded->uavByteWidth) {
				buffer = loaded->uavResource;
				availableBytes = loaded->uavByteWidth;
				restingState = loaded->uavState;
				isUpload = inspectHeap(buffer.Get());
			} else if (loaded->soBuffer && loaded->soByteWidth) {
				buffer = loaded->soBuffer;
				availableBytes = loaded->soByteWidth;
				restingState = D3D12_RESOURCE_STATE_STREAM_OUT;
				isUpload = inspectHeap(buffer.Get());
			} else if (loaded->resource && loaded->byteWidth) {
				buffer = loaded->resource;
				cpuBytes = loaded->immutableCpuBytes;
				availableBytes = loaded->byteWidth;
				restingState = D3D12_RESOURCE_STATE_GENERIC_READ;
				isUpload = !cpuBytes && inspectHeap(buffer.Get());
			}
		}
	} else if (list && (key == L"ib" || (key.size() > 2 && key.starts_with(L"vb")))) {
		const bool isIb = key == L"ib";
		requiredCacheFlag = isIb ? DX12DataCacheBindFlags::IndexBuffer : DX12DataCacheBindFlags::VertexBuffer;
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
		if (!runtime)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		D3D12_GPU_VIRTUAL_ADDRESS addr = 0;
		UINT stride = 0;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		if (isIb) {
			if (!runtime->ia.hasIndexBuffer || !runtime->ia.indexBuffer.BufferLocation)
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			addr = runtime->ia.indexBuffer.BufferLocation;
			fmt = runtime->ia.indexBuffer.Format;
		} else {
			uint32_t slot = 0;
			if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) ||
				slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
				!runtime->ia.hasVertexBuffer[slot] || !runtime->ia.vertexBuffers[slot].BufferLocation)
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			addr = runtime->ia.vertexBuffers[slot].BufferLocation;
			stride = runtime->ia.vertexBuffers[slot].StrideInBytes;
		}
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveBufferResourceByGpuVa(addr, 1, &summary) || !summary.resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		buffer = summary.resource;
		const UINT viewOff = static_cast<UINT>(summary.resourceOffset);
		const DrawCallParameters emptyCall{};
		const auto &c = call ? *call : emptyCall;
		baseOffset = isIb ? migoto::IndexRegionOffset(viewOff, c.FirstIndex, fmt) :
			migoto::VertexRegionOffset(viewOff, c.FirstVertex, stride);
		const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : buffer->GetDesc().Width;
		availableBytes = baseOffset < totalW ? totalW - baseOffset : 0;
		restingState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) :
			(isIb ? D3D12_RESOURCE_STATE_INDEX_BUFFER : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		isUpload = (summary.hasResourceHeapType && IsUploadHeap(static_cast<D3D12_HEAP_TYPE>(summary.resourceHeapType))) ||
			inspectHeap(buffer.Get());
	} else if (key.size() > 4 && key[2] == L'-') {
		const bool cbv = key.compare(3, 2, L"cb") == 0;
		const bool uav = key[3] == L'u';
		const auto stage = Bunny::ShaderStageFromInitial(key[0]);
		uint32_t slot = 0;
		if (stage == Bunny::CommandListShaderStage::Unknown ||
			!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, cbv ? 5 : 4, &slot))
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto rangeType = cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			(uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
		bool resolvedFromModCompute = false;
		if (stage == Bunny::CommandListShaderStage::Compute && computeResources) {
			const auto modIt = computeResources->find({ rangeType, slot });
			if (modIt != computeResources->end()) {
				const auto &ref = modIt->second;
				if (ref.directRegion && ref.directRegion->resource) {
					buffer = ref.directRegion->resource;
					cpuBytes = ref.directRegion->immutableCpuBytes;
					baseOffset = ref.directRegion->resourceOffset;
					availableBytes = ref.directRegion->byteWidth;
					restingState = ref.directRegion->immutableUpload ?
						D3D12_RESOURCE_STATE_GENERIC_READ : ref.directRegion->readState;
					isUpload = !cpuBytes && inspectHeap(buffer.Get());
					resolvedFromModCompute = true;
				} else if (ref.texture) {
					return ResourcePropertyResult::NOT_A_BUFFER;
				} else if (ref.name.empty() || !_wcsicmp(ref.name.c_str(), L"null")) {
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				} else {
					return DX12EvaluateBufferRegionOrSpatialHash(device, list, session, nullptr,
						ref.name, iniNamespace, query, call, thisTarget);
				}
			}
		}
		if (!resolvedFromModCompute) {
			if (!list)
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			requiredCacheFlag = cbv ? DX12DataCacheBindFlags::ConstantBuffer :
				(uav ? DX12DataCacheBindFlags::UnorderedAccess : DX12DataCacheBindFlags::ShaderResource);
			std::vector<DX12CurrentShaderResourceBinding> bindings;
			const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
			const auto *binding = DX12FindObservedBinding(list, stage, slot, rangeType, state, bindings);
			if (!binding)
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			if (cbv) {
				D3D12_GPU_VIRTUAL_ADDRESS addr = binding->gpuVirtualAddress;
				UINT cbvBytes = 0;
				if (!binding->rootDescriptor) {
					if (!binding->hasDescriptor || !binding->descriptor.gpuVirtualAddress)
						return ResourcePropertyResult::RESOURCE_NOT_FOUND;
					addr = binding->descriptor.gpuVirtualAddress;
					cbvBytes = binding->descriptor.cbvSize;
				}
				DX12BufferResourceSummary alloc{};
				buffer = DX12AcquireObservedBuffer(device, list, addr, alloc);
				if (!buffer)
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				baseOffset = alloc.resourceOffset;
				const UINT64 rem = RootBufferRemainingBytes(alloc);
				availableBytes = cbvBytes ? (std::min)(rem, UINT64{cbvBytes}) : rem;
				restingState = alloc.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(alloc.currentState) :
					D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
				isUpload = inspectHeap(buffer.Get());
			} else if (binding->rootDescriptor && binding->gpuVirtualAddress) {
				DX12BufferResourceSummary alloc{};
				buffer = DX12AcquireObservedBuffer(device, list, binding->gpuVirtualAddress, alloc);
				if (!buffer)
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				baseOffset = alloc.resourceOffset;
				availableBytes = RootBufferRemainingBytes(alloc);
				restingState = alloc.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(alloc.currentState) :
					(uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				isUpload = inspectHeap(buffer.Get());
			} else if (binding->hasDescriptor && binding->descriptor.resource) {
				buffer.Attach(DX12AcquireTrackedViewResource(binding->descriptor.resource, binding->descriptor.viewResourceGeneration));
				if (!buffer)
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				const auto d = buffer->GetDesc();
				if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
					return ResourcePropertyResult::NOT_A_BUFFER;
				UINT stride = binding->descriptor.structureByteStride;
				if (!stride && binding->descriptor.viewFormat)
					stride = DX12PsoInputLayoutUtils::FormatSize(static_cast<DXGI_FORMAT>(binding->descriptor.viewFormat));
				if (!stride) stride = 4u;
				baseOffset = binding->descriptor.firstElement * UINT64(stride);
				const UINT64 avail = baseOffset < d.Width ? d.Width - baseOffset : 0;
				availableBytes = binding->descriptor.numElements ?
					(std::min)(avail, UINT64(binding->descriptor.numElements) * UINT64(stride)) : avail;
				restingState = binding->descriptor.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(binding->descriptor.currentState) :
					(uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				isUpload = inspectHeap(buffer.Get());
			}
		}
	} else if (list && key.size() >= 3 && key.starts_with(L"so")) {
		requiredCacheFlag = DX12DataCacheBindFlags::StreamOutput;
		uint32_t slot = 0;
		const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(list);
		if (!runtime || !MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) ||
			slot >= D3D12_SO_BUFFER_SLOT_COUNT || !runtime->streamOutputViews[slot].BufferLocation)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveBufferResourceByGpuVa(runtime->streamOutputViews[slot].BufferLocation, 1, &summary) || !summary.resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		buffer = summary.resource;
		baseOffset = summary.resourceOffset;
		const UINT64 totalW = summary.hasResourceDesc ? summary.resourceDesc.Width : buffer->GetDesc().Width;
		const UINT64 avail = baseOffset < totalW ? totalW - baseOffset : 0;
		availableBytes = runtime->streamOutputViews[slot].SizeInBytes ?
			(std::min)(avail, runtime->streamOutputViews[slot].SizeInBytes) : avail;
		restingState = summary.hasCurrentState ? static_cast<D3D12_RESOURCE_STATES>(summary.currentState) :
			D3D12_RESOURCE_STATE_STREAM_OUT;
		isUpload = inspectHeap(buffer.Get());
	}

	if (notABuffer)
		return ResourcePropertyResult::NOT_A_BUFFER;
	if (!buffer)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	const auto desc = buffer->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return ResourcePropertyResult::NOT_A_BUFFER;

	// Enforce [Rendering] cache_resource_data policy on pipeline slots (matching DX11 CacheBufferData).
	if (requiredCacheFlag != 0 && (DX12GetDataCacheBindFlags() & requiredCacheFlag) == 0)
		return ResourcePropertyResult::UNKNOWN;

	if (query.hasRegion) {
		if (!std::isfinite(query.regionOffset) || !std::isfinite(query.regionLength) ||
			query.regionOffset < 0.0 || query.regionLength <= 0.0 ||
			query.regionOffset > static_cast<double>(UINT_MAX) || query.regionLength > static_cast<double>(UINT_MAX))
			return ResourcePropertyResult::UNKNOWN;
		const UINT64 regOff = static_cast<UINT64>(query.regionOffset);
		const UINT64 regLen = static_cast<UINT64>(query.regionLength);
		if (regOff >= availableBytes)
			return ResourcePropertyResult::UNKNOWN;
		baseOffset += regOff;
		availableBytes = (std::min)(availableBytes - regOff, regLen);
	}

	if (query.kind == migoto::BufferRegionHashKind::RegionHash) {
		const double relOffset = query.args[0];
		const double reqSize = query.args[1];
		if (!std::isfinite(relOffset) || !std::isfinite(reqSize) ||
			relOffset < 0.0 || reqSize <= 0.0 ||
			relOffset > static_cast<double>(UINT_MAX) || reqSize > static_cast<double>(UINT_MAX))
			return ResourcePropertyResult::UNKNOWN;
		const UINT64 uRel = static_cast<UINT64>(relOffset);
		if (uRel >= availableBytes)
			return ResourcePropertyResult::UNKNOWN;
		const UINT64 clampedSize = (std::min)(static_cast<UINT64>(reqSize), availableBytes - uRel);
		if (!clampedSize || clampedSize > 64ull * 1024ull * 1024ull)
			return ResourcePropertyResult::UNKNOWN;
		const UINT64 absOffset = baseOffset + uRel;
		uint32_t crc = 0;
		if (!cpuBytes && DX12TryGetCachedBufferRegionCrc32c(buffer.Get(), absOffset, clampedSize, &crc))
			return crc ? migoto::EncodeFloat30(migoto::HashUnsigned32(crc)) : ResourcePropertyResult::UNKNOWN;
		std::vector<uint8_t> bytes(static_cast<size_t>(clampedSize));
		if (!ReadBufferBytesForHash(device, buffer.Get(), absOffset, bytes.size(), restingState, isUpload, bytes.data(), cpuBytes.get()))
			return ResourcePropertyResult::UNKNOWN;
		crc = crc32c_hw(0, bytes.data(), static_cast<size_t>(bytes.size()));
		if (!cpuBytes)
			DX12StoreCachedBufferRegionCrc32c(buffer.Get(), absOffset, clampedSize, crc);
		return crc ? migoto::EncodeFloat30(migoto::HashUnsigned32(crc)) : ResourcePropertyResult::UNKNOWN;
	}

	// SpatialHash(xFloatIdx, yFloatIdx, zFloatIdx, cellSize)
	const double xIdx = query.args[0];
	const double yIdx = query.args[1];
	const double zIdx = query.args[2];
	const float cellSize = static_cast<float>(query.args[3]);
	if (!std::isfinite(cellSize) || cellSize <= 0.0f ||
		!std::isfinite(xIdx) || !std::isfinite(yIdx) || !std::isfinite(zIdx) ||
		xIdx < 0.0 || yIdx < 0.0 || zIdx < 0.0)
		return ResourcePropertyResult::UNKNOWN;
	const double maxIndex = static_cast<double>(UINT_MAX) / sizeof(float);
	if (xIdx > maxIndex || yIdx > maxIndex || zIdx > maxIndex)
		return ResourcePropertyResult::UNKNOWN;
	const UINT64 ox = static_cast<UINT64>(xIdx) * sizeof(float);
	const UINT64 oy = static_cast<UINT64>(yIdx) * sizeof(float);
	const UINT64 oz = static_cast<UINT64>(zIdx) * sizeof(float);
	if (availableBytes < sizeof(float) ||
		ox > availableBytes - sizeof(float) ||
		oy > availableBytes - sizeof(float) ||
		oz > availableBytes - sizeof(float))
		return ResourcePropertyResult::UNKNOWN;
	const UINT64 minOff = (std::min)(ox, (std::min)(oy, oz));
	const UINT64 maxEnd = (std::max)(ox, (std::max)(oy, oz)) + sizeof(float);
	float fx = 0.0f, fy = 0.0f, fz = 0.0f;
	if (maxEnd - minOff <= 4096) {
		std::vector<uint8_t> span(static_cast<size_t>(maxEnd - minOff));
		if (!ReadBufferBytesForHash(device, buffer.Get(), baseOffset + minOff, span.size(), restingState, isUpload, span.data(), cpuBytes.get()))
			return ResourcePropertyResult::UNKNOWN;
		std::memcpy(&fx, span.data() + static_cast<size_t>(ox - minOff), sizeof(fx));
		std::memcpy(&fy, span.data() + static_cast<size_t>(oy - minOff), sizeof(fy));
		std::memcpy(&fz, span.data() + static_cast<size_t>(oz - minOff), sizeof(fz));
	} else {
		if (!ReadBufferBytesForHash(device, buffer.Get(), baseOffset + ox, sizeof(fx), restingState, isUpload, &fx, cpuBytes.get()) ||
			!ReadBufferBytesForHash(device, buffer.Get(), baseOffset + oy, sizeof(fy), restingState, isUpload, &fy, cpuBytes.get()) ||
			!ReadBufferBytesForHash(device, buffer.Get(), baseOffset + oz, sizeof(fz), restingState, isUpload, &fz, cpuBytes.get()))
			return ResourcePropertyResult::UNKNOWN;
	}
	if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(fz))
		return ResourcePropertyResult::UNKNOWN;
	return migoto::UInt32BitsToFloat(migoto::PackSpatialCellCoords(fx, fy, fz, cellSize));
}

static bool ParseEncodedPoolSpec(std::wstring_view spec, std::wstring &outPoolName, size_t &outSlot, bool &outTemplate)
{
	outTemplate = false;
	static constexpr std::wstring_view kPrefix = L"\x1epool:";
	if (!spec.starts_with(kPrefix))
		return false;
	const std::wstring_view rest = spec.substr(kPrefix.size());
	const size_t sep = rest.rfind(L':');
	if (sep == std::wstring_view::npos || sep == 0 || sep + 1 >= rest.size())
		return false;
	const std::wstring_view tail = rest.substr(sep + 1);
	if (tail == L"template") {
		outPoolName.assign(rest.substr(0, sep));
		outSlot = 0;
		outTemplate = true;
		return true;
	}
	uint32_t parsedSlot = 0;
	const std::wstring slotStr(tail);
	if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(slotStr, 0, &parsedSlot))
		return false;
	outPoolName.assign(rest.substr(0, sep));
	outSlot = parsedSlot;
	return true;
}

static bool ResolveReferenceDHash(std::wstring_view argName, std::wstring_view iniNamespace, uint64_t &outHash)
{
	outHash = 0;
	if (argName.empty())
		return false;

	const std::wstring argStr(argName);
	if (MigotoIniCommandListUtils::StartsWithI(argStr, L"filter")) {
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		const auto filter = Bunny::FindResourceFilterInMap(gResourceFilters, argStr, std::wstring(iniNamespace));
		const bool ok = filter && filter->Resolve().metadata.dhashSet;
		if (ok)
			outHash = filter->Resolve().metadata.dhash;
		ReleaseSRWLockShared(&gModLock);
		return ok;
	}

	std::wstring poolName;
	size_t poolSlot = 0;
	bool poolTemplate = false;
	if (ParseEncodedPoolSpec(argName, poolName, poolSlot, poolTemplate)) {
		const std::wstring scoped = iniNamespace.empty() ? poolName :
			Bunny::IniDocumentText::MakeNamespacedSectionName(poolName, std::wstring(iniNamespace));
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto it = gFileTexturePools.find(scoped);
		if (it == gFileTexturePools.end())
			it = gFileTexturePools.find(poolName);
		bool ok = false;
		if (it != gFileTexturePools.end() && it->second) {
			auto *root = it->second->ResolveRoot();
			if (poolTemplate || poolSlot < root->size) {
				if (!poolTemplate) {
					const std::wstring rootName = root->name.empty() ? it->first : root->name;
					const std::wstring slotKey = L"\x1f" + rootName + L"[" + std::to_wstring(poolSlot) + L"]";
					const std::wstring resolvedKey = gResourceAliases.HasAny() ? gResourceAliases.Resolve(slotKey) : slotKey;
					if (_wcsicmp(resolvedKey.c_str(), L"null") != 0) {
						if (const auto slotIt = gModResources.find(resolvedKey); slotIt != gModResources.end()) {
							ok = true;
							outHash = slotIt->second.matchDhash;
						} else if (root->resource.hasMatchDhash || !root->resource.filename.empty() || !root->resource.data.empty()) {
							ok = true;
							outHash = root->resource.matchDhash;
						}
					}
				} else if (root->resource.hasMatchDhash || !root->resource.filename.empty() || !root->resource.data.empty()) {
					ok = true;
					outHash = root->resource.matchDhash;
				}
			}
		}
		ReleaseSRWLockShared(&gModLock);
		return ok;
	}

	std::wstring resolvedName(argName);
	if (resolvedName.front() != L'\x1f') {
		if (const auto config = CommandExecutionRuntimeSnapshotTlsRef()) {
			const auto entry = FindResourceDeclaration(*config, resolvedName, iniNamespace);
			if (entry != config->resourceProperties.end())
				resolvedName = entry->second.name;
		}
	}
	if (gResourceAliases.HasAny())
		resolvedName = gResourceAliases.Resolve(resolvedName);
	if (!_wcsicmp(resolvedName.c_str(), L"null"))
		return false;

	DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
	const auto it = gModResources.find(resolvedName);
	const bool found = it != gModResources.end();
	if (found)
		outHash = it->second.matchDhash;
	ReleaseSRWLockShared(&gModLock);
	return found;
}

float DX12EvaluateHammingDistanceForTexture(ID3D12Device *device, ID3D12Resource *texture,
	DXGI_FORMAT srvFormat, D3D12_RESOURCE_STATES fallbackState, bool hasFallbackState,
	std::wstring_view iniNamespace, std::wstring_view argName,
	UINT mostDetailedMip, UINT mipLevels)
{
	if (!texture)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;
	uint64_t referenceHash = 0;
	if (!ResolveReferenceDHash(argName, iniNamespace, referenceHash))
		return ResourcePropertyResult::UNKNOWN;
	const auto settings = DX12DHashGetSettings();
	uint64_t hash = 0;
	if (!DX12DHashGetForTexture(device, texture, srvFormat, fallbackState, hasFallbackState,
			settings.mipSize, settings.allowRehash, &hash, mostDetailedMip, mipLevels))
		return ResourcePropertyResult::UNKNOWN;
	return static_cast<float>(migoto::HammingDistance64(referenceHash, hash));
}

float DX12EvaluateHammingDistance(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace, std::wstring_view argName,
	const DX12ThisTargetInfo *thisTarget)
{
	if (!device || targetName.empty())
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (key == L"null")
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	ComPtr<ID3D12Resource> targetTex;
	DXGI_FORMAT targetFmt = DXGI_FORMAT_UNKNOWN;
	UINT targetMostDetailedMip = 0;
	UINT targetMipLevels = UINT_MAX;
	D3D12_RESOURCE_STATES fallbackState = D3D12_RESOURCE_STATE_COMMON;
	bool hasFallbackState = false;

	std::wstring poolName;
	size_t poolSlot = 0;
	bool poolTemplate = false;
	DX12BackBufferSelect bbSelect = DX12BackBufferSelect::Active;
	if (key == L"this") {
		if (!thisTarget || !thisTarget->resource)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		targetTex = thisTarget->resource;
		targetFmt = thisTarget->viewFormat;
		fallbackState = thisTarget->fallbackState;
		hasFallbackState = thisTarget->hasFallbackState;
	} else if (ParseBackBufferSelect(key, bbSelect)) {
		if (DX12RuntimeState::AcquireCurrentBackBuffer(&targetTex, bbSelect) && targetTex) {
			targetFmt = DXGI_FORMAT_UNKNOWN;
			fallbackState = D3D12_RESOURCE_STATE_PRESENT;
			hasFallbackState = true;
		}
	} else if (key == L"cursor_mask" || key == L"cursor_color") {
		const auto view = DX12DrawTextureCaptureUtils::CaptureCursor(device, nullptr, key == L"cursor_color");
		if (view && view->resource) {
			targetTex = view->resource;
			targetFmt = view->desc.Format;
			fallbackState = DX12ModTextureReadState;
			hasFallbackState = true;
		}
	} else if (key == L"iniparams") {
		const auto view = DX12DrawTextureCaptureUtils::CaptureIniParams(device, nullptr, 0);
		if (view && view->resource) {
			targetTex = view->resource;
			targetFmt = view->desc.Format;
			fallbackState = DX12ModTextureReadState;
			hasFallbackState = true;
		}
	} else if (ParseEncodedPoolSpec(targetName, poolName, poolSlot, poolTemplate)) {
		std::shared_ptr<const DX12TextureView> view;
		std::wstring templateKey;
		const std::wstring scoped = iniNamespace.empty() ? poolName :
			Bunny::IniDocumentText::MakeNamespacedSectionName(poolName, std::wstring(iniNamespace));
		{
			AcquireSRWLockExclusive(&gModLock);
			auto it = gFileTexturePools.find(scoped);
			if (it == gFileTexturePools.end())
				it = gFileTexturePools.find(poolName);
			if (it != gFileTexturePools.end() && it->second) {
				auto *root = it->second->ResolveRoot();
				uint32_t mf = UINT32_MAX;
				bool explicitlyUnbound = false;
				if (!poolTemplate) {
					if (const auto *published = root->ReadSlot(poolSlot, mf)) {
						view = *published;
						explicitlyUnbound = !view;
					}
				}
				if (!view && !explicitlyUnbound && (poolTemplate || poolSlot < root->size)) {
					const std::wstring rootName = root->name.empty() ? it->first : root->name;
					const std::wstring slotKey = L"\x1f" + rootName + L"[" + (poolTemplate ? L"template" : std::to_wstring(poolSlot)) + L"]";
					const bool hasTemplateData = !root->resource.filename.empty() || !root->resource.data.empty();
					if (hasTemplateData) {
						templateKey = slotKey;
						if (!gModResources.contains(templateKey)) {
							Bunny::ResourceConfig cfg = root->resource;
							cfg.section = templateKey;
							cfg.originalSection = templateKey;
							gModResources.emplace(templateKey, std::move(cfg));
						}
					} else if (!poolTemplate && (gLoadedResources.contains(slotKey) || (gResourceAliases.HasAny() && gResourceAliases.Resolve(slotKey) != slotKey))) {
						templateKey = slotKey;
					}
				}
			}
			ReleaseSRWLockExclusive(&gModLock);
		}
		if (!view && !templateKey.empty()) {
			const std::wstring resolvedKey = gResourceAliases.HasAny() ? gResourceAliases.Resolve(templateKey) : templateKey;
			if (_wcsicmp(resolvedKey.c_str(), L"null") != 0)
				DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, session, resolvedKey, view);
		}
		if (view && view->resource) {
			targetTex = view->resource;
			targetFmt = view->desc.Format;
			fallbackState = DX12ModTextureReadState;
			hasFallbackState = true;
		}
	} else if (MigotoIniCommandListUtils::StartsWithI(key, L"resource") || targetName.front() == L'\x1f') {
		std::wstring resolvedName(targetName);
		if (resolvedName.front() != L'\x1f') {
			if (const auto config = CommandExecutionRuntimeSnapshotTlsRef()) {
				const auto entry = FindResourceDeclaration(*config, resolvedName, iniNamespace);
				if (entry != config->resourceProperties.end())
					resolvedName = entry->second.name;
			}
		}
		if (gResourceAliases.HasAny())
			resolvedName = gResourceAliases.Resolve(resolvedName);
		if (!_wcsicmp(resolvedName.c_str(), L"null"))
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto snapKey = SnapshotKey(resolvedName);
		if (session) {
			if (const auto texIt = session->writtenTextures.find(snapKey); texIt != session->writtenTextures.end() && texIt->second) {
				targetTex = texIt->second->resource;
				targetFmt = texIt->second->format;
				fallbackState = texIt->second->state;
				hasFallbackState = true;
			}
		}
		if (!targetTex) {
			std::shared_ptr<const DX12TextureView> view;
			if (DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, resolvedName, view) ==
				DX12NamedTextureResult::Resolved && view && view->resource) {
				targetTex = view->resource;
				targetFmt = view->desc.Format;
				fallbackState = DX12ModTextureReadState;
				hasFallbackState = true;
			}
		}
		if (!targetTex) {
			if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolvedName)) {
				if (loaded->primaryTextureView && loaded->primaryTextureView->resource) {
					targetTex = loaded->primaryTextureView->resource;
					targetFmt = loaded->primaryTextureView->desc.Format;
					fallbackState = DX12ModTextureReadState;
					hasFallbackState = true;
				} else if (loaded->drawSrvTextureResource) {
					targetTex = loaded->drawSrvTextureResource;
					targetFmt = loaded->format != DXGI_FORMAT_UNKNOWN ? loaded->format : loaded->drawSrvTextureResource->GetDesc().Format;
					fallbackState = DX12ModTextureReadState;
					hasFallbackState = true;
				} else if (loaded->uavResource) {
					targetTex = loaded->uavResource;
				} else if (loaded->resource) {
					targetTex = loaded->resource;
				}
			}
		}
	} else if (key == L"od" || (key.size() >= 2 && key[0] == L'o' && iswdigit(key[1]))) {
		const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
		if (state) {
			const bool isDepth = key == L"od";
			uint32_t slot = 0;
			if (isDepth || (MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 1, &slot) && slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)) {
				const auto meta = state->callerOutputs.Metadata();
				const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(slot);
				if (meta && idx < meta->size() && (*meta)[idx].tracked && (*meta)[idx].retainedResource) {
					targetTex = (*meta)[idx].retainedResource.get();
					targetFmt = static_cast<DXGI_FORMAT>((*meta)[idx].descriptor.viewFormat);
					fallbackState = isDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
					hasFallbackState = true;
				}
			}
		}
	} else if (list && key.size() > 4 && key[2] == L'-') {
		const bool uav = key[3] == L'u';
		const bool srv = key[3] == L't';
		const auto stage = Bunny::ShaderStageFromInitial(key[0]);
		uint32_t slot = 0;
		if (stage != Bunny::CommandListShaderStage::Unknown && (srv || uav) &&
			MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 4, &slot)) {
			const auto rangeType = uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			bool handledByComputeOverride = false;
			if (stage == Bunny::CommandListShaderStage::Compute && computeResources) {
				if (const auto found = computeResources->find({rangeType, slot}); found != computeResources->end()) {
					handledByComputeOverride = true;
					const auto &ref = found->second;
					if (ref.texture && ref.texture->resource) {
						targetTex = ref.texture->resource;
						targetFmt = ref.texture->desc.Format;
						fallbackState = DX12ModTextureReadState;
						hasFallbackState = true;
					} else if (!ref.name.empty() && _wcsicmp(ref.name.c_str(), L"null") != 0) {
						return DX12EvaluateHammingDistance(device, list, session, nullptr, ref.name, iniNamespace, argName);
					}
				}
			}
			if (!handledByComputeOverride && list) {
				std::vector<DX12CurrentShaderResourceBinding> bindings;
				const auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
				if (const auto *binding = DX12FindObservedBinding(list, stage, slot, rangeType, state, bindings)) {
					if (!binding->rootDescriptor && binding->hasDescriptor) {
						if (srv) {
							DescriptorRecord record;
							if (DX12DescriptorHeapShadowUtils::FindLatestDescriptor(binding->descriptor.cpuHandle, &record)) {
								if (record.kindId == DescriptorKind::SRV_ID) {
									if (record.staticReplacement && record.staticReplacement->resource) {
										targetTex = record.staticReplacement->resource;
										targetFmt = record.staticReplacement->desc.Format;
										fallbackState = DX12ModTextureReadState;
										hasFallbackState = true;
									} else {
										targetTex.Attach(DX12AcquireTrackedViewResource(record.resource, record.viewResourceGeneration));
										targetFmt = record.hasDesc ? record.srv.Format : DXGI_FORMAT_UNKNOWN;
										if (record.hasDesc && record.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
											targetMostDetailedMip = record.srv.Texture2D.MostDetailedMip;
											targetMipLevels = record.srv.Texture2D.MipLevels;
										}
										fallbackState = stage == Bunny::CommandListShaderStage::Compute ?
											D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
										hasFallbackState = true;
									}
								}
								ReleaseDescriptorRecordResources(&record);
							} else if (DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews)) {
								DX12DescriptorSummary nativeDesc{};
								if (binding->descriptor.hasResourceDesc &&
									binding->descriptor.viewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
									binding->descriptor.resource) {
									nativeDesc = binding->descriptor;
								} else {
									DX12FindNativeTexture2DSrv(binding->descriptor.cpuHandle, &nativeDesc);
								}
								if (nativeDesc.resource) {
									targetTex.Attach(DX12AcquireTrackedViewResource(nativeDesc.resource, nativeDesc.viewResourceGeneration));
									targetFmt = nativeDesc.viewFormat != 0
										? static_cast<DXGI_FORMAT>(nativeDesc.viewFormat)
										: (nativeDesc.hasResourceDesc ? nativeDesc.resourceDesc.Format : DXGI_FORMAT_UNKNOWN);
									fallbackState = stage == Bunny::CommandListShaderStage::Compute ?
										D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
									hasFallbackState = true;
								}
							}
						} else if (binding->descriptor.kind == DescriptorKind::UAV) {
							targetTex.Attach(DX12AcquireTrackedViewResource(binding->descriptor.resource, binding->descriptor.viewResourceGeneration));
							targetFmt = static_cast<DXGI_FORMAT>(binding->descriptor.viewFormat);
							fallbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
							hasFallbackState = true;
						}
					}
				}
			}
		}
	}

	if (!targetTex)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	return DX12EvaluateHammingDistanceForTexture(device, targetTex.Get(), targetFmt,
		fallbackState, hasFallbackState, iniNamespace, argName,
		targetMostDetailedMip, targetMipLevels);
}

static float MatchResourceTextureFilterValue(const DX12CommandExecutionRuntimeSnapshot &snapshot,
	ID3D12Device *device, ID3D12Resource *resource, const DX12DescriptorSummary *summary,
	uint32_t hash, const DrawCallParameters &call, bool candidateOnly, uint32_t extraBindFlags = 0,
	bool exactHashOnly = false, bool *outAnyMatch = nullptr)
{
	if (outAnyMatch)
		*outAnyMatch = false;
	D3D12_RESOURCE_DESC desc{};
	bool hasDesc = false;
	if (summary && summary->hasResourceDesc) {
		desc = summary->resourceDesc;
		hasDesc = true;
	} else if (resource) {
		desc = resource->GetDesc();
		hasDesc = true;
	}
	uint32_t candidateHashes[6]{};
	size_t candidateHashCount = 0;
	const auto pushCandidateHash = [&](uint32_t h) {
		if (h == 0)
			return;
		for (size_t i = 0; i < candidateHashCount; ++i) {
			if (candidateHashes[i] == h)
				return;
		}
		if (candidateHashCount < std::size(candidateHashes))
			candidateHashes[candidateHashCount++] = h;
	};
	pushCandidateHash(hash);
	if (!exactHashOnly) {
		if (summary && summary->huntHash)
			pushCandidateHash(summary->huntHash);
		if (resource) {
			uint32_t trackedHash = 0;
			if (DX12TryGetTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(resource), &trackedHash))
				pushCandidateHash(trackedHash);
		}
		if (summary && summary->resource && summary->hasResourceDesc && device)
			pushCandidateHash(DX12TextureHashUtils::DescriptorHuntHash(device, *summary));
		if (hasDesc) {
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture2DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture1DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
				pushCandidateHash(DX12TextureHashUtils::Dx11StyleTexture3DDescHash(desc, 0));
			else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && resource) {
				const D3D12_GPU_VIRTUAL_ADDRESS va = resource->GetGPUVirtualAddress();
				if (va) {
					DX12BufferResourceSummary bufSummary{};
					const UINT64 queryBytes = (summary && summary->bufferViewBytes) ? summary->bufferViewBytes : desc.Width;
					if (DX12ResolveBufferResourceByGpuVa(va, queryBytes ? queryBytes : 1u, &bufSummary))
						pushCandidateHash(DX12HashBufferResourceView(&bufSummary, va, queryBytes ? queryBytes : 1u));
				}
			}
		}
	}

	const auto drawMatches = [&](const Bunny::TextureOverrideConfig &cfg) {
		return TextureOverrideMatchesDrawContext(cfg,
			call.VertexCount, call.IndexCount, call.InstanceCount,
			call.FirstVertex, call.FirstIndex, call.FirstInstance);
	};
	const auto later = [](const Bunny::TextureOverrideConfig &left, const Bunny::TextureOverrideConfig &right) {
		if (bool(left.dimensions) != bool(right.dimensions))
			return bool(left.dimensions);
		if (left.matchPriority != right.matchPriority)
			return left.matchPriority > right.matchPriority;
		return left.section > right.section;
	};
	Bunny::TextureMatchViewContext viewCtx{};
	viewCtx.extraBindFlags |= extraBindFlags;
	if (summary) {
		if (summary->kind == DescriptorKind::SRV) {
			viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::SHADER_RESOURCE);
			if (summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
				summary->viewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)
				viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::TextureCube);
			if (summary->viewDimension == D3D12_SRV_DIMENSION_BUFFER) {
				if (summary->bufferViewRaw)
					viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
				if (summary->structureByteStride) {
					viewCtx.structureByteStride = summary->structureByteStride;
					viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
				}
			}
		} else if (summary->kind == DescriptorKind::UAV) {
			viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS);
			if (summary->viewDimension == D3D12_UAV_DIMENSION_BUFFER ||
				(hasDesc && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
				if (summary->bufferViewRaw)
					viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferAllowRawViews);
				if (summary->structureByteStride) {
					viewCtx.structureByteStride = summary->structureByteStride;
					viewCtx.extraMiscFlags |= static_cast<uint32_t>(Bunny::ResourceMiscFlags::BufferStructured);
				}
				const UINT64 bytes = summary->bufferViewBytes ? summary->bufferViewBytes :
					(summary->viewSize ? summary->viewSize : (hasDesc ? desc.Width : 0));
				if (bytes > 0) {
					viewCtx.hasUavByteWidth = true;
					viewCtx.uavByteWidth = bytes;
				}
			}
		} else if (summary->kind == DescriptorKind::RTV) {
			viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET);
		} else if (summary->kind == DescriptorKind::DSV) {
			viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::DEPTH_STENCIL);
		} else if (summary->kind == DescriptorKind::CBV) {
			viewCtx.extraBindFlags |= static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER);
		}
	}
	if (!viewCtx.hasUavByteWidth &&
		(viewCtx.extraBindFlags & static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS)) != 0 &&
		hasDesc && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		const UINT64 bytes = (summary && summary->bufferViewBytes) ? summary->bufferViewBytes :
			((summary && summary->viewSize) ? summary->viewSize : desc.Width);
		if (bytes > 0) {
			viewCtx.hasUavByteWidth = true;
			viewCtx.uavByteWidth = bytes;
		}
	}
	bool anyMatch = false;
	const Bunny::TextureOverrideConfig *selected = nullptr;
	const auto consider = [&](const Bunny::TextureOverrideConfig *cfg) {
		if (!cfg || !drawMatches(*cfg))
			return;
		anyMatch = true;
		if (cfg->filterIndex == migoto::UnsetShaderFilterIndex)
			return;
		if (!selected || later(*cfg, *selected))
			selected = cfg;
	};
	for (size_t hi = 0; hi < candidateHashCount; ++hi) {
		if (const auto bucket = snapshot.textureOverridesByHash.find(candidateHashes[hi]); bucket != snapshot.textureOverridesByHash.end()) {
			for (const auto &triggered : bucket->second) {
				if (triggered.config && triggered.config->hasMatchUavBytes &&
					(!viewCtx.hasUavByteWidth || !triggered.config->MatchesUavBytes(viewCtx.uavByteWidth)))
					continue;
				consider(triggered.config);
				if (candidateOnly && anyMatch) {
					if (outAnyMatch)
						*outAnyMatch = true;
					return 1.0f;
				}
			}
		}
	}
	if (!exactHashOnly && hasDesc && snapshot.hasAnyDimensionRules) {
		UINT heapType = D3D12_HEAP_TYPE_DEFAULT;
		if (summary && summary->hasResourceHeapType) {
			heapType = summary->resourceHeapType;
		} else if (resource) {
			D3D12_HEAP_PROPERTIES props{};
			if (SUCCEEDED(resource->GetHeapProperties(&props, nullptr)))
				heapType = static_cast<UINT>(props.Type);
		}
		Bunny::TextureDimensionMatch::Usage usages[2];
		const size_t usageCount = Bunny::TextureDimensionMatch::UsagesForResource(heapType, desc, usages);
		if (usageCount > 0) {
			const uint64_t resolution = DX12GetTextureMatchResolution();
			for (size_t u = 0; u < usageCount; ++u) {
				for (const auto &triggered : snapshot.textureOverridesByUsage[usages[u]]) {
					if (!triggered.config || !triggered.config->dimensions)
						continue;
					if (!triggered.config->dimensions->Matches(desc, resolution, heapType, viewCtx))
						continue;
					consider(triggered.config);
					if (candidateOnly && anyMatch)
						return 1.0f;
				}
			}
		}
	}
	if (outAnyMatch)
		*outAnyMatch = anyMatch;
	if (!anyMatch)
		return 0.0f;
	if (candidateOnly)
		return 1.0f;
	return migoto::MatchedShaderFilterValue(selected ? selected->filterIndex : migoto::UnsetShaderFilterIndex);
}

float DX12EvaluateTargetTextureFilter(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12CustomComputeSession *session, const DX12DispatchSlotMap *computeResources,
	std::wstring_view targetName, std::wstring_view iniNamespace,
	const DrawCallParameters &call, bool candidateOnly, const DX12ThisTargetInfo *thisTarget)
{
	const float unbound = candidateOnly ? 0.0f : -0.0f;
	if (targetName.empty())
		return unbound;
	const std::wstring key = Bunny::IniDocumentText::ToLower(std::wstring(targetName));
	if (key == L"null")
		return unbound;
	const auto snapshot = CommandExecutionRuntimeSnapshotTlsRef();
	if (!snapshot)
		return unbound;

	if (key == L"this") {
		if (!thisTarget || !thisTarget->resource)
			return unbound;
		return MatchResourceTextureFilterValue(*snapshot, device, thisTarget->resource,
			thisTarget->descriptorSummary, thisTarget->huntHash, call, candidateOnly, thisTarget->extraBindFlags);
	}
	DX12BackBufferSelect bbSelect = DX12BackBufferSelect::Active;
	if (ParseBackBufferSelect(key, bbSelect)) {
		ComPtr<ID3D12Resource> bb;
		if (!DX12RuntimeState::AcquireCurrentBackBuffer(&bb, bbSelect) || !bb)
			return unbound;
		return MatchResourceTextureFilterValue(*snapshot, device, bb.Get(), nullptr, 0, call, candidateOnly,
			static_cast<uint32_t>(CustomResourceBindFlags::RENDER_TARGET));
	}
	if (key == L"iniparams" || key == L"cursor_mask" || key == L"cursor_color")
		return 0.0f;

	std::wstring poolName;
	size_t poolSlot = 0;
	bool poolTemplate = false;
	if (ParseEncodedPoolSpec(targetName, poolName, poolSlot, poolTemplate)) {
		if (poolTemplate)
			return unbound;
		std::shared_ptr<const DX12TextureView> view;
		std::wstring slotKey;
		const std::wstring scoped = iniNamespace.empty() ? poolName :
			Bunny::IniDocumentText::MakeNamespacedSectionName(poolName, std::wstring(iniNamespace));
		DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
		auto it = gFileTexturePools.find(scoped);
		if (it == gFileTexturePools.end())
			it = gFileTexturePools.find(poolName);
		if (it != gFileTexturePools.end() && it->second) {
			auto *root = it->second->ResolveRoot();
			uint32_t mf = UINT32_MAX;
			if (const auto *published = root->ReadSlot(poolSlot, mf))
				view = *published;
			if (!view && poolSlot < root->size) {
				const std::wstring rootName = root->name.empty() ? it->first : root->name;
				slotKey = L"\x1f" + rootName + L"[" + std::to_wstring(poolSlot) + L"]";
			}
		}
		ReleaseSRWLockShared(&gModLock);
		if (view && view->resource)
			return MatchResourceTextureFilterValue(*snapshot, device, view->resource.Get(), nullptr, 0, call, candidateOnly);
		if (!slotKey.empty())
			return DX12EvaluateTargetTextureFilter(device, list, session, computeResources, slotKey, {}, call, candidateOnly, thisTarget);
		return unbound;
	}
	if (MigotoIniCommandListUtils::StartsWithI(key, L"resource") || targetName.front() == L'\x1f') {
		std::wstring resolvedName(targetName);
		if (resolvedName.front() != L'\x1f') {
			const auto entry = FindResourceDeclaration(*snapshot, resolvedName, iniNamespace);
			if (entry != snapshot->resourceProperties.end())
				resolvedName = entry->second.name;
			if (gResourceAliases.HasAny())
				resolvedName = gResourceAliases.Resolve(resolvedName);
			if (!_wcsicmp(resolvedName.c_str(), L"null"))
				return unbound;
		}
		const auto snapKey = SnapshotKey(resolvedName);
		if (session) {
			if (const auto tIt = session->writtenTextures.find(snapKey); tIt != session->writtenTextures.end() && tIt->second && tIt->second->resource)
				return MatchResourceTextureFilterValue(*snapshot, device, tIt->second->resource.Get(), nullptr, 0, call, candidateOnly);
			if (const auto bIt = session->writtenBuffers.find(snapKey); bIt != session->writtenBuffers.end() && bIt->second && bIt->second->view.resource)
				return MatchResourceTextureFilterValue(*snapshot, device, bIt->second->view.resource.Get(), nullptr, 0, call, candidateOnly);
		}
		std::shared_ptr<const DX12TextureView> view;
		if (DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, resolvedName, view) ==
			DX12NamedTextureResult::Resolved && view && view->resource)
			return MatchResourceTextureFilterValue(*snapshot, device, view->resource.Get(), nullptr, 0, call, candidateOnly);
		if (const auto loaded = EnsureLoadedResourceForPreSkin(device, resolvedName)) {
			ID3D12Resource *backing = loaded->uavResource ? loaded->uavResource :
				(loaded->drawSrvTextureResource ? loaded->drawSrvTextureResource :
					(loaded->soBuffer ? loaded->soBuffer : loaded->resource));
			if (!backing && loaded->primaryTextureView)
				backing = loaded->primaryTextureView->resource.Get();
			if (backing)
				return MatchResourceTextureFilterValue(*snapshot, device, backing, nullptr, 0, call, candidateOnly);
		}
		return unbound;
	}

	const auto *state = list ? DX12CommandListRuntime::GetStatePtrFast(list) : nullptr;
	if (!state)
		return unbound;

	if (key == L"ib" || (key.size() > 2 && key.starts_with(L"vb"))) {
		const bool isIb = key == L"ib";
		D3D12_GPU_VIRTUAL_ADDRESS addr = 0;
		UINT bytes = 0;
		UINT stride = 0;
		uint32_t vbSlot = 0;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		if (isIb) {
			if (!state->ia.hasIndexBuffer || !state->ia.indexBuffer.BufferLocation)
				return unbound;
			addr = state->ia.indexBuffer.BufferLocation;
			bytes = state->ia.indexBuffer.SizeInBytes;
			fmt = state->ia.indexBuffer.Format;
		} else {
			if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &vbSlot) ||
				vbSlot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
				!state->ia.hasVertexBuffer[vbSlot] || !state->ia.vertexBuffers[vbSlot].BufferLocation)
				return unbound;
			addr = state->ia.vertexBuffers[vbSlot].BufferLocation;
			bytes = state->ia.vertexBuffers[vbSlot].SizeInBytes;
			stride = state->ia.vertexBuffers[vbSlot].StrideInBytes;
		}
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveTrackedBufferResourceByGpuVa(addr, bytes ? bytes : 1u, &summary) &&
			!DX12ResolveBufferResourceByGpuVa(addr, bytes ? bytes : 1u, &summary))
			return unbound;
		const uint32_t extraFlags = static_cast<uint32_t>(
			isIb ? CustomResourceBindFlags::INDEX_BUFFER : CustomResourceBindFlags::VERTEX_BUFFER);
		if (DX12HotPathState::trackRegionHashes.load(std::memory_order_relaxed)) {
			UINT64 regionOffset = 0;
			UINT64 regionSize = bytes;
			if (isIb) {
				const UINT idxStride = fmt == DXGI_FORMAT_R16_UINT ? 2u : (fmt == DXGI_FORMAT_R32_UINT ? 4u : 0u);
				if (idxStride && call.IndexCount) {
					regionOffset = static_cast<UINT64>(call.FirstIndex) * idxStride;
					const UINT64 avail = regionOffset < bytes ? (bytes - regionOffset) : 0ull;
					regionSize = (std::min)(avail, static_cast<UINT64>(call.IndexCount) * idxStride);
				}
			} else if (stride) {
				const UINT64 firstV = call.FirstVertex > 0 ? static_cast<UINT64>(call.FirstVertex) : 0ull;
				if (call.VertexCount) {
					regionOffset = firstV * stride;
					const UINT64 avail = regionOffset < bytes ? (bytes - regionOffset) : 0ull;
					regionSize = (std::min)(avail, static_cast<UINT64>(call.VertexCount) * stride);
				} else if (call.IndexCount) {
					regionOffset = firstV * stride;
					const UINT64 avail = regionOffset < bytes ? (bytes - regionOffset) : 0ull;
					const UINT64 estVerts = (3ull * call.IndexCount + 10ull) / 20ull + 3ull;
					regionSize = (std::min)(avail, estVerts * stride);
				}
			}
			uint32_t regionHash = 0;
			if (regionSize && DX12ComputeOrCachedBufferRegionCrc32c(addr, regionOffset, regionSize, &regionHash) && regionHash != 0) {
				bool regionMatched = false;
				const float regionVal = MatchResourceTextureFilterValue(*snapshot, device, summary.resource, nullptr,
					regionHash, call, candidateOnly, extraFlags, true, &regionMatched);
				if (regionMatched)
					return regionVal;
			}
		}
		const uint32_t hash = isIb ?
			DX12HashIaBufferContentView(addr, bytes, 0, fmt, 0) :
			DX12HashIaBufferContentView(addr, bytes, stride, DXGI_FORMAT_UNKNOWN, vbSlot);
		return MatchResourceTextureFilterValue(*snapshot, device, summary.resource, nullptr, hash, call, candidateOnly, extraFlags);
	}
	if (key == L"od" || (key.size() >= 2 && key[0] == L'o' && iswdigit(key[1]))) {
		const bool isDepth = key == L"od";
		uint32_t slot = 0;
		if (!isDepth && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 1, &slot) || slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT))
			return unbound;
		const auto meta = state->callerOutputs.Metadata();
		const size_t idx = isDepth ? D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT : static_cast<size_t>(slot);
		if (!meta || idx >= meta->size() || !(*meta)[idx].tracked || !(*meta)[idx].retainedResource)
			return unbound;
		const auto &out = (*meta)[idx];
		return MatchResourceTextureFilterValue(*snapshot, device, out.retainedResource.get(), &out.descriptor,
			out.descriptor.huntHash, call, candidateOnly,
			static_cast<uint32_t>(isDepth ? CustomResourceBindFlags::DEPTH_STENCIL : CustomResourceBindFlags::RENDER_TARGET));
	}
	if (key.size() >= 3 && key.starts_with(L"so")) {
		uint32_t slot = 0;
		if (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) || slot >= D3D12_SO_BUFFER_SLOT_COUNT ||
			!state->streamOutputViews[slot].BufferLocation)
			return unbound;
		const auto &soView = state->streamOutputViews[slot];
		DX12BufferResourceSummary summary{};
		if (!DX12ResolveTrackedBufferResourceByGpuVa(soView.BufferLocation, soView.SizeInBytes ? soView.SizeInBytes : 1u, &summary) &&
			!DX12ResolveBufferResourceByGpuVa(soView.BufferLocation, soView.SizeInBytes ? soView.SizeInBytes : 1u, &summary))
			return unbound;
		const uint32_t hash = DX12HashBufferResourceView(&summary, soView.BufferLocation, soView.SizeInBytes ? soView.SizeInBytes : 1u);
		return MatchResourceTextureFilterValue(*snapshot, device, summary.resource, nullptr, hash, call, candidateOnly,
			static_cast<uint32_t>(CustomResourceBindFlags::STREAM_OUTPUT));
	}
	if (key.size() > 4 && key[2] == L'-') {
		const bool cbv = key.compare(3, 2, L"cb") == 0;
		const bool uav = key[3] == L'u';
		const bool srv = key[3] == L't';
		const auto stage = Bunny::ShaderStageFromInitial(key[0]);
		uint32_t slot = 0;
		if (stage == Bunny::CommandListShaderStage::Unknown || (!cbv && !uav && !srv) ||
			!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, cbv ? 5 : 4, &slot))
			return unbound;
		const auto rangeType = cbv ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV :
			(uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
		if (srv) {
			const Bunny::CommandListTarget target{Bunny::CommandListTargetKind::ShaderResource, stage, slot};
			const DX12TextureFilterQuery query{*snapshot, target, call, candidateOnly};
			if (stage == Bunny::CommandListShaderStage::Compute && computeResources) {
				if (const auto found = computeResources->find({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot}); found != computeResources->end())
					return query.Observed(device, list, &found->second, session, DX12ModGetReloadGenerationFast());
			}
			return query.Observed(device, list);
		}
		if (stage == Bunny::CommandListShaderStage::Compute && computeResources) {
			if (const auto found = computeResources->find({rangeType, slot}); found != computeResources->end()) {
				if (!_wcsicmp(found->second.name.c_str(), L"null"))
					return unbound;
				if (found->second.texture && found->second.texture->resource)
					return MatchResourceTextureFilterValue(*snapshot, device, found->second.texture->resource.Get(), nullptr, 0, call, candidateOnly);
				if (!found->second.name.empty())
					return DX12EvaluateTargetTextureFilter(device, list, session, nullptr, found->second.name, iniNamespace, call, candidateOnly, thisTarget);
				return unbound;
			}
		}
		std::vector<DX12CurrentShaderResourceBinding> bindings;
		const auto *binding = DX12FindObservedBinding(list, stage, slot, rangeType, state, bindings);
		if (!binding)
			return unbound;
		if (binding->rootDescriptor && binding->gpuVirtualAddress) {
			DX12BufferResourceSummary alloc{};
			const auto res = DX12AcquireObservedBuffer(device, list, binding->gpuVirtualAddress, alloc);
			if (!res)
				return unbound;
			const uint32_t hash = DX12HashBufferResourceView(&alloc, binding->gpuVirtualAddress, alloc.viewSize);
			return MatchResourceTextureFilterValue(*snapshot, device, res.Get(), nullptr, hash, call, candidateOnly,
				static_cast<uint32_t>(cbv ? CustomResourceBindFlags::CONSTANT_BUFFER : CustomResourceBindFlags::UNORDERED_ACCESS));
		}
		if (!binding->hasDescriptor)
			return unbound;
		if (cbv && binding->descriptor.gpuVirtualAddress) {
			DX12BufferResourceSummary alloc{};
			const auto res = DX12AcquireObservedBuffer(device, list, binding->descriptor.gpuVirtualAddress, alloc);
			if (!res)
				return unbound;
			const uint32_t hash = DX12HashBufferResourceView(&alloc, binding->descriptor.gpuVirtualAddress, binding->descriptor.cbvSize);
			return MatchResourceTextureFilterValue(*snapshot, device, res.Get(), nullptr, hash, call, candidateOnly,
				static_cast<uint32_t>(CustomResourceBindFlags::CONSTANT_BUFFER));
		}
		ComPtr<ID3D12Resource> res;
		res.Attach(DX12AcquireTrackedViewResource(binding->descriptor.resource, binding->descriptor.viewResourceGeneration));
		if (!res)
			return unbound;
		return MatchResourceTextureFilterValue(*snapshot, device, res.Get(), &binding->descriptor,
			binding->descriptor.huntHash, call, candidateOnly,
			static_cast<uint32_t>(CustomResourceBindFlags::UNORDERED_ACCESS));
	}
	return unbound;
}

class ComputeBufferBindings {
public:
	ComputeBufferBindings(ID3D12Device *device, const DX12RecordingBufferSnapshots *recording, DX12CustomComputeSession &session)
		: device(device), recording(recording), session(session) {}

	bool Prepare(const std::wstring &name, ResolvedBinding &slot, bool fullWindow = false, bool staticData = false)
	{
		const bool null = !_wcsicmp(name.c_str(), L"null");
		DX12ComputeBufferSource source;
		if (!null && !ResolveComputeBufferSource(device, name, recording, session, source))
			return false;
		if (source.view.resource)
			source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
		return PrepareSource(null ? std::wstring{} : name, source, slot, fullWindow, staticData);
	}

	bool PrepareRef(const DX12ComputeResourceRef &reference, ResolvedBinding &slot, bool fullWindow = false, bool staticData = false)
	{
		if (reference.directRegion) {
			DX12ComputeBufferSource source;
			source.view = *reference.directRegion;
			source.state = source.view.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : source.view.readState;
			source.residentUpload = source.view.immutableUpload;
			if (source.view.resource)
				source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
			return PrepareSource({}, source, slot, fullWindow, staticData);
		}
		return Prepare(reference.name, slot, fullWindow, staticData);
	}

	bool PrepareGameRoot(ID3D12GraphicsCommandList *list, DX12InheritedComputeView &game, const ComputeBinding &binding, ResolvedBinding &slot)
	{
		DX12BufferResourceSummary allocation;
		const auto address = game.rootAddress;
		auto resource = AcquireRootBuffer(device, address, allocation);
		if (!resource)
			return false;
		if (binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
				game.resource = resource;
			return PrepareRootView(list, binding, allocation, resource, slot);
		}

		constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		const UINT window = binding.constantWindow;
		if (address % alignment || !window)
			return false;
		const auto bytes = (std::min)(UINT64(window), allocation.resourceDesc.Width - allocation.resourceOffset);
		if (bytes % alignment == 0) {
			// The native binding already permits constant reads. Keep its complete read state intact.
			slot.cbv = {address, static_cast<UINT>(bytes)};
			slot.resource = resource;
			return true;
		}
		DX12ComputeBufferSource source;
		if (!GetBufferCopyState(list, allocation, source.state)) {
			// Unknown default-heap state on short-tail root CBV: copy in-state via Root CBV compute shader.
			const UINT paddedBytes = static_cast<UINT>((bytes + alignment - 1) / alignment * alignment);
			DX12DispatchBuffer blit;
			if (!blit.PrepareRootCbvBlit(device, resource, address, static_cast<UINT>(bytes), paddedBytes))
				return false;
			slot.cbv = blit.descriptor;
			slot.resource = blit.buffer;
			slot.workingRead = true;
			slot.initialState = blit.state;
			slot.readState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			copies.push_back(std::move(blit));
			return true;
		}
		source.view = {resource, bytes, 0, DXGI_FORMAT_UNKNOWN, allocation.resourceOffset};
		return PrepareSource({}, source, slot, false, false);
	}

	bool CanCopy(const ComputeUses &working) const
	{
		return std::ranges::none_of(copies, [&](const auto &buffer) {
			const auto input = working.find(buffer.copy.view.resource.Get());
			return input != working.end() && input->second.write;
		});
	}

	void RecordCopies(ID3D12GraphicsCommandList *list) const
	{
		for (const auto &buffer : copies) {
			buffer.RecordCopy(list);
			Retain(list, session, buffer.copy.view.resource.Get());
			Retain(list, session, buffer.zero.Get());
			if (buffer.rootBlitter) {
				Retain(list, session, buffer.rootBlitter->cbvRoot.Get());
				Retain(list, session, buffer.rootBlitter->cbvPipeline.Get());
				Retain(list, session, buffer.rootBlitter->srvRoot.Get());
				Retain(list, session, buffer.rootBlitter->srvPipeline.Get());
				Retain(list, session, buffer.rootBlitter->uavRoot.Get());
				Retain(list, session, buffer.rootBlitter->uavPipeline.Get());
			}
		}
	}

	void AppendCopyRestores(std::vector<D3D12_RESOURCE_BARRIER> &after) const
	{
		// A closed list can be replayed with new game data.
		for (const auto &buffer : copies)
			if (buffer.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				after.push_back(Transition(buffer.buffer.Get(), buffer.state, buffer.StagingResetState()));
	}

	void WriteBackOutputs(ID3D12GraphicsCommandList *list) const
	{
		for (const auto &buffer : copies)
			if (buffer.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				buffer.WriteBack(list);
	}

	void AddCopyReads(DX12ComputeResourceSet &reads) const
	{
		for (const auto &buffer : copies)
			if (buffer.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
				reads.Add(buffer.copy.view.resource.Get());
	}

	ID3D12Resource *CanonicalSourceFor(ID3D12Resource *slotResource) const
	{
		if (!slotResource)
			return nullptr;
		for (const auto &buffer : copies) {
			if (buffer.buffer.Get() == slotResource && buffer.copy.view.resource)
				return buffer.copy.view.resource.Get();
		}
		return slotResource;
	}

private:
	bool PrepareRootView(ID3D12GraphicsCommandList *list, const ComputeBinding &binding,
		const DX12BufferResourceSummary &allocation, const ComPtr<ID3D12Resource> &resource, ResolvedBinding &slot)
	{
		const UINT stride = binding.raw ? sizeof(UINT) : binding.layout.stride;
		const bool write = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		const auto flags = allocation.resourceDesc.Flags;
		if ((!binding.structured && !binding.raw) || !stride || stride % sizeof(UINT) ||
			(write ? !(flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
			(flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) ||
			(allocation.hasCurrentState && allocation.currentState == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE))
			return false;
		const UINT64 offset = allocation.resourceOffset;
		const UINT64 elements = (allocation.resourceDesc.Width - offset) / stride;
		if (!SetView(slot, binding, {DXGI_FORMAT_UNKNOWN, stride}, elements * stride))
			return false;
		if (offset % stride == 0 && (!binding.raw || offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0)) {
			slot.resource = resource;
			slot.firstElement = offset / stride;
			return true;
		}
		// FirstElement is measured in whole structures. Preserve the game's exact
		// byte origin on each replay when a table descriptor cannot express it.
		DX12ComputeBufferSource source;
		if (!GetBufferCopyState(list, allocation, source.state,
			write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
			// Unknown default-heap state on non-whole-element root SRV/UAV: copy in-state via Root SRV/UAV compute shader.
			const UINT64 copyBytes = elements * stride;
			if (!copyBytes || copyBytes > UINT_MAX)
				return false;
			DX12DispatchBuffer blit;
			if (!blit.PrepareRootViewBlit(device, resource, resource->GetGPUVirtualAddress() + offset,
					static_cast<UINT>(copyBytes), write))
				return false;
			slot.resource = blit.buffer;
			copies.push_back(std::move(blit));
			return true;
		}
		source.view = {resource, elements * stride, stride, slot.format, offset};
		DX12DispatchBuffer copy;
		if (!copy.PrepareViewCopy(device, std::move(source), write))
			return false;
		slot.resource = copy.buffer;
		copies.push_back(std::move(copy));
		return true;
	}

	bool PrepareSource(const std::wstring &name, const DX12ComputeBufferSource &source, ResolvedBinding &slot, bool fullWindow, bool staticData)
	{
		DX12DispatchBuffer constant;
		if (!constant.PrepareConstant(device, name, source, fullWindow, staticData))
			return false;
		slot.cbv = constant.descriptor;
		slot.resource = constant.buffer;
		slot.workingRead = slot.resource != nullptr;
		slot.initialState = constant.state;
		slot.readState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
		if (constant.copy.view.resource)
			copies.push_back(std::move(constant));
		return true;
	}

	ID3D12Device *device;
	const DX12RecordingBufferSnapshots *recording;
	DX12CustomComputeSession &session;
	std::vector<DX12DispatchBuffer> copies;
};

static void BuildComputeBarriers(const ComputeUses &working, std::vector<D3D12_RESOURCE_BARRIER> &before,
	std::vector<D3D12_RESOURCE_BARRIER> &after)
{
	for (const auto &[resource, use] : working) {
		constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		const auto current = use.initialState;
		if (use.write && current == uav) {
			D3D12_RESOURCE_BARRIER order{};
			order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			order.UAV.pResource = resource;
			before.push_back(order);
		} else if (use.write) {
			before.push_back(Transition(resource, current, uav));
			if (use.restoreInitialAfterWrite)
				after.push_back(Transition(resource, uav, current));
		} else if ((current & use.readState) != use.readState) {
			before.push_back(Transition(resource, current, use.readState));
			after.push_back(Transition(resource, use.readState, current));
		}
	}
}

static void PublishComputeWrites(const std::vector<ResolvedBinding> &resolved, DX12CustomComputeSession &session, bool unconditional)
{
	for (const auto &slot : resolved) {
		if (!slot.workingWrite)
			continue;
		if (slot.resource && !slot.recordingBuffer && !slot.recordingTexture)
			DX12BumpResourceContentGeneration(slot.resource.Get());
		if (auto *preSkin = session.preSkin) {
			if (slot.recordingBuffer && slot.recordingName == preSkin->outputName)
				preSkin->output = unconditional ? slot.recordingBuffer->view : DX12ComputeBufferSnapshot{};
			else if (slot.sharedPreSkinStride)
				preSkin->output = unconditional ? DX12ComputeBufferSnapshot{
					slot.resource, UINT64(slot.elements) * slot.stride, slot.sharedPreSkinStride} : DX12ComputeBufferSnapshot{};
		}
		if (slot.recordingBuffer) {
			slot.recordingBuffer->state = slot.restoreInitialAfterWrite
				? slot.initialState
				: D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			slot.recordingBuffer->unconditionalWrite = unconditional;
			session.writtenBuffers.insert_or_assign(slot.recordingName, slot.recordingBuffer);
		} else if (slot.recordingTexture) {
			slot.recordingTexture->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			session.writtenTextures.insert_or_assign(slot.recordingName, slot.recordingTexture);
		}
	}
}

struct NativeInputTableSlot
{
	UINT root = UINT_MAX;
	UINT64 offset = 0;
};

static NativeInputTableSlot FindNativeInputSlot(const DX12RootSignatureSummary &root,
	const ComputeBinding &binding, size_t tableCount)
{
	for (const auto &parameter : root.parameters) {
		if (parameter.parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
			(parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_ALL &&
				(!binding.nativeVertexInput || parameter.shaderVisibility != D3D12_SHADER_VISIBILITY_VERTEX)) ||
			parameter.rootParameterIndex >= tableCount)
			continue;
		for (const auto &range : parameter.ranges) {
			if (range.rangeType != binding.type || range.registerSpace || binding.slot < range.baseShaderRegister ||
				binding.slot - range.baseShaderRegister >= range.numDescriptors)
				continue;
			return {parameter.rootParameterIndex, UINT64{range.effectiveOffset} + binding.slot - range.baseShaderRegister};
		}
	}
	return {};
}

struct NativeComputeLayout
{
	const ComputeProgram *program = nullptr;
	ComPtr<ID3D12RootSignature> compute, graphics;
	std::array<NativeInputTableSlot, D3D12_MAX_ROOT_COST / 2> slots;
	std::vector<DX12RootParameterSummary> computeConstants;
};

static thread_local std::array<NativeComputeLayout, 32> nativeLayoutCache;
static thread_local UINT64 nativeLayoutGeneration = 0;

static const NativeComputeLayout *FindNativeComputeLayout(const DX12SimulateContext &state,
	const ComputeProgram &program, UINT64 generation)
{
	if (nativeLayoutGeneration != generation) {
		nativeLayoutCache = {};
		nativeLayoutGeneration = generation;
	}
	const bool readsVertex = program.hasNativeVertexBindings;
	auto *compute = state.computeRootSignature;
	auto *graphics = readsVertex ? state.graphicsRootSignature : nullptr;
	const auto key = (reinterpret_cast<UINT_PTR>(&program) >> 4) ^
		(reinterpret_cast<UINT_PTR>(compute) >> 5) ^ (reinterpret_cast<UINT_PTR>(graphics) >> 6);
	auto &entry = nativeLayoutCache[key % nativeLayoutCache.size()];
	if (entry.program == &program && entry.compute.Get() == compute && entry.graphics.Get() == graphics)
		return &entry;
	if (readsVertex && !graphics)
		return nullptr;
	DX12RootSignatureSummary computeInfo, graphicsInfo;
	if (compute && (!DX12GetRootSignatureSummary(compute, &computeInfo) || !computeInfo.parsed))
		return nullptr;
	if (graphics && (!DX12GetRootSignatureSummary(graphics, &graphicsInfo) || !graphicsInfo.parsed ||
		(graphicsInfo.flags & D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS)))
		return nullptr;
	NativeComputeLayout next;
	for (size_t i = 0; i < program.bindings.size(); ++i) {
		const auto &binding = program.bindings[i];
		if (!binding.nativeTable)
			continue;
		const bool vertex = binding.nativeVertexInput;
		next.slots[i] = FindNativeInputSlot(vertex ? graphicsInfo : computeInfo, binding,
			vertex ? std::size(state.graphicsRootTables) : std::size(state.computeRootTables));
		if (next.slots[i].root == UINT_MAX)
			return nullptr;
	}
	for (auto &parameter : computeInfo.parameters)
		if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
			parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL)
			next.computeConstants.push_back(std::move(parameter));
	next.compute = compute;
	next.graphics = graphics;
	next.program = &program;
	entry = std::move(next);
	return &entry;
}

namespace {

struct NativeComputeScratch
{
	std::vector<ResolvedBinding> resolved;
	std::vector<UINT64> arguments;
	ComputeUses working;
	std::vector<D3D12_RESOURCE_BARRIER> before;
	std::vector<D3D12_RESOURCE_BARRIER> after;

	void Clear()
	{
		resolved.clear();
		arguments.clear();
		working.clear();
		before.clear();
		after.clear();
	}
};

struct NativeComputeScratchGuard
{
	NativeComputeScratch &s;
	bool *releaseFlag;
	~NativeComputeScratchGuard()
	{
		s.Clear();
		if (releaseFlag)
			*releaseFlag = false;
	}
};

struct CustomComputeScratch
{
	std::vector<ResolvedBinding> resolved;
	ComputeUses working;
	std::vector<std::pair<size_t, DX12InheritedComputeView>> inherited;
	std::vector<D3D12_RESOURCE_BARRIER> before;
	std::vector<D3D12_RESOURCE_BARRIER> after;

	void Clear()
	{
		resolved.clear();
		working.clear();
		inherited.clear();
		before.clear();
		after.clear();
	}
};

struct CustomComputeScratchGuard
{
	CustomComputeScratch &s;
	bool *releaseFlag;
	~CustomComputeScratchGuard()
	{
		s.Clear();
		if (releaseFlag)
			*releaseFlag = false;
	}
};

} // namespace

static bool RunComputeWithNativeTables(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	DX12SimulateContext &state, const ComputeProgram &program, const DX12DispatchSlotMap &resources,
	const std::array<UINT, 3> &groups, DX12CustomComputeSession &session, UINT64 generation, std::wstring_view section)
{
	auto *heap = state.cbvSrvUavHeap;
	if (!heap && program.hasNativeBindings)
		return false;
	UINT stride = 0;
	UINT64 base = 0;
	if (heap) {
		if (state.runtimeCbvSrvUavHeapResolved &&
			state.runtimeCbvSrvUavHeap.heap == heap &&
			state.runtimeCbvSrvUavHeap.increment != 0 &&
			state.runtimeCbvSrvUavHeap.gpuStart != 0) {
			stride = state.runtimeCbvSrvUavHeap.increment;
			base = state.runtimeCbvSrvUavHeap.gpuStart;
		} else {
			stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			base = heap->GetGPUDescriptorHandleForHeapStart().ptr;
		}
	}
	if (program.hasNativeBindings && (!stride || !base))
		return false;
	const UINT logicalCount = heap ? DX12DirectDraw::GetLogicalHeapCount(heap) : 0;
	const UINT count = logicalCount ? logicalCount : heap ? heap->GetDesc().NumDescriptors : 0;
	const NativeComputeLayout *layout = nullptr;
	DX12InheritedComputeViews legacyViews;
	const DX12RootSignatureSummary *legacyCompute = nullptr;
	DX12RootSignatureSummary legacyGraphics;
	if (DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::NativeBindings)) {
		layout = FindNativeComputeLayout(state, program, generation);
		if (!layout)
			return false;
		for (const auto &parameter : layout->computeConstants)
			if (!DX12ObservedComputeConstants(state, parameter, generation, ~UINT64{0}))
				return false;
	} else {
		if (nativeLayoutGeneration) {
			nativeLayoutCache = {};
			nativeLayoutGeneration = 0;
		}
		legacyCompute = state.computeRootSignature ? legacyViews.Root(state) : nullptr;
		if (state.computeRootSignature && !legacyCompute)
			return false;
		if (legacyCompute)
			for (const auto &parameter : legacyCompute->parameters)
				if (parameter.parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
					parameter.shaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
					!DX12ObservedComputeConstants(state, parameter, generation, ~UINT64{0}))
					return false;
		if (program.hasNativeVertexBindings && (!state.graphicsRootSignature ||
			!DX12GetRootSignatureSummary(state.graphicsRootSignature, &legacyGraphics) || !legacyGraphics.parsed ||
			(legacyGraphics.flags & D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS)))
			return false;
	}

	static thread_local NativeComputeScratch tlsNativeScratch;
	static thread_local bool tlsNativeScratchInUse = false;
	std::optional<NativeComputeScratch> fallbackScratch;
	const bool usingTlsScratch = !tlsNativeScratchInUse;
	if (usingTlsScratch)
		tlsNativeScratchInUse = true;
	else
		fallbackScratch.emplace();
	NativeComputeScratch &scratch = usingTlsScratch ? tlsNativeScratch : *fallbackScratch;
	NativeComputeScratchGuard scratchGuard{scratch, usingTlsScratch ? &tlsNativeScratchInUse : nullptr};

	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	const auto recording = CurrentRecordingSnapshots(&state);
	auto &resolved = scratch.resolved;
	auto &arguments = scratch.arguments;
	auto &working = scratch.working;
	resolved.resize(program.bindings.size());
	arguments.assign(program.bindings.size(), 0);
	for (size_t i = 0; i < program.bindings.size(); ++i) {
		const auto &binding = program.bindings[i];
		const auto named = resources.find({binding.type, binding.slot});
		if (binding.recordingContext) {
			if (named != resources.end())
				return false;
			continue;
		}
		if (binding.nativeTable) {
			if (named != resources.end())
				return false;
			const auto &tables = binding.nativeVertexInput ? state.graphicsRootTables : state.computeRootTables;
			const auto *legacyRoot = binding.nativeVertexInput ? &legacyGraphics : legacyCompute;
			if (!layout && !legacyRoot)
				return false;
			const NativeInputTableSlot slot = layout ? layout->slots[i] :
				FindNativeInputSlot(*legacyRoot, binding, std::size(tables));
			if (slot.root == UINT_MAX)
				return false;
			const auto &table = tables[slot.root];
			const UINT64 ptr = table.baseDescriptor.ptr;
			if (!table.valid || ptr < base || (ptr - base) % stride)
				return false;
			const UINT64 tableStart = (ptr - base) / stride;
			if (tableStart >= count || slot.offset >= count - tableStart)
				return false;
			arguments[i] = ptr + slot.offset * stride;
		} else {
			auto &slot = resolved[i];
			if (named == resources.end() || !ResolveBuffer(device, list, binding, named->second, session, recording.get(), slot,
					!binding.sharedUav) ||
				!AddComputeUse(working, slot))
				return false;
			const UINT64 address = slot.resource->GetGPUVirtualAddress();
			if (!address)
				return false;
			arguments[i] = address + slot.firstElement * slot.stride;
		}
		if (!arguments[i])
			return false;
	}
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	bindingLock.unlock();

	if (DX12HotPathState::HasAnyFlag(
			DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed),
			DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))
		DX12ModFlushDrawSrvReplacement(list);
	SavedComputeBindings saved(state, SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope internalReplay;
	auto &before = scratch.before;
	auto &after = scratch.after;
	BuildComputeBarriers(working, before, after);
	if (program.readsNativeUav) {
		// The stock Dispatch wrote this inherited UAV. Its descriptor is never
		// decoded on the CPU, so order the read with a queue-wide UAV barrier.
		D3D12_RESOURCE_BARRIER order{};
		order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		before.push_back(order);
	}
	const DX12GpuTimeline::Scope gpu(list, DX12GpuTimeline::Kind::ModDispatch, section, groups[0], groups[1], groups[2]);
	if (!before.empty())
		list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	list->SetComputeRootSignature(DX12WrapperRuntimeUtils::UnwrapRootSignature(program.root.Get()));
	list->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(program.pipeline.Get()));
	for (UINT i = 0; i < program.bindings.size(); ++i) {
		const auto &binding = program.bindings[i];
		if (binding.recordingContext) {
			const LONG frame = program.renderedRecordingContext ? DX12RuntimeState::GetRenderedFrameCount() :
				DX12RuntimeState::GetPresentCount();
			const std::array<UINT, 4> context{static_cast<UINT>(frame),
				static_cast<UINT>(generation), static_cast<UINT>(generation >> 32), 0};
			list->SetComputeRoot32BitConstants(i, static_cast<UINT>(context.size()), context.data(), 0);
		} else if (binding.nativeTable)
			list->SetComputeRootDescriptorTable(i, {arguments[i]});
		else if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
			list->SetComputeRootShaderResourceView(i, arguments[i]);
		else
			list->SetComputeRootUnorderedAccessView(i, arguments[i]);
		Retain(list, session, resolved[i].resource.Get());
	}
	const bool tracing = DX12Mcp::Tracing.load(std::memory_order_relaxed);
	if (tracing) {
		std::vector<const void *> reads;
		std::vector<const void *> writes;
		for (size_t i = 0; i < program.bindings.size() && i < resolved.size(); ++i) {
			ID3D12Resource *res = resolved[i].resource ?
				DX12WrapperRuntimeUtils::UnwrapResource(resolved[i].resource.Get()) : nullptr;
			if (!res)
				continue;
			if (std::find(reads.begin(), reads.end(), res) == reads.end())
				reads.push_back(res);
			if (program.bindings[i].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV &&
				std::find(writes.begin(), writes.end(), res) == writes.end())
				writes.push_back(res);
		}
		ID3D12PipelineState *rawPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(program.pipeline.Get());
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, rawPso);
		DX12Mcp::RecordModDispatch(list, rawPso, groups.data(), reads, writes);
	}
	list->Dispatch(groups[0], groups[1], groups[2]);
	if (!after.empty())
		list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	saved.Restore(list);
	PublishComputeWrites(resolved, session, true);
	if (tracing)
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, state.BoundPipeline());
	Retain(list, session, heap);
	Retain(list, session, program.root.Get());
	Retain(list, session, program.pipeline.Get());
	DX12_PROF_COUNT("Rm.CustomComputeNativeTableDispatches");
	return true;
}

bool DX12RunCustomCompute(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	const Bunny::DX12CustomShaderElementSpec &spec, const DX12DispatchSlotMap &resources,
	const std::array<UINT, 3> &groups, DX12CustomComputeSession &session, const float *localIniParams, UINT64 generation,
	const DX12NamedDispatchOffset *indirect)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModCustomCompute) || !device || !commandList ||
		(!indirect && std::any_of(groups.begin(), groups.end(), [](UINT group) { return !group || group > 65535; })))
		return false;
	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || state->inRenderPass || !state->independentComputeAllowed || state->unknownIndirectRoots ||
		(list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
		DX12_LOG("DX12CustomCompute", "status=recording_state_unavailable,section=%S", spec.section.c_str());
		return false;
	}
	const auto reloadGeneration = generation ? generation : DX12ModGetReloadGenerationFast();
	const auto program = ProgramFor(device, spec, reloadGeneration);
	if (!program) {
		DX12_LOG("DX12CustomCompute", "status=pipeline_unavailable,section=%S", spec.section.c_str());
		return false;
	}
	if (program->directNativeTables)
		return !indirect && RunComputeWithNativeTables(device, list, *state, *program, resources,
			groups, session, reloadGeneration, spec.section);

	static thread_local CustomComputeScratch tlsScratch;
	static thread_local bool tlsScratchInUse = false;
	std::optional<CustomComputeScratch> fallbackScratch;
	const bool usingTlsScratch = !tlsScratchInUse;
	if (usingTlsScratch)
		tlsScratchInUse = true;
	else
		fallbackScratch.emplace();
	CustomComputeScratch &scratch = usingTlsScratch ? tlsScratch : *fallbackScratch;
	CustomComputeScratchGuard scratchGuard{scratch, usingTlsScratch ? &tlsScratchInUse : nullptr};

	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (reloadGeneration != DX12ModGetReloadGenerationFast())
		return false;
	auto &resolved = scratch.resolved;
	auto &working = scratch.working;
	auto &inherited = scratch.inherited;
	resolved.resize(program->bindings.size());
	DX12CapturedTextureReads capturedReads;
	const auto recording = CurrentRecordingSnapshots(state);
	std::optional<DX12GpuDispatchArguments> arguments;
	if (indirect) {
		DX12ComputeBufferSource source;
		if (indirect->explicitBuffer && indirect->explicitBuffer->resource) {
			source = { *indirect->explicitBuffer,
				indirect->explicitBuffer->immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : indirect->explicitBuffer->readState };
		} else {
			const auto name = gResourceAliases.HasAny() ? gResourceAliases.Resolve(indirect->resource) : indirect->resource;
			if (!ResolveComputeBufferSource(device, name, recording.get(), session, source))
				return false;
		}
		source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
		auto *storage = RecordingResources(list);
		arguments.emplace();
		if (!storage || !arguments->Prepare(device, std::move(source), indirect->byteOffset, storage->indirectArguments))
			return false;
		arguments->signature = DX12GetComputeDispatchSignature(device);
		if (!arguments->signature)
			return false;
	}
	ComputeBufferBindings buffers(device, recording.get(), session);
	DX12InheritedComputeViews gameViews;
	D3D_SRV_DIMENSION parameterDimension = D3D_SRV_DIMENSION_UNKNOWN;
	for (size_t i = 0; i < program->bindings.size(); ++i) {
		const auto &binding = program->bindings[i];
		auto &slot = resolved[i];
		if (binding.parameters) {
			parameterDimension = binding.dimension;
			continue;
		}
		const auto named = resources.find({binding.type, binding.slot});
		if (named == resources.end()) {
			DX12InheritedComputeView game;
			game.layout = binding.layout;
			if (!gameViews.Resolve(device, *state, binding.type, binding.slot, binding.usedInlineWords, game, slot.resource))
				return false;
			if (game.rootAddress) {
				if (binding.layout.requiresCounter || !buffers.PrepareGameRoot(list, game, binding, slot))
					return false;
				game.view = slot.cbv;
			}
			inherited.emplace_back(i, game);
			continue;
		}
		const auto &reference = named->second;
		if (binding.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !reference.directRegion && !_wcsicmp(reference.name.c_str(), L"null"))
			continue;
		const bool bound = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? buffers.PrepareRef(reference, slot) :
			binding.dimension == D3D_SRV_DIMENSION_BUFFER ?
			ResolveBuffer(device, list, binding, reference, session, recording.get(), slot, false, !spec.cacheOnIniParams) :
			ResolveTexture(device, list, *state, binding, reference, &session, reloadGeneration, capturedReads, slot);
		if (!bound || (binding.layout.requiresCounter && slot.resource && !slot.counter)) {
			DX12_LOG("DX12CustomCompute", "status=binding_unavailable,section=%S,kind=%u,slot=%u",
				spec.section.c_str(), static_cast<UINT>(binding.type), binding.slot);
			return false;
		}
		if (!AddComputeUse(working, slot))
			return false;
	}
	if (reloadGeneration != DX12ModGetReloadGenerationFast() || !buffers.CanCopy(working))
		return false;

	bool useBakeCache = spec.cacheOnIniParams && !indirect && inherited.empty();
	uint64_t bakeWorkSig = 0;
	std::vector<DX12BakeCacheResourceSlot> bakeCacheSlots;
	float bakeStackIniParams[Bunny::DX12CustomShaderRegisters::kIniParamsFloat4Count * 4]{};
	std::vector<float> bakeGlobalIniParams;
	const float *bakeIniParamPtr = localIniParams;
	size_t bakeIniParamFloatCount = size_t(Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count()) * 4u;
	if (useBakeCache) {
		bool hasPersistentOutput = false;
		bakeCacheSlots.reserve(program->bindings.size());
		for (size_t i = 0; i < program->bindings.size(); ++i) {
			const auto &binding = program->bindings[i];
			if (binding.parameters)
				continue;
			const auto &slot = resolved[i];
			if (slot.recordingBuffer || slot.recordingTexture) {
				useBakeCache = false;
				break;
			}
			// Inside PreSkin, allow cache_on_iniparams only when all written outputs
			// are persistent non-recording Texture2D UAVs (never transient skin buffers).
			if (session.preSkin && slot.workingWrite &&
				(!slot.resource || slot.resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)) {
				useBakeCache = false;
				break;
			}
			ID3D12Resource *canonRes = binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ?
				buffers.CanonicalSourceFor(slot.resource.Get()) : slot.resource.Get();
			if (slot.workingWrite && canonRes)
				hasPersistentOutput = true;
			const uint64_t slotMeta = binding.dimension == D3D_SRV_DIMENSION_BUFFER
				? ((uint64_t(slot.firstElement) << 32) | uint64_t(slot.elements ? slot.elements : slot.cbv.SizeInBytes))
				: ((uint64_t(slot.format) << 32) ^ (uint64_t(slot.slices) << 16) ^ uint64_t(slot.firstElement));
			bakeCacheSlots.push_back(DX12BakeCacheResourceSlot{
				static_cast<uint16_t>((static_cast<uint16_t>(binding.type) << 12) | (binding.slot & 0x0FFFu)),
				slot.workingWrite,
				canonRes,
				slotMeta
			});
		}
		if (!hasPersistentOutput)
			useBakeCache = false;
		if (useBakeCache) {
			uint64_t h = 14695981039346656037ull;
			for (const UINT g : groups) {
				h ^= static_cast<uint64_t>(g);
				h *= 1099511628211ull;
			}
			bakeWorkSig = h;
			if (!bakeIniParamPtr) {
				using Registers = Bunny::DX12CustomShaderRegisters;
				const UINT activeSlots = Registers::ActiveIniParamsFloat4Count();
				if (activeSlots <= Registers::kIniParamsFloat4Count) {
					const UINT count = activeSlots ? activeSlots : Registers::kIniParamsFloat4Count;
					MigotoCommandVmUtils::CopyFastIniParams(bakeStackIniParams, size_t(count) * 4u);
					bakeIniParamPtr = bakeStackIniParams;
					bakeIniParamFloatCount = size_t(count) * 4u;
				} else {
					using Store = MigotoCommandVmUtils::VariableStore;
					std::lock_guard lock(Store::globalsMutex);
					const UINT slotCount = Registers::RequiredSlotCountForGlobals(Store::current.values);
					bakeGlobalIniParams.assign(size_t(slotCount) * 4u, 0.f);
					Registers::WriteGlobals(Store::current.values, bakeGlobalIniParams);
					bakeIniParamPtr = bakeGlobalIniParams.data();
					bakeIniParamFloatCount = bakeGlobalIniParams.size();
				}
			}
			if (DX12MatchIniParamsBakeCache(device, reloadGeneration, spec.section, bakeWorkSig,
					spec.cacheIniParamRanges, bakeIniParamPtr, bakeIniParamFloatCount, bakeCacheSlots)) {
				DX12_PROF_COUNT("CustomComputeBakeCacheHit");
				return true;
			}
		}
	}
	if (spec.cacheOnIniParams) {
		for (const auto &slot : resolved) {
			if (slot.workingWrite && slot.resource && !slot.recordingBuffer && !slot.recordingTexture &&
				slot.resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				DX12MarkLoadedUavWritePending(list, slot.resource.Get());
			}
		}
	}
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	UINT increment = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	DX12ComputeViewAccess fixed;
	const bool inheritsUav = std::ranges::any_of(inherited, [&](const auto &entry) {
		return program->bindings[entry.first].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	});
	if (!inherited.empty()) {
		for (const auto &[resource, use] : working)
			if (use.write)
				fixed.writes.Add(resource);
		if (inheritsUav) {
			buffers.AddCopyReads(fixed.reads);
			for (size_t i = 0; i < resolved.size(); ++i)
				if (program->bindings[i].type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV && resolved[i].resource)
					fixed.reads.Add(DX12WrapperRuntimeUtils::UnwrapResource(resolved[i].resource.Get()));
		}
		for (const auto &[index, game] : inherited) {
			if (program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
				continue;
			const auto &slot = resolved[index];
			const UINT64 bytes = game.rootAddress && program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ?
				UINT64(slot.elements) * slot.stride : 1;
			if (fixed.writes.Overlaps(game.rootAddress ? game.rootAddress : game.view.BufferLocation, (std::max)(bytes, UINT64(game.view.SizeInBytes))))
				return false;
			if (game.rootAddress) {
				if (inheritsUav)
					fixed.reads.buffers.push_back({game.rootAddress, bytes});
				auto read = working.find(slot.resource.Get());
				if (read != working.end())
					read->second.readState |= program->bindings[index].type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ?
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			}
		}
		if (state->cbvSrvUavHeap)
			DX12RetainRecordedPipelineObject(list, state, state->cbvSrvUavHeap);
	}
	if (!resolved.empty()) {
		if (!DX12AllocateInheritedComputeTable(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			static_cast<UINT>(resolved.size()), cpu, gpu, increment, heap))
			return false;
		DX12RetainRecordedPipelineObject(list, state, heap);
	}

	DX12ComputeSamplerTable samplers;
	bool bindSamplerTableParam = false;
	if (program->dynamicSampler) {
		if (!samplers.PrepareDirectDynamic(device, *state, gameViews.Root(*state), *program->dynamicSampler))
			return false;
		bindSamplerTableParam = true;
		DX12RetainRecordedPipelineObject(list, state, samplers.heap);
	} else if (!program->samplers.empty()) {
		if (!samplers.Prepare(device, *state, gameViews.Root(*state), program->samplers))
			return false;
		bindSamplerTableParam = true;
		DX12RetainRecordedPipelineObject(list, state, samplers.heap);
		if (!samplers.live.empty())
			DX12RetainRecordedPipelineObject(list, state, state->samplerHeap);
	} else if (program->usesDynamicSamplerHeap && state->samplerHeap) {
		samplers.heap = state->samplerHeap;
		DX12RetainRecordedPipelineObject(list, state, samplers.heap);
	}
	if (program->usesDynamicResourceHeap && !heap && state->cbvSrvUavHeap) {
		heap = state->cbvSrvUavHeap;
		DX12RetainRecordedPipelineObject(list, state, heap);
	}
	bindingLock.unlock();
	if (DX12HotPathState::HasAnyFlag(
			DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed),
			DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))
		DX12ModFlushDrawSrvReplacement(list);
	const bool heapsWillChange =
		(heap && heap != state->cbvSrvUavHeap) ||
		(samplers.heap && samplers.heap != state->samplerHeap);
	SavedComputeBindings saved(*state, heapsWillChange ?
		SavedComputeBindings::Scope::ComputePipelineAndHeaps :
		SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope internalReplay;
	ComputeParameterBuffer parameterBuffer;
	if (parameterDimension != D3D_SRV_DIMENSION_UNKNOWN &&
		!PrepareParameters(device, list, session, localIniParams,
			parameterDimension == D3D_SRV_DIMENSION_BUFFER ? &parameterBuffer : nullptr))
		return false;
	std::vector<DX12InheritedComputeView> liveViews, outputs;
	bool hasVolatileSrv = false;
	auto nextInherited = inherited.begin();
	for (size_t i = 0; i < program->bindings.size(); ++i) {
		const auto &slot = resolved[i];
		if (nextInherited != inherited.end() && nextInherited->first == i) {
			auto &game = nextInherited->second;
			game.destination = cpu;
			if (program->bindings[i].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
				if (game.rootAddress) {
					WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
					if (game.resource != slot.resource)
						Retain(list, session, slot.resource.Get());
					if (slot.counter)
						Retain(list, session, slot.counter.Get());
				}
				outputs.push_back(std::move(game));
				++nextInherited;
				cpu.ptr += increment;
				continue;
			}
			if (game.layout.dimension == D3D12_SRV_DIMENSION_UNKNOWN) {
				device->CreateConstantBufferView(game.view.BufferLocation ? &game.view : nullptr, cpu);
			} else if (game.rootAddress) {
				WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
			} else {
				if (!DX12WriteInheritedSrv(device, game, fixed.writes, true))
					return false;
				if (game.volatileDescriptor) {
					hasVolatileSrv = true;
				} else {
					auto read = working.find(game.resource.Get());
					if (read != working.end())
						read->second.readState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					Retain(list, session, game.resource.Get());
				}
			}
			if (game.volatileDescriptor)
				liveViews.push_back(std::move(game));
			else if (inheritsUav)
				DX12AddInheritedRead(fixed.reads, game);
			++nextInherited;
		} else if (program->bindings[i].parameters) {
			if (parameterBuffer.resource) {
				D3D12_SHADER_RESOURCE_VIEW_DESC view{};
				view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				view.Buffer.FirstElement = parameterBuffer.firstElement;
				view.Buffer.NumElements = Bunny::DX12CustomShaderRegisters::ActiveIniParamsFloat4Count();
				device->CreateShaderResourceView(parameterBuffer.resource.Get(), &view, cpu);
			} else {
				device->CreateShaderResourceView(session.parameters.Get(), nullptr, cpu);
			}
		} else {
			WriteComputeDescriptor(device, program->bindings[i], slot, cpu);
		}
		Retain(list, session, slot.resource.Get());
		if (slot.counter)
			Retain(list, session, slot.counter.Get());
		cpu.ptr += increment;
	}
	// A volatile SRV can be rebound to a named constant buffer after Close.
	// Its recorded transition must permit both reads for every legal replay.
	if (hasVolatileSrv) {
		for (auto &[resource, use] : working)
			if (!use.write && !(use.readState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
				!(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
				use.readState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	}
	auto &before = scratch.before;
	auto &after = scratch.after;
	std::shared_ptr<DX12ConditionalComputeDispatch> conditional;
	if (!liveViews.empty() || !outputs.empty() || !samplers.live.empty()) {
		if (!DX12RecordInheritedComputeViews(list, device, std::move(liveViews), std::move(outputs),
			std::move(samplers.live), std::move(fixed), before, groups, conditional))
			return false;
	}
	const DX12GpuTimeline::Scope gpuMarker(list, DX12GpuTimeline::Kind::ModDispatch, spec.section, groups[0], groups[1], groups[2]);
	if (arguments) {
		Retain(list, session, arguments->signature.Get());
		Retain(list, session, arguments->buffer.Get());
		Retain(list, session, arguments->copy.view.resource.Get());
		arguments->Record(list);
	}
	after = before;
	capturedReads.Append(before, after);
	buffers.RecordCopies(list);
	BuildComputeBarriers(working, before, after);
	buffers.AppendCopyRestores(after);
	if (!before.empty())
		list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	if (heapsWillChange && (heap || samplers.heap)) {
		ID3D12DescriptorHeap *heaps[]{heap, samplers.heap};
		list->SetDescriptorHeaps(heap && samplers.heap ? 2 : 1, heap ? heaps : heaps + 1);
	}
	list->SetComputeRootSignature(DX12WrapperRuntimeUtils::UnwrapRootSignature(program->root.Get()));
	list->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(program->pipeline.Get()));
	const bool hasResourceTableParam = !program->bindings.empty();
	if (hasResourceTableParam && heap)
		list->SetComputeRootDescriptorTable(0, gpu);
	if (bindSamplerTableParam && samplers.heap)
		list->SetComputeRootDescriptorTable(hasResourceTableParam ? 1 : 0, samplers.gpu);
	const bool tracing = DX12Mcp::Tracing.load(std::memory_order_relaxed);
	if (tracing) {
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list,
			DX12WrapperRuntimeUtils::UnwrapPipelineState(program->pipeline.Get()));
		if (!arguments)
			DX12Mcp::Record(DX12Mcp::Operation::Dispatch, list, nullptr, nullptr, 0, 0, 0,
				groups[0], groups[1], groups[2]);
	}
	DX12IssueCustomDispatch(list, groups, conditional, arguments ? &*arguments : nullptr);
	if (arguments)
		arguments->Restore(list);
	if (!after.empty())
		list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	buffers.WriteBackOutputs(list);
	saved.Restore(list);
	PublishComputeWrites(resolved, session, !arguments && !conditional);
	if (useBakeCache && !arguments && !conditional) {
		DX12CommitIniParamsBakeCache(device, reloadGeneration, spec.section, bakeWorkSig,
			spec.cacheIniParamRanges, bakeIniParamPtr, bakeIniParamFloatCount, bakeCacheSlots);
	}
	if (tracing)
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, state->BoundPipeline());
	Retain(list, session, program->root.Get());
	Retain(list, session, program->pipeline.Get());
	DX12_PROF_COUNT("CustomComputeDispatch");
	return true;
}

namespace {

struct CompiledDirectPreSkinBinding
{
	enum class Role : uint8_t { StaticSrv, LivePalette, DirectOutput };
	Role role = Role::StaticSrv;
	// StaticSrv fields
	std::optional<DX12LoadedResourceRead> loadedRead;
	ComPtr<ID3D12Resource> resource;
	ComPtr<ID3D12DescriptorHeap> srvHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu{};
	bool isRaw = false;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT stride = 0;
	UINT elements = 0;
	// LivePalette fields
	bool paletteRaw = false;
	bool paletteStructured = true;
	bool hasDeclaredPaletteLayout = false;
	ComputeBufferLayout declaredPaletteLayout{};
	// DirectOutput fields
	DX12ComputeBufferSnapshot outputView{};
	DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
	UINT outputStride = 0;
	UINT outputElements = 0;
	bool outputRaw = false;
	bool outputCanReuseResizedCpu = false;
};

struct CompiledDirectPreSkinPlan
{
	const Bunny::DX12CustomShaderElementSpec *spec = nullptr;
	std::array<UINT, 3> groups{0, 0, 0};
	bool eligible = false;
	std::shared_ptr<const ComputeProgram> program;
	std::vector<CompiledDirectPreSkinBinding> bindings;
	size_t outputBindingIndex = static_cast<size_t>(-1);
	size_t paletteBindingIndex = static_cast<size_t>(-1);
};

struct DirectPreSkinPlanKey
{
	ID3D12Device *device = nullptr;
	const Bunny::DX12CustomShaderElementSpec *spec = nullptr;
	std::wstring outputName;
	std::wstring paletteName;

	bool operator<(const DirectPreSkinPlanKey &other) const
	{
		const auto lhsDev = reinterpret_cast<uintptr_t>(device);
		const auto rhsDev = reinterpret_cast<uintptr_t>(other.device);
		if (lhsDev != rhsDev)
			return lhsDev < rhsDev;
		const auto lhsSpec = reinterpret_cast<uintptr_t>(spec);
		const auto rhsSpec = reinterpret_cast<uintptr_t>(other.spec);
		if (lhsSpec != rhsSpec)
			return lhsSpec < rhsSpec;
		if (outputName != other.outputName)
			return outputName < other.outputName;
		return paletteName < other.paletteName;
	}
};

UINT64 directPreSkinPlanGeneration = 0;
std::map<DirectPreSkinPlanKey, std::shared_ptr<const CompiledDirectPreSkinPlan>> directPreSkinPlans;

struct DirectPreSkinPlanTlsSlot
{
	UINT64 generation = 0;
	ID3D12Device *device = nullptr;
	const Bunny::DX12CustomShaderElementSpec *spec = nullptr;
	std::wstring outputName;
	std::wstring paletteName;
	std::weak_ptr<const CompiledDirectPreSkinPlan> plan;
};

void ClearDirectPreSkinPlans()
{
	std::lock_guard lock(programLock);
	directPreSkinPlans.clear();
	directPreSkinPlanGeneration = 0;
	gTlsDirectPreSkinBufferClearEpoch.fetch_add(1, std::memory_order_release);
}

static std::shared_ptr<const CompiledDirectPreSkinPlan> CompileDirectPreSkinPlan(
	ID3D12Device *device,
	const DX12DirectPreSkinCommandDesc &desc,
	UINT64 generation,
	const std::wstring &outputName,
	const std::wstring &paletteName)
{
	auto plan = std::make_shared<CompiledDirectPreSkinPlan>();
	plan->spec = desc.spec;
	plan->groups = desc.groups;
	if (!device || !desc.spec || outputName.empty())
		return plan;
	for (UINT g : desc.groups) {
		if (!g || g > 65535)
			return plan;
	}
	const auto program = ProgramFor(device, *desc.spec, generation);
	if (!program || program->directNativeTables ||
		!program->samplers.empty() || program->dynamicSampler ||
		program->usesDynamicResourceHeap || program->usesDynamicSamplerHeap ||
		program->bindings.empty() || program->bindings.size() > 16)
		return plan;

	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return plan;

	plan->program = program;
	plan->bindings.reserve(program->bindings.size());
	for (size_t i = 0; i < program->bindings.size(); ++i) {
		const auto &binding = program->bindings[i];
		if (binding.parameters ||
			binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ||
			binding.dimension != D3D_SRV_DIMENSION_BUFFER ||
			binding.layout.requiresCounter)
			return plan;

		auto slotIt = std::find_if(desc.slots.begin(), desc.slots.end(),
			[&](const DX12DirectPreSkinSlotDesc &item) {
				return item.type == binding.type && item.slot == binding.slot;
			});
		if (slotIt == desc.slots.end())
			return plan;

		const std::wstring lowered = SnapshotKey(slotIt->resourceName);
		CompiledDirectPreSkinBinding compiled{};

		if (binding.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
			if (lowered != outputName || plan->outputBindingIndex != static_cast<size_t>(-1))
				return plan;
			DX12ComputeBufferSnapshot localView;
			bool publishToLaterDraws = false;
			bool fullWrite = false;
			if (!RecordingBufferLayout(slotIt->resourceName, true, localView, publishToLaterDraws, fullWrite))
				return plan;
			if (publishToLaterDraws || localView.resourceOffset != 0 ||
				!localView.stride || !localView.byteWidth ||
				(localView.byteWidth % localView.stride) != 0 ||
				(localView.byteWidth / localView.stride) > UINT_MAX)
				return plan;
			if (localView.format != DXGI_FORMAT_UNKNOWN && !SupportsModBufferView(device, localView.format, true))
				return plan;
			const ComputeBufferLayout baseLayout{localView.format, localView.stride};
			const ComputeBufferLayout descriptorLayout =
				slotIt->viewName == slotIt->resourceName
					? baseLayout
					: DeclaredLayout(slotIt->viewName, baseLayout);
			if (descriptorLayout.format != localView.format &&
				!SupportsModBufferView(device, descriptorLayout.format, true))
				return plan;
			ComputeBinding effectiveBinding = binding;
			if (slotIt->rawView)
				effectiveBinding.raw = true;
			ResolvedBinding check{};
			if (!SetView(check, effectiveBinding, descriptorLayout, localView.byteWidth))
				return plan;
			compiled.role = CompiledDirectPreSkinBinding::Role::DirectOutput;
			compiled.outputView = std::move(localView);
			compiled.outputFormat = check.format;
			compiled.outputStride = check.stride;
			compiled.outputElements = check.elements;
			compiled.outputRaw = effectiveBinding.raw;
			compiled.outputCanReuseResizedCpu =
				!effectiveBinding.raw &&
				descriptorLayout.format == DXGI_FORMAT_UNKNOWN &&
				descriptorLayout.stride == compiled.outputView.stride;
			plan->outputBindingIndex = i;
		} else if (!paletteName.empty() && lowered == paletteName) {
			if (plan->paletteBindingIndex != static_cast<size_t>(-1))
				return plan;
			compiled.role = CompiledDirectPreSkinBinding::Role::LivePalette;
			compiled.paletteRaw = binding.raw || slotIt->rawView;
			compiled.paletteStructured = binding.structured;
			if (!slotIt->viewName.empty()) {
				AcquireSRWLockShared(&gModLock);
				const auto entry = gModResources.find(slotIt->viewName);
				if (entry != gModResources.end()) {
					const auto &cfg = entry->second;
					if (!cfg.format.empty()) {
						compiled.hasDeclaredPaletteLayout = true;
						compiled.declaredPaletteLayout.format = ParseDx12ResourceFormat(cfg.format);
						compiled.declaredPaletteLayout.stride =
							DX12PsoInputLayoutUtils::FormatSize(compiled.declaredPaletteLayout.format);
					} else if (cfg.hasStride) {
						compiled.hasDeclaredPaletteLayout = true;
						compiled.declaredPaletteLayout = {DXGI_FORMAT_UNKNOWN, cfg.stride};
					}
				}
				ReleaseSRWLockShared(&gModLock);
			}
			plan->paletteBindingIndex = i;
		} else {
			DX12ComputeBufferSnapshot dummyView;
			bool dummyPublish = false;
			bool dummyFullWrite = false;
			if (RecordingBufferLayout(slotIt->resourceName, false, dummyView, dummyPublish, dummyFullWrite))
				return plan;
			auto loaded = EnsureLoadedResourceForPreSkin(device, slotIt->resourceName);
			if (!loaded || loaded->uavResource || !loaded->resource)
				return plan;
			ComputeBinding effectiveBinding = binding;
			if (slotIt->rawView || loaded->allowRawBuffer)
				effectiveBinding.raw = true;
			const auto layout = DeclaredLayout(
				slotIt->viewName, {loaded->format, UploadBufferElementSize(*loaded)});
			ResolvedBinding check{};
			if (!SetView(check, effectiveBinding, layout, loaded->byteWidth))
				return plan;
			compiled.role = CompiledDirectPreSkinBinding::Role::StaticSrv;
			compiled.isRaw = effectiveBinding.raw;
			compiled.format = check.format;
			compiled.stride = check.stride;
			compiled.elements = check.elements;
			if (effectiveBinding.raw) {
				compiled.resource = loaded->resource;
			} else {
				DX12LoadedSrvView srvView;
				if (!EnsureResourceSrvLocked(device, loaded.Get(), layout.stride, 0, layout.format, &srvView, false) ||
					!srvView.resource || !srvView.heap || !srvView.cpu.ptr)
					return plan;
				compiled.resource = std::move(srvView.resource);
				compiled.srvHeap = std::move(srvView.heap);
				compiled.srvCpu = srvView.cpu;
			}
			compiled.loadedRead.emplace(std::move(loaded));
		}
		plan->bindings.push_back(std::move(compiled));
	}

	if (plan->outputBindingIndex == static_cast<size_t>(-1))
		return plan;
	plan->eligible = true;
	return plan;
}

static std::shared_ptr<const CompiledDirectPreSkinPlan> GetDirectPreSkinPlan(
	ID3D12Device *device,
	const DX12DirectPreSkinCommandDesc &desc,
	UINT64 generation,
	const std::wstring &outputName,
	const std::wstring &paletteName)
{
	static constexpr size_t kTlsPlanSlots = 64;
	static thread_local std::array<DirectPreSkinPlanTlsSlot, kTlsPlanSlots> tlsSlots{};
	const auto specAddr = reinterpret_cast<uintptr_t>(desc.spec);
	const size_t slotIdx = static_cast<size_t>(((specAddr >> 4) ^ (specAddr >> 13)) & (kTlsPlanSlots - 1));
	auto &tls = tlsSlots[slotIdx];
	if (tls.generation == generation && tls.device == device && tls.spec == desc.spec &&
		tls.outputName == outputName && tls.paletteName == paletteName) {
		if (auto cached = tls.plan.lock())
			return cached;
	}

	DirectPreSkinPlanKey key{device, desc.spec, outputName, paletteName};
	{
		std::lock_guard lock(programLock);
		if (generation != DX12ModGetReloadGenerationFast())
			return {};
		if (directPreSkinPlanGeneration != generation) {
			directPreSkinPlans.clear();
			directPreSkinPlanGeneration = generation;
		}
		const auto it = directPreSkinPlans.find(key);
		if (it != directPreSkinPlans.end()) {
			tls = {generation, device, desc.spec, outputName, paletteName, it->second};
			return it->second;
		}
	}

	auto compiled = CompileDirectPreSkinPlan(device, desc, generation, outputName, paletteName);
	if (generation != DX12ModGetReloadGenerationFast())
		return {};
	{
		std::lock_guard lock(programLock);
		if (generation != DX12ModGetReloadGenerationFast())
			return {};
		if (directPreSkinPlanGeneration != generation) {
			directPreSkinPlans.clear();
			directPreSkinPlanGeneration = generation;
		}
		const auto [it, inserted] = directPreSkinPlans.try_emplace(std::move(key), std::move(compiled));
		tls = {generation, device, desc.spec, outputName, paletteName, it->second};
		return it->second;
	}
}

} // namespace

bool DX12TryRunDirectPreSkinCompute(
	ID3D12Device *device,
	ID3D12GraphicsCommandList *commandList,
	const DX12DirectPreSkinCommandDesc &desc,
	UINT64 generation,
	DX12PreSkinComputeInvocation &invocation)
{
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::ModCustomCompute) ||
		!device || !commandList || !desc.spec ||
		!invocation.directOutputDevice || !invocation.directOutputOriginal ||
		invocation.outputName.empty() ||
		generation != DX12ModGetReloadGenerationFast())
		return false;

	if (gResourceAliases.HasAny() ||
		persistentCopySnapshots.count.load(std::memory_order_acquire) != 0)
		return false;
	const LONG publishedFrameBuf = frameBuffers.publishedPresent.load(std::memory_order_acquire);
	if (publishedFrameBuf >= 0 && publishedFrameBuf == DX12RuntimeState::GetPresentCount())
		return false;

	auto *list = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(commandList));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	if (!state || !state->independentComputeAllowed || state->unknownIndirectRoots ||
		(list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT &&
		 list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
		return false;
	if (CurrentRecordingSnapshots(state) != nullptr)
		return false;

	const auto plan = GetDirectPreSkinPlan(
		device, desc, generation, invocation.outputName, invocation.paletteName);
	if (!plan || !plan->eligible)
		return false;

	// Verify static SRV buffers have not been promoted to mutable UAVs.
	for (const auto &b : plan->bindings) {
		if (b.role == CompiledDirectPreSkinBinding::Role::StaticSrv) {
			if (!b.loadedRead || !(*b.loadedRead) || (*b.loadedRead)->uavResource != nullptr)
				return false;
		}
	}

	// Validate live palette view if bound by this shader.
	DXGI_FORMAT palFormat = DXGI_FORMAT_UNKNOWN;
	UINT palStride = 0;
	UINT palElements = 0;
	UINT64 palFirstElement = 0;
	bool palRaw = false;
	ID3D12Resource *unwrappedPalette = nullptr;
	D3D12_RESOURCE_STATES palInitialState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	if (plan->paletteBindingIndex != static_cast<size_t>(-1)) {
		const auto &palBind = plan->bindings[plan->paletteBindingIndex];
		const auto &pal = invocation.palette;
		if (!pal.resource)
			return false;
		palRaw = palBind.paletteRaw || pal.rawView;
		ComputeBufferLayout palLayout = palBind.hasDeclaredPaletteLayout
			? palBind.declaredPaletteLayout
			: ComputeBufferLayout{pal.format, pal.stride};
		if (palRaw)
			palLayout = {DXGI_FORMAT_R32_TYPELESS, 4};
		const bool partialTyped = pal.format != DXGI_FORMAT_UNKNOWN && pal.stride && (pal.byteWidth % pal.stride);
		if ((!palRaw && palBind.paletteStructured != (palLayout.format == DXGI_FORMAT_UNKNOWN)) ||
			!palLayout.stride || pal.byteWidth < palLayout.stride ||
			pal.byteWidth / palLayout.stride > UINT_MAX ||
			((pal.byteWidth % palLayout.stride) != 0 && !(partialTyped && !palRaw && !palBind.paletteStructured)) ||
			(pal.resourceOffset % palLayout.stride) != 0)
			return false;
		palFormat = palLayout.format;
		palStride = palLayout.stride;
		palElements = static_cast<UINT>(pal.byteWidth / palLayout.stride);
		palFirstElement = pal.resourceOffset / palLayout.stride;
		unwrappedPalette = DX12WrapperRuntimeUtils::UnwrapResource(pal.resource.Get());
		palInitialState = pal.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : pal.readState;
	}

	// Acquire the cached direct-to-resized output buffer & pre-built UAV.
	const auto &outBind = plan->bindings[plan->outputBindingIndex];
	ID3D12Resource *rawResizedUav = nullptr;
	ID3D12Resource *rawResizedVertex = nullptr;
	ID3D12DescriptorHeap *rawResizedHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE resizedCpu{};
	if (!AcquirePreSkinOutputResizeCacheEntry(
			invocation.directOutputDevice, list, invocation.directOutputOriginal,
			outBind.outputView.byteWidth, outBind.outputView.stride,
			static_cast<UINT>(outBind.outputView.byteWidth / outBind.outputView.stride),
			invocation.directOutputOriginalByteWidth,
			&rawResizedUav, &rawResizedVertex, &rawResizedHeap, &resizedCpu,
			nullptr, nullptr))
		return false;
	ComPtr<ID3D12Resource> resizedUav;
	ComPtr<ID3D12Resource> resizedVertex;
	ComPtr<ID3D12DescriptorHeap> resizedHeap;
	resizedUav.Attach(rawResizedUav);
	resizedVertex.Attach(rawResizedVertex);
	resizedHeap.Attach(rawResizedHeap);
	resizedUav.Reset();
	if (!resizedVertex)
		return false;

	auto *unwrappedResized = DX12WrapperRuntimeUtils::UnwrapResource(resizedVertex.Get());
	if (unwrappedPalette && unwrappedResized == unwrappedPalette)
		return false;

	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	UINT increment = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	if (!DX12AllocateInheritedComputeTable(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			static_cast<UINT>(plan->bindings.size()), cpu, gpu, increment, heap) || !heap)
		return false;

	if (DX12HotPathState::HasAnyFlag(
			DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed),
			DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))
		DX12ModFlushDrawSrvReplacement(list);
	if (!DX12StageGates::Enabled(DX12StageGates::Gate::NativePaletteViews) &&
		DX12HasActivePreSkinReplacement())
		DX12ModRestorePreSkinningUavReplacement(list);

	IUnknown *retainedSet[24];
	UINT retainedCount = 0;
	const auto retainUnique = [&](IUnknown *obj) {
		if (!obj)
			return;
		for (UINT r = 0; r < retainedCount; ++r) {
			if (retainedSet[r] == obj)
				return;
		}
		if (retainedCount < std::size(retainedSet))
			retainedSet[retainedCount++] = obj;
		DX12RetainRecordedPipelineObject(list, state, obj);
	};
	retainUnique(heap);

	const bool heapsWillChange = (heap != state->cbvSrvUavHeap);
	SavedComputeBindings saved(*state, heapsWillChange
		? SavedComputeBindings::Scope::ComputePipelineAndHeaps
		: SavedComputeBindings::Scope::ComputePipeline);
	DX12InternalReplayScope internalReplay;

	D3D12_CPU_DESCRIPTOR_HANDLE curCpu = cpu;
	for (const auto &b : plan->bindings) {
		if (b.role == CompiledDirectPreSkinBinding::Role::StaticSrv) {
			if (!b.isRaw && b.srvCpu.ptr) {
				device->CopyDescriptorsSimple(1, curCpu, b.srvCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			} else {
				D3D12_SHADER_RESOURCE_VIEW_DESC view{};
				view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				view.Format = b.format;
				view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				view.Buffer.Flags = (b.isRaw || b.format == DXGI_FORMAT_R32_TYPELESS)
					? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
				view.Buffer.FirstElement = 0;
				view.Buffer.NumElements = b.elements;
				view.Buffer.StructureByteStride =
					(view.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE && b.format == DXGI_FORMAT_UNKNOWN)
						? b.stride : 0;
				device->CreateShaderResourceView(b.resource.Get(), &view, curCpu);
			}
			retainUnique(b.resource.Get());
		} else if (b.role == CompiledDirectPreSkinBinding::Role::LivePalette) {
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Format = palFormat;
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Buffer.Flags = (palRaw || palFormat == DXGI_FORMAT_R32_TYPELESS)
				? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
			view.Buffer.FirstElement = palFirstElement;
			view.Buffer.NumElements = palElements;
			view.Buffer.StructureByteStride =
				(view.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE && palFormat == DXGI_FORMAT_UNKNOWN)
					? palStride : 0;
			device->CreateShaderResourceView(invocation.palette.resource.Get(), &view, curCpu);
			retainUnique(invocation.palette.resource.Get());
		} else {
			if (b.outputCanReuseResizedCpu && resizedCpu.ptr) {
				device->CopyDescriptorsSimple(1, curCpu, resizedCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			} else {
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.Format = b.outputFormat;
				view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				view.Buffer.FirstElement = 0;
				view.Buffer.NumElements = b.outputElements;
				view.Buffer.CounterOffsetInBytes = 0;
				view.Buffer.Flags = (b.outputRaw || b.outputFormat == DXGI_FORMAT_R32_TYPELESS)
					? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
				view.Buffer.StructureByteStride =
					(view.Buffer.Flags == D3D12_BUFFER_UAV_FLAG_NONE && b.outputFormat == DXGI_FORMAT_UNKNOWN)
						? b.outputStride : 0;
				device->CreateUnorderedAccessView(resizedVertex.Get(), nullptr, &view, curCpu);
			}
			retainUnique(resizedVertex.Get());
		}
		curCpu.ptr += increment;
	}

	D3D12_RESOURCE_BARRIER before[2]{};
	D3D12_RESOURCE_BARRIER after[2]{};
	UINT beforeCount = 0;
	UINT afterCount = 0;
	before[beforeCount++] = Transition(unwrappedResized,
		D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	after[afterCount++] = Transition(unwrappedResized,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	if (unwrappedPalette &&
		(palInitialState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) !=
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
		before[beforeCount++] = Transition(unwrappedPalette,
			palInitialState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		after[afterCount++] = Transition(unwrappedPalette,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, palInitialState);
	}

	const DX12GpuTimeline::Scope gpuMarker(list, DX12GpuTimeline::Kind::ModDispatch,
		plan->spec->section, plan->groups[0], plan->groups[1], plan->groups[2]);
	list->ResourceBarrier(beforeCount, before);
	if (heapsWillChange)
		list->SetDescriptorHeaps(1, &heap);
	list->SetComputeRootSignature(DX12WrapperRuntimeUtils::UnwrapRootSignature(plan->program->root.Get()));
	list->SetPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(plan->program->pipeline.Get()));
	list->SetComputeRootDescriptorTable(0, gpu);
	const bool tracing = DX12Mcp::Tracing.load(std::memory_order_relaxed);
	if (tracing) {
		std::vector<const void *> reads;
		std::vector<const void *> writes;
		if (unwrappedPalette)
			reads.push_back(unwrappedPalette);
		if (unwrappedResized) {
			reads.push_back(unwrappedResized);
			writes.push_back(unwrappedResized);
		}
		ID3D12PipelineState *rawPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(plan->program->pipeline.Get());
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, rawPso);
		DX12Mcp::RecordModDispatch(list, rawPso, plan->groups.data(), reads, writes);
	}
	list->Dispatch(plan->groups[0], plan->groups[1], plan->groups[2]);
	list->ResourceBarrier(afterCount, after);
	saved.Restore(list);
	if (tracing)
		DX12Mcp::Record(DX12Mcp::Operation::Pipeline, list, state->BoundPipeline());
	retainUnique(plan->program->root.Get());
	retainUnique(plan->program->pipeline.Get());

	invocation.directOutputResource = resizedVertex;
	invocation.directOutputByteWidth = outBind.outputView.byteWidth;
	invocation.directOutputStride = outBind.outputView.stride;
	invocation.output = outBind.outputView;
	invocation.output.resource = std::move(resizedVertex);
	DX12_PROF_COUNT("CustomComputeDispatch");
	return true;
}

// Both expressions and replay validate the selected view against the caller's actual layout.
static bool ResolveCallerTableView(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, const DX12ComputeDescriptorTables::Patch &patch, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession &session, const DX12RecordingBufferSnapshots *recording, UINT64 generation,
	DX12CapturedTextureReads &capturedReads, ComputeBinding &binding, ResolvedBinding &slot)
{
	const auto &original = patch.original;
	const bool write = patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	const auto dimension = write ? static_cast<D3D_SRV_DIMENSION>(original.uav.ViewDimension) : static_cast<D3D_SRV_DIMENSION>(original.srv.ViewDimension);
	const bool buffer = dimension == D3D_SRV_DIMENSION_BUFFER;
	const UINT stride = !buffer ? 0 : write ? original.uav.Buffer.StructureByteStride : original.srv.Buffer.StructureByteStride;
	const bool raw = buffer && (write ? (original.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) :
		(original.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW));
	const auto format = write ? original.uav.Format : original.srv.Format;
	binding = {patch.type, patch.slot, false, stride != 0, dimension, raw};
	if (buffer) {
		if ((write && original.counterResource) || !ResolveBuffer(device, list, binding, reference, session, recording, slot) ||
			(stride && slot.stride != stride) || slot.format != format)
			return false;
	} else {
		if (!ResolveTexture(device, list, state, binding, reference, &session, generation, capturedReads, slot))
			return false;
		if (!CompatibleCallerTextureFormat(slot.format, format, write))
			return false;
	}
	return true;
}

static bool ResolveCallerRootBuffer(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	D3D12_DESCRIPTOR_RANGE_TYPE type, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address, const DX12ComputeResourceRef &reference,
	const DX12CustomComputeSession &session, const DX12RecordingBufferSnapshots *recording, ResolvedBinding &slot)
{
	const ComputeBinding binding{type, index, false, false, D3D_SRV_DIMENSION_BUFFER, true};
	DX12BufferResourceSummary original;
	if (!DX12ResolveBufferResourceByGpuVa(address, 1, &original))
		return false;
	const UINT64 originalWindow = RootBufferRemainingBytes(original);
	if (!originalWindow || !ResolveBuffer(device, list, binding, reference, session, recording, slot) ||
		!CoversRawRootWindow(UINT64(slot.elements) * sizeof(UINT), originalWindow))
		return false;
	return true;
}

// An incompatible replacement leaves the game binding visible. Resolving one slot
// does not validate the other tables, record a dispatch or publish compute writes.
std::optional<float> DX12TextureFilterQuery::AssignedCompute(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12SimulateContext &state, const DX12CurrentShaderResourceBinding &original,
	const DX12ComputeResourceRef &assignment, const DX12CustomComputeSession *session, UINT64 generation) const
{
	constexpr auto srv = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	if (!device || !session)
		return Unbound();
	std::unique_lock lock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return Unbound();
	const auto recording = CurrentRecordingSnapshots(&state);
	ResolvedBinding slot;
	DX12ResolvedGraphicsSrvBinding resolved;
	if (original.rootDescriptor) {
		if (!ResolveCallerRootBuffer(device, list, srv, target.slot, original.gpuVirtualAddress,
			assignment, *session, recording.get(), slot))
			return {};
	} else {
		DX12ComputeDescriptorTables::Patch patch{srv, target.slot, 0};
		// Use the same descriptor write whose allocation was validated by Observed().
		const auto &source = original.descriptor;
		auto &record = patch.original;
		record.kindId = DescriptorKind::SRV_ID;
		record.hasDesc = source.hasSrvDesc;
		record.srv = source.srvDesc;
		record.resource = source.resource;
		record.viewResourceGeneration = source.viewResourceGeneration;
		record.hasResourceDesc = source.hasResourceDesc;
		record.resourceDesc = source.resourceDesc;
		if (!DX12ComputeDescriptorTables::DescribeCallerView(record))
			return Unbound();
		if (!_wcsicmp(assignment.name.c_str(), L"null"))
			return Unbound();
		DX12CapturedTextureReads reads;
		ComputeBinding binding{};
		if (!ResolveCallerTableView(device, list, state, patch, assignment, *session, recording.get(),
			generation, reads, binding, slot))
			return {};
		if (binding.dimension != D3D_SRV_DIMENSION_BUFFER) {
			lock.unlock();
			if (assignment.texture)
				return Resolved({ResolveTextureViewBinding(target, *assignment.texture)});
			FillSyntheticTextureBinding(target, slot.resource.Get(), slot.format, &resolved.binding);
			DX12TryGetTextureHash(slot.resource.Get(), &resolved.resourceHash);
			resolved.descriptorHash = resolved.resourceHash;
			return Resolved({resolved});
		}
	}
	lock.unlock();
	// The Mod's native allocation may have no game VA tracking record.
	FillSyntheticBufferBinding(target, slot.resource.Get(), std::string(DescriptorKind::SRV),
		UINT64(slot.elements) * slot.stride, slot.stride, &resolved.binding, slot.format);
	auto &view = resolved.binding.descriptor;
	view.resourceDesc = slot.resource->GetDesc();
	view.firstElement = slot.firstElement;
	view.bufferViewOffset = view.resourceOffset = slot.firstElement * slot.stride;
	if (!snapshot.textureOverridesByHash.empty()) {
		if (original.rootDescriptor) {
			DX12BufferResourceSummary root{};
			root.hasResourceDesc = true;
			root.resourceDesc = view.resourceDesc;
			D3D12_HEAP_PROPERTIES heap{};
			root.hasResourceHeapType = SUCCEEDED(slot.resource->GetHeapProperties(&heap, nullptr));
			root.resourceHeapType = heap.Type;
			resolved.descriptorHash = DX12HashBufferResourceView(&root, view.gpuVirtualAddress + view.resourceOffset, view.viewSize);
		} else {
			resolved.descriptorHash = HashDescriptorBinding(list, device, resolved.binding);
		}
	}
	return Resolved({resolved});
}

bool DX12DispatchWithResourceBindings(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const DX12DispatchSlotMap &resources, DX12CustomComputeSession &session, UINT64 generation,
	const std::array<UINT, 3> &groups, const DX12DispatchIssuer &issue)
{
	list = FindBufferCopyList(list);
	if (!device || !list)
		return false;
	auto *state = DX12CommandListRuntime::GetStatePtrFast(list);
	DX12ComputeDescriptorTables tables;
	if (!state || !tables.Prepare(device, *state, resources, generation))
		return false;
	std::unique_lock bindingLock(gDX12ComputeBindingMutex);
	if (generation != DX12ModGetReloadGenerationFast())
		return false;
	const auto recording = CurrentRecordingSnapshots(state);
	std::vector<ResolvedBinding> resolved(tables.patches.size() + tables.roots.size());
	std::vector<ComputeBinding> views(tables.patches.size());
	DX12CapturedTextureReads capturedReads;
	ComputeUses working;
	ComputeBufferBindings buffers(device, recording.get(), session);
	DX12IndirectConstantDispatch indirect;
	for (auto &patch : tables.inlineConstants) {
		const auto &reference = resources.at({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, patch.slot});
		if (!reference.directRegion && !_wcsicmp(reference.name.c_str(), L"null"))
			continue;
		DX12ComputeBufferSource source;
		if (reference.directRegion) {
			source.view = *reference.directRegion;
			source.state = source.view.immutableUpload ? D3D12_RESOURCE_STATE_GENERIC_READ : source.view.readState;
			source.residentUpload = source.view.immutableUpload;
		} else if (!ResolveComputeBufferSource(device, reference.name, recording.get(), session, source))
			return false;
		const UINT count = static_cast<UINT>(patch.replacement.size());
		if ((source.residentUpload || source.view.immutableUpload) && DX12CanReadImmutableBufferBytes(source.view)) {
			if (!DX12ReadDispatchInlineConstants(device, reference.directRegion ? std::wstring{} : reference.name, source, patch.replacement.data(), count))
				return false;
		} else {
			source.view.resource = DX12WrapperRuntimeUtils::UnwrapResource(source.view.resource.Get());
			if (!indirect.Add(patch.root, count, std::move(source)))
				return false;
			patch.replacement.clear();
		}
	}
	for (size_t i = 0; i < tables.patches.size(); ++i) {
		auto &patch = tables.patches[i];
		const auto &reference = resources.at({patch.type, patch.slot});
		if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (!buffers.PrepareRef(reference, resolved[i], patch.fullConstantWindow, patch.staticData) || !AddComputeUse(working, resolved[i]))
				return false;
			continue;
		}
		const auto &target = reference.name;
		if (!reference.directRegion && !_wcsicmp(target.c_str(), L"null"))
			continue;
		auto &slot = resolved[i];
		if (!ResolveCallerTableView(device, list, *state, patch, reference, session, recording.get(),
			generation, capturedReads, views[i], slot))
			return false;
		if (!AddComputeUse(working, slot))
			return false;
	}
	for (size_t i = 0; i < tables.roots.size(); ++i) {
		auto &root = tables.roots[i];
		auto &slot = resolved[tables.patches.size() + i];
		if (root.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			if (!buffers.PrepareRef(resources.at({root.type, root.slot}), slot, true, root.staticData) || !AddComputeUse(working, slot))
				return false;
			root.replacement = slot.cbv.BufferLocation;
			continue;
		}
		if (!ResolveCallerRootBuffer(device, list, root.type, root.slot, root.original, resources.at({root.type, root.slot}),
			session, recording.get(), slot) || !AddComputeUse(working, slot))
			return false;
		root.replacement = slot.resource->GetGPUVirtualAddress() + slot.firstElement * 4;
	}
	if (!indirect.inputs.empty()) {
		auto *storage = RecordingResources(list);
		auto *root = DX12WrapperRuntimeUtils::UnwrapRootSignature(state->computeRootSignature);
		if (!storage || !indirect.Prepare(device, root, groups, storage->indirectArguments))
			return false;
	}
	bindingLock.unlock();
	if (!buffers.CanCopy(working) || !tables.CopyTables(device, list))
		return false;
	DX12InternalReplayScope replay;
	if (indirect.signature) {
		// Copies finish and sources regain their initial states before any UAV
		// work. The shader may therefore write the same source in this dispatch.
		for (const auto &input : indirect.inputs)
			DX12RetainRecordedPipelineObject(list, state, input.source.view.resource.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.arguments.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.upload.Get());
		DX12RetainRecordedPipelineObject(list, state, indirect.signature.Get());
		DX12RetainRecordedPipelineObject(list, state, state->computeRootSignature);
		indirect.RecordArguments(list);
	}
	buffers.RecordCopies(list);
	std::vector<D3D12_RESOURCE_BARRIER> before, after;
	capturedReads.Append(before, after);
	BuildComputeBarriers(working, before, after);
	buffers.AppendCopyRestores(after);
	if (!before.empty())
		list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	for (size_t i = 0; i < tables.patches.size(); ++i) {
		const auto &patch = tables.patches[i];
		const auto cpu = tables.Cpu(patch.offset);
		if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
			device->CreateConstantBufferView(resolved[i].resource ? &resolved[i].cbv : nullptr, cpu);
		} else if (resolved[i].resource) {
			WriteComputeDescriptor(device, views[i], resolved[i], cpu);
		} else if (patch.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) {
			device->CreateShaderResourceView(nullptr, &patch.original.srv, cpu);
		} else {
			auto nullView = patch.original.uav;
			if (nullView.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
				nullView.Buffer.CounterOffsetInBytes = 0;
			device->CreateUnorderedAccessView(nullptr, nullptr, &nullView, cpu);
		}
	}
	for (const auto &slot : resolved) {
		Retain(list, session, slot.resource.Get());
		if (slot.counter)
			Retain(list, session, slot.counter.Get());
	}
	tables.Bind(list, *state);
	issue(indirect.signature.Get(), indirect.arguments.Get());
	if (indirect.signature)
		indirect.RestoreScratch(list);
	if (!after.empty())
		list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	tables.Restore(list, *state);
	PublishComputeWrites(resolved, session, false);
	return true;
}
