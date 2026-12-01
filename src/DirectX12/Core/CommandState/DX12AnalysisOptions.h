#pragma once
#include "DX12AnalysisBufferFormats.h"
#include <array>
#include <cwchar>
#include <utility>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace DX12AnalysisOptions {
inline unsigned Parse(std::wstring_view value, std::wstring *unknown = nullptr)
{
	static constexpr std::pair<std::wstring_view, unsigned> names[] = {
		{L"dump_rt", Rt}, {L"dump_depth", Depth}, {L"dump_tex", Srv}, {L"dump_cb", Cb},
		{L"dump_vb", Vb}, {L"dump_ib", Ib}, {L"persist", Persist}, {L"buf", Binary}, {L"txt", Text},
		{L"dump_cb_txt", Cb | Text}, {L"dump_vb_txt", Vb | Text}, {L"dump_ib_txt", Ib | Text}
	};
	unsigned options = 0;
	while (!value.empty()) {
		const auto end = value.find(L' ');
		const auto word = value.substr(0, end);
		if (!word.empty()) {
			bool found = false;
			for (const auto &[name, flag] : names) {
				if (word.size() == name.size() && !_wcsnicmp(word.data(), name.data(), word.size())) {
					options |= flag;
					found = true;
					break;
				}
			}
			if (!found && unknown && unknown->empty())
				unknown->assign(word);
		}
		if (end == value.npos)
			break;
		value.remove_prefix(end + 1);
	}
	return options;
}

struct Selection {
	std::array<std::unordered_map<std::uint64_t, unsigned>, 2> masks;
	unsigned Options(std::uint64_t draw, std::uint64_t dispatch) const;
};

void Reset(std::uint64_t session);
void EndCapture();
Selection Snapshot();

class Call {
public:
	Call();
	~Call();
	Call(const Call &) = delete;
	Call &operator=(const Call &) = delete;

	static void Bind(std::uint64_t session, std::uint64_t id, bool dispatch);
	static void Trigger(unsigned options);
private:
	inline static thread_local Call *current = nullptr;
	Call *parent = nullptr;
	bool dispatch = false;
	std::uint64_t session = 0;
	std::uint64_t id = 0;
	std::optional<unsigned> oneShot;
};
} // namespace DX12AnalysisOptions
