// Standalone MSVC x64 CPU benchmark. See docs/DX12-IniParams-Snapshot.md for invocation.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/MigotoCommandVmUtils.hpp"
#include "DirectX12/ModRuntime/DX12CustomShaderRegisters.h"

namespace {
using Vm = MigotoCommandVmUtils;
using Registers = Bunny::DX12CustomShaderRegisters;
using Result = std::vector<float>;
using Clock = std::chrono::steady_clock;
constexpr unsigned width = Registers::kIniParamsFloat4Count * 4;
static_assert(width == 2048);
constexpr unsigned pairs = 12;
using Samples = std::array<double, pairs>;

// Keep only the glue between the VM and the register packers here. Both
// algorithms, all locking primitives and the VM storage come from src.
__declspec(noinline) Result CopyAndLookup()
{
	std::unordered_map<std::wstring, double> globals;
	Vm::CopyGlobals(&globals);
	return Registers::PackFloat4(Registers::kIniParamsFloat4Count, [&](const std::wstring &key) {
		const auto it = globals.find(key);
		return it == globals.end() ? 0.0 : it->second;
	});
}

__declspec(noinline) Result Direct()
{
	using Store = Vm::VariableStore;
	Result result(width, 0.f);
	std::lock_guard lock(Store::globalsMutex);
	Registers::WriteGlobals(Store::current.values, result);
	return result;
}

void Check(const char *name)
{
	const auto a = CopyAndLookup(), b = Direct();
	if (a.size() != width || b.size() != width ||
		std::memcmp(a.data(), b.data(), width * sizeof(float))) {
		std::fprintf(stderr, "FAIL: snapshot mismatch in %s\n", name);
		std::exit(EXIT_FAILURE);
	}
}

volatile uint32_t sink = 0;
__declspec(noinline) double Measure(Result (*snapshot)(), unsigned calls)
{
	uint32_t bits = 0;
	const auto start = Clock::now();
	for (unsigned i = 0; i < calls; ++i) {
		auto values = snapshot();
		bits += std::bit_cast<uint32_t>(values[(733 * i + 3) % width]);
	}
	const auto end = Clock::now();
	sink = bits;
	return std::chrono::duration<double, std::nano>(end - start).count() / calls;
}

double Median(Samples samples)
{
	std::sort(samples.begin(), samples.end());
	return (samples[pairs / 2 - 1] + samples[pairs / 2]) / 2;
}

void Run(const char *name, unsigned registers, unsigned others, unsigned calls)
{
	Vm::GlobalVariables vars;
	for (unsigned i = 0; i < registers; ++i) {
		const unsigned index = (733 * i + 3) % width;
		vars.values.emplace(Registers::RegisterName(index / 4, index % 4), i * 0.75 - 57.25);
	}
	for (unsigned i = 0; i < others; ++i)
		vars.values.emplace(L"$\\mods\\example\\variable_" + std::to_wstring(i), 0.125 * i);
	if (Vm::PublishGlobals(std::move(vars)).status != Vm::SettingsPublishStatus::Applied) {
		std::fprintf(stderr, "FAIL: PublishGlobals in %s\n", name);
		std::exit(EXIT_FAILURE);
	}
	Check(name);
	Measure(CopyAndLookup, 4);
	Measure(Direct, 4);
	Samples before{}, after{};
	unsigned wins = 0;
	for (unsigned i = 0; i < pairs; ++i) {
		const bool ab = (i % 2 == 0);
		const double first = Measure(ab ? CopyAndLookup : Direct, calls);
		const double second = Measure(ab ? Direct : CopyAndLookup, calls);
		before[i] = ab ? first : second;
		after[i] = ab ? second : first;
		wins += after[i] < before[i];
		std::printf("%s,%u,%u,%u,%u,%s,%.3f,%.3f\n", name, registers, others, calls,
			i + 1, ab ? "AB" : "BA", before[i], after[i]);
	}
	Check(name);
	const double a = Median(before), b = Median(after);
	std::fprintf(stderr, "%s median ns/call %.2f -> %.2f, %+.2f%%, faster %u/%u\n",
		name, a, b, 100.0 * (b / a - 1), wins, pairs);
}
}

int main()
{
	std::fprintf(stderr, "MSVC %d, %zu-bit, full CPU snapshot and destruction\n", _MSC_FULL_VER, 8 * sizeof(void *));
	std::puts("scene,registers,other_keys,iterations,pair,order,copy_lookup_ns_per_call,direct_ns_per_call");
	Run("empty", 0, 0, 128);
	Run("sparse", 8, 0, 128);
	Run("mixed", 32, 256, 96);
	Run("dense", 2048, 0, 64);
	Run("large", 32, 16384, 12);
	Vm::ClearGlobals();
	Check("clear");
	std::fputs("PASS: byte-identical snapshots\n", stderr);
}
