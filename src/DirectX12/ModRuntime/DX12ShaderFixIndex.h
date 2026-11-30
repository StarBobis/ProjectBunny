#pragma once

#include "../Core/CommandState/DX12BinaryPipeline.h"
#include "../../common/ShaderBinaryCache.h"
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <filesystem>
#include <unordered_set>

// One index per published configuration. On an incomplete scan, probe the
// canonical paths on first bind so a directory read error cannot hide a fix.
struct DX12ShaderFixIndex {
	static constexpr size_t compute = DX12GraphicsShaderFields.size();
	std::filesystem::path directory;
	std::array<std::unordered_set<UINT64>, compute + 1> hashes;
	int includeMode = 0;
	bool cacheShaders = false;
	bool assembleSignatureComments = false;
	std::error_code scanError;

	static const wchar_t *StageName(size_t stage)
	{
		return stage == compute ? L"cs" : DX12GraphicsShaderFields[stage].name;
	}

	void AddFilename(const std::wstring &name)
	{
		if (name.size() < 23 || name[16] != L'-')
			return;
		const auto *suffix = name.c_str() + 19;
		if (_wcsicmp(suffix, L".txt") && _wcsicmp(suffix, L"_replace.txt") && std::none_of(std::begin(migoto::ShaderBinarySuffixes), std::end(migoto::ShaderBinarySuffixes),
			[suffix](const wchar_t *candidate) { return !_wcsicmp(suffix, candidate); }))
			return;
		if (std::wcsspn(name.c_str(), L"0123456789abcdefABCDEF") != 16)
			return;
		const auto hash = std::wcstoull(name.c_str(), nullptr, 16);
		for (size_t stage = 0; stage < hashes.size(); ++stage) {
			if (!_wcsnicmp(name.c_str() + 17, StageName(stage), 2)) {
				hashes[stage].insert(hash);
				return;
			}
		}
	}

	void Scan()
	{
		if (directory.empty())
			return;
		std::filesystem::directory_iterator it(directory, scanError), end;
		if (scanError == std::errc::no_such_file_or_directory) {
			scanError.clear();
			return;
		}
		while (!scanError && it != end) {
			if (!it->is_directory(scanError) && !scanError)
				AddFilename(it->path().filename().native());
			if (!scanError)
				it.increment(scanError);
		}
	}

	void RetainPreviousShaders(std::unique_ptr<DX12FixedShaderStages> &previous,
		const DX12BinaryPipeline *bound, bool sameDirectory) const
	{
		if (!sameDirectory) {
			previous.reset();
			return;
		}
		if (bound)
			previous = std::make_unique<DX12FixedShaderStages>(bound->shaders);
		if (!previous || scanError)
			return;
		bool retained = false;
		for (size_t i = 0; i < previous->size(); ++i) {
			auto &shader = (*previous)[i];
			if (shader && !hashes[i].contains(shader->hash))
				shader.reset();
			retained |= bool(shader);
		}
		if (!retained)
			previous.reset();
	}

	bool HasCandidates() const
	{
		for (const auto &stage : hashes)
			if (!stage.empty())
				return true;
		return bool(scanError);
	}
};

// Protected by gModLock, except for the flag read on the PSO binding path.
inline DX12ShaderFixIndex gShaderFixIndex;
inline std::atomic<bool> gHasShaderFixCandidates{false};
