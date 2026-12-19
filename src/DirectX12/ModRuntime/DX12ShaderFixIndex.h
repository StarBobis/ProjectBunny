#pragma once

#include "../Core/CommandState/DX12BinaryPipeline.h"
#include "ShaderTools/DX12DxbcDisassembly.h"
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
	std::filesystem::path cacheDirectory;
	std::array<std::unordered_set<UINT64>, compute + 1> hashes;
	std::array<std::unordered_set<UINT64>, compute + 1> hlslHashes;
	std::array<std::unordered_set<UINT64>, compute + 1> asmHashes;
	std::vector<std::wstring> conflictWarnings;
	int includeMode = 0;
	bool cacheShaders = false;
	bool exportFixed = false;
	bool assembleSignatureComments = false;
	DX12DxbcDisassemblyOptions dxbc;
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
		const bool isAsmTxt = !_wcsicmp(suffix, L".txt");
		const bool isHlslTxt = !_wcsicmp(suffix, L"_replace.txt");
		const bool isHlslBin = !_wcsicmp(suffix, L"_replace.bin");
		const bool isAsmBin = !_wcsicmp(suffix, L".bin");
		if (!isAsmTxt && !isHlslTxt && std::none_of(std::begin(migoto::ShaderBinarySuffixes), std::end(migoto::ShaderBinarySuffixes),
			[suffix](const wchar_t *candidate) { return !_wcsicmp(suffix, candidate); }))
			return;
		if (std::wcsspn(name.c_str(), L"0123456789abcdefABCDEF") != 16)
			return;
		const auto hash = std::wcstoull(name.c_str(), nullptr, 16);
		for (size_t stage = 0; stage < hashes.size(); ++stage) {
			if (!_wcsnicmp(name.c_str() + 17, StageName(stage), 2)) {
				hashes[stage].insert(hash);
				if (isHlslTxt || isHlslBin)
					hlslHashes[stage].insert(hash);
				else if (isAsmTxt || isAsmBin)
					asmHashes[stage].insert(hash);
				return;
			}
		}
	}

	void Scan()
	{
		conflictWarnings.clear();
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
		for (size_t stage = 0; stage < hashes.size(); ++stage) {
			for (UINT64 hash : hlslHashes[stage]) {
				if (!asmHashes[stage].contains(hash))
					continue;
				wchar_t buf[256];
				swprintf_s(buf, L"WARNING: Conflicting ShaderFixes files for %016llx-%ls (both _replace and assembly exist); HLSL takes precedence",
					static_cast<unsigned long long>(hash), StageName(stage));
				conflictWarnings.emplace_back(buf);
			}
		}
	}

	void PrepareReload(std::shared_ptr<const DX12BinaryPipeline> &previous,
		std::shared_ptr<const DX12BinaryPipeline> &bound, bool sameDirectory) const
	{
		if (bound)
			previous = std::move(bound);
		if (!sameDirectory)
			previous.reset();
		if (!previous)
			return;

		std::shared_ptr<DX12BinaryPipeline> filtered;
		for (size_t i = 0; i < hashes.size(); ++i) {
			const auto &stage = previous->shaders[i];
			// Regex stages are recomputed from the original under the new configuration.
			if (!stage || (!stage->FromRegex() && (scanError || hashes[i].contains(stage->hash))))
				continue;
			if (!filtered)
				filtered = std::make_shared<DX12BinaryPipeline>(*previous);
			filtered->shaders[i].reset();
			if (!stage->bytes.empty())
				filtered->pipeline.Reset(); // Its native PSO still contains the removed code.
		}
		if (filtered) {
			const bool any = std::any_of(filtered->shaders.begin(), filtered->shaders.end(),
				[](const auto &stage) { return bool(stage); });
			previous = any ? std::move(filtered) : nullptr;
		}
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
