#pragma once

// DX12CommandListProxyStore.h - runtime callback/proxy redirection table for
// DX11 "CommandListA = ref CommandListB" and "CommandListA = null" commands.
//
// Semantics match DX11's CommandList::SetSourceCommandList / ResolveCommandList
// and CopyCommandListCommand::run:
//   * Assignments flatten through the source's current root at bind time so
//     subsequently clearing an intermediate proxy keeps the captured target.
//   * Self-references and cyclic chains (including indirect chains resolved
//     through existing proxies) are rejected without mutating the destination.
//   * Assigning "null" (or an empty target) removes the proxy so the
//     destination executes its own body again.
//   * A lock-free atomic gate skips locking completely when no proxies are set.

#include "MigotoIniCommandListUtils.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Bunny {

class DX12CommandListProxyStore
{
	struct Target
	{
		std::wstring sectionName;
		std::wstring lowerName;
	};

	static std::wstring Normalize(const std::wstring &name)
	{
		return MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(name));
	}

	const Target *ResolveTargetLocked(const std::wstring &lowerName) const
	{
		const std::wstring *current = &lowerName;
		const Target *last = nullptr;
		for (unsigned depth = 0; depth < 32; ++depth) {
			const auto found = mProxies.find(*current);
			if (found == mProxies.end())
				return last;
			last = &found->second;
			current = &last->lowerName;
		}
		return last;
	}

public:
	static DX12CommandListProxyStore &Instance()
	{
		static DX12CommandListProxyStore instance;
		return instance;
	}

	bool Set(const std::wstring &destination, const std::wstring &source)
	{
		const auto dstKey = Normalize(destination);
		if (dstKey.empty())
			return false;
		const auto srcTrimmed = MigotoIniCommandListUtils::Trim(source);
		std::lock_guard<std::mutex> lock(mMutex);
		if (srcTrimmed.empty() || MigotoIniCommandListUtils::EqualsI(srcTrimmed, L"null")) {
			if (mProxies.erase(dstKey) && mProxies.empty())
				mHasAny.store(false, std::memory_order_release);
			return true;
		}
		const auto srcKey = Normalize(srcTrimmed);
		const Target *resolved = ResolveTargetLocked(srcKey);
		const std::wstring rootKey = resolved ? resolved->lowerName : srcKey;
		if (rootKey == dstKey)
			return false;
		const std::wstring rootSection = resolved ? resolved->sectionName : srcTrimmed;
		const bool wasEmpty = mProxies.empty();
		mProxies[dstKey] = Target{ rootSection, rootKey };
		if (wasEmpty)
			mHasAny.store(true, std::memory_order_release);
		return true;
	}

	std::wstring ResolveLower(const std::wstring &name) const
	{
		const auto key = Normalize(name);
		if (key.empty() || !mHasAny.load(std::memory_order_acquire))
			return key;
		std::lock_guard<std::mutex> lock(mMutex);
		const Target *target = ResolveTargetLocked(key);
		return target ? target->lowerName : key;
	}

	std::wstring ResolveSection(const std::wstring &name) const
	{
		if (name.empty() || !mHasAny.load(std::memory_order_acquire))
			return name;
		const auto key = Normalize(name);
		std::lock_guard<std::mutex> lock(mMutex);
		const Target *target = ResolveTargetLocked(key);
		return target ? target->sectionName : name;
	}

	bool HasAny() const
	{
		return mHasAny.load(std::memory_order_acquire);
	}

	void Clear()
	{
		std::lock_guard<std::mutex> lock(mMutex);
		mProxies.clear();
		mHasAny.store(false, std::memory_order_release);
	}

	void Publish(DX12CommandListProxyStore &&staged)
	{
		std::unordered_map<std::wstring, Target> next;
		{
			std::lock_guard<std::mutex> srcLock(staged.mMutex);
			next = std::move(staged.mProxies);
			staged.mHasAny.store(false, std::memory_order_release);
		}
		std::lock_guard<std::mutex> dstLock(mMutex);
		mProxies = std::move(next);
		mHasAny.store(!mProxies.empty(), std::memory_order_release);
	}

private:
	mutable std::mutex mMutex;
	std::unordered_map<std::wstring, Target> mProxies;
	std::atomic<bool> mHasAny{ false };
};

struct CommandListProxyGraph
{
	std::unordered_set<std::wstring> destinations;
	std::unordered_map<std::wstring, std::vector<std::wstring>> sourcesByDestination;

	bool Empty() const
	{
		return destinations.empty();
	}

	void Record(const std::wstring &destination, const std::wstring &source)
	{
		const auto dstLower = MigotoIniCommandListUtils::ToLower(destination);
		if (dstLower.empty())
			return;
		destinations.insert(dstLower);
		if (source.empty())
			return;
		auto &sources = sourcesByDestination[dstLower];
		if (std::ranges::find_if(sources, [&](const auto &existing) {
			return MigotoIniCommandListUtils::EqualsI(existing, source.c_str());
		}) == sources.end())
			sources.push_back(source);
	}
};

} // namespace Bunny
