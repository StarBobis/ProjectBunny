#pragma once

// DX12ResourceAliasStore.h - runtime resource alias table for the DX11
// "ResourceX = ref ResourceY" copy directives (phase 3).
//
// DX11 models those lines as draw-time reference copies between custom
// resources: "Resource\ZZMI\Diffuse = ref Resource_Body_Diffuse" makes the
// namespaced name an alias of the concrete texture, and every later binding
// of the alias resolves to the target. The DX12 architecture resolves
// resource names into loaded resources at bind time, so the equivalent is a
// name-level alias store consulted wherever a resource name becomes a GPU
// binding:
//   * aliases are registered while the mod's command lists run (the action
//     "Resource\ZZMI\Diffuse = ref Resource_Body_Diffuse" executes inside a
//     branch and registers the mapping), which keeps DX11's conditionality;
//   * the store is cleared on every reload together with the other config
//     globals;
//   * a low-cost gate skips the (locked) lookup entirely for configs that
//     register no aliases.
// "ref ps-t0" style captures of the game's currently-bound texture (saving a
// live SRV reference into a placeholder name) are handled at draw time by
// DX12DrawTextureCaptureUtils and register directly in gLoadedResources.

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "MigotoIniCommandListUtils.hpp"

namespace Bunny {

class DX12ResourceAliasStore
{
	class Destination
	{
	public:
		explicit Destination(const std::wstring &name)
			: name(name), normalizedName(Normalize(name))
		{
		}

		std::wstring name;
		std::wstring normalizedName;
	};

	struct TransparentHash
	{
		using is_transparent = void;
		size_t operator()(std::wstring_view sv) const noexcept
		{
			return std::hash<std::wstring_view>{}(sv);
		}
		size_t operator()(const std::wstring &s) const noexcept
		{
			return std::hash<std::wstring_view>{}(s);
		}
	};

	struct TransparentEqual
	{
		using is_transparent = void;
		bool operator()(std::wstring_view a, std::wstring_view b) const noexcept
		{
			return a == b;
		}
	};

	struct TlsCacheEntry
	{
		uint64_t revision = 0;
		bool isIdentity = false;
		std::wstring query;
		std::wstring normalizedQuery;
		std::wstring result;
	};

	static uint64_t NextRevision() noexcept
	{
		static std::atomic<uint64_t> sNextRevision{ 1 };
		return sNextRevision.fetch_add(1, std::memory_order_relaxed);
	}

	static size_t QuickCacheHash(const std::wstring &s) noexcept
	{
		const size_t n = s.size();
		size_t h = n * 0x9e3779b97f4a7c15ull;
		if (n > 0) {
			h ^= static_cast<size_t>(s[0]) * 0xbf58476d1ce4e5b9ull;
			h ^= static_cast<size_t>(s[n - 1]) * 0x94d049bb133111ebull;
			h ^= static_cast<size_t>(s[n >> 1]) * 0x2545f4914f6cdd1dull;
			if (n >= 4) {
				h ^= static_cast<size_t>(s[n - 3]) * 0x100000001b3ull;
				h ^= static_cast<size_t>(s[n >> 2]) * 0x517cc1b727220a95ull;
				h ^= static_cast<size_t>(s[(n * 3) >> 2]) * 0x9e3779b97f4a7c15ull;
			}
		}
		return h ^ (h >> 32);
	}

	static std::array<TlsCacheEntry, 64> &TlsCache() noexcept
	{
		static thread_local std::array<TlsCacheEntry, 64> cache{};
		return cache;
	}

	static std::wstring Normalize(const std::wstring &name)
	{
		return MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(name));
	}

public:
	struct AliasReadEntry
	{
		std::wstring query;
		std::wstring result;
	};

	struct AliasWriteEntry
	{
		std::wstring normalizedName;
		std::wstring target; // empty => RemoveNormalized
		bool hasMatchFormat = false;
		uint32_t matchFormat = UINT32_MAX;
	};

	struct AliasAccessObserver
	{
		static constexpr size_t kMaxEntries = 32;
		std::vector<AliasReadEntry> reads;
		std::vector<AliasWriteEntry> writes;
		bool overflow = false;

		bool HasWrite(std::wstring_view normalizedName) const noexcept
		{
			for (const auto &w : writes) {
				if (w.normalizedName == normalizedName)
					return true;
			}
			return false;
		}

		void RecordRead(const std::wstring &query, std::wstring_view normalizedQuery, const std::wstring &result)
		{
			if (overflow)
				return;
			if (HasWrite(normalizedQuery))
				return; // live value came from this draw's own write
			for (const auto &r : reads) {
				if (r.query == query)
					return;
			}
			if (reads.size() >= kMaxEntries) {
				overflow = true;
				return;
			}
			reads.push_back({ query, result });
		}

		void RecordWrite(const std::wstring &normalizedName, const std::wstring &target)
		{
			if (overflow)
				return;
			for (auto &w : writes) {
				if (w.normalizedName == normalizedName) {
					w.target = target;
					w.hasMatchFormat = false;
					w.matchFormat = UINT32_MAX;
					return;
				}
			}
			if (writes.size() >= kMaxEntries) {
				overflow = true;
				return;
			}
			writes.push_back({ normalizedName, target, false, UINT32_MAX });
		}

		void RecordWriteMatchFormat(const std::wstring &normalizedName, uint32_t matchFormat)
		{
			if (overflow)
				return;
			for (auto &w : writes) {
				if (w.normalizedName == normalizedName) {
					w.hasMatchFormat = true;
					w.matchFormat = matchFormat;
					return;
				}
			}
			overflow = true;
		}
	};

	class ScopedObserver
	{
	public:
		AliasAccessObserver observer;
		explicit ScopedObserver(bool enable)
			: mPrev(tActiveObserver), mActive(enable)
		{
			if (mActive)
				tActiveObserver = &observer;
		}
		~ScopedObserver()
		{
			if (mActive)
				tActiveObserver = mPrev;
		}
		ScopedObserver(const ScopedObserver &) = delete;
		ScopedObserver &operator=(const ScopedObserver &) = delete;
	private:
		AliasAccessObserver *mPrev = nullptr;
		bool mActive = false;
	};

	static void MarkObserverOverflow() noexcept
	{
		if (tActiveObserver)
			tActiveObserver->overflow = true;
	}

	static void RecordObserverMatchFormat(const std::wstring &normalizedName, uint32_t matchFormat)
	{
		if (tActiveObserver)
			tActiveObserver->RecordWriteMatchFormat(normalizedName, matchFormat);
	}

	// Registers name -> target. Name keys are normalized to lower case so
	// ini-style case differences cannot split an alias; the target keeps its
	// original spelling because it is used verbatim for resource loading.
	void Add(const std::wstring &name, const std::wstring &target)
	{
		AddNormalized(Normalize(name), target);
	}

	bool AddNormalized(const std::wstring &name, const std::wstring &target)
	{
		if (name.empty() || target.empty())
			return false;
		if (tActiveObserver)
			tActiveObserver->RecordWrite(name, target);
		std::lock_guard<std::mutex> lock(mMutex);
		auto [entry, inserted] = mAliases.try_emplace(name, target);
		if (inserted) {
			mRevision.store(NextRevision(), std::memory_order_release);
			if (mAliases.size() == 1)
				mHasAny.store(true, std::memory_order_release);
			return true;
		}
		if (entry->second.name == target)
			return false;
		entry->second = Destination(target);
		mRevision.store(NextRevision(), std::memory_order_release);
		return true;
	}

	// Follows alias chains (bounded, cycle safe). Terminal names keep the
	// spelling stored at registration (they are used verbatim for resource
	// loading); a cycle or overlong chain reports the original query.
	std::wstring Resolve(const std::wstring &name) const
	{
		if (name.empty())
			return name;
		if (!mHasAny.load(std::memory_order_acquire)) {
			if (tActiveObserver)
				tActiveObserver->RecordRead(name, Normalize(name), name);
			return name;
		}
		const bool cacheable = name.size() <= 256;
		const uint64_t rev = cacheable ? mRevision.load(std::memory_order_acquire) : 0;
		TlsCacheEntry *cacheSlot = nullptr;
		if (cacheable) {
			cacheSlot = &TlsCache()[QuickCacheHash(name) & 63u];
			if (cacheSlot->revision == rev &&
				cacheSlot->query.size() == name.size() &&
				cacheSlot->query == name) {
				const std::wstring &hitResult = cacheSlot->isIdentity ? name : cacheSlot->result;
				if (!tActiveObserver)
					return hitResult;
				// If this query starts on an alias written earlier in the same draw,
				// bypass the TLS shortcut so we walk the chain and observe any external hop.
				if (!tActiveObserver->HasWrite(cacheSlot->normalizedQuery)) {
					tActiveObserver->RecordRead(name, cacheSlot->normalizedQuery, hitResult);
					return hitResult;
				}
			}
		}
		const std::wstring_view trimmed = MigotoIniCommandListUtils::TrimView(name);
		wchar_t stackBuf[128];
		std::wstring normalizedStorage;
		std::wstring_view key;
		if (trimmed.size() <= 128) {
			bool allAscii = true;
			for (size_t i = 0; i < trimmed.size(); ++i) {
				const wchar_t ch = trimmed[i];
				if (ch >= 128) {
					allAscii = false;
					break;
				}
				stackBuf[i] = (ch >= L'A' && ch <= L'Z')
					? static_cast<wchar_t>(ch + (L'a' - L'A'))
					: ch;
			}
			if (allAscii) {
				key = std::wstring_view(stackBuf, trimmed.size());
			} else {
				normalizedStorage = Normalize(name);
				key = normalizedStorage;
			}
		} else {
			normalizedStorage = Normalize(name);
			key = normalizedStorage;
		}
		std::wstring resolved = name;
		bool isIdentity = true;
		uint64_t lockedRev = 0;
		const bool observeSelfChain = tActiveObserver && tActiveObserver->HasWrite(key);
		bool hasExternalHop = false;
		bool hitCycle = false;
		std::wstring externalHopQuery;
		std::wstring externalHopNorm;
		{
			std::lock_guard<std::mutex> lock(mMutex);
			lockedRev = mRevision.load(std::memory_order_relaxed);
			if (mHasAny.load(std::memory_order_relaxed)) {
				std::wstring_view current = key;
				const Destination *last = nullptr;
				unsigned depth = 0;
				for (; depth < 16; ++depth) {
					if (observeSelfChain && !hasExternalHop && depth > 0 && last &&
						!tActiveObserver->HasWrite(current)) {
						hasExternalHop = true;
						externalHopQuery = last->name;
						externalHopNorm = last->normalizedName;
					}
					auto found = mAliases.find(current);
					if (found == mAliases.end()) {
						if (last) {
							resolved = last->name;
							isIdentity = false;
						}
						break;
					}
					last = &found->second;
					current = last->normalizedName;
				}
				if (depth == 16)
					hitCycle = true;
			}
		}
		if (cacheSlot) {
			cacheSlot->revision = lockedRev;
			cacheSlot->isIdentity = isIdentity;
			cacheSlot->query = name;
			cacheSlot->normalizedQuery.assign(key.data(), key.size());
			if (!isIdentity)
				cacheSlot->result = resolved;
			else
				cacheSlot->result.clear();
		}
		if (tActiveObserver) {
			if (hitCycle)
				tActiveObserver->overflow = true;
			else if (!observeSelfChain)
				tActiveObserver->RecordRead(name, key, resolved);
			else if (hasExternalHop)
				tActiveObserver->RecordRead(externalHopQuery, externalHopNorm, resolved);
		}
		return resolved;
	}

	void Clear()
	{
		if (tActiveObserver)
			tActiveObserver->overflow = true;
		std::lock_guard<std::mutex> lock(mMutex);
		if (!mAliases.empty()) {
			mAliases.clear();
			mHasAny.store(false, std::memory_order_release);
			mRevision.store(NextRevision(), std::memory_order_release);
		}
	}

	void Remove(const std::wstring &name)
	{
		if (tActiveObserver || mHasAny.load(std::memory_order_acquire))
			RemoveNormalized(Normalize(name));
	}

	void RemoveNormalized(const std::wstring &name)
	{
		if (tActiveObserver && !name.empty())
			tActiveObserver->RecordWrite(name, {});
		if (!mHasAny.load(std::memory_order_acquire))
			return;
		std::lock_guard<std::mutex> lock(mMutex);
		if (mAliases.erase(name)) {
			if (mAliases.empty())
				mHasAny.store(false, std::memory_order_release);
			mRevision.store(NextRevision(), std::memory_order_release);
		}
	}

	bool HasAny() const
	{
		return mHasAny.load(std::memory_order_acquire);
	}

	uint64_t Revision() const noexcept
	{
		return mRevision.load(std::memory_order_acquire);
	}

	// Returns true when the value is an alias-style reference
	// ("ref <name>" where <name> names a Resource section, i.e. starts with
	// the Resource prefix); capture-style references ("ref ps-tN") return
	// false. The "ref" keyword is matched case-insensitively like every
	// other ini token.
	static std::wstring_view AliasTargetView(std::wstring_view value)
	{
		const std::wstring_view text = MigotoIniCommandListUtils::TrimView(value);
		if (text.size() < 5 ||
		    (text[0] != L'r' && text[0] != L'R') ||
		    (text[1] != L'e' && text[1] != L'E') ||
		    (text[2] != L'f' && text[2] != L'F') ||
		    text[3] != L' ')
			return {};
		return MigotoIniCommandListUtils::TrimView(text.substr(4));
	}

	static std::wstring AliasTarget(const std::wstring &value)
	{
		const std::wstring_view target = AliasTargetView(value);
		return target.empty() ? std::wstring() : std::wstring(target);
	}

	// Binding-value normalization: strips the optional DX11 "ref " prefix so
	// the alias store and the load throat both see the bare resource name
	// ("ps-tN = ref ResourceX" binds exactly like "ps-tN = ResourceX").
	static std::wstring_view BindingNameViewWithoutRefPrefix(std::wstring_view value)
	{
		const std::wstring_view target = AliasTargetView(value);
		return target.empty() ? value : target;
	}

	static std::wstring BindingNameWithoutRefPrefix(const std::wstring &value)
	{
		const std::wstring_view target = AliasTargetView(value);
		return target.empty() ? value : std::wstring(target);
	}

	inline static thread_local AliasAccessObserver *tActiveObserver = nullptr;
	mutable std::mutex mMutex; // const Resolve() locks
	std::unordered_map<std::wstring, Destination, TransparentHash, TransparentEqual> mAliases;
	std::atomic<bool> mHasAny{ false };
	std::atomic<uint64_t> mRevision{ NextRevision() };
};

} // namespace Bunny
