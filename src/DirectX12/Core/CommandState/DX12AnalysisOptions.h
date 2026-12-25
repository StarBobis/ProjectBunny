#pragma once
#include "DX12AnalysisBufferFormats.h"
#include <array>
#include <cwchar>
#include <cwctype>
#include <utility>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace DX12AnalysisOptions {
inline unsigned Parse(std::wstring_view value, std::wstring *unknown = nullptr)
{
	unsigned options = 0;
	const auto reportUnsupported = [unknown](std::wstring_view word, bool partiallySupported) {
		if (!unknown)
			return;
		if (!unknown->empty())
			unknown->append(L", ");
		unknown->append(word);
		if (partiallySupported)
			unknown->append(L" (unsupported format omitted)");
	};
	while (!value.empty()) {
		while (!value.empty() && iswspace(value.front()))
			value.remove_prefix(1);
		if (value.empty())
			break;
		size_t end = 0;
		while (end < value.size() && !iswspace(value[end]))
			++end;
		const auto word = value.substr(0, end);
		if (!word.empty()) {
			bool found = false;
			for (const auto &[name, option] : FrameAnalysisOptionNames) {
				const unsigned mask = Bits(option);
				if (name && word.size() == std::wstring_view(name).size() && !_wcsnicmp(word.data(), name, word.size())) {
					const unsigned supported = mask & Supported;
					options |= supported;
					if (mask & ~Supported)
						reportUnsupported(word, supported != 0);
					found = true;
					break;
				}
			}
			if (!found)
				reportUnsupported(word, false);
		}
		value.remove_prefix(end);
	}
	return options;
}

struct CaptureSettings {
	unsigned options = DefaultOptions;
	bool dumpMipmaps = true;
};

struct Selection {
	CaptureSettings settings;
	std::array<std::unordered_map<std::uint64_t, unsigned>, 2> masks;
	unsigned Options(std::uint64_t draw, std::uint64_t dispatch) const;
	bool AnyHasFlag(unsigned flag) const;
};

void Reset(std::uint64_t session, CaptureSettings settings = {});
void EndCapture();
Selection Snapshot();
unsigned ActiveOptionsFast();
unsigned CurrentCallOptionsFast();

class Call {
public:
	Call();
	~Call();
	Call(const Call &) = delete;
	Call &operator=(const Call &) = delete;

	static void Bind(std::uint64_t session, std::uint64_t id, bool dispatch);
	static void Trigger(unsigned options);
	static std::optional<unsigned> CurrentOneShot();
private:
	inline static thread_local Call *current = nullptr;
	Call *parent = nullptr;
	bool dispatch = false;
	std::uint64_t session = 0;
	std::uint64_t id = 0;
	std::optional<unsigned> oneShot;
};
} // namespace DX12AnalysisOptions
