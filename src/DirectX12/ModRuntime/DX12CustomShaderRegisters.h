#pragma once

// DX12CustomShaderRegisters.h - mapping between the 3DMigoto "xNN" shader
// registers and the float4 array the custom UI shaders consume.
//
// DX11 custom UI shaders read the ini params through a 1D float4 texture
// bound at the configured register (default t120), where register xNN maps to element
// [N].x (x87/y87/z87/w87 == IniParams[87].xyzw, see the mod's draw_2d.hlsl).
// The DX12 VM stores each register as a separate global (x87, y87, ...), so
// the executor packs them back into float4 slots before uploading. This file
// is pure string/math logic and stays free of D3D12 and VM types so the
// probe can verify the packing rules.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Bunny {

class DX12CustomShaderRegisters
{
public:
	// Default (minimum) IniParams texture width: 512 float4 slots (8 KB, x0..w511).
	static constexpr unsigned kIniParamsFloat4Count = 512;
	// Maximum D3D12 Texture1D width (16384 float4 slots, x0..w16383).
	static constexpr unsigned kMaxIniParamsFloat4Count = 16384;

	inline static std::atomic<unsigned> sActiveIniParamsFloat4Count{ kIniParamsFloat4Count };

	static unsigned ActiveIniParamsFloat4Count()
	{
		const unsigned v = sActiveIniParamsFloat4Count.load(std::memory_order_acquire);
		return std::clamp(v, kIniParamsFloat4Count, kMaxIniParamsFloat4Count);
	}

	static void SetActiveIniParamsFloat4Count(unsigned count)
	{
		sActiveIniParamsFloat4Count.store(
			std::clamp(count, kIniParamsFloat4Count, kMaxIniParamsFloat4Count),
			std::memory_order_release);
	}

	static void EnsureSlotCapacity(unsigned slot)
	{
		if (slot < kIniParamsFloat4Count || slot >= kMaxIniParamsFloat4Count)
			return;
		const unsigned needed = slot + 1u;
		unsigned cur = sActiveIniParamsFloat4Count.load(std::memory_order_relaxed);
		while (cur < needed &&
			!sActiveIniParamsFloat4Count.compare_exchange_weak(
				cur, needed, std::memory_order_acq_rel, std::memory_order_relaxed)) {
		}
	}

	// Upper bound of custom shader elements replayed in a single present.
	// Every replayed element owns its own descriptor-table region and
	// ini-params upload region for the frame: descriptor writes and upload
	// memcpys are CPU-side and take effect before the GPU executes any draw
	// of the list, so sharing a region between two elements of one frame
	// would make every earlier draw read the last element's state. Elements
	// beyond the cap are skipped with a diagnostic (visible degradation,
	// never corruption).
	static constexpr unsigned kMaxCustomElementsPerFrame = 64;

	// Builds the register name for a slot/component pair ("x87", "w88", ...).
	static std::wstring RegisterName(unsigned slot, unsigned component)
	{
		static const wchar_t kComponents[] = L"xyzw";
		if (component > 3)
			return L"";
		wchar_t buffer[16];
		swprintf_s(buffer, L"%c%u", kComponents[component], slot);
		return buffer;
	}

	// Parses exact lowercase, unpadded register names ("x0".."w16383").
	static bool ParseRegisterName(std::wstring_view name, unsigned &slot, unsigned &component)
	{
		constexpr std::wstring_view components = L"xyzw";
		if (name.size() < 2 || name.size() > 6 || (name.size() > 2 && name[1] == L'0'))
			return false;
		const size_t comp = components.find(name.front());
		if (comp == std::wstring_view::npos)
			return false;
		unsigned parsed = 0;
		for (size_t i = 1; i < name.size(); ++i) {
			const wchar_t ch = name[i];
			if (ch < L'0' || ch > L'9')
				return false;
			parsed = parsed * 10u + static_cast<unsigned>(ch - L'0');
			if (parsed >= kMaxIniParamsFloat4Count)
				return false;
		}
		slot = parsed;
		component = static_cast<unsigned>(comp);
		return true;
	}

	static unsigned RequiredSlotCountForGlobals(const std::unordered_map<std::wstring, double> &globals)
	{
		unsigned maxCount = ActiveIniParamsFloat4Count();
		for (const auto &[name, value] : globals) {
			(void)value;
			unsigned slot = 0, component = 0;
			if (ParseRegisterName(name, slot, component) && slot + 1u > maxCount) {
				maxCount = slot + 1u;
				EnsureSlotCapacity(slot);
			}
		}
		return std::clamp(maxCount, kIniParamsFloat4Count, kMaxIniParamsFloat4Count);
	}

	// Write into a zero-filled snapshot. Accept only the exact
	// lowercase, unpadded names that RegisterName would have looked up.
	static void WriteGlobals(const std::unordered_map<std::wstring, double> &globals, std::span<float> values)
	{
		const size_t slots = (std::min)(values.size() / 4, size_t{kMaxIniParamsFloat4Count});
		for (const auto &[name, value] : globals) {
			unsigned slot = 0, component = 0;
			if (ParseRegisterName(name, slot, component) && slot < slots)
				values[slot * 4 + component] = static_cast<float>(value);
		}
	}

	// Packs the register values observed through `lookup` into `count` float4
	// slots. `lookup` receives the register name (e.g. "x87") and returns its
	// VM value; registers nobody wrote read back 0, so the pack is exact even
	// for sparse writes.
	static std::vector<float> PackFloat4(
		unsigned count,
		const std::function<double(const std::wstring &)> &lookup)
	{
		if (count > kMaxIniParamsFloat4Count)
			count = kMaxIniParamsFloat4Count;
		std::vector<float> values(count * 4, 0.0f);
		for (unsigned slot = 0; slot < count; ++slot) {
			for (unsigned component = 0; component < 4; ++component) {
				const std::wstring name = RegisterName(slot, component);
				values[slot * 4 + component] =
					static_cast<float>(lookup ? lookup(name) : 0.0);
			}
		}
		return values;
	}
};

} // namespace Bunny
