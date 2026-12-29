// Native WARP work with the production readback, shadow and overlay implementations.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "ShaderTools/DX12ShaderModelParse.h"
#include "ShaderTools/DX12ShaderReflection.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "ModRuntime/DX12ModRuntimeInternal.h"
#include "ModRuntime/DX12DispatchCommandLists.h"
#include "ModRuntime/DX12UploadPageAllocator.h"
#include "ModRuntime/DX12FrameBufferSnapshots.h"
#include "ModRuntime/DX12DirectDrawSrv.h"
#include "Presentation/DX12SwapChainQueues.h"
#include "Runtime/DX12GpuTimeline.h"
#include "Runtime/DX12SkinProbe.h"
#include "Runtime/DX12Mcp.h"
#include "tests/IniUnaryMathCases.h"
#include "tests/IniArithmeticCases.h"
#include "tests/IniBitwiseCases.h"
#include "tests/IniXInputCases.h"
#include "tests/IniKeyCycleCases.h"
#include "tests/IniKeyTransitionCases.h"
#include "tests/IniInputDelayCases.h"
#include "tests/IniForegroundWindowCases.h"
#include "tests/IniInputScopeCases.h"
#include "tests/IniLogicalCases.h"
#include "tests/IniEagerRandomCases.h"
#include "tests/IniEarlySettingsCases.h"
#include "tests/IniFileConditionCases.h"
#include "tests/IniKeyConditionCases.h"
#include "tests/IniFifoTextureCases.h"
#include "tests/IniKeyAbortCases.h"
#include "tests/IniConstantsAbortCases.h"
#include "tests/IniGraphicsAbortCases.h"
#include "tests/IniNestedGeometryCases.h"
#include "tests/GeometryAutoWindowCases.h"
#include "tests/IniOptionalIndexCases.h"
#include "tests/IniPresentPhaseCases.h"
#include "tests/ShaderRegexPatternCases.h"
#include "ModRuntime/DX12CustomShaderCompile.h"
#include "ShaderRegexCache.h"
#include "ModRuntime/DX12ShaderRegexCache.h"
#include "ModRuntime/DX12ShaderFixIndex.h"
#include "ShaderTools/DX12DxilDisassembly.h"
#include "ShaderTools/DX12DxbcDisassembly.h"
#include "D3D_Shaders/stdafx.h"
#include "tests/IniHuntingModeCases.h"
#include "tests/IniGraphicsConstantCases.h"
#include <iomanip>
#include <bit>
#include <barrier>
#include <xmmintrin.h>
#include <wrl/client.h>
#include <d3d12sdklayers.h>
#include <thread>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <stdexcept>

namespace
{
using Microsoft::WRL::ComPtr;

void Require(bool condition, const char *message)
{
	if (!condition) {
		fprintf(stderr, "Failed assertion: %s\n", message);
		fflush(stderr);
		throw std::runtime_error(message);
	}
}

std::vector<std::string> gSkippedAuditCases;

void RecordSkip(const char *name, const char *reason)
{
	gSkippedAuditCases.push_back(std::string(name) + " (" + reason + ")");
	fprintf(stderr, "SKIP DX12 audit: %s\n", gSkippedAuditCases.back().c_str());
}

std::filesystem::path CreateAuditFixtureDirectory(const wchar_t *prefix, const char *message)
{
	const auto directory = std::filesystem::current_path() /
		(std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	Require(std::filesystem::create_directory(directory), message);
	return directory;
}

void RemoveSettingsWithSsmtArtifacts(const std::filesystem::path &settingsPath)
{
	std::error_code ec;
	std::filesystem::remove(settingsPath, ec);
	const std::wstring prefix = settingsPath.filename().wstring() + L".ssmt-";
	const auto parent = settingsPath.parent_path();
	if (parent.empty())
		return;
	for (const auto &entry : std::filesystem::directory_iterator(parent, ec)) {
		if (entry.path().filename().wstring().rfind(prefix, 0) == 0)
			std::filesystem::remove(entry.path(), ec);
	}
}

void TestFileConditions()
{
	using Vm = MigotoCommandVmUtils;
	Vm::SetGlobal(L"$ini_expression_regression_value", 1);
	const auto samples = GetExpressionRandomSampleCount();
	for (const auto &test : migoto::tests::fileConditions) {
		Bunny::IniDocument doc;
		const std::wstring text = std::wstring(L"ConDiTion = ") + test.expression + L"\n[Constants]\nglobal $loaded = 3\n";
		Require(doc.Parse(text.c_str()) == test.validConstant && (doc.FindSection(L"Constants") != nullptr) == test.loads,
			"DX12 file guard determines both file contents and validation status");
	}
	for (unsigned hunting : {0u, 1u, 2u}) {
		Bunny::IniDocument doc;
		Bunny::IniFileParseResult parsed;
		Require(doc.AppendParse(L"condition=!hunting\n[Constants]\n", L"hunt.ini", L"", L"",
			migoto::InputDisableScope::ALL, &parsed, hunting) && parsed.conditionError.empty() == !hunting &&
			(doc.FindSection(L"Constants") != nullptr) == !hunting, "Hunting operands use the load-time runtime state");
	}
	const auto dir = std::filesystem::current_path() /
		(L"file-conditions-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	const auto mods = dir / L"Mods";
	Require(std::filesystem::create_directories(mods), "create file condition fixture");
	const auto root = dir / L"main.ini";
	const auto gated = dir / L"gated.ini";
	const auto child = dir / L"child.ini";
	const auto sibling = mods / L"sibling.ini";
	const auto saved = dir / L"user.ini";
	std::ofstream(root) << "[Include]\ninclude=gated.ini\ninclude_recursive=Mods\nuser_config=user.ini\n"
		"[Constants]\nglobal $loaded=0\nglobal $child=0\nglobal $sibling=0\n";
	std::ofstream(child) << "[Constants]\n$child=8\n";
	std::ofstream(sibling) << "condition=abs(-2) == 2\n[Constants]\n$sibling=3\n";
	std::ofstream(saved) << "[Constants]\n$unknown=12\n";
	auto gate = [&](const char *conditions) {
		std::ofstream(gated) << "namespace=Guarded\n" << conditions <<
			"[Include]\ninclude=child.ini\n[Constants]\n$loaded=5\n[KeyOnly]\nkey=F23\n$loaded=7\n";
	};
	auto load = [&](bool warn, bool active) {
		Bunny::MigotoIniLoadResult tree;
		Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &tree, {}, DX12HuntGetMode()) &&
			tree.errors.empty() && tree.includesComplete == !warn && tree.warnings.size() == static_cast<size_t>(warn),
			"file guard diagnostic and include completeness");
		if (warn)
			Require(tree.warnings.front().find(L"gated.ini:2:") != std::wstring::npos, "diagnostic identifies the condition source line");
		bool errors = false;
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, &errors, DX12ModLoadReason::UserReload) && !errors,
			"load siblings after checking the file's condition");
		Vm::State vm;
		Require(vm.Evaluate(L"$loaded") == (active ? 5 : 0) && vm.Evaluate(L"$child") == (active ? 8 : 0) &&
			vm.Evaluate(L"$sibling") == 3 && gKeyBindings.size() == (active ? 1u : 0u),
			"variables, nested includes, keys and independent sibling follow the file guard on reload");
	};
	gate("condition=1\ncondition=-0\ncondition=random(1)\n");
	load(false, false); // A decisive earlier line skips the rest of the file.
	gate("condition=0 || -1\n");
	load(false, true);
	std::ofstream(saved) << "[Constants]\n$unknown=12\n";
	gate("condition=random(1)\n");
	load(true, false);
	load(true, false);
	{
		std::ifstream input(saved);
		std::string bytes{std::istreambuf_iterator<char>(input), {}};
		Require(bytes.find("$unknown=12") != bytes.npos, "invalid guard cannot confirm cleanup for a missing declaration");
	}
	gate("condition=!hunting\n");
	load(DX12HuntGetMode() != 0, DX12HuntGetMode() == 0);
	DX12HuntToggle();
	load(DX12HuntGetMode() != 0, DX12HuntGetMode() == 0);
	DX12HuntToggle();
	gate("condition=nan\n");
	load(false, true);
	const std::string invalidUser = "condition=1 +\n[Constants]\n$unknown=12\n";
	std::ofstream(saved, std::ios::binary) << invalidUser;
	bool errors = false;
	Require(!DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, &errors, DX12ModLoadReason::UserReload) && errors &&
		Vm::State{}.Evaluate(L"$loaded") == 5, "invalid persist-file guard retains the live configuration");
	std::ofstream(root, std::ios::app) << "[IncludeAlias]\ninclude=user.ini\n";
	errors = false;
	Require(!DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, &errors, DX12ModLoadReason::UserReload) && errors &&
		Vm::State{}.Evaluate(L"$loaded") == 5, "an earlier include cannot hide an invalid persist-file guard");
	{
		std::ifstream input(saved, std::ios::binary);
		std::string bytes{std::istreambuf_iterator<char>(input), {}};
		Require(bytes == invalidUser, "failed guarded reload preserves the user settings file byte for byte");
	}
	Require(GetExpressionRandomSampleCount() == samples, "file guard parsing, reload and recovery never sample random");
	RemoveSettingsWithSsmtArtifacts(saved);
	for (const auto &path : {sibling, child, gated, root})
		std::filesystem::remove(path);
	std::filesystem::remove(mods);
	std::filesystem::remove(dir);
}

void TestShaderRegexExclusions()
{
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[ShaderRegexExcept]\nshader_model=ps_5_0\nexclude_hash=0XAbCd\n"
		L"exclude_hash=abcd\nexclude_hash=ffffffffffffffff\nhandling=skip\n"
		L"[ShaderRegexOther]\nshader_model=ps_5_0\n"
		L"[ShaderRegexInvalid]\nexclude_hash=1234567890abcdef0\nshader_model=ps_5_0\n"),
		"parse shader regex groups");
	std::vector<std::wstring> warnings;
	Bunny::MigotoShaderRegexParser::ParseSections(ini, &gShaderRegexes, warnings);
	Require(warnings.size() == 1 && gShaderRegexes.size() == 2, "discard invalid group only");
	Require(ShaderRegexesHaveExecutableGroup(gShaderRegexes, false),
		"shader skipping needs draw interception without texture overrides");
	const auto &excluded = gShaderRegexes.at(L"ShaderRegexExcept").excludedHashes;
	Require(excluded.size() == 2 && excluded.contains(UINT64_MAX), "full width and duplicate exclusions");

	std::unordered_set<std::wstring> seen;
	std::vector<Bunny::ShaderOverrideConfig> matches;
	AppendShaderRegexForShaderLocked(0xabcd, "ps_5_0", &matches, &seen);
	Require(matches.size() == 1 && matches.front().section == L"ShaderRegexOther",
		"exclusion is local to one regex group");
	AppendShaderRegexForShaderLocked(0xfedc, "ps_5_0", &matches, &seen);
	Require(matches.size() == 2 && matches.back().handlingSkip,
		"excluded shader cannot suppress a later eligible shader in the same PSO");

	Require(ini.Parse(L"[ShaderRegexExcept]\nshader_model=ps_5_0\n"), "reload regex");
	Bunny::MigotoShaderRegexParser::ParseSections(ini, &gShaderRegexes, warnings);
	seen.clear();
	matches.clear();
	AppendShaderRegexForShaderLocked(0xabcd, "ps_5_0", &matches, &seen);
	Require(matches.size() == 1, "reload drops obsolete exclusions");
	Require(ini.Parse(
		L"[ShaderRegexTrigger]\nshader_model=ps_5_0\nCheckTextureOverride=ib\n"),
		"parse a trigger-only group");
	Bunny::MigotoShaderRegexParser::ParseSections(ini, &gShaderRegexes, warnings);
	Require(gShaderRegexes.size() == 1 &&
		!ShaderRegexesHaveExecutableGroup(gShaderRegexes, false) &&
		ShaderRegexesHaveExecutableGroup(gShaderRegexes, true),
		"trigger-only shader groups enable interception when texture overrides are loaded");
	gShaderRegexes.clear();
}

void TestNamedScalarWrites()
{
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[Constants]\nglobal $value=20\nglobal $copy=0\nglobal locked $fixed=8\n"
		L"global $plain=41\nglobal $later=42\nglobal $invalid=43\nglobal $shadow=0\n"
		L"[CommandListScalar]\nlocal $tmp=2\n$tmp=$tmp+1\n$tmp=1+\npre $value=$value+$tmp\n"
		L"post $tmp=$tmp+2\npost $tmp=1+\npost $copy=$tmp\npost x87=$tmp\n"
		L"$plain=1+\n$plain=$missing+random(9)\n$plain=unknown_operand\n"
		L"post $later=1+\npost $later=$runtime+1\npost $later=unknown_operand\n"
		L"$invalid=\npost $invalid=\n$unknown=random(9)\npost $1bad=random(9)\n"
		L"$bad-name=random(9)\npost $runtime=random(9)\n$fixed=random(9)\n"
		L"if 1\nlocal $fixed=4\npost $fixed=$fixed+1\npost $shadow=$fixed\nendif\n"
		L"post $fixed=random(9)\npost $invalid=$expired\nif 1\nlocal $expired=7\nendif\n"),
		"parse scalar writes before assigning them to command phases");
	for (bool phased : {false, true}) {
		Bunny::CommandListMap flat;
		Bunny::CpuCommandLists split;
		const auto samples = GetExpressionRandomSampleCount();
		const auto compile = [&](Vm::GlobalVariables &globals) {
			if (phased)
				split = Bunny::CompilePhasedCommandLists<Bunny::CpuCommandLists>(ini, {L"CommandListScalar"}, true,
					[](const auto &) { return true; }, [](const auto &) { return true; }, &globals);
			else
				Bunny::MigotoCommandListParser::ParseSections(ini, &flat, {}, nullptr, &globals);
		};
		Require(Bunny::DX12ConstantsVmUtils::Initialize(ini, {}, nullptr, {}, Vm::AllowShortcuts,
			Vm::UnknownSettingsPolicy::Observe, {}, compile).status == Vm::SettingsPublishStatus::Applied,
			"compile named writes against the declaration snapshot");
		Vm::SetGlobal(L"$runtime", 7);
		Vm::State vm;
		if (phased) {
			split.at(L"commandlistscalar").vm.PushLocalScope();
			for (bool post : {false, true})
				Require(Bunny::RunCpuCommandPhase(split, L"CommandListScalar", post, [](const auto &) { return true; },
					[](Vm::State &state, const auto &action) {
						Require(ApplyDx12CommandVmAction(state, action, false), "apply phased scalar");
					}), "execute named scalar phase");
		} else {
			DX12CommandListExecutor::CommandVmRunScope execution(&vm, true);
			for (const auto &action : flat.at(L"CommandListScalar").actions)
				Require(ApplyDx12CommandVmAction(vm, action, true), "apply flat scalar");
		}
		Require(vm.Evaluate(L"$value") == 23 && vm.Evaluate(L"$copy") == 5 && vm.Evaluate(L"x87") == 5 &&
			vm.Evaluate(L"$fixed") == 8 && vm.Evaluate(L"$shadow") == 5,
			"valid pre and post writes retain locals, IniParams and local shadowing of locked globals");
		std::unordered_map<std::wstring, double> globals;
		Vm::CopyGlobals(&globals);
		Require(vm.Evaluate(L"$plain") == 41 && vm.Evaluate(L"$later") == 42 && vm.Evaluate(L"$invalid") == 43 &&
			vm.Evaluate(L"$runtime") == 7 && !globals.contains(L"$unknown") && !globals.contains(L"$1bad") &&
			!globals.contains(L"$bad-name") && GetExpressionRandomSampleCount() == samples,
			"invalid expressions and undeclared writes in either phase have no side effects");
		Vm::ClearGlobals();
	}
}

void TestFlatPostBranchLocals()
{
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[Constants]\nglobal $value=100\nglobal $nested=0\nglobal $outer=0\n"
		L"global $fallback=0\nglobal $other=0\nglobal $seen=0\n"
		L"global $early=0\nglobal $late=0\n"
		L"[CommandListFlat]\nif 1\nlocal $value=3\npost $value=$value+1\n$value=10\n"
		L"if 1\nlocal $delta=4\npost $value=$value+$delta\npost $nested=$value\n$delta=7\nendif\n"
		L"post $outer=$value\nelse\npost $outer=99\nendif\n"
		L"if 0\nlocal $value=88\npost $other=$value\nelse\nlocal $value=9\npost $other=$value\nendif\n"
		L"if 1\nlocal $offset=2\npost $early=$value+$offset\nlocal $value=7\npost $late=$value+$offset\nendif\n"
		L"if 1\npost $value=$value+1\nendif\npost $fallback=$value\n"
		L"[CommandListSection]\nlocal $offset=4\npost $early=$value+$offset\n"
		L"local $value=3\n$value=12\npost $late=$value+$offset\n"
		L"[CommandListTail]\nif 1\nlocal $value=4\npost $seen=$value\npost $value=$value+1\nendif\n"),
		"parse flat deferred branch assignments");
	Bunny::DX12ConstantsVmUtils::Initialize(ini);
	Bunny::CommandListMap lists;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists);
	Vm::State vm;
	const auto run = [&](const wchar_t *name) {
		for (const auto &action : lists.at(name).actions)
			Require(ApplyDx12CommandVmAction(vm, action, true), "execute parsed flat action");
	};
	{
		DX12CommandListExecutor::CommandVmRunScope scope(&vm, true);
		run(L"CommandListFlat");
		Require(vm.Evaluate(L"$value") == 100 && vm.Evaluate(L"$nested") == 0,
			"closed pre branches hide their locals before deferred assignments execute");
	}
	Require(vm.Evaluate(L"$nested") == 18 && vm.Evaluate(L"$outer") == 18 && vm.Evaluate(L"$other") == 9,
		"post reads final pre values and shares writes only with its active enclosing branches");
	Require(vm.Evaluate(L"$early") == 102 && vm.Evaluate(L"$late") == 9,
		"a later declaration only shadows the global for subsequent posts");
	Require(vm.Evaluate(L"$value") == 101 && vm.Evaluate(L"$fallback") == 101 && vm.localScopes.empty(),
		"outside a retained branch lookup falls back to the global");
	run(L"CommandListTail");
	auto copy = vm;
	vm.FlushPostAssignments(1);
	Require(vm.Evaluate(L"$seen") == 0 && vm.Evaluate(L"$value") == 101,
		"a partial flush updates the retained local without writing the shadowed global");
	copy.FlushPostAssignments();
	Require(vm.Evaluate(L"$seen") == 4 && copy.localScopes.empty() && copy.postAssignments.empty(),
		"copying a VM gives its queued posts independent branch values");
	vm.FlushPostAssignments();
	Require(vm.Evaluate(L"$seen") == 5 && vm.localScopes.empty() && vm.postAssignments.empty(),
		"the remaining post sees the update and releases the retained scope");
	{
		DX12CommandListExecutor::CommandVmRunScope interrupted(&vm, true);
		for (const auto &action : lists.at(L"CommandListTail").actions) {
			Require(ApplyDx12CommandVmAction(vm, action, true), "queue branch posts before early return");
			if (vm.postAssignments.size() == 2)
				break;
		}
	}
	Require(vm.Evaluate(L"$seen") == 4 && vm.Evaluate(L"$value") == 101 &&
		vm.branches.empty() && vm.localScopes.empty() && vm.postAssignments.empty(),
		"leaving before endif flushes the current posts and unwinds both local scopes");
	{
		DX12CommandListExecutor::CommandVmRunScope parent(&vm, true);
		vm.ApplyControlFlow(L"if 1");
		vm.DeclareLocal(L"local $value", L"2");
		vm.QueuePostAssign(L"$seen", L"$value");
		{
			DX12CommandListExecutor::CommandVmRunScope child(&vm, true);
			vm.DeclareLocal(L"local $value", L"7");
			vm.QueuePostAssign(L"$other", L"$value");
			vm.DeclareLocal(L"local $offset", L"1");
			vm.QueuePostAssign(L"$other", L"$other+$offset");
		}
		Require(vm.Evaluate(L"$value") == 2 && vm.Evaluate(L"$other") == 8 && vm.postAssignments.size() == 1,
			"a child command flushes its own posts and releases its section inside the caller's open arm");
		vm.ApplyControlFlow(L"endif");
	}
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$value") == 101 && vm.localScopes.empty(),
		"the outer command still owns its open branch and earlier queued post");
	{
		DX12CommandListExecutor::CommandVmRunScope section(&vm, true);
		run(L"CommandListSection");
		vm.Assign(L"$seen", L"0");
		{
			DX12CommandListExecutor::CommandVmRunScope child(&vm, true);
			run(L"CommandListTail");
		}
		Require(vm.Evaluate(L"$seen") == 4 && vm.Evaluate(L"$value") == 12 && vm.postAssignments.size() == 2,
			"child flush leaves the parent section and its queued writes intact");
		vm.ApplyControlFlow(L"else");
		const auto end = DX12RecordingCondition::Compile(L"endif");
		Require(end.has_value(), "compile unmatched endif");
		end->Apply(vm, {});
		Require(vm.Active() && vm.Evaluate(L"$value") == 12,
			"unmatched branch delimiters cannot close the enclosing section");
	}
	Require(vm.Evaluate(L"$early") == 105 && vm.Evaluate(L"$late") == 16 && vm.Evaluate(L"$value") == 101 &&
		vm.branches.empty() && vm.localScopes.empty() && vm.postAssignments.empty(),
		"section declarations only shadow globals in posts following the declaration");
	Vm::ClearGlobals();
}

void TestLockedVariables()
{
	using Vm = MigotoCommandVmUtils;
	using Keys = Bunny::MigotoKeyBindingUtils;
	const auto dir = CreateAuditFixtureDirectory(L"variables-", "create isolated variable fixture");
	const auto root = dir / L"main.ini";
	const auto user = dir / L"saved.ini";
	const auto write = [&](const wchar_t *file, const char *contents) {
		std::ofstream output(dir / file, std::ios::binary);
		output << contents;
		output.close();
		Require(output.good(), "write variable fixture");
	};
	write(L"main.ini", "[Include]\ninclude=a.ini\ninclude=b.ini\ninclude=c.ini\ninclude=d.ini\nuser_config=saved.ini\n"
		"[Constants]\nglobal persist $root=3\n");
	write(L"a.ini", "namespace=Mod A\n[Constants]\n$variant=random(99)\n"
		"persist locked global $variant=1.5\nglobal $variant=9\npost $variant=random(99)\n"
		"global locked $only_locked=3\nglobal $bad=1+\nglobal $bad=6\n"
		"global locked $future=$later\nglobal $future=2\nglobal $later=10\nglobal $probe\n"
		"if $root == 3\n$probe=$future+$bad\nendif\n"
		"[CommandListShadow]\nlocal $variant=4\n$variant=$variant+1\n$probe=$variant\n"
		"post $variant=6\npost $probe=$variant\npost $\\mod a\\variant=random(99)\n"
		"[CommandListQualified]\nlocal $base=6\n$\\mods\\my mod\\choice=$base\npost $\\mods\\my mod\\choice=$base+1\n"
		"post $\\mods\\my mod\\choice=1+\npost $\\mods\\my mod\\fixed=random(99)\n"
		"$\\mods\\my mod\\missing=random(99)\n$\\mods\\my mod\\bad-name=random(99)\n"
		"[KeyMode]\nkey=F2\ntype=cycle\ncondition=$probe==6\n"
		"$variant=random(9),2,3\n$probe=6,7\n");
	write(L"b.ini", "namespace=Skin\\\xe7\x8c\xab-mod\n[Constants]\nglobal persist $variant=20\n"
		"global persist $root=4\nglobal $step=2\n"
		"[KeyChange]\nkey=F3\ntype=hold\ncondition=$variant==40\n$variant=$step+3\n");
	write(L"c.ini", "namespace=C\n[Constants]\npersist $variant=30\n");
	write(L"d.ini", "namespace=Mods\\My Mod\n[Constants]\nglobal persist $choice=1\nglobal locked $fixed=9\n");
	write(L"saved.ini", "[Constants]\n$variant=40\n$only_locked=random(99)\n$root=50\n");
	Bunny::CommandListMap lists;
	std::vector<Keys::Binding> bindings;
	auto reload = [&] {
		Bunny::MigotoIniLoadResult config;
		Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &config) &&
			config.errors.empty() && config.warnings.empty(), "load included variable configs and user save");
		const auto bind = [&](Vm::GlobalVariables &globals) {
			Bunny::MigotoCommandListParser::ParseSections(config.document, &lists, {}, nullptr, &globals);
		};
		Bunny::DX12ConstantsVmUtils::Initialize(config.document, config.userConfigPath, nullptr, {}, Vm::AllowShortcuts,
			Vm::UnknownSettingsPolicy::Observe, {}, bind);
		Keys::ParseSections(config.document, &bindings);
	};
	const auto before = GetExpressionRandomSampleCount();
	reload();
	Vm::State vm;
	const std::wstring b = L"Skin\\\u732b-mod";
	Require(vm.Evaluate(L"$\\MOD A\\variant") == 1.5 && vm.Evaluate(L"$variant", b) == 40 &&
		vm.Evaluate(L"$\\c\\variant") == 40 && vm.Evaluate(L"$root") == 50 &&
		vm.Evaluate(L"$root", b) == 4 && vm.Evaluate(L"$probe", L"Mod A") == 8,
		"first valid declaration wins, legacy save fans out and root resolves independently");
	Require(!Vm::PersistDirty() && bindings.size() == 2 && bindings[0].variables.size() == 1 &&
		Keys::CycleValueCount(bindings[0]) == 2, "locked targets create no cycle steps or dirty writes");
	const auto &shadow = lists.at(L"CommandList\\Mod A\\Shadow");
	vm.PushLocalScope();
	for (const auto &action : shadow.actions)
		Require(ApplyDx12CommandVmAction(vm, action, true), "execute parsed variable action");
	Require(vm.Evaluate(L"$variant", L"Mod A") == 5 && vm.Evaluate(L"$variant", b) == 40,
		"a local shadows only the originating namespace");
	vm.FlushPostAssignments();
	vm.PopLocalScope();
	Require(vm.Evaluate(L"$\\mod a\\probe") == 6 && vm.Evaluate(L"$\\mod a\\variant") == 1.5 &&
		Keys::ConditionActive(bindings[0]) && Keys::ConditionActive(bindings[1]),
		"post preserves the local and explicit global resolves through the lock");
	Keys::FrameState keyState;
	auto ignoreCommand = [](const std::wstring &, bool) {};
	Keys::ProcessBindings(bindings, keyState, [](int vk) { return vk == VK_F2 || vk == VK_F3; }, {}, ignoreCommand);
	Require(vm.Evaluate(L"$\\mod a\\probe") == 7 && vm.Evaluate(L"$\\skin\\\u732b-mod\\variant") == 5 &&
		vm.Evaluate(L"$\\c\\variant") == 40 && Vm::PersistDirty(), "key conditions, cycle and hold use owner");
	Keys::ProcessBindings(bindings, keyState, [](int) { return false; }, {}, ignoreCommand);
	Require(vm.Evaluate(L"$variant", b) == 40, "hold release restores its own saved value");
	vm.PushLocalScope();
	for (const auto &action : lists.at(L"CommandList\\Mod A\\Qualified").actions)
		Require(ApplyDx12CommandVmAction(vm, action, true), "execute a cross-namespace write");
	Require(vm.Evaluate(L"$choice", L"Mods\\My Mod") == 6, "a whole scalar target retains spaces in a nested namespace");
	vm.FlushPostAssignments();
	vm.PopLocalScope();
	Require(vm.Evaluate(L"$choice", L"Mods\\My Mod") == 7 && vm.Evaluate(L"$fixed", L"Mods\\My Mod") == 9,
		"qualified post writes require an exact writable declaration and valid initializer");
	vm.Assign(L"$variant", L"44", b);
	Vm::SetGlobal(L"$\\mod a\\variant", 0);
	Require(vm.Evaluate(L"$\\mod a\\variant") == 1.5 && GetExpressionRandomSampleCount() == before,
		"locked immediate, post, save and key assignments do not evaluate their right side");
	Require(Vm::SavePersistedVariables(Vm::MakePersistTarget(user.wstring())), "write qualified save");
	std::wstring saved;
	Require(Bunny::MigotoIniLoaderPath::ReadFileText(user.wstring(), &saved) &&
		saved.find(L"$\\skin\\\u732b-mod\\variant = 44") != std::wstring::npos &&
		saved.find(L"$\\mods\\my mod\\choice = 7") != std::wstring::npos &&
		saved.find(L"$\\c\\variant = 40") != std::wstring::npos &&
		saved.find(L"mod a") == std::wstring::npos, "UTF-8 save contains only mutable persistent targets");
	write(L"a.ini", "namespace=Mod A\n[Constants]\nglobal persist $variant=12\n");
	reload();
	Require(!Vm::PersistDirty() && vm.Evaluate(L"$variant", L"Mod A") == 12 &&
		vm.Evaluate(L"$choice", L"Mods\\My Mod") == 7 &&
		vm.Evaluate(L"$variant", b) == 44 && vm.Evaluate(L"$root", b) == 4 &&
		vm.Evaluate(L"$\\c\\variant") == 40, "new save round trips and reload replaces flags");
	vm.Assign(L"$variant", L"13", L"Mod A");
	Require(vm.Evaluate(L"$variant", L"Mod A") == 13 && Vm::PersistDirty(), "reloaded declaration is writable");
	Vm::ClearGlobals();
	RemoveSettingsWithSsmtArtifacts(user);
	for (const auto *file : {L"main.ini", L"a.ini", L"b.ini", L"c.ini", L"d.ini"})
		std::filesystem::remove(dir / file);
	std::filesystem::remove(dir);
}

void TestSectionLocalPostOrder()
{
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[Constants]\nglobal $shared=20\nglobal $early=-1\nglobal $late=-1\n"
		L"global $stop=0\nglobal $reads=0\nglobal $count=0\nrun=CommandListOwner\n"
		L"[CommandListOwner]\nlocal $offset=4\nif $shared==20\npost $early=$shared+$offset\nendif\n"
		L"post $shared=31\nlocal $shared=5\n$shared=$shared+1\npost $shared=$shared+$offset\npost $late=$shared\n"
		L"[CommandListPreOnly]\nif $shared==31\n$reads=$reads+1\nendif\nif $stop\npre handling=abort\nendif\n"
		L"local $shared=$shared+1\n$count=$shared\n"), "parse section-local post order");
	Require(Bunny::DX12ConstantsVmUtils::Initialize(ini).status == Vm::SettingsPublishStatus::Applied,
		"run section locals across both phases");
	Vm::State vm;
	Require(vm.Evaluate(L"$early") == 24 && vm.Evaluate(L"$shared") == 31 && vm.Evaluate(L"$late") == 10,
		"earlier post tests and writes resolve the global until the declaration comes into scope");
	auto lists = Bunny::CompileCpuCommandLists(ini, {L"CommandListPreOnly"});
	Require(lists.at(L"commandlistpreonly").post.empty(), "pre-only locals do not schedule post work");
	const auto run = [&] {
		return Bunny::RunCpuCommandPhase(lists, L"CommandListPreOnly", false, [](const auto &) { return true; },
			[](Vm::State &state, const auto &action) {
				Require(ApplyDx12CommandVmAction(state, action, false), "run repeated pre-only action");
			});
	};
	Require(run() && vm.Evaluate(L"$count") == 1, "the first initializer sees a zero local");
	Vm::SetGlobal(L"$stop", 1);
	Require(!run(), "abort before the next local declaration");
	Vm::SetGlobal(L"$stop", 0);
	Require(run() && vm.Evaluate(L"$reads") == 3 && vm.Evaluate(L"$count") == 2 && vm.Evaluate(L"$shared") == 31,
		"earlier tests read the global on every call and a skipped initializer retains its previous local");
}

void TestLocalDeclarationOrder()
{
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[Constants]\nglobal $shared=20\nglobal $self=-1\nglobal $parent=-1\nglobal $selfpost=-1\n"
		L"global $after=-1\nglobal $failed=-1\nglobal $retry=-1\nrun=CommandListProbe\n"
		L"[CommandListProbe]\nif 1\nlocal $shared=$shared+1\npre $self=$shared\npost $selfpost=$shared\n"
		L"local $shared=54+random(17)\nif 1\nlocal $shared=33\n$parent=$shared\nendif\n$after=$shared\nendif\n"
		L"if 1\nlocal $shared=1+\n$failed=$shared\nlocal $shared=7\n$retry=$shared\nendif\n"
		L"[CommandListBind]\nlocal $counter=$counter+1\npre $self=$counter\n"), "parse local declaration scope");
	Bunny::CommandListMap parsed;
	const auto bind = [&](Vm::GlobalVariables &globals) {
		Bunny::MigotoCommandListParser::ParseSections(ini, &parsed, {}, nullptr, &globals);
	};
	const auto before = GetExpressionRandomSampleCount();
	Require(Bunny::DX12ConstantsVmUtils::Initialize(ini, {}, nullptr, {}, Vm::AllowShortcuts,
		Vm::UnknownSettingsPolicy::Observe, {}, bind).status == Vm::SettingsPublishStatus::Applied,
		"bind named locals and execute both phases from Constants");
	Vm::State vm;
	Require(vm.Evaluate(L"$self") == 1 && vm.Evaluate(L"$parent") == 1 && vm.Evaluate(L"$after") == 1 &&
		vm.Evaluate(L"$selfpost") == 1 && GetExpressionRandomSampleCount() == before,
		"self-reference binds before initialization and rejected redeclarations do not evaluate");
	Require(vm.Evaluate(L"$failed") == 20 && vm.Evaluate(L"$retry") == 7 && vm.Evaluate(L"$shared") == 20,
		"a failed initializer leaves the global visible and permits a later declaration");
	Require(parsed.at(L"CommandListBind").actions.size() == 2, "strict parsing binds a self-reference without a global");
}

void TestPhasedBranchLocals()
{
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[Constants]\nglobal $shared=20\nglobal $before=0\nglobal $copy=0\nglobal $outside=0\n"
		L"global $scale=50\nglobal $alternate=0\nglobal $switch=0\nglobal $aborted=0\nrun=CommandListScope\n"
		L"[CommandListScope]\nif random(1) >= 0\nlocal $unused=0\nendif\n"
		L"if 1\npost $before=$shared\nlocal $shared=5\npre $shared=$shared+1\n"
		L"  if 1\nlocal $scale=4\npost $shared=$shared+$scale\nendif\n"
		L"  post $copy=$shared+$scale\nendif\npost $outside=$shared\n"
		L"if $switch\nlocal $shared=random(9)\npost $shared=$shared+1\npost $alternate=$shared\n"
		L"else\nlocal $shared=12\n$switch=1\npost $alternate=$shared\nendif\n"
		L"if 1\nlocal $shared=13\nif 1\nlocal $scale=7\nrun=CommandListStop\n"
		L"$shared=27\npost $aborted=$shared*$scale\nendif\nendif\n"
		L"[CommandListStop]\npre handling=abort\n"),
		"parse shared branch locals in a phased command list");
	const auto before = GetExpressionRandomSampleCount();
	Require(Bunny::DX12ConstantsVmUtils::Initialize(ini).status == Vm::SettingsPublishStatus::Applied,
		"execute both phases of the named list during Constants");
	Vm::State vm;
	Require(vm.Evaluate(L"$before") == 20 && vm.Evaluate(L"$copy") == 60 && vm.Evaluate(L"$outside") == 20 &&
		vm.Evaluate(L"$shared") == 20 && vm.Evaluate(L"$scale") == 50,
		"post sees final pre values at each declaration, and nested scopes end independently");
	Require(vm.Evaluate(L"$alternate") == 1 && GetExpressionRandomSampleCount() == before + 1,
		"post switching arms neither inherits a sibling local nor reruns pre-only conditions and initializers");
	Require(vm.Evaluate(L"$aborted") == 91, "post sees all open branch locals after a nested pre abort");
}

void TestConstantsAbort()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"constants-abort-", "create Constants fixture");
	const auto root = dir / L"main.ini";
	const auto settings = dir / L"saved.ini";
	Vm::State vm;
	for (const auto &sample : migoto::tests::constantsAbortCases) {
		std::ofstream(root) << "[Include]\nuser_config=saved.ini\n[System]\nclear_unknown_settings=0\n[Constants]\n"
			<< migoto::tests::ConstantsAbortIni(sample.mode, sample.explicitRun);
		for (auto reason : {DX12ModLoadReason::Initial, DX12ModLoadReason::UserReload}) {
			std::ofstream(settings) << migoto::tests::constantsAbortSettings;
			bool errors = false;
			Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, &errors, reason) && !errors, "load Constants fixture");
			for (size_t i = 0; i < sample.expected.size(); ++i) {
				const auto name = migoto::tests::constantsAbortNames[i];
				const auto value = vm.Evaluate(name);
				if (value != sample.expected[i])
					std::fprintf(stderr, "Constants mode=%u explicit=%d %ls=%g expected=%d\n",
						sample.mode, sample.explicitRun, name, value, sample.expected[i]);
				Require(value == sample.expected[i], "Constants phases, nested abort and saved assignment");
			}
			Require(Vm::PersistDirty() == (sample.expected[3] != 0), "only executed post-phase writes dirty settings");
			vm.Assign(L"$saved", L"90");
			DX12ModSavePersistStateOnExit();
			std::ifstream input(settings);
			const std::string saved(std::istreambuf_iterator<char>(input), {});
			Require(saved.find("$orphan = 87") != saved.npos && saved.find("$saved = 90") != saved.npos,
				"unreached orphan in the user config survives a subsequent save");
		}
	}
	RemoveSettingsWithSsmtArtifacts(settings);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
	Vm::ClearGlobals();
}

void TestInactiveUserSettings()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"inactive-settings-", "create inactive settings fixture");
	const auto root = dir / L"main.ini";
	const auto settings = dir / L"saved.ini";
	const auto second = dir / L"second.ini";
	const auto mod = dir / L"mod.ini";
	auto configure = [&](bool enabled, bool switchOwner = false) {
		std::ofstream ini(root);
		ini << "[Include]\nuser_config=" << (switchOwner ? "second.ini" : "saved.ini") << "\n";
		if (enabled)
			ini << "include=mod.ini\n";
		ini << "[System]\nclear_unknown_settings=0\n[Constants]\n"
			"global persist $active=3\nglobal locked $fixed=17\nglobal $ordinary=8\n"
			"$from_mod=23\n";
		Require(ini.good(), "write inactive settings config");
	};
	auto fileText = [](const std::filesystem::path &path) {
		std::ifstream input(path, std::ios::binary);
		Require(input.good(), "read saved configuration");
		return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
	};
	std::ofstream(mod) << "namespace=Mod X\n[Constants]\nglobal persist $choice=7\n";
	std::ofstream(settings) << "[Constants]\n$active=4\n$fixed=91\n$ordinary=2\n"
		"$\\Mod X\\choice = -0B101\n$infinity=+inf\n$bad=3+4\n$side_effect=random(9)\n"
		"$invalid-name=5\n$poolabsent[02]=21\n$poolabsent[4x]=12\n";
	configure(false);
	const auto randomBefore = GetExpressionRandomSampleCount();
	Require(DX12ModRuntimeLoad(root.c_str()), "initial load with inactive mod");
	Vm::State vm;
	Require(vm.Evaluate(L"$active") == 4 && vm.Evaluate(L"$ordinary") == 8 &&
		vm.Evaluate(L"$fixed") == 17 && vm.Evaluate(L"$\\mod x\\choice") == 0 &&
		GetExpressionRandomSampleCount() == randomBefore, "inactive settings have no live VM effects");
	vm.Assign(L"$active", L"11");
	const auto original = fileText(settings);
	HANDLE blocked = CreateFileW(settings.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(blocked != INVALID_HANDLE_VALUE, "lock settings against replacement");
	const bool reloadFailed = !DX12ModRuntimeReload();
	CloseHandle(blocked);
	Require(reloadFailed && Vm::PersistDirty() && vm.Evaluate(L"$active") == 11 &&
		fileText(settings) == original, "replacement failure retains original file and live values for reload retry");
	Require(DX12ModRuntimeReload() && !Vm::PersistDirty(), "successful retry saves before rebuilding");
	const auto saved = fileText(settings);
	Require(saved.find("$\\mod x\\choice = -5") != saved.npos &&
		saved.find("$poolabsent[2] = 21") != saved.npos && saved.find("$ordinary = 2") != saved.npos &&
		saved.find("$infinity = inf") != saved.npos && saved.find("$active = 11") != saved.npos &&
		saved.find("$fixed") == saved.npos && saved.find("$from_mod") == saved.npos &&
		saved.find("$side_effect") == saved.npos && saved.find("$bad") == saved.npos &&
		saved.find("invalid-name") == saved.npos && saved.find("[4x]") == saved.npos,
		"save keeps only valid numeric user-file settings and current persistent variables");
	configure(true);
	Require(DX12ModRuntimeReload() && vm.Evaluate(L"$\\mod x\\choice") == -5,
		"re-enabled mod recovers its saved value");
	std::ofstream(second) << "[Constants]\n$active=6\n$second_only=31\n";
	configure(false, true);
	blocked = CreateFileW(second.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(blocked != INVALID_HANDLE_VALUE, "deny reads of new settings owner");
	const bool readFailed = !DX12ModRuntimeReload();
	CloseHandle(blocked);
	Require(readFailed && vm.Evaluate(L"$\\mod x\\choice") == -5,
		"unreadable settings keep previous configuration");
	vm.Assign(L"$active", L"13");
	DX12ModSavePersistStateOnExit();
	const auto previousOwner = fileText(settings);
	Require(previousOwner.find("$active = 13") != previousOwner.npos &&
		fileText(second).find("$active=6") != std::string::npos, "failed load retains previous save owner");
	Require(DX12ModRuntimeReload() && vm.Evaluate(L"$active") == 6, "read new owner after retry");
	vm.Assign(L"$active", L"12");
	DX12ModSavePersistStateOnExit();
	const auto other = fileText(second);
	Require(other.find("$second_only = 31") != other.npos && other.find("$active = 12") != other.npos &&
		other.find("choice") == other.npos && other.find("$ordinary") == other.npos &&
		fileText(settings) == previousOwner, "owner switch isolates saved unknowns");
	std::ofstream(second) << "[Constants]\n$active=22\n";
	DX12ModSavePersistStateOnExit();
	Require(DX12ModRuntimeReload() && vm.Evaluate(L"$active") == 22,
		"clean exit and reload preserve externally edited user_config");
	RemoveSettingsWithSsmtArtifacts(settings);
	RemoveSettingsWithSsmtArtifacts(second);
	for (const auto &path : {mod, root})
		std::filesystem::remove(path);
	std::filesystem::remove(dir);
	Vm::ClearGlobals();
}

void TestSettingsHotkeys()
{
	using Keys = DX12HuntingHotkeys;
	auto &hotkeys = Keys::Instance();
	auto install = [&](const wchar_t *config, std::initializer_list<int> held, size_t expectedWarnings) {
		Bunny::IniDocument ini;
		Require(ini.Parse(config), "parse settings hotkeys");
		std::vector<std::wstring> warnings;
		auto bindings = Keys::Parse(ini, warnings);
		Require(warnings.size() == expectedWarnings, "report invalid settings chords");
		hotkeys.Install(std::move(bindings), [&](int vk) { return std::find(held.begin(), held.end(), vk) != held.end(); });
	};
	auto poll = [&](std::initializer_list<int> held) {
		return hotkeys.Poll([&](int vk) { return std::find(held.begin(), held.end(), vk) != held.end(); }, 1000);
	};
	install(L"[Hunting]\n", {}, 0);
	Require(poll({VK_CONTROL, VK_MENU, VK_F10}) == 0 &&
		poll({VK_DECIMAL, VK_F10}) == 0 && poll({VK_RWIN, VK_F10}) == 0 &&
		poll({VK_F10}) == static_cast<LONG64>(DX12UiActionBits::ModReload), "legacy configs keep the unmodified F10 binding only");
	install(L"[Hunting]\nreload_config=\nwipe_user_config=no_shift bogus VK_F10\n", {}, 1);
	Require(poll({VK_F10}) == 0, "empty or malformed chord is disabled as a whole");
	install(L"[Hunting]\nreload_config=Prnt Scrn\nwipe_user_config=no_modifiers\n", {}, 1);
	Require(poll({}) == 0 && poll({VK_SNAPSHOT}) == static_cast<LONG64>(DX12UiActionBits::ModReload),
		"legacy key with spaces works and a wipe requires a positive key");
	const auto duplicate = L"[Hunting]\nreload_config=ctrl no_0x41 F7\nwipe_user_config=ctrl no_0x41 F7\n";
	install(duplicate, {VK_CONTROL, VK_F7}, 0);
	Require(poll({VK_CONTROL, VK_F7}) == 0 &&
		poll({VK_CONTROL, 'A', VK_F7}) == 0 &&
		poll({VK_CONTROL, VK_F7}) == (static_cast<LONG64>(DX12UiActionBits::ModReload) | static_cast<LONG64>(DX12UiActionBits::WipeUserConfig)), "rebind while held waits for release before dispatching shared chords");
	install(duplicate, {}, 0);
	Require(poll({VK_CONTROL, VK_F7}) == 0, "unchanged held binding survives reinstall");
	poll({});
}

class RecordedControllers
{
public:
	inline static migoto::XInputSnapshot hardware;
	inline static std::array<unsigned, XUSER_MAX_COUNT> reads{};

	static DWORD WINAPI Read(DWORD port, XINPUT_STATE *state)
	{
		++reads.at(port);
		const auto &slot = hardware.slots.at(port);
		if (!slot.connected)
			return ERROR_DEVICE_NOT_CONNECTED;
		*state = slot.state;
		return ERROR_SUCCESS;
	}
};

void TestComputeRootInvalidation()
{
	using Runtime = DX12CommandListRuntime;
	auto state = std::make_unique<DX12SimulateContext>();
	constexpr UINT last = MaxRootParameters - 1;
	constexpr UINT value = 37;
	const auto bind = [&] {
		Runtime::RememberRootDescriptorTable(state.get(), false, 1, {64});
		Runtime::RememberComputeRootDescriptor(state.get(), last, D3D12_ROOT_PARAMETER_TYPE_SRV, 256);
		Runtime::RememberComputeRoot32BitConstants(state.get(), 3, 0, 1, &value);
		Require(state->computeRootTables[1].valid && state->computeRootDescriptors[last].valid &&
			state->computeRootConstants[3].valid, "record sparse compute roots");
	};
	const auto checkCleared = [&] {
		Require(!state->computeRootDescriptors[last].valid && !state->computeRootTables[1].valid &&
			!state->computeRootTableValidCount && !state->computeRootConstants[3].valid &&
			!state->computeRootConstants[3].maxSet, "invalidate all previously bound compute roots");
	};
	bind();
	Runtime::RememberComputeRootDescriptor(state.get(), last, D3D12_ROOT_PARAMETER_TYPE_SRV, 0);
	Require(!state->computeRootDescriptors[last].valid, "explicitly unbind the last compute root");
	bind();
	Runtime::Reset(state.get(), nullptr);
	checkCleared();
	bind();
	Runtime::Reset(state.get(), nullptr);
	checkCleared();
}

void TestDispatchPhaseReload()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"phase-reload-", "create dispatch phase fixture");
	const auto root = dir / L"main.ini";
	const auto load = [&](bool indirect) {
		std::ofstream file(root);
		file << "[Constants]\nglobal $before=37\nglobal $seen=37\nglobal $pick=37\nx87=37\n"
			"[ShaderOverrideEpoch]\nhash=1020304050607080\nrun=CommandListEpoch\n"
			"[CommandListEpoch]\nif 1\n";
		if (indirect)
			file << "local $m=57\n$before=$m\npost $seen=$m\nendif\n";
		else
			file << "local $m=PoolEpoch[5]->originalformat\n$before=$m\npost $seen=$m\npost x87=$m\n"
				"post $pick=PoolEpoch[7]->getmatchformat\nendif\n"
				"[PoolEpoch]\npool_index_type=fifo\npool_size=2\npool_allocate_slot_on_missing=1\nmatch_format=R16_UINT\n";
		file.close();
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load a scalar dispatch program without a device");
	};
	Vm::State vm;
	DX12PsoShaderInfo shader{};
	shader.hasCS = true;
	shader.cs = 0x1020304050607080ULL;
	auto state = std::make_unique<DX12SimulateContext>();
	const auto run = [&](bool indirect, bool draw, bool reload) {
		load(indirect);
		bool skip = false;
		auto commands = DX12ModCompileDispatchCommands(nullptr, shader, skip);
		Require(commands && !skip, "compile dispatch phase actions");
		unsigned calls = 0;
		const auto issue = [&] {
			++calls;
			Require(vm.Evaluate(L"$before") == 57 && vm.Evaluate(L"$seen") == 37, "pre precedes native dispatch");
			if (reload)
				load(indirect);
		};
		if (draw) {
			AcquireSRWLockExclusive(&gModLock);
			const auto graphics = DX12CompileIndirectDrawPlanLocked({&gShaderOverrides.at(shader.cs)});
			ReleaseSRWLockExclusive(&gModLock);
			Require(bool(graphics), "compile indirect graphics phase actions");
			DX12RunIndirectDrawCommands(*graphics, nullptr, *state, DrawCall::DrawInstancedIndirect, 0, issue);
		} else if (indirect) {
			DX12RunIndirectDispatchCommands(*commands, nullptr, *state, 0, issue);
		} else {
			DX12RunDispatchCommands(*commands, nullptr, 0, 1, 1, 1, nullptr, [&](const DX12BoundDispatch *) { issue(); });
		}
		const auto expected = reload ? 37 : 57;
		Require(calls == 1 && vm.Evaluate(L"$seen") == expected, "only the originating phase can export a local");
		if (!indirect) {
			Require(vm.Evaluate(L"x87") == expected && vm.Evaluate(L"$pick") == expected,
				"prepared parameters and pool getters stop at a native reload");
			if (reload)
				Require(gFileTexturePools.at(L"poolepoch")->fifo->Select(9, false) == 0,
					"retired post did not claim the first incoming FIFO slot");
		}
	};
	const unsigned saved = DX12RecordingVariants::Mask();
	const auto interpret = static_cast<unsigned>(DX12RecordingVariants::Option::InterpretComputeActions);
	for (const auto mask : {saved & ~interpret, saved | interpret}) {
		DX12RecordingVariants::Set(mask);
		run(false, false, false);
		run(false, false, true);
	}
	DX12RecordingVariants::Set(saved);
	for (const bool draw : {false, true}) {
		run(true, draw, false);
		run(true, draw, true);
	}
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestPoolIndexGetter()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"pool-index-", "create CPU pool index fixture");
	auto root = dir / L"main.ini";
	std::ofstream(root) << "[Constants]\nglobal $guard=37\nglobal $first=37\nglobal $i=1\n"
		"global $uid=90\nglobal $prebefore=0\nglobal $preafter=0\nglobal $postbefore=0\nglobal $postafter=0\n"
		"$first=#PoolQueue[0]\nrun=CommandListIndexTwice\nrun=CommandListIndexTwice\n"
		"[PoolRepeat]\npool_size=4\npool_index_type=fifo\npool_allocate_slot_on_missing=1\n"
		"[CommandListIndexTwice]\n$prebefore=$prebefore*10+1+#PoolRepeat[$uid]\n"
		"post $postbefore=$postbefore*10+1+#PoolRepeat[$uid]\n"
		"local $uid=$uid+1\n$preafter=$preafter*10+1+PoolRepeat[$uid]->Index\n"
		"post $postafter=$postafter*10+1+PoolRepeat[$uid]->Index\npost $uid=$uid+1\n"
		"[PoolRing]\npool_size=3\n[PoolFixed]\npool_size=3\npool_index_type=static\n"
		"[PoolMiss]\npool_index_type=fifo\npool_size=2\n"
		"[PoolQueue]\npool_index_type=fifo\npool_allocate_slot_on_missing=1\npool_size=2\n"
		"[PoolOrder]\npool_index_type=fifo\npool_allocate_slot_on_missing=1\npool_size=2\n"
		"[CommandListPick]\nif 1\nlocal $i=-1.9\n$guard=#PoolRing[$i]\nendif\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial),
		"load pool index expressions without a device");
	Vm::State vm;
	vm.call.type = DrawCall::Draw;
	const auto check = [&](const wchar_t *expression, float expected) {
		// A rejected assignment must not be mistaken for a valid slot zero.
		Vm::SetGlobal(L"$guard", 37);
		vm.Assign(L"$guard", expression);
		const auto actual = vm.Evaluate(L"$guard");
		if (actual != expected)
			fprintf(stderr, "Pool index query %ls returned %.9g, expected %.9g\n", expression, actual, expected);
		Require(actual == expected, "physical pool slot or unchanged destination");
	};

	Require(vm.Evaluate(L"$first") == 0, "Constants claims the first FIFO slot");
	// Each digit records one slot plus one. UID 90 owns slot zero. Both pre calls
	// finish before the first post, so local UIDs are 1, 2 in pre and 2, 3 in post.
	Require(vm.Evaluate(L"$prebefore") == 11 && vm.Evaluate(L"$preafter") == 23,
		"each pre sees the global UID until its declaration and increments the retained local");
	Require(vm.Evaluate(L"$postbefore") == 11 && vm.Evaluate(L"$postafter") == 34 &&
		vm.Evaluate(L"$uid") == 90, "both posts restore at the declaration and share the updated local UID");
	check(L"PoolRing->Index", 3);
	check(L"#PoolRing[3]", 0);
	check(L"PoolRing[-1.9]->INDEX", 2);
	check(L"#PoolRing[inf]", -3);
	check(L"PoolFixed[-1]->Index", 2);
	check(L"#PoolFixed[$i]", 37);
	check(L"PoolFixed[1+0]->Index", 37);
	check(L"#PoolFixed[inf]", 37);
	check(L"#PoolRing[0]->Index", 37);
	for (const auto &action : gCommandLists.at(L"CommandListPick").actions)
		Require(ApplyDx12CommandVmAction(vm, action, true), "execute parsed local pool index");
	Require(vm.Evaluate(L"$guard") == 2 && vm.Evaluate(L"$i") == 1, "branch-local index shadows the global");

	check(L"#PoolMiss[123]", -1);
	Require(!gFileTexturePools.at(L"poolmiss")->fifo->Select(123, false), "a template read does not allocate");
	Require(gFileTexturePools.at(L"poolmiss")->fifo->Select(42, true) == 0, "the first FIFO write uses slot zero");
	check(L"PoolMiss[42]->Index", 0);
	check(L"#PoolQueue[-0]", 1);
	check(L"PoolQueue[0]->index", 0);
	check(L"#PoolQueue[$missing]", 37);
	check(L"#PoolQueue[9]", 0);
	check(L"PoolQueue[0]->index", 1);
	// Eager reads claim 22 then 11. The logical RHS must still displace 22 with 33.
	check(L"#PoolOrder[11] - PoolOrder[22]->Index", 1);
	check(L"1 || #PoolOrder[33]", 1);
	check(L"#PoolOrder[22]", 1);
	const auto samples = GetExpressionRandomSampleCount();
	check(L"#PoolRing[random(1)*0]", 0);
	check(L"#PoolMissing[random(1)]", 37);
	Require(GetExpressionRandomSampleCount() == samples + 1 &&
		gFileTexturePools.at(L"poolqueue")->views.empty() && gFileTexturePools.at(L"poolring")->views.empty(),
		"one sample for a bound index and no file texture views");

	const auto generation = DX12ModGetReloadGenerationFast();
	vm.drawContext = &root;
	vm.drawHasOverride = [](void *path) {
		Require(DX12ModRuntimeLoad(static_cast<std::filesystem::path *>(path)->c_str(), nullptr, nullptr, nullptr,
			DX12ModLoadReason::UserReload), "reload during a physical slot query");
		return false;
	};
	check(L"#PoolQueue[draw_has_override+9]", 37);
	Require(DX12ModGetReloadGenerationFast() != generation && vm.Evaluate(L"$first") == 0,
		"the replacement FIFO starts with its own Constants read");
	check(L"#PoolQueue[11]", 1);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestPoolGetterGeneration()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"pool-reload-", "create CPU pool reload fixture");
	auto root = dir / L"main.ini";
	const auto write = [&](const char *format) {
		std::ofstream(root) << "[Constants]\nglobal $guard=37\nglobal $incoming=0\nglobal persist $touch=0\n"
			"global $pick=37\n$incoming=PoolEpoch[0]->originalformat\n"
			"[PoolEpoch]\npool_index_type=fifo\npool_size=2\npool_allocate_slot_on_missing=1\nmatch_format=" << format << "\n"
			"[CommandListPostEpoch]\nif 1\nlocal $m=PoolEpoch[5]->originalformat\n"
			"post $guard=$m\npost $pick=PoolEpoch[7]->getmatchformat\nendif\n";
	};
	write("R16_UINT");
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial),
		"load the first pool generation without a device");
	Vm::State vm;
	vm.call.type = DrawCall::Draw;
	vm.DeclareLocal(L"local $slot", L"37");
	const std::wstring query = L"PoolEpoch[draw_has_override+2]->getmatchformat";
	Require(vm.Evaluate(query) == static_cast<int>(DXGI_FORMAT_R16_UINT) && vm.Evaluate(L"$incoming") == static_cast<int>(DXGI_FORMAT_R16_UINT),
		"the incoming Constants and the live VM both resolve the first pool");

	const auto postGeneration = DX12ModGetReloadGenerationFast();
	const auto epochActions = gCommandLists.at(L"CommandListPostEpoch").actions;
	const auto queueBranch = [&] {
		for (const auto &action : epochActions)
			Require(ApplyDx12CommandVmAction(vm, action, true, nullptr, postGeneration),
				"execute parsed branch before a deferred flush");
		Require(vm.postAssignments.size() == 2 && vm.branches.empty(), "queue the local and the FIFO read");
	};
	queueBranch();
	Vm::SetGlobal(L"$touch", 1);
	vm.FlushPostAssignments();
	Require(Vm::PersistDirty() && vm.Evaluate(L"$guard") == static_cast<int>(DXGI_FORMAT_R16_UINT) &&
		vm.Evaluate(L"$pick") == static_cast<int>(DXGI_FORMAT_R16_UINT), "same-generation persistent edits keep both posts live");
	Vm::ClearPersistDirty();
	queueBranch();

	// Keep the displaced pool alive as it would be while another reader waits
	// on gModLock. Trigger real reloads at two deterministic operand boundaries.
	auto displaced = gFileTexturePools.at(L"poolepoch");
	std::weak_ptr<Bunny::FileTexturePool> weak = displaced;
	write("R32_UINT");
	vm.drawContext = &root;
	vm.drawHasOverride = [](void *path) {
		Require(DX12ModRuntimeLoad(static_cast<std::filesystem::path *>(path)->c_str(), nullptr, nullptr, nullptr,
			DX12ModLoadReason::UserReload), "reload during a pool expression");
		return false;
	};
	vm.Assign(L"$slot", query);
	Require(vm.Evaluate(L"$incoming") == static_cast<int>(DXGI_FORMAT_R32_UINT) && vm.Evaluate(L"$slot") == 37,
		"retirement before slot selection rejects a still-owned old FIFO");
	displaced.reset();
	Require(weak.expired(), "cached plans and queued posts do not keep displaced pools alive");
	// Constants selected slot 0. An old read of UID 7 would steal slot 1.
	vm.FlushPostAssignments(1);
	vm.FlushPostAssignments();
	// A command holding an older snapshot may reach its first post after Constants published new globals.
	for (const auto &action : epochActions) {
		if (action.kind == Bunny::CommandListActionKind::PostVariableAssignment)
			Require(ApplyDx12CommandVmAction(vm, action, true, nullptr, postGeneration),
				"consume a post from the old command snapshot");
	}
	Require(vm.postAssignments.empty(), "an old invocation cannot queue a read against the incoming registry");
	Require(vm.postAssignments.empty() && vm.localScopes.size() == 1 &&
		vm.Evaluate(L"$guard") == 37 && vm.Evaluate(L"$pick") == 37 &&
		gFileTexturePools.at(L"poolepoch")->fifo->Select(9, false) == 1,
		"retired branch posts neither publish a local nor claim a slot in the replacement FIFO");

	// Eager operands run right-to-left. The old getter has already returned
	// when the draw operand replaces the global variable store.
	write("R16_UINT");
	const std::wstring lateReload = L"draw_has_override + PoolEpoch[7]->originalformat";
	vm.Assign(L"$guard", lateReload);
	Require(vm.Evaluate(L"$incoming") == static_cast<int>(DXGI_FORMAT_R16_UINT) && vm.Evaluate(L"$guard") == 37,
		"a previously read format cannot overwrite the incoming globals");
	vm.drawHasOverride = [](void *) { Vm::SetGlobal(L"$touch", 1); return false; };
	vm.Assign(L"$guard", lateReload);
	Require(Vm::PersistDirty() && vm.Evaluate(L"$guard") == static_cast<int>(DXGI_FORMAT_R16_UINT),
		"a same-generation persistent write does not invalidate the pool binding");
	Vm::ClearPersistDirty();
	vm.drawHasOverride = nullptr;
	vm.drawContext = nullptr;

	write("R32_UINT");
	const auto gates = DX12StageGates::effective.fetch_and(~DX12StageGates::Bit(DX12StageGates::Gate::ModConstants));
	const bool loaded = DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	DX12StageGates::effective.store(gates);
	vm.Assign(L"$guard", query);
	Require(loaded && vm.Evaluate(L"$incoming") == static_cast<int>(DXGI_FORMAT_R16_UINT) && vm.Evaluate(L"$guard") == static_cast<int>(DXGI_FORMAT_R32_UINT),
		"disabling Constants retains variables and binds their writes to the newly published pool");
	vm.QueuePostAssign(L"$pick", query, {}, DX12ModGetReloadGenerationFast());
	vm.FlushPostAssignments();
	Require(vm.Evaluate(L"$pick") == static_cast<int>(DXGI_FORMAT_R32_UINT),
		"the retained globals accept posts from the new generation with Constants disabled");

	Bunny::CommandListAction action;
	action.kind = Bunny::CommandListActionKind::SetShaderConstant;
	action.key = L"x";
	action.value = query;
	const auto plan = BuildDx12InterpretedTextureActionsPlan({action}, true);
	float params[4] = {};
	vm.localIniParams = params;
	vm.localIniParamSlots = 1;
	size_t index = 0;
	Require(plan.ApplyComputeAction(vm, index, action) && params[0] == static_cast<int>(DXGI_FORMAT_R32_UINT),
		"prepared compute parameters read the current pool");
	std::ofstream(root) << "[Constants]\nglobal $guard=37\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"publish a configuration without pools");
	params[0] = 37;
	vm.Assign(L"$guard", query);
	Require(plan.ApplyComputeAction(vm, index, action) && params[0] == 37 && vm.Evaluate(L"$guard") == 37 &&
		gFileTexturePools.empty(), "removing a pool invalidates both ordinary and prepared assignments");

	const auto reloadEmpty = [&] {
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"reload a configuration with no file pools");
	};
	vm.QueuePostAssign(L"$guard", L"42");
	vm.FlushPostAssignments();
	Require(vm.Evaluate(L"$guard") == 42, "posts still commit without a file pool");
	vm.QueuePostAssign(L"$guard", L"43");
	vm.QueuePostAssign(L"x", L"44");
	reloadEmpty();
	vm.FlushPostAssignments();
	Require(vm.Evaluate(L"$guard") == 37 && params[0] == 37, "separate pool-free loads retire deferred writes");
	{
		DX12CommandListExecutor::CommandVmRunScope scope(&vm, true);
		vm.DeclareLocal(L"local $from_old", L"45");
		reloadEmpty();
		vm.QueuePostAssign(L"$guard", L"$from_old");
	}
	Require(vm.postAssignments.empty() && vm.Evaluate(L"$guard") == 37,
		"reload before the first post cannot export a pre local from the old invocation");

	vm.drawContext = &root;
	vm.drawHasOverride = [](void *path) {
		Require(DX12ModRuntimeLoad(static_cast<std::filesystem::path *>(path)->c_str(), nullptr, nullptr, nullptr,
			DX12ModLoadReason::UserReload), "reload while evaluating a post without any pool operand");
		return false;
	};
	const auto generation = DX12ModGetReloadGenerationFast();
	vm.QueuePostAssign(L"$guard", L"draw_has_override+46");
	vm.FlushPostAssignments();
	Require(DX12ModGetReloadGenerationFast() != generation && vm.Evaluate(L"$guard") == 37,
		"a reload after preflight rejects the old post at global commit");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

// Run in a fresh process because [Input] input is evaluated only once.
void TestEarlyConfig()
{
	using Window = migoto::tests::InputTestWindow;
	const auto dir = CreateAuditFixtureDirectory(L"early-options-", "create early settings fixture");
	const auto root = dir / L"main.ini";
	const auto saved = dir / L"user.ini";
	const std::string original = "[Constants]\n$unloaded=13\n";
	std::ofstream(saved, std::ios::binary) << original;
	auto bytes = [&] {
		std::ifstream file(saved, std::ios::binary);
		Require(file.good(), "read actual persistent settings");
		return std::string(std::istreambuf_iterator<char>(file), {});
	};
	std::ofstream(root) << "[Include]\nuser_config=user.ini\n[System]\n" << migoto::tests::earlySystemInput
		<< "[Hunting]\nnext_pixelshader=K\n" << migoto::tests::earlyRepeat
		<< "[Constants]\n" << migoto::tests::earlyDeclaration;
	const auto samples = GetExpressionRandomSampleCount();
	auto load = [&](DX12ModLoadReason reason) {
		bool warnings = false;
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, nullptr, reason) && warnings,
			"load configuration and diagnose invalid early settings");
		Require(GetExpressionRandomSampleCount() == samples, "early bindings reject Mod variables before random sampling");
	};
	load(DX12ModLoadReason::Initial);
	const auto input = DX12UiActions::PollKeyboard([](int vk) { return vk == 'K'; }, 1000, Window::Absent());
	Require(input && input->blocked == migoto::InputDisableScope::NONE && DX12UiActions::PendingActions ==
		static_cast<LONG64>(DX12UiActionBits::HuntNextPS), "startup input and foreground defaults allow the real Hunting action");
	InterlockedExchange64(&DX12UiActions::PendingActions, 0);
	load(DX12ModLoadReason::UserReload);
	Require(bytes() == original, "first reload with an invalid cleanup option preserves every saved byte");
	load(DX12ModLoadReason::UserReload);
	Require(bytes().find("$unloaded") == std::string::npos, "second identical reload applies the DX11 cleanup default");

	// A literal zero is authoritative over a duplicate root key. An included
	// global can override it. Exercise both against the same real settings file.
	std::ofstream(saved, std::ios::binary) << original;
	const auto include = dir / L"options.ini";
	std::ofstream(include) << "[System]\n";
	std::ofstream(root) << "[Include]\ninclude=options.ini\nuser_config=user.ini\n[System]\n"
		"clear_unknown_settings=0\nclear_unknown_settings=1\n[Constants]\n" << migoto::tests::earlyDeclaration;
	auto reload = [&] { return DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload); };
	Require(reload(), "load duplicate root cleanup settings");
	const auto preserved = bytes();
	Require(preserved.find("$unloaded") != std::string::npos && reload() && bytes() == preserved,
		"first root value preserves unknown settings across reloads");
	std::ofstream(include) << "[System]\nclear_unknown_settings=ON\n";
	Require(reload() && bytes().find("$unloaded") == std::string::npos,
		"included global enables cleanup of the previously confirmed settings");
	std::ofstream(saved, std::ios::binary) << original;
	Require(reload() && bytes() == original, "arm a new unknown-value snapshot");
	std::ofstream file(root);
	file << "[Include]\nuser_config=user.ini\n";
	const float last = migoto::tests::WriteEarlyReloadOptions(file);
	file.close();
	const auto before = GetExpressionRandomSampleCount();
	Bunny::IniDocument startup;
	Require(startup.LoadFromFile(root.c_str()), "read startup shader directory configuration");
	DX12SetShaderDumpDirectory(startup, root.c_str(), false);
	Require(GetExpressionRandomSampleCount() == before, "deferred full startup leaves expression reads to the rendering pass");
	Require(reload() && GetExpressionRandomSampleCount() == before + 11 &&
		gShaderFixIndex.cacheShaders && gShaderFixIndex.assembleSignatureComments && gShaderFixIndex.includeMode == 1 &&
		gShaderFixIndex.dxbc.showCustomData && gShaderFixIndex.dxbc.patchCbOffsets &&
		MigotoCommandVmUtils::State{}.Evaluate(L"$early_sample") == last && bytes().find("$unloaded") == std::string::npos,
		"reload samples cleanup before Constants and retains startup-only input");
	const auto allowShortcuts = MigotoCommandVmUtils::runtimeShortcuts.load();
	Require(allowShortcuts && allowShortcuts(), "both Rendering switches receive their own random sample");
	Window window;
	Require(window.Valid(), "create window to check the sampled foreground option");
	auto poll = [&](unsigned tick, migoto::InputWindowSource windowSource) {
		InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		DX12UiActions::PollKeyboard([](int key) { return key == VK_F23; }, tick, windowSource);
		return InterlockedExchange64(&DX12UiActions::PendingActions, 0);
	};
	const auto next = static_cast<LONG64>(DX12UiActionBits::HuntNextPS);
	Require(!poll(3000, Window::Absent()) && poll(3000, Window::Own()) == next &&
		!poll(3199, Window::Own()) && poll(3200, Window::Own()) == next,
		"foreground and Hunting repeat rate use their expected random samples");

	std::filesystem::remove(include);
	RemoveSettingsWithSsmtArtifacts(saved);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestIncludeGlobsAndGlobalSettings()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"f1-globs-globals-", "create F1 fixture directory");
	const auto mods = dir / L"Mods";
	const auto skippedDir = mods / L"skip_me_folder";
	const auto keptDir = mods / L"keep_folder";
	std::filesystem::create_directories(skippedDir);
	std::filesystem::create_directories(keptDir);

	std::ofstream(mods / L"active.ini") << "[Constants]\nglobal $active_loaded = 1\n";
	std::ofstream(mods / L"alpha_beta.ini") << "[Constants]\nglobal $middle_glob_loaded = 1\n";
	std::ofstream(mods / L"foo.disabled.ini") << "[Constants]\nglobal $suffix_glob_loaded = 1\n";
	std::ofstream(mods / L"mod7.ini") << "[Constants]\nglobal $qmark_glob_loaded = 1\n";
	std::ofstream(mods / L"mod12.ini") << "[Constants]\nglobal $mod12_loaded = 1\n";
	std::ofstream(skippedDir / L"nested.ini") << "[Constants]\nglobal $skipped_dir_loaded = 1\n";
	std::ofstream(keptDir / L"inside.ini") << "[Constants]\nglobal $kept_dir_loaded = 1\n";

	const auto nested = dir / L"Nested";
	std::filesystem::create_directories(nested / L"skip_me_folder");
	std::ofstream(dir / L"child.ini") << "[Include]\ninclude = branch.ini\n";
	std::ofstream(dir / L"branch.ini") << "[Include]\ninclude_recursive = Nested\n"
		"exclude_recursive = local.ini\ninclude = explicit.disabled.ini\n";
	std::ofstream(dir / L"explicit.disabled.ini") << "[Constants]\nglobal $explicit_loaded = 1\n";
	std::ofstream(nested / L"kept.ini") << "[Constants]\nglobal $kept = 1\n";
	std::ofstream(nested / L"mod7.ini") << "[Constants]\nglobal $filtered = 1\n";
	std::ofstream(nested / L"skip_me_folder" / L"inside.ini") << "[Constants]\nglobal $inside = 1\n";
	std::ofstream(nested / L"local.ini") << "[Constants]\nglobal $local_excluded = 1\n";
	std::ofstream(nested / L"disabled_test.ini") << "[Constants]\nglobal $disabled_file = 1\n";

	const auto root = dir / L"d3dx.ini";
	std::ofstream(root)
		<< "[Include]\n"
		<< "include_recursive = Mods\n"
		<< "include = child.ini\n"
		<< "exclude_recursive = alpha*beta.ini\n"
		<< "exclude_recursive = *.disabled.ini\n"
		<< "exclude_recursive = mod?.ini\n"
		<< "exclude_recursive = *skip_me*\n"
		<< "[System]\n"
		<< "settings_auto_save_interval = 15\n"
		<< "screen_width = 2560\n"
		<< "screen_height = 1440\n"
		<< "[Logging]\n"
		<< "show_warnings = 0\n"
		<< "unbuffered = 1\n"
		<< "[Hunting]\n"
		<< "hunting = 1\n"
		<< "verbose_overlay = 1\n"
		<< "monitor_performance_interval = 0.5\n"
		<< "tune_enable = 1\n"
		<< "tune_step = 0.25\n"
		<< "tune1_up = F18\n"
		<< "tune1_down = F19\n"
		<< "tune4_up = F20\n"
		<< "repeat_rate = 0\n"
		<< "[Constants]\n"
		<< "global $root_ok = 1\n";

	bool warnings = false;
	bool errors = false;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, &errors, DX12ModLoadReason::UserReload) && !errors && !warnings,
		"F1 config with PCRE2 globs and global settings loads cleanly");

	Vm::State vm;
	Require(vm.Evaluate(L"$root_ok") == 1.0f, "root loaded");
	Require(vm.Evaluate(L"$\\mods\\active.ini\\active_loaded") == 1.0f, "unmatched file loaded");
	Require(vm.Evaluate(L"$\\mods\\mod12.ini\\mod12_loaded") == 1.0f, "two-char suffix not excluded by single ?");
	Require(vm.Evaluate(L"$\\mods\\keep_folder\\inside.ini\\kept_dir_loaded") == 1.0f, "unmatched subdirectory loaded");
	Require(vm.Evaluate(L"$\\mods\\alpha_beta.ini\\middle_glob_loaded") == 0.0f, "middle wildcard glob excludes alpha_beta.ini");
	Require(vm.Evaluate(L"$\\mods\\foo.disabled.ini\\suffix_glob_loaded") == 0.0f, "suffix wildcard glob excludes *.disabled.ini");
	Require(vm.Evaluate(L"$\\mods\\mod7.ini\\qmark_glob_loaded") == 0.0f, "question-mark glob excludes mod7.ini");
	Require(vm.Evaluate(L"$\\mods\\skip_me_folder\\nested.ini\\skipped_dir_loaded") == 0.0f, "directory glob excludes *skip_me*");
	Require(vm.Evaluate(L"$\\nested\\kept.ini\\kept") == 1.0f &&
		vm.Evaluate(L"$\\explicit.disabled.ini\\explicit_loaded") == 1.0f,
		"nested recursive scans load unmatched files and explicit includes bypass root globs");
	Require(vm.Evaluate(L"$\\nested\\mod7.ini\\filtered") == 0.0f &&
		vm.Evaluate(L"$\\nested\\skip_me_folder\\inside.ini\\inside") == 0.0f,
		"root file and directory globs apply across include generations");
	Require(vm.Evaluate(L"$\\nested\\local.ini\\local_excluded") == 0.0f &&
		vm.Evaluate(L"$\\nested\\disabled_test.ini\\disabled_file") == 0.0f,
		"nested scans retain local exclusions and the disabled prefix");

	// Verify [System] settings_auto_save_interval & screen_width/height fallback.
	Require(DX12UserConfigSave::AutoSaveIntervalSeconds == 15, "settings_auto_save_interval applied");
	Require(DX12VmFrameVariablesUtils::FallbackScreenWidth() == 2560 &&
		DX12VmFrameVariablesUtils::FallbackScreenHeight() == 1440, "screen_width/height applied");
	DX12VmFrameVariablesUtils::FrameSnapshot tinyFrame;
	tinyFrame.windowWidth = 320.0;
	tinyFrame.windowHeight = 240.0;
	Require(DX12VmFrameVariablesUtils::ResolveWindowWidth(tinyFrame) == 2560.0 &&
		DX12VmFrameVariablesUtils::ResolveWindowHeight(tinyFrame) == 1440.0,
		"configured screen_width/height used when window/res/rt are below minimum");

	// Verify [Logging] show_warnings and unbuffered.
	Require(!DX12OverlayStatusState::ShowWarningsEnabled(), "show_warnings=0 disables warning overlay");
	Require(DX12DiagLog::IsUnbuffered(), "unbuffered=1 enables unbuffered log flag");
	DX12OverlayStatusState::SetStatus(L"F1 baseline status");
	DX12OverlayStatusState::SetWarning(L"F1 suppressed warning");
	wchar_t overlayStatus[128] = {};
	COLORREF overlayColor = 0;
	Require(DX12OverlayStatusState::GetTransientStatus(overlayStatus, ARRAYSIZE(overlayStatus), &overlayColor) &&
		wcscmp(overlayStatus, L"F1 baseline status") == 0,
		"SetWarning suppressed while show_warnings=0");

	// Verify [Hunting] monitor_performance_interval, verbose_overlay, tune_enable/step/hotkeys.
	Require(DX12ProfilingHud::ConfiguredRefreshIntervalUs() == 500000, "monitor_performance_interval=0.5 applied");
	Require(DX12HuntVerboseOverlay() && DX12HuntTuneEnabled(), "verbose_overlay and tune_enable applied");
	const float tune1Before = DX12HuntGetTuneValue(0);
	const float tune4Before = DX12HuntGetTuneValue(3);
	InterlockedExchange64(&DX12UiActions::PendingActions, 0);
	DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F18 || vk == VK_F20; }, 5000);
	Require(DX12UiActions::Consume(), "tune1_up and tune4_up dispatched");
	Require(std::fabs(DX12HuntGetTuneValue(0) - (tune1Before + 0.25f)) < 1e-5f &&
		std::fabs(DX12HuntGetTuneValue(3) - (tune4Before + 0.25f)) < 1e-5f,
		"tune_up advances values by tune_step");
	DX12UiActions::PollKeyboard([](int) { return false; }, 5100);
	DX12UiActions::PollKeyboard([](int vk) { return vk == VK_F19; }, 5200);
	Require(DX12UiActions::Consume() && std::fabs(DX12HuntGetTuneValue(0) - tune1Before) < 1e-5f,
		"tune_down decreases value by tune_step");
	wchar_t huntText[512] = {};
	DX12HuntComposeOverlayText(huntText, ARRAYSIZE(huntText));
	Require(wcsstr(huntText, L"Mode: skip") != nullptr && wcsstr(huntText, L"Tune:[") != nullptr,
		"verbose_overlay appends mode and tune values");

	// Verify boundary & negative/clamped cases on reload.
	std::ofstream(root)
		<< "[Include]\n"
		<< "include = child.ini\n"
		<< "exclude_recursive = kept.ini\n"
		<< "[System]\n"
		<< "settings_auto_save_interval = -5\n"
		<< "screen_width = 100\n"
		<< "screen_height = 99999\n"
		<< "[Logging]\n"
		<< "show_warnings = 1\n"
		<< "unbuffered = 0\n"
		<< "[Hunting]\n"
		<< "hunting = 2\n"
		<< "monitor_performance_interval = 0.01\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, &errors, DX12ModLoadReason::UserReload) && !errors && !warnings,
		"reload boundary F1 settings");
	Vm::State reloaded;
	Require(reloaded.Evaluate(L"$\\nested\\mod7.ini\\filtered") == 1.0f &&
		reloaded.Evaluate(L"$\\nested\\skip_me_folder\\inside.ini\\inside") == 1.0f &&
		reloaded.Evaluate(L"$\\nested\\kept.ini\\kept") == 0.0f &&
		reloaded.Evaluate(L"$\\nested\\local.ini\\local_excluded") == 0.0f,
		"reload replaces inherited globs while preserving nested file exclusions");
	Require(DX12UserConfigSave::AutoSaveIntervalSeconds == -5, "negative autosave interval preserved to disable periodic save");
	Require(DX12VmFrameVariablesUtils::FallbackScreenWidth() == 1920 &&
		DX12VmFrameVariablesUtils::FallbackScreenHeight() == 1080,
		"out-of-range screen_width/height clamped to DX11 1920x1080 defaults");
	Require(DX12OverlayStatusState::ShowWarningsEnabled() && !DX12DiagLog::IsUnbuffered(),
		"show_warnings and unbuffered reset on reload");
	Require(DX12ProfilingHud::ConfiguredRefreshIntervalUs() == 100000,
		"monitor_performance_interval clamped to 0.1s floor");

	// Verify startup config_initialization_delay scheduling helper.
	DX12ModScheduleInitialLoad(root.c_str(), 0, true);
	Require(gDeferredInitialModLoadDelayMs == 0 && gDeferredInitialModLoadMinPresent == 0,
		"config_initialization_delay=0 removes 2s startup wait");
	DX12ModScheduleInitialLoad(root.c_str(), 5, true);
	Require(gDeferredInitialModLoadDelayMs == 5000, "config_initialization_delay=5 sets 5000ms delay");
	DX12ModScheduleInitialLoad(L"");

	// Restore default clean state for subsequent tests in the same process.
	std::ofstream(root) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"restore default state after F1 test");
	std::filesystem::remove_all(dir);
}

void TestCommandListProxies()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"cmd-proxies-", "create command list proxy fixture");
	const auto root = dir / L"d3dx.ini";
	const auto lib = dir / L"lib.ini";
	const auto foreign = dir / L"foreign.ini";

	// 1. Cross-namespace non-empty protection & syntax validation.
	std::ofstream(lib) <<
		"[CommandListFilled]\n"
		"x = 1\n"
		"[CommandListPostOnly]\n"
		"post x = 3\n"
		"[CommandListEmpty]\n"
		"[CommandListSameNsTest]\n"
		"CommandListFilled = ref CommandListGlobalSource\n";
	std::ofstream(foreign) <<
		"[CommandListRejectFilled]\n"
		"CommandList\\lib.ini\\Filled = ref CommandListGlobalSource\n"
		"[CommandListRejectPostOnly]\n"
		"CommandList\\lib.ini\\PostOnly = ref CommandListGlobalSource\n"
		"[CommandListAllowNull]\n"
		"CommandList\\lib.ini\\Filled = null\n"
		"[CommandListAllowEmpty]\n"
		"CommandList\\lib.ini\\Empty = ref CommandListGlobalSource\n"
		"[CommandListAllowGlobal]\n"
		"CommandListGlobalSource = ref CommandList\\lib.ini\\Filled\n";
	std::ofstream(root) <<
		"[Include]\n"
		"include = lib.ini\n"
		"include = foreign.ini\n"
		"[Constants]\n"
		"global $trace = 0\n"
		"global $post_seen = 0\n"
		"global $present_val = 0\n"
		"global $key_val = 0\n"
		"global $draw_pre = 0\n"
		"global $draw_post = 0\n"
		"global $draw_after_abort = 0\n"
		"global $cs_pre = 0\n"
		"global $cs_post = 0\n"
		// Initial bind + immediate invocation during [Constants]
		"CommandListHook = ref CommandListImplA\n"
		"run = CommandListHook\n"
		// Flattening chain: Chain captures ImplA directly
		"CommandListChain = reference CommandListHook\n"
		"[CommandListGlobalSource]\n"
		"x = 2\n"
		"[CommandListGlobalRejectForeign]\n"
		"CommandList\\lib.ini\\Filled = ref CommandListGlobalSource\n"
		"[CommandListInvalidSyntax]\n"
		"CommandListHook = nulljunk\n"
		"CommandListHook = copy CommandListImplA\n"
		"CommandListHook = ref\n"
		"CommandListHook = ResourceMissing\n"
		"CommandListHook = ref CommandListMissing\n"
		"CommandListHook = ref CommandListImplA garbage\n"
		"[CommandListHook]\n"
		"$trace = $trace * 10 + 1\n"
		"$key_val = 10\n"
		"$present_val = 100\n"
		"[CommandListEmptyHook]\n"
		"[CommandListChain]\n"
		"$trace = $trace * 10 + 9\n"
		"[CommandListImplA]\n"
		"$trace = $trace * 10 + 2\n"
		"$key_val = 20\n"
		"$present_val = 200\n"
		"local $loc = 42\n"
		"post $post_seen = $loc\n"
		"$cs_pre = 11\n"
		"post $cs_post = $loc + 1\n"
		"$draw_pre = 7\n"
		"post $draw_post = $loc\n"
		"[CommandListImplB]\n"
		"$trace = $trace * 10 + 3\n"
		"$key_val = 30\n"
		"$present_val = 300\n"
		"$cs_pre = 22\n"
		"post $cs_post = 88\n"
		"$draw_pre = 9\n"
		"post $draw_post = 99\n"
		"handling = skip\n"
		"handling = abort\n"
		"[CommandListRebindToB]\n"
		"CommandListHook = ref CommandListImplB\n"
		"[CommandListClearHook]\n"
		"CommandListHook = null\n"
		"[CommandListBindEmptyToA]\n"
		"CommandListEmptyHook = ref CommandListImplA\n"
		"[CommandListBindEmptyToB]\n"
		"CommandListEmptyHook = ref CommandListImplB\n"
		"[CommandListTryCycleAtoChain]\n"
		"CommandListImplA = ref CommandListChain\n"
		"[CommandListClearChain]\n"
		"CommandListChain = null\n"
		"[KeyInvokeHook]\n"
		"key = F13\n"
		"run = CommandListHook\n"
		"[KeyRebindB]\n"
		"key = F14\n"
		"run = CommandListRebindToB\n"
		"[KeyClearHook]\n"
		"key = F15\n"
		"run = CommandListClearHook\n"
		"[KeyInvokeChain]\n"
		"key = F16\n"
		"run = CommandListChain\n"
		"[KeyTryCycle]\n"
		"key = F17\n"
		"run = CommandListTryCycleAtoChain\n"
		"[KeyClearChain]\n"
		"key = F18\n"
		"run = CommandListClearChain\n"
		"[Present]\n"
		"run = CommandListHook\n"
		"[ShaderOverrideDrawProxy]\n"
		"hash = 0000000011223344\n"
		"run = CommandListEmptyHook\n"
		"$draw_after_abort = 5\n"
		"[ShaderOverrideCsProxy]\n"
		"hash = 0000000055667788\n"
		"run = CommandListEmptyHook\n";

	Bunny::MigotoIniLoadResult loaded;
	Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &loaded), "load proxy test INI");
	Bunny::CommandListMap parsedLists;
	Bunny::MigotoCommandListParser::ParseSections(loaded.document, &parsedLists);
	const auto countProxyActions = [&](const std::wstring &sectionName) {
		const auto it = parsedLists.find(sectionName);
		if (it == parsedLists.end())
			return size_t(0);
		return static_cast<size_t>(std::ranges::count(it->second.actions,
			Bunny::CommandListActionKind::SetCommandListProxy, &Bunny::CommandListAction::kind));
	};
	Require(countProxyActions(L"CommandList\\foreign.ini\\RejectFilled") == 0,
		"foreign namespace cannot override non-empty pre command list");
	Require(countProxyActions(L"CommandList\\foreign.ini\\RejectPostOnly") == 0,
		"foreign namespace cannot override non-empty post-only command list");
	Require(countProxyActions(L"CommandListGlobalRejectForeign") == 0,
		"global caller cannot override foreign non-empty namespaced command list");
	Require(countProxyActions(L"CommandList\\lib.ini\\SameNsTest") == 1,
		"same namespace can override its own non-empty command list");
	Require(countProxyActions(L"CommandList\\foreign.ini\\AllowNull") == 1,
		"foreign namespace can reset non-empty command list to null");
	Require(countProxyActions(L"CommandList\\foreign.ini\\AllowEmpty") == 1,
		"foreign namespace can populate empty namespaced command list");
	Require(countProxyActions(L"CommandList\\foreign.ini\\AllowGlobal") == 1,
		"foreign namespace can override non-empty global command list");
	Require(countProxyActions(L"CommandListInvalidSyntax") == 0,
		"invalid proxy syntax forms are all rejected");

	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load runtime with command list proxies");
	Vm::State vm;
	// [Constants] ran CommandListHook -> ImplA (appended digit 2 in pre; post has local restore + $post_seen)
	Require(vm.Evaluate(L"$trace") == 2 && vm.Evaluate(L"$post_seen") == 42,
		"Constants proxy assignment immediately redirects run and preserves pre->post locals");

	// Key execution resolves live proxy (currently ImplA)
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListHook", false);
	Require(vm.Evaluate(L"$key_val") == 20, "Key run forwards through active proxy to ImplA");

	// Present execution resolves live proxy (currently ImplA)
	DX12PresentCall presentCall;
	DX12ModRunPresentPhase(nullptr, presentCall, false);
	DX12ModRunPresentPhase(nullptr, presentCall, true);
	Require(vm.Evaluate(L"$present_val") == 200 && vm.Evaluate(L"$post_seen") == 42,
		"Present forwards through active proxy to ImplA");

	// Rebind Hook -> ImplB via Key command list
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListRebindToB", false);
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListHook", false);
	Require(vm.Evaluate(L"$key_val") == 30, "Key rebind redirects Hook to ImplB");
	DX12ModRunPresentPhase(nullptr, presentCall, false);
	Require(vm.Evaluate(L"$present_val") == 300, "Present immediately observes live rebind to ImplB");

	// Clear Hook = null restores Hook's own body while Chain keeps flattened root (ImplA)
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListClearHook", false);
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListHook", false);
	Require(vm.Evaluate(L"$key_val") == 10, "null proxy reset restores original CommandListHook body");
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListChain", false);
	Require(vm.Evaluate(L"$key_val") == 20, "flattened Chain keeps captured ImplA root after Hook cleared");

	// Cycle rejection: ImplA = ref Chain (where Chain -> ImplA) must be rejected cleanly
	Require(!Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListImplA", L"CommandListImplA"),
		"direct self-cycle rejected");
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListTryCycleAtoChain", false);
	Require(Bunny::DX12CommandListProxyStore::Instance().ResolveLower(L"CommandListImplA") == L"commandlistimpla",
		"indirect cycle ImplA -> Chain -> ImplA rejected");
	// Clearing Chain breaks the cycle, allowing ImplA -> Chain to succeed on retry
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListClearChain", false);
	DX12CommandListExecutor::RunKeyCommandPhase(L"CommandListTryCycleAtoChain", false);
	Require(Bunny::DX12CommandListProxyStore::Instance().ResolveLower(L"CommandListImplA") == L"commandlistchain",
		"proxy retries and succeeds once cycle is removed");
	Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListImplA", L"null");

	// Compute Dispatch shader override calling initially-empty CommandListEmptyHook
	Vm::SetGlobal(L"$cs_pre", 0.0);
	Vm::SetGlobal(L"$cs_post", 0.0);
	Vm::SetGlobal(L"$draw_pre", 0.0);
	Vm::SetGlobal(L"$draw_post", 0.0);
	DX12PsoShaderInfo csShader{};
	csShader.hasCS = true;
	csShader.cs = 0x55667788ull;
	csShader.csModel = "cs_5_0";
	bool csSkip = false;
	auto csPlan = DX12ModCompileDispatchCommands(nullptr, csShader, csSkip);
	Require(csPlan && !csSkip, "compile dispatch plan calling proxy destination");
	// Initially unproxied -> empty body runs without changing $cs_pre/$cs_post
	unsigned csCalls = 0;
	DX12RunDispatchCommands(*csPlan, nullptr, 0, 1, 1, 1, nullptr, [&](const DX12BoundDispatch *) { ++csCalls; });
	Require(csCalls == 1 && vm.Evaluate(L"$cs_pre") == 0 && vm.Evaluate(L"$cs_post") == 0,
		"unproxied empty hook in dispatch runs native call without side effects");
	// Bind EmptyHook -> ImplA and run dispatch: pre + post + local handoff must execute!
	Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListEmptyHook", L"CommandListImplA");
	DX12RunDispatchCommands(*csPlan, nullptr, 0, 1, 1, 1, nullptr, [&](const DX12BoundDispatch *) { ++csCalls; });
	Require(csCalls == 2 && vm.Evaluate(L"$cs_pre") == 11 && vm.Evaluate(L"$cs_post") == 43,
		"proxied empty hook in dispatch executes ImplA pre/post and preserves locals");
	// Rebind EmptyHook -> ImplB (has handling=skip & handling=abort): native dispatch skipped!
	Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListEmptyHook", L"CommandListImplB");
	DX12RunDispatchCommands(*csPlan, nullptr, 0, 1, 1, 1, nullptr, [&](const DX12BoundDispatch *) { ++csCalls; });
	Require(csCalls == 2 && vm.Evaluate(L"$cs_pre") == 22 && vm.Evaluate(L"$cs_post") == 88,
		"proxied empty hook rebound to ImplB skips native dispatch and runs post");

	// Graphics ShaderOverride calling initially-empty CommandListEmptyHook via DynamicShaderDrawProgram
	Require(gDynamicShaderDrawProgram != nullptr &&
		gDynamicShaderDrawProgram->dynamicRoots.contains(L"shaderoverridedrawproxy"),
		"graphics shader override reaching proxy destination uses phased dynamic draw program");
	{
		Bunny::DynamicShaderDrawMatch drawMatch;
		drawMatch.program = gDynamicShaderDrawProgram;
		drawMatch.generation = DX12ModGetReloadGenerationFast();
		drawMatch.roots.push_back({ L"shaderoverridedrawproxy", 1u });
		drawMatch.hasPost = true;
		// Populate postLocals for ImplA (mirrors BuildGraphicsOverrideMatchLocked)
		const auto implAIt = gDynamicShaderDrawProgram->lists.find(L"commandlistimpla");
		Require(implAIt != gDynamicShaderDrawProgram->lists.end(), "ImplA compiled into dynamic draw program");
		drawMatch.postLocals.push_back({ &implAIt->second });

		Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListEmptyHook", L"CommandListImplA");
		DX12IaHashState emptyIa = EmptyIaHashState();
		DX12ModIaReplacement rep;
		DX12CommandListExecutor exec(nullptr, nullptr, emptyIa, {}, &rep);
		exec.RunDynamicDrawPhase(drawMatch, false);
		Require(!rep.skip && vm.Evaluate(L"$draw_pre") == 7 && vm.Evaluate(L"$draw_after_abort") == 5,
			"graphics draw pre phase executes proxied ImplA and continues caller");
		Require(rep.dynamicDrawPost && rep.dynamicDrawPost->hasPost, "graphics draw saves post locals across phases");
		DX12CommandListExecutor postExec(nullptr, nullptr, emptyIa, {}, &rep);
		postExec.RunDynamicDrawPhase(*rep.dynamicDrawPost, true);
		Require(vm.Evaluate(L"$draw_post") == 42,
			"graphics draw post phase restores ImplA pre local via dynamic proxy");

		// Rebind to ImplB (skip + abort): stops caller before $draw_after_abort!
		Vm::SetGlobal(L"$draw_after_abort", 0.0);
		Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListEmptyHook", L"CommandListImplB");
		DX12ModIaReplacement repB;
		DX12CommandListExecutor execB(nullptr, nullptr, emptyIa, {}, &repB);
		execB.RunDynamicDrawPhase(drawMatch, false);
		Require(repB.skip && vm.Evaluate(L"$draw_pre") == 9 && vm.Evaluate(L"$draw_after_abort") == 0,
			"graphics draw proxied to ImplB applies skip and propagates handling=abort");
	}

	// Flat executor (RunCommandListLinks) also respects live proxies and marks dynamic state
	{
		Bunny::DX12CommandListProxyStore::Instance().Set(L"CommandListEmptyHook", L"CommandListImplB");
		DX12IaHashState emptyIa = EmptyIaHashState();
		DX12ModIaReplacement rep;
		DX12CommandListExecutor exec(nullptr, nullptr, emptyIa, {}, &rep);
		exec.RunCommandListLinks(Bunny::CommandListLinks{ {}, { L"CommandListEmptyHook" }, {} }, false);
		Require(rep.skip && exec.observedDynamicCommandState,
			"flat executor resolves live proxy and disables static PSO template caching");
	}

	// Reload clears runtime proxies and re-applies [Constants] cleanly
	std::ofstream(root) << "[Constants]\nglobal $after_reload = 1\n[CommandListHook]\n[CommandListImplA]\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"reload clears runtime command list proxies");
	Require(!Bunny::DX12CommandListProxyStore::Instance().HasAny(),
		"proxy store is empty after reload without Constants proxies");

	std::filesystem::remove_all(dir);
	puts("PASS DX12 command list proxies");
}

void TestConfiguredInputScopes()
{
	using Vm = MigotoCommandVmUtils;
	using Keys = Bunny::MigotoKeyBindingUtils;
	const auto dir = CreateAuditFixtureDirectory(L"scope-", "create exclusive scope directory");
	std::filesystem::create_directory(dir / "Mods");
	std::filesystem::create_directory(dir / "More");
	for (const auto &file : migoto::tests::scopeFiles)
		std::ofstream(dir / file.path) << file.body;
	const auto root = dir / L"main.ini";
	bool started = false;
	auto load = [&](const char *initial, const char *mode) {
		std::ofstream(root) << migoto::tests::ScopeConfig("", initial, mode)
			<< "[Hunting]\nanalyse_frame=F23\n";
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr,
			started ? DX12ModLoadReason::UserReload : DX12ModLoadReason::Initial), "load real input scope settings and includes");
		started = true;
	};
	load("off", "mods"); // First configuration published in this process.
	Bunny::MigotoIniLoadResult sources;
	Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &sources) &&
		std::any_of(sources.warnings.begin(), sources.warnings.end(), [](const std::wstring &message) {
			return message.find(L"duplicate [Key\\DirectAlias\\Direct]") != std::wstring::npos;
		}), "duplicate namespaced Key is diagnosed at its source");
	Vm::State vm;
	LONG64 actions = 0;
	auto frame = [&](std::string_view keys, bool hunt = false) {
		auto read = [&](int vk) {
			return vk == VK_F23 ? hunt : vk >= 'A' && vk <= 'Z' && keys.find(static_cast<char>(vk)) != keys.npos;
		};
		const auto sample = DX12UiActions::PollKeyboard(read, GetTickCount64());
		Require(sample.has_value(), "foreground check is disabled for scope fixture");
		actions = InterlockedExchange64(&DX12UiActions::PendingActions, 0);
		Keys::ProcessBindings(gKeyBindings, gKeyFrame, read, sample->controllers,
			[](const std::wstring &command, bool post) { DX12CommandListExecutor::RunKeyCommandPhase(command, post); },
			GetTickCount64, sample->blocked);
	};
	migoto::tests::CheckScopeFrames(frame, load, [&](int rootValue, int direct, int held, int cycle, int child, int deep, const char *why) {
		Require(vm.Evaluate(L"$root_value") == rootValue && vm.Evaluate(L"$direct_value") == direct &&
			vm.Evaluate(L"$held_value") == held && vm.Evaluate(L"$cycle_value") == cycle &&
			vm.Evaluate(L"$child_value") == child && vm.Evaluate(L"$deep_value") == deep, why);
	});

	load("off", "all");
	frame("T", true);
	Require(actions == static_cast<LONG64>(DX12UiActionBits::InputToggled), "same-frame all-mode disable gates Hunting before polling");
	const auto settings = dir / L"d3dx_user.ini";
	HANDLE guard = CreateFileW(settings.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(guard != INVALID_HANDLE_VALUE, "lock settings during input policy replacement");
	std::ofstream(root) << migoto::tests::ScopeConfig("", "on", "mods");
	const bool reloaded = DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	CloseHandle(guard);
	std::filesystem::remove(settings);
	Require(!reloaded, "abort reload on locked settings");
	frame("R", true);
	Require(!actions && vm.Evaluate(L"$root_value") == 0, "failed reload keeps all mode and its blocked tool keys");
	frame("T", true);
	Require(actions == (static_cast<LONG64>(DX12UiActionBits::InputToggled) | static_cast<LONG64>(DX12UiActionBits::FrameAnalysis)),
		"toggle re-enables a held Hunting binding in the same frame");
	// Reload while the toggle remains held. DX11 registers a fresh toggle listener.
	load("on", "invalid");
	frame("THR");
	Require(vm.Evaluate(L"$root_value") == 1 && vm.Evaluate(L"$held_value") == 3 &&
		actions == static_cast<LONG64>(DX12UiActionBits::InputToggled), "invalid mode defaults to mods and reload resets the toggle edge");
	frame("");
	frame("T");
	frame("");
	bool warnings = true;
	std::ofstream(root) << "[Input]\ninput=bad\ntoggle_input=T\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings) && !warnings, "reload skips evaluation of startup-only input");
	std::ofstream(root) << "[Input]\ninput=bad\ntoggle_input=no_such_key\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings) && warnings, "malformed toggle diagnosed");
	frame("T");
	Require(!actions, "removing a toggle cannot leave its old binding active");
	std::ofstream(root) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(root.c_str()), "restore default input configuration");
	for (const auto &file : migoto::tests::scopeFiles)
		std::filesystem::remove(dir / file.path);
	std::filesystem::remove(dir / "Mods");
	std::filesystem::remove(dir / "More");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestControllerInputs()
{
	migoto::test::CheckXInputButtons([](const std::wstring &name, const migoto::XInputSnapshot &pads) {
		migoto::InputCombination combination;
		Require(combination.Parse(name), "parse controller chord");
		return combination.Active([](int) { return false; }, pads);
	}, Require);
	migoto::InputCombination combo;
	for (const wchar_t *invalid : {L"CTRL XB5_A", L"XB_BAD F1", L"XB_RIGHT_TRIGGE",
		L"XB_RIGHT_TRIGGER>foo", L"ctrl XB_RIGHT_TRIGGER>42junk", L"XB_LEFT_TRIGGER>",
		L"XB2_LEFT_TRIGGER>999999999999999999999999"}) {
		Require(!combo.Parse(invalid) && combo.Empty(), "invalid port, button or threshold disables whole chord");
	}
	Require(!combo.Parse(L"no_XB1_B", true) && combo.Empty(), "reset requires a positive keyboard or pad button");
	Require(combo.Parse(L"ctrl XB2_LEFT_TRIGGER > 128 no_XB3_B") && combo.Ports() == 6, "mixed devices and threshold");
	migoto::XInputSnapshot pads;
	pads.slots[1].connected = true;
	pads.slots[1].state.Gamepad.bLeftTrigger = 129;
	auto ctrl = [](int vk) { return vk == VK_CONTROL; };
	Require(!combo.Active(ctrl, pads), "absent inverted port does not qualify");
	pads.slots[2].connected = true;
	Require(combo.Active(ctrl, pads) && !combo.Active([](int) { return false; }, pads), "all mixed chord inputs required");
	pads.slots[2].state.Gamepad.wButtons = XINPUT_GAMEPAD_B;
	Require(!combo.Active(ctrl, pads), "inverted controller cancels mixed chord");

	using Source = RecordedControllers;
	Source::hardware = {};
	Source::reads = {};
	migoto::XInputPoller poller;
	for (unsigned second = 4; second < 8; ++second) {
		poller.Update(second, 15, Source::Read);
		poller.Update(second, 15, Source::Read);
	}
	Require(Source::reads == std::array<unsigned,4>{1,1,1,1}, "disconnected ports staggered over four seconds");
	Source::hardware.slots[1].connected = true;
	poller.Update(9, 2, Source::Read);
	poller.Update(9, 2, Source::Read);
	Require(poller.snapshot.slots[1].connected && Source::reads[1] == 3, "connected port sampled each frame");
	Source::hardware.slots[1].connected = false;
	poller.Update(9, 2, Source::Read);
	poller.Update(9, 2, Source::Read);
	Require(!poller.snapshot.slots[1].connected && Source::reads[1] == 4, "disconnect detected then probes throttled");
	Source::reads = {};
	poller.Update(10, 0, Source::Read, true);
	Require(Source::reads == std::array<unsigned,4>{}, "keyboard-only configuration makes no controller calls");
}

void TestSharedModTriggers()
{
	using Keys = Bunny::MigotoKeyBindingUtils;
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[KeyCycle]\nkey=Z\nkey=XB2_A\nkey=XB6_Y Q\nback=XB2_B\nback=VK_ESC\ntype=cycle\n"
		L"$mode=0,1,2\nrun=CommandListZero,CommandListOne,CommandListTwo\n[KeyHeld]\nkey=CTRL H\nkey=XB2_LEFT_TRIGGER > 128\ntype=hold\n$held=9\n"
		L"[KeyToggle]\nkey=T\nkey=XB_Y\ntype=toggle\n$value=10\n"
		L"[KeyMod]\nkey=no_modifiers VK_F1\ntype=activate\n$plain=1\n"
		L"[KeyTrace]\nkey=XB2_X\ncondition=random(1)>=0\n$traced=1\n"
		L"[CommandListZero]\n[CommandListOne]\n[CommandListTwo]\n"), "parse multi-trigger Mod");
	std::vector<Keys::Binding> bindings;
	std::vector<std::wstring> warnings;
	Keys::ParseSections(ini, &bindings, &warnings);
	Require(warnings.size() == 1 && bindings.size() == 5, "bad alternate leaves other triggers usable");
	Vm::State vm;
	vm.Assign(L"$mode", L"0");
	vm.Assign(L"$held", L"4");
	vm.Assign(L"$value", L"3");
	migoto::XInputSnapshot pads;
	pads.slots[1].connected = true;
	auto &pad = pads.slots[1].state.Gamepad;
	Keys::FrameState keyState;
	std::vector<std::wstring> actions;
	auto frame = [&](std::initializer_list<int> keys) {
		std::array<bool,256> sampled{};
		actions.clear();
		Keys::ProcessBindings(bindings, keyState, [&](int vk) {
			Require(!sampled.at(vk), "multiple Mod triggers share the same keyboard poll");
			sampled[vk] = true;
			return std::find(keys.begin(), keys.end(), vk) != keys.end();
		}, pads, [&](const std::wstring &name, bool post) { if (!post) actions.push_back(name); });
	};
	frame({'Z'});
	Require(vm.Evaluate(L"$mode") == 1, "keyboard advances shared cycle");
	pad.wButtons = XINPUT_GAMEPAD_A;
	frame({'Z'});
	frame({'Z'});
	Require(vm.Evaluate(L"$mode") == 2, "a second held device has its own edge on the same cycle");
	pad.wButtons = XINPUT_GAMEPAD_B;
	frame({VK_ESCAPE});
	Require(vm.Evaluate(L"$mode") == 0, "both reverse triggers step the same cycle");
	pad.wButtons = 0;
	frame({});
	pad.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B;
	frame({});
	Require(actions.size() == 2 && !_wcsicmp(actions.front().c_str(), L"CommandListTwo") &&
		!_wcsicmp(actions.back().c_str(), L"CommandListZero"), "cycle-back dispatch precedes forward bindings");
	pad.wButtons = 0;
	frame({VK_LCONTROL, 'H'});
	pad.bLeftTrigger = 129;
	frame({VK_LCONTROL, 'H'});
	Require(vm.Evaluate(L"$held") == 9, "overlapping hold keys activate the same override");
	frame({});
	Require(vm.Evaluate(L"$held") == 4, "release restores first saved value even with another trigger down");
	pad.bLeftTrigger = 0;
	frame({});
	frame({'T'});
	Require(vm.Evaluate(L"$value") == 10, "keyboard turns on shared toggle");
	pad.wButtons = XINPUT_GAMEPAD_Y;
	frame({});
	Require(vm.Evaluate(L"$value") == 3, "controller turns off same toggle");
	frame({VK_LWIN, VK_F1});
	Require(vm.Evaluate(L"$plain") == 0, "no_modifiers excludes Windows keys");
	frame({VK_F1});
	Require(vm.Evaluate(L"$plain") == 1, "unmodified legacy virtual key");
	const auto previousSink = Keys::g_keyPressSink;
	Keys::SetKeyPressSink([](const wchar_t *, const wchar_t *, int, const wchar_t *,
		const wchar_t *, int, const wchar_t *) {});
	const auto samples = GetExpressionRandomSampleCount();
	pad.wButtons = XINPUT_GAMEPAD_X;
	frame({});
	Keys::SetKeyPressSink(previousSink);
	Require(vm.Evaluate(L"$traced") == 1 && GetExpressionRandomSampleCount() == samples + 1,
		"tracing a controller edge does not evaluate its condition twice");
	Vm::ClearGlobals();
}

void TestKeyTransitionClock()
{
	using Keys = Bunny::MigotoKeyBindingUtils;
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument doc;
	Require(doc.Parse(L"[KeyCycle]\nkey=A\nback=B\ntype=cycle\n$v=10,20,30\ntransition=100,200,0\n"
		L"transition_type=linear,cosine,linear\n[KeyHold]\nkey=H\ntype=hold\n$v=50\ntransition=5*20\n"
		L"release_transition=200\nrelease_transition_type=cosine\n"
		L"[KeyInvalid]\nkey=I\n$v=11\ntransition_type=bad\ntransition=missing\n"), "parse transition settings");
	Vm::ClearGlobals();
	Vm::State vm;
	vm.Assign(L"$v", L"0");
	std::vector<Keys::Binding> bindings;
	std::vector<std::wstring> warnings;
	Keys::ParseSections(doc, &bindings, &warnings);
	Require(warnings.size() == 2, "diagnose invalid duration and curve");
	Keys::FrameState state;
	auto frame = [&](ULONGLONG tick, int pressed) {
		Keys::ProcessBindings(bindings, state, [&](int vk) { return vk == pressed; }, {},
			[](const std::wstring &, bool) {}, [tick] { return tick; });
		return vm.Evaluate(L"$v");
	};
	Require(frame(100, 'A') == 0 && frame(125, 0) == 2.5, "linear transition publishes an intermediate float");
	Require(frame(90, 0) == 2.5 && state.ObserveTime(100) == 125,
		"an older deferred keyboard sample preserves the latest transition update");
	Require(frame(150, 'A') == 2.5 && state.pending.at(L"$v").target == 20,
		"smart cycle matches the target and retargets from the last published value");
	const double expected = 2.5 + (20.0 - 2.5) * (1.0 - std::cos(3.141592653589793 / 4)) / 2.0;
	Require(std::abs(frame(200, 0) - expected) < 1e-5 && frame(201, 'A') == 30 && state.pending.empty(),
		"per-step cosine curve and immediate completion");
	Require(frame(300, 'H') == 30 && frame(350, 'H') == 40 && frame(375, 0) == 40, "hold and timed release start from visible value");
	Require(frame(475, 0) == 35 && frame(500, 'H') == 35 && frame(600, 'H') == 50 &&
		frame(610, 0) == 50 && frame(810, 0) == 30 && state.saves.empty() && state.pending.empty(),
		"repress during release saves its destination and restores the original on final release");
	Require(frame(820, 'I') == 11 && state.pending.empty(), "invalid options fall back to immediate linear activation");
	Vm::ClearGlobals();
}

void TestKeyIniParamCycles()
{
	using Keys = Bunny::MigotoKeyBindingUtils;
	using Vm = MigotoCommandVmUtils;
	Bunny::IniDocument doc;
	Require(doc.Parse(L"[KeyTint]\nkey=A\nback=B\ntype=cycle\nx=10,20prefix,30\ny511=,4\nz0=bad,5,\n"
		L"w0=3.402823466e38,6,7\ntransition=100\ntransition_type=linear,cosine\n"
		L"[KeyToggle]\nkey=T\ntype=toggle\nX00=12\nx0=16\nx00=22\ny511=unknown\nx-1=9\n"),
		"parse component cycle and toggle");
	std::vector<Keys::Binding> bindings;
	std::vector<std::wstring> warnings;
	Keys::ParseSections(doc, &bindings, &warnings);
	Require(warnings.size() == 2, "report invalid cycle field and static component target");
	Vm::ClearGlobals();
	Vm::State vm;
	Keys::FrameState state;
	const auto frame = [&](ULONGLONG tick, int pressed) {
		Keys::ProcessBindings(bindings, state, [pressed](int key) { return key == pressed; }, {},
			[](const std::wstring &, bool) {}, [tick] { return tick; });
	};
	vm.AssignSymbol(L"y511", L"8");
	vm.AssignSymbol(L"z0", L"9");
	vm.AssignSymbol(L"w0", L"11");
	frame(100, 'A');
	frame(150, 0);
	Require(vm.Evaluate(L"x0") == 5 && vm.Evaluate(L"y511") == 8 && vm.Evaluate(L"z0") == 9 &&
		vm.Evaluate(L"w0") == 11, "linear fade leaves empty, invalid and FLT_MAX fields alone");
	frame(160, 'A');
	frame(185, 0);
	const double quarterCosine = (1.0 - std::cos(3.141592653589793 / 4.0)) / 2.0;
	Require(std::abs(vm.Evaluate(L"x0") - (5 + 15 * quarterCosine)) < 1e-5,
		"smart cycle matches the pending destination and retargets from the visible component");
	frame(260, 0);
	Require(vm.Evaluate(L"x0") == 20 && vm.Evaluate(L"y511") == 4 && vm.Evaluate(L"z0") == 5 &&
		vm.Evaluate(L"w0") == 6, "independent component columns reach their exact endpoints");
	frame(270, 'A');
	frame(370, 0);
	Require(vm.Evaluate(L"x0") == 30 && vm.Evaluate(L"y511") == 4 && vm.Evaluate(L"z0") == 5 &&
		vm.Evaluate(L"w0") == 7, "shorter component and duration columns repeat the last field");
	frame(380, 'B');
	frame(480, 0);
	Require(vm.Evaluate(L"x0") == 20, "reverse cycle returns to the preceding component target");
	frame(490, 'T');
	Require(vm.Evaluate(L"x0") == 12 && vm.Evaluate(L"y511") == 4 && state.saves.size() == 1,
		"the last alias selects its first setting and only the valid component acquires a toggle owner");
	frame(500, 0);
	frame(510, 'T');
	Require(vm.Evaluate(L"x0") == 20 && state.saves.empty() && state.pending.empty(),
		"toggling off releases the component's original value");
	Vm::ClearGlobals();
}

void TestHuntingKeyBindings()
{
	using Keys = DX12HuntingHotkeys;
	using A = DX12UiActionBits;
	auto &hotkeys = Keys::Instance();
	auto install = [&](const std::wstring &body, size_t expectedWarnings, int held = 0) {
		Bunny::IniDocument doc;
		Require(doc.Parse((L"[Hunting]\n" + body).c_str()), "parse Hunting settings");
		std::vector<std::wstring> warnings;
		auto bindings = Keys::Parse(doc, warnings);
		Require(warnings.size() == expectedWarnings, "invalid Hunting setting reported once");
		hotkeys.Install(std::move(bindings), [&](int vk) { return vk == held; });
	};
	auto poll = [&](ULONGLONG tick, std::initializer_list<int> keys) {
		std::array<bool, 256> sampled{};
		return hotkeys.Poll([&](int vk) {
			Require(!sampled.at(vk), "each physical key read at most once per Present poll");
			sampled[vk] = true;
			return std::find(keys.begin(), keys.end(), vk) != keys.end();
		}, tick);
	};
	auto mask = [](A action) { return static_cast<LONG64>(action); };
	install(L"", 0);
	Require(!poll(1000, {}), "release all previous bindings");
	Require(poll(1001, {VK_NUMPAD2}) == mask(A::HuntNextPS) && !poll(1100, {VK_NUMPAD2}) &&
		poll(1167, {VK_NUMPAD2}) == mask(A::HuntNextPS), "legacy navigation repeats at six per second");
	Require(!poll(1168, {}) && poll(1169, {VK_NUMPAD2}) == mask(A::HuntNextPS),
		"fresh presses stay immediate in legacy files");
	Require(poll(1170, {VK_NUMPAD2, VK_DECIMAL}) == mask(A::HuntNextCS) &&
		!poll(1171, {VK_NUMPAD2, VK_DECIMAL, VK_LWIN}), "Decimal selects CS and Win suppresses defaults");
	Require(poll(1200, {VK_F6, VK_F9, VK_F11, VK_F12}) ==
		(mask(A::ModsToggle) | mask(A::ShaderDump) | mask(A::ProfHudCycle) | mask(A::ProfHudFreeze)),
		"legacy diagnostic and master toggle keys");
	poll(1300, {});

	const std::wstring custom = L"next_pixelshader=R\nmark_pixelshader=R\nprevious_vertexshader=\n"
		L"next_vertexshader=bogus F9\nanalyse_frame=ctrl alt F2\nrepeat_rate=2 * 2\n";
	install(custom, 1, 'R');
	Require(!poll(2000, {'R'}) && !poll(4000, {'R'}) && !poll(4100, {}),
		"new held repeatable chord waits for a physical release");
	Require(!poll(4200, {VK_NUMPAD4, VK_NUMPAD5}) &&
		poll(4250, {VK_CONTROL, VK_MENU, VK_F2}) == mask(A::FrameAnalysis),
		"unbound and malformed navigation disabled, frame analysis accepts custom chord");
	Require(poll(4300, {'R'}) == (mask(A::HuntNextPS) | mask(A::HuntMarkPS)) &&
		!poll(4549, {'R'}) && poll(4550, {'R'}) == mask(A::HuntNextPS),
		"four repeats per second from static expression, mark only on first press");
	install(custom, 1);
	Require(!poll(4600, {'R'}) && poll(4800, {'R'}) == mask(A::HuntNextPS),
		"reload preserves held repeat deadline and mark edge");
	Require(!poll(5050, {}) && poll(5060, {'R'}) == mask(A::HuntMarkPS) &&
		poll(5300, {'R'}) == mask(A::HuntNextPS), "explicit rate throttles releases like DX11");
	install(L"next_pixelshader=P\nrepeat_rate=0\n", 0);
	Require(poll(6000, {'P'}) == mask(A::HuntNextPS) && !poll(8000, {'P'}) &&
		!poll(8001, {}) && poll(8002, {'P'}) == mask(A::HuntNextPS), "zero rate disables held repeats");
	install(L"next_pixelshader=Z\nrepeat_rate=$undeclared\n", 1);
	Require(poll(9000, {'Z'}) == mask(A::HuntNextPS) && !poll(9165, {'Z'}) &&
		poll(9166, {'Z'}) == mask(A::HuntNextPS), "invalid rate falls back to legacy cadence");
	install(L"next_pixelshader=Y\nrepeat_rate=99999999999999999999999\n", 0);
	Require(poll(10000, {'Y'}) == mask(A::HuntNextPS) && poll(10000, {'Y'}) == mask(A::HuntNextPS),
		"saturated literal gives a zero-millisecond interval, at most once per poll");
	install(L"next_pixelshader=Y\nrepeat_rate=nan\n", 0);
	Require(!poll(12000, {'Y'}), "static NaN becomes zero, a reload does not invent a press");
	poll(12001, {});

	// Assign each supported action a distinct key. This catches swapped
	// previous/next stages as well as ignored config names.
	constexpr std::pair<const wchar_t *, A> actions[] = {
		{L"previous_vertexbuffer", A::HuntPreviousVB}, {L"next_vertexbuffer", A::HuntNextVB},
		{L"mark_vertexbuffer", A::HuntMarkVB}, {L"previous_indexbuffer", A::HuntPreviousIB},
		{L"next_indexbuffer", A::HuntNextIB}, {L"mark_indexbuffer", A::HuntMarkIB},
		{L"previous_computeshader", A::HuntPreviousCS}, {L"next_computeshader", A::HuntNextCS},
		{L"mark_computeshader", A::HuntMarkCS}, {L"previous_pixelshader", A::HuntPreviousPS},
		{L"next_pixelshader", A::HuntNextPS}, {L"mark_pixelshader", A::HuntMarkPS},
		{L"previous_vertexshader", A::HuntPreviousVS}, {L"next_vertexshader", A::HuntNextVS},
		{L"mark_vertexshader", A::HuntMarkVS}, {L"toggle_hunting", A::HuntToggle},
		{L"done_hunting", A::HuntReset}, {L"analyse_frame", A::FrameAnalysis},
		{L"monitor_performance", A::ProfHudCycle}, {L"freeze_performance_monitor", A::ProfHudFreeze},
		{L"toggle_mods", A::ModsToggle},
	};
	std::wstring body = L"repeat_rate=0\n";
	for (size_t i = 0; i < std::size(actions); ++i) {
		body += actions[i].first;
		body += L'=';
		body += static_cast<wchar_t>(L'A' + i);
		body += L'\n';
	}
	install(body, 0);
	for (size_t i = 0; i < std::size(actions); ++i)
		Require(poll(13000, {'A' + static_cast<int>(i)}) == mask(actions[i].second),
			"configured Hunting name dispatches its own action");
	poll(13001, {});

	install(L"hunting=2\nmonitor_performance=ctrl no_shift no_alt F9\n", 0);
	Require(!poll(14000, {VK_F11}) && poll(14001, {VK_F9}) == mask(A::ShaderDump) &&
		!poll(14002, {}) && poll(14003, {VK_CONTROL, VK_F9}) == mask(A::ProfHudCycle),
		"configured Ctrl+F9 opens the HUD independently of the shader dump");
	Require(!poll(14004, {}) && poll(14005, {VK_NUMPAD0}) == mask(A::HuntToggle),
		"soft-disabled Hunting keeps its independent toggle");
	poll(14006, {});
}

void TestHuntingModes()
{
	using Vm = MigotoCommandVmUtils;
	using Action = DX12UiActionBits;
	const auto directory = CreateAuditFixtureDirectory(L"hunting-modes-", "create Hunting mode fixture");
	const auto root = directory / L"main.ini";
	auto configure = [&](const char *mode) {
		std::ofstream(root) << "[Hunting]\nhunting=" << mode << "\ntoggle_hunting=F16\n"
			"reload_config=F15\nmonitor_performance=F14\ntoggle_mods=F13\nrepeat_rate=random(7)\n[Constants]\nglobal $at_load = hunting\n";
	};
	auto poll = [](int key) {
		return DX12HuntingHotkeys::Instance().Poll([=](int vk) { return vk == key; }, GetTickCount64());
	};
	Vm::State vm;
	for (const auto &test : migoto::tests::huntingModes) {
		configure(test.setting);
		bool warnings = false, errors = false;
		const auto samples = GetExpressionRandomSampleCount();
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, &errors, DX12ModLoadReason::UserReload) &&
			!errors && warnings == (std::string_view(test.setting) == "bad_setting"), "load valid or malformed Hunting setting");
		Require(GetExpressionRandomSampleCount() == samples + static_cast<unsigned>(test.keys),
			"hard-disabled Hunting never evaluates its repeat rate");
		Require(vm.Evaluate(L"$at_load") == test.loaded && vm.Evaluate(L"HUNTING") == test.loaded &&
			DX12HuntIsEnabled() == (test.loaded == 1) && DX12HuntNeedsHotPath() == DX12HuntIsEnabled(),
			"early Constants and active tracking agree with the installed mode");
		poll(0);
		Require(poll(VK_F15) == static_cast<LONG64>(Action::ModReload) &&
			poll(VK_F14) == static_cast<LONG64>(Action::ProfHudCycle) &&
			poll(VK_F13) == static_cast<LONG64>(Action::ModsToggle),
			"reload, performance, and mods toggle controls survive hard-disable");
		Require(poll(VK_F16) == (test.keys ? static_cast<LONG64>(Action::HuntToggle) : 0),
			"only a registered Hunting toggle reaches dispatch");
		// A toggle already queued before reload must also respect hard-disable.
		DX12HuntToggle();
		Require(vm.Evaluate(L"hunting") == test.toggled && vm.Evaluate(L"$at_load") == test.loaded &&
			!Vm::VariableStore::frameVariableReferenced.load(), "toggle changes the live operand without a Present or window queries");
	}
	configure("1");
	Require(DX12ModRuntimeLoad(root.c_str()) && DX12HuntIsEnabled(), "prepare active mode for failed reload");
	const auto saved = directory / L"d3dx_user.ini";
	std::ofstream(saved) << "condition=1 +\n";
	configure("0");
	Require(!DX12ModRuntimeLoad(root.c_str()) && DX12HuntIsEnabled() && vm.Evaluate(L"$at_load") == 1,
		"unreadable persistence source keeps the live mode and Constants");
	std::filesystem::remove(saved);
	Require(DX12ModRuntimeLoad(root.c_str()) && !DX12HuntIsEnabled() && vm.Evaluate(L"$at_load") == 2,
		"retry applies the previously rejected mode");
	std::filesystem::remove(root);
	std::filesystem::remove(directory);
}

void TestHuntingKeyDispatch(ID3D12PipelineState *pipeline, UINT64 csHash)
{
	const auto dir = CreateAuditFixtureDirectory(L"hunting-keys-", "create isolated Hunting config");
	const auto root = dir / L"main.ini";
	std::ofstream(root) << "[Constants]\nglobal $present_tick = 0\n[Present]\n$present_tick = $present_tick + 1\n"
		"[Hunting]\ntoggle_hunting=F2\nnext_computeshader=alt F3\ndone_hunting=F4\n"
		"analyse_frame=F5\nrepeat_rate=0\n";
	Require(!DX12HuntIsEnabled() && DX12ModRuntimeLoad(root.c_str()), "load live Hunting bindings");
	auto poll = [](std::initializer_list<int> keys) {
		DX12UiActions::PollKeyboard([&](int vk) { return std::find(keys.begin(), keys.end(), vk) != keys.end(); },
			GetTickCount64());
		return DX12UiActions::Consume();
	};
	poll({});
	Require(!poll({VK_NUMPAD0}) && poll({VK_F5}) && !DX12HuntIsEnabled() && !DX12FrameAnalysis::IsActive(),
		"frame request while hunting is off respects the existing gate");
	Require(poll({VK_F2}) && DX12HuntIsEnabled() && !poll({VK_F2}), "rebound toggle uses one edge");
	Require(!poll({VK_F3}) && poll({VK_MENU, VK_F3}), "start a focused compute shader search");
	DX12HuntObservePipelineState(pipeline);
	DX12HuntOnPresent();
	wchar_t overlay[1024]{}, expected[64]{};
	swprintf_s(expected, L"CS %016llx", static_cast<unsigned long long>(csHash));
	DX12HuntComposeOverlayText(overlay, std::size(overlay));
	Require(wcsstr(overlay, expected) != nullptr, "Hunting overlay contains the selected shader hash");
	Require(poll({VK_F4}), "rebound done_hunting dispatched");
	DX12HuntComposeOverlayText(overlay, std::size(overlay));
	Require(wcsstr(overlay, expected) == nullptr && wcsstr(overlay, L"CS:0/0"), "reset ends the focused search");
	// Default toggle_mods=F6 works while hunting is on/off without touching hunting state,
	// and also suspends [Present] execution until re-enabled.
	DX12PresentCall togglePresentCall;
	MigotoCommandVmUtils::State toggleVm;
	DX12ModRunPresentPhase(nullptr, togglePresentCall, false);
	const double ticksBeforeOff = toggleVm.Evaluate(L"$present_tick");
	Require(ticksBeforeOff >= 1.0, "Present runs while modsMasterEnabled is true");
	poll({});
	Require(poll({VK_F6}) && !DX12RuntimeState::IsModsMasterEnabled() && DX12ModGetHotPathFlags() == 0,
		"default F6 master toggle suspends mod hot-path flags");
	Require(!DX12ModRunPresentPhase(nullptr, togglePresentCall, false) &&
		toggleVm.Evaluate(L"$present_tick") == ticksBeforeOff,
		"F6 master toggle suspends [Present] execution");
	poll({});
	Require(poll({VK_F6}) && DX12RuntimeState::IsModsMasterEnabled(),
		"second F6 press restores modsMasterEnabled");
	DX12ModRunPresentPhase(nullptr, togglePresentCall, false);
	Require(toggleVm.Evaluate(L"$present_tick") == ticksBeforeOff + 1.0,
		"restoring modsMasterEnabled resumes [Present] execution");
	std::ofstream(root, std::ios::app) << "toggle_hunting=F6\ntoggle_mods=F7\n";
	Require(DX12ModRuntimeReload(), "publish rebound key on reload");
	poll({});
	Require(!poll({VK_F2}) && poll({VK_F6}) && !DX12HuntIsEnabled() && DX12RuntimeState::IsModsMasterEnabled(),
		"new binding replaces the old one");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestWipeUserConfig()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"settings-wipe-", "create isolated wipe fixture");
	const auto root = dir / L"main.ini";
	const auto first = dir / L"first.ini";
	const auto second = dir / L"second.ini";
	auto configure = [&](const char *owner, const char *include = "") {
		std::ofstream(root) << "[Include]\nuser_config=" << owner << "\n" << include <<
			"[Hunting]\nreload_config=no_modifiers F6\ntoggle_mods=\nwipe_user_config=ctrl alt no_shift F7\n"
			"[Constants]\nglobal persist $choice=3\nglobal locked $fixed=7\n";
	};
	auto press = [](std::initializer_list<int> keys) {
		DX12UiActions::PollKeyboard([&](int vk) { return std::find(keys.begin(), keys.end(), vk) != keys.end(); }, GetTickCount64());
		return DX12UiActions::Consume();
	};
	auto bytes = [](const std::filesystem::path &path) {
		std::ifstream file(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	};
	auto wipe = [] { return DX12ModRuntimeReload(DX12ModLoadReason::WipeUserConfig); };
	configure("first.ini");
	std::ofstream(first) << "[Constants]\n$choice=12\n$inactive=-4\n$fixed=19\n";
	Require(DX12ModRuntimeLoad(root.c_str()), "load real saved settings and configurable keys");
	Vm::State vm;
	Require(vm.Evaluate(L"$choice") == 12, "load saved override before reset");
	press({});
	vm.Assign(L"$choice", L"15");
	Require(press({VK_F6}) && !Vm::PersistDirty() && bytes(first).find("$choice = 15") != std::string::npos,
		"ordinary configured reload saves dirty settings");
	press({});
	vm.Assign(L"$choice", L"18");
	const auto before = bytes(first);
	HANDLE lock = CreateFileW(first.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(lock != INVALID_HANDLE_VALUE, "deny deletion of actual settings file");
	const bool refused = !wipe();
	CloseHandle(lock);
	Require(refused && Vm::PersistDirty() && vm.Evaluate(L"$choice") == 18 && bytes(first) == before,
		"failed wipe retains dirty live values and original bytes");

	// Interleave an edit after reading the candidate. A fresh explicit
	// request can discard that edit, a stale publication cannot.
	auto snapshot = Vm::BeginSettingsReload(true);
	Bunny::MigotoIniLoadResult config;
	Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &config, snapshot.wipePath), "stage defaults");
	vm.Assign(L"$choice", L"21");
	auto stale = Bunny::DX12ConstantsVmUtils::Initialize(config.document, config.userConfigPath, nullptr, snapshot);
	Require(stale.status == Vm::SettingsPublishStatus::ChangedDuringLoad && bytes(first) == before &&
		vm.Evaluate(L"$choice") == 21, "concurrent edit cancels stale wipe");

	configure("first.ini", "include=missing.ini\n");
	Require(!wipe() && Vm::PersistDirty() && bytes(first) == before, "incomplete mod tree preserves settings");
	configure("first.ini", "include=first.ini\n");
	Require(!wipe() && bytes(first) == before, "file required by a regular include survives reset");
	configure("first.ini");
	Require(!press({VK_CONTROL, VK_MENU, VK_SHIFT, VK_F7}) && press({VK_CONTROL, VK_MENU, VK_F7}) &&
		!std::filesystem::exists(first) && !Vm::PersistDirty() && vm.Evaluate(L"$choice") == 3 &&
		vm.Evaluate(L"$fixed") == 7, "configured wipe skips the dirty save and restores declared defaults");
	Require(!press({VK_CONTROL, VK_MENU, VK_F7}), "held key across a real reload cannot wipe twice");
	press({});
	DX12ModSavePersistStateOnExit();
	Require(!std::filesystem::exists(first) && wipe(), "clean exit and reset of an absent file");
	vm.Assign(L"$choice", L"8");
	DX12ModSavePersistStateOnExit();
	Require(bytes(first).find("inactive") == std::string::npos, "discarded unknown settings stay discarded");

	std::ofstream(second) << "[Constants]\n$choice=41\n";
	const auto other = bytes(second);
	configure("second.ini");
	Require(wipe() && !std::filesystem::exists(first) && bytes(second) == other &&
		vm.Evaluate(L"$choice") == 41, "wipe deletes prior owner and loads the new owner's existing settings");
	configure("main.ini");
	Require(DX12ModRuntimeLoad(root.c_str()), "load config with an overlapping save path");
	const auto mainBytes = bytes(root);
	Require(!wipe() && bytes(root) == mainBytes, "wipe cannot delete root configuration");
	RemoveSettingsWithSsmtArtifacts(first);
	RemoveSettingsWithSsmtArtifacts(second);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
	Vm::ClearGlobals();
}

void TestUnknownSettingsCleanup()
{
	const auto dir = CreateAuditFixtureDirectory(L"settings-cleanup-", "create cleanup fixture");
	const auto root = dir / L"main.ini";
	const auto first = dir / L"first.ini";
	const auto second = dir / L"second.ini";
	auto configure = [&](const char *owner, int generation, const char *option = "", const char *include = "") {
		std::ofstream file(root);
		file << "[Include]\nuser_config=" << owner << "\n" << include << "[System]\n" << option <<
			"[Constants]\nglobal $generation=" << generation << "\n[PoolKeep]\npool_size=4\npool_persist_variables=1\n";
	};
	auto settings = [](const std::filesystem::path &path, const char *zero) {
		std::ofstream file(path);
		file << "[Constants]\n$missing=" << zero << "\n$old_nan=nan\n$poolabsent[3]=7\n$poolkeep[3]=4\n";
	};
	auto bytes = [](const std::filesystem::path &path) {
		std::ifstream file(path, std::ios::binary);
		Require(file.good(), "read cleanup fixture");
		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	};
	auto notice = [](const wchar_t *expected) {
		wchar_t status[512]{};
		Require(DX12OverlayStatusState::GetTransientStatus(status, std::size(status), nullptr) &&
			wcsstr(status, expected), "reload overlay explains pending or completed cleanup");
	};

	configure("first.ini", 1);
	settings(first, "-0");
	const auto original = bytes(first);
	Require(DX12ModRuntimeLoad(root.c_str()) && DX12ModRuntimeReload(DX12ModLoadReason::Initial),
		"load startup config without arming cleanup");
	DX12Input::CompleteReload();
	notice(L"Kept 3 unknown");
	Require(bytes(first) == original, "first explicit reload preserves exact bytes");
	settings(first, "+0");
	Require(DX12ModRuntimeReload() && bytes(first).find("$missing=+0") != std::string::npos,
		"changing only the sign bit starts another grace period");
	notice(L"Another reload");
	const auto lastGood = bytes(first);
	configure("FIRST.ini", 2);
	HANDLE locked = CreateFileW(first.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(locked != INVALID_HANDLE_VALUE, "deny replacement of cleanup target");
	const bool failed = !DX12ModRuntimeReload();
	CloseHandle(locked);
	MigotoCommandVmUtils::State vm;
	Require(failed && bytes(first) == lastGood && vm.Evaluate(L"$generation") == 1,
		"failed cleanup keeps previous file, confirmation and active generation");
	Require(DX12ModRuntimeReload() && vm.Evaluate(L"$generation") == 2, "retry confirmed cleanup");
	notice(L"Cleared 3 unknown");
	const auto cleaned = bytes(first);
	Require(cleaned.find("$missing") == cleaned.npos && cleaned.find("$old_nan") == cleaned.npos &&
		cleaned.find("$poolabsent") == cleaned.npos && cleaned.find("$poolkeep[3] = 4") != cleaned.npos,
		"bit-identical NaNs confirm, absent pool slots clear, declared pool slots survive");

	// An identical set in another owner needs its own confirmation.
	settings(first, "0");
	Require(DX12ModRuntimeReload(), "arm new set in first owner");
	settings(second, "0");
	const auto secondInitial = bytes(second);
	configure("second.ini", 3);
	Require(DX12ModRuntimeReload() && bytes(second) == secondInitial, "confirmation stays with its owner");
	configure("second.ini", 4, "", "include=missing.ini\n");
	Require(DX12ModRuntimeReload() && bytes(second) == secondInitial, "failed include cannot confirm deletion");
	configure("second.ini", 5);
	Require(DX12ModRuntimeReload() && bytes(second) == secondInitial, "first complete reload confirms again");
	// Re-enabling one declaration changes the unknown set before cleanup.
	std::ofstream(root, std::ios::app) << "[Constants]\nglobal persist $missing=9\n";
	Require(DX12ModRuntimeReload() && vm.Evaluate(L"$missing") == 0 && bytes(second) == secondInitial,
		"re-enabled mod claims its saved value before comparing snapshots");
	Require(DX12ModRuntimeReload() && bytes(second).find("$missing = 0") != std::string::npos &&
		bytes(second).find("$old_nan") == std::string::npos, "only the still-unknown values are removed");

	configure("second.ini", 6, "clear_unknown_settings = (3 - 3)\n");
	settings(second, "0");
	Require(DX12ModRuntimeReload() && DX12ModRuntimeReload() &&
		bytes(second).find("$old_nan") != std::string::npos, "false static expression preserves unknowns");
	notice(L"Kept 3 unknown");
	configure("second.ini", 7, "clear_unknown_settings = yes\n");
	Require(DX12ModRuntimeReload() && bytes(second).find("$old_nan") == std::string::npos,
		"enabling cleanup uses the last identical explicit snapshot");
	configure("second.ini", 8);
	std::ofstream(second) << "[Constants]\n$last=1\n";
	Require(DX12ModRuntimeReload() && DX12ModRuntimeReload() &&
		bytes(second).find("[Constants]") != std::string::npos && bytes(second).find("$last") == std::string::npos,
		"unknown-only save can commit an empty Constants section");
	// Deterministically interleave a normal autosave between a reload's file
	// read and publication. The dirty bit alone no longer records that edit.
	std::ofstream(root, std::ios::app) << "[Constants]\nglobal persist $active=1\n";
	Require(DX12ModRuntimeReload(), "load mutable variable for interleaved save");
	const auto revision = MigotoCommandVmUtils::BeginSettingsReload();
	Bunny::MigotoIniLoadResult config;
	Require(Bunny::MigotoIniLoader::LoadWithIncludes(root.c_str(), &config), "read candidate configuration");
	vm.Assign(L"$active", L"42");
	const auto dirtyRevision = MigotoCommandVmUtils::BeginSettingsReload();
	DX12ModSavePersistStateOnExit();
	const auto latest = bytes(second);
	const auto stale = Bunny::DX12ConstantsVmUtils::Initialize(config.document, config.userConfigPath,
		&config.document, revision);
	Require(stale.status == MigotoCommandVmUtils::SettingsPublishStatus::ChangedDuringLoad &&
		vm.Evaluate(L"$active") == 42 && latest.find("$active = 42") != latest.npos &&
		bytes(second) == latest, "stale reload cannot replace either live state or an intervening save");
	const auto unsavedAtRead = Bunny::DX12ConstantsVmUtils::Initialize(config.document, config.userConfigPath,
		&config.document, dirtyRevision);
	Require(unsavedAtRead.status == MigotoCommandVmUtils::SettingsPublishStatus::ChangedDuringLoad &&
		vm.Evaluate(L"$active") == 42, "a save during the read also invalidates a previously dirty snapshot");
	RemoveSettingsWithSsmtArtifacts(first);
	RemoveSettingsWithSsmtArtifacts(second);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
	MigotoCommandVmUtils::ClearGlobals();
}

// A signalling NaN stored as a VM double raises MXCSR invalid when an actual
// lookup converts it to float. This observes the production read without hooks.
bool LogicalReadRaisesInvalid(MigotoCommandVmUtils::State &vm, const std::wstring &text, double expected)
{
	const auto saved = _mm_getcsr();
	_mm_setcsr((saved | _MM_MASK_INVALID) & ~_MM_EXCEPT_INVALID);
	const auto result = vm.Evaluate(text);
	const bool invalid = (_mm_getcsr() & _MM_EXCEPT_INVALID) != 0;
	_mm_setcsr(saved);
	Require(result == expected, "logical probe result");
	return invalid;
}

void TestLogicalExpressions()
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"logical-", "create logical fixture directory");
	const auto root = dir / L"main.ini";
	auto load = [&](const char *rendering, const char *logging = "") {
		std::ofstream(root) << "[Rendering]\n" << rendering << "[Logging]\n" << logging
			<< "[Constants]\n" << migoto::tests::logicalPolicyDeclaration << "global $result=0\n$result=1 || random(1)\n";
		WritePrivateProfileStringW(nullptr, nullptr, nullptr, root.c_str());
		const auto before = GetExpressionRandomSampleCount();
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload) &&
			GetExpressionRandomSampleCount() == before + 1 && Vm::LookupVariable({}, L"$result") == 1,
			"install logical settings and replay eager random in Constants");
	};
	load(migoto::tests::logicalPolicyKey);
	Vm::State vm;
	vm.PushLocalScope();
	vm.localScopes.back()[L"$ini_expression_regression_value"] = std::bit_cast<double>(UINT64_C(0x7ff0000000000001));
	const std::wstring marker = L"$ini_expression_regression_value";
	Require(LogicalReadRaisesInvalid(vm, L"1 && " + marker, 1), "needed signalling variable is really read");
	for (const auto &test : migoto::tests::logicalCases)
		Require(LogicalReadRaisesInvalid(vm, migoto::tests::GuardedOperand(test), 0) == !test.safe,
			"DX12 skips exactly the eligible DX11 subtrees");
	migoto::tests::CheckLogicalRandomOrder([&](const std::wstring &text) { return vm.Evaluate(text); }, Require);
	Require(!LogicalReadRaisesInvalid(vm, L"0 && (" + marker + L" == DXGI_FORMAT_R8_UNORM)", 0) &&
		!LogicalReadRaisesInvalid(vm, L"0 && (" + marker + L" == (draw_type % D3D11_BIND_vertex_buffer))", 0),
		"named graphics constants can be skipped like numeric literals, including as a nonzero divisor");
	const auto guard = L"1 || " + marker;
	Require(!LogicalReadRaisesInvalid(vm, guard, 1), "true OR skips scalar read");
	load(migoto::tests::logicalPolicyKey);
	Require(vm.Evaluate(L"$logical_policy_flag") == 0 && !LogicalReadRaisesInvalid(vm, guard, 1),
		"early Rendering settings cannot see the outgoing or newly declared variable");
	load("expression_short_circuit=random(1) < $logical_policy_flag\n");
	Require(!LogicalReadRaisesInvalid(vm, guard, 1), "unbound early setting defaults before sampling random");
	load("expression_short_circuit=1 < 2\n");
	Require(!LogicalReadRaisesInvalid(vm, L"0 && " + marker + L" && random(1)", 0),
		"eligible inner prefix still skips when outer operator must evaluate eagerly");
	Require(LogicalReadRaisesInvalid(vm, L"(random(1) >= 0) || " + marker, 1), "unsafe left side forbids skipping the right side");
	load("expression_short_circuit=0\n");
	Require(LogicalReadRaisesInvalid(vm, guard, 1), "per-feature opt-out uses the eager path");
	load("mod_runtime_optimizations=0\nexpression_short_circuit=true\n");
	Require(LogicalReadRaisesInvalid(vm, guard, 1), "global runtime opt-out uses the eager path");
	load("", "log_level=debug\n");
	Require(LogicalReadRaisesInvalid(vm, guard, 1), "debug logging forces eager evaluation");
	load("", "calls=1\ndebug=1\n");
	Require(LogicalReadRaisesInvalid(vm, guard, 1), "legacy debug logging forces eager evaluation");
	load("", "log_level=info\ncalls=1\ndebug=1\n");
	Require(!LogicalReadRaisesInvalid(vm, guard, 1), "explicit nondebug level restores the shortcut");
	const auto settings = dir / L"d3dx_user.ini";
	HANDLE locked = CreateFileW(settings.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(locked != INVALID_HANDLE_VALUE, "exclusively lock user settings for a failed expression reload");
	std::ofstream(root) << "[Rendering]\nexpression_short_circuit=0\n";
	const bool applied = DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	CloseHandle(locked);
	std::filesystem::remove(settings);
	Require(!applied && !LogicalReadRaisesInvalid(vm, guard, 1), "failed reload keeps the old expression policy");
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload) &&
		LogicalReadRaisesInvalid(vm, guard, 1), "retry publishes the eager policy for the same cached expression");
	load("");
	Require(vm.Evaluate(L"frame_analysis") == 0 && !Vm::ReadEarlyIniBoolean(L"frame_analysis"),
		"frame analysis starts inactive and requires command-list scope");
	Require(DX12FrameAnalysisState::Begin(), "begin real frame analysis for expression diagnostics");
	const bool analysisRead = LogicalReadRaisesInvalid(vm, guard, 1);
	Require(vm.Evaluate(L"frame_analysis") == 1 && !Vm::ReadStaticIniExpression(L"frame_analysis"),
		"already-loaded commands observe Begin before another Present");
	std::ofstream(root) << "[Constants]\nglobal $capture_on_load = frame_analysis\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload) &&
		vm.Evaluate(L"$capture_on_load") == 1 && !Vm::VariableStore::frameVariableReferenced.load(),
		"Constants see live analysis on reload without requesting window and cursor snapshots");
	DX12FrameAnalysisState::RequestCapture();
	DX12FrameAnalysisState::BeginCapture();
	Require(vm.Evaluate(L"frame_analysis") == 1 && DX12FrameAnalysisState::EndCapture() &&
		vm.Evaluate(L"frame_analysis") == 1, "finishing a captured frame keeps the session active until End");
	DX12FrameAnalysisState::End();
	Require(vm.Evaluate(L"FRAME_ANALYSIS") == 0 && vm.Evaluate(L"$capture_on_load") == 1,
		"End is visible immediately while a prior Constants assignment keeps its value");
	Require(analysisRead && !LogicalReadRaisesInvalid(vm, guard, 1), "capture start and end affect already cached expressions");
	Require(!Vm::ReadStaticIniExpression(L"1 || $undeclared"), "static settings validate and evaluate every variable");
	auto context = vm.Context();
	context.requireDeclaredVariables = true;
	Vm::ExpressionParser strict(guard, context);
	Require(strict.Parse() == 1 && strict.ok, "strict context evaluates a declared local");
	const std::wstring bad = L"1 || (random(1) && 2 +)";
	const auto samples = GetExpressionRandomSampleCount();
	Vm::ExpressionParser invalid(bad, vm.Context());
	Require(invalid.Parse() == 0 && !invalid.ok && GetExpressionRandomSampleCount() == samples,
		"invalid skipped syntax cannot consume a random sample");
	std::wstring changing = L"0 && " + marker;
	Require(!LogicalReadRaisesInvalid(vm, changing, 0), "first plan for mutable source");
	changing[0] = L'1';
	Require(LogicalReadRaisesInvalid(vm, changing, 1), "cache keys compare content after buffer reuse");
	std::wstring longChain = L"0";
	for (unsigned i = 0; i < 1300; ++i) longChain += L" && " + marker;
	Require(!LogicalReadRaisesInvalid(vm, longChain, 0), "long flat chain keeps bounded call depth and skips every right read");
	Require(!LogicalReadRaisesInvalid(vm, L"(0 && " + marker + L") + (1 || " + marker + L")", 1),
		"separate logical groups within arithmetic consume their exact operands");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestGraphicsConstants()
{
	using Vm = MigotoCommandVmUtils;
	Vm::State vm;
	migoto::tests::CheckGraphicsConstants([&](const std::wstring &text) -> std::optional<float> {
		Vm::ExpressionParser parser(text, vm.Context());
		const float result = parser.Parse();
		const auto setting = Vm::ReadStaticIniExpression(text);
		Require(parser.ok == setting.has_value() && (!setting || *setting == result),
			"runtime and static INI option agree on graphic constants and invalid names");
		return setting;
	}, Require);
	Bunny::IniDocument ini;
	Require(ini.Parse(L"condition = DXGI_FORMAT_R16_UINT == 57\n"
		L"[Constants]\nglobal $mask = d3d11_bind_render_target | D3D11_BIND_SHADER_RESOURCE\n"
		L"if $mask & d3d11_bind_shader_resource\nx7 = dxgi_format_r32_float\nendif\n"),
		"parse a file guarded by a named format");
	Bunny::DX12ConstantsVmUtils::Initialize(ini);
	Require(vm.Evaluate(L"$mask") == 40 && vm.Evaluate(L"x7") == 41,
		"named binding bits and format reach a Constants branch and assignment");
	const auto samples = GetExpressionRandomSampleCount();
	Require(!Vm::ExpressionParser::ValidSyntax(L"random(2) + DXGI_FORMAT_bad") &&
		vm.Evaluate(L"random(2) + DXGI_FORMAT_bad") == 0 && samples == GetExpressionRandomSampleCount(),
		"a malformed symbolic name rejects an expression before any random sample");
	Vm::ClearGlobals();
}

void TestExpressionNumbers()
{
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[Constants]\nglobal $mask = 0b101 + 0B11 * 2\n"
		L"global $power = 2**3**2\nglobal $neg = -2**2 + 4**-1\n"
		L"global $signed = 0 !== -0\nglobal $equal = $mask === 11\n"
		L"global $shift = 1 << 2\nglobal $flagged = ($mask ^ $shift) & 15\n"
		L"global $large = 16777216\nlocal $next = $large + 1\n"
		L"global $tiny = 0.00000025\nif $tiny\nx7 = 1 / $tiny\nendif\n"
		L"global $delta = -1\nif $large == $next\n$delta = $next - $large\nendif\n"),
		"parse numeric expressions");
	Bunny::DX12ConstantsVmUtils::Initialize(ini);
	MigotoCommandVmUtils::State vm;
	Require(vm.Evaluate(L"$mask") == 11 && vm.Evaluate(L"$power") == 512 &&
		vm.Evaluate(L"$neg") == 4.25, "binary literals and DX11 exponent precedence");
	Require(vm.Evaluate(L"$signed") == 1 && vm.Evaluate(L"$equal") == 1 &&
		vm.Evaluate(L"1 === 1.000000001") == 1, "bit comparison uses float32");
	Require(vm.Evaluate(L"$flagged") == 15, "bitwise operators execute through Constants with variable operands");
	for (const auto &test : migoto::test::BitwiseCases) {
		const std::wstring expression(test.expression);
		MigotoCommandVmUtils::ExpressionParser parser(expression, vm.Context());
		const auto actual = parser.Parse();
		if (!parser.ok || actual != test.expected)
			std::fprintf(stderr, "DX12 bitwise %ls produced %.9g, expected %.9g\n", test.expression, actual, test.expected);
		Require(parser.ok && actual == test.expected, "bitwise precedence, chaining, rounding and boundaries");
	}
	for (const auto &test : migoto::test::ArithmeticCases) {
		const std::wstring expression(test.expression);
		MigotoCommandVmUtils::ExpressionParser parser(expression, vm.Context());
		const double actual = parser.Parse();
		if (!parser.ok || !test.Matches(actual))
			std::fprintf(stderr, "DX12 %ls produced %.17g, expected %.9g\n", test.expression, actual, test.expected);
		Require(parser.ok && test.Matches(actual), "float32 arithmetic, comparison and truth values");
	}
	Require(vm.Evaluate(L"$delta") == 0 && vm.Evaluate(L"x7") == 4000000,
		"Constants locals, conditions and shader constants use single-precision expressions");
	MigotoCommandVmUtils::SetGlobal(L"$external", 16777217.0);
	vm.Assign(L"$rounded", L"$external");
	Require(MigotoCommandVmUtils::LookupVariable({}, L"$rounded") == 16777216.0,
		"externally published operands round on entry to the expression");
	const std::wstring maximum = L"0b" + std::wstring(64, L'1');
	Require(vm.Evaluate(maximum) == static_cast<float>(UINT64_MAX), "maximum binary literal");
	for (const std::wstring &invalid : {maximum + L"1", std::wstring(L"0b"),
		std::wstring(L"0b102"), std::wstring(L"2**"), std::wstring(L"1 & & 2"),
		std::wstring(L"1 ||| 2"), std::wstring(L"1 <<"), std::wstring(L"~")}) {
		MigotoCommandVmUtils::ExpressionParser parser(invalid, vm.Context());
		Require(parser.Parse() == 0 && !parser.ok, "malformed expression rejected");
	}
	MigotoCommandVmUtils::ClearGlobals();
}

void Check(HRESULT hr)
{
	if (FAILED(hr)) {
		fprintf(stderr, "HRESULT 0x%08lx\n", hr);
		throw std::runtime_error("D3D12 call failed");
	}
}

void TestUnaryMath()
{
	MigotoCommandVmUtils::State vm;
	for (const auto &test : migoto::test::UnaryMathCases) {
		const double result = vm.Evaluate(test.expression);
		Require(std::isfinite(result) &&
			std::abs(result - test.expected) <= 1e-5 * (1 + std::abs(test.expected)),
			"shared DX11 unary math case");
	}
	Require(std::isnan(vm.Evaluate(L"sin(inf)")) && std::isnan(vm.Evaluate(L"sqrt(-1)")) &&
		std::isinf(vm.Evaluate(L"rsqrt(0)")), "IEEE math domain and pole results");
	vm.PushLocalScope();
	vm.DeclareLocal(L"local $input", L"-3");
	Require(vm.Evaluate(L"ABS($input) + SQRT(4)") == 5, "case insensitive names and VM variables");
	for (std::wstring invalid : {L"sqrt()", L"sin(1, 2)", L"unknown(2)", L"abs(-2"}) {
		MigotoCommandVmUtils::ExpressionParser parser(invalid, vm.Context());
		Require(parser.Parse() == 0 && !parser.ok, "invalid unary call rejected");
	}
}

void TestFrameTiming()
{
	MigotoCommandVmUtils::State vm;
	Require(vm.Evaluate(L"time + frame_time + frame_number + fps") == 0,
		"timing operands start at zero before the first Present");
	const uint64_t start = migoto::GetSystemTicks();
	DX12RuntimeState::BeginPresent(start);
	const double firstTime = vm.Evaluate(L"time");
	Require(firstTime >= 0 && vm.Evaluate(L"frame_time") == firstTime && vm.Evaluate(L"fps") == 0,
		"first Present measures time since launch and initializes the FPS counter");
	DX12RuntimeState::IncrementPresentCount(start);
	DX12RuntimeState::BeginPresent(start + 10000);
	Require(vm.Evaluate(L"frame_number") == 1 && vm.Evaluate(L"frame_time") == 0.01f &&
		std::abs(vm.Evaluate(L"fps") - 100) < 0.001, "second Present publishes delta in seconds and FPS");
	const std::wstring operand = L"frame_number";
	MigotoCommandVmUtils::ExpressionParser ongoing(operand, vm.Context());
	Require(ongoing.LookupIdentifier(L"FRAME_TIME") == 0.01f, "capture this expression's timing sample");
	DX12RuntimeState::IncrementPresentCount(start + 10000);
	Require(ongoing.Parse() == 1 && vm.Evaluate(operand) == 2, "a running expression sees one complete frame");
	DX12RuntimeState::BeginPresent(start + 30000);
	const double smoothedFps = vm.Evaluate(L"fps");
	Require(vm.Evaluate(L"frame_time") == 0.02f && std::abs(smoothedFps - 1 / 0.011) < 0.001 &&
		std::abs(vm.Evaluate(L"time") - firstTime - 0.03) < 1e-5, "elapsed time and DX11 EMA smoothing");
	DX12RuntimeState::BeginPresent(start + 30000);
	Require(vm.Evaluate(L"frame_time") == 0 && vm.Evaluate(L"fps") == smoothedFps, "duplicate tick preserves FPS");
	DX12RuntimeState::BeginPresent(start + 2030000);
	Require(vm.Evaluate(L"frame_time") == 2 && vm.Evaluate(L"fps") == smoothedFps, "long frame preserves FPS");

	Bunny::IniDocument ini;
	Require(ini.Parse(L"[Constants]\nglobal $observed = frame_number + frame_time\n"), "parse frame operands");
	Bunny::DX12ConstantsVmUtils::Initialize(ini);
	Require(vm.Evaluate(L"$observed") == 4 && vm.Evaluate(L"fps") == smoothedFps,
		"reloading Constants preserves the frame sample");
	DX12RuntimeState::BeginPresent(0);
	Require(vm.Evaluate(L"time + frame_time") == 0 && vm.Evaluate(L"fps") == smoothedFps,
		"backwards timestamp clamps time at zero");
	MigotoCommandVmUtils::ClearGlobals();
}

void TestRandomExpression()
{
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[Constants]\nglobal $bound = 8\nglobal $sample = RaNdOm(-$bound)\n"
		L"[CommandListBadDraw]\ndrawinstanced = 3,random(2),0,1+\n"), "parse random configuration");
	const uint32_t before = GetExpressionRandomSampleCount();
	Bunny::CommandListMap lists;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists);
	Require(lists.at(L"CommandListBadDraw").actions.empty() && GetExpressionRandomSampleCount() == before,
		"invalid draw arguments do not sample random during load or playback");
	Bunny::DX12ConstantsVmUtils::Initialize(ini);
	MigotoCommandVmUtils::State vm;
	const double sample = vm.Evaluate(L"$sample");
	Require(GetExpressionRandomSampleCount() == before + 1 && sample <= 0 && sample > -8,
		"Constants evaluates a variable random bound exactly once");
	Require(vm.Evaluate(L"random(0)") == 0 && std::isnan(vm.Evaluate(L"random(inf)")) &&
		std::isnan(vm.Evaluate(L"random(nan)")) && GetExpressionRandomSampleCount() == before + 1,
		"zero and nonfinite bounds do not consume samples");
	for (const std::wstring invalid : {L"random()", L"random(2,3)", L"random(2) +",
		L"random(2) + typo(3)", L"random(random(2)", L"random + 1"}) {
		MigotoCommandVmUtils::ExpressionParser parser(invalid, vm.Context());
		Require(parser.Parse() == 0 && !parser.ok, "malformed random expression rejected");
	}
	Require(GetExpressionRandomSampleCount() == before + 1, "invalid expressions leave the sample stream untouched");

	// Replay the next two native samples at the same generator inputs through the VM.
	const auto seedNext = []() {
		SeedExpressionRandom(73u - 0x9e3779b9u * GetExpressionRandomSampleCount(), 41);
	};
	seedNext();
	const float inner = RandomExpressionValue(8.0f);
	const float expected = RandomExpressionValue(inner);
	Require(inner > 0, "nested random fixture has a nonzero bound");
	seedNext();
	Require(vm.Evaluate(L"random(random($bound))") == expected && GetExpressionRandomSampleCount() == before + 5,
		"nested VM calls consume the shared samples in argument order");
	Require(vm.Evaluate(L"1 || random(1)") == 1 && GetExpressionRandomSampleCount() == before + 6,
		"observable random on the right of a logical operator runs once");
	const uint32_t frame = static_cast<uint32_t>(DX12RuntimeState::GetPresentCount()) + 1u;
	const uint64_t ticks = 0x12345678abcdef01ull;
	// Offset the reference frame by one call so the following sample has
	// the same hash input after the real frame boundary advances the seed.
	SeedExpressionRandom(frame + 0x9e3779b9u, static_cast<uint32_t>(ticks));
	const float nextFrame = RandomExpressionValue(16);
	Require(static_cast<uint32_t>(DX12RuntimeState::IncrementPresentCount(ticks)) == frame &&
		vm.Evaluate(L"random(16)") == nextFrame && GetExpressionRandomSampleCount() == before + 8,
		"frame and low clock bits seed the next sample without resetting the ordinal");
	migoto::tests::CheckEagerRandomOrder([&](const std::wstring &text) { return vm.Evaluate(text); }, Require);
	migoto::tests::CheckEagerRandomOrder([&](const std::wstring &text) {
		const auto value = MigotoCommandVmUtils::ReadStaticIniExpression(text);
		Require(value.has_value(), "read static binary random expression");
		return *value;
	}, Require);

	auto strict = vm.Context();
	strict.requireDeclaredVariables = true;
	const auto bindingSamples = GetExpressionRandomSampleCount();
	for (const std::wstring probe : {L"$unknown_eager_probe + random(1)", L"random(1) + $unknown_eager_probe"}) {
		MigotoCommandVmUtils::ExpressionParser parser(probe, strict);
		Require(parser.Parse() == 0 && !parser.ok && GetExpressionRandomSampleCount() == bindingSamples,
			"strict declarations with an unbound variable consume no random samples");
	}
	vm.PushLocalScope();
	vm.DeclareLocal(L"$unknown_eager_probe", L"1");
	const std::wstring rebound = L"$unknown_eager_probe + random(1)";
	MigotoCommandVmUtils::ExpressionParser boundParser(rebound, strict);
	Require(boundParser.Parse() >= 1 && boundParser.ok && GetExpressionRandomSampleCount() == bindingSamples + 1,
		"cached syntax binds currently declared locals on every strict evaluation");
	vm.PopLocalScope();

	// A resource query observes the current sample count and changes a variable.
	// Both effects expose its position relative to the two random draws.
	std::vector<std::pair<unsigned, uint32_t>> queries;
	auto context = vm.Context();
	context.drawContext = &queries;
	context.pixelSrvProperty = [](void *data, unsigned slot, MigotoCommandVmUtils::PixelSrvProperty) -> uint64_t {
		auto &observed = *static_cast<std::vector<std::pair<unsigned, uint32_t>> *>(data);
		observed.emplace_back(slot, GetExpressionRandomSampleCount());
		if (slot == 2) {
			// Nested evaluations can evict the outer plan while its operands are live.
			for (unsigned i = 0; i < 64; ++i) {
				const auto nested = L"random(0) + " + std::to_wstring(i);
				MigotoCommandVmUtils::ExpressionParser nestedParser(nested, {});
				Require(nestedParser.Parse() == i && nestedParser.ok, "reentrant expression query");
			}
		}
		MigotoCommandVmUtils::SetGlobal(L"$observed", static_cast<float>(slot));
		return slot;
	};
	const std::wstring probe = L"$observed - RaNdOm (ps_srv_width(1)) + (ps_srv_width(2) * random(8))";
	seedNext();
	const float rightSample = RandomExpressionValue(8);
	const float leftSample = RandomExpressionValue(1);
	seedNext();
	const auto start = GetExpressionRandomSampleCount();
	MigotoCommandVmUtils::SetGlobal(L"$observed", 0);
	MigotoCommandVmUtils::ExpressionParser parser(probe, context);
	Require(parser.Parse() == (1 - leftSample) + 2 * rightSample && parser.ok &&
		queries == decltype(queries){{2, start + 1}, {1, start + 1}} &&
		GetExpressionRandomSampleCount() == start + 2, "ordered samples, resource queries and variable reads");
	MigotoCommandVmUtils::ClearGlobals();
}

ComPtr<ID3D12CommandQueue> Queue(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type)
{
	D3D12_COMMAND_QUEUE_DESC desc = {};
	desc.Type = type;
	ComPtr<ID3D12CommandQueue> queue;
	Check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
	return queue;
}

void Drain(ID3D12Device *device, ID3D12CommandQueue *queue)
{
	ComPtr<ID3D12Fence> fence;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
	Check(queue->Signal(fence.Get(), 1));
	HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	Require(event != nullptr, "completion event");
	Check(fence->SetEventOnCompletion(1, event));
	DWORD result = WaitForSingleObject(event, 5000);
	CloseHandle(event);
	Require(result == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1, "GPU completion");
}

struct List
{
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;

	List(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type, ID3D12PipelineState *initial = nullptr)
	{
		Check(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)));
		Check(device->CreateCommandList(0, type, allocator.Get(), initial, IID_PPV_ARGS(&list)));
	}
	~List() { DX12ReadbackForgetRecording(list.Get()); }

	void Submit(ID3D12CommandQueue *queue)
	{
		ID3D12CommandList *batch[] = {list.Get()};
		DX12ReadbackExecute(queue, 1, batch, [](ID3D12CommandQueue *q, UINT n, ID3D12CommandList *const *lists) {
			q->ExecuteCommandLists(n, lists);
		});
	}
};

void TestGpuTimelineReload(ID3D12Device *device)
{
	namespace Timeline = DX12GpuTimeline;
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List list(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12Fence> hold;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold)));
	Require(Timeline::Arm(4, false).find("\"state\":\"recording\"") != std::string::npos, "arm GPU timeline");
	const unsigned capture = Timeline::Active.load();
	Timeline::RecordingPtr recording;
	{
		Timeline::Scope marker(recording, list.list.Get(), device, true, Timeline::Kind::Barrier);
		Timeline::Scope nested(list.list.Get(), Timeline::Kind::ModDispatch, L"CustomShader\\Audit", 2, 1, 1);
	}
	Check(list.list->Close());
	LARGE_INTEGER beforeSeal{}, afterSeal{};
	QueryPerformanceCounter(&beforeSeal);
	Timeline::Seal(recording, S_OK);
	QueryPerformanceCounter(&afterSeal);
	Check(queue->Wait(hold.Get(), 1));
	ID3D12CommandList *commands[] = {list.list.Get()};
	Timeline::FailNextSignalForAudit();
	Timeline::Execute(queue.Get(), 1, commands, [](ID3D12CommandQueue *q, UINT count, ID3D12CommandList *const *batch) {
		DX12Mcp::Configure(false);
		Require(Timeline::Status().find("\"state\":\"draining\"") != std::string::npos &&
			Timeline::Arm(1, false).find("\"error\"") != std::string::npos, "reload cannot replace an in-flight submit");
		q->ExecuteCommandLists(count, batch);
	});
	DX12Mcp::ServicePresent();
	Require(!Timeline::Active.load() && Timeline::PendingForAudit() == 1, "disabled MCP retains busy query heaps");
	Check(hold->Signal(1));
	Drain(device, queue.Get());
	DX12Mcp::ServicePresent();
	Require(!Timeline::PendingForAudit() && Timeline::Status().find("\"rows\":3") != std::string::npos,
		"disabled MCP drains the packet, parent marker and named nested marker");
	const std::string json = Timeline::Read(capture, 0);
	Require(json.find("\"kind\":\"ModDispatch\"") != std::string::npos &&
		json.find("\"label\":\"CustomShader\\\\Audit\"") != std::string::npos &&
		json.find("\"args\":[2,1,1]") != std::string::npos, "nested GPU commands expose their own labels and arguments");
	const std::string closeField = "\"cpu_latest_list_close_qpc\":";
	const size_t closeAt = json.find(closeField);
	Require(closeAt != std::string::npos && json.find("\"observed_list_closes\":1") != std::string::npos,
		"the packet reports the recorded command list close coverage");
	const auto closeQpc = std::stoll(json.substr(closeAt + closeField.size()));
	Require(closeQpc >= beforeSeal.QuadPart && closeQpc <= afterSeal.QuadPart,
		"the submitted packet retains the actual recording seal timestamp");
	Check(queue->Wait(hold.Get(), 2));
	list.Submit(queue.Get());
	Require(Timeline::PendingForAudit() == 1 &&
		Timeline::Arm(1, false).find("\"state\":\"recording\"") != std::string::npos,
		"old list replays retain GPU objects without blocking the next capture");
	Check(hold->Signal(2));
	Drain(device, queue.Get());
	DX12Mcp::ServicePresent();
	Require(!Timeline::PendingForAudit() && !Timeline::Active.load(), "replayed query heap retires");
}

ComPtr<ID3D12Resource> Buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, UINT64 width = 256)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = type;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = width;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> resource;
	const auto state = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
		D3D12_RESOURCE_STATE_COPY_DEST;
	Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(&resource)));
	return resource;
}

void TestPreSkinReloadRetirement(ID3D12Device *device)
{
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	List submitted(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List unsubmitted(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto first = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	const auto second = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	UINT increment = 0;
	ID3D12DescriptorHeap *heap = nullptr;
	Require(EnsurePreSkinDescriptorRingLocked(device, submitted.list.Get(), 1,
		&cpu, &gpu, &increment, &heap) && heap, "acquire a tracked descriptor heap for the first submission");
	first->AddRef();
	second->AddRef();
	RetirePreSkinResourceForCommandList(submitted.list.Get(), first.Get());
	RetirePreSkinResourceForCommandList(unsubmitted.list.Get(), second.Get());
	Check(submitted.list->Close());
	Check(unsubmitted.list->Close());
	Check(queue->Wait(gate.Get(), 1));
	const auto submit = [&](ID3D12GraphicsCommandList *list) {
		ID3D12CommandList *lists[]{list};
		queue->ExecuteCommandLists(1, lists);
		DX12ModNotifyCommandListsSubmitted(queue.Get(), 1, lists);
	};
	const auto stillInFlight = [&]() {
		return std::any_of(gRetiredPreSkinResources.begin(), gRetiredPreSkinResources.end(),
			[&](const auto &entry) {
				return entry.resource == first.Get() && entry.completionFence &&
					entry.completionFence->GetCompletedValue() < entry.completionValue;
			});
	};
	submit(submitted.list.Get());
	const bool beforeReload = stillInFlight();
	const auto root = std::filesystem::current_path() /
		(L"retirement-reload-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	std::ofstream(root) << "[Constants]\nglobal $reload_probe = 1\n";
	const bool reloaded = DX12ModRuntimeLoad(root.c_str());
	std::filesystem::remove(root);
	const bool afterReload = stillInFlight();
	const bool heapRetained = std::any_of(gRetiredPreSkinDescriptorHeaps.begin(), gRetiredPreSkinDescriptorHeaps.end(),
		[&](const auto &entry) { return entry.heap == heap && entry.completionFence; });
	const auto pending = gPendingPreSkinSubmissions.find(PreSkinCommandListIdentity(unsubmitted.list.Get()));
	const bool pendingRetained = pending != gPendingPreSkinSubmissions.end() &&
		std::find(pending->second.resources.begin(), pending->second.resources.end(), second.Get()) !=
			pending->second.resources.end();
	submit(unsubmitted.list.Get());
	Check(gate->Signal(1));
	Drain(device, queue.Get());
	DX12ModRunPresentMaintenance();
	Require(beforeReload && reloaded && afterReload && heapRetained && pendingRetained,
		"reload preserves submitted and unsubmitted resource and descriptor heap references");
	Require(gRetiredPreSkinResources.empty() && gRetiredPreSkinDescriptorHeaps.empty() &&
		gPendingPreSkinSubmissions.empty(), "GPU completion releases both submissions' retirement references");
}

void TestHuntingActiveIaBuffers(ID3D12Device *device)
{
	auto trackedBuffer = [device](UINT width = 4096) {
		auto resource = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, width);
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		const auto desc = resource->GetDesc();
		RecordResource(resource.Get(), &desc, &heap, nullptr, D3D12_RESOURCE_STATE_GENERIC_READ);
		void *wrapped = resource.Detach();
		const bool wrappedOk = DX12Wrapper::WrapD3D12ResourceResult(__uuidof(ID3D12Resource), &wrapped);
		resource.Attach(static_cast<ID3D12Resource *>(wrapped));
		Require(wrappedOk, "create the production GPUVA wrapper used in game");
		DX12BufferResourceSummary summary;
		Require(DX12TryResolveFromGpuVaWrapper(resource->GetGPUVirtualAddress(), 64, &summary) &&
			summary.resource == DX12WrapperRuntimeUtils::UnwrapResource(resource.Get()),
			"Hunting uses the wrapped buffer resolver");
		return resource;
	};
	const auto firstIndex = trackedBuffer();
	const auto secondIndex = trackedBuffer();
	const auto differentIndex = trackedBuffer(8192);
	const auto vertex = trackedBuffer();
	const auto duplicateVertex = trackedBuffer();
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
	Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(&list)));

	DX12HuntApplyConfiguration(1u);
	auto bind = [&](ID3D12Resource *index, UINT offset, ID3D12Resource *vertexCopy = nullptr) {
		DX12HuntResetCommandList(list.Get(), nullptr);
		const D3D12_INDEX_BUFFER_VIEW ib{index->GetGPUVirtualAddress() + offset, 64, DXGI_FORMAT_R16_UINT};
		const D3D12_VERTEX_BUFFER_VIEW vb{(vertexCopy ? vertexCopy : vertex.Get())->GetGPUVirtualAddress() + offset, 64, 16};
		const D3D12_VERTEX_BUFFER_VIEW views[] = {vb, vb};
		DX12CommandListRuntime::RememberIndexBuffer(list.Get(), &ib);
		DX12CommandListRuntime::RememberVertexBuffers(list.Get(), 0, ARRAYSIZE(views), views);
	};
	auto record = [&]() {
		DX12HuntRecordDraw(list.Get(), true, 0, 3, 0, 0, 0);
		DX12HuntPublishCommandList(list.Get());
	};
	auto overlayHas = [](const wchar_t *text) {
		wchar_t overlay[1024] = {};
		DX12HuntComposeOverlayText(overlay, ARRAYSIZE(overlay));
		return wcsstr(overlay, text) != nullptr;
	};
	bind(firstIndex.Get(), 0);
	record();
	Require(overlayHas(L"IB:0/0  VB:0/0"), "idle Hunting performs no IA search");
	DX12HuntNextIB();
	for (UINT offset = 0; offset < 1024; offset += 64) {
		bind(firstIndex.Get(), offset);
		record();
		DX12HuntOnPresent();
	}
	Require(overlayHas(L"IB:1/1  VB:0/0"), "focused Hunting deduplicates index views and skips vertex views");

	DX12HuntNextIB();
	constexpr UINT selectedOffset = 1024;
	const auto draw = DX12IaDrawInvocation::ForDrawIndexedInstanced(3, 1, 0, 0, 0);
	DX12IaReplacementExecutorCallbacks callbacks;
	callbacks.drawIndexedInstanced = [](ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT) {
		Require(false, "Hunting suppresses the selected resource at its new offset");
	};
	bind(firstIndex.Get(), selectedOffset);
	DX12DrawHookFlow::ExecuteHook(list.Get(), draw, callbacks, DX12HotPathState::FLAG_HUNT_ENABLED);
	DX12HuntPublishCommandList(list.Get());
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:1/1  VB:0/0"), "a draw suppressed by Hunting keeps its current IA selection active");

	const UINT format = static_cast<UINT>(DXGI_FORMAT_R16_UINT);
	const auto viewHash = DX12HashIaBufferContentView(firstIndex->GetGPUVirtualAddress(),
		64, 0, format, 0);
	wchar_t expectedHash[32] = {};
	swprintf_s(expectedHash, L"IB %08x", viewHash);
	Require(viewHash && overlayHas(expectedHash), "the chosen buffer retains its first bound-view hash");

	Require(viewHash == DX12HashIaBufferContentView(secondIndex->GetGPUVirtualAddress(),
		64, 0, format, 0), "the two physical buffers have equal original view hashes");
	bind(secondIndex.Get(), selectedOffset, duplicateVertex.Get());
	Require(DX12HuntShouldSkipDraw(list.Get(), true, 0, 3, 0, 0, 0),
		"the selection also suppresses another physical copy of the same buffer layout");
	record();
	Require(overlayHas(L"IB:1/1  VB:0/0"), "physical index copies do not create duplicate rows");
	for (UINT frame = 0; frame < 16; ++frame) {
		const auto transientIndex = trackedBuffer();
		bind(transientIndex.Get(), frame * 64, duplicateVertex.Get());
		record();
		DX12HuntOnPresent();
	}
	Require(overlayHas(L"IB:1/1  VB:0/0"), "rotating physical addresses keep a stable selection and row count");
	bind(differentIndex.Get(), selectedOffset);
	Require(!DX12HuntShouldSkipDraw(list.Get(), true, 0, 3, 0, 0, 0),
		"a different buffer layout is not hidden by the selection");
	record();
	DX12HuntOnPresent();
	DX12HuntOnPresent();
	Require(overlayHas(L"/2  VB:0/0") && overlayHas(expectedHash),
		"Hunting retains candidates and the current index-buffer selection across missing submissions");

	DX12HuntApplyConfiguration(1u, 0);
	DX12HuntPublishCommandList(list.Get());
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:0/1  VB:0/0"), "configured expiry removes the inactive buffer and its selection");
	DX12HuntPublishCommandList(list.Get());
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:0/1  VB:0/0"), "resubmitting a recorded list keeps its buffers active");
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:0/0  VB:0/0"), "configured expiry removes the remaining buffers");

	DX12HuntApplyConfiguration(1u);
	bind(firstIndex.Get(), 0);
	record();
	bind(differentIndex.Get(), 0);
	record();
	Require(overlayHas(L"IB:0/2  VB:0/0"), "new candidates start with no selection");
	DX12HuntPreviousIB();
	Require(overlayHas(L"IB:2/2  VB:0/0"), "previous selects the last index buffer when unselected");
	DX12HuntNextIB();
	Require(overlayHas(L"IB:1/2  VB:0/0"), "next wraps from the last index buffer to the first");
	DX12HuntPreviousIB();
	Require(overlayHas(L"IB:2/2  VB:0/0"), "previous wraps from the first index buffer to the last");
	DX12HuntNextVB();
	bind(firstIndex.Get(), 0);
	record();
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:2/2  VB:1/1"),
		"simultaneous multi-target hunting retains prior categories and deduplicates vertex slots");
	Require(DX12HuntShouldSkipDraw(list.Get(), true, 0, 3, 0, 0, 0),
		"the selected vertex/index candidates still suppress matching draws");
	DX12HuntResetSelection();
	Require(overlayHas(L"IB:0/0  VB:0/0"), "done hunting clears all IA candidates");
	DX12HuntPreviousIB();
	bind(firstIndex.Get(), 0);
	record();
	bind(differentIndex.Get(), 0);
	record();
	DX12HuntOnPresent();
	Require(overlayHas(L"IB:2/2  VB:0/0"), "reverse from a cold search selects the last candidate");
	DX12HuntResetSelection();
	Require(overlayHas(L"IB:0/0  VB:0/0"), "done hunting clears the IA candidates");
	DX12HuntUnregisterCommandList(list.Get());
	DX12CommandListRuntime::Unregister(list.Get());
	DX12HuntApplyConfiguration(2u);
}

void TestProfilingStageOverview()
{
	const DX12ProfilingRow rows[] = {
		{"Api.DrawInstanced", 1, 600, 600},
		{"Api.DrawIndexedInstanced", 3, 1800, 600},
		{"Api.Dispatch", 2, 3000, 1500},
	};
	DX12ProfilingWindow window;
	window.frames = 2;
	window.frameIntervalUs = 40000;
	window.lastGameFrameIntervalUs = 10000;
	char text[DX12ProfilingHud::kTextBytes] = {};
	Require(DX12ProfilingText::Format(text, sizeof(text), DX12ProfilingHud::Mode::Overview,
		window, rows, ARRAYSIZE(rows)) > 0, "format the performance overview");
	const std::string_view report(text);
	Require(report.find("GAME FPS 100.0 (10.00 ms) | window avg 50.0") != std::string_view::npos,
		"report the latest frame rate and the rate across the sampling window");
	const auto draw = report.find("Graphics draw");
	Require(draw != std::string_view::npos, "display the graphics stage before the ranked buckets");
	const auto drawRow = report.substr(draw, report.find('\n', draw) - draw);
	Require(drawRow.find("2.0") != std::string_view::npos &&
		drawRow.find("1.200") != std::string_view::npos &&
		drawRow.find("600.00") != std::string_view::npos,
		"combine indexed and non-indexed draw counts and CPU times");
}

void Write(ID3D12Resource *resource, UINT value)
{
	void *ptr = nullptr;
	D3D12_RANGE noRead = {};
	Check(resource->Map(0, &noRead, &ptr));
	memcpy(ptr, &value, sizeof(value));
	D3D12_RANGE written = {0, sizeof(value)};
	resource->Unmap(0, &written);
}

void TestStaticIaBindings(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer),
		"wrap the static IA test device");
	wrappedDevice.Attach(static_cast<ID3D12Device *>(pointer));

	auto index = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, 8);
	auto vertex = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, 8);
	Write(index.Get(), 0x00010000);
	Write(vertex.Get(), 0x12345678);
	const D3D12_INDEX_BUFFER_VIEW ib{index->GetGPUVirtualAddress(), 4, DXGI_FORMAT_R16_UINT};
	const D3D12_VERTEX_BUFFER_VIEW vb{vertex->GetGPUVirtualAddress(), 4, 4};
	const auto ibHash = DX12HashIaBufferContentView(ib.BufferLocation, ib.SizeInBytes, 0, ib.Format, 0);
	const auto vbHash = DX12HashIaBufferContentView(vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes, 0, 1);
	Require(ibHash && vbHash && ibHash != vbHash, "resolve the two original IA hashes");

	const auto iniPath = std::filesystem::current_path() /
		(L"static-ia-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	const auto load = [&](const char *extraAction, bool conflicting = false) {
		std::ofstream ini(iniPath);
		ini << "[Constants]\nglobal $visits=0\n"
			<< "[TextureOverrideIndex]\nhash=" << std::hex << ibHash << "\nib=ResourceIndex\n" << extraAction
			<< "[TextureOverrideVertex]\nhash=" << vbHash << "\nvb1=ResourceVertex\n" << extraAction;
		if (conflicting) {
			ini << "[TextureOverrideIndexB]\nhash=" << ibHash << "\nib=ResourceVertex\n"
				<< "[TextureOverrideIndexC]\nhash=" << ibHash << "\nib=ResourceIndex\n"
				<< "[TextureOverrideVertexB]\nhash=" << vbHash << "\nvb1=ResourceIndex\n"
				<< "[TextureOverrideVertexC]\nhash=" << vbHash << "\nvb1=ResourceVertex\n";
		}
		ini << "[ResourceIndex]\ntype=Buffer\nformat=R16_UINT\ndata=2 1\n"
			   "[ResourceVertex]\ntype=Buffer\nformat=R32_UINT\nstride=4\ndata=9\n";
		ini.close();
		const bool loaded = DX12ModRuntimeLoad(iniPath.c_str());
		std::filesystem::remove(iniPath);
		Require(loaded, "load the static IA fixture");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load("");

	List recording(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	Require(state != nullptr, "track the test command list");
	const D3D12_VERTEX_BUFFER_VIEW views[]{vb, vb};
	recording.list->IASetIndexBuffer(&ib);
	recording.list->IASetVertexBuffers(0, 2, views);
	auto &ia = state->ia;
	Require(ia.indexBufferStaticReplaced && ia.indexBuffer.BufferLocation != ib.BufferLocation,
		"pure index override redirects the bound IB");
	Require(ia.vertexBufferStaticReplacedMask == (1u << 1) &&
		ia.vertexBuffers[1].BufferLocation != vb.BufferLocation &&
		ia.vertexBuffers[0].BufferLocation == vb.BufferLocation,
		"pure vertex override redirects only its declared slot");

	static std::atomic<bool> replacementDestroyed{false};
	replacementDestroyed.store(false);
	{
		const auto replacement = std::find_if(gLoadedResources.begin(), gLoadedResources.end(),
			[&](const auto &item) { return item.second.resource &&
				item.second.resource->GetGPUVirtualAddress() == ia.indexBuffer.BufferLocation; });
		Require(replacement != gLoadedResources.end(), "locate the bound replacement IB");
		ComPtr<ID3DDestructionNotifier> notifier;
		Check(replacement->second.resource->QueryInterface(IID_PPV_ARGS(&notifier)));
		UINT callback = 0;
		Check(notifier->RegisterDestructionCallback([](void *) { replacementDestroyed.store(true); },
			nullptr, &callback));
	}
	load("handling=skip\n");
	recording.list->IASetVertexBuffers(0, 1, &vb);
	Require(!ia.indexBufferStaticReplaced && ia.indexBuffer.BufferLocation == ib.BufferLocation &&
		!ia.vertexBufferStaticReplacedMask && ia.vertexBuffers[1].BufferLocation == vb.BufferLocation,
		"an unrelated slot bind after reload restores both old-generation bindings");
	load("");
	recording.list->IASetIndexBuffer(&ib);
	recording.list->IASetVertexBuffers(0, 2, views);
	Require(ia.indexBufferStaticReplaced && ia.vertexBufferStaticReplacedMask == (1u << 1),
		"the new configuration redirects both bindings again");
	// Publish rewritten contents through the same tracker used for game buffers.
	const UINT rewrittenIndex = 0x00020000;
	const UINT rewrittenVertex = 0x87654321;
	Write(index.Get(), rewrittenIndex);
	Write(vertex.Get(), rewrittenVertex);
	DX12CacheBufferContentRange(DX12WrapperRuntimeUtils::UnwrapResource(index.Get()),
		0, &rewrittenIndex, sizeof(rewrittenIndex));
	DX12CacheBufferContentRange(DX12WrapperRuntimeUtils::UnwrapResource(vertex.Get()),
		0, &rewrittenVertex, sizeof(rewrittenVertex));
	DX12WrapperRuntimeUtils::DrawIndexedInstanced(native, 2, 1, 0, 0, 0,
		[](ID3D12GraphicsCommandList *, UINT, UINT, UINT, INT, UINT) {},
		DX12HotPathState::HookWorkFlags);
	Require(!ia.indexBufferStaticReplaced && ia.indexBuffer.BufferLocation == ib.BufferLocation &&
		!ia.vertexBufferStaticReplacedMask && ia.vertexBuffers[1].BufferLocation == vb.BufferLocation,
		"draw-time stale check restores the original views");

	load("handling=skip\n");
	Require(!DX12HasStaticIaReplacements(), "draw-dependent overrides stay out of the bind-time table");
	load("$visits=$visits+1\n");
	Require(!DX12HasStaticIaReplacements(), "variable assignments require the original draw-time match");
	load("ResourceSaved=reference ResourceIndex\n");
	Require(!DX12HasStaticIaReplacements(), "resource assignments require the original draw-time match");
	load("match_indexed_draw=1\n");
	Require(!DX12HasStaticIaReplacements(), "an incomplete indexed-draw selector cannot become unconditional");
	load("", true);
	Require(!DX12HasStaticIaReplacements(), "a third section cannot revive an ambiguous IB or VB replacement");
	Check(recording.list->Close());
	const auto uploadDrainQueue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	DX12UploadChannelWaitOnQueue(uploadDrainQueue.Get());
	Drain(device, uploadDrainQueue.Get());
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	Require(!replacementDestroyed.load(), "a closed recording retains the replacement IB across reload");
	Check(recording.allocator->Reset());
	Require(replacementDestroyed.load(), "resetting the allocator releases the retired replacement IB");
}

bool HasValue(ID3D12Resource *target, UINT value)
{
	const uint8_t *bytes = nullptr;
	size_t size = 0;
	return DX12TryGetBufferContent(target->GetGPUVirtualAddress(), sizeof(value), &bytes, &size) &&
		size >= sizeof(value) && !memcmp(bytes, &value, sizeof(value));
}

void TestReadback(ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type)
{
	auto queue = Queue(device, type);
	auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	auto target = Buffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT));
	auto desc = target->GetDesc();
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	RecordResource(target.Get(), &desc, &heap, nullptr, D3D12_RESOURCE_STATE_COPY_DEST);

	List a(device, type), b(device, type);
	Write(upload.Get(), 17);
	a.list->CopyBufferRegion(target.Get(), 0, upload.Get(), 0, 4);
	DX12ReadbackRecordBuffer(a.list.Get(), target.Get(), 0, upload.Get(), 0, 4);
	Check(a.list->Close());
	Check(b.list->Close());
	b.Submit(queue.Get());
	Require(!DX12ReadbackAwaitingPublication(), "unrelated list consumed a capture");
	a.Submit(queue.Get());
	Drain(device, queue.Get());
	DX12ReadbackPublishReady();
	Require(HasValue(target.Get(), 17), "buffer snapshot value");

	Write(upload.Get(), 23);
	a.Submit(queue.Get());
	Require(!HasValue(target.Get(), 17), "old cached value visible during a queued write");
	Drain(device, queue.Get());
	Write(upload.Get(), 42);
	a.Submit(queue.Get());
	Drain(device, queue.Get());
	// Reset may occur before the CPU worker reads the old recording.
	DX12ReadbackForgetRecording(a.list.Get());
	Check(a.allocator->Reset());
	Check(a.list->Reset(a.allocator.Get(), nullptr));
	Write(upload.Get(), 99);
	a.list->CopyBufferRegion(target.Get(), 0, upload.Get(), 0, 4);
	DX12ReadbackRecordBuffer(a.list.Get(), target.Get(), 0, upload.Get(), 0, 4);
	Check(a.list->Close());
	DX12ReadbackPublishReady();
	Require(HasValue(target.Get(), 42), "repeat/reset aliased the previous readback");
	DX12ReadbackForgetRecording(a.list.Get());
	b.Submit(queue.Get());
	Require(!DX12ReadbackAwaitingPublication(), "discarded recording published");
	Drain(device, queue.Get());
	DX12InvalidateBufferContent(target.Get());

	if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
		constexpr size_t kPageBytes = 4096;
		constexpr size_t kTotalBytes = kPageBytes * 2;
		const auto multiPage = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, kTotalBytes);
		const auto multiDesc = multiPage->GetDesc();
		D3D12_HEAP_PROPERTIES uploadHeap = {};
		uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		RecordResource(multiPage.Get(), &multiDesc, &uploadHeap, nullptr, D3D12_RESOURCE_STATE_GENERIC_READ);

		std::vector<uint8_t> initial(kTotalBytes);
		for (size_t i = 0; i < kTotalBytes; ++i)
			initial[i] = static_cast<uint8_t>((i * 131u + 7u) & 0xffu);
		Require(DX12CacheBufferContentRange(multiPage.Get(), 0, initial.data(), initial.size()),
			"cache full multi-page upload buffer");
		const UINT64 gen1 = DX12GetBufferContentGenerationForResource(multiPage.Get());
		Require(gen1 != 0, "multi-page buffer content cache publishes nonzero generation");

		// Identical content must hit the L1 scratch comparison without bumping generation.
		Require(DX12CacheBufferContentRange(multiPage.Get(), 0, initial.data(), initial.size()),
			"identical multi-page rewrite succeeds");
		Require(DX12GetBufferContentGenerationForResource(multiPage.Get()) == gen1,
			"unchanged multi-page rewrite does not bump buffer content generation");

		// Cross-page sub-range edit must preserve untouched bytes on both pages and bump generation.
		std::array<uint8_t, 32> patch{};
		for (size_t i = 0; i < patch.size(); ++i)
			patch[i] = static_cast<uint8_t>(0xa0u + i);
		constexpr UINT64 kPatchOffset = kPageBytes - 16;
		Require(DX12CacheBufferContentRange(multiPage.Get(), kPatchOffset, patch.data(), patch.size()),
			"cross-page sub-range update succeeds");
		Require(DX12GetBufferContentGenerationForResource(multiPage.Get()) > gen1,
			"cross-page sub-range update bumps buffer content generation");
		std::vector<uint8_t> expected = initial;
		std::memcpy(expected.data() + kPatchOffset, patch.data(), patch.size());
		const uint8_t *cachedBytes = nullptr;
		size_t cachedSize = 0;
		Require(DX12TryGetBufferContent(multiPage->GetGPUVirtualAddress(), kTotalBytes, &cachedBytes, &cachedSize) &&
			cachedSize >= kTotalBytes && std::memcmp(cachedBytes, expected.data(), kTotalBytes) == 0,
			"cached multi-page bytes match exact full + cross-page patched contents");

		// Partial write to an uncached page keeps untouched bytes zeroed until full coverage.
		DX12InvalidateBufferContent(multiPage.Get());
		Require(DX12CacheBufferContentRange(multiPage.Get(), 100, patch.data(), patch.size()),
			"partial uncached page write succeeds");
		Require(!DX12TryGetBufferContent(multiPage->GetGPUVirtualAddress(), kTotalBytes, &cachedBytes, &cachedSize),
			"partial uncached page remains incomplete until full range is written");
		DX12InvalidateBufferContent(multiPage.Get());
	}
}

void TestQueueHandoff(ID3D12Device *device)
{
	auto copy = Queue(device, D3D12_COMMAND_LIST_TYPE_COPY);
	auto direct = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto first = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	auto next = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	auto target = Buffer(device, D3D12_HEAP_TYPE_DEFAULT, 4);
	auto desc = target->GetDesc();
	RecordResource(target.Get(), &desc, nullptr, nullptr, D3D12_RESOURCE_STATE_COPY_DEST);
	Write(first.Get(), 11);
	Write(next.Get(), 22);
	List a(device, D3D12_COMMAND_LIST_TYPE_COPY), b(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto record = [&](List &commands, ID3D12Resource *source) {
		commands.list->CopyBufferRegion(target.Get(), 0, source, 0, 4);
		DX12ReadbackRecordBuffer(commands.list.Get(), target.Get(), 0, source, 0, 4);
		Check(commands.list->Close());
	};
	record(b, next.Get());
	record(a, first.Get());
	ComPtr<ID3D12Fence> order, gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&order)));
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	a.Submit(copy.Get());
	Check(copy->Signal(order.Get(), 1));
	Check(direct->Wait(order.Get(), 1));
	Check(direct->Wait(gate.Get(), 1));
	b.Submit(direct.Get());
	Drain(device, copy.Get());
	DX12ReadbackPublishReady();
	const bool hidden = !HasValue(target.Get(), 11);
	Check(gate->Signal(1));
	Drain(device, direct.Get());
	DX12ReadbackPublishReady();
	Require(hidden && HasValue(target.Get(), 22), "cross-queue overwrite exposed stale data");
	DX12InvalidateBufferContent(target.Get());
}

enum class TextureHashAuditAdmission { Eager, Unrequested, Requested };

void TestTexture(ID3D12Device *device, bool partial, bool enhanced = false,
	TextureHashAuditAdmission admission = TextureHashAuditAdmission::Eager)
{
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List producer(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 1024);
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 8;
	desc.Height = 2;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> target;
	if (enhanced) {
		D3D12_FEATURE_DATA_D3D12_OPTIONS12 options = {};
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) ||
			!options.EnhancedBarriersSupported) {
			RecordSkip("enhanced-barrier texture readback", "adapter does not support enhanced barriers");
			return;
		}
		ComPtr<ID3D12Device10> device10;
		Check(device->QueryInterface(IID_PPV_ARGS(&device10)));
		D3D12_RESOURCE_DESC1 desc1 = {};
		desc1.Dimension = desc.Dimension;
		desc1.Width = desc.Width;
		desc1.Height = desc.Height;
		desc1.MipLevels = desc1.DepthOrArraySize = desc1.SampleDesc.Count = 1;
		desc1.Format = desc.Format;
		Check(device10->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc1,
			D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&target)));
	} else {
		Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&target)));
	}
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.pResource = target.Get();
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.pResource = upload.Get();
	device->GetCopyableFootprints(&desc, 0, 1, 0, &src.PlacedFootprint, nullptr, nullptr, nullptr);
	const UINT pitch = src.PlacedFootprint.Footprint.RowPitch;
	std::vector<BYTE> data(1024, 0xcc);
	for (UINT row = 0; row < desc.Height; ++row)
		for (UINT i = 0; i < desc.Width * 4; ++i)
			data[row * pitch + i] = static_cast<BYTE>(i + row);
	void *mapped = nullptr;
	Check(upload->Map(0, nullptr, &mapped));
	memcpy(mapped, data.data(), data.size());
	upload->Unmap(0, nullptr);
	constexpr uint32_t priorHash = 0x1234abcd;
	if (admission == TextureHashAuditAdmission::Requested)
		DX12MarkTextureHashWanted(target.Get());
	else if (admission == TextureHashAuditAdmission::Unrequested)
		DX12CacheTextureHash(target.Get(), priorHash, &desc, "audit_previous_contents");
	producer.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	DX12ReadbackRecordTextureCopy(producer.list.Get(), target.Get(), 0, 0, 0, &src, nullptr);
	if (partial) {
		// Replace the second half of each row with the first half. Hashing the
		// partial source or including row padding gives a different result.
		const D3D12_BOX half = {0, 0, 0, 4, 2, 1};
		producer.list->CopyTextureRegion(&dst, 4, 0, 0, &src, &half);
		DX12ReadbackRecordTextureCopy(producer.list.Get(), target.Get(), 4, 0, 0, &src, &half);
		for (UINT row = 0; row < desc.Height; ++row)
			memcpy(data.data() + row * pitch + 16, data.data() + row * pitch, 16);
		if (enhanced) {
			ComPtr<ID3D12GraphicsCommandList7> list7;
			Check(producer.list.As(&list7));
			D3D12_TEXTURE_BARRIER barriers[2] = {};
			auto &first = barriers[0];
			first.pResource = target.Get();
			first.SyncBefore = first.SyncAfter = D3D12_BARRIER_SYNC_ALL;
			first.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
			first.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
			first.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_DEST;
			first.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
			barriers[1] = first;
			std::swap(barriers[1].LayoutBefore, barriers[1].LayoutAfter);
			std::swap(barriers[1].AccessBefore, barriers[1].AccessAfter);
			D3D12_BARRIER_GROUP group = {};
			group.Type = D3D12_BARRIER_TYPE_TEXTURE;
			group.NumBarriers = 2;
			group.pTextureBarriers = barriers;
			DX12ReadbackForwardEnhancedBarriers(producer.list.Get(), list7.Get(), 1, &group);
		} else {
			D3D12_RESOURCE_BARRIER barriers[2] = {};
			for (auto &barrier : barriers) {
				barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				barrier.Transition.pResource = target.Get();
			}
			barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			DX12ReadbackForwardBarriers(producer.list.Get(), 2, barriers, nullptr);
		}
	}
	Check(producer.list->Close());
	if (admission == TextureHashAuditAdmission::Unrequested) {
		uint32_t actual = 0;
		Require(DX12TryGetTextureHash(target.Get(), &actual) && actual == priorHash,
			"an unsubmitted copy does not invalidate the previous texture hash");
		producer.Submit(queue.Get());
		Drain(device, queue.Get());
		DX12ReadbackPublishReady();
		Require(!DX12TryGetTextureHash(target.Get(), &actual),
			"an unrequested copy invalidates the previous hash without publishing a readback");
		return;
	}
	uint32_t expected = 0;
	Require(DX12TextureHashUtils::Texture2DTopMipHashFromRows(desc, data.data(), pitch, 32, 2,
		&expected), "expected texture hash");
	uint32_t actual = 0;
	Require(!DX12TryGetTextureHash(target.Get(), &actual), "unsubmitted texture was published");
	DX12ResourceCollectQueue::Start();
	producer.Submit(queue.Get());
	Drain(device, queue.Get());
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (std::chrono::steady_clock::now() < deadline &&
		(!DX12TryGetTextureHash(target.Get(), &actual) || expected != actual))
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	DX12ResourceCollectQueue::Stop();
	Require(actual == expected, "worker published incorrect texture hash");
	DX12InvalidateTextureHash(target.Get());
}

void TestTextureHashDemand(ID3D12Device *device)
{
	TestTexture(device, false);
	const auto bit = DX12StageGates::Bit(DX12StageGates::Gate::TextureHashEager);
	const auto original = DX12StageGates::effective.fetch_and(~bit, std::memory_order_relaxed);
	TestTexture(device, false, false, TextureHashAuditAdmission::Unrequested);
	TestTexture(device, false, false, TextureHashAuditAdmission::Requested);
	DX12StageGates::effective.store(original, std::memory_order_relaxed);
}

void TestRenderPass(ID3D12Device *device)
{
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapper = native.list;
	void *pointer = wrapper.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer),
		"render-pass wrapper");
	wrapper.Attach(static_cast<ID3D12GraphicsCommandList*>(pointer));
	ComPtr<ID3D12GraphicsCommandList4> pass;
	Check(wrapper.As(&pass));
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.Width = desc.Height = 4;
	desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	ComPtr<ID3D12Resource> texture;
	Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
	DX12MarkTextureHashWanted(texture.Get());
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = texture.Get();
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	pass->BeginRenderPass(0, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
	pass->ResourceBarrier(1, &barrier);
	pass->EndRenderPass();
	Check(pass->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	native.Submit(queue.Get());
	Drain(device, queue.Get());
	Require(!DX12ReadbackAwaitingPublication(), "injected a copy inside a render pass");
	DX12ReadbackForgetWantedTexture(texture.Get(), true);
}

void TestWrapperState(ID3D12Device *device)
{
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapped = native.list;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer),
		"command list wrapper");
	wrapped.Attach(static_cast<ID3D12GraphicsCommandList*>(pointer));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native.list.Get());
	Require(state != nullptr, "registered wrapper state");
	DX12CommandListRuntime::RememberPrimitiveTopology(state, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	wrapped->ClearState(nullptr);
	Require(state->ia.primitiveTopology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, "stale IA after ClearState");
	gHasPresentRuntimeEffect = 1;
	const auto flags = DX12HotPathState::SourceState::Capture();
	gPresentCommandListExecutedPresent = DX12RuntimeState::GetPresentCount() - 1;
	const auto original = [](ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT) {};
	DX12WrapperRuntimeUtils::DrawInstanced(native.list.Get(), state, 3, 1, 0, 0,
		original, flags.BuildHookWorkFlags());
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "Present VM missed the first draw");
	gHasPresentRuntimeEffect = 0;
	Check(wrapped->Close());
	Require(flags.NeedsRecordWork() && !flags.NeedsModDrawWork() &&
		(flags.BuildHookWorkFlags() & DX12HotPathState::FLAG_PRESENT_REPLACEMENT),
		"Present-only configuration skipped");
}

void TestTextureStagingReuse(ID3D12Device *device)
{
	using Upload = DX12DdsTextureLoadUtils;
	Require(Upload::EnsureUploadChannel(device), "texture staging channel");
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 65;
	desc.Height = 8;
	desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(1);
	UINT64 bytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, layouts.data(), nullptr, nullptr, &bytes);
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;

	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap staging test device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	const D3D12_RANGE empty = {};
	auto fill = [&](ID3D12Resource *buffer, BYTE value) {
		void *mapped = nullptr;
		Check(buffer->Map(0, &empty, &mapped));
		memset(mapped, value, static_cast<size_t>(bytes));
		buffer->Unmap(0, nullptr);
	};

	for (bool owned : {false, true}) {
		ComPtr<ID3D12Resource> texture;
		Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
		auto staging = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes);
		fill(staging.Get(), 0x34);
		auto *original = staging.Get();
		ComPtr<ID3D12Fence> gate;
		Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
		Check(Upload::s_uploadQueue->Wait(gate.Get(), 1));
		const bool submitted = Upload::ExecuteTextureUpload(device, texture.Get(), staging.Get(),
			1, layouts, owned ? bytes : 0);
		staging.Reset();
		const auto early = Upload::TryTakeTextureUpload(device, bytes);
		Check(gate->Signal(1));
		Require(submitted && !early, "incomplete upload must never be reused");
		Require(Upload::WaitUploadFence(Upload::s_uploadPendingFenceValue, 10000), "upload fence");
		Require(!Upload::TryTakeTextureUpload(device, bytes + 1), "staging size mismatch");
		Require(!Upload::TryTakeTextureUpload(wrapped.Get(), bytes), "wrapped device must allocate");
		ComPtr<ID3D12Resource> taken;
		taken.Attach(Upload::TryTakeTextureUpload(device, bytes));
		Require(taken.Get() == (owned ? original : nullptr), "private texture staging only");
		Require(!Upload::TryTakeTextureUpload(device, bytes), "staging handed out twice");
		if (owned) {
			ComPtr<ID3D12Resource> second;
			Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&second)));
			fill(taken.Get(), 0xa5);
			Require(Upload::ExecuteTextureUpload(device, second.Get(), taken.Get(), 1, layouts, bytes),
				"resubmit private staging");
			taken.Reset();
			auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
			auto back = Buffer(device, D3D12_HEAP_TYPE_READBACK, 1024);
			List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
			const D3D12_BOX corner = {64, 7, 0, 65, 8, 1};
			for (UINT i = 0; i != 2; ++i) {
				D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
				src.pResource = i ? second.Get() : texture.Get();
				src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dst.pResource = back.Get();
				dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				dst.PlacedFootprint.Offset = i * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
				dst.PlacedFootprint.Footprint = {desc.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
				copy.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &corner);
			}
			Check(copy.list->Close());
			DX12UploadChannelWaitOnQueue(queue.Get());
			copy.Submit(queue.Get());
			Drain(device, queue.Get());
			void *mapped = nullptr;
			Check(back->Map(0, nullptr, &mapped));
			const auto *pixels = static_cast<const BYTE *>(mapped);
			const bool correct = pixels[0] == 0x34 && pixels[D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT] == 0xa5;
			back->Unmap(0, &empty);
			Require(correct, "staging reuse changed texture contents");
		}
		DX12UploadChannelDrainCompleted();
		Require(!Upload::s_uploadHasInFlightResources.load() && !DX12UploadChannelHasPendingWork(),
			"staging reuse must not interfere with retirement");
		for (const auto &slot : Upload::s_uploadSlots)
			Require(!slot.privateTextureUploadBytes && !slot.inFlightSrc && !slot.inFlightDst,
				"retired slot still marked reusable");
	}
}

void TestUploadFailure(ID3D12Device *device)
{
	using Upload = DX12DdsTextureLoadUtils;
	auto texture = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
	auto staging = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	Upload::UploadChannelSlot slot;
	Require(Upload::FinishUploadLocked(slot, texture.Get(), staging.Get(), 1, S_OK),
		"successful upload publication");
	slot.privateTextureUploadBytes = 256;
	Require(!Upload::FinishUploadLocked(slot, texture.Get(), staging.Get(), 2, E_FAIL) &&
		Upload::s_uploadPendingFenceValue == 1 && slot.busyUntilFence == 2 && !slot.privateTextureUploadBytes,
		"failed signal advertised or released its slot");
	texture.Reset();
	staging.Reset();
	Require(slot.unfencedTexture && slot.unfencedUpload &&
		slot.unfencedTexture->GetDesc().Width == 256, "unfenced operands released");
	slot.ReleaseUnfencedResources();
	Upload::s_uploadHasPending.store(false);
}

void TestBarrierGroups(ID3D12Device *device)
{
	auto raw = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
	ComPtr<ID3D12Resource> wrapped = raw;
	void *result = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12ResourceResult(__uuidof(ID3D12Resource), &result), "wrapped resource");
	wrapped.Attach(static_cast<ID3D12Resource*>(result));
	D3D12_BUFFER_BARRIER barriers[2] = {};
	barriers[0].pResource = barriers[1].pResource = raw.Get();
	D3D12_BARRIER_GROUP groups[2] = {};
	groups[0].Type = D3D12_BARRIER_TYPE_GLOBAL;
	D3D12_GLOBAL_BARRIER global = {};
	groups[0].NumBarriers = 1;
	groups[0].pGlobalBarriers = &global;
	groups[1].Type = D3D12_BARRIER_TYPE_BUFFER;
	groups[1].NumBarriers = 2;
	groups[1].pBufferBarriers = barriers;
	std::vector<D3D12_BARRIER_GROUP> storage;
	std::vector<std::vector<D3D12_TEXTURE_BARRIER>> textures;
	std::vector<std::vector<D3D12_BUFFER_BARRIER>> buffers;
	const D3D12_BARRIER_GROUP *effective = nullptr;
	DX12WrapperRuntimeUtils::UnwrapBarrierGroups(groups, 2, &storage, &textures, &buffers, &effective);
	Require(effective == groups && !storage.capacity() && !textures.capacity() && !buffers.capacity(),
		"allocated for native/global barriers");
	barriers[1].pResource = wrapped.Get();
	DX12WrapperRuntimeUtils::UnwrapBarrierGroups(groups, 2, &storage, &textures, &buffers, &effective);
	Require(effective != groups && effective[1].pBufferBarriers[1].pResource == raw.Get() &&
		effective[0].pGlobalBarriers == &global && barriers[1].pResource == wrapped.Get(),
		"mixed barrier unwrapping");
}

#include "analysis_resource_lifetime.inc"
#include "barrier_recording_profile.inc"

void TestFrameAnalysisCaptureDefaults()
{
	using namespace DX12AnalysisOptions;
	Reset(81, {Depth, false});
	const auto draw = [](unsigned id, unsigned options) {
		Call call;
		Call::Bind(81, id, false);
		if (options)
			Call::Trigger(options);
	};
	draw(1, 0);
	draw(2, Persist | DefaultOptions);
	draw(3, Ib | Binary);
	draw(4, 0);
	draw(5, Persist | Depth);
	const auto capture = Snapshot();
	Require(!capture.settings.dumpMipmaps && capture.Options(1, 0) == Depth &&
		capture.Options(2, 0) == DefaultOptions && capture.Options(3, 0) == (Ib | Binary) &&
		capture.Options(4, 0) == DefaultOptions && capture.Options(5, 0) == Depth &&
		capture.masks[0].size() == 3, "global defaults, persistent all, one-shot and return to inherited defaults");
	{
		Call stale;
		Call::Bind(81, 6, false);
		Reset(82, {Srv, true});
		Call::Trigger(Persist | Ib);
	}
	const auto next = Snapshot();
	Require(capture.Options(7, 0) == Depth && next.settings.dumpMipmaps && next.Options(6, 0) == Srv &&
		next.masks[0].empty(), "the next capture keeps its own settings across a late recording");
	Reset(0);
}

void TestFrameAnalysisDumpHash()
{
	const uint16_t indices[] = {0, 1, 2};
	DumpTask task;
	auto &desc = task.desc;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = task.copyBytes = sizeof(indices);
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	const auto hash = [&](const auto &data) { return DX12ResourceDumpFileWriter::HashDumpTaskData(task, data); };
	constexpr uint32_t original = 0xe6b58e2d;
	Require(hash(indices) == original, "zero-padded F8 index buffer hash changed");

	using Desc = D3D12_RESOURCE_DESC;
	auto *bytes = reinterpret_cast<unsigned char *>(&desc);
	constexpr size_t dimensionEnd = offsetof(Desc, Dimension) + sizeof(desc.Dimension);
	constexpr size_t flagsEnd = offsetof(Desc, Flags) + sizeof(desc.Flags);
	std::fill(bytes + dimensionEnd, bytes + offsetof(Desc, Alignment), 0x5a);
	std::fill(bytes + flagsEnd, bytes + sizeof(Desc), 0xa5);
	Require(hash(indices) == original, "F8 file hash includes resource descriptor padding");
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	Require(hash(indices) != original, "F8 file hash omitted resource flags");
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	++task.sourceOffset;
	Require(hash(indices) != original, "F8 file hash omitted source offset");
	task.sourceOffset = 0;
	const uint16_t changed[] = {0, 2, 1};
	Require(hash(changed) != original, "F8 file hash omitted index bytes");
}

void TestFrameAnalysisDdsArray(ID3D12Device *device)
{
	// WARP supplies the same placed footprints used by capture. Tag each
	// compressed row separately so padding, mip and face order are observable.
	DumpTask task;
	task.isTexture = task.hasContentHash = true;
	task.contentHash = 1;
	auto &desc = task.desc;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = desc.Height = 8;
	desc.DepthOrArraySize = 12;
	desc.MipLevels = 3;
	desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_BC1_TYPELESS;
	const UINT count = desc.DepthOrArraySize * desc.MipLevels;
	task.textureLayouts.resize(count);
	task.textureRows.resize(count);
	task.textureRowSizes.resize(count);
	device->GetCopyableFootprints(&desc, 0, count, 0, task.textureLayouts.data(),
		task.textureRows.data(), task.textureRowSizes.data(), &task.copyBytes);
	Require(task.copyBytes && task.copyBytes < 65536, "valid BC cube array footprints");
	std::vector<uint8_t> mapped(static_cast<size_t>(task.copyBytes), 0xcd);
	for (UINT i = 0; i < count; ++i) {
		auto &layout = task.textureLayouts[i];
		for (UINT y = 0; y < task.textureRows[i]; ++y)
			memset(mapped.data() + layout.Offset + y * layout.Footprint.RowPitch, i * 3 + y, task.textureRowSizes[i]);
	}
	task.binding.hasDescriptor = true;
	task.binding.descriptor.hasSrvDesc = true;
	task.binding.descriptor.viewFormat = DXGI_FORMAT_BC1_UNORM;
	task.binding.descriptor.srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	auto cube = task;
	cube.binding.descriptor.srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
	cube.binding.descriptor.viewFormat = DXGI_FORMAT_BC1_UNORM_SRGB;
	const auto dir = std::filesystem::absolute(L"dds-array-" + std::to_wstring(GetCurrentProcessId()));
	Require(std::filesystem::create_directory(dir), "create isolated DDS audit directory");
	using Writer = DX12ResourceDumpFileWriter;
	Writer::TextViews textViews;
	Writer::WriteMappedBindings(dir.c_str(), task, {&cube}, mapped.data(), textViews);
	auto verify = [&](const DumpTask &view, UINT items, UINT levels, bool cubemap) {
		DirectX::ScratchImage decoded;
		const auto path = dir / view.primaryFile;
		Require(!view.primaryFile.empty() && SUCCEEDED(DirectX::LoadFromDDSFile(path.c_str(),
			DirectX::DDS_FLAGS_NONE, nullptr, decoded)), "reload F8 DDS with DirectXTex");
		const auto &metadata = decoded.GetMetadata();
		Require(metadata.arraySize == items && metadata.mipLevels == levels && metadata.IsCubemap() == cubemap &&
			metadata.format == view.binding.descriptor.viewFormat, "each alias preserves its dimensions and typed format");
		for (UINT item = 0; item < items; ++item) {
			for (UINT mip = 0; mip < levels; ++mip) {
				const UINT i = item * desc.MipLevels + mip;
				const auto *img = decoded.GetImage(mip, item, 0);
				Require(img && img->rowPitch == task.textureRowSizes[i] && img->slicePitch == img->rowPitch * task.textureRows[i],
					"exact BC block layout");
				for (UINT y = 0; y < task.textureRows[i]; ++y)
					Require(!memcmp(img->pixels + y * img->rowPitch, mapped.data() + task.textureLayouts[i].Offset +
						y * task.textureLayouts[i].Footprint.RowPitch, img->rowPitch), "DDS mip and array row bytes");
			}
		}
	};
	verify(task, 12, 3, false);
	verify(cube, 12, 3, true);
	Require(task.primaryFile != cube.primaryFile, "array and typed cube views use separate DDS files");
	const auto full = task.primaryFile;
	const auto fullHash = Writer::HashDumpTaskData(task, mapped.data());
	task.dumpMipmaps = false;
	const auto topHash = Writer::HashDumpTaskData(task, mapped.data());
	mapped[task.textureLayouts.back().Offset] ^= 0xff;
	Require(Writer::HashDumpTaskData(task, mapped.data()) == topHash &&
		Writer::HashDumpTaskData(cube, mapped.data()) != fullHash, "only full captures include lower mip changes");
	Writer::WriteMappedBindings(dir.c_str(), task, {}, mapped.data(), textViews);
	verify(task, 1, 1, false);
	Require(task.primaryFile != full, "top and full captures use distinct files");
	cube.copyBytes = cube.textureLayouts.back().Offset;
	const auto truncated = dir / L"truncated.dds";
	Require(!Writer::WritePrimaryFile(truncated.c_str(), cube, mapped.data()) && !std::filesystem::exists(truncated),
		"an incomplete last mip discards the partial DDS");
	for (const auto &name : {full, cube.primaryFile, task.primaryFile})
		std::filesystem::remove(dir / name);
	std::filesystem::remove(dir);
}

template<class Queue>
void TestCollectorRestart()
{
	std::atomic<bool> start{false};
	const auto cycle = [&] {
		start.wait(false);
		for (unsigned i = 0; i < 32; ++i) {
			Queue::Start();
			std::this_thread::yield();
			Queue::Stop();
		}
	};
	std::jthread first(cycle), second(cycle);
	start.store(true);
	start.notify_all();
	first.join();
	second.join();
	Queue::Start();
	Require(Queue::started.load(), "collector restarts after concurrent stop requests");
	Queue::Stop();
	Require(!Queue::started.load() && !Queue::worker.joinable(), "collector joins its final worker");
}

void TestAsyncBarrierCollect(ID3D12Device *device)
{
	TestFrameAnalysisCaptureDefaults();
	TestFrameAnalysisDumpHash();
	TestFrameAnalysisDdsArray(device);
	TestAnalysisResourceLifetime(device);
	const auto a = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
	const auto b = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
	const auto aDesc = a->GetDesc();
	const auto bDesc = b->GetDesc();
	RecordResource(a.Get(), &aDesc, nullptr, nullptr, D3D12_RESOURCE_STATE_COPY_DEST);
	RecordResource(b.Get(), &bDesc, nullptr, nullptr, D3D12_RESOURCE_STATE_COPY_DEST);
	const auto references = [](ID3D12Resource *resource) {
		const ULONG count = resource->AddRef();
		resource->Release();
		return count;
	};
	const ULONG aRefs = references(a.Get());
	const ULONG bRefs = references(b.Get());
	constexpr UINT all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	D3D12_RESOURCE_BARRIER barriers[6]{};
	barriers[0].Transition = {a.Get(), all, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
	barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barriers[1].UAV.pResource = a.Get();
	barriers[2].Transition = {a.Get(), all, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
	barriers[3].Transition = {b.Get(), all, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
	barriers[4].Transition = {a.Get(), all, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
	barriers[5].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
	barriers[5].Aliasing = {a.Get(), b.Get()};

	DX12ResourceCollectQueue::Start();
	const UINT64 before = DX12ResourceCollectQueue::LastSubmittedSequence();
	const bool ignored = DX12ResourceCollectQueue::EnqueueResourceBarriers(1, &barriers[1], "test_uav");
	const UINT64 afterIgnored = DX12ResourceCollectQueue::LastSubmittedSequence();
	const bool queued = DX12ResourceCollectQueue::EnqueueResourceBarriers(6, barriers, "test_transitions");
	DX12ResourceCollectQueue::DrainForSnapshot("test_transitions");
	DX12ResourceCollectQueue::Stop();
	Require(ignored && before == afterIgnored && queued, "only resource-state transitions need a queue task");
	const auto expectState = [](ID3D12Resource *resource, D3D12_RESOURCE_STATES expected) {
		D3D12_RESOURCE_STATES state{};
		bool known = false, fromBarrier = false;
		Require(DX12GetResourceCurrentState(resource, &state, &known, &fromBarrier) &&
			known && fromBarrier && state == expected, "async barrier state preserves transition order");
	};
	expectState(a.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
	expectState(b.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
	Require(references(a.Get()) == aRefs && references(b.Get()) == bRefs,
		"balanced references for adjacent and separated transitions to the same resource");
}

void TestControllerFrameDispatch(IDXGISwapChain1 *chain)
{
	using Source = RecordedControllers;
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"xinput-", "create XInput fixture");
	const auto root = dir / L"main.ini";
	std::ofstream(root) << "[Constants]\nglobal $held=3\nglobal $count=0\n[Hunting]\ntoggle_hunting=XB2_START\n"
		"[KeyHold]\ntype=hold\nkey=XB2_A\n$held=7\n[KeyEvent]\nkey=XB2_B\nrun=CommandListCount\n"
		"[CommandListCount]\n$count=$count+1\n";
	Source::hardware = {};
	Source::reads = {};
	auto &port = Source::hardware.slots[1];
	port.connected = true;
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_START;
	Require(!DX12HuntIsEnabled() && DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr,
		DX12ModLoadReason::Initial, Source::Read), "load controller-only overrides with recorded hardware input");
	DX12HotPathState::Update();
	Require(DX12HotPathState::skipAll != 0 && Source::reads == std::array<unsigned,4>{0,1,0,0},
		"key-only config uses lightweight Present and probes only bound ports");
	Source::reads = {};
	const auto now = (GetTickCount64() / 4000 * 4 + 5) * 1000;
	auto sample = [&](ULONGLONG tick) {
		return DX12UiActions::PollKeyboard([](int) { return false; }, tick);
	};
	auto initial = sample(now);
	Require(!DX12UiActions::Consume() && !DX12HuntIsEnabled(), "installation cannot trigger a held controller chord");
	DX12ModProcessIdleFrameKeys(nullptr, initial);
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B;
	auto pressed = sample(now + 10);
	// Change the physical source between consumers; Mod sees the sample that
	// was read alongside the UI keys, even on a keyboard/controller-only mod.
	port.state.Gamepad.wButtons = 0;
	DX12ModProcessIdleFrameKeys(nullptr, pressed);
	Vm::State vm;
	Require(vm.Evaluate(L"$held") == 7 && vm.Evaluate(L"$count") == 1 &&
		Source::reads == std::array<unsigned,4>{0,2,0,0}, "one port read shared across UI and idle Mod actions");
	port.connected = false;
	DX12ModBeginFrame(nullptr, sample(now + 20));
	Require(vm.Evaluate(L"$held") == 3 && vm.Evaluate(L"$count") == 1, "lost controller releases hold on normal frame");
	port.connected = true;
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_START;
	sample(now + 4000);
	Require(DX12UiActions::Consume() && DX12HuntIsEnabled(), "controller reconnect toggles Hunting through UI dispatch");
	sample(now + 4010);
	Require(!DX12UiActions::Consume(), "held controller toggle fires once");
	port.state.Gamepad.wButtons = 0;
	sample(now + 4020);
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_START;
	sample(now + 4030);
	Require(DX12UiActions::Consume() && !DX12HuntIsEnabled(), "release and repress restores Hunting state");
	port.state.Gamepad.wButtons = 0;
	Check(chain->Present(0, 0));
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B;
	const auto before = Source::reads[1];
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 7 && vm.Evaluate(L"$count") == 2 && Source::reads[1] == before + 1,
		"wrapped WARP Present delivers controller-only hold and command list");
	port.connected = false;
	DXGI_PRESENT_PARAMETERS parameters{};
	Check(chain->Present1(0, DXGI_PRESENT_TEST, &parameters));
	Require(vm.Evaluate(L"$held") == 7 && Source::reads[1] == before + 1, "test Present1 does not consume input");
	Check(chain->Present1(0, 0, &parameters));
	Require(vm.Evaluate(L"$held") == 3 && Source::reads[1] == before + 2, "wrapped Present1 releases disconnected hold");
	std::ofstream(root) << "[Constants]\nglobal $held=5\n";
	Source::reads = {};
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read),
		"reload without controller bindings using the same reader");
	DX12ModProcessIdleFrameKeys(nullptr, sample(now + 8000));
	Require(Source::reads == std::array<unsigned,4>{} && vm.Evaluate(L"$held") == 5, "removed bindings stop polling");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
	Vm::ClearGlobals();
}

void TestForegroundFrameInput(IDXGISwapChain1 *chain)
{
	using Window = migoto::tests::InputTestWindow;
	using Source = RecordedControllers;
	using Vm = MigotoCommandVmUtils;
	Window window;
	Require(window.Valid(), "create native hidden foreground window");
	const auto dir = CreateAuditFixtureDirectory(L"focus-", "create foreground config directory");
	const auto root = dir / L"main.ini";
	const auto include = dir / L"settings.ini";
	Source::hardware = {};
	auto &port = Source::hardware.slots[1];
	port.connected = true;
	auto load = [&](const char *system, const char *included, bool expectWarning = false) {
		std::ofstream(include) << "[System]\n" << included;
		std::ofstream(root) << "[Include]\ninclude=settings.ini\n[System]\n" << system
			<< "[Constants]\nglobal $focus=2\nglobal $allow=1\n"
			"[Hunting]\nanalyse_frame=XB2_X\n[KeyFocus]\nkey=XB2_A\ntype=hold\n$focus=8\ntransition=1000000\n";
		bool warnings = false;
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, nullptr, DX12ModLoadReason::UserReload, Source::Read),
			"publish foreground policy with bindings");
		Require(warnings == expectWarning, "diagnose invalid foreground check at load");
	};
	unsigned keysRead = 0;
	auto poll = [&](migoto::InputWindowSource source) {
		return DX12UiActions::PollKeyboard([&](int) { ++keysRead; return false; }, GetTickCount64(), source);
	};
	Vm::State vm;
	load("check_foreground_window=$allow\n", "", true);
	Require(poll(Window::Absent()).has_value(), "early foreground setting rejects a declared Mod variable");
	keysRead = 0;
	load("check_foreground_window=0\n", "check_foreground_window=(2 > 1)\nadditional_foreground_window=Bunny Input Audit\n");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_X;
	Source::reads = {};
	auto blocked = poll(Window::Absent());
	DX12ModProcessIdleFrameKeys(nullptr, blocked);
	Require(!blocked && !keysRead && !Source::reads[1] && !DX12UiActions::PendingActions && gKeyFrame.pending.empty(),
		"blocked foreground skips keyboard, XInput, UI and idle Mod dispatch");
	auto accepted = poll(Window::Own());
	DX12ModProcessIdleFrameKeys(nullptr, accepted);
	Require(accepted && Source::reads[1] == 1 && keysRead && gKeyFrame.pending.at(L"$focus").target == 8 &&
		InterlockedExchange64(&DX12UiActions::PendingActions, 0) == static_cast<LONG64>(DX12UiActionBits::FrameAnalysis),
		"own process accepts both UI and Mod press on one sample");
	gKeyFrame.pending.at(L"$focus").activation_time = GetTickCount64() - 1000001;
	port.state.Gamepad.wButtons = 0;
	Require(window.Rename(L"bunny input audit"), "set mismatched title case");
	const auto before = keysRead;
	const auto settings = dir / L"d3dx_user.ini";
	HANDLE exclusive = CreateFileW(settings.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(exclusive != INVALID_HANDLE_VALUE, "hold user settings exclusively for a failed reload");
	const bool reloaded = DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read);
	CloseHandle(exclusive);
	std::filesystem::remove(settings);
	Require(!reloaded, "locked settings abort foreground policy reload");
	DX12ModBeginFrame(nullptr, poll(Window::Foreign()));
	Require(Source::reads[1] == 1 && keysRead == before && vm.Evaluate(L"$focus") == 8 &&
		gKeyFrame.saves.size() == 1 && gKeyFrame.pending.empty(),
		"normal background frame completes transition without manufacturing a release");
	Require(window.Rename(L"Bunny Input Audit"), "restore title case");
	DX12ModProcessIdleFrameKeys(nullptr, poll(Window::Foreign()));
	Require(Source::reads[1] == 2 && vm.Evaluate(L"$focus") == 2 && gKeyFrame.saves.empty(),
		"matching additional window resumes and observes physical release");
	load("check_foreground_window=true\n", "");
	Require(poll(Window::Foreign()).has_value(), "reloading without a title retains the configured additional window");
	const std::wstring longTitle(MAX_PATH, L'T');
	const std::string titleConfig = "check_foreground_window=1\nadditional_foreground_window=" + std::string(MAX_PATH, 'T') + "\n";
	load(titleConfig.c_str(), "", true);
	Require(window.Rename(longTitle.c_str()) && !poll(Window::Foreign()), "long title is not a prefix match");
	Require(window.Rename(longTitle.substr(1).c_str()) && poll(Window::Foreign()).has_value(),
		"configured title uses DX11's MAX_PATH minus one bound");
	load("check_foreground_window=invalid\n", "", true);
	const auto queries = Window::queries;
	Require(poll(Window::Absent()).has_value() && Window::queries == queries,
		"invalid foreground check defaults to off without querying Win32");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(gKeyFrame.saves.size() == 1, "wrapped Present dispatches with foreground check disabled");
	load("check_foreground_window=true\nadditional_foreground_window=Bunny Unused Audit Window\n", "");
	// The filter's two answers are injected here, so this part of the case does not
	// depend on the desktop. The wrapped Present1 below is the production path and
	// still polls the real foreground window, so it is guarded on that premise and
	// recorded as skipped when the desktop does not provide it.
	Require(poll(Window::Own()).has_value(),
		"own foreground process passes the native foreground filter");
	Require(!poll(Window::Foreign()).has_value(),
		"foreign foreground process with a mismatched title is filtered");
	Source::reads = {};
	DXGI_PRESENT_PARAMETERS args{};
	// The assertion below only holds while the production filter blocks input, which
	// for this policy means the desktop foreground window is not ours. Ask the filter
	// itself: a true answer means the desktop would let this process read keys, and
	// then the wrapped Present1 below would legitimately accept them.
	const bool desktopHonoursFilter =
		migoto::ForegroundAllowsInput(true, L"Bunny Unused Audit Window", migoto::InputWindowSource{});
	if (!desktopHonoursFilter) {
		Check(chain->Present1(0, 0, &args));
		Require(!Source::reads[1] && gKeyFrame.saves.empty(), "wrapped Present1 respects the native foreground filter");
	} else {
		RecordSkip("TestForegroundFrameInput(present1)", "ProcessOwnsForeground");
	}
	port.state.Gamepad.wButtons = 0;
	std::ofstream(root) << "[Input]\ninput=off\ninput_disable_mode=all\ntoggle_input=XB2_START\n"
		"[Constants]\nglobal $held=2\n[KeyHeld]\nkey=XB2_A\ntype=hold\n$held=8\n";
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	auto stale = DX12UiActions::PollKeyboard([](int) { return false; }, GetTickCount64(), Window::Own());
	Require(stale.has_value(), "capture a controller press under the old policy");
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read),
		"publish controller input toggle and hold");
	DX12ModProcessIdleFrameKeys(nullptr, stale);
	Require(vm.Evaluate(L"$held") == 2, "an old frame sample cannot activate bindings published by reload");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 8, "runtime enable survives config reload requesting initial off");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_START;
	Check(chain->Present1(0, 0, &args));
	port.state.Gamepad.wButtons = 0;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 8, "all mode defers hold release across wrapped presentations");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_START;
	Check(chain->Present1(0, DXGI_PRESENT_TEST, &args));
	Require(vm.Evaluate(L"$held") == 8, "test presentation does not consume the privileged toggle");
	Check(chain->Present1(0, 0, &args));
	Require(vm.Evaluate(L"$held") == 2, "controller toggle resumes delayed hold release on Present1");
	std::ofstream(root) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr), "uninstall foreground controller reader");
	std::filesystem::remove(include);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestKeyStaticSettings()
{
	using Keys = Bunny::MigotoKeyBindingUtils;
	const auto dir = CreateAuditFixtureDirectory(L"key-settings-", "create static Key settings fixture");
	const auto root = dir / L"main.ini";
	const auto mod = dir / L"keys.ini";
	std::ofstream(root) << "[Constants]\nglobal $unit=1000\n[Include]\ninclude=keys.ini\n";
	std::ofstream(mod) << "namespace=keys\n[Constants]\nglobal $unit=10\nglobal $sync=0\n$unit=90\n$sync=1\n"
		"[KeyFade]\nkey=H\ntype=hold\ntype=toggle\ndelay=\ndelay=$UNIT\nrelease_delay=$unit*2\n"
		"transition=$unit*4\ntransition=0\ntransition_type=linear\ntransition_type=cosine\n"
		"release_transition=$unit*8\nrelease_transition_type=cosine\nrelease_transition_type=linear\nx0=8\n"
		"[KeyStep]\nkey=C\ntype=cycle\nsmart=$sync\nwrap=$sync\ny0=0,1\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr), "load namespaced Key timing and cycle settings");
	MigotoCommandVmUtils::State vm;
	auto frame = [&](ULONGLONG tick, int pressed) {
		Keys::ProcessBindings(gKeyBindings, gKeyFrame, [pressed](int key) { return key == pressed; }, {},
			[](const std::wstring &name, bool post) { DX12CommandListExecutor::RunKeyCommandPhase(name, post); },
			[tick] { return tick; });
	};
	frame(100, 'H');
	frame(109, 'H');
	Require(gKeyFrame.pending.empty() && vm.Evaluate(L"$unit", L"keys") == 90, "Constants ran after Key settings were read");
	frame(110, 'H');
	frame(120, 'H');
	Require(vm.Evaluate(L"x0") == 2, "first nonempty delay and linear fade use the local declaration");
	frame(150, 'H');
	frame(160, 0);
	frame(179, 0);
	Require(vm.Evaluate(L"x0") == 8 && !gKeyFrame.saves.empty(), "hold stays active until its release deadline");
	frame(180, 0);
	frame(200, 0);
	Require(std::abs(vm.Evaluate(L"x0") - 6.828427) < 1e-5, "first release curve at one quarter of the declared duration");
	frame(260, 0);
	Require(vm.Evaluate(L"x0") == 0 && gKeyFrame.pending.empty() && gKeyFrame.saves.empty(), "completed release retires the hold");
	auto step = [&](ULONGLONG tick) {
		frame(tick, 'C');
		frame(tick + 1, 0);
		return vm.Evaluate(L"y0");
	};
	Require(step(300) == 0 && step(310) == 1 && step(320) == 1, "smart and wrap remain disabled after Constants");

	std::ofstream(mod) << "namespace=keys\n[KeyStep]\nkey=C\ntype=cycle\nsmart=$sync\nsmart=false\nwrap=$sync\nwrap=false\n"
		"delay=$sync\ndelay=100\ntransition=bad\ntransition=100\ny0=0,1\n";
	bool warned = false;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warned, nullptr, DX12ModLoadReason::UserReload) && warned,
		"removed declarations and invalid timing settings are diagnosed on reload");
	Require(step(400) == 1 && step(410) == 0, "invalid first values use immediate, smart and wrapping defaults despite duplicates");
	std::filesystem::remove(mod);
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

constexpr char lateChildFixture[] =
	"global $gate=0\nglobal $outer=51\nglobal $seen=-1\nglobal $entered=0\nglobal $enabled=1\n"
	"[CommandListParent]\nlocal $enabled=0\nif $gate\nrun=CommandListChild\nendif\n$gate=1\n"
	"[CommandListChild]\nlocal $outer=7\nif $enabled\n$entered=$entered+1\nendif\nlocal $enabled=0\n"
	"post $outer=$outer+1\npost $seen=$outer\n";

void TestKeyConditions()
{
	using Vm = MigotoCommandVmUtils;
	using Keys = Bunny::MigotoKeyBindingUtils;
	Vm::SetGlobal(L"$ini_expression_regression_value", 7);
	const auto samples = GetExpressionRandomSampleCount();
	bool usesWindowSnapshot = false;
	for (const auto &test : migoto::tests::keyConditions)
		Require(Vm::ValidKeyCondition(test.text, {}, usesWindowSnapshot) == test.valid, "DX12 Key operand scope");
	Keys::Binding eager;
	eager.condition = L"1 || $ini_expression_regression_value";
	Vm::SetGlobal(L"$ini_expression_regression_value", std::bit_cast<double>(UINT64_C(0x7ff0000000000001)));
	const auto saved = _mm_getcsr();
	_mm_setcsr((saved | _MM_MASK_INVALID) & ~_MM_EXCEPT_INVALID);
	const bool active = Keys::ConditionActive(eager);
	const bool readRight = (_mm_getcsr() & _MM_EXCEPT_INVALID) != 0;
	_mm_setcsr(saved);
	Require(active && readRight, "Key guards read both operands outside a command list");
	Require(!Vm::ReadStaticIniInteger(L"random(2) + frame_time") && GetExpressionRandomSampleCount() == samples,
		"validating key conditions and rejecting a setting operand leaves random untouched");
	const auto dir = CreateAuditFixtureDirectory(L"key-conditions-", "create key condition fixture");
	const auto root = dir / L"main.ini";
	std::ofstream(root) << "[Constants]\n" << migoto::tests::KeyConditionIni() <<
		"[KeyUnused]\ncondition=res_width\n[KeyInvalidSize]\nkey=F22\ncondition=res_width + draw_type\n";
	bool warnings = false, errors = false;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warnings, &errors) && warnings && !errors, "load keys with invalid conditions");
	Require(!Vm::VariableStore::frameVariableReferenced.load(), "unused and invalid geometry guards skip frame sampling");
	Vm::State vm;
	auto poll = [&](int key) {
		Keys::ProcessBindings(gKeyBindings, gKeyFrame, [=](int vk) { return key == vk; }, {},
			[](const std::wstring &name, bool post) { DX12CommandListExecutor::RunKeyCommandPhase(name, post); });
	};
	migoto::tests::CheckKeyConditionPresses([&](int key) {
		poll(0);
		poll(key);
		return vm.Evaluate(L"$ks_hits");
	}, Require);

	std::ofstream(root) << "[Constants]\n" << lateChildFixture << "[KeyHold]\nkey=F6\ntype=hold\nrun=CommandListParent\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr), "load held key with conditional child");
	poll(VK_F6);
	poll(VK_F6);
	Require(vm.Evaluate(L"$entered") == 0 && vm.Evaluate(L"$seen") == -1,
		"a held key does not rerun pre or enter the child early");
	poll(0);
	Require(vm.Evaluate(L"$seen") == 1 && vm.Evaluate(L"$outer") == 51,
		"first entry on key release starts at zero and masks the global");
	poll(VK_F6);
	poll(0);
	Require(vm.Evaluate(L"$entered") == 1 && vm.Evaluate(L"$seen") == 8,
		"a later press initializes the child before its release");
	Vm::SetGlobal(L"$gate", 0);
	poll(VK_F6);
	poll(0);
	Require(vm.Evaluate(L"$entered") == 1 && vm.Evaluate(L"$seen") == 9 && vm.Evaluate(L"$outer") == 51,
		"a post-only release reuses the same named local across presses");
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"reload the named key child");
	poll(VK_F6);
	poll(0);
	Require(vm.Evaluate(L"$seen") == 1 && vm.Evaluate(L"$outer") == 51,
		"reload gives the post-only child a fresh local");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

void TestKeyCyclesOnPresent(IDXGISwapChain1 *chain)
{
	using Source = RecordedControllers;
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"cycle-", "create cycle fixture");
	const auto root = dir / L"main.ini";
	Source::hardware = {};
	auto &port = Source::hardware.slots[1];
	port.connected = true;
	Vm::State vm;
	const auto namespaced = dir / L"callbacks.ini";
	std::ofstream(namespaced) << "namespace=wardrobe\n[Constants]\npreset=Palette\n"
		"[PresetPalette]\nrun=CommandListShared\nrun=CommandListShadow\n"
		"[KeyChoose]\nkey=XB2_A\ntype=cycle\nsmart=0\n"
		"run=CommandListShadow,CommandListMissing,BuiltInCommandListRoot,CommandList\\Other\\Pick,Legacy,CommandListShared\n"
		"run=CommandListUnused\n[CommandListShadow]\n$hits=$hits+1\npost $posts=$posts+1\n";
	const auto other = dir / L"other.ini";
	std::ofstream(other) << "namespace=other\n[CommandListPick]\n$hits=$hits+100\npost $posts=$posts+100\n";
	std::ofstream(root) << "[Constants]\nglobal $hits=0\nglobal $posts=0\n[Include]\ninclude=callbacks.ini\ninclude=other.ini\n"
		"[CommandListShadow]\n$hits=-1000\n[CommandListUnused]\n$hits=-2000\n"
		"[CommandListShared]\n$hits=$hits+1000\npost $posts=$posts+1000\n"
		"[BuiltInCommandListRoot]\n$hits=$hits+10\npost $posts=$posts+10\n"
		"[CommandListLegacy]\n$hits=$hits+5\npost $posts=$posts+5\n";
	bool warned = false;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, &warned, nullptr, DX12ModLoadReason::Initial, Source::Read) && warned,
		"a missing namespaced cycle callback reports a warning and keeps its slot");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hits") == 1000 && vm.Evaluate(L"$posts") == 0,
		"a namespaced Preset activates the first configured callback, using the global fallback");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$posts") == 1000, "Preset release runs the same global list's post phase");
	for (int expected : {1001, 1001, 1011, 1111, 1116, 2116, 2117}) {
		port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
		Check(chain->Present(0, 0));
		Require(vm.Evaluate(L"$hits") == expected && vm.Evaluate(L"$posts") == expected,
			"cycle callbacks preserve local priority, missing steps, built-ins, qualified names and root fallbacks");
		port.state.Gamepad.wButtons = 0;
		Check(chain->Present(0, 0));
	}
	std::filesystem::remove(namespaced);
	std::filesystem::remove(other);
	std::ofstream(root) << "[Constants]\nglobal $tone=2\nglobal $seen=0\nglobal $post_seen=0\nglobal $shader_calls=0\n"
		"global $key_target=4\n$key_target=40\nx0=3\n"
		"[KeyTone]\nkey=XB2_A\ntype=hold\n$tone=5\nX=$key_target+1\nrun=CommandListTone\n"
		"[CommandListTone]\npreset=Tone\nrun=CustomShaderOnce\n[PresetTone]\n$tone=9\nx00=7\nrun=CommandListTwice\n"
		"[CommandListTwice]\nrun=CustomShaderOnce\nrun=CustomShaderOnce\n"
		"[CustomShaderOnce]\nmax_executions_per_frame=1\n$shader_calls=$shader_calls+1\n"
		"[Present]\n$seen=$tone\npost $post_seen=$tone\nrun=CustomShaderOnce\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial, Source::Read),
		"load overlapping Key and Preset on the WARP swap chain");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$post_seen") == 9 && vm.Evaluate(L"x0") == 7 &&
		vm.Evaluate(L"$shader_calls") == 1,
		"Present pre, a key and its preset callback share one shader execution before the frame advances");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$seen") == 9 && vm.Evaluate(L"$post_seen") == 5 && vm.Evaluate(L"x0") == 5 &&
		vm.Evaluate(L"$key_target") == 40,
		"preset release restores both held key targets, including the component evaluated before Constants");
	port.state.Gamepad.wButtons = 0;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$seen") == 5 && vm.Evaluate(L"$post_seen") == 2 && vm.Evaluate(L"x0") == 3,
		"the final Key owner restores the scalar and component");
	std::ofstream(root) << "[Constants]\n" << migoto::tests::keyAbortIni;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial, Source::Read),
		"load nested Key aborts on the WARP swap chain");
	migoto::tests::CheckKeyAborts(Vm::SetGlobal, [&](bool explicitRun) {
		port.state.Gamepad.wButtons = 0;
		Check(chain->Present(0, 0));
		port.state.Gamepad.wButtons = explicitRun ? XINPUT_GAMEPAD_B : XINPUT_GAMEPAD_A;
		Check(chain->Present(0, 0));
	}, [&](const wchar_t *name) { return vm.Evaluate(name); }, Require);
	port.state.Gamepad.wButtons = 0;
	std::ofstream(root) << "[Constants]\nglobal $hits=0\nglobal $blocked=0\nglobal $first_size=0\nglobal $initial_dpi=0\n$initial_dpi=effective_dpi\n"
		"[KeyGeometry]\nkey=XB2_A\ncondition=res_width>0 && res_height>0 && effective_dpi==$initial_dpi\n$first_size=1\n"
		"[KeyLogical]\nkey=XB2_A\ncondition=1 || $hits > 0\nrun=CommandListLogical\n"
		"[CommandListLogical]\n$hits=$hits+1\n"
		"[KeyBlocked]\nkey=XB2_A\ncondition=0 && random(1)\n$blocked=1\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial, Source::Read),
		"load logical key conditions on the WARP swap chain");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	const auto dpi = migoto::EffectiveDpiApi::System().Read(nullptr);
	Require(vm.Evaluate(L"$initial_dpi") == dpi, "Constants can read effective DPI before the key callback");
	const auto before = GetExpressionRandomSampleCount();
	Check(chain->Present(0, DXGI_PRESENT_TEST));
	Require(vm.Evaluate(L"$hits") == 0 && GetExpressionRandomSampleCount() == before, "test Present skips key evaluation");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$hits") == 1 && vm.Evaluate(L"$blocked") == 0 && vm.Evaluate(L"$first_size") == 1 &&
		GetExpressionRandomSampleCount() == before + 1,
		"Present runs the eligible key and consumes one sample in the false eager guard");
	port.state.Gamepad.wButtons = 0;
	std::ofstream(root) << "[Constants]\n" << migoto::tests::inputDelayIni;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial, Source::Read),
		"load key delays and production command lists");
	migoto::tests::CheckInputDelayFrames([&](std::uint64_t tick, std::string_view keys, bool gate) {
		Vm::SetGlobal(L"$gate", gate);
		Bunny::MigotoKeyBindingUtils::ProcessBindings(gKeyBindings, gKeyFrame, [&](int vk) {
			return vk >= 'A' && vk <= 'Z' && keys.find(static_cast<char>(vk)) != keys.npos;
		}, {}, [](const std::wstring &name, bool post) { DX12CommandListExecutor::RunKeyCommandPhase(name, post); },
			[tick] { return tick; });
	}, [&](int held, int presses, int releases, int step, const char *why) {
		Require(vm.Evaluate(L"$held") == held && vm.Evaluate(L"$presses") == presses &&
			vm.Evaluate(L"$releases") == releases && vm.Evaluate(L"$step") == step, why);
	});
	Require(vm.Evaluate(L"$invalid") == 1 && vm.Evaluate(L"$negative") == 0,
		"invalid delay falls back to zero and negative delay stays pending");

	std::ofstream(root) << "[Constants]\nglobal $held=2\n[KeyWait]\nkey=XB2_A\ntype=hold\n"
		"$held=7\ndelay=16\nrelease_delay=16\n";
	auto reloadDelay = [&] {
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read),
			"reload timed controller binding");
	};
	reloadDelay();
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 2, "first controller sample only arms the press timer");
	Sleep(32);
	reloadDelay();
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 2, "reload cancels pending press, even if old deadline passed");
	Sleep(32);
	DXGI_PRESENT_PARAMETERS delayArgs{};
	Check(chain->Present1(0, DXGI_PRESENT_TEST, &delayArgs));
	Require(vm.Evaluate(L"$held") == 2, "test Present1 cannot deliver a matured press");
	Check(chain->Present1(0, 0, &delayArgs));
	Require(vm.Evaluate(L"$held") == 7, "non-test Present1 delivers the matured controller press");
	port.connected = false;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 7, "disconnect starts release delay");
	Sleep(32);
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$held") == 2, "idle Present delivers the delayed restoration");
	port.connected = true;
	port.state.Gamepad.wButtons = 0;
	std::ofstream(root) << "[Constants]\n" << migoto::tests::keyPhaseIni;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::Initial, Source::Read),
		"load transition phase callbacks on the WARP swap chain");
	for (const auto &sample : migoto::tests::keyPhaseSamples) {
		port.state.Gamepad.wButtons = (sample.tap ? XINPUT_GAMEPAD_A : 0) |
			(sample.hold ? XINPUT_GAMEPAD_B : 0) | (sample.toggle ? XINPUT_GAMEPAD_X : 0);
		Check(chain->Present(0, 0));
		Require(vm.Evaluate(L"$v") == sample.value && vm.Evaluate(L"$presses") == sample.presses &&
			vm.Evaluate(L"$releases") == sample.releases && vm.Evaluate(L"$release_value") == sample.releaseValue,
			"WARP hold and toggle overlap, release runs only post before restoration");
		Require(vm.Evaluate(L"$pre") == 2 && vm.Evaluate(L"$post") == 8 &&
			vm.Evaluate(L"$saved") == 2 && vm.Evaluate(L"$trace") == 123412 && vm.Evaluate(L"$order") == 28,
			"WARP pre/post order, shared local, nested inherited and explicit phases");
	}
	port.state.Gamepad.wButtons = 0;
	std::ofstream(root) << "[Constants]\nglobal $v=2\nz511=12\n[KeyTimed]\nkey=XB2_A\ntype=hold\n"
		"$v=10\nz511=28\ntransition=1000000\nrelease_transition=1000000\nrelease_transition_type=cosine\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read),
		"reload timed transition");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$v") < 2.1 && vm.Evaluate(L"z511") < 12.1 && gKeyFrame.saves.size() == 2, "timed hold starts on Present");
	const auto settings = dir / L"d3dx_user.ini";
	HANDLE exclusive = CreateFileW(settings.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	Require(exclusive != INVALID_HANDLE_VALUE, "create exclusively held user settings");
	const bool reloaded = DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read);
	CloseHandle(exclusive);
	std::filesystem::remove(settings);
	Require(!reloaded && !gKeyFrame.pending.empty() && !gKeyFrame.saves.empty(),
		"a settings read failure preserves the active transition generation");
	// Move only this fixture's start time. The actual Present1 clock,
	// interpolation, write and cleanup all run through the runtime.
	auto setElapsed = [&](ULONGLONG elapsed) {
		const auto start = GetTickCount64() - elapsed;
		gKeyFrame.pending.at(L"$v").activation_time = start;
		gKeyFrame.pending.at(L"z511").activation_time = start;
	};
	setElapsed(250000);
	DXGI_PRESENT_PARAMETERS presentArgs{};
	Check(chain->Present1(0, DXGI_PRESENT_TEST, &presentArgs));
	Require(vm.Evaluate(L"$v") < 2.1 && vm.Evaluate(L"z511") < 12.1, "test presentation does not publish a transition sample");
	Check(chain->Present1(0, 0, &presentArgs));
	Require(std::abs(vm.Evaluate(L"$v") - 4.0) < 0.02 && std::abs(vm.Evaluate(L"z511") - 16.0) < 0.04,
		"Present1 samples both running transitions after failed reload");
	port.connected = false;
	Check(chain->Present(0, 0));
	Require(gKeyFrame.saves.empty() && gKeyFrame.pending.at(L"$v").target == 2, "disconnect schedules the release destination");
	setElapsed(500000);
	Check(chain->Present(0, 0));
	Require(std::abs(vm.Evaluate(L"$v") - 3.0) < 0.03 && std::abs(vm.Evaluate(L"z511") - 14.0) < 0.06,
		"cosine release progresses across idle presentations");
	setElapsed(1000001);
	Check(chain->Present(0, 0));
	Require(gKeyFrame.pending.empty() && vm.Evaluate(L"$v") == 2 && vm.Evaluate(L"z511") == 12,
		"release finishes on a frame with no pressed keys");
	port.connected = true;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, Source::Read),
		"reprobe the connected controller");
	port.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	Check(chain->Present(0, 0));
	Require(!gKeyFrame.pending.empty() && !gKeyFrame.saves.empty(), "transition and original value live before reload");
	for (const auto &test : migoto::tests::keyCycleCases) {
		port.state.Gamepad.wButtons = 0;
		std::ofstream(root) << "[Constants]\n" << test.Config();
		Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr,
			DX12ModLoadReason::UserReload, Source::Read), "reload cycle config");
		Require(vm.Evaluate(L"$phase") == 99 && vm.Evaluate(L"$score") == 0 && vm.Evaluate(L"z511") == 0 &&
			gKeyFrame.pending.empty() && gKeyFrame.saves.empty(),
			"reload publishes fresh cycle globals and discards outgoing transitions and owners");
		for (const auto &press : test.presses) {
			if (press.externalValue)
				Vm::SetGlobal(L"$phase", *press.externalValue);
			port.state.Gamepad.wButtons = press.back ? XINPUT_GAMEPAD_B : XINPUT_GAMEPAD_A;
			Check(chain->Present(0, 0));
			Require(vm.Evaluate(L"$phase") == press.value && vm.Evaluate(L"$score") == press.score, test.name);
			port.state.Gamepad.wButtons = 0;
			Check(chain->Present(0, 0));
		}
	}
	std::ofstream(root) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr), "uninstall test cycle reader and bindings");
	std::filesystem::remove(root);
	std::filesystem::remove(dir);
}

namespace DpiProbe {
	DPI_AWARENESS_CONTEXT context, expectedContext;
	HMONITOR expectedMonitor;
	UINT reported;
	HRESULT result;
	unsigned switches;

	DPI_AWARENESS_CONTEXT WINAPI SwitchContext(DPI_AWARENESS_CONTEXT next)
	{
		++switches;
		return std::exchange(context, next);
	}

	HRESULT WINAPI ReadMonitor(HMONITOR monitor, MONITOR_DPI_TYPE type, UINT *x, UINT *y)
	{
		Require(context == expectedContext && monitor == expectedMonitor &&
			type == MDT_EFFECTIVE_DPI, "read effective DPI in the per-monitor thread context");
		*x = *y = reported;
		return result;
	}

	void Test()
	{
		switches = 0;
		context = DPI_AWARENESS_CONTEXT_UNAWARE;
		expectedContext = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE;
		expectedMonitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
		migoto::EffectiveDpiApi api{ReadMonitor, nullptr, SwitchContext};
		reported = 144;
		result = S_OK;
		Require(api.Read(nullptr) == 144 && context == DPI_AWARENESS_CONTEXT_UNAWARE && switches == 2,
			"150% primary display scaling and caller awareness restoration");
		const HWND window = GetDesktopWindow();
		expectedMonitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
		reported = 72;
		Require(api.Read(window) == 96, "clamp an implausible monitor result");
		reported = 192;
		result = E_FAIL;
		Require(api.Read(window) == 96 && context == DPI_AWARENESS_CONTEXT_UNAWARE && switches == 6,
			"failed query restores caller awareness and uses 100% scaling");
		api.threadContext = nullptr;
		expectedContext = context;
		result = S_OK;
		Require(api.Read(window) == 192 && switches == 6, "older Windows uses the calling process awareness");
		api.monitorDpi = nullptr;
		Require(api.Read(nullptr) == 96 && switches == 6, "missing monitor API leaves thread awareness untouched");
	}
}

void WriteSinglePixelDds(const std::filesystem::path &texturePath, uint32_t pixel)
{
	const uint32_t magic = DX12ResourceDumpDdsUtils::DDS_MAGIC;
	DX12ResourceDumpDdsHeader header{};
	header.size = sizeof(header);
	header.flags = 0x100f;
	header.width = header.height = header.mipMapCount = 1;
	header.pitchOrLinearSize = 4;
	header.caps = 0x1000;
	header.ddspf = {sizeof(DX12ResourceDumpDdsPixelFormat), 0x41, 0, 32, 0xff, 0xff00, 0xff0000, 0xff000000};
	std::ofstream image(texturePath, std::ios::binary);
	image.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
	image.write(reinterpret_cast<const char *>(&header), sizeof(header));
	image.write(reinterpret_cast<const char *>(&pixel), sizeof(pixel));
	Require(image.good(), "write an actual replacement DDS");
}

std::array<UINT, 2> ReadPresentPixels(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain)
{
	ComPtr<ID3D12Resource> buffer;
	Check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)));
	ComPtr<ID3D12Resource> unwrapped;
	Check(DX12Wrapper::Unwrap(buffer.Get())->QueryInterface(IID_PPV_ARGS(&unwrapped)));
	auto *native = unwrapped.Get();
	const auto desc = native->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT64 bytes = 0;
	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
	// The footprint follows the real surface, so the sample points must too: a
	// fixed row leaves the buffer as soon as a fixture is shorter than 33 rows,
	// and a column past the width would read the row padding instead of a pixel.
	const UINT rowIndex = desc.Height / 2;
	const UINT pitchPixels = static_cast<UINT>(footprint.Footprint.RowPitch / sizeof(UINT));
	const UINT rowPixels = (std::min)(pitchPixels, static_cast<UINT>(desc.Width));
	const UINT rightColumn = rowPixels ? (std::min)(55u, rowPixels - 1) : 0u;
	Require(desc.Height >= 2 && rowPixels >= 33,
		"fixture size does not support the sample points (height/width)");
	// The sample point is derived from the surface, so say where it landed once per
	// distinct geometry: a run that silently keeps the old row shows up as a
	// missing line, and a resized fixture shows up as a second one.
	static UINT reportedWidth = 0;
	static UINT reportedHeight = 0;
	static UINT reportedPitch = 0;
	if (reportedWidth != desc.Width || reportedHeight != desc.Height || reportedPitch != footprint.Footprint.RowPitch) {
		reportedWidth = static_cast<UINT>(desc.Width);
		reportedHeight = desc.Height;
		reportedPitch = footprint.Footprint.RowPitch;
		std::printf("ReadPresentPixels samples row %u col 8,%u of %llux%u (RowPitch %u)\n",
			rowIndex, rightColumn, static_cast<unsigned long long>(desc.Width), desc.Height,
			footprint.Footprint.RowPitch);
		fflush(stdout);
	}
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, bytes);
	List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {native, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
	copy.list->ResourceBarrier(1, &barrier);
	D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	dst.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION src{native, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	copy.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	copy.list->ResourceBarrier(1, &barrier);
	Check(copy.list->Close());
	copy.Submit(queue);
	Drain(device, queue);
	void *data = nullptr;
	Check(readback->Map(0, nullptr, &data));
	const auto row = reinterpret_cast<const UINT *>(static_cast<const BYTE *>(data) + footprint.Offset + UINT64(rowIndex) * footprint.Footprint.RowPitch);
	std::array<UINT, 2> pixels{row[8], row[rightColumn]};
	D3D12_RANGE written{};
	readback->Unmap(0, &written);
	return pixels;
}

// Supply a known IA layout to observe the bytes and slot clears produced by the
// same binding routine used at Present. Standalone procedural shaders need no layout.
void TestPresentPixelGeometry(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain)
{
	Drain(device, queue);
	Check(chain->ResizeBuffers(2, 48, 12, DXGI_FORMAT_R8G8B8A8_UNORM, 0));
	ComPtr<ID3D12Resource> wrapped;
	ComPtr<ID3D12Resource> buffer;
	Check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&wrapped)));
	Check(DX12Wrapper::Unwrap(wrapped.Get())->QueryInterface(IID_PPV_ARGS(&buffer)));
	D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
	const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(buffer.Get(), nullptr, rtv);
	List paint(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
	paint.list->ResourceBarrier(1, &barrier);
	const D3D12_RECT left{0, 0, 24, 12}, right{24, 0, 48, 12};
	const float red[]{1, 0, 0, 1}, blue[]{0, 0, 1, 1};
	paint.list->ClearRenderTargetView(rtv, red, 1, &left);
	paint.list->ClearRenderTargetView(rtv, blue, 1, &right);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	paint.list->ResourceBarrier(1, &barrier);
	Check(paint.list->Close());
	paint.Submit(queue);
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff0000ff, 0xffff0000},
		"both samples are inside the short, narrow swap chain");
}

void TestVertexSlotData(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain)
{
	constexpr char vsText[] = "struct V{float4 p:SV_Position;float4 c:COLOR;};"
		"V main(float2 p:POSITION,float4 c:COLOR){V v;v.p=float4(p,0,1);v.c=c;return v;}";
	constexpr char psText[] = "float4 main(float4 p:SV_Position,float4 c:COLOR):SV_Target{return float4(c.r,c.g,1-c.r-c.g,1);}";
	ComPtr<ID3DBlob> vs, ps;
	Check(D3DCompile(vsText, sizeof(vsText)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
	Check(D3DCompile(psText, sizeof(psText)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
	const D3D12_INPUT_ELEMENT_DESC inputs[]{
		{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 31, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, vs.Get(), ps.Get(), &pipeline);
	pipeline.pRootSignature = Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
	pipeline.InputLayout = {inputs, ARRAYSIZE(inputs)};
	pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	ComPtr<ID3D12PipelineState> pso;
	Require(SUCCEEDED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pso))), "create the two-slot IA pipeline");
	ComPtr<ID3D12Resource> wrapped, target;
	Check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&wrapped)));
	Check(DX12Wrapper::Unwrap(wrapped.Get())->QueryInterface(IID_PPV_ARGS(&target)));
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	List commands(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = commands.list.Get();
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
	list->ResourceBarrier(1, &barrier);
	const float background[]{0,1,0,1};
	list->ClearRenderTargetView(rtv, background, 0, nullptr);
	list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	const D3D12_VIEWPORT viewport{0,0,64,64,0,1};
	list->RSSetViewports(1, &viewport);
	list->SetPipelineState(pso.Get());
	list->SetGraphicsRootSignature(pipeline.pRootSignature);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	auto *channel = Bunny::DX12PresentOverlayChannel::ForDevice(device);
	UINT previousSlots = 0;
	const D3D12_RECT left{0,0,32,64}, right{32,0,64,64};
	list->RSSetScissorRects(1, &left);
	const UINT first = channel->BindVertexBuffers(list, {{0,L"ResourcePositions"},{31,L"ResourceRed"}}, previousSlots);
	Require(first == 3 && previousSlots == 32, "non-contiguous slots bind actual positions and colors");
	list->DrawInstanced(first, 1, 0, 0);
	list->RSSetScissorRects(1, &right);
	list->DrawInstanced(channel->BindVertexBuffers(list, {{0,L"ResourcePositions"}}, previousSlots), 1, 0, 0);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	Check(list->Close());
	// BindVertexBuffers may have just queued the first DEFAULT-buffer uploads.
	// This raw queue bypasses the Present channel's normal wait before submission.
	DX12UploadChannelWaitOnQueue(queue);
	commands.Submit(queue);
	Drain(device, queue);
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff0000ff, 0xffff0000},
		"IA fetches vertex positions and slot-31 colors, then clears the stale color slot on the next draw");
}

template<class Load>
void TestPresentVertexBuffers(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain,
	const std::filesystem::path &dir, const Load &load)
{
	for (UINT i = 0; i < std::size(DXGIFormats); ++i) {
		const std::string_view name = DXGIFormats[i];
		Require(ParseDx12ResourceFormat(std::wstring(name.begin(), name.end())) == static_cast<DXGI_FORMAT>(i),
			"named DX12 resources use the same format IDs as DX11");
	}
	Require(ParseDx12ResourceFormat(L" DXGI_FORMAT_42 ") == DXGI_FORMAT_R32_UINT &&
		ParseDx12ResourceFormat(L"42") == DXGI_FORMAT_R32_UINT &&
		ParseDx12ResourceFormat(L"R32_FLOAT_typo") == DXGI_FORMAT_UNKNOWN, "numeric IDs, prefixes and malformed formats");
	const auto writeBytes = [&](const char *name, size_t count) {
		std::ofstream file(dir / name, std::ios::binary);
		std::vector<char> bytes(count);
		file.write(bytes.data(), count);
		Require(file.good(), "write vertex buffer fixture");
	};
	const std::array<float, 6> positions{-1,-1, 3,-1, -1,3};
	const std::array<uint32_t, 3> red{0xff0000ff, 0xff0000ff, 0xff0000ff};
	std::ofstream(dir / "positions.vb", std::ios::binary).write(reinterpret_cast<const char *>(positions.data()), sizeof(positions));
	std::ofstream(dir / "red.vb", std::ios::binary).write(reinterpret_cast<const char *>(red.data()), sizeof(red));
	writeBytes("six.vb", 74);
	writeBytes("three.vb", 13);
	writeBytes("short.vb", 3);
	std::ofstream(dir / "vertex-count.hlsl") <<
		"struct V{float4 p:SV_Position;nointerpolation uint tri:TEXCOORD0;};"
		"V main(uint i:SV_VertexID){V v;v.tri=i/3;i%=3;v.p=float4(i==1?3:-1,i==2?3:-1,0,1);return v;}";
	std::ofstream(dir / "vertex-color.hlsl") <<
		"Texture1D<float4> params:register(t120);float4 main(float4 p:SV_Position,nointerpolation uint tri:TEXCOORD0):SV_Target{"
		"float4 v=params.Load(int2(4,0));if(v.y!=0 && tri!=(uint)(p.x>=32))discard;"
		"return float4(v.x==1||v.x==4,v.x==2||v.x==4,v.x==4,1);}";
	const std::string ini =
		"global $count=3\nglobal $start=0\n[Present]\nResourceAlias=ref ResourceSix\nvb0=ref ResourceAlias\n"
		"ResourceAlias=ref ResourceThree\npost run=CustomShaderVB\n"
		"[CustomShaderVB]\nvs=vertex-count.hlsl\nps=vertex-color.hlsl\ncull=none\n"
		"x4=0\ny4=0\ndraw=$count,$start\ny4=1\nx4=1\ndraw=auto\n"
		"vb0=ResourceAlias\nx4=2\ndraw=auto\nx4=4\ny4=0\nvb31=ResourceSix\nvb0=null\ndraw=auto\n"
		"vb0=ResourceShort\ndraw=auto\nvb0=ResourceRaw\ndraw=auto\nvb0=ResourceOversize\ndraw=auto\n"
		"vb0=ResourceMissing\ndraw=auto\ndraw=$count-3,0\n"
		"[ResourceSix]\ntype=Buffer\nstride=12\nformat=R32G32B32A32_FLOAT\nfilename=six.vb\n"
		"[ResourceThree]\nformat=R32_FLOAT\nfilename=three.vb\n[ResourceRaw]\nfilename=three.vb\n"
		"[ResourceShort]\nstride=4\nfilename=short.vb\n[ResourceOversize]\nstride=2049\nfilename=three.vb\n"
		"[ResourceMissing]\nstride=4\nfilename=absent.vb\n"
		"[ResourcePositions]\nformat=dxgi_format_R32g32_FLOAT\nfilename=positions.vb\n"
		"[ResourceRed]\nformat=R8G8B8A8_UNORM\nfilename=red.vb\n";
	load(ini);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "self-contained vertex bindings run on the swap chain");
	DXGI_PRESENT_PARAMETERS parameters{};
	Check(chain->Present1(0, 0, &parameters));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff00ff00, 0xff0000ff},
		"VB0 across phases draws two red triangles, the rebound typed buffer paints only the left triangle green");
	auto *channel = Bunny::DX12PresentOverlayChannel::ForDevice(device);
	Require(channel && channel->ResolveInputBuffer(L"ResourceRaw").vertex.StrideInBytes == 13 &&
		!channel->ResolveInputBuffer(L"ResourceOversize").vertex.BufferLocation, "whole-buffer stride and native stride limit");
	TestVertexSlotData(device, queue, chain);
	writeBytes("six.vb", 36);
	writeBytes("absent.vb", 12);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff00ff00, 0xff0000ff},
		"cached resident vertex buffers and missing files keep their generation");
	load(ini);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xffffffff, 0xffffffff},
		"reload retries a missing VB, whose explicit stride draws a full triangle");
	std::filesystem::remove(dir / "absent.vb");
	load(ini);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff00ff00, 0xff000000},
		"reloaded VB0 size removes the right triangle");
	std::ofstream(dir / "game-layout.hlsl") << "float4 main(float2 p:POSITION):SV_Position{return float4(p,0,1);}";
	load("global $runs=0\n[Present]\n$runs=$runs+1\npost run=CustomShaderVB\n"
		"[CustomShaderVB]\nvs=game-layout.hlsl\nps=vertex-color.hlsl\nvb0=ResourceSix\ndraw=auto\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "a vertex shader reading POSITION needs the game layout");
	Check(chain->Present(0, 0));
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$runs") == 0, "a game layout dependency preserves the whole list's timing");
	load("global $runs=0\n[Present]\n$runs=$runs+1\nrun=CustomShaderVB\n"
		"[CustomShaderVB]\nvs=vertex-count.hlsl\nps=vertex-color.hlsl\nvb31=ResourceSix\ndraw=auto\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "binding only VB31 cannot supply the game's VB0");
	for (const char *name : {"positions.vb", "red.vb", "six.vb", "three.vb", "short.vb", "vertex-count.hlsl", "vertex-color.hlsl", "game-layout.hlsl"})
		std::filesystem::remove(dir / name);
}

#include "present_indirect_draws.inc"

template<class Load>
void TestPresentIndexBuffers(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain,
	IDXGISwapChain1 *secondary, const std::filesystem::path &dir, const Load &load)
{
	const std::array<uint16_t, 4> narrow{0, 9, 10, 11};
	const std::array<uint32_t, 5> wide{0, 0, 9, 10, 11};
	const std::array<uint32_t, 6> automatic{9, 9, 9, 9, 10, 11};
	const auto write = [&](const wchar_t *name, const auto &indices) {
		std::ofstream file(dir / name, std::ios::binary);
		file.write(reinterpret_cast<const char *>(indices.data()), sizeof(indices));
		Require(file.good(), "write typed mod index buffer");
	};
	write(L"narrow.ib", narrow);
	write(L"wide.ib", wide);
	write(L"auto.ib", automatic);
	std::ofstream(dir / L"indexed-vs.hlsl") <<
		"Texture1D<float4> p:register(t120);float4 main(uint i:SV_VertexID,uint n:SV_InstanceID):SV_Position{"
		"float4 v=p.Load(int2(2,0));if((v.z!=0 && i<3)||(v.w!=0 && n==0))return float4(-5,-5,0,1);"
		"i%=3;return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / L"indexed-ps.hlsl") <<
		"Texture1D<float4> p:register(t120);float4 main(float4 xy:SV_Position):SV_Target{"
		"float2 v=p.Load(int2(2,0)).xy;if(v.x<2 && (v.x>0)!=(xy.x>=32))discard;"
		"return float4(v.y==1||v.y==4,v.y==2||v.y==4,v.y==3||v.y==4,1);}";
	const std::string ini =
		"global $mode=0\nglobal $start=1\nglobal $base=3\n[Present]\n"
		"ResourceChosen=ref ResourceNarrow\nib=ref ResourceChosen\nResourceChosen=ref ResourceWide\n"
		"post run=CustomShaderIndexed\n[CustomShaderIndexed]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ncull=none\n"
		"x2=2\ny2=0\nz2=0\nw2=0\ndraw=3,0\nz2=1\n"
		"if $mode==0\nx2=0\ny2=1\ndrawindexed=3,$start,-$base\n"
		"ib=ResourceChosen\nx2=1\ny2=2\nw2=1\ndrawindexedinstanced=3,2,2,-3,4\n"
		"else\nib=resourceauto\ny2=3\ndrawindexed=auto\nendif\n"
		"x2=2\ny2=4\nw2=0\nib=ResourceWide\ndrawindexed=4,2,0\ndrawindexed=3,4294967295,0\n"
		"drawindexedinstanced=3,0,2,0,0\nib=null\ndrawindexed=3,2,0\n"
		"ib=ResourceBadFormat\ndrawindexed=3,2,0\nib=ResourceLate\nx2=1\ndrawindexed=3,2,0\n"
		"[ResourceNarrow]\nformat=R16_UINT\nfilename=narrow.ib\n[ResourceWide]\nformat=R32_UINT\nfilename=wide.ib\n"
		"[ResourceAuto]\nformat=R32_UINT\nfilename=auto.ib\n[ResourceBadFormat]\nformat=R32_FLOAT\nfilename=wide.ib\n"
		"[ResourceLate]\nformat=R32_UINT\nfilename=late.ib\n";
	load("[Present]\nResourceChosen=ref ResourceNarrow\nib=ResourceChosen\nvb31=ResourceWide\n"
		"ResourceChosen=ref ResourceWide\npost run=CustomShaderOwned\n"
		"[CustomShaderOwned]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ncull=none\nx2=2\ny2=1\nz2=0\nw2=0\n"
		"if ib->size == 8 && ib->stride == 2 && ib->format == DXGI_FORMAT_R16_UINT && ib->offset == 0"
		" && vb31->size == 20 && vb31->stride == 4 && vb31->format == -1 && vb31->offset == 0\n"
		"y2=4\nendif\ndraw=3,0\n"
		"[ResourceNarrow]\nformat=R16_UINT\nfilename=narrow.ib\n[ResourceWide]\nformat=R32_UINT\nfilename=wide.ib\n");
	Check(chain->Present(0, 0));
	const auto ownedPixels = ReadPresentPixels(device, queue, chain);
	if (ownedPixels != std::array<UINT, 2>{0xffffffff, 0xffffffff})
		std::fprintf(stderr, "Present IA getter pixels %08x %08x, draw hook pending %u\n",
			ownedPixels[0], ownedPixels[1], DX12ModPresentReplacementPendingForCurrentPresent() ? 1u : 0u);
	Require(ownedPixels == std::array<UINT, 2>{0xffffffff, 0xffffffff} && !DX12ModPresentReplacementPendingForCurrentPresent(),
		"standalone Present reads its pre-bound index and vertex resources across the native Present");
	const std::string routeShader = "[CustomShaderRoute]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ncull=none\n"
		"x2=2\nz2=0\nw2=0\ny2=1\nif ib->stride==2\ny2=2\nelse if ib->size==20\ny2=3\nelse if ib->format==-2\ny2=4\nendif\ndraw=3,0\n"
		"[ResourceNarrow]\nformat=R16_UINT\nfilename=narrow.ib\n[ResourceWide]\nformat=R32_UINT\nfilename=wide.ib\n"
		"[ShaderOverrideUnrelated]\nhash=0123456789abcdef\nhandling=skip\n";
	const std::string choose = "global $variant=0\n[Present]\nrun=CommandListChoose\npost run=CustomShaderRoute\n"
		"[CommandListChoose]\nif $variant==0\nib=ResourceNarrow\nelse if $variant==1\nib=ResourceWide\n"
		"else\nib=null\nendif\n";
	load(choose + routeShader);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent() && !(DX12ModGetHotPathFlags() & DX12_MOD_HOT_IA_PROPERTY),
		"every branch owns the index binding, so an unrelated game override needs no IA observations");
	const std::array<UINT, 3> colors{0xff00ff00, 0xffff0000, 0xffffffff};
	for (UINT i = 0; i < colors.size(); ++i) {
		MigotoCommandVmUtils::SetGlobal(L"$variant", i);
		Check(chain->Present(0, 0));
		Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{colors[i], colors[i]},
			"each branch supplies its own R16, R32, or null index view");
	}
	MigotoCommandVmUtils::SetGlobal(L"$variant", 0);
	DX12PresentCall interrupted;
	ComPtr<IDXGISwapChain3> native;
	Check(DX12Wrapper::Unwrap(chain)->QueryInterface(IID_PPV_ARGS(&native)));
	DX12ModRunPresentPhase(native.Get(), interrupted, false);
	Require(!interrupted.indexResource.empty(), "pre assigned its index binding before reload");
	load("global $interrupted=0\n[Present]\nib=ResourceWide\npost $interrupted=ib->size\npost run=CustomShaderRoute\n" + routeShader);
	DX12ModRunPresentPhase(native.Get(), interrupted, true);
	MigotoCommandVmUtils::State vm;
	Require(interrupted.indexResource.empty() && vm.Evaluate(L"$interrupted") == -2,
		"post following a reload never reads a previous generation's pre binding");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$interrupted") == 20, "the next complete Present reads the new generation's binding");
	const auto routesToGame = [&](const std::string &source) {
		load(source + routeShader);
		if (!DX12ModPresentReplacementPendingForCurrentPresent() || !(DX12ModGetHotPathFlags() & DX12_MOD_HOT_IA_PROPERTY))
			std::fprintf(stderr, "Unexpected Present route (pending=%u, flags=%x) for %s\n",
				DX12ModPresentReplacementPendingForCurrentPresent() ? 1u : 0u, DX12ModGetHotPathFlags(), source.c_str());
		Require(DX12ModPresentReplacementPendingForCurrentPresent() && (DX12ModGetHotPathFlags() & DX12_MOD_HOT_IA_PROPERTY),
			"a possible read before an owned binding keeps the game draw context");
	};
	routesToGame("global $take=0\n[Present]\nif $take\nib=ResourceNarrow\nendif\npost run=CustomShaderRoute\n");
	routesToGame("[Present]\nvb31=ResourceWide\npost run=CustomShaderRoute\n");
	routesToGame("[Present]\nib=ResourceNarrow\nps-t0=ps-t1\npost run=CustomShaderRoute\n");
	routesToGame("[Present]\nib=ref vb3\npost run=CustomShaderRoute\n");
	routesToGame("global $stop=0\n[Present]\nif $stop\nhandling=abort\nendif\nib=ResourceNarrow\npost run=CustomShaderRoute\n");
	routesToGame("[Present]\nrun=CustomShaderLimited\npost run=CustomShaderRoute\n[CustomShaderLimited]\n"
		"max_executions_per_frame=1\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\nib=ResourceNarrow\ndraw=3,0\n");
	load(ini);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "owned index bindings run without a game draw");
	DXGI_PRESENT_PARAMETERS parameters{};
	Check(chain->Present1(0, 0, &parameters));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff0000ff,0xff00ff00},
		"R16 and R32 index ranges and a second instance reach distinct halves, invalid draws preserve both");
	MigotoCommandVmUtils::SetGlobal(L"$mode", 1);
	write(L"late.ib", wide);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xffff0000,0xffff0000},
		"auto includes the second triangle and the missing binding stays unavailable until reload");
	write(L"narrow.ib", std::array<uint16_t, 4>{9, 9, 9, 9});
	load(ini);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xff000000,0xffffffff},
		"reload reads changed index bytes and retries a previously missing resource");
	// Hold a real overlay submission while reloading. Advance the ordinary resource
	// retirement clock without blocking DXGI on the deliberately stalled queue.
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	MigotoCommandVmUtils::SetGlobal(L"$mode", 1);
	ComPtr<IDXGISwapChain3> secondTarget;
	Check(DX12Wrapper::Unwrap(secondary)->QueryInterface(IID_PPV_ARGS(&secondTarget)));
	static std::atomic<bool> indexBufferDestroyed{false};
	indexBufferDestroyed.store(false);
	Check(queue->Wait(gate.Get(), 1));
	try {
		DX12PresentCall call;
		DX12ModRunPresentPhase(native.Get(), call, false);
		Require(DX12ModRunPresentPhase(native.Get(), call, true), "submit indexed overlay behind a queue fence");
		const auto buffer = std::find_if(gLoadedResources.begin(), gLoadedResources.end(),
			[](const auto &entry) { return !_wcsicmp(entry.first.c_str(), L"ResourceAuto"); });
		Require(buffer != gLoadedResources.end() && buffer->second.resource, "find the buffer consumed by the queued draw");
		ComPtr<ID3DDestructionNotifier> notifier;
		Check(buffer->second.resource->QueryInterface(IID_PPV_ARGS(&notifier)));
		UINT callback = 0;
		Check(notifier->RegisterDestructionCallback([](void *) { indexBufferDestroyed.store(true); }, nullptr, &callback));
		notifier.Reset();
		load("");
		for (LONG i = 0; i <= RetiredLoadedResourcePresentDelay; ++i)
			DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
		DX12ModRetirePresentResources();
		Require(!gRetiredLoadedResources.empty() && !indexBufferDestroyed.load() && !Bunny::DX12PresentOverlayChannel::AllRetired(),
			"resources remain alive past the CPU retirement delay while overlay work is pending");

		const std::string nextProgram =
			"[Present]\npost run=CustomShaderIndexed\n[CustomShaderIndexed]\n"
			"vs=paint-vs.hlsl\nps=reload-color.hlsl\ncull=none\ndraw=3,0\n";
		std::ofstream(dir / L"reload-color.hlsl") << "invalid pixel shader";
		load(nextProgram);
		DX12PresentCall bad;
		DX12ModRunPresentPhase(secondTarget.Get(), bad, false);
		Require(!DX12ModRunPresentPhase(secondTarget.Get(), bad, true), "invalid reloaded shader discards its recording");
		std::ofstream(dir / L"reload-color.hlsl") <<
			"float4 main():SV_Target{return float4(0,1,1,1);}";
		load(nextProgram);
		DX12PresentCall repaired;
		DX12ModRunPresentPhase(secondTarget.Get(), repaired, false);
		Require(DX12ModRunPresentPhase(secondTarget.Get(), repaired, true) && !indexBufferDestroyed.load(),
			"submit repaired shader under the same section while the old generation is held behind a fence");
		load("");
	} catch (...) {
		gate->Signal(1);
		Drain(device, queue);
		throw;
	}
	Check(gate->Signal(1));
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xffff0000,0xffffffff},
		"queued indexed draws retain their generation's automatic and explicit buffers through reload");
	Require(ReadPresentPixels(device, queue, secondTarget.Get()) == std::array<UINT, 2>{0xffffff00,0xffffff00},
		"new pipeline paints both pixels on the second target after a discarded recording");
	Check(chain->Present(0, 0));
	Require(indexBufferDestroyed.load() && gRetiredLoadedResources.empty(),
		"idle Present releases the old index buffer after GPU completion");
	load("global $inherited=0\n[Present]\n$inherited=$inherited+1\nrun=CustomShaderHostIndex\n"
		"[CustomShaderHostIndex]\nvs=indexed-vs.hlsl\nps=indexed-ps.hlsl\ndrawindexed=3,0,0\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "an inherited index binding stays on the game draw path");
	Check(chain->Present(0, 0));
	MigotoCommandVmUtils::State hostVm;
	Require(hostVm.Evaluate(L"$inherited") == 0, "no partial execution of a host-indexed program");
	List hostDraw(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	DX12ModIaReplacement replacement{};
	DX12ModPreparePresentReplacement(hostDraw.list.Get(), &replacement);
	Require(hostVm.Evaluate(L"$inherited") == 1 && replacement.customElementRecords.empty(),
		"the game draw executes the list without substituting an implicit quad for the indexed element");
	Check(hostDraw.list->Close());
	TestPresentIndirectDraws(device, queue, chain, dir, load);
	for (const auto *name : {L"narrow.ib", L"wide.ib", L"auto.ib", L"late.ib", L"indexed-vs.hlsl", L"indexed-ps.hlsl", L"reload-color.hlsl"})
		std::filesystem::remove(dir / name);
}

ComPtr<ID3D12PipelineState> MakeVertexIdAuditPipeline(ID3D12Device *device, bool withPixelShader = false)
{
	constexpr char shader[] = "float4 main(uint id:SV_VertexID):SV_Position{return float4(id,0,0,1);}";
	ComPtr<ID3DBlob> vs;
	Check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0",
		0, 0, &vs, nullptr));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc(
		{}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &desc);
	desc.pRootSignature = Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
	desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	ComPtr<ID3DBlob> ps;
	if (withPixelShader) {
		constexpr char pixel[] = "void main(){}";
		Check(D3DCompile(pixel, sizeof(pixel) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
		desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	}
	desc.NumRenderTargets = 0;
	desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	DX12RecordGraphicsPipelineState(pipeline.Get(), &desc);
	return pipeline;
}

void LoadPresentFixture(const std::filesystem::path &root, const std::string &ini,
	DX12ModLoadReason reason = DX12ModLoadReason::Initial)
{
	std::ofstream(root) << "[Constants]\n" << ini;
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, reason), "load Present fixture");
	DX12HotPathState::Update();
}

void TestDeferredGraphicsPresetSignals(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain3 *chain)
{
	using Vm = MigotoCommandVmUtils;
	Vm::State vm;
	const auto dir = CreateAuditFixtureDirectory(L"graphics-presets-", "create graphics preset fixture");
	const auto root = dir / L"main.ini";
	const auto load = [&](const std::string &ini) { LoadPresentFixture(root, ini); };
	std::ofstream(dir / L"preset-vs.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{"
		"return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / L"preset-red.hlsl") << "float4 main():SV_Target{return float4(1,0,0,1);}";
	std::ofstream(dir / L"preset-blue.hlsl") << "float4 main():SV_Target{return float4(0,0,1,1);}";
	const std::string config =
		"global $draw=1\nglobal $veto=0\nglobal $duplicate=0\nglobal $gate=0\nglobal $body=0\nglobal $wrong=0\n"
		"[PresetPair]\nunique_triggers_required=2\n$gate=7\n[PresetPostBody]\n$body=9\n[PresetWrong]\n$wrong=1\n"
		"[Present]\nif 0\nchecktextureoverride=vb0\nendif\npreset=Pair\nrun=CustomShaderUnder\n"
		"$duplicate=0\nrun=CustomShaderOver\n$duplicate=1\nrun=CustomShaderOver\nrun=CustomShaderMissing\n"
		"[CustomShaderUnder]\nvs=preset-vs.hlsl\nps=preset-red.hlsl\ncull=none\ndraw=3,0\n"
		"[CustomShaderOver]\nmax_executions_per_frame=1\nvs=preset-vs.hlsl\nps=preset-blue.hlsl\ncull=none\n"
		"local $visible=$draw\nif $visible\npreset=Pair\nlocal $emit=0\n$emit=1\nif $emit\npost preset=PostBody\nendif\n"
		"if $veto || $duplicate\npost exclude_preset=Pair\nendif\ndraw=3,0\nendif\n"
		"[CustomShaderMissing]\nvs=preset-vs.hlsl\nps=missing-preset-ps.hlsl\npreset=Wrong\ndraw=3,0\n";
	load("global $physical=0\nglobal $other=0\n[KeyHeld]\nkey=CTRL F24\ntype=hold\n$physical=1\n"
		"[KeyAlsoHeld]\nkey=CTRL F24\ntype=hold\n$other=1\n");
	static bool physical = false;
	static unsigned rightCtrlReads = 0;
	const auto sampleInput = [&](bool beforeSubmit) {
		std::optional<DX12FrameInput> input(std::in_place);
		input->generation = DX12ModGetReloadGenerationFast();
		physical = beforeSubmit;
		rightCtrlReads = 0;
		DX12ModCaptureFrameKeyboard(input, [](int vk) {
			if (vk == VK_RCONTROL)
				++rightCtrlReads;
			return physical && (vk == VK_RCONTROL || vk == VK_F24);
		});
		Require(rightCtrlReads == 1, "two bindings share the same physical right-control read");
		physical = !beforeSubmit;
		DX12ModProcessIdleFrameKeys(chain, input);
		const double expected = beforeSubmit ? 1.0 : 0.0;
		Require(vm.Evaluate(L"$physical") == expected && vm.Evaluate(L"$other") == expected,
			"key activation and release use the primary entry snapshot across an intervening physical change");
	};
	sampleInput(true);
	sampleInput(false);
	load(config);
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "the mixed Present waits for a game draw");
	auto pipeline = MakeVertexIdAuditPipeline(device);
	const auto gameDraw = [&] {
		List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		ComPtr<ID3D12GraphicsCommandList> wrapped = recording.list;
		void *pointer = wrapped.Detach();
		Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer), "wrap actual game draw");
		wrapped.Attach(static_cast<ID3D12GraphicsCommandList *>(pointer));
		wrapped->SetPipelineState(pipeline.Get());
		wrapped->SetGraphicsRootSignature(Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device));
		wrapped->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VIEWPORT viewport{0, 0, 64, 64, 0, 1};
		const D3D12_RECT rect{0, 0, 64, 64};
		wrapped->RSSetViewports(1, &viewport);
		wrapped->RSSetScissorRects(1, &rect);
		wrapped->DrawInstanced(3, 1, 0, 0);
		Check(wrapped->Close());
		recording.Submit(queue);
		Drain(device, queue);
	};
	const auto present = [&] { Check(chain->Present(0, 0)); };
	present();
	Require(vm.Evaluate(L"$body") == 0, "without a game draw the mixed shader has no invocation");
	const auto before = chain->GetCurrentBackBufferIndex();
	gameDraw();
	gameDraw();
	Check(chain->Present(0, DXGI_PRESENT_TEST));
	Require(vm.Evaluate(L"$gate") == 0 && vm.Evaluate(L"$body") == 0, "a test Present keeps the pending signal group");
	Vm::SetGlobal(L"$draw", 0); // The valid branches were selected at the actual game draw.
	present();
	std::printf("Mixed graphics preset pair=%g post=%g failed-pipeline=%g\n",
		vm.Evaluate(L"$gate"), vm.Evaluate(L"$body"), vm.Evaluate(L"$wrong"));
	Require(vm.Evaluate(L"$gate") == 7 && vm.Evaluate(L"$body") == 9 && vm.Evaluate(L"$wrong") == 0,
		"the submitted element's post preset sees the final pre local and joins its caller before sampling");
	present();
	const auto pixels = ReadPresentPixels(device, queue, chain);
	std::printf("Mixed red/blue overlap pixels %08x %08x\n", pixels[0], pixels[1]);
	Require(chain->GetCurrentBackBufferIndex() == before && pixels == std::array<UINT, 2>{0xffff0000,0xffff0000},
		"the second submitted fullscreen element paints blue over the first red element");
	Require(vm.Evaluate(L"$gate") == 0 && vm.Evaluate(L"$body") == 0, "a later frame without a game draw releases both presets");
	gameDraw();
	present();
	Require(vm.Evaluate(L"$gate") == 0 && vm.Evaluate(L"$body") == 0, "an inactive body draw leaves only the caller signal");
	Vm::SetGlobal(L"$draw", 1);
	Vm::SetGlobal(L"$veto", 1);
	gameDraw();
	present();
	Require(vm.Evaluate(L"$gate") == 0 && vm.Evaluate(L"$body") == 9, "post exclude vetoes only its own preset");
	Drain(device, queue);
	gameDraw();
	load(config);
	present();
	Require(vm.Evaluate(L"$gate") == 0 && vm.Evaluate(L"$body") == 0, "reload discards pending elements and signals of the old generation");
	std::string standalone = config;
	standalone.erase(standalone.find("if 0\n"), std::string("if 0\nchecktextureoverride=vb0\nendif\n").size());
	load(standalone);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "the same shader can run on a standalone Present");
	present();
	Require(vm.Evaluate(L"$gate") == 7 && vm.Evaluate(L"$body") == 9 && vm.Evaluate(L"$wrong") == 0,
		"standalone Present joins caller and submitted body before this frame's Preset sample");
	present();
	Require(vm.Evaluate(L"$gate") == 7 && vm.Evaluate(L"$body") == 9 && vm.Evaluate(L"$wrong") == 0,
		"standalone Present sustains caller and submitted body across the next Preset sample");
	Drain(device, queue);
	const std::array<UINT, 15> arguments{3,1,0,0,0, 3,0,0,0,0, 0,1,0,0,0};
	const std::array<UINT, 3> indices{0,1,2};
	const auto writeBuffer = [&](const wchar_t *name, const auto &data) {
		std::ofstream out(dir / name, std::ios::binary);
		out.write(reinterpret_cast<const char *>(data.data()), sizeof(data));
		Require(out.good(), "write immutable indirect Preset inputs");
	};
	writeBuffer(L"preset-args.buf", arguments);
	writeBuffer(L"preset-indices.ib", indices);
	const std::string indirect =
		"global $offset=0\nglobal $pair=0\nglobal $indexed=0\nglobal $invalid=0\n"
		"[PresetPair]\nunique_triggers_required=2\n$pair=7\n[PresetIndexed]\n$indexed=9\n[PresetInvalid]\n$invalid=8\n"
		"[Present]\npreset=Pair\nib=ResourceIndices\nrun=CustomShaderIndirect\nrun=CustomShaderIndexed\nrun=CustomShaderInvalid\n"
		"[CustomShaderIndirect]\nvs=preset-vs.hlsl\nps=preset-red.hlsl\ncull=none\npreset=Pair\ndrawinstancedindirect=ResourceArgs,$offset\n"
		"[CustomShaderIndexed]\nvs=preset-vs.hlsl\nps=preset-blue.hlsl\ncull=none\npost preset=Indexed\ndrawindexedinstancedindirect=ResourceArgs,$offset\n"
		"[CustomShaderInvalid]\nvs=preset-vs.hlsl\nps=preset-red.hlsl\nexclude_preset=Pair\npreset=Invalid\n"
		"drawinstancedindirect=ResourceArgs,2\ndrawindexedinstancedindirect=ResourceArgs,60\n"
		"[ResourceArgs]\ntype=Buffer\nformat=R32_UINT\nfilename=preset-args.buf\n"
		"[ResourceIndices]\nformat=R32_UINT\nfilename=preset-indices.ib\n";
	load(indirect);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "indirect preset graphics run on the standalone Present");
	const auto checkIndirect = [&](UINT offset, bool hasWork) {
		Vm::SetGlobal(L"$offset", offset);
		present();
		present();
		Require(vm.Evaluate(L"$pair") == (hasWork ? 7 : 0) && vm.Evaluate(L"$indexed") == (hasWork ? 9 : 0) &&
			vm.Evaluate(L"$invalid") == 0, "only validated nonempty indirect and indexed draws signal their presets");
		std::printf("Indirect graphics preset offset=%u pair=%g indexed=%g invalid=%g\n", offset,
			vm.Evaluate(L"$pair"), vm.Evaluate(L"$indexed"), vm.Evaluate(L"$invalid"));
	};
	checkIndirect(0, true);
	Require(ReadPresentPixels(device, queue, chain) == std::array<UINT, 2>{0xffff0000, 0xffff0000},
		"valid indexed indirect draw paints blue over the non-indexed red draw");
	checkIndirect(20, false); // zero instances
	checkIndirect(40, false); // zero vertices or indices
	checkIndirect(0, true);
	auto mixedIndirect = indirect;
	mixedIndirect.insert(mixedIndirect.find("[Present]\n") + std::string("[Present]\n").size(),
		"if 0\nchecktextureoverride=vb0\nendif\nrun=CustomShaderPostIndirect\n");
	mixedIndirect += "[CustomShaderPostIndirect]\nvs=preset-vs.hlsl\nps=preset-red.hlsl\npreset=Invalid\n"
		"draw=3,0\npost drawinstancedindirect=ResourceArgs,0\n";
	load(mixedIndirect);
	gameDraw();
	present();
	Require(vm.Evaluate(L"$pair") == 0 && vm.Evaluate(L"$indexed") == 0 && vm.Evaluate(L"$invalid") == 0,
		"unsupported game-dependent indirect graphics do not signal");
	Drain(device, queue);
	load("");
	for (const auto *name : {L"preset-vs.hlsl", L"preset-red.hlsl", L"preset-blue.hlsl", L"preset-args.buf", L"preset-indices.ib", L"main.ini"})
		std::filesystem::remove(dir / name);
	std::filesystem::remove(dir);
}

void TestPresetsOnPresent(ID3D12Device *device, IDXGISwapChain1 *chain, IDXGISwapChain1 *secondary,
	const std::filesystem::path &dir, const std::function<void(const std::string &)> &load)
{
	using Vm = MigotoCommandVmUtils;
	Vm::State vm;
	DXGI_PRESENT_PARAMETERS parameters{};
	std::ofstream(dir / L"preset-mod.ini") << "namespace=wardrobe\n[Constants]\nglobal $local=3\npreset=Palette\n"
		"[PresetPalette]\n$local=8\n[CommandListTriggerGlobal]\npreset=Pair\n";
	const std::string ini =
		"global $mode=1\nglobal $allow=1\nglobal $value=2\nglobal $entered=0\nglobal $left=0\n"
		"global $seen=0\nglobal $param_seen=0\nglobal locked $fixed=11\nglobal $root=0\n"
		"global $threshold=2\nx31=5\n[Include]\ninclude=preset-mod.ini\n"
		"[PresetPalette]\n$root=1\n"
		"[PresetPair]\nunique_triggers_required=$threshold\ncondition=$allow && res_width>0\n"
		"$value=3+4\nx31=9\n$fixed=20\nrun=CommandListCallback\n"
		"[CommandListCallback]\n$entered=$value\npost $left=$value\n"
		"post preset=PresetPair\npost preset=Pair\n"
		"[CommandListFirst]\npreset=pAiR\n"
		"[Present]\n$seen=$value\n$param_seen=x31\nif $mode>0\nrun=CommandListFirst\nrun=CommandListFirst\nendif\n"
		"if $mode>1\npost run=CommandList\\wardrobe\\TriggerGlobal\nendif\n"
		"if $mode>2\npost exclude_preset=PresetPair\nendif\n";
	load(ini);
	const auto frame = [&](int mode) {
		Vm::SetGlobal(L"$mode", mode);
		Check(chain->Present1(0, 0, &parameters));
	};
	frame(1);
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$\\wardrobe\\local") == 8 && vm.Evaluate(L"$root") == 0,
		"Constants signals a local preset for the first primary Present, with local priority over the global name");
	frame(2);
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$\\wardrobe\\local") == 3,
		"repeated calls to a single preset statement count once, and an untriggered preset restores its target");
	Check(chain->Present(0, DXGI_PRESENT_TEST));
	Check(secondary->Present(0, 0));
	Require(vm.Evaluate(L"$entered") == 0, "test and secondary presents do not consume pending preset signals");
	frame(2);
	Require(vm.Evaluate(L"$entered") == 2 && vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$value") == 7 &&
		vm.Evaluate(L"x31") == 9 && vm.Evaluate(L"$fixed") == 11,
		"two distinct commands activate after Present pre, after callbacks see the previous values");
	Vm::SetGlobal(L"$allow", 0);
	frame(3);
	Require(vm.Evaluate(L"$seen") == 7 && vm.Evaluate(L"$param_seen") == 9 && vm.Evaluate(L"$value") == 7,
		"preset condition gates activation only");
	frame(0);
	Require(vm.Evaluate(L"$left") == 7 && vm.Evaluate(L"$value") == 2 && vm.Evaluate(L"x31") == 5,
		"exclusion overrides both triggers and restores named and IniParams scalars");
	frame(2);
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$param_seen") == 5 && vm.Evaluate(L"$value") == 2,
		"a failed activation condition consumes the current signals");
	Vm::SetGlobal(L"$allow", 1);
	frame(1);
	Require(vm.Evaluate(L"$value") == 7 && vm.Evaluate(L"x31") == 9,
		"a fresh pair of triggers retries a condition that previously failed");
	frame(0);
	frame(0);
	Require(vm.Evaluate(L"$value") == 7, "a release callback can supply distinct signals for the following frame");
	frame(2);
	const auto missingConfig = dir / L"absent-preset-config.ini";
	Require(!DX12ModRuntimeLoad(missingConfig.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"a missing configuration rejects the attempted reload");
	frame(0);
	Require(vm.Evaluate(L"$value") == 7, "a rejected reload preserves the active generation and pending preset signals");
	const auto stale = gKeyCommandLists.at(L"commandlistcallback").post;
	load(ini);
	for (const auto &action : stale)
		if (action.presetCommand)
			action.presetCommand->Run();
	frame(0);
	Require(vm.Evaluate(L"$seen") == 2 && vm.Evaluate(L"$value") == 2 && vm.Evaluate(L"$entered") == 0,
		"reloading clears the old signals and old recordings cannot affect a new preset");
	std::filesystem::remove(dir / L"preset-mod.ini");
	load("global $caller_signal=0\nglobal $body_signal=0\n[PresetCallerSide]\n$caller_signal=5\n"
		"[PresetElementBody]\n$body_signal=7\n[CommandListIssueElement]\npreset=CallerSide\nrun=CustomShaderDeferred\n"
		"[CustomShaderDeferred]\nvs=paint-vs.hlsl\nps=paint-ps.hlsl\npreset=ElementBody\ndraw=3,0\n");
	{
		List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		const DX12IaHashState ia{};
		DX12ModIaReplacement replacement;
		DX12CommandListExecutor executor(device, recording.list.Get(), ia, {}, &replacement);
		executor.SetExecutionMode(false, false);
		executor.RunCommandList(gCommandLists.at(L"CustomShaderDeferred"), 0, false, nullptr);
		Require(replacement.customElementRecords.empty(), "a cache pre-scan never records or signals the graphics element");
		executor.SetExecutionMode(true, true);
		executor.RunCommandList(gCommandLists.at(L"CommandListIssueElement"), 0, false, nullptr);
		Require(replacement.customElementRecords.size() == 1 && replacement.customElementRecords[0].drawCount == 3,
			"the drawing command actually records the separate VS/PS element");
	}
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$caller_signal") == 5, "the drawing caller can signal a preset before recording a deferred element");
	Require(vm.Evaluate(L"$body_signal") == 0, "an unsubmitted element recording cannot signal a preset");

	load("global $fade=2\ny511=3\npreset=Fade\n[PresetFade]\n$fade=10\ny511=19\n$invalid=4\n"
		"transition=100\ntransition_type=cosine\nrelease_transition=100\n");
	const auto sample = [](ULONGLONG tick) {
		Bunny::UpdatePresets(gPresets, gKeyFrame, [](const auto &, bool) {}, [tick] { return tick; });
	};
	sample(1000);
	gKeyFrame.Update(1025);
	const auto quarterCosine = (1.0 - std::cos(3.141592653589793 / 4.0)) / 2.0;
	Require(std::abs(vm.Evaluate(L"$fade") - (2 + 8 * quarterCosine)) < 0.0001 &&
		std::abs(vm.Evaluate(L"y511") - (3 + 16 * quarterCosine)) < 0.0001,
		"a preset schedules both the scalar and component with its parsed cosine duration");
	gKeyFrame.Update(1050);
	sample(1050);
	gKeyFrame.Update(1100);
	Require(vm.Evaluate(L"$fade") == 4 && vm.Evaluate(L"y511") == 7,
		"releasing during a fade starts from each current value with its own linear duration");
	gKeyFrame.Update(1150);
	bool missing = false;
	Vm::LookupVariable({}, L"$invalid", nullptr, &missing);
	Require(vm.Evaluate(L"$fade") == 2 && vm.Evaluate(L"y511") == 3 && missing,
		"the release restores the original scalar and component without creating undeclared targets");

	load("global $limited_runs=0\nglobal $limited_posts=0\nglobal $gpu_leak=0\npreset=Trigger\n"
		"[PresetTrigger]\nrun=CommandListActivate\n[CommandListActivate]\nrun=CustomShaderScalar\n"
		"run=CustomShaderScalar\nrun=CustomShaderNeedsGpu\n"
		"[CustomShaderScalar]\nmax_executions_per_frame=1\n$limited_runs=$limited_runs+1\n"
		"post $limited_posts=$limited_posts+1\n[CustomShaderNeedsGpu]\ncs=shader-unavailable.hlsl\n$gpu_leak=1\n"
		"[Present]\nrun=CustomShaderScalar\n");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$limited_runs") == 1 && vm.Evaluate(L"$limited_posts") == 1 && vm.Evaluate(L"$gpu_leak") == 0,
		"two Preset callback calls and a Present share one scalar shader admission, while a compute shader needs a GPU context");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$limited_runs") == 2 && vm.Evaluate(L"$limited_posts") == 2,
		"the following Present can admit the scalar shader again");
}

void TestPoolSlotLimitLifetime(const std::filesystem::path &root)
{
	LoadPresentFixture(root,
		"[PoolPinned]\ntype=Buffer\nstride=4\npool_size=1\npool_index_type=ring\nmax_copies_per_frame=1\n"
		"[PoolReplacement]\ntype=Buffer\nstride=4\npool_size=2\npool_index_type=ring\nmax_copies_per_frame=1\n");
	Bunny::TexturePoolOperand slot;
	Bunny::CommandListAction replace;
	Require(Bunny::ParseTexturePoolOperand(L"PoolPinned[1]", L"", slot, nullptr, true) &&
		Bunny::MigotoCommandListParser::ParseActionFromEntry(L"poolpinned", L"copy_desc PoolReplacement", &replace) &&
		replace.poolReference && replace.poolReference->directive == Bunny::PoolDirectiveKind::CopyMetadata,
		"parse a limited slot and a whole-pool metadata replacement");
	MigotoCommandVmUtils::State vm;
	std::wstring name;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto resolve = [&](UINT64 expected, std::shared_ptr<Bunny::CommandFrameLimit> &owner) {
		return DX12ResolveGeneralPoolSlotName(slot, L"", vm, expected, true, false, name, &owner);
	};
	std::shared_ptr<Bunny::CommandFrameLimit> current;
	{
		std::shared_ptr<Bunny::CommandFrameLimit> owner;
		Require(resolve(generation, owner) && owner && name.ends_with(L"[0]"),
			"index one wraps to the only physical slot");
		Bunny::ResourceCopyAdmission pending(owner.get());
		// Force the metadata change between resolving the slot and admitting the copy.
		bool applied = false;
		std::jthread writer([&replace, generation, &applied] {
			MigotoCommandVmUtils::State writerVm;
			applied = DX12CommandListExecutor::AssignNamedReference(replace, nullptr, nullptr, nullptr,
				generation, nullptr, &writerVm);
		});
		writer.join();
		Require(applied && resolve(generation, current) && current && name.ends_with(L"[1]"),
			"the larger ring exposes physical slot one after copy_desc");
		Require(pending.Enter() && !owner->Enter(),
			"an admission already in progress remains valid across the metadata change");
	}

	const std::weak_ptr<Bunny::CommandFrameLimit> retired = current;
	{
		std::shared_ptr<Bunny::CommandFrameLimit> owner;
		Require(resolve(generation, owner) && owner == current, "repeat resolution shares the slot quota");
		Bunny::ResourceCopyAdmission pending(owner.get());
		LoadPresentFixture(root,
			"[PoolPinned]\ntype=Buffer\nstride=4\npool_size=2\npool_index_type=ring\nmax_copies_per_frame=2\n"
			"[PoolUnlimited]\ntype=Buffer\nstride=4\npool_size=1\npool_index_type=ring\n",
			DX12ModLoadReason::UserReload);
		Require(!resolve(generation, current) && !current, "stale resolution drops the previous owner");
		Require(resolve(DX12ModGetReloadGenerationFast(), current) && current && current != owner,
			"reload publishes a new quota for the same physical slot");
		Require(pending.Enter() && !owner->Enter(), "a delayed admission still uses its pre-reload quota");
	}
	Require(retired.expired(), "the previous quota is released after the delayed copy finishes");
	Require(current->Enter() && current->Enter() && !current->Enter(),
		"the reloaded slot has an independent two-copy allowance");
	Bunny::TexturePoolOperand unlimited;
	Require(Bunny::ParseTexturePoolOperand(L"PoolUnlimited[0]", L"", unlimited, nullptr, true) &&
		DX12ResolveGeneralPoolSlotName(unlimited, L"", vm, DX12ModGetReloadGenerationFast(), true, false, name, &current) &&
		!current, "an unlimited slot clears the previous owner");
}

void TestCustomShaderLimitConfiguration()
{
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[CustomShaderA]\nmax_executions_per_frame=2\n"
		L"[ResourceA]\nmax_copies_per_frame=1\n[ResourceB]\nmax_copies_per_frame=1\n"
		L"[CustomShaderB]\nmax_executions_per_frame=1\n[CustomShaderInvalid]\nmax_executions_per_frame=bogus\n") &&
		ini.AppendParse(L"[CustomShaderA]\nmax_executions_per_frame=0\n"
			L"[ResourceA]\nmax_copies_per_frame=0\n[CommandListReset]\nreset_per_frame_limits=rEsOuRcEa\nreset_per_frame_limits=resourceb\n"
			L"reset_per_frame_limits=cUsToMsHaDeRa\nreset_per_frame_limits=customshaderB\n",
			L"mod.ini", L"", L"mod"), "parse root and namespaced shader limits");
	Bunny::CommandListMap lists;
	std::vector<std::wstring> warnings;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists, {}, &warnings);
	MigotoCommandVmUtils::GlobalVariables declarations;
	Bunny::ResourceMap resources;
	const auto limits = Bunny::CollectCommandFrameLimits(lists, Bunny::MigotoResourceParser::ParseSections(ini, resources,
		Bunny::TextureColorSpace::Automatic, 0, declarations, warnings));
	auto *firstResource = Bunny::FindCommandFrameLimit(limits.get(), L"resourcea");
	auto *secondResource = Bunny::FindCommandFrameLimit(limits.get(), L"resourceb");
	Require(firstResource && firstResource->Enter() && secondResource && secondResource->Enter(), "parse independent resource limits");
	auto *a = Bunny::FindCommandFrameLimit(limits.get(), L"customshadera");
	auto *b = Bunny::FindCommandFrameLimit(limits.get(), L"customshaderb");
	Require(a && b && warnings.size() == 1 && !Bunny::FindCommandFrameLimit(limits.get(), L"customshaderinvalid"),
		"invalid limits use the unlimited default and report a warning");
	std::atomic<unsigned> admitted = 0;
	{
		std::vector<std::jthread> workers;
		for (unsigned i = 0; i < 8; ++i)
			workers.emplace_back([&] { if (a->Enter()) ++admitted; });
	}
	Require(admitted == 2 && b->Enter() && !b->Enter(), "concurrent calls share the configured number of admissions");
	const auto &resets = lists.at(Bunny::IniDocumentText::MakeNamespacedSectionName(L"CommandListReset", L"mod")).actions;
	MigotoCommandVmUtils::State vm;
	for (const auto &action : resets)
		ApplyDx12CommandVmAction(vm, action, false, limits.get());
	Require(!firstResource->Enter() && secondResource->Enter(), "resource reset respects local shadowing and global fallback");
	Require(!a->Enter() && b->Enter(), "an unlimited local shader shadows its global namesake and missing local targets fall back");
}

template<class Load>
void TestNamedResourceFrameLimits(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain1 *chain, const Load &load)
{
	const std::string fixture =
		"global $budget=2\nglobal $step=0\n[ResourceDest]\nmax_copies_per_frame=$budget\n"
		"[ResourceFailed]\nstride=8\nmax_copies_per_frame=1\n[ResourceEmpty]\n[ResourceA]\ntype=Buffer\nformat=R32_UINT\ndata=07000000\n"
		"[ResourceB]\ntype=Buffer\nformat=R32_UINT\ndata=09000000\n"
		"[PoolGuard]\ntype=Buffer\nstride=4\npool_index_type=ring\npool_size=3\nmax_copies_per_frame=2\n"
		"[PoolStride]\ntype=Buffer\nstride=8\npool_index_type=ring\npool_size=1\nmax_copies_per_frame=2\n"
		"[Present]\nif $step==1\nResourceDest=ref ResourceA\nResourceDest=ref ResourceA\nResourceDest=ref ResourceB\n"
		"else if $step==2\nResourceDest=ref ResourceEmpty unless_null\nelse if $step==3\nResourceDest=null unless_null\n"
		"else if $step==4\nreset_per_frame_limits=ResourceDest\nResourceDest=ref ResourceEmpty unless_null\nResourceDest=ref ResourceEmpty\nResourceDest=ref ResourceB\n"
		"else if $step==5\nResourceDest=ref ResourceA\nendif\n"
		"[CommandListCopyTwice]\nResourceDest=copy ResourceA\nResourceDest=copy ResourceB\n"
		"ResourceFailed=null\nResourceFailed=copy ResourceA\nResourceFailed=ref ResourceB\n"
		"PoolGuard[0]=ref ResourceB\nPoolGuard[0]=ref ResourceA\nPoolGuard[0]=copy ResourceB\n"
		"PoolGuard[1]=ref ResourceA\nPoolGuard[1]=ref ResourceB\nPoolGuard[1]=copy_desc ResourceA\n"
		"PoolGuard[2]=ref ResourceA\nPoolGuard[2]=copy ResourceB\nPoolGuard[2]=ref ResourceA\n"
		"PoolStride[0]=ref ResourceA\nPoolStride[0]=copy ResourceB\nPoolStride[0]=ref ResourceB\n";
	load(fixture);
	DX12PresentCall present;
	const auto run = [&](unsigned step) {
		MigotoCommandVmUtils::SetGlobal(L"$step", step);
		DX12ModRunPresentPhase(chain, present, false);
		return gResourceAliases.Resolve(L"ResourceDest");
	};
	Require(run(1) == L"ResourceA", "a repeated nonnull reference consumes another assignment");
	Require(run(2) == L"ResourceA", "an empty source with unless_null preserves an exhausted destination");
	Require(run(3) == L"null", "literal null clears an exhausted destination even with unless_null");
	Require(run(4) == L"ResourceB", "reset opens the destination and an empty runtime source clears without charging it");
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap named copy test device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	auto ia = EmptyIaHashState();
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor executor(device, native, ia, {}, &replacement);
	executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListCopyTwice"}, {}}, true);
	Require(bool(executor.mComputeSession), "record named buffer copies");
	Require(gResourceAliases.Resolve(L"ResourceFailed") == L"null",
		"a nonnull copy consumes its allowance before incompatible destination stride fails");
	const auto &copies = executor.mComputeSession->snapshots;
	const std::wstring slot0 = L"\x1fpoolguard[0]", slot1 = L"\x1fpoolguard[1]", slot2 = L"\x1fpoolguard[2]";
	Require(gResourceAliases.Resolve(slot0) == L"ResourceA" && gResourceAliases.Resolve(slot1) == L"ResourceB" &&
		!copies.contains(slot0) && !copies.contains(slot1),
		"rejected pool copy and copy_desc preserve their previous aliases");
	const std::wstring strideSlot = L"\x1fpoolstride[0]";
	Require(gResourceAliases.Resolve(strideSlot) == L"ResourceA" && !copies.contains(strideSlot),
		"a copy rejected by destination stride preserves the alias and consumes the second allowance");
	const auto committed = copies.find(slot2);
	Require(gResourceAliases.Resolve(slot2) == slot2 && committed != copies.end() &&
		committed->second.resource && committed->second.byteWidth == sizeof(UINT),
		"successful pool copy replaces only its own alias with a buffer snapshot");
	const auto first = copies.find(L"resourcedest");
	Require(first != copies.end() && first->second.resource && first->second.byteWidth == sizeof(UINT),
		"an exhausted copy preserves the preceding snapshot");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK);
	auto *source = DX12WrapperRuntimeUtils::UnwrapResource(first->second.resource.Get());
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
	native->ResourceBarrier(1, &barrier);
	native->CopyBufferRegion(readback.Get(), 0, source, first->second.resourceOffset, sizeof(UINT));
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	native->ResourceBarrier(1, &barrier);
	barrier.Transition.pResource = DX12WrapperRuntimeUtils::UnwrapResource(committed->second.resource.Get());
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	native->ResourceBarrier(1, &barrier);
	native->CopyBufferRegion(readback.Get(), sizeof(UINT), barrier.Transition.pResource, committed->second.resourceOffset, sizeof(UINT));
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	native->ResourceBarrier(1, &barrier);
	Check(commands.list->Close());
	ID3D12CommandList *batch[]{native};
	// This raw queue bypasses the wrapper's wait for asynchronous DEFAULT-buffer uploads.
	DX12UploadChannelWaitOnQueue(queue);
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue);
	const D3D12_RANGE bytes{0, 2 * sizeof(UINT)}, noWrite{};
	void *mapped = nullptr;
	Check(readback->Map(0, &bytes, &mapped));
	const auto value = *static_cast<const UINT *>(mapped);
	const auto poolValue = static_cast<const UINT *>(mapped)[1];
	readback->Unmap(0, &noWrite);
	Require(poolValue == 9, "the admitted pool copy stores the new source bytes");
	Require(value == 7, "Present reference and GPU copies share one destination allowance");
	MigotoCommandVmUtils::SetGlobal(L"$step", 0);
	Check(chain->Present(0, 0));
	Require(run(5) == L"ResourceA", "native Present renews the destination allowance");
	load(fixture);
	Require(gResourceAliases.Resolve(slot0) == slot0 && gResourceAliases.Resolve(slot1) == slot1 &&
		gResourceAliases.Resolve(strideSlot) == strideSlot,
		"reload clears retained pool aliases");
	Require(run(1) == L"ResourceA", "reload creates a fresh resource allowance in the same frame");
}

#include "present_texture_ring_pool.inc"

void TestPresentCommandLists(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain1 *chain, IDXGISwapChain1 *secondary)
{
	using Vm = MigotoCommandVmUtils;
	const auto dir = CreateAuditFixtureDirectory(L"present-phases-", "create Present fixture");
	const auto root = dir / L"main.ini";
	const auto load = [&](const std::string &ini) { LoadPresentFixture(root, ini); };
	Vm::State vm;
	DXGI_PRESENT_PARAMETERS parameters{};
	for (const auto &sample : migoto::tests::presentPhaseCases) {
		load(migoto::tests::PresentPhaseIni(sample.explicitRun));
		Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "standalone Present is never claimed by a draw");
		Vm::SetGlobal(L"$mode", sample.mode);
		const LONG before = DX12RuntimeState::GetPresentCount();
		Check(chain->Present(0, DXGI_PRESENT_TEST));
		Check(secondary->Present1(0, 0, &parameters));
		Require(vm.Evaluate(L"$a") == 0 && vm.Evaluate(L"$b") == 0 && DX12RuntimeState::GetPresentCount() == before,
			"test and secondary presents leave both phases untouched");
		if (sample.explicitRun)
			Check(chain->Present1(0, 0, &parameters));
		else
			Check(chain->Present(0, 0));
		for (size_t i = 0; i < sample.values.size(); ++i)
			Require(vm.Evaluate(migoto::tests::presentPhaseNames[i]) == sample.values[i],
				"drawless Present executes each phase and unwinds nested abort like DX11");
		Require(vm.Evaluate(L"$before") == before && vm.Evaluate(L"$after") == before + 1,
			"pre and post observe opposite sides of native Present");
	}

	load(std::string(lateChildFixture) + "[Present]\nrun=CommandListParent\n");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$entered") == 0 && vm.Evaluate(L"$seen") == 1 && vm.Evaluate(L"$outer") == 51,
		"Present post can enter a named child skipped before the first frame");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$entered") == 1 && vm.Evaluate(L"$seen") == 8 && vm.Evaluate(L"$outer") == 51,
		"Present pre initializes the same local once its condition opens");

	load(std::string(lateChildFixture) + "[PresetLate]\nrun=CommandListParent\n[Present]\nif !$gate\npreset=Late\nendif\n");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$gate") == 1 && vm.Evaluate(L"$entered") == 0 && vm.Evaluate(L"$seen") == -1,
		"preset activation only runs the parent pre phase");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$seen") == 1 && vm.Evaluate(L"$outer") == 51,
		"preset release enters a fresh child local without writing the global");

	TestNamedResourceFrameLimits(device, queue, chain, load);
	load("global $present_gate=0\n[Rendering]\ndraw_has_override_slots=ps-t3\n"
		"[TextureOverrideGate]\nmatch_width=1\n[Present]\n$present_gate=draw_has_override\n");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$present_gate") == 1, "a standalone Present has no graphics draw to filter");

	TestCustomShaderLimitConfiguration();
	TestPoolSlotLimitLifetime(root);
	const std::string limitFixture =
		"global $ceiling=2\nglobal $entries=0\nglobal $posts=0\nglobal $other=0\n"
		"[Present]\nrun=CommandListRepeat\nif 0\nreset_per_frame_limits=CustomShaderLimited\nendif\n"
		"run=CustomShaderLimited\nrun=CustomShaderOther\npost reset_per_frame_limits=CustomShaderLimited\n"
		"[CommandListRepeat]\nrun=CustomShaderLimited\nrun=CustomShaderLimited\nrun=CustomShaderLimited\n"
		"[CustomShaderLimited]\nmax_executions_per_frame=$ceiling\n$entries=$entries+1\npost $posts=$posts+1\n"
		"[CustomShaderOther]\nmax_executions_per_frame=1\n$other=$other+1\n";
	load(limitFixture);
	DX12PresentCall limitCall;
	DX12ModRunPresentPhase(chain, limitCall, false);
	DX12ModRunPresentPhase(chain, limitCall, false);
	Require(vm.Evaluate(L"$entries") == 2 && vm.Evaluate(L"$posts") == 2 && vm.Evaluate(L"$other") == 1,
		"Present limits count one call for both halves and ignore resets in inactive branches");
	DX12ModRunPresentPhase(chain, limitCall, true);
	DX12ModRunPresentPhase(chain, limitCall, false);
	Require(vm.Evaluate(L"$entries") == 4 && vm.Evaluate(L"$posts") == 4 && vm.Evaluate(L"$other") == 1,
		"explicit post reset reopens only its named shader in the same native frame");
	Check(chain->Present(0, 0));
	DX12ModRunPresentPhase(chain, limitCall, false);
	Require(vm.Evaluate(L"$other") == 2, "a real Present renews an exhausted shader without an explicit reset");
	load(limitFixture);
	DX12ModRunPresentPhase(chain, limitCall, false);
	Require(vm.Evaluate(L"$entries") == 2 && vm.Evaluate(L"$other") == 1,
		"reloading in the same frame creates a fresh shader allowance");

	WriteSinglePixelDds(dir / L"black.dds", 0xff000000);
	WriteSinglePixelDds(dir / L"white.dds", 0xffffffff);
	std::ofstream(dir / L"paint-vs.hlsl") << "float4 main(uint i:SV_VertexID):SV_Position{"
		"return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / L"paint-ps.hlsl") << "Texture1D<float4> p:register(t120);Texture2D<float4> tex:register(t3);"
		"float4 main(float4 pos:SV_Position):SV_Target{float2 v=p.Load(int2(1,0)).xy;"
		"if((pos.x>=32)!=(v.x>0))discard;float4 sampleColor=tex.Load(int3(0,0,0));if(sampleColor.r!=v.x||sampleColor.a!=1)return float4(1,0,1,1);"
		"if(v.y>0)return v.x>0?float4(0,0,1,1):float4(1,0,0,1);"
		"return v.x>0?float4(1,1,0,1):float4(0,1,0,1);}";

	load("global $paint=1\nglobal $runs=0\n[Present]\nif $paint\ny1=1\nrun=CustomShaderPaint\nrun=CustomShaderPaint\n"
		"post y1=0\npost run=CustomShaderPaint\nendif\n[CustomShaderPaint]\nmax_executions_per_frame=1\nvs=paint-vs.hlsl\nps=paint-ps.hlsl\n"
		"cull=none\no0=set_viewport bb\n$runs=$runs+1\nResourceChoice=ref ResourceWhite\nResourceTemp=ref ResourceChoice\n"
		"ResourceChoice=ref ResourceBlack\nps-t3=ref ResourceChoice\nResourceChoice=null\nps-t3=ResourceChoice unless_null\nx1=0\ndraw=3,0\n"
		"ps-t3=ref ResourceTemp\nResourceTemp=null\n"
		"x1=1\ndrawinstanced=3,1,0,0\n[ResourceBlack]\nfilename=black.dds\n[ResourceWhite]\nfilename=white.dds\n");
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "standalone graphics uses the swap chain");
	ComPtr<IDXGISwapChain3> chain3;
	Check(chain->QueryInterface(IID_PPV_ARGS(&chain3)));
	const auto previous = chain3->GetCurrentBackBufferIndex();
	Check(chain->Present1(0, 0, &parameters));
	Require(vm.Evaluate(L"$runs") == 2 && chain3->GetCurrentBackBufferIndex() != previous,
		"implicit and explicit shader calls each execute once across a flip");
	const auto postPixels = ReadPresentPixels(device, queue, chain3.Get());
	if (postPixels != std::array<UINT, 2>{0xff00ff00,0xff00ffff})
		std::fprintf(stderr, "Unexpected paint pixels %08x %08x\n", postPixels[0], postPixels[1]);
	Require(postPixels == std::array<UINT, 2>{0xff00ff00,0xff00ffff},
		"post renders both parameter snapshots to the new back buffer");
	Vm::SetGlobal(L"$paint", 0);
	Check(chain->Present(0, 0));
	Require(chain3->GetCurrentBackBufferIndex() == previous && vm.Evaluate(L"$runs") == 2 &&
		ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{0xff0000ff,0xffff0000},
		"pre renders both draws into the previously presented flip-sequential buffer");

	// Present 2D UI overlay saving and restoring ps-t127 (`ResourceSaved = ref ps-t127` /
	// `ps-t127 = ref ResourceSaved`) must stay on the native swap-chain Present program and
	// preserve outer bindings across nested UI draws without dropping high-slot textures.
	std::ofstream(dir / L"slot127-ps.hlsl") <<
		"Texture1D<float4> p:register(t120);Texture2D<float4> art:register(t127);"
		"float4 main(float4 pos:SV_Position):SV_Target{"
		"if((pos.x>=32)!=(p.Load(int2(1,0)).x>0))discard;"
		"uint w=0,h=0;art.GetDimensions(w,h);if(w==0||h==0)return float4(1,0,1,1);"
		"return art.Load(int3(0,0,0));}";
	load("[Present]\npost ps-t127=ResourceBlack\npost x1=0\npost run=CommandListNestedMenu\n"
		"post x1=1\npost run=CustomShaderMenu127\npost ps-t127=null\n"
		"[CommandListNestedMenu]\nResourceSaved127=ref ps-t127\n"
		"ps-t127=ResourceWhite\nrun=CustomShaderMenu127\nps-t127=ref ResourceSaved127\n"
		"[CustomShaderMenu127]\nvs=paint-vs.hlsl\nps=slot127-ps.hlsl\ncull=none\no0=set_viewport bb\ndraw=3,0\n"
		"[ResourceBlack]\nfilename=black.dds\n[ResourceWhite]\nfilename=white.dds\n[ResourceSaved127]\n");
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(),
		"Present ps-t127 save/restore stays on the standalone swap-chain Present program");
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{0xffffffff, 0xff000000},
		"Present ps-t127 save/restore binds high-slot UI texture and restores outer ps-t127 binding");
	load("[Present]\npost ResourceSaved127=ref ResourceWhite\npost ps-t127=null\n"
		"post ResourceSaved127=ref ps-t127 unless_null\npost x1=0\npost ps-t127=ref ResourceSaved127\n"
		"post run=CustomShaderMenu127\npost ps-t127=null\npost ResourceSaved127=ref ps-t127\n"
		"post x1=1\npost ps-t127=ref ResourceSaved127\npost run=CustomShaderMenu127\npost ps-t127=null\n"
		"[CustomShaderMenu127]\nvs=paint-vs.hlsl\nps=slot127-ps.hlsl\ncull=none\no0=set_viewport bb\ndraw=3,0\n"
		"[ResourceWhite]\nfilename=white.dds\n[ResourceSaved127]\n");
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(),
		"Present ps-t127 unless_null and null capture stay on standalone Present");
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{0xffffffff, 0x00000000},
		"Present ps-t127 unless_null preserves prior saved texture while bare ref clears on unbound slot");
	load("[Constants]\nglobal $slot = 127\n[Present]\npost ps-t127=ResourceBlack\n"
		"post ResourceSaved127=ref ps-t[$slot]\npost run=CustomShaderMenu127\n"
		"[CustomShaderMenu127]\nvs=paint-vs.hlsl\nps=slot127-ps.hlsl\ncull=none\no0=set_viewport bb\ndraw=3,0\n"
		"[ResourceBlack]\nfilename=black.dds\n[ResourceSaved127]\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(),
		"Present dynamic ps-t[$slot] ref falls back off standalone Present instead of reading slot 0");
	load("[Present]\npost ps-t127=ResourceBlack\n"
		"post ResourceSaved127=ref set_viewport ps-t127\npost run=CustomShaderMenu127\n"
		"[CustomShaderMenu127]\nvs=paint-vs.hlsl\nps=slot127-ps.hlsl\ncull=none\no0=set_viewport bb\ndraw=3,0\n"
		"[ResourceBlack]\nfilename=black.dds\n[ResourceSaved127]\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(),
		"Present ps-tN ref with unsupported copy modifier falls back off standalone Present");
	load("[Present]\nResourceSaved127=ref ps-t0\n[ResourceSaved127]\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(),
		"element-less Present ps-t0 ref stays on game recording path instead of standalone Present");
	std::filesystem::remove(dir / L"slot127-ps.hlsl");
	// Read three 1D slots in the same PS. On each F10 exactly the configured
	// slot must see x7 and both unbound slots must sample as zero.
	std::ofstream(dir / "params-vs.hlsl") <<
		"float4 main(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / "params-ps.hlsl") <<
		"Texture1D<float4> old:register(t120);Texture1D<float4> pair[2]:register(t30);"
		"float4 main():SV_Target{return float4(old.Load(int2(7,0)).x,pair[0].Load(int2(7,0)).x,pair[1].Load(int2(7,0)).x,1);}";
	const std::string drawParams = "[Present]\npost run=CustomShaderParams\n[CustomShaderParams]\n"
		"vs=params-vs.hlsl\nps=params-ps.hlsl\ncull=none\nx7=1\ndraw=3,0\n";
	const std::pair<const char *, UINT> slots[] = {{"", 0xff0000ff}, {"15+16", 0xffff0000},
		{"30", 0xff00ff00}, {"-1", 0xff000000}, {"128", 0xff000000}};
	for (const auto &[setting, color] : slots) {
		const std::string rendering = *setting ? std::string("[Rendering]\nini_params=") + setting + "\n" : "";
		LoadPresentFixture(root, rendering + drawParams, DX12ModLoadReason::UserReload);
		Check(chain->Present(0, 0));
		const auto pixels = ReadPresentPixels(device, queue, chain3.Get());
		if (pixels[0] != color || pixels[1] != color)
			std::fprintf(stderr, "ini_params=%s pixels=%08x,%08x expected=%08x\n", setting, pixels[0], pixels[1], color);
		Require(pixels == std::array<UINT, 2>{color, color},
			"Present PS samples only the selected IniParams register after reload");
	}
	const std::string maskPasses = "[Present]\npost run=CustomShaderBackground\npost run=CustomShaderMasked\n"
		"[CustomShaderBackground]\nvs=params-vs.hlsl\nps=params-ps.hlsl\ncull=none\nx7=0\ndraw=3,0\n"
		"[CustomShaderMasked]\nvs=params-vs.hlsl\nps=params-ps.hlsl\ncull=none\nx7=1\ndraw=3,0\nsample_mask=";
	const std::pair<const char *, UINT> masks[] = {{"0", 0xff000000}, {"F0", 0xff000000},
		{"0x1", 0xff0000ff}, {"1oops", 0xff0000ff}};
	for (const auto &[value, color] : masks) {
		LoadPresentFixture(root, maskPasses + value + "\n", DX12ModLoadReason::UserReload);
		Check(chain->Present(0, 0));
		Require(ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{color, color},
			"standalone Present uses sample bit zero and defaults to all samples for an invalid mask");
	}
	RecordedControllers::hardware = {};
	auto &fadeController = RecordedControllers::hardware.slots[1];
	fadeController.connected = true;
	std::ofstream(root) << "[Constants]\nx7=0\n[KeyFade]\nkey=XB2_A\ntype=hold\nx7=1\ntransition=1000000\n"
		"[Present]\npost run=CustomShaderParams\n[CustomShaderParams]\n"
		"vs=params-vs.hlsl\nps=params-ps.hlsl\ncull=none\ndraw=3,0\n";
	Require(DX12ModRuntimeLoad(root.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload, RecordedControllers::Read),
		"load a Key-driven IniParams shader");
	DX12HotPathState::Update();
	fadeController.state.Gamepad.wButtons = XINPUT_GAMEPAD_A;
	auto readRed = [&] {
		Check(chain->Present(0, 0));
		const auto pixels = ReadPresentPixels(device, queue, chain3.Get());
		Require(pixels[0] == pixels[1] && (pixels[0] & 0xffffff00u) == 0xff000000u,
			"only the shader channel bound to the configured IniParams register changes");
		return pixels[0] & 0xffu;
	};
	Require(readRed() == 0, "shader sees the initial component at activation");
	gKeyFrame.pending.at(L"x7").activation_time = GetTickCount64() - 500000;
	const auto halfway = readRed();
	Require(halfway >= 127 && halfway <= 128, "shader samples the halfway component after the next Present");
	gKeyFrame.pending.at(L"x7").activation_time = GetTickCount64() - 1000001;
	Require(readRed() == 255, "shader sees the completed component");
	fadeController.state.Gamepad.wButtons = 0;
	Require(readRed() == 0, "shader sees the restored component on release");
	std::ofstream(dir / "params-ordinary.hlsl") <<
		"Texture2D<float4> tex:register(t120);Texture1D<float4> params:register(t31);"
		"float4 main():SV_Target{return float4(tex.Load(int3(0,0,0)).r,params.Load(int2(7,0)).x,0,1);}";
	LoadPresentFixture(root, "[Rendering]\nini_params=31\n[Present]\nps-t120=ResourceOrdinary\npost run=CustomShaderParams\n"
		"[CustomShaderParams]\nvs=params-vs.hlsl\nps=params-ordinary.hlsl\ncull=none\nx7=1\ndraw=3,0\n"
		"[ResourceOrdinary]\nfilename=white.dds\n", DX12ModLoadReason::UserReload);
	Require(!DX12ModPresentReplacementPendingForCurrentPresent(), "the old register accepts a normal texture at Present");
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{0xff00ffff, 0xff00ffff},
		"the PS samples the file texture at t120 and IniParams at t31");
	std::ofstream(dir / "params-stage-vs.hlsl") <<
		"Texture1D<float4> params:register(t127);"
		"float4 main(uint i:SV_VertexID,out float v:COLOR):SV_Position{"
		"v=params.Load(int2(7,0)).x;return float4(i==1?3:-1,i==2?3:-1,0,1);}";
	std::ofstream(dir / "params-stage-ps.hlsl") <<
		"float4 main(float4 p:SV_Position,float v:COLOR):SV_Target{return float4(v,0,v,1);}";
	LoadPresentFixture(root, "[Rendering]\nini_params=127\n[Present]\npost run=CustomShaderParams\n"
		"[CustomShaderParams]\nvs=params-stage-vs.hlsl\nps=params-stage-ps.hlsl\ncull=none\nx7=1\ndraw=3,0\n",
		DX12ModLoadReason::UserReload);
	Check(chain->Present(0, 0));
	Require(ReadPresentPixels(device, queue, chain3.Get()) == std::array<UINT, 2>{0xffff00ff, 0xffff00ff},
		"the VS samples IniParams when the pixel shader declares no resources");
	TestPresentIndexBuffers(device, queue, chain3.Get(), secondary, dir, load);
	TestPresentVertexBuffers(device, queue, chain3.Get(), dir, load);
	load("global $mixed=0\n[Present]\n$mixed=$mixed+1\nrun=CommandListHostIA\n"
		"[CommandListHostIA]\nvb0=ResourceHost\ndraw=3,0\n");
	Require(DX12ModPresentReplacementPendingForCurrentPresent(), "mixed graph retains its draw hook");
	Check(chain->Present(0, 0));
	Require(vm.Evaluate(L"$mixed") == 0, "host-dependent graph is not partially executed at Present");
	Drain(device, queue);
	TestPresetsOnPresent(device, chain, secondary, dir, load);
	TestPresentTextureRingPool(device, queue, chain3.Get(), dir);
	load("");
	for (const auto *file : {L"paint-vs.hlsl", L"paint-ps.hlsl", L"params-vs.hlsl", L"params-ps.hlsl",
		L"params-stage-vs.hlsl", L"params-stage-ps.hlsl", L"params-ordinary.hlsl", L"black.dds", L"white.dds", L"main.ini"})
		std::filesystem::remove(dir / file);
	std::filesystem::remove(dir);
}

#include "game_graphics_shaders.inc"

class RenderedRecordingRestore
{
public:
	RenderedRecordingRestore() = default;
	RenderedRecordingRestore(const RenderedRecordingRestore &) = delete;
	RenderedRecordingRestore &operator=(const RenderedRecordingRestore &) = delete;
	~RenderedRecordingRestore() { Restore(); }

	void Restore()
	{
		if (!restored) {
			DX12RuntimeState::RestoreRenderedRecording(saved);
			restored = true;
		}
	}

private:
	DX12RuntimeState::RenderedRecordingSnapshot saved = DX12RuntimeState::SnapshotRenderedRecording();
	bool restored = false;
};

static void TestRenderedRecordingClock(ID3D12Device *device, ID3D12CommandQueue *queue, IDXGISwapChain1 *chain)
{
	const bool previousClock = DX12RuntimeState::UsesRenderedRecordingClock();
	RenderedRecordingRestore restore;
	ComPtr<ID3D12Device> wrapped = device;
	void *result = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &result), "wrap render clock device");
	wrapped.Attach(static_cast<ID3D12Device *>(result));
	DX12RuntimeState::EnableRenderedRecordingClock();
	const auto pipeline = MakeVertexIdAuditPipeline(device);
	auto *root = Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
	List parent(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline.Get());
	List bundle(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_BUNDLE, pipeline.Get());
	const D3D12_VIEWPORT viewport{0, 0, 64, 64, 0, 1};
	const D3D12_RECT scissor{0, 0, 64, 64};
	const auto bindRaster = [&] {
		parent.list->RSSetViewports(1, &viewport);
		parent.list->RSSetScissorRects(1, &scissor);
	};
	const auto submitAndPresent = [&] {
		Check(parent.list->Close());
		ID3D12CommandList *const batch[] = {parent.list.Get()};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue);
		Check(chain->Present(0, 0));
	};
	const auto before = DX12RuntimeState::GetRenderedFrameCount();
	bindRaster();
	parent.list->SetGraphicsRootSignature(root);
	parent.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	parent.list->DrawInstanced(3, 1, 0, 0);
	parent.list->ClearState(nullptr);
	submitAndPresent();
	Require(DX12RuntimeState::GetRenderedFrameCount() == before + 1, "ClearState preserves previously recorded graphics work");

	Check(parent.list->Reset(parent.allocator.Get(), pipeline.Get()));
	bindRaster();
	bundle.list->SetGraphicsRootSignature(root);
	bundle.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	bundle.list->DrawInstanced(3, 1, 0, 0);
	Check(bundle.list->Close());
	parent.list->ExecuteBundle(bundle.list.Get());
	submitAndPresent();
	Require(DX12RuntimeState::GetRenderedFrameCount() == before + 2, "a submitted graphics bundle advances the render clock");

	Check(parent.list->Reset(parent.allocator.Get(), nullptr));
	submitAndPresent();
	Require(DX12RuntimeState::GetRenderedFrameCount() == before + 2, "Reset removes graphics work from the prior recording");
	restore.Restore();
	Require(DX12RuntimeState::UsesRenderedRecordingClock() == previousClock, "rendered recording clock restored");
}

enum class SwapChainAudit { Full, PresentPresets, GameShaders, ReadbackGeometry };

void TestSwapChain(IDXGIFactory4 *factory, ID3D12Device *device, SwapChainAudit audit = SwapChainAudit::Full)
{
	auto first = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto second = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = desc.Height = 64;
	desc.BufferCount = 2;
	desc.SampleDesc.Count = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	ComPtr<IDXGIFactory4> wrappedFactory = factory;
	void *factoryResult = wrappedFactory.Detach();
	Require(DX12Wrapper::WrapDXGIFactoryResult(__uuidof(IDXGIFactory4), &factoryResult), "DXGI wrapper");
	wrappedFactory.Attach(static_cast<IDXGIFactory4*>(factoryResult));
	ComPtr<ID3D12CommandQueue> wrapped = first;
	void *queueResult = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12CommandQueue), &queueResult), "queue wrapper");
	wrapped.Attach(static_cast<ID3D12CommandQueue*>(queueResult));
	ComPtr<IDXGISwapChain1> chain;
	Check(wrappedFactory->CreateSwapChainForComposition(wrapped.Get(), &desc, nullptr, &chain));
	ComPtr<ID3D12CommandQueue> held;
	held.Attach(DX12SwapChainQueues::Acquire(chain.Get()));
	Require(held.Get() == first.Get(), "creation queue");
	if (audit != SwapChainAudit::Full) {
		Check(chain->Present(0, 0));
		ComPtr<IDXGISwapChain3> current;
		Check(chain.As(&current));
		try {
			if (audit == SwapChainAudit::GameShaders)
				TestGameGraphicsShaders(device, first.Get(), wrapped.Get(), current.Get());
			else if (audit == SwapChainAudit::ReadbackGeometry)
				TestPresentPixelGeometry(device, first.Get(), current.Get());
			else
				TestDeferredGraphicsPresetSignals(device, first.Get(), current.Get());
		} catch (...) {
			Drain(device, first.Get());
			throw;
		}
		return;
	}
	const LONG frameBeforePresent = DX12RuntimeState::GetPresentCount();
	const auto samplesBeforePresent = GetExpressionRandomSampleCount();
	Check(chain->Present(0, 0));
	Require(DX12RuntimeState::GetPresentCount() == frameBeforePresent + 1 &&
		GetExpressionRandomSampleCount() == samplesBeforePresent, "wrapped WARP Present advances the frame without sampling");
	MigotoCommandVmUtils::State vm;
	Require(vm.Evaluate(L"frame_number") == frameBeforePresent + 1, "Present updates the INI frame number");
	const double presentTime = vm.Evaluate(L"time");
	DXGI_PRESENT_PARAMETERS parameters{};
	Check(chain->Present1(0, DXGI_PRESENT_TEST, &parameters));
	Require(vm.Evaluate(L"frame_number") == frameBeforePresent + 1 && vm.Evaluate(L"time") == presentTime,
		"test presentation leaves the frame snapshot untouched");
	Check(chain->Present1(0, 0, &parameters));
	Require(vm.Evaluate(L"frame_number") == frameBeforePresent + 2 && vm.Evaluate(L"time") >= presentTime,
		"wrapped Present1 publishes its clock and frame number");
	try {
		ComPtr<IDXGISwapChain1> secondary;
		Check(wrappedFactory->CreateSwapChainForComposition(wrapped.Get(), &desc, nullptr, &secondary));
		TestPresentCommandLists(device, first.Get(), chain.Get(), secondary.Get());
		TestControllerFrameDispatch(chain.Get());
		TestKeyCyclesOnPresent(chain.Get());
		TestForegroundFrameInput(chain.Get());
		TestRenderedRecordingClock(device, wrapped.Get(), chain.Get());
	} catch (...) {
		Drain(device, first.Get()); // The debug layer also requires completion on a failed assertion.
		throw;
	}
	Drain(device, first.Get());
	ComPtr<IDXGISwapChain3> chain3;
	Check(chain.As(&chain3));
	UINT masks[] = {1, 1};
	IUnknown *queues[] = {second.Get(), second.Get()};
	Check(chain->ResizeBuffers(2, 96, 48, desc.Format, 0));
	Require(DX12GetTextureMatchResolution() == (UINT64(96) << 32 | 48), "plain ResizeBuffers publishes texture match dimensions");
	Check(chain3->ResizeBuffers1(2, 64, 64, desc.Format, 0, masks, queues));
	Require(DX12GetTextureMatchResolution() == (UINT64(64) << 32 | 64), "ResizeBuffers1 publishes texture match dimensions");
	ComPtr<ID3D12CommandQueue> current;
	current.Attach(DX12SwapChainQueues::Acquire(chain.Get()));
	Require(current.Get() == second.Get() && held.Get() == first.Get(), "back-buffer queue ownership");
}

void TestOverlay(ID3D12Device *device)
{
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto otherQueue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *channel = Bunny::DX12PresentOverlayChannel::ForDevice(device);
	Require(channel != nullptr, "overlay channel");
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(queue->Wait(gate.Get(), 1));
	std::atomic<bool> releasedByWatchdog{false};
	std::jthread watchdog([&](std::stop_token stop) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		if (!stop.stop_requested()) {
			releasedByWatchdog.store(true);
			gate->Signal(1);
		}
	});
	auto record = [&](bool required, ID3D12CommandQueue *target) {
		if (!channel->BeginRecord(required))
			return false;
		if (required && channel->RecordingSlot() >= Bunny::DX12CustomShaderTableHeap::kHeapSlots)
			return false;
		return channel->Submit(target);
	};
	bool filled = true;
	for (int i = 0; i < 2; ++i)
		filled = filled && record(true, queue.Get());
	const auto begin = std::chrono::steady_clock::now();
	const bool hudGrew = record(false, queue.Get());
	const bool grew = record(true, otherQueue.Get());
	bool hudReserve = true;
	for (UINT i = 0; i < Bunny::DX12CustomShaderTableHeap::kHeapSlots; ++i)
		hudReserve = hudReserve && record(false, otherQueue.Get());
	const bool skipped = channel->BeginRecord(false) == nullptr;
	const auto elapsed = std::chrono::steady_clock::now() - begin;
	watchdog.request_stop();
	Check(gate->Signal(1));
	Drain(device, otherQueue.Get());
	Require(filled && hudGrew && grew && hudReserve && skipped && !releasedByWatchdog.load() &&
		elapsed < std::chrono::milliseconds(500),
		"HUD grows into its reserve without waiting or borrowing descriptor slots for mod work");
	Bunny::DX12PresentOverlayChannel::ClearAll();
}

// Capture the native draw arguments at the hook's callback boundary.
std::vector<std::array<int64_t, 6>> recordedDraws;

DX12IaReplacementExecutorCallbacks RecordingDrawCallbacks()
{
	DX12IaReplacementExecutorCallbacks callbacks;
	callbacks.drawInstanced = [](ID3D12GraphicsCommandList*, UINT count, UINT instances, UINT start, UINT first) {
		recordedDraws.push_back({0, count, instances, start, 0, first});
	};
	callbacks.drawIndexedInstanced = [](ID3D12GraphicsCommandList*, UINT count, UINT instances,
		UINT start, INT base, UINT first) {
		recordedDraws.push_back({1, count, instances, start, base, first});
	};
	return callbacks;
}

#include "fixed_indexed_replay.inc"

void TestLatencyCaches(ID3D12Device *device)
{
	const auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	Bunny::CommandListTarget target{};
	target.kind = Bunny::CommandListTargetKind::IndexBuffer;
	DX12IaHashState ia{};
	ia.hasIndexBuffer = true;
	ia.indexHash = 0x8329f21a;
	ia.indexView = {0x10000, 256, DXGI_FORMAT_R16_UINT};
	const auto key = MakeIaTargetTextureOverrideCacheKey(target, ia.indexHash,
		ia.indexView.BufferLocation, ia.indexView.SizeInBytes, ia.indexView.Format,
		0, 12, 1, 0, 0, 0);
	Bunny::TextureOverrideConfig config{};
	DX12TextureOverrideMatch match{};
	match.config = &config;
	StoreIaTargetTextureOverrideCache(key, {match});
	std::vector<DX12TextureOverrideMatch> matches;
	Require(FindTargetTextureOverride(nullptr, ia, target, 0, 12, 1, 0, 0, 0, &matches, nullptr) &&
		matches.size() == 1 && matches[0].config == &config,
		"the real IA lookup can read a positive result from the target cache");
	StoreIaTargetTextureOverrideCache(key, {});
	const auto *negative = FindCachedIaTargetTextureOverrides(key);
	Require(negative && negative->empty() &&
		!FindTargetTextureOverride(nullptr, ia, target, 0, 12, 1, 0, 0, 0, &matches, nullptr) &&
		matches.empty(), "reuse known-negative IA results");
	DX12InvalidateBufferContent(upload.Get());
	const auto afterUpload = MakeIaTargetTextureOverrideCacheKey(target, ia.indexHash,
		ia.indexView.BufferLocation, ia.indexView.SizeInBytes, ia.indexView.Format,
		0, 12, 1, 0, 0, 0);
	Require(FindCachedIaTargetTextureOverrides(afterUpload),
		"buffer content changes preserve metadata-based IA matching results");
	auto changed = key;
	++changed.resolveGeneration;
	Require(!FindCachedIaTargetTextureOverrides(changed), "IA resolve changes invalidate target results");
	changed = key;
	++changed.runtimeGeneration;
	Require(!FindCachedIaTargetTextureOverrides(changed) && !FindCachedIaTargetTextureOverrides(key),
		"a new runtime publication discards cached configuration pointers");

	DX12PreSkinBindingTlsCache cache;
	DX12PreSkinBindingCacheKey bindingsKey;
	bindingsKey.fingerprint = 7;
	const size_t limit = DX12PreSkinBindingTlsCache::MaxEntries;
	for (size_t i = 1; i <= limit + 4; ++i) {
		// The first two entries intentionally collide in the fingerprint index.
		bindingsKey.fingerprint = i <= 2 ? 7 : i + 7;
		bindingsKey.cbvSrvUavHeapVersion = i;
		DX12PreSkinBindingCacheUtils::Store(&cache, bindingsKey, {}, {}, {}, {}, true);
	}
	Require(cache.entries.size() == limit && cache.fingerprintIndex.size() == limit,
		"PreSkin entries and fingerprint mappings stay bounded during churn");
	bool foundAny = false;
	Require(DX12PreSkinBindingCacheUtils::TryLoad(&cache, bindingsKey,
		nullptr, nullptr, nullptr, nullptr, &foundAny) && foundAny, "load a reused PreSkin slot");
	bindingsKey.fingerprint = 7;
	bindingsKey.cbvSrvUavHeapVersion = 2;
	Require(!DX12PreSkinBindingCacheUtils::TryLoad(&cache, bindingsKey,
		nullptr, nullptr, nullptr, nullptr, &foundAny), "evicted fingerprint collisions leave no stale mapping");
	bindingsKey.fingerprint = 12;
	bindingsKey.cbvSrvUavHeapVersion = 5;
	Require(DX12PreSkinBindingCacheUtils::TryLoad(&cache, bindingsKey,
		nullptr, nullptr, nullptr, nullptr, &foundAny), "newest entries do not flush the prior working set");

	ComPtr<ID3D12DescriptorHeap> heap;
	const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
		1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
	using Mirrors = DX12DrawSrvReplacementUtils;
	Mirrors::ClearDrawSrvMirrorCache();
	const UINT64 reload = DX12ModGetReloadGenerationFast();
	Require(Mirrors::NoteDrawSrvMirrorPlanSighting(reload, 1, 0) == 1 &&
		Mirrors::NoteDrawSrvMirrorPlanSighting(reload, 1, 0) == 1 &&
		Mirrors::NoteDrawSrvMirrorPlanSighting(reload, 1, 1) == DrawSrvMirrorPromotionSightings,
		"mirror promotion requires reuse across presents, including when the first present is zero");
	Require(Mirrors::NoteDrawSrvMirrorPlanSighting(reload + 1, 1, 1) == 1,
		"mirror promotion sightings reset with the reload generation");
	Mirrors::ClearDrawSrvMirrorCache();
	const std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tables{heap->GetGPUDescriptorHandleForHeapStart()};
	for (UINT64 i = 1; i <= MaxDrawSrvMirrorCacheEntries + 1; ++i)
		Mirrors::StoreDrawSrvMirrorCache(reload, i, heap.Get(), tables);
	ComPtr<ID3D12DescriptorHeap> foundHeap;
	std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> handles;
	Require(!Mirrors::TryGetDrawSrvMirrorCache(reload, 1, 1, foundHeap.GetAddressOf(), &handles) &&
		Mirrors::TryGetDrawSrvMirrorCache(reload, 2, 1, foundHeap.GetAddressOf(), &handles) &&
		foundHeap.Get() == heap.Get() && handles.size() == 1 && handles[0].ptr == tables[0].ptr,
		"full mirror cache evicts only the oldest heap and preserves matching descriptor handles");
	Mirrors::ClearDrawSrvMirrorCache();
}

void TestLatencyCommandRouting(ID3D12Device *device)
{
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[CommandListBranches]\n"
		L"if $latency_case == 0\n"
		L"  if $latency_case == 0\n"
		L"    draw=11,0\n"
		L"  else\n"
		L"    draw=12,0\n"
		L"  endif\n"
		L"elif $latency_case == 1\n"
		L"  draw=21,0\n"
		L"else\n"
		L"  draw=31,0\n"
		L"endif\n"
		L"draw=41,0\n"
		L"[CommandListBranchLocals]\nlocal $scope_outer=8\n"
		L"if $latency_case == 0\n"
		L"  local $scope_value=5\n"
		L"  if $scope_value == 5\n"
		L"    local $scope_inner=9\n"
		L"    draw=$scope_value+$scope_inner,0\n"
		L"  else\n"
		L"    draw=99,0\n"
		L"  endif\n"
		L"  draw=$scope_value+$scope_inner,0\n"
		L"elif $latency_case == 1\n"
		L"  local $scope_value=6\n"
		L"  draw=$scope_value,0\n"
		L"else\n"
		L"  local $scope_value=7\n"
		L"  draw=$scope_value,0\n"
		L"endif\n"
		L"draw=$scope_value+$scope_outer,0\n"
		L"[CommandListOpenBranch]\nif 0\ndraw=99,0\n"
		L"[CommandListDescriptorCheck]\nchecktextureoverride=ps-t0\n"
		L"[CommandListPreparedReference]\n"
		L"ResourceAliasA = ref ResourceAliasB\n"
		L"ResourceAliasB = REF ResourceTexture\n"
		L"ResourceAliasA = null\n"
		L"ResourceAliasA = copy ps-cb0\n"), "load command routing fixture");
	Bunny::CommandListMap lists;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists);
	const auto &actions = lists.at(L"CommandListBranches").actions;
	const auto plan = BuildDx12InterpretedTextureActionsPlan(actions);
	Require(plan.inactiveBranchTargets.size() == actions.size() && !plan.hasDescriptorChecks,
		"balanced branch routing has targets and skips descriptor discovery when unused");
	Require(BuildDx12InterpretedTextureActionsPlan(lists.at(L"CommandListOpenBranch").actions)
		.inactiveBranchTargets.empty(), "unbalanced branches use the sequential interpreter");
	Require(BuildDx12InterpretedTextureActionsPlan(lists.at(L"CommandListDescriptorCheck").actions)
		.hasDescriptorChecks, "descriptor checks still populate their runtime cache");
	const auto &references = lists.at(L"CommandListPreparedReference").actions;
	Require(references.size() == 4 && references[0].preparedResourceReference &&
		references[1].preparedResourceReference && references[2].preparedResourceReference &&
		!references[3].preparedResourceReference, "compile named ref and null operands, keep native copies dynamic");
	Require(DX12CommandListExecutor::AssignNamedReference(references[0]) &&
		DX12CommandListExecutor::AssignNamedReference(references[1]) &&
		gResourceAliases.Resolve(L"ResourceAliasA") == L"ResourceTexture",
		"prepared references preserve late-bound alias chains");
	Require(!gResourceAliases.AddNormalized(L"resourcealiasb", L"ResourceTexture") &&
		gResourceAliases.AddNormalized(L"resourcealiasb", L"ResourceOtherTexture") &&
		gResourceAliases.Resolve(L"ResourceAliasA") == L"ResourceOtherTexture" &&
		DX12CommandListExecutor::AssignNamedReference(references[2]) &&
		gResourceAliases.Resolve(L"ResourceAliasA") == L"null",
		"unchanged writes are elided, changed targets and an explicitly empty destination remain visible");
	gResourceAliases.Remove(L"ResourceAliasA");
	gResourceAliases.Remove(L"ResourceAliasB");
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const DX12IaHashState ia{};
	for (int test = 0; test < 3; ++test) {
		MigotoCommandVmUtils::SetGlobal(L"$latency_case", test);
		DX12ModIaReplacement sequential;
		DX12ModIaReplacement routed;
		DX12CommandListExecutor baseline(device, native.list.Get(), ia, {}, &sequential);
		DX12CommandListExecutor optimized(device, native.list.Get(), ia, {}, &routed);
		baseline.SetExecutionMode(true, true);
		optimized.SetExecutionMode(true, true);
		baseline.RunActions(actions, 0, false, nullptr);
		optimized.RunActions(actions, 0, false, nullptr, &plan);
		const UINT expected = static_cast<UINT>(test * 10 + 11);
		Require(sequential.draws.size() == 2 && routed.draws.size() == 2 &&
			sequential.draws[0].count == expected && routed.draws[0].count == expected &&
			sequential.draws[1].count == 41 && routed.draws[1].count == 41,
			"routing keeps nested if, elif, else and commands after endif equivalent");
	}
	const auto &scoped = lists.at(L"CommandListBranchLocals").actions;
	const auto scopedPlan = BuildDx12InterpretedTextureActionsPlan(scoped);
	Require(scopedPlan.inactiveBranchTargets.size() == scoped.size(), "compile jumps across nested local declarations");
	MigotoCommandVmUtils::SetGlobal(L"$scope_value", 42);
	MigotoCommandVmUtils::SetGlobal(L"$scope_inner", 30);
	for (bool prepared : {false, true}) {
		for (UINT test = 0; test < 3; ++test) {
			MigotoCommandVmUtils::SetGlobal(L"$latency_case", test);
			DX12ModIaReplacement result;
			DX12CommandListExecutor executor(device, native.list.Get(), ia, {}, &result);
			executor.SetExecutionMode(true, true);
			executor.RunActions(scoped, 0, false, nullptr, prepared ? &scopedPlan : nullptr);
			Require(result.draws.size() == (test ? 2u : 3u) && result.draws.back().count == 50,
				"endif reveals the global and retains the list local in both draw paths");
			Require(test ? result.draws[0].count == test + 5 :
				result.draws[0].count == 14 && result.draws[1].count == 35,
				"nested endif preserves the outer local and adjacent elif/else use independent locals");
		}
	}
}

void TestInstancedDraws(ID3D12Device *device)
{
	Bunny::IniDocument ini;
	Require(ini.Parse(
		L"[CommandListLiteral]\ndrawinstanced=9,2,3,4\ndrawindexedinstanced=8,5,2,-3,7\n"
		L"draw=4,1\ndrawindexedinstanced=0,0,0,-2147483648,4294967295\n"
		L"[CommandListDynamic]\nlocal $start = 2\n"
		L"drawindexedinstanced=6, $instances+1, $start, -$start, 11\n"
		L"draw=$instances+1,$start\ndrawindexed=3,$start,-$start\ndrawinstanced=4,nan,0,0\ndrawinstanced=4,4294967296.0,0,0\n"
		L"drawinstanced=4,1+,0,0\n"
		L"[CommandListInvalid]\ndrawinstanced=2,1,0\ndrawindexedinstanced=1,2,3,4,5,6\n"
		L"drawinstanced=2,-1,0,0\ndrawindexedinstanced=1,1,0,2147483648,0\n"
		L"[CustomShaderCopies]\nvs=copy-vs.hlsl\nps=copy-ps.hlsl\ndrawinstanced=0,$instances,3,9\n"
		L"[CustomShaderIndexed]\nvs=copy-vs.hlsl\nps=copy-ps.hlsl\ndrawindexedinstanced=4,1,0,0,0\n"
		L"[CustomShaderZero]\nvs=copy-vs.hlsl\nps=copy-ps.hlsl\ndraw=$instances-6,1\n"
		L"[CustomShaderDefault]\nvs=copy-vs.hlsl\nps=copy-ps.hlsl\n"),
		"instanced draw config");
	Bunny::CommandListMap lists;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists);
	Require(lists.at(L"CommandListInvalid").actions.empty(), "reject incorrect arity and literal bounds");
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> plans;
	BuildDx12CompiledCommandListPlans(lists, &plans);
	Require(!plans.at(L"CommandListLiteral").unsupported && plans.at(L"CommandListDynamic").unsupported,
		"literal draw plans compile, expression draws require execution");

	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const DX12IaHashState ia{};
	DX12ModIaReplacement replacement;
	const auto original = DX12IaDrawInvocation::ForDrawInstanced(0, 13, 0, 21);
	DX12CommandListExecutor executor(device, native.list.Get(), ia, original.Parameters(), &replacement);
	executor.SetExecutionMode(true, true);
	executor.ExecuteCompiledCommandListPlan(plans.at(L"CommandListLiteral"), 0, false);
	for (int instances : {2, 6}) {
		MigotoCommandVmUtils::SetGlobal(L"$instances", instances);
		executor.RunActions(lists.at(L"CommandListDynamic").actions, 0, false, nullptr);
	}
	Require(executor.observedDynamicCommandState, "expression draws bypass cross-draw caching");
	const auto callbacks = RecordingDrawCallbacks();
	recordedDraws.clear();
	const DX12ActiveIaState activeIa{};
	DX12IaReplacementDrawExecutor(native.list.Get(), callbacks).ExecuteReplacementDraws(replacement, activeIa, &original);
	const std::vector<std::array<int64_t, 6>> expected{
		{0,9,2,3,0,4}, {1,8,5,2,-3,7}, {0,4,13,1,0,21}, {1,0,0,0,INT32_MIN,UINT32_MAX},
		{1,6,3,2,-2,11}, {0,3,13,2,0,21}, {1,3,13,2,-2,21},
		{1,6,7,2,-2,11}, {0,7,13,2,0,21}, {1,3,13,2,-2,21}};
	Require(recordedDraws == expected, "explicit instance parameters, dynamic values and inherited legacy draw");
	auto elements = std::make_shared<DX12CustomShaderElementMap>();
	Bunny::DX12CustomShaderElementParser::BuildRegistry(lists, elements.get());
	const auto previous = gCustomShaderElementSnapshot.exchange(elements);
	for (const auto *section : {L"CustomShaderCopies", L"CustomShaderIndexed", L"CustomShaderDefault", L"CustomShaderZero"})
		executor.RunCommandList(lists.at(section), 0, false, nullptr);
	gCustomShaderElementSnapshot.store(previous);
	const auto &records = replacement.customElementRecords;
	Require(records.size() == 3, "standalone indexed draw without an index binding skips recording");
	Require(records[0].drawCount == 0 && records[0].drawStart == 3 &&
		records[0].drawInstanceCount == 6 && records[0].drawFirstInstance == 9,
		"standalone element preserves explicit zero count and evaluated instance range");
	Require(records[1].drawCount == 4 && records[1].drawInstanceCount == 1 &&
		records[1].drawFirstInstance == 0, "standalone element default quad");
	Require(records[2].drawCount == 0 && records[2].drawStart == 1, "an explicit zero draw cannot turn into the implicit quad");
	Check(native.list->Close());
	MigotoCommandVmUtils::ClearGlobals();
}

void TestStaticDrawAbort(ID3D12Device *device)
{
	const auto path = std::filesystem::current_path() /
		(L"static-draw-abort-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	auto pipeline = MakeVertexIdAuditPipeline(device, true);
	DX12PsoShaderInfo shader{};
	Require(DX12GetPipelineStateShaderInfo(pipeline.Get(), &shader) && shader.hasVS && shader.hasPS, "draw abort shader stages");
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapped = native.list;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer), "draw abort wrapper");
	wrapped.Attach(static_cast<ID3D12GraphicsCommandList *>(pointer));
	wrapped->SetGraphicsRootSignature(Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device));
	wrapped->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
	const D3D12_RECT scissor{0, 0, 1, 1};
	wrapped->RSSetViewports(1, &viewport);
	wrapped->RSSetScissorRects(1, &scissor);
	ComPtr<ID3D12QueryHeap> query;
	D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
	Check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&query)));
	auto result = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	native.list->BeginQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
	UINT64 vertices = 0;
	const auto check = [&](const char *body, std::initializer_list<UINT> expected) {
		std::ofstream(path) << "[ShaderOverrideDraw]\nhash=" << std::hex << shader.vs << '\n' << body;
		Require(DX12ModRuntimeLoad(path.c_str()), "load static draw abort fixture");
		DX12ModRefreshRuntimeStateAfterReload();
		wrapped->SetPipelineState(pipeline.Get());
		auto *state = DX12CommandListRuntime::GetStatePtrFast(native.list.Get());
		const auto flags = DX12HotPathState::SourceState::Capture().BuildHookWorkFlags();
		for (unsigned repeat = 0; repeat < 2; ++repeat) {
			recordedDraws.clear();
			DX12WrapperRuntimeUtils::DrawInstanced(native.list.Get(), state, 9, 1, 0, 0,
				[](ID3D12GraphicsCommandList *list, UINT count, UINT instances, UINT start, UINT first) {
					recordedDraws.push_back({0, count, instances, start, 0, first});
					list->DrawInstanced(count, instances, start, first);
				}, flags);
			std::vector<UINT> actual;
			for (const auto &draw : recordedDraws)
				actual.push_back(static_cast<UINT>(draw[1]));
			if (!std::ranges::equal(actual, expected)) {
				fprintf(stderr, "%sRecorded vertex counts:", body);
				for (const auto count : actual)
					fprintf(stderr, " %u", count);
				fputc('\n', stderr);
				Require(false, "pre, original and post draws in source order");
			}
			for (const auto count : expected)
				vertices += count;
		}
	};
	check("draw=3,0\nrun=CommandListParent\nhandling=skip\npost draw=18,0\n"
		"[CommandListParent]\nrun=CommandListStop\ndraw=24,0\npost draw=15,0\n"
		"[CommandListStop]\ndraw=6,0\npre handling=abort\npost draw=12,0\n", {3,6,9,12,15,18});
	check("handling=skip\npre run=CommandListBoth\ndraw=24,0\npost draw=18,0\n"
		"[CommandListBoth]\ndraw=3,0\npost draw=6,0\npost handling=abort\npost draw=12,0\n", {3,6,18});
	check("pre run=CommandListBoth\nhandling=skip\npost draw=18,0\n"
		"[CommandListBoth]\ndraw=3,0\npost draw=6,0\npost handling=abort\n", {3,6,9,18});
	check("post run=CommandListStop\npost draw=24,0\n"
		"[CommandListStop]\ndraw=3,0\nhandling=abort\npost draw=6,0\n", {9,3});
	check("run=CommandListMissing\npre handling=abort\nhandling=skip\n", {9});
	check("handling=skip\n", {});
	// Regex command lists link into this shader's two phases in group order.
	check("[ShaderRegexA]\nshader_model=vs_5_0\nrun=CommandListParent\nhandling=skip\npost draw=15,0\n"
		"[CommandListParent]\nrun=CommandListStop\ndraw=24,0\n"
		"[CommandListStop]\ndraw=3,0\npre handling=abort\npost draw=12,0\n"
		"[ShaderRegexB]\nshader_model=vs_5_0\nhandling=skip\ndraw=30,0\npost draw=18,0\n",
		{3,9,12,15,18});
	check("[ShaderRegexA]\nshader_model=vs_5_0\nhandling=skip\npre run=CommandListStop\ndraw=24,0\npost draw=15,0\n"
		"[CommandListStop]\ndraw=3,0\npost draw=6,0\npost handling=abort\n"
		"[ShaderRegexB]\nshader_model=vs_5_0\ndraw=30,0\npost draw=18,0\n", {3,6,15,18});
	check("draw=3,0\npre handling=abort\npost draw=6,0\n"
		"[ShaderRegexAfterHash]\nshader_model=vs_5_0\nhandling=skip\npost draw=15,0\n", {3,9,6,15});
	check("[ShaderRegexA]\nshader_model=vs_5_0\npost draw=12,0\npost handling=abort\n"
		"[ShaderRegexB]\nshader_model=vs_5_0\ndraw=3,0\npost draw=18,0\n", {3,9,12});
	check("[ShaderRegexA]\nshader_model=vs_5_0\npre handling=abort\n"
		"[ShaderRegexBoth]\nshader_model=vs_5_0 ps_5_0\ndraw=3,0\npost draw=6,0\npost handling=abort\n",
		{3,9,6});
	check("[ShaderRegexA]\nshader_model=vs_5_0\nhandling=abort\n"
		"[ShaderRegexA.Pattern]\n^not_an_instruction$\n"
		"[ShaderRegexB]\nshader_model=vs_5_0\nhandling=skip\n", {});
	check("[ShaderRegexA]\nshader_model=vs_5_0\nrun=CommandListMissing\nhandling=abort\n"
		"[ShaderRegexB]\nshader_model=vs_5_0\n$blocked=77\nhandling=skip\n", {9});
	Require(MigotoCommandVmUtils::LookupVariable({}, L"$blocked") != 77, "an unreachable dynamic group has no side effects");
	check("run=CommandListSideEffect\n[Constants]\nglobal $untouched=0\n[CommandListSideEffect]\n$untouched=57\n"
		"[CommandListUnrelated]\nhandling=abort\n", {9});
	Require(MigotoCommandVmUtils::LookupVariable({}, L"$untouched") == 57, "unrelated dynamic list remains executable");
	// Root post writes select the phased draw executor. A restored branch local
	// is distinguishable from the global of the same name and an empty slot.
	std::ofstream(path) << "[Constants]\nglobal $m=101\nglobal $before=37\nglobal $seen=37\n"
		"[ShaderOverrideEpoch]\nhash=" << std::hex << shader.vs << "\n"
		"if 1\nlocal $m=57\n$before=$m\npost $seen=$m\nendif\n";
	const auto loadPhase = [&] {
		return DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload);
	};
	const auto checkPhase = [&](bool reload, bool pausePublication) {
		using Vm = MigotoCommandVmUtils;
		Require(loadPhase(), "load dynamic draw phase fixture");
		DX12ModRefreshRuntimeStateAfterReload();
		wrapped->SetPipelineState(pipeline.Get());
		const auto generation = DX12ModGetReloadGenerationFast();
		auto *state = DX12CommandListRuntime::GetStatePtrFast(native.list.Get());
		unsigned calls = 0;
		bool sawPre = false, loaded = false, pending = false, timedOut = false;
		std::barrier<> ready(2);
		std::jthread loader, gate;
		const auto atDraw = [&] {
			++calls;
			sawPre = Vm::LookupVariable({}, L"$before") == 57 && Vm::LookupVariable({}, L"$seen") == 37;
			if (!reload || calls != 1)
				return;
			if (!pausePublication) {
				loaded = loadPhase();
				return;
			}
			// Loading acquires this mutex after PublishGlobals and before gModLock.
			// The watchdog releases it even if the draw unexpectedly waits on it.
			gate = std::jthread([&](std::stop_token stop) {
				std::unique_lock hold(gDX12ComputeBindingMutex, std::try_to_lock);
				ready.arrive_and_wait();
				if (!hold) {
					timedOut = true;
					return;
				}
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
				while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				timedOut = !stop.stop_requested();
			});
			ready.arrive_and_wait();
			loader = std::jthread([&] { loaded = loadPhase(); });
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (Vm::LookupVariable({}, L"$before") != 37 && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			pending = Vm::LookupVariable({}, L"$before") == 37 && DX12ModGetReloadGenerationFast() == generation;
		};
		static thread_local const decltype(atDraw) *boundary;
		boundary = &atDraw;
		DX12WrapperRuntimeUtils::DrawInstanced(native.list.Get(), state, 3, 1, 0, 0,
			[](ID3D12GraphicsCommandList *list, UINT count, UINT instances, UINT start, UINT first) {
				list->DrawInstanced(count, instances, start, first);
				(*boundary)();
			}, DX12HotPathState::SourceState::Capture().BuildHookWorkFlags());
		boundary = nullptr;
		vertices += 3;
		if (gate.joinable()) {
			gate.request_stop();
			gate.join();
			loader.join();
		}
		Require(calls == 1 && sawPre && (!reload || (loaded && DX12ModGetReloadGenerationFast() != generation)),
			"one native draw runs between the dynamic phases and completes the requested reload");
		Require(!pausePublication || (pending && !timedOut), "post reached the split publication window");
		Require(Vm::LookupVariable({}, L"$seen") == (reload ? 37 : 57),
			"only a live dynamic draw may publish its captured branch local");
	};
	checkPhase(false, false);
	checkPhase(true, false);
	checkPhase(true, true);
	Bunny::IniDocument gates;
	Require(gates.Parse(L"[DX12Gates]\nmod_draw_post=0\n"), "disable post-draw work");
	DX12StageGates::Configure(gates, false, true);
	check("draw=3,0\npre handling=abort\npost draw=6,0\n", {3,9});
	std::filesystem::remove(path);
	native.list->EndQuery(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
	native.list->ResolveQueryData(query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, result.Get(), 0);
	Check(wrapped->Close());
	native.Submit(queue.Get());
	Drain(device, queue.Get());
	void *mapped = nullptr;
	Check(result->Map(0, nullptr, &mapped));
	const auto actual = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(mapped)->IAVertices;
	D3D12_RANGE noWrites{};
	result->Unmap(0, &noWrites);
	Require(actual == vertices, "WARP executed exactly the surviving game and override vertices");
	printf("PASS static draw abort: %llu WARP IA vertices\n", static_cast<unsigned long long>(actual));
}

void TestHotkeyDrawBranch(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer),
		"wrap hotkey draw test device");
	wrappedDevice.Attach(static_cast<ID3D12Device *>(pointer));

	auto pipeline = MakeVertexIdAuditPipeline(device, true);
	DX12PsoShaderInfo shader{};
	Require(DX12GetPipelineStateShaderInfo(pipeline.Get(), &shader) && shader.hasPS,
		"find the hotkey draw pixel shader");
	auto index = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, 8);
	Write(index.Get(), 0x00010000);
	const D3D12_INDEX_BUFFER_VIEW view{index->GetGPUVirtualAddress(), 4, DXGI_FORMAT_R16_UINT};
	const auto hash = DX12HashIaBufferContentView(view.BufferLocation, view.SizeInBytes, 0, view.Format, 0);
	Require(hash != 0, "resolve the hotkey draw index buffer");

	const auto path = std::filesystem::current_path() /
		(L"hotkey-draw-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(path);
		ini << "[Constants]\nglobal $visible = 0\n"
			"[KeyToggle]\nkey = F24\ntype = cycle\n$visible = 0,1\n"
			"[ShaderOverrideIndex]\nhash = " << std::hex << shader.ps << '\n'
			<< "checktextureoverride = ib\n[TextureOverrideIndex]\nhash = " << hash << '\n'
			<< "match_indexed_draw = 1\nmatch_first_index = 0\nmatch_index_count = 2\nmatch_instance_count = 1\n"
			   "if $visible == 0\nhandling = skip\nendif\n";
	}
	const bool loaded = DX12ModRuntimeLoad(path.c_str());
	std::filesystem::remove(path);
	Require(loaded && DX12ModHasActiveShaderOverrides(), "load the hotkey draw override");
	DX12ModRefreshRuntimeStateAfterReload();

	List recording(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	recording.list->SetPipelineState(pipeline.Get());
	recording.list->IASetIndexBuffer(&view);
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	Require(state != nullptr, "get hotkey draw command-list state");
	const auto flags = DX12HotPathState::SourceState::Capture().BuildHookWorkFlags();
	const auto callbacks = RecordingDrawCallbacks();
	unsigned step = 0;
	const auto draw = [&](bool visible) {
		++step;
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$visible") == (visible ? 1 : 0),
			"cycle hotkey publishes the expected variable");
		recordedDraws.clear();
		DX12WrapperRuntimeUtils::DrawIndexedInstanced(native, state, 2, 1, 0, 0, 0,
			callbacks.drawIndexedInstanced, flags);
		if (recordedDraws.size() != (visible ? 1u : 0u))
			std::fprintf(stderr, "Draw step %u: expected visible=%u, forwarded=%zu\n",
				step, visible ? 1u : 0u, recordedDraws.size());
		Require(recordedDraws.size() == (visible ? 1u : 0u), visible ?
			"the same indexed draw is forwarded in the visible state" :
			"the same indexed draw is suppressed in the hidden state");
	};
	static bool keyDown = false;
	const auto sample = [](bool pressed) {
		keyDown = pressed;
		std::optional<DX12FrameInput> input(std::in_place);
		input->generation = DX12ModGetReloadGenerationFast();
		DX12ModCaptureFrameKeyboard(input, [](int key) { return keyDown && key == VK_F24; });
		DX12ModProcessIdleFrameKeys(nullptr, input);
	};
	sample(false);
	draw(false);
	draw(false);
	sample(true);
	draw(true);
	sample(true);
	draw(true);
	sample(false);
	sample(true);
	draw(false);
	sample(false);
	Check(recording.list->Close());
}

void TestDrawCallParameters(ID3D12Device *device)
{
	auto pipeline = MakeVertexIdAuditPipeline(device);
	DX12PsoShaderInfo shaderInfo{};
	Require(DX12GetPipelineStateShaderInfo(pipeline.Get(), &shaderInfo) && shaderInfo.hasVS,
		"registered vertex shader");
	const auto path = std::filesystem::current_path() /
		(L"draw-context-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	auto load = [&](const char *links) {
		std::ofstream ini(path);
		ini << "[Constants]\nglobal $outside = draw_type + vertex_count + first_vertex\n"
			"global $visits=0\nglobal $nonempty=0\nglobal $kind=0\nglobal $vertices=0\nglobal $indices=0\n"
			"global $instances=0\nglobal $base=0\nglobal $start=0\nglobal $first=0\nglobal $after=0\nglobal $after_kind=0\n"
			"[ShaderOverrideContext]\nhash=" << std::hex << shaderInfo.vs << '\n' << links
			<< "[CommandListMixed]\nchecktextureoverride=vb0\nrun=CommandListCapture\n"
			"[CommandListCapture]\n$visits = $visits + 1\n"
			"if instance_count > 0\n$nonempty = $nonempty + 1\nendif\n"
			"$kind = draw_type\n$vertices = vertex_count\n$indices = index_count\n"
			"$instances = instance_count\n$base = first_vertex\n$start = first_index\n$first = first_instance\n"
			"[CommandListAfter]\n$after = first_vertex\n$after_kind = draw_type\n";
		ini.close();
		const bool loaded = DX12ModRuntimeLoad(path.c_str());
		std::filesystem::remove(path);
		Require(loaded && DX12ModHasActiveShaderOverrides(), "loaded draw parameter shader override");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load("run=CommandListCapture\n");
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapped = native.list;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer),
		"draw context command list wrapper");
	wrapped.Attach(static_cast<ID3D12GraphicsCommandList*>(pointer));
	wrapped->SetPipelineState(pipeline.Get());
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native.list.Get());
	Require(state != nullptr, "draw context command list state");
	const auto value = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
	auto flags = DX12HotPathState::SourceState::Capture().BuildHookWorkFlags();
	auto callbacks = RecordingDrawCallbacks();
	recordedDraws.clear();
	DX12WrapperRuntimeUtils::DrawInstanced(native.list.Get(), state, 16777217, 0, 11, 2,
		callbacks.drawInstanced, flags);
	Require(value(L"$outside") == 0 && value(L"$visits") == 1 && value(L"$kind") == 3 &&
		value(L"$vertices") == 16777216 && value(L"$indices") == 0 && value(L"$instances") == 0 &&
		value(L"$base") == 11 && value(L"$start") == 0 && value(L"$first") == 2 &&
		value(L"$nonempty") == 0, "non-indexed zero-instance draw and float32 vertex count");
	for (int i = 0; i < 2; ++i)
		DX12WrapperRuntimeUtils::DrawIndexedInstanced(native.list.Get(), state, 0, 3, 4, -3, 7,
			callbacks.drawIndexedInstanced, flags);
	Require(value(L"$visits") == 3 && value(L"$nonempty") == 2 && value(L"$kind") == 4 &&
		value(L"$vertices") == 0 && value(L"$indices") == 0 && value(L"$instances") == 3 &&
		value(L"$base") == 4294967296.0 && value(L"$start") == 4 && value(L"$first") == 7 &&
		recordedDraws.size() == 3, "identical draws re-evaluate script and keep signed native base");
	Require(recordedDraws.back()[4] == -3 && value(L"draw_type") == 0 && value(L"first_vertex") == 0,
		"draw context lifetime and native base");
	load("run=CommandListMixed\npost=CommandListAfter\n");
	wrapped->SetPipelineState(pipeline.Get());
	flags = DX12HotPathState::SourceState::Capture().BuildHookWorkFlags();
	DX12WrapperRuntimeUtils::DrawIndexedInstanced(native.list.Get(), state, 6, 1, 2, -1, 3,
		callbacks.drawIndexedInstanced, flags);
	Require(value(L"$indices") == 6 && value(L"$after") == 4294967296.0 && value(L"$after_kind") == 4,
		"unbound optional target preserves pre actions and post uses the same indexed draw");
	load("post=CommandListAfter\n");
	wrapped->SetPipelineState(pipeline.Get());
	flags = DX12HotPathState::SourceState::Capture().BuildHookWorkFlags();
	DX12WrapperRuntimeUtils::DrawInstanced(native.list.Get(), state, 0, 0, 17, 0,
		callbacks.drawInstanced, flags);
	Require(value(L"$after") == 17 && value(L"$after_kind") == 3,
		"post-only shader override observes a zero-count draw");
	Check(wrapped->Close());
}

// Keep all unrelated validation errors visible to FinishGpuAudit.
template<class Apply>
void ExpectPipelineRejection(ID3D12Device *device, D3D12_MESSAGE_ID id, Apply apply)
{
	ComPtr<ID3D12InfoQueue> queue;
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) {
		const auto message = "debug layer unavailable for message " + std::to_string(static_cast<unsigned>(id));
		RecordSkip("ExpectPipelineRejection", message.c_str());
		apply();
		return;
	}
	D3D12_INFO_QUEUE_FILTER filter{};
	filter.DenyList.NumIDs = 1;
	filter.DenyList.pIDList = &id;
	Check(queue->PushStorageFilter(&filter));
	const auto before = queue->GetNumMessagesDeniedByStorageFilter();
	const auto stored = queue->GetNumStoredMessages();
	apply();
	const bool rejected = queue->GetNumMessagesDeniedByStorageFilter() > before;
	queue->PopStorageFilter();
	if (!rejected) {
		for (auto i = stored; i < queue->GetNumStoredMessages(); ++i) {
			SIZE_T size = 0;
			Check(queue->GetMessage(i, nullptr, &size));
			std::vector<BYTE> data(size);
			auto *message = reinterpret_cast<D3D12_MESSAGE *>(data.data());
			Check(queue->GetMessage(i, message, &size));
			fprintf(stderr, "unexpected diagnostic %u: %s\n", message->ID, message->pDescription);
		}
	}
	Require(rejected, "the debug layer must report the expected native pipeline rejection");
}

enum class LayoutPipelinePath { Traditional, Stream, Library };

template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T>
struct alignas(void *) AuditStreamField {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
	T value{};
};

struct StreamAuditFeatures {
	bool depthBounds = false;
	bool viewInstancing = false;
};

struct AuditGraphicsStream {
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> input;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, D3D12_SHADER_BYTECODE> hs;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, D3D12_SHADER_BYTECODE> ds;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, D3D12_SHADER_BYTECODE> gs;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1> depth;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
	AuditStreamField<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
};

void TestPipelineStreamBoundaries()
{
	AuditGraphicsStream stream;
	D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
	dx12stream::Layout full(&desc);
	Require(full.complete && full.parsedBytes == sizeof(stream) &&
		full.offsets[dx12stream::Root.type] == offsetof(AuditGraphicsStream, root) + offsetof(decltype(stream.root), value) &&
		full.offsets[dx12stream::Topology.type] == offsetof(decltype(stream.topology), value),
		"stream decoding follows native field and pair alignment");
	--desc.SizeInBytes;
	dx12stream::Layout truncated(&desc);
	Require(!truncated.complete && truncated.parsedBytes == offsetof(AuditGraphicsStream, views),
		"truncated trailing subobject has no payload");
	desc.SizeInBytes = sizeof(stream);
	stream.views.type = static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(0x7fff);
	dx12stream::NativeDesc forwarded(&desc);
	Require(!dx12stream::Layout(&desc).complete && forwarded.Get() == &desc,
		"an unknown subobject is forwarded with its complete original bytes");
	stream.views.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
	Require(!dx12stream::Layout(&desc).complete, "a repeated type cannot yield a reconstruction");
	desc.pPipelineStateSubobjectStream = reinterpret_cast<std::byte *>(&stream) + 1;
	Require(!dx12stream::Layout(&desc).complete, "reject a misaligned stream before accessing any payload");
}

ComPtr<ID3D12PipelineState> CreateLayoutPipeline(ID3D12Device *device, ID3D12Device *wrapped,
	const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, LayoutPipelinePath path, StreamAuditFeatures features)
{
	ComPtr<ID3D12PipelineState> pipeline;
	if (path == LayoutPipelinePath::Traditional) {
		Check(wrapped->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
		return pipeline;
	}
	ComPtr<ID3D12RootSignature> root = desc.pRootSignature;
	void *object = root.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12RootSignature), &object), "wrap stream root");
	root.Attach(static_cast<ID3D12RootSignature *>(object));
	Require(root.Get() != desc.pRootSignature, "stream carries a wrapped root");
	AuditGraphicsStream stream;
	stream.root.value = root.Get();
	stream.topology.value = desc.PrimitiveTopologyType;
	stream.vs.value = desc.VS;
	stream.ps.value = desc.PS;
	stream.hs.value = desc.HS;
	stream.ds.value = desc.DS;
	stream.gs.value = desc.GS;
	stream.raster.value = desc.RasterizerState;
	stream.targets.value.NumRenderTargets = 1;
	stream.targets.value.RTFormats[0] = desc.RTVFormats[0];
	stream.depthFormat.value = DXGI_FORMAT_D24_UNORM_S8_UINT;
	stream.depth.value.DepthEnable = TRUE;
	stream.depth.value.StencilEnable = TRUE;
	stream.depth.value.DepthBoundsTestEnable = features.depthBounds;
	D3D12_VIEW_INSTANCE_LOCATION location{1, 0};
	stream.views.value = {1, &location, D3D12_VIEW_INSTANCING_FLAG_NONE};
	stream.depth.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	stream.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	stream.depth.value.StencilReadMask = 0x35;
	stream.depth.value.StencilWriteMask = 0x53;
	stream.depth.value.FrontFace = stream.depth.value.BackFace = {D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
	std::vector<D3D12_INPUT_ELEMENT_DESC> elements(desc.InputLayout.pInputElementDescs,
		desc.InputLayout.pInputElementDescs + desc.InputLayout.NumElements);
	std::string color = "COLOR", pad = "PAD";
	elements[0].SemanticName = color.c_str();
	elements[1].SemanticName = pad.c_str();
	stream.input.value = {elements.data(), static_cast<UINT>(elements.size())};
	const size_t streamSize = features.viewInstancing ? sizeof(stream) : offsetof(AuditGraphicsStream, views);
	const D3D12_PIPELINE_STATE_STREAM_DESC nativeDesc{streamSize, &stream};
	ComPtr<ID3D12Device2> device2;
	Check(wrapped->QueryInterface(IID_PPV_ARGS(&device2)));
	if (path == LayoutPipelinePath::Stream) {
		Check(device2->CreatePipelineState(&nativeDesc, IID_PPV_ARGS(&pipeline)));
	} else {
		ComPtr<ID3D12Device2> native;
		Check(device->QueryInterface(IID_PPV_ARGS(&native)));
		ComPtr<ID3D12PipelineLibrary1> library;
		Check(device2->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));
		ComPtr<ID3D12PipelineState> source;
		stream.root.value = desc.pRootSignature;
		Check(native->CreatePipelineState(&nativeDesc, IID_PPV_ARGS(&source)));
		Check(library->StorePipeline(L"game", source.Get()));
		source.Reset();
		stream.root.value = root.Get();
		Check(library->LoadPipeline(L"game", &nativeDesc, IID_PPV_ARGS(&pipeline)));
	}
	Require(stream.root.value == root.Get(), "the device and library preserve caller-owned stream memory");
	return pipeline;
}

struct AuditTessellationShader {
	const char *stage;
	ComPtr<ID3DBlob> original, replacement;
	UINT64 hash = 0;
	std::filesystem::path file;

	void Compile(const std::filesystem::path &directory)
	{
		static constexpr char source[] = R"(
			struct Vertex { float4 p : SV_Position; float4 color : COLOR; };
			struct Factors { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
			Factors factors(InputPatch<Vertex,3> patch) {
				Factors f; f.edges[0] = f.edges[1] = f.edges[2] = f.inside = 1; return f;
			}
			[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")]
			[outputcontrolpoints(3)] [patchconstantfunc("factors")]
			Vertex hs(InputPatch<Vertex,3> patch, uint i : SV_OutputControlPointID) {
				Vertex v = patch[i]; v.color.g += FIX; return v;
			}
			[domain("tri")]
			Vertex ds(Factors f, float3 w : SV_DomainLocation, const OutputPatch<Vertex,3> patch) {
				Vertex v; v.p = w.x*patch[0].p + w.y*patch[1].p + w.z*patch[2].p;
				v.color = patch[0].color; v.color.b += FIX; return v;
			}
			[maxvertexcount(3)]
			void gs(triangle Vertex vertices[3], inout TriangleStream<Vertex> stream) {
				[unroll] for (uint i = 0; i < 3; ++i) {
					Vertex v = vertices[i]; v.color.a -= 0.5*FIX; stream.Append(v);
				}
			})";
		const auto profile = std::string(stage) + "_5_0";
		const auto compile = [&](const char *fix) {
			const D3D_SHADER_MACRO macros[]{{"FIX", fix}, {}};
			ComPtr<ID3DBlob> code, errors;
			const auto hr = D3DCompile(source, sizeof(source)-1, nullptr, macros, nullptr, stage, profile.c_str(),
				0, 0, &code, &errors);
			if (FAILED(hr) && errors)
				fprintf(stderr, "%s\n", static_cast<const char *>(errors->GetBufferPointer()));
			Check(hr);
			return code;
		};
		original = compile("0");
		replacement = compile("1");
		hash = DX12ModHashShaderBytecode(original->GetBufferPointer(), original->GetBufferSize());
		wchar_t filename[40];
		swprintf_s(filename, L"%016llx-%S.bin", static_cast<unsigned long long>(hash), stage);
		file = directory / filename;
	}

	void Write(ID3DBlob *blob) const
	{
		if (!blob) {
			std::filesystem::remove(file);
			return;
		}
		std::ofstream output(file, std::ios::binary);
		output.write(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
		Require(output.good(), "write tessellation or geometry shader binary");
	}
};

std::string DisassembleRegexPixel(ID3D12PipelineState *pipeline)
{
	auto binary = DX12ModGetReplacementPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline));
	Require(binary && binary->pipeline, "WARP accepted a native regex pipeline");
	const auto &pixel = binary->shaders[DX12GraphicsShaderFields.size() - 1];
	Require(pixel && pixel->FromRegex() && !pixel->bytes.empty(), "patched pixel bytecode available for native decoding");
	ComPtr<ID3DBlob> decoded;
	Check(D3DDisassemble(pixel->bytes.data(), pixel->bytes.size(), 0, nullptr, &decoded));
	return static_cast<const char *>(decoded->GetBufferPointer());
}

void TestShaderRegexDeclarations(ID3D12PipelineState *pipeline, const auto &load, const auto &draw)
{
	const std::string varying = migoto::tests::shader_regex::varyingPattern;
	const auto declaration = [&](const std::string &lines) {
		return "[shaderregexA.iNsErTDeclarations]\n" + lines + "\n[ShaderRegexA]\nshader_model=ps_5_0\n"
			"[ShaderRegexA.Pattern]\n" + varying + "\n";
	};
	const std::string names = "temps=z a z\n";
	const std::string output = R"(mov $a.xyzw, l(0, 0, 1.000000, 1.000000)\nmov ${z}.xyzw, $a.xyzw\nmov ${output}, ${z}.xyzw)";
	const auto allocate = [&](const std::string &options) {
		return "[ShaderRegexB]\nshader_model=ps_5_0\n" + options + "[ShaderRegexB.Pattern]\n" +
			varying + "\n[ShaderRegexB.Pattern.Replace]\n" + output + "\n";
	};

	load(allocate(names));
	draw(114, pipeline); // No original dcl_temps. Two unique names allocate r0 and r1.
	const auto first = DisassembleRegexPixel(pipeline);
	Require(first.find("dcl_temps 2\n") != first.npos && first.find("mov r1.xyzw, r0.xyzw") != first.npos,
		"registers are allocated in name order, independent of declaration order");
	load(allocate(names) + declaration("dcl_temps 4094"));
	draw(115, pipeline);
	const auto full = DisassembleRegexPixel(pipeline);
	Require(full.find("dcl_temps 4096\n") != full.npos && full.find("mov r4095.xyzw, r4094.xyzw") != full.npos,
		"the last two legal registers are present in the actual DXBC");
	load(allocate(names + "handling=skip\n") + declaration("dcl_temps 4095"));
	draw(116, pipeline); // Overflow leaves A's declaration intact, and B's skip inactive.
	const auto preserved = DisassembleRegexPixel(pipeline);
	Require(preserved.find("dcl_temps 4095\n") != preserved.npos && preserved.find("r4095.xyzw") == preserved.npos,
		"allocation failure preserves the bytecode produced by earlier groups");
	load(declaration("dcl_temps 4096") + "[ShaderRegexB]\nshader_model=ps_5_0\ntemps=a\nhandling=skip\n"
		"[ShaderRegexB.Pattern]\n" + varying);
	draw(117, pipeline); // A match-only group does not allocate.
	load(declaration("dcl_indexableTemp x0[1], 4\n; comment\ndcl_indexableTemp x1[1], 4\ndcl_indexableTemp x0[1], 4"));
	draw(118, pipeline);
	const auto lines = DisassembleRegexPixel(pipeline);
	const auto x0 = lines.find("x0[1]");
	const auto x1 = lines.find("x1[1]");
	Require(x0 != lines.npos && x1 != lines.npos && x0 < x1 && lines.find("x0[1]", x0 + 1) == lines.npos,
		"declarations alone are assembled once, in INI order, with duplicates suppressed");
	load("[ShaderRegexA]\nshader_model=ps_5_0\nhandling=skip\n[ShaderRegexA.InsertDeclarations]\ndcl_temps 7\n");
	draw(119, pipeline);
	Require(!DX12ModHasShaderFixes(), "a model-only group links commands without assembling declarations");
	load(allocate("temps=output\nhandling=skip\n"));
	draw(120, pipeline); // Temp collides with named capture; disable the whole group.
	load("");
	draw(121, pipeline);
}

void TestCallerInputLayout(ID3D12Device *device, LayoutPipelinePath pipelinePath = LayoutPipelinePath::Traditional)
{
	using Bunny::MigotoCommandListParser;
	for (const wchar_t *key : {L"vb32->elementoffset(color,0)", L"vb4294967296->elementoffset(color,0)",
		L"vb0->elementoffset(color)", L"vb0->elementoffset(color,0,1)", L"vb0->elementoffset(bad-name,0)"}) {
		Bunny::CommandListAction ignored;
		Require(!MigotoCommandListParser::ParseActionFromEntry(key, L"4", &ignored), "reject invalid layout target");
	}
	for (const wchar_t *value : {L"-1", L"1.5", L"4294967295", L"nan", L"4x"}) {
		Bunny::CommandListAction ignored;
		Require(!MigotoCommandListParser::ParseActionFromEntry(L"vb0->elementoffset(color,0)", value, &ignored),
			"reject invalid layout byte offset");
	}

	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap layout device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	constexpr char vertex[] = "struct V{float4 p:SV_Position; float4 c:COLOR;};"
		"V main(uint id:SV_VertexID,float4 pad:PAD,float4 c:COLOR){V o;"
		"o.p=float4(id==1?3:-1,id==2?3:-1,pad.x,1);o.c=c;return o;}";
	constexpr auto &pixel = migoto::tests::shader_regex::varyingPixel;
	ComPtr<ID3DBlob> vs, ps;
	Check(D3DCompile(vertex, sizeof(vertex)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
	Check(D3DCompile(pixel, sizeof(pixel)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
	const D3D12_INPUT_ELEMENT_DESC inputs[]{
		{"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 31, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"PAD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 31, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, vs.Get(), ps.Get(), &desc);
	desc.pRootSignature = Bunny::DX12CustomShaderPipelineCache::EnsureRootSignature(device);
	desc.InputLayout = {inputs, ARRAYSIZE(inputs)};
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	const bool isStream = pipelinePath != LayoutPipelinePath::Traditional;
	StreamAuditFeatures features;
	if (isStream) {
		D3D12_FEATURE_DATA_D3D12_OPTIONS2 depthOptions{};
		D3D12_FEATURE_DATA_D3D12_OPTIONS3 viewOptions{};
		features.depthBounds = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2,
			&depthOptions, sizeof(depthOptions))) && depthOptions.DepthBoundsTestSupported;
		features.viewInstancing = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,
			&viewOptions, sizeof(viewOptions))) && viewOptions.ViewInstancingTier != D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
		printf("stream WARP depth_bounds=%d view_instancing=%d\n", features.depthBounds, features.viewInstancing);
	}
	auto pipeline = CreateLayoutPipeline(device, wrapped.Get(), desc, pipelinePath, features);
	DX12PsoShaderInfo shaders{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()), &shaders)
		&& shaders.hasVS, "registered layout shader");
	const auto dir = std::filesystem::current_path() / (L"input-layout-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
	const auto fixes = dir / L"ShaderFixes";
	std::filesystem::create_directories(fixes);
	const auto path = dir / L"d3dx.ini";
	const auto callerPixel = dir / L"layout-caller.cso";
	std::ofstream(callerPixel, std::ios::binary).write(static_cast<const char *>(ps->GetBufferPointer()), ps->GetBufferSize());
	auto load = [&](const char *body) {
		std::ofstream ini(path);
		ini << "[ShaderOverrideLayout]\nhash=" << std::hex << shaders.vs
			<< "\nrun=CommandListLayout\n[ShaderOverrideLayoutPixel]\nhash=" << shaders.ps
			<< "\n[CustomShaderLayoutPixel]\nscope=caller\nps=layout-caller.cso\ndraw=from_caller\n"
			<< "[CustomShaderLayoutMask]\nscope=caller\nsample_mask=0\ndraw=from_caller\n"
			<< "[CommandListLayout]\n" << body;
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str()), "load game layout override");
		std::filesystem::remove(path);
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load("if $mode == 1\nvb31->elementformat(pad,$index)=R32_FLOAT\nendif\n"
		"if $mode == 2\nhandling=skip\nvb31->elementoffset(\"color\",0)=8\ndraw=0,0\n"
		"vb31->elementformat(color,0)=BC1_UNORM\ndraw=from_caller\nendif\n"
		"if $mode == 3\nvb30->elementoffset(color,0)=8\nendif\n");
	constexpr UINT red = 0xff0000ff, green = 0xff00ff00, blue = 0xffff0000;
	const std::array<UINT, 5> vertexWords{0, green, blue, 0, red};
	const auto vertices = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 3 * sizeof(vertexWords));
	void *mapped = nullptr;
	Check(vertices->Map(0, nullptr, &mapped));
	for (size_t i = 0; i < 3; ++i)
		memcpy(static_cast<BYTE *>(mapped) + i * sizeof(vertexWords), vertexWords.data(), sizeof(vertexWords));
	vertices->Unmap(0, nullptr);
	const D3D12_VERTEX_BUFFER_VIEW vb{vertices->GetGPUVirtualAddress(), 3 * sizeof(vertexWords), sizeof(vertexWords)};
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC tex{};
	tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	constexpr UINT width = 157;
	constexpr UINT readbackPitch = (width * sizeof(UINT) + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
		/ D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
	tex.Width = width;
	tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
	tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> target;
	Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_RENDER_TARGET,
		nullptr, IID_PPV_ARGS(&target)));
	const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	Check(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)));
	auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	device->CreateRenderTargetView(target.Get(), nullptr, rtv);
	ComPtr<ID3D12Resource> depthTarget;
	ComPtr<ID3D12DescriptorHeap> depthHeap;
	D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
	if (isStream) {
		auto depthTex = tex;
		depthTex.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
		depthTex.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthTex,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depthTarget)));
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
		Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&depthHeap)));
		dsv = depthHeap->GetCPUDescriptorHandleForHeapStart();
		device->CreateDepthStencilView(depthTarget.Get(), nullptr, dsv);
	}
	List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = commands.list.Get();
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	list->SetPipelineState(pipeline.Get());
	const auto bindGeometry = [&](ID3D12GraphicsCommandList *commands) {
		commands->SetGraphicsRootSignature(desc.pRootSignature);
		commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		commands->IASetVertexBuffers(31, 1, &vb);
		commands->OMSetRenderTargets(1, &rtv, FALSE, isStream ? &dsv : nullptr);
		if (isStream)
			commands->OMSetStencilRef(0x35);
		const D3D12_VIEWPORT viewport{0,0,width,1,0,1};
		const D3D12_VIEWPORT viewports[]{viewport, viewport};
		commands->RSSetViewports(features.viewInstancing ? 2 : 1, viewports);
	};
	bindGeometry(list);
	const float black[4]{};
	list->ClearRenderTargetView(rtv, black, 0, nullptr);
	if (isStream)
		list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.5f, 0xb5, 0, nullptr);
	const auto selectPixel = [&](ID3D12GraphicsCommandList *commands, LONG x) {
		const D3D12_RECT rect{x,0,x+1,1};
		const D3D12_RECT rects[]{features.viewInstancing ? D3D12_RECT{} : rect, rect};
		commands->RSSetScissorRects(features.viewInstancing ? 2 : 1, rects);
	};
	auto draw = [&](LONG x, int mode, double index) {
		selectPixel(list, x);
		MigotoCommandVmUtils::SetGlobal(L"$mode", mode);
		MigotoCommandVmUtils::SetGlobal(L"$index", index);
		list->DrawInstanced(3, 1, 0, 0);
	};
	draw(0, 1, 0);
	draw(1, 0, 0);
	draw(2, 1, 1);
	draw(3, 1, -1);
	draw(4, 1, 0.5);
	draw(5, 2, 0);
	draw(6, 3, 0);
	load("vb31->elementoffset(color,0)=8\n");
	list->SetPipelineState(pipeline.Get());
	draw(7, 0, 0);
	const auto nativeDraw = [&](LONG x) {
		selectPixel(native, x);
		native->DrawInstanced(3, 1, 0, 0);
	};
	nativeDraw(8);

	const auto writeFix = [&](UINT64 hash, const char *stage, const std::string &source) {
		wchar_t filename[40];
		swprintf_s(filename, L"%016llx-%S.bin", static_cast<unsigned long long>(hash), stage);
		ComPtr<ID3DBlob> code;
		const auto profile = std::string(stage) + "_5_0";
		Check(D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", profile.c_str(), 0, 0, &code, nullptr));
		const auto file = fixes / filename;
		std::ofstream output(file, std::ios::binary);
		output.write(static_cast<const char *>(code->GetBufferPointer()), code->GetBufferSize());
		Require(output.good(), "write replacement bytecode");
		return file;
	};
	std::string halfAlpha = vertex;
	halfAlpha.replace(halfAlpha.find("o.c=c;"), 6, "o.c=float4(c.rgb,0.5);");
	const auto vsFile = writeFix(shaders.vs, "vs", halfAlpha);
	const auto psFile = writeFix(shaders.ps, "ps",
		"float4 main(float4 p:SV_Position,float4 c:COLOR):SV_Target{return c.brga;}");
	load("if $mode == 1\nvb31->elementoffset(color,0)=4\nelse\nvb31->elementoffset(color,0)=8\nendif\n"
		"if $mode == 2\nhandling=skip\nrun=CustomShaderLayoutPixel\nendif\n"
		"if $mode == 3\nhandling=skip\nrun=CustomShaderLayoutMask\nendif\n");
	list->SetPipelineState(pipeline.Get());
	draw(9, 0, 0);
	if (isStream)
		list->OMSetStencilRef(0);
	draw(22, 0, 0);
	if (isStream)
		list->OMSetStencilRef(0x35);
	ComPtr<ID3D12GraphicsCommandList1> depthList;
	if (features.depthBounds) {
		Check(list->QueryInterface(IID_PPV_ARGS(&depthList)));
		depthList->OMSetDepthBounds(0.75f, 1.f);
	}
	draw(23, 0, 0);
	if (depthList)
		depthList->OMSetDepthBounds(0.f, 1.f);
	draw(24, 0, 0);
	draw(25, 3, 0);
	nativeDraw(26);
	nativeDraw(10);
	draw(20, 2, 0);
	nativeDraw(21);
	writeFix(shaders.ps, "ps",
		"float4 main(float4 p:SV_Position,float4 c:COLOR):SV_Target{return float4(1-c.rgb,c.a);}");
	draw(11, 1, 0); // A new layout must use the bytes already bound, even after the file changes.
	load("vb31->elementoffset(color,0)=4\n");
	draw(12, 0, 0); // Reload changes the rule; only a game bind changes the active shaders.
	list->SetPipelineState(pipeline.Get());
	draw(13, 0, 0);
	nativeDraw(14);

	desc.RasterizerState.FrontCounterClockwise = TRUE;
	auto createdWithFixes = CreateLayoutPipeline(device, wrapped.Get(), desc, pipelinePath, features);
	DX12PsoShaderInfo original{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(createdWithFixes.Get()), &original)
		&& original.vs == shaders.vs && original.ps == shaders.ps, "a PSO created with fixes keeps both game identities");
	list->ClearState(createdWithFixes.Get());
	bindGeometry(list);
	draw(15, 0, 0);

	List initial(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, createdWithFixes.Get());
	bindGeometry(initial.list.Get());
	selectPixel(initial.list.Get(), 16);
	initial.list->DrawInstanced(3, 1, 0, 0);
	Check(initial.list->Close());
	List reset(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	Check(reset.list->Close());
	Check(reset.allocator->Reset());
	Check(reset.list->Reset(reset.allocator.Get(), createdWithFixes.Get()));
	bindGeometry(reset.list.Get());
	selectPixel(reset.list.Get(), 17);
	reset.list->DrawInstanced(3, 1, 0, 0);
	Check(reset.list->Close());

	std::filesystem::remove(vsFile);
	std::filesystem::remove(psFile);
	load("vb31->elementoffset(color,0)=8\n");
	list->SetPipelineState(createdWithFixes.Get());
	draw(18, 0, 0);
	nativeDraw(19);

	std::array<AuditTessellationShader, 3> stages{{{"hs"}, {"ds"}, {"gs"}}};
	for (auto &stage : stages)
		stage.Compile(fixes);
	auto patchDesc = desc;
	patchDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
	patchDesc.HS = {stages[0].original->GetBufferPointer(), stages[0].original->GetBufferSize()};
	patchDesc.DS = {stages[1].original->GetBufferPointer(), stages[1].original->GetBufferSize()};
	patchDesc.GS = {stages[2].original->GetBufferPointer(), stages[2].original->GetBufferSize()};
	auto patch = CreateLayoutPipeline(device, wrapped.Get(), patchDesc, pipelinePath, features);
	DX12PsoShaderSummary summary{};
	const auto patchIndex = DX12GetPipelineIndex(DX12WrapperRuntimeUtils::UnwrapPipelineState(patch.Get()));
	Require(DX12GetPsoShaderSummary(patchIndex, &summary), "published game pipeline stage summary");
	std::vector<std::pair<UINT64, std::string>> identities;
	summary.VisitGraphics([&](const char *, UINT64 hash, const std::string &model) {
		identities.emplace_back(hash, model);
	});
	Require(identities == std::vector<std::pair<UINT64, std::string>>{
		{shaders.vs, "vs_5_0"}, {stages[0].hash, "hs_5_0"}, {stages[1].hash, "ds_5_0"},
		{stages[2].hash, "gs_5_0"}, {shaders.ps, "ps_5_0"}}, "archive all five original hashes and models in pipeline order");
	const auto configurePatch = [&](const char *layout, int skipped = -1) {
		std::ostringstream body;
		body << layout;
		for (size_t i = 0; i < stages.size(); ++i) {
			body << "\n[ShaderOverridePatch" << stages[i].stage << "]\nhash=" << std::hex << stages[i].hash << "\n";
			body << "$stage_order = $stage_order * 10 + " << (i+1) << "\n";
			if (i < 2)
				body << "filter_index=" << (i + 4) << ".25\n";
			else
				body << "$patch_indices = hs == 4.25 && ds == 5.25\n$geometry_index=gs\n";
			if (static_cast<int>(i) == skipped)
				body << "handling=skip\n";
		}
		body << "\n[Constants]\nglobal $matched_geometry_model=0\n"
			"[ShaderRegexPatchGeometry]\nshader_model=gs_5_0\nfilter_index=-9.5\nrun=CommandListGeometryModel\n"
			"[CommandListGeometryModel]\n$matched_geometry_model = $matched_geometry_model + 1\n";
		load(body.str().c_str());
	};
	const auto drawPatch = [&](UINT x) {
		list->SetPipelineState(patch.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
		draw(x, 0, 0);
	};
	const std::array<unsigned, 5> masks{0, 1, 2, 4, 7};
	for (UINT i = 0; i < masks.size(); ++i) {
		for (size_t stage = 0; stage < stages.size(); ++stage)
			stages[stage].Write((masks[i] & (1u << stage)) ? stages[stage].replacement.Get() : nullptr);
		configurePatch("");
		MigotoCommandVmUtils::SetGlobal(L"$stage_order", 0);
		MigotoCommandVmUtils::SetGlobal(L"$matched_geometry_model", 0);
		drawPatch(27+i);
		const bool explicitGeometry = (masks[i] & 4) != 0;
		Require(MigotoCommandVmUtils::State{}.Evaluate(L"$patch_indices") == 1 &&
			MigotoCommandVmUtils::State{}.Evaluate(L"$geometry_index") == (explicitGeometry ? 1.0 : -9.5),
			"HS, DS and GS can be queried from the same patch draw");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$matched_geometry_model") == (explicitGeometry ? 0 : 1),
			"model-only GS command follows the accepted geometry file independently of HS and DS");
		Require(MigotoCommandVmUtils::LookupVariable({}, L"$stage_order") == 123,
			"draw executes hull, domain and geometry INI commands in DX11 stage order");
	}
	configurePatch("vb31->elementoffset(color,0)=8\nhandling=skip\nrun=CustomShaderLayoutPixel\n");
	drawPatch(32);
	const HANDLE held = CreateFileW(stages[0].file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(held != INVALID_HANDLE_VALUE, "hold the hull shader binary during the first bind");
	configurePatch("");
	MigotoCommandVmUtils::SetGlobal(L"$matched_geometry_model", 0);
	drawPatch(33);
	Require(MigotoCommandVmUtils::LookupVariable({}, L"$matched_geometry_model") == 1,
		"transient read failure leaves the bound game geometry shader eligible");
	CloseHandle(held);
	drawPatch(34); // Same PSO, same config, file available again.
	Require(MigotoCommandVmUtils::LookupVariable({}, L"$matched_geometry_model") == 1,
		"successful retry suppresses the GS regex without another reload");
	for (UINT i = 0; i < stages.size(); ++i) {
		configurePatch("", i);
		drawPatch(35+i);
	}
	for (const auto &stage : stages)
		stage.Write(stage.original.Get());
	configurePatch("");
	drawPatch(38);
	for (const auto &stage : stages)
		stage.Write(nullptr);
	configurePatch("");
	drawPatch(39);

	// Exercise file-only fixes through the same reload used by the F10 binding.
	std::ofstream(path) << "[Hunting]\nhunting=0\n";
	const auto reloadFiles = [&] {
		DX12Input::CompleteReload(DX12ModLoadReason::UserReload, path.c_str());
		Require(DX12Input::LastReload.load() == 1, "reload standalone binary shader files");
		Require(!DX12ModHasActiveShaderOverrides(), "standalone files do not enable draw command matching");
	};
	auto &geometry = stages[2];
	const auto stem = geometry.file.parent_path() / geometry.file.stem();
	const auto preferred = std::filesystem::path(stem.wstring() + L"_REPLACE.BIN");
	const auto text = std::filesystem::path(stem.wstring() + L"_replace.txt");
	geometry.Write(geometry.replacement.Get());
	reloadFiles();
	drawPatch(40);
	std::ofstream(preferred, std::ios::binary).write(static_cast<const char *>(geometry.original->GetBufferPointer()),
		geometry.original->GetBufferSize());
	reloadFiles();
	drawPatch(41); // Identical preferred bytecode still takes precedence.
	std::ofstream(text) << "timestamp fixture";
	const auto stamp = std::filesystem::last_write_time(preferred);
	std::filesystem::last_write_time(text, stamp - std::chrono::seconds(2));
	reloadFiles();
	drawPatch(42);
	std::filesystem::last_write_time(text, stamp + std::chrono::seconds(2));
	reloadFiles();
	drawPatch(43);
	std::filesystem::last_write_time(text, stamp);
	reloadFiles();
	drawPatch(44);
	const HANDLE lockedPreferred = CreateFileW(preferred.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(lockedPreferred != INVALID_HANDLE_VALUE, "hold preferred shader while the plain binary remains available");
	reloadFiles();
	drawPatch(45);
	CloseHandle(lockedPreferred);
	std::filesystem::remove(text);
	std::filesystem::remove(preferred);
	const auto plainText = std::filesystem::path(stem.wstring() + L".txt");
	std::ofstream(plainText) << "stale plain cache";
	std::filesystem::last_write_time(plainText, std::filesystem::last_write_time(geometry.file) + std::chrono::seconds(2));
	reloadFiles();
	drawPatch(46);
	std::filesystem::remove(plainText);
	reloadFiles();
	drawPatch(47);
	std::ofstream(path) << "[DX12Gates]\nmod_load=0\n";
	reloadFiles(); // This changes the stage gates without publishing a configuration generation.
	drawPatch(48);
	std::ofstream(path) << "[Hunting]\nhunting=0\n";
	reloadFiles();
	drawPatch(49);
	geometry.Write(nullptr);
	const auto junk = fixes / L"g123456789abcdef-gs.bin";
	const auto unknownStage = fixes / L"0123456789abcdef-xx.bin";
	const auto subdir = fixes / L"nested";
	std::filesystem::create_directory(subdir);
	std::ofstream(subdir / preferred.filename()) << "nested";
	std::ofstream(junk) << "not a hash";
	std::ofstream(unknownStage) << "unknown stage";
	reloadFiles();
	drawPatch(50);
	Require(!DX12ModHasShaderFixes(), "unrelated files leave binary pipeline tracking idle");
	std::filesystem::remove(subdir / preferred.filename());
	std::filesystem::remove(subdir);
	std::filesystem::remove(junk);
	std::filesystem::remove(unknownStage);
	const auto psStem = (fixes / psFile.stem()).wstring();
	const auto sourcePath = std::filesystem::path(psStem + L"_replace.txt");
	const auto cached = std::filesystem::path(psStem + L"_replace.bin");
	const auto nested = fixes / L"nested";
	std::filesystem::create_directory(nested);
	std::ofstream(nested / L"first.h") << "#include \"color.h\"\n";
	std::ofstream(fixes / L"color.h") << "#define RGB float4(0,1,0,1)\n";
	std::ofstream(nested / L"color.h") << "#define RGB float4(0,0,1,1)\n";
	constexpr char pixelSource[] = "#include \"nested/first.h\"\nfloat4 main():SV_Target{return RGB;}\n";
	std::ofstream(sourcePath) << pixelSource;
	reloadFiles();
	drawPatch(51);
	Require(!std::filesystem::exists(cached), "cache writing defaults to off");
	std::ofstream(path) << "[Rendering]\ncache_shaders=true\nrecursive_include=1\n";
	reloadFiles();
	drawPatch(52);
	Require(std::filesystem::exists(cached) && std::filesystem::last_write_time(cached) ==
		std::filesystem::last_write_time(sourcePath), "compiled HLSL cache carries the source timestamp");
	const auto sourceStamp = std::filesystem::last_write_time(sourcePath);
	std::ofstream(sourcePath) << "invalid replacement";
	std::filesystem::last_write_time(sourcePath, sourceStamp);
	reloadFiles();
	drawPatch(53); // A valid binary wins even when the text would fail to compile.
	std::filesystem::last_write_time(sourcePath, sourceStamp + std::chrono::seconds(2));
	reloadFiles();
	drawPatch(54); // Stale binary and invalid text retain the last working PS.
	std::ofstream(sourcePath) << "float4 main():SV_Target{return float4(0,1,0,1);}";
	std::filesystem::last_write_time(sourcePath, sourceStamp + std::chrono::seconds(4));
	const auto blockedCache = CreateFileW(cached.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(blockedCache != INVALID_HANDLE_VALUE, "prevent replacement of stale cache on disk");
	reloadFiles();
	drawPatch(55);
	CloseHandle(blockedCache);
	Require(std::filesystem::last_write_time(cached) == sourceStamp, "failed cache publication preserves prior file");
	std::ofstream(path) << "[Rendering]\ncache_shaders=true\n[ShaderOverrideModel]\nhash=" << std::hex << shaders.ps << "\nmodel=ps_4_0\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, path.c_str());
	drawPatch(56);
	std::vector<unsigned char> cachedBytes;
	std::string cachedModel;
	Require(ReadFileBytes(cached.c_str(), &cachedBytes) && dx12_shader_parse::GetShaderModelFromBytes(
		cachedBytes.data(), cachedBytes.size(), &cachedModel) && cachedModel == "ps_4_0", "ShaderOverride model selects compiler profile");
	std::filesystem::remove(cached);
	std::filesystem::remove(sourcePath);
	std::filesystem::remove(nested / L"first.h");
	std::filesystem::remove(nested / L"color.h");
	std::filesystem::remove(nested);
	std::filesystem::remove(fixes / L"color.h");
	std::ofstream(path) << "[Hunting]\nhunting=0\n";
	reloadFiles(); // Removal must clear the previous PS even when no bind happens in this generation.
	std::ofstream(sourcePath) << "#error first compile after removal";
	geometry.Write(geometry.replacement.Get());
	reloadFiles();
	drawPatch(57); // Bad PS with no history uses the original PS and the good GS.
	geometry.Write(nullptr);
	reloadFiles();
	drawPatch(58);
	writeFix(shaders.ps, "ps", "float4 main():SV_Target{return float4(0,1,0,1);}");
	const auto lockedBinary = CreateFileW(psFile.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(lockedBinary != INVALID_HANDLE_VALUE, "hold binary with a broken text fallback");
	reloadFiles();
	drawPatch(59);
	CloseHandle(lockedBinary);
	drawPatch(60); // The broken text must not suppress a retry of the unreadable binary.
	std::filesystem::remove(psFile);
	std::filesystem::remove(sourcePath);
	reloadFiles();
	drawPatch(61);

	const auto asmPath = std::filesystem::path(psStem + L".txt");
	constexpr char constantBlue[] = "float4 main():SV_Target{return float4(0,0,1,1);}";
	ComPtr<ID3DBlob> blueCode, blueListing;
	Check(D3DCompile(constantBlue, sizeof(constantBlue)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &blueCode, nullptr));
	Check(D3DDisassemble(blueCode->GetBufferPointer(), blueCode->GetBufferSize(), 0, nullptr, &blueListing));
	const auto listing = static_cast<const char *>(blueListing->GetBufferPointer());
	const auto checkCachedSignature = [&](ID3DBlob *reference) {
		Require(ReadFileBytes(psFile.c_str(), &cachedBytes), "read assembled plain .bin cache");
		ComPtr<ID3DBlob> originalSignature, cachedSignature;
		Check(D3DGetInputSignatureBlob(reference->GetBufferPointer(), reference->GetBufferSize(), &originalSignature));
		Check(D3DGetInputSignatureBlob(cachedBytes.data(), cachedBytes.size(), &cachedSignature));
		Require(originalSignature->GetBufferSize() == cachedSignature->GetBufferSize() &&
			!memcmp(originalSignature->GetBufferPointer(), cachedSignature->GetBufferPointer(), originalSignature->GetBufferSize()),
			"assembler takes its input signature from the configured source");
	};
	std::ofstream(path) << "[Rendering]\ncache_shaders=true\n";
	std::ofstream(asmPath) << listing;
	reloadFiles();
	drawPatch(62);
	Require(std::filesystem::exists(psFile) && std::filesystem::last_write_time(psFile) == std::filesystem::last_write_time(asmPath),
		"DXBC assembly creates a timestamped plain binary");
	checkCachedSignature(ps.Get());
	std::filesystem::remove(psFile);
	std::ofstream(path) << "[Rendering]\ncache_shaders=true\nassemble_signature_comments=true\n";
	reloadFiles();
	drawPatch(63);
	checkCachedSignature(blueCode.Get());
	std::filesystem::remove(psFile);
	std::ofstream(sourcePath) << "float4 main():SV_Target{return float4(0,1,0,1);}";
	reloadFiles();
	drawPatch(64); // HLSL precedes ASM when no binary is current.
	std::filesystem::remove(cached);
	std::ofstream(sourcePath) << "#error fall through to the other text candidate";
	reloadFiles();
	drawPatch(65);
	std::filesystem::remove(sourcePath);
	std::filesystem::remove(psFile);
	ComPtr<ID3DBlob> gameListing;
	Check(D3DDisassemble(ps->GetBufferPointer(), ps->GetBufferSize(), 0, nullptr, &gameListing));
	std::ofstream(asmPath) << static_cast<const char *>(gameListing->GetBufferPointer()) << "\nunknown_instruction\n";
	reloadFiles();
	drawPatch(66); // A line error on a live stage retains the successful replacement.
	Require(!std::filesystem::exists(psFile), "a listing with a parse error never populates the cache");
	std::filesystem::remove(asmPath);
	reloadFiles();
	drawPatch(67);
	std::ofstream(asmPath) << listing << "\nunknown_instruction\n";
	reloadFiles();
	drawPatch(68); // DX11 permits individually invalid lines on a first assembly.
	Require(!std::filesystem::exists(psFile), "partial first assembly runs without caching");
	std::filesystem::remove(asmPath);
	reloadFiles();
	drawPatch(69);
	std::ofstream(psFile, std::ios::binary).write(static_cast<const char *>(ps->GetBufferPointer()), ps->GetBufferSize());
	reloadFiles();
	drawPatch(70); // Exact game binary is an accepted fix without a derived PSO.
	std::filesystem::remove(psFile);
	std::ofstream(asmPath) << listing << "\nunknown_instruction\n";
	reloadFiles();
	drawPatch(71); // Its live edit must remain strict even though the last code was identical.
	std::filesystem::remove(asmPath);
	reloadFiles();
	drawPatch(72);

	writeFix(shaders.ps, "ps", "float4 main(float4 p:SV_Position,float4 c:COLOR):SV_Target{return c.brga;}");
	reloadFiles();
	drawPatch(73);
	constexpr char incompatiblePixel[] = "cbuffer Missing:register(b0){float4 color;};"
		"float4 main():SV_Target{return color;}";
	writeFix(shaders.ps, "ps", incompatiblePixel);
	geometry.Write(geometry.replacement.Get());
	stages[0].Write(stages[0].replacement.Get());
	const auto rejectedDraw = [&](UINT x) {
		reloadFiles();
		ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_PS_ROOT_SIGNATURE_MISMATCH,
			[&] { drawPatch(x); });
	};
	rejectedDraw(74); // Two new stages can run with the previous accepted PS.
	drawPatch(80); // Rebinding the same generation must not ask the driver to reject it again.
	stages[0].Write(nullptr);
	rejectedDraw(75); // The fallback must also honor the deleted hull shader.
	std::filesystem::remove(psFile);
	reloadFiles();
	drawPatch(76);
	writeFix(shaders.ps, "ps", incompatiblePixel);
	rejectedDraw(77); // With no PS history the game stage still composes with the GS.
	geometry.Write(nullptr);
	writeFix(shaders.ps, "ps", constantBlue);
	reloadFiles();
	drawPatch(78);
	std::filesystem::remove(psFile);
	reloadFiles();
	drawPatch(79);

	// The new GS and PS agree on TINT; neither links to its original partner.
	constexpr char linkedGeometry[] =
		"struct In{float4 p:SV_Position;float4 c:COLOR;};struct Out{float4 p:SV_Position;float4 c:TINT;};"
		"[maxvertexcount(3)] void main(triangle In v[3],inout TriangleStream<Out> outStream){"
		"[unroll] for(uint i=0;i<3;++i){Out o;o.p=v[i].p;o.c=v[i].c.brga;outStream.Append(o);}}";
	writeFix(geometry.hash, "gs", linkedGeometry);
	writeFix(shaders.ps, "ps", "float4 main(float4 p:SV_Position,float4 c:TINT):SV_Target{return c;}");
	std::string incompatibleVertex = vertex;
	incompatibleVertex.replace(incompatibleVertex.find("pad.x"), 5, "pad.x+offset");
	writeFix(shaders.vs, "vs", "cbuffer Missing:register(b0){float offset;};" + incompatibleVertex);
	reloadFiles();
	ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_VS_ROOT_SIGNATURE_MISMATCH,
		[&] { drawPatch(81); });
	std::filesystem::remove(vsFile);
	geometry.Write(nullptr);
	stages[0].Write(stages[0].replacement.Get());
	reloadFiles();
	ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_SHADER_LINKAGE_SEMANTICNAME_NOT_FOUND,
		[&] { drawPatch(82); }); // Removing the partner also invalidates the historical PS.
	writeFix(geometry.hash, "gs", linkedGeometry);
	reloadFiles();
	drawPatch(83);
	geometry.Write(nullptr);
	stages[0].Write(nullptr);
	std::filesystem::remove(psFile);
	reloadFiles();
	drawPatch(84);

	// Mod selection must inspect the original instructions, including on the first
	// bind of an existing PSO after F10 and when creating a new pipeline.
	const auto configureRegex = [&](const std::string &pattern, const std::string &extra = {}) {
		std::ofstream(path) << "[ShaderRegexColor]\nshader_model=ps_5_0\nrun=CommandListRegexSkip\n"
			<< extra << "\n[shaderregexcolor.pAtTeRn]\n" << pattern
			<< "\n[CommandListRegexSkip]\nhandling=skip\n";
		DX12Input::CompleteReload(DX12ModLoadReason::UserReload, path.c_str());
	};
	const std::string vertexColor = migoto::tests::shader_regex::varyingPattern;
	configureRegex(vertexColor);
	ComPtr<ID3DBlob> greenCode;
	constexpr auto &greenShader = migoto::tests::shader_regex::constantPixel;
	Check(D3DCompile(greenShader, sizeof(greenShader)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &greenCode, nullptr));
	auto greenDesc = desc;
	greenDesc.PS = {greenCode->GetBufferPointer(), greenCode->GetBufferSize()};
	auto greenPipeline = CreateLayoutPipeline(device, wrapped.Get(), greenDesc, pipelinePath, features);
	bindGeometry(list);
	const auto regexDraw = [&](UINT x, ID3D12PipelineState *pso) {
		list->SetPipelineState(pso);
		draw(x, 0, 0);
	};
	regexDraw(85, pipeline.Get());
	regexDraw(86, greenPipeline.Get());
	regexDraw(87, pipeline.Get());
	configureRegex(migoto::tests::shader_regex::constantPattern);
	regexDraw(88, pipeline.Get());
	regexDraw(89, greenPipeline.Get());
	std::ostringstream excluded;
	excluded << "exclude_hash=" << std::hex << shaders.ps << "\n";
	configureRegex(vertexColor, excluded.str());
	regexDraw(90, pipeline.Get());
	configureRegex("(?<bad");
	regexDraw(91, pipeline.Get());
	configureRegex(vertexColor + "\n[ShaderRegexColor.PatternA]\n.*");
	regexDraw(92, pipeline.Get());
	configureRegex(vertexColor + "\n[ShaderRegexColor.Pattern.Unknown]\nret");
	regexDraw(93, pipeline.Get());
	configureRegex(vertexColor);
	regexDraw(94, pipeline.Get());
	configureRegex(vertexColor + "\n[ShaderRegexColor.PATTERN]\nnever_matches_this_shader");
	regexDraw(95, pipeline.Get());
	configureRegex("#a_literal_not_in_this_shader");
	regexDraw(96, pipeline.Get());
	configureRegex(vertexColor, "temps=output");
	regexDraw(97, pipeline.Get());
	configureRegex("");
	regexDraw(98, pipeline.Get());
	const auto orderMod = dir / L"groups.ini";
	std::ofstream(path) << "[Include]\ninclude=groups.ini\n";
	std::ofstream(orderMod) << "namespace=Order.Mod\n[Constants]\nglobal $sequence=0\n"
		"[ShaderRegexalpha]\nshader_model=ps_5_0\nrun=CommandListSecond\n[ShaderRegexalpha.Pattern]\n" << vertexColor <<
		"\n[CommandListSecond]\n$sequence=$sequence*10+2\n"
		"[ShaderRegexZulu]\nshader_model=ps_5_0\nrun=CommandListFirst\n[ShaderRegexZulu.Pattern]\n" << vertexColor <<
		"\n[CommandListFirst]\n$sequence=$sequence*10+1\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, path.c_str());
	regexDraw(99, pipeline.Get());
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$sequence", L"Order.Mod") == 12,
		"matching groups run in DX11 group-name order within a dotted namespace");
	std::filesystem::remove(orderMod);
	const auto loadRules = [&](const std::string &rules) {
		std::ofstream(path) << rules;
		DX12Input::CompleteReload(DX12ModLoadReason::UserReload, path.c_str());
	};
	const auto patchRule = [&](const std::string &replacement, const std::string &options = {}) {
		// Replacement precedes its parent and Pattern in the INI.
		return "[ShaderRegexA.Pattern.Replace]\n" + replacement +
			"\n[ShaderRegexA]\nshader_model=ps_5_0\n" + options +
			"[ShaderRegexA.Pattern]\n" + vertexColor + "\n";
	};
	const std::string blueMov = "mov ${output}, l(0, 0, 1.000000, 1.000000)";
	const std::string greenMov = "mov o0.xyzw, l(0, 1.000000, 0, 1.000000)";
	const std::string bluePattern = R"(^mov (o0\.xyzw), l\(0, 0, 1\.000000, 1\.000000\))";
	const std::string secondRule = "[ShaderRegexB]\nshader_model=ps_5_0\n[ShaderRegexB.Pattern]\n" + bluePattern + "\n";
	const auto blueRule = patchRule(blueMov);
	loadRules("[Rendering]\noverride_directory=\n" + blueRule);
	Require(DX12ModHasShaderFixes() && !DX12ModHasActiveShaderOverrides(), "regex-only binaries need only the PSO hook");
	regexDraw(100, pipeline.Get());
	regexDraw(101, greenPipeline.Get());
	loadRules(secondRule + "[ShaderRegexB.Pattern.Replace]\nmov $1, l(1.000000, 1.000000, 0, 1.000000)\n" + blueRule);
	regexDraw(102, pipeline.Get()); // B rewrites A's blue to yellow.
	const auto newRegexPso = CreateLayoutPipeline(device, wrapped.Get(), desc, pipelinePath, features);
	regexDraw(103, newRegexPso.Get());
	loadRules(secondRule + "[ShaderRegexB.Pattern.Replace]\n\n" + patchRule(blueMov + "\\n" + greenMov));
	regexDraw(104, pipeline.Get()); // B deletes the first instruction; the escaped newline introduced the second.
	loadRules("[ShaderRegexB]\nshader_model=ps_5_0\nhandling=skip\n[ShaderRegexB.Pattern]\n" + bluePattern + "\n" + blueRule);
	regexDraw(105, pipeline.Get());
	writeFix(shaders.ps, "ps", greenShader);
	loadRules(blueRule);
	regexDraw(106, pipeline.Get());
	std::ofstream(psFile, std::ios::binary).write(static_cast<const char *>(ps->GetBufferPointer()), ps->GetBufferSize());
	loadRules(blueRule);
	regexDraw(107, pipeline.Get()); // An explicit copy of the game bytecode also wins.
	std::filesystem::remove(psFile);
	loadRules(blueRule);
	regexDraw(108, pipeline.Get());
	loadRules(patchRule(blueMov, excluded.str()));
	regexDraw(109, pipeline.Get());
	loadRules(patchRule("mov ${missing}, l(0, 0, 1, 1)", "handling=skip\n"));
	regexDraw(110, pipeline.Get()); // A failed substitution must not activate the command.
	loadRules("[ShaderRegexA]\nshader_model=ps_5_0\nhandling=skip\n[ShaderRegexA.Pattern.Replace]\nret\n");
	regexDraw(111, pipeline.Get());
	loadRules(blueRule + "[ShaderRegexZ]\nshader_model=ps_5_0\n[ShaderRegexZ.Pattern]\n^ps_5_0$\n"
		"[ShaderRegexZ.Pattern.Replace]\ninvalid_shader_model\n");
	regexDraw(112, pipeline.Get()); // Signature assembly fails before publication.
	loadRules("");
	regexDraw(113, pipeline.Get());
	TestShaderRegexDeclarations(pipeline.Get(), loadRules, regexDraw);
	const auto drawRejectedFile = [&](UINT x, ID3D12PipelineState *pso) {
		ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_PS_ROOT_SIGNATURE_MISMATCH,
			[&] { regexDraw(x, pso); });
	};
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules(blueRule);
	drawRejectedFile(122, pipeline.Get()); // First explicit file fails; the regex still supplies blue.
	writeFix(shaders.ps, "ps", greenShader);
	loadRules(blueRule);
	regexDraw(123, pipeline.Get());
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules(blueRule);
	drawRejectedFile(124, pipeline.Get()); // The last working explicit file takes precedence.
	auto fresh = CreateLayoutPipeline(device, wrapped.Get(), desc, pipelinePath, features);
	drawRejectedFile(125, fresh.Get()); // Same hash, independent explicit history.
	std::filesystem::remove(psFile);
	loadRules(blueRule);
	regexDraw(126, pipeline.Get());
	loadRules("");
	regexDraw(127, pipeline.Get());
	std::ofstream(psFile, std::ios::binary).write(static_cast<const char *>(ps->GetBufferPointer()), ps->GetBufferSize());
	loadRules(blueRule);
	regexDraw(128, pipeline.Get());
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules(blueRule);
	drawRejectedFile(129, pipeline.Get()); // Even a previous file identical to the game outranks regex.
	std::filesystem::remove(psFile);
	loadRules(blueRule);
	regexDraw(130, pipeline.Get());
	writeFix(shaders.vs, "vs", halfAlpha);
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules("[ShaderRegexSwap]\nshader_model=ps_5_0\n[ShaderRegexSwap.Pattern]\n"
		R"(^\s*mov\s+o0\.xyzw,\s*(v[0-9]+)\.xyzw)" "\n[ShaderRegexSwap.Pattern.Replace]\nmov o0.xyzw, $1.zyxw\n");
	drawRejectedFile(131, pipeline.Get()); // Alpha comes from the explicit VS; blue comes from the regex PS.
	std::filesystem::remove(vsFile);
	std::filesystem::remove(psFile);

	std::ostringstream stageRules;
	stageRules << "[Constants]\nglobal $by_hash=0\nglobal $by_ps=0\nglobal $shared=0\n"
		"global $ps_index=0\nglobal $vs_index=0\nglobal $cs_missing=0\n"
		"[ShaderOverrideExact]\nhash=" << std::hex << shaders.ps << "\nrun=CommandListHash\n"
		"[CommandListHash]\n$by_hash=$by_hash+1\n$ps_index=ps\n$vs_index=vs\n$cs_missing=cs === -0.0\n"
		"[ShaderRegexPixel]\nshader_model=ps_5_0\nfilter_index=-3.5\nrun=CommandListPixel\n[ShaderRegexPixel.Pattern]\n" << vertexColor <<
		"\n[CommandListPixel]\n$by_ps=$by_ps+1\n"
		"[ShaderRegexShared]\nshader_model=vs_5_0 ps_5_0\nrun=CommandListShared\n"
		"[CommandListShared]\n$shared=$shared+1\n";
	const auto commandDraw = [&](ID3D12GraphicsCommandList *commands, UINT x, unsigned psCommands, unsigned sharedCommands) {
		for (const auto *variable : {L"$by_hash", L"$by_ps", L"$shared"})
			MigotoCommandVmUtils::SetGlobal(variable, 0);
		selectPixel(commands, x);
		commands->DrawInstanced(3, 1, 0, 0);
		MigotoCommandVmUtils::State vm;
		Require(vm.Evaluate(L"$by_hash", {}) == 1, "direct ShaderOverride stays active");
		Require(vm.Evaluate(L"$ps_index", {}) == (psCommands ? -3.5 : 1.0), "bound stage sources select the current PS index");
		Require(vm.Evaluate(L"$vs_index", {}) == (sharedCommands ? 1.0 : 0.0), "command-only regex links default index one");
		Require(vm.Evaluate(L"$cs_missing", {}) == 1, "missing CS reads as negative zero during a draw");
		Require(vm.Evaluate(L"$by_ps", {}) == psCommands, "only the eligible PS links its pattern command");
		Require(vm.Evaluate(L"$shared", {}) == sharedCommands, "a shared VS/PS group runs once on an eligible stage");
	};
	writeFix(shaders.ps, "ps", greenShader);
	loadRules(stageRules.str());
	list->SetPipelineState(pipeline.Get());
	commandDraw(list, 132, 0, 1);
	writeFix(shaders.vs, "vs", halfAlpha);
	loadRules(stageRules.str());
	list->SetPipelineState(pipeline.Get());
	commandDraw(list, 133, 0, 0);
	std::filesystem::remove(psFile);
	std::filesystem::remove(vsFile);
	loadRules(stageRules.str());
	List afterReload(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, pipeline.Get());
	bindGeometry(afterReload.list.Get());
	commandDraw(afterReload.list.Get(), 134, 1, 1);
	commandDraw(list, 135, 0, 0); // Same PSO and generation, still bound to the explicit shaders.
	commandDraw(afterReload.list.Get(), 136, 1, 1);
	Check(afterReload.list->Close());
	list->SetPipelineState(pipeline.Get());
	commandDraw(list, 137, 1, 1);

	// A masked PS resource action cannot disqualify the active hash or VS.
	// Once both stages are explicit, the shared regex has no active link.
	const D3D12_INDIRECT_ARGUMENT_DESC drawArgument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
	const D3D12_COMMAND_SIGNATURE_DESC indirectDesc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &drawArgument};
	ComPtr<ID3D12CommandSignature> indirectSignature;
	Check(wrapped->CreateCommandSignature(&indirectDesc, nullptr, IID_PPV_ARGS(&indirectSignature)));
	const auto indirectBuffer = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DRAW_ARGUMENTS));
	std::ostringstream indirectRules;
	indirectRules << "[Constants]\nglobal $indirect_hash=0\nglobal $indirect_shared=0\n"
		"global $indirect_vs=-9\nglobal $indirect_ps=-9\n"
		"[ShaderOverrideExact]\nhash=" << std::hex << shaders.ps << "\nfilter_index=-3.5\n$indirect_hash=draw_type\n"
		"$indirect_vs=vs\nif ps == -3.5\npost $indirect_ps=ps\nendif\n"
		"[ShaderRegexPixel]\nshader_model=ps_5_0\nps-t0=null\n"
		"[ShaderRegexShared]\nshader_model=vs_5_0 ps_5_0\nfilter_index=8\n$indirect_shared=$indirect_shared+1\n";
	const auto checkIndirectStages = [&](unsigned hashKind, unsigned shared) {
		MigotoCommandVmUtils::SetGlobal(L"$indirect_hash", 0);
		MigotoCommandVmUtils::SetGlobal(L"$indirect_shared", 0);
		MigotoCommandVmUtils::SetGlobal(L"$indirect_vs", -9);
		MigotoCommandVmUtils::SetGlobal(L"$indirect_ps", -9);
		list->ExecuteIndirect(indirectSignature.Get(), 0, indirectBuffer.Get(), 0, nullptr, 0);
		MigotoCommandVmUtils::State vm;
		Require(vm.Evaluate(L"$indirect_hash") == hashKind && vm.Evaluate(L"$indirect_shared") == shared,
			"indirect scalar eligibility follows the currently bound stages");
		Require(vm.Evaluate(L"$indirect_vs") == (hashKind ? 8.0 * shared : -9.0) &&
			vm.Evaluate(L"$indirect_ps") == (hashKind ? -3.5 : -9.0),
			"indirect stage values follow the bound VS replacement and retain the explicit PS hash filter");
	};
	writeFix(shaders.ps, "ps", greenShader);
	loadRules(indirectRules.str());
	list->SetPipelineState(pipeline.Get());
	checkIndirectStages(5, 1);
	writeFix(shaders.vs, "vs", halfAlpha);
	loadRules(indirectRules.str());
	list->SetPipelineState(pipeline.Get());
	checkIndirectStages(5, 0);
	std::filesystem::remove(psFile);
	std::filesystem::remove(vsFile);
	loadRules(indirectRules.str());
	checkIndirectStages(5, 0); // Old binding still uses the explicit stages.
	list->SetPipelineState(pipeline.Get());
	checkIndirectStages(5, 1); // Newly visible PS resource action now executes on ExecuteIndirect alongside the shared regex.

	// Bind a different game PSO while tracking is off. No SetPipelineState
	// separates re-enabling the commands from the first indirect draw.
	const auto *tracked = DX12CommandListRuntime::GetStatePtrFast(native);
	auto *redPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get());
	auto *greenPso = DX12WrapperRuntimeUtils::UnwrapPipelineState(greenPipeline.Get());
	Require(tracked && tracked->pipelineState == redPso && tracked->boundGamePipeline == redPso &&
		tracked->drawDecision.pipelineState == redPso, "start with the red PSO and its compiled policy");
	const auto oldGeneration = tracked->drawDecision.reloadGeneration;
	loadRules("[Hunting]\nhunting=0\n[Rendering]\noverride_directory=\n");
	Require(!DX12CommandListStateCapture::ShouldTrackPsoState(), "disable PSO tracking for the green bind");
	list->SetPipelineState(greenPipeline.Get());
	Require(tracked->boundGamePipeline == greenPso && tracked->pipelineState == redPso &&
		tracked->BoundPipeline() == greenPso && DX12CommandListRuntime::GetPipelineState(native) == greenPso &&
		!tracked->pipelineBindingGeneration && tracked->drawDecision.reloadGeneration == oldGeneration,
		"an idle bind changes the game PSO without compiling its draw policy");
	const D3D12_DRAW_ARGUMENTS triangle{3, 1, 0, 0};
	Check(indirectBuffer->Map(0, nullptr, &mapped));
	std::memcpy(mapped, &triangle, sizeof(triangle));
	indirectBuffer->Unmap(0, nullptr);
	const auto indirectPixel = [&](LONG x) {
		selectPixel(list, x);
		list->ExecuteIndirect(indirectSignature.Get(), 1, indirectBuffer.Get(), 0, nullptr, 0);
	};
	indirectPixel(154);
	std::ostringstream resumed;
	resumed << "[Constants]\nglobal $trace=0\nglobal $after=0\n"
		"global $before_ps=0\nglobal $after_ps=0\nglobal $after_vs=0\n"
		"[ShaderOverrideRed]\nhash=" << std::hex << shaders.ps << "\nfilter_index=11\n$trace=1\n"
		"[ShaderOverrideGreen]\nhash=" << DX12ModHashShaderBytecode(greenDesc.PS.pShaderBytecode, greenDesc.PS.BytecodeLength)
		<< "\nfilter_index=22\n$trace=2\n[ShaderRegexShared]\nshader_model=vs_5_0 ps_5_0\nfilter_index=8\n"
		"$trace=$trace*10+3\n$before_ps=ps\npost $after=$trace\npost $after_ps=ps\npost $after_vs=vs\n"
		"[ShaderRegexGreen]\nshader_model=ps_5_0\n$trace=$trace*10+4\n[ShaderRegexGreen.Pattern]\n"
		<< migoto::tests::shader_regex::constantPattern << '\n';
	loadRules(resumed.str());
	indirectPixel(155);
	MigotoCommandVmUtils::State resumedVm;
	const auto seesStages = [&](double pixelIndex) {
		return resumedVm.Evaluate(L"$before_ps") == pixelIndex && resumedVm.Evaluate(L"$after_ps") == pixelIndex &&
			resumedVm.Evaluate(L"$after_vs") == 8;
	};
	Require(tracked->pipelineState == greenPso && tracked->drawDecision.pipelineState == greenPso &&
		tracked->drawDecision.reloadGeneration == DX12ModGetReloadGenerationFast() &&
		tracked->drawDecision.reloadGeneration != oldGeneration && resumedVm.Evaluate(L"$trace") == 234 &&
		resumedVm.Evaluate(L"$after") == 234 && seesStages(22), "the green hash and its stage filters reach both phases");
	list->SetPipelineState(pipeline.Get());
	indirectPixel(156);
	Require(tracked->drawDecision.pipelineState == redPso && resumedVm.Evaluate(L"$trace") == 13 &&
		resumedVm.Evaluate(L"$after") == 13 && seesStages(11), "rebinding red discards the green-only command and index");

	const auto skipRule = patchRule(blueMov, "handling=skip\n");
	loadRules(skipRule);
	regexDraw(138, pipeline.Get());
	std::ofstream(psFile, std::ios::binary).write(static_cast<const char *>(ps->GetBufferPointer()), ps->GetBufferSize());
	loadRules(skipRule);
	regexDraw(139, pipeline.Get()); // An identical explicit file suppresses the static skip.
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules(skipRule);
	drawRejectedFile(140, pipeline.Get()); // The retained explicit copy still suppresses it.
	std::filesystem::remove(psFile);
	loadRules(skipRule);
	regexDraw(141, pipeline.Get());
	writeFix(shaders.ps, "ps", incompatiblePixel);
	loadRules(skipRule);
	drawRejectedFile(142, pipeline.Get()); // No usable explicit file: the regex skip is active.
	std::filesystem::remove(psFile);
	const auto partner = [&](UINT x, const std::string &condition, const std::string &groups) {
		std::ostringstream rules;
		rules << "[ShaderOverrideVertex]\nhash=" << std::hex << shaders.vs <<
			"\nif " << condition << "\nhandling=skip\nendif\n" << groups;
		loadRules(rules.str());
		regexDraw(x, pipeline.Get());
	};
	const std::string matching = "[ShaderRegexA]\nshader_model=ps_5_0\nfilter_index=-0.0\n"
		"[ShaderRegexA.Pattern]\n" + vertexColor + "\n";
	const std::string second = "[ShaderRegexB]\nshader_model=ps_5_0\nfilter_index=99\n";
	partner(143, "ps === -0.0 && vs == 1", second + matching);
	partner(144, "ps === 0.0", matching); // A selected negative zero differs from positive zero.
	partner(145, "ps == 99", second + "[ShaderRegexA]\nshader_model=ps_5_0\n" + excluded.str() + "filter_index=7\n");
	partner(146, "ps === 0.0 && gs === -0.0", "[ShaderRegexMiss]\nshader_model=ps_5_0\nfilter_index=8\n"
		"[ShaderRegexMiss.Pattern]\nnever_matches_this_shader\n");
	partner(147, "ps == 1", "[ShaderRegexPatchOnly]\nshader_model=ps_5_0\n[ShaderRegexPatchOnly.Pattern]\n" +
		vertexColor + "\n[ShaderRegexPatchOnly.Pattern.Replace]\n" + blueMov + "\n");
	partner(148, "ps == 1", "[Constants]\nglobal $marker=0\n[ShaderRegexBad]\nshader_model=ps_5_0\nfilter_index=$undeclared\n"
		"filter_index=21\nrun=CommandListEmpty\n[CommandListEmpty]\n$marker=1\n");
	std::ostringstream exactPixel;
	exactPixel << "[ShaderOverridePixelFilter]\nhash=" << std::hex << shaders.ps << "\nfilter_index=17\n";
	const std::string conditional = exactPixel.str() + "[ShaderRegexConditional]\nshader_model=vs_5_0\nif ps == ";
	loadRules(conditional + "19\nhandling=skip\nendif\n");
	regexDraw(149, pipeline.Get());
	loadRules(conditional + "17\nhandling=skip\nendif\n");
	regexDraw(150, pipeline.Get());
	loadRules("[Constants]\nglobal $post_index=0\n[ShaderRegexReader]\nshader_model=vs_5_0\n"
		"post $post_index=$post_index*10+ps\n[ShaderRegexIndex]\nshader_model=ps_5_0\nfilter_index=3\n"
		"[ShaderRegexIndex.Pattern]\n" + vertexColor + "\n");
	regexDraw(151, pipeline.Get());
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$post_index") == 3,
		"a post-only graphics regex reads a matching partner's filter index");
	regexDraw(152, greenPipeline.Get());
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$post_index") == 30,
		"a different bound pixel shader misses the pattern and contributes zero");
	std::ostringstream postHash;
	postHash << "[Constants]\nglobal $post_index=0\n[ShaderOverrideReader]\nhash=" << std::hex << shaders.vs <<
		"\nvb31->elementoffset(color,0)=8\npost $post_index=ps\n[ShaderRegexIndex]\nshader_model=ps_5_0\nfilter_index=7\n";
	loadRules(postHash.str());
	regexDraw(153, pipeline.Get());
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$post_index") == 7,
		"the reloaded hash override keeps its pre layout and reads the updated index in post");
	std::filesystem::remove(path);
	Check(list->Close());
	List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *copyList = copy.list.Get();
	auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, readbackPitch);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
	copyList->ResourceBarrier(1, &barrier);
	D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	dst.PlacedFootprint.Footprint = {tex.Format, width, 1, 1, readbackPitch};
	D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	copyList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	copyList->ResourceBarrier(1, &barrier);
	Check(copyList->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *batch[]{native, DX12WrapperRuntimeUtils::UnwrapCommandList(initial.list.Get()),
		DX12WrapperRuntimeUtils::UnwrapCommandList(reset.list.Get()),
		DX12WrapperRuntimeUtils::UnwrapCommandList(afterReload.list.Get()), copyList};
	queue->ExecuteCommandLists(ARRAYSIZE(batch), batch);
	Drain(device, queue.Get());

	// Replay the old recording after reload. Recycle the lists on a different allocator
	// while the GPU is held; ownership must follow the original allocators' commands.
	ComPtr<ID3D12Fence> gate;
	ComPtr<ID3D12CommandAllocator> nextAllocator;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(wrapped->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&nextAllocator)));
	Check(queue->Wait(gate.Get(), 1));
	queue->ExecuteCommandLists(ARRAYSIZE(batch), batch);
	HRESULT recycled = S_OK;
	for (auto *recording : {list, initial.list.Get(), reset.list.Get()}) {
		recycled = recording->Reset(nextAllocator.Get(), nullptr);
		if (FAILED(recycled))
			break;
		recycled = recording->Close();
		if (FAILED(recycled))
			break;
	}
	Check(gate->Signal(1));
	Drain(device, queue.Get());
	Check(recycled);
	Check(readback->Map(0, nullptr, &mapped));
	std::array<UINT, width> actual{};
	memcpy(actual.data(), mapped, sizeof(actual));
	D3D12_RANGE written{};
	readback->Unmap(0, &written);
	const std::array<UINT, width> expected{green, red, red, red, red, blue, red, blue, red,
		0x800000ff, 0x8000ff00, 0x80ff0000, 0x80ff0000, 0x80ff00ff, 0x80ffff00,
		0x80ff00ff, 0x80ff00ff, 0x80ff00ff, blue, red, 0x80ff0000, 0x8000ff00,
		isStream ? 0u : 0x800000ffu, features.depthBounds ? 0u : 0x800000ffu, 0x800000ff, 0, 0x8000ff00,
		red, 0xff00ffff, 0xffff00ff, 0x800000ff, 0x80ffffff, 0x80ffff00,
		red, 0x80ffffff, 0, 0, 0, red, red,
		0x800000ff, red, 0x800000ff, 0x800000ff, red, 0x800000ff, 0x800000ff, 0x800000ff, red, 0x800000ff, red,
		green, blue, blue, blue, green, green, 0x800000ff, red, red, green, red,
		blue, blue, green, blue, blue, red, blue, red, red, red, red,
		green, 0x80ffff00, 0x8000ff00, 0x800000ff, 0x800000ff, blue, red, 0x80ffff00,
		green, 0xff00ffff, 0xffffff00, red,
		0, green, 0, red, 0, red, red, red, red, 0, 0, red, red, 0, red,
		blue, green, 0xff00ffff, 0xff00ffff, green, 0, green, red, blue, red, red, red, red, red,
		blue, blue, red, 0, red, 0, red, red, blue, green, green, blue, blue, red,
		red, red, blue, 0x80ff0000,
		green, green, red, green, red, red, 0, red, red, 0, 0,
		0, red, 0, 0, blue, 0, red, 0, red, green, blue, green, green, red};
	for (size_t i = 0; i < actual.size(); ++i)
		if (actual[i] != expected[i])
			fprintf(stderr, "layout pixel %zu: got %08x, expected %08x\n", i, actual[i], expected[i]);
	std::filesystem::remove(callerPixel);
	std::filesystem::remove(fixes);
	std::filesystem::remove(dir);
	Require(actual == expected, "game and explicit draws read their scoped layout, including reload and restoration");
}

#include "draw_override_gate.inc"
#include "texture_subresource_matching.inc"
#include "gpu_draw_arguments.inc"
#include "gpu_index_gate.inc"
#include "indexed_selector.inc"

void TestOrderedGraphicsSrv(ID3D12Device *device, bool dimensionMatch = false)
{
	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "graphics device wrapper");
	wrappedDevice.Attach(static_cast<ID3D12Device*>(pointer));
	D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, dimensionMatch ? 2u : 1u, 3, 0, 0};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {1, &range};
	table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrappedDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char vertex[] =
		"float4 main(uint id:SV_VertexID):SV_Position {"
		"uint corner=id%3; return float4(corner==1?3:-1, corner==2?3:-1,0.5,1);}";
	constexpr char pixel[] = "Texture2D<float4> color:register(t3); float4 main():SV_Target {return color.Load(int3(0,0,0));}";
	ComPtr<ID3DBlob> vs, ps;
	Check(D3DCompile(vertex, sizeof(vertex)-1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
	Check(D3DCompile(pixel, sizeof(pixel)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc(
		{}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &pso);
	pso.pRootSignature = root.Get();
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	pso.DepthStencilState.DepthEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrappedDevice->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline)));
	DX12PsoShaderInfo shaderInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()), &shaderInfo)
		&& shaderInfo.hasPS, "registered graphics pixel shader");
	const auto passLayout = DX12GetDirectDrawPassLayout(DX12WrapperRuntimeUtils::UnwrapPipelineState(pipeline.Get()));
	Require(passLayout.colorTargets == 1 && passLayout.pixelReflected && passLayout.pixelTextures == (UINT64{1} << 3),
		"shader-independent guards expose the color target count and exact pixel texture slots");
	const auto iniPath = std::filesystem::current_path() / (L"ordered-srv-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	auto texturePath = iniPath;
	texturePath.replace_extension(L"dds");
	auto callerPixelPath = iniPath;
	callerPixelPath.replace_extension(L"cso");
	{
		constexpr char source[] = "float4 main():SV_Target {return float4(0,1,0,1);}";
		ComPtr<ID3DBlob> callerPixel;
		Check(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0,
			&callerPixel, nullptr));
		std::ofstream shader(callerPixelPath, std::ios::binary);
		shader.write(static_cast<const char *>(callerPixel->GetBufferPointer()), callerPixel->GetBufferSize());
		Require(shader.good(), "write scoped pixel shader");
	}
	WriteSinglePixelDds(texturePath, 0xff008000);
	auto texA = iniPath; texA.replace_filename(L"cyclic-a-" + std::to_wstring(GetCurrentProcessId()) + L".dds");
	auto texB = iniPath; texB.replace_filename(L"cyclic-b-" + std::to_wstring(GetCurrentProcessId()) + L".dds");
	auto texC = iniPath; texC.replace_filename(L"cyclic-c-" + std::to_wstring(GetCurrentProcessId()) + L".dds");
	WriteSinglePixelDds(texA, 0xff118822u);
	WriteSinglePixelDds(texB, 0xff3344ccu);
	WriteSinglePixelDds(texC, 0xffdd7711u);
	{
		std::ofstream ini(iniPath);
		ini << "[Constants]\nglobal $cyclic_v = 0\n"
			"[Rendering]\ndraw_has_override_slots=ps-t3\n[ShaderOverrideOrderedSrv]\nhash=" << std::hex << shaderInfo.ps
			<< (dimensionMatch ? "\nchecktextureoverride=ps-t3\n" : "\nif draw_has_override\nchecktextureoverride=ps-t3\nendif\n")
			<< "[TextureOverrideOrderedSrv]\n"
			<< (dimensionMatch ? "match_type=Texture2D\nmatch_width=height * array * 1 / 0\nmatch_height=res_height / 4\nmatch_array=1\nmatch_mips=1\nmatch_format=R8G8B8A8_UNORM\n"
				: "hash=01234567\nmatch_width=>1000\n")
			<< "draw=3,15\nps-t3=ResourceTestGreen\n"
			"run=CommandListTestBoundDraw\nps-t3=null unless_null\nif ps-t3->format == -2\ndraw=3,21\nendif\nps-t3=ResourceTestLinear\n"
			"[CommandListTestBoundDraw]\ndraw=3,18\n[ResourceTestLinear]\ncolor_space=Linear\nfilename="
			<< texturePath.filename().string() << "\n"
			"[CommandListLimitedDraw]\nrun=CommandListLimitedDrawInner\nrun=CommandListLimitedDrawInner\n"
			"[CommandListLimitedDrawInner]\nrun=CustomShaderLimitedDraw\n"
			"[CustomShaderLimitedDraw]\nmax_executions_per_frame=1\ndraw=3,0\n"
			"[CommandListTestScopedBlend]\nrun=CustomShaderTestScopedBlend\nrun=CustomShaderTestScopedBlend\nrun=CustomShaderTestInheritedBlend\ndraw=3,12\n"
			"[CustomShaderTestScopedBlend]\nmax_executions_per_frame=1\nscope=caller\nblend=ADD BLEND_FACTOR INV_BLEND_FACTOR\n"
			"alpha=ADD ONE ZERO\nblend_factor[0]=0.5\nblend_factor[2]=0.5\ndraw=3,6\n"
			"[CustomShaderTestInheritedBlend]\nscope=caller\nblend=ADD BLEND_FACTOR INV_BLEND_FACTOR\n"
			"alpha=ADD ONE ZERO\ndraw=3,9\n"
			"[CustomShaderTestCaptureOutput]\nscope=caller\no0=ref ResourceCaptureColor\nod=ref ResourceCaptureDepth\n"
			"[ResourceTestGreen]\ncolor_space=sRGB\nfilename=" << texturePath.filename().string() <<
			"\n[CommandListTestPixelSrvMetadata]\n"
			"draw=3,0\n"
			"if ps_srv_format(3) == DXGI_FORMAT_R8G8B8A8_UNORM && ps_srv_width(3) == 1 && ps_srv_height(3) == 1 && ps_srv_mips(3) == 1 && ps_srv_format(4) == 0 && ps-t3->format == DXGI_FORMAT_R8G8B8A8_UNORM && ps-t4->format == -2\n"
			"ps-t3=ref ResourceTestGreen unless_null\n"
			"run=CommandListTestOptionalTexture\n"
			"if ps-t3->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB\ndraw=3,3\nendif\nendif\n"
			"[CommandListTestOptionalTexture]\nps-t3=ref ResourceTestMissing unless_null\n";
		if (dimensionMatch)
			ini << "[TextureOverrideWrongSize]\nmatch_width=>1\ndraw=3,60\n"
				"[TextureOverrideMalformed]\nmatch_width=1\nmatch_height=height * bogus\ndraw=3,60\n"
				"[TextureOverrideWrongType]\nmatch_width=1\nmatch_type=Texture3D\ndraw=3,60\n"
				"[TextureOverrideUnknownPredicate]\nmatch_width=1\nmatch_format=R32_FLOAT\ndraw=3,60\n"
				"[TextureOverrideWrongDraw]\nmatch_width=1\nmatch_vertex_count=99\ndraw=3,60\n"
				"[TextureOverrideMalformedDraw]\nmatch_width=1\nmatch_first_index=invalid\ndraw=3,60\n"
				"[TextureOverrideWrongUsage]\nmatch_width=1\nmatch_usage=dynamic\ndraw=3,60\n"
				"[TextureOverrideDanglingOperand]\nmatch_width=height *\ndraw=3,60\n";
		ini << "[CommandListTestCallerPixel]\nrun=CustomShaderTestCallerPixel\nrun=CustomShaderTestUnavailablePixel\n"
			"[CustomShaderTestCallerPixel]\nscope=caller\nps=" << callerPixelPath.filename().string() << "\ndraw=3,0\n"
			"[CustomShaderTestUnavailablePixel]\nscope=caller\nps=" << callerPixelPath.filename().string() << ".missing\ndraw=3,0\n"
			"[ResourceCyclicA]\ncolor_space=Linear\nfilename=" << texA.filename().string() << "\n"
			"[ResourceCyclicB]\ncolor_space=Linear\nfilename=" << texB.filename().string() << "\n"
			"[ResourceCyclicC]\ncolor_space=Linear\nfilename=" << texC.filename().string() << "\n"
			"[CustomShaderCyclicCaller]\nscope=caller\ndepth_enable=false\ndraw=3,$cyclic_v\n"
			"[CommandListTestCyclicRing]\n"
			"ps-t3 = ref ResourceCyclicA\n$cyclic_v = 0\nrun = CustomShaderCyclicCaller\n"
			"ps-t3 = ref ResourceCyclicB\n$cyclic_v = 3\nrun = CustomShaderCyclicCaller\n"
			"ps-t3 = ref ResourceCyclicC\n$cyclic_v = 6\nrun = CustomShaderCyclicCaller\n"
			"ps-t3 = ref ResourceCyclicA\n$cyclic_v = 9\nrun = CustomShaderCyclicCaller\n"
			"ps-t3 = ref ResourceCyclicB\n$cyclic_v = 12\nrun = CustomShaderCyclicCaller\n"
			"ps-t3 = ref ResourceCyclicC\n$cyclic_v = 15\nrun = CustomShaderCyclicCaller\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load ordered SRV tracking configuration");
	std::filesystem::remove(iniPath);
	DX12ModRefreshRuntimeStateAfterReload();

	D3D12_HEAP_PROPERTIES properties{};
	properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC texture{};
	texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texture.Width = 1;
	texture.Height = 1;
	texture.DepthOrArraySize = texture.MipLevels = 1;
	texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texture.SampleDesc.Count = 1;
	texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> red, target, redirected, depth, redirectedDepth;
	Check(wrappedDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&red)));
	auto *nativeRed = DX12WrapperRuntimeUtils::UnwrapResource(red.Get());
	if (!dimensionMatch)
		Require(DX12CacheTextureHash(nativeRed, 0x01234567, &texture, "audit"), "register the game texture match");
	texture.Width = 9;
	Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
	Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&redirected)));
	texture.Format = DXGI_FORMAT_D32_FLOAT;
	texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	for (auto **resource : {depth.GetAddressOf(), redirectedDepth.GetAddressOf()})
		Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &texture,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(resource)));
	D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3};
	ComPtr<ID3D12DescriptorHeap> rtv;
	Check(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtv)));
	const auto redRtv = rtv->GetCPUDescriptorHandleForHeapStart();
	const UINT rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const D3D12_CPU_DESCRIPTOR_HANDLE targetRtv{redRtv.ptr + rtvStride};
	const D3D12_CPU_DESCRIPTOR_HANDLE redirectedRtv{redRtv.ptr + 2 * rtvStride};
	device->CreateRenderTargetView(nativeRed, nullptr, redRtv);
	device->CreateRenderTargetView(target.Get(), nullptr, targetRtv);
	device->CreateRenderTargetView(redirected.Get(), nullptr, redirectedRtv);
	D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
	ComPtr<ID3D12DescriptorHeap> dsv;
	Check(device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&dsv)));
	const auto targetDsv = dsv->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE redirectedDsv{
		targetDsv.ptr + device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV)};
	device->CreateDepthStencilView(depth.Get(), nullptr, targetDsv);
	device->CreateDepthStencilView(redirectedDepth.Get(), nullptr, redirectedDsv);
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, range.NumDescriptors,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> visible;
	Check(wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&visible)));
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	wrappedDevice->CreateShaderResourceView(red.Get(), &srv, visible->GetCPUDescriptorHandleForHeapStart());
	if (dimensionMatch) {
		D3D12_CPU_DESCRIPTOR_HANDLE secondSrv = visible->GetCPUDescriptorHandleForHeapStart();
		secondSrv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		wrappedDevice->CreateShaderResourceView(nullptr, &srv, secondSrv);
	}

	List commands(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList*>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const float redColor[4]{1,0,0,1};
	const float blueColor[4]{0,0,1,1}, originalFactor[4]{0.25f,0.25f,0.25f,1.f};
	native->ClearRenderTargetView(redRtv, redColor, 0, nullptr);
	native->ClearRenderTargetView(targetRtv, blueColor, 0, nullptr);
	native->ClearRenderTargetView(redirectedRtv, blueColor, 0, nullptr);
	native->ClearDepthStencilView(targetDsv, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);
	native->ClearDepthStencilView(redirectedDsv, D3D12_CLEAR_FLAG_DEPTH, 1.f, 0, 0, nullptr);
	D3D12_RESOURCE_BARRIER barriers[2]{};
	barriers[0].Transition = {nativeRed, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
	native->ResourceBarrier(1, barriers);
	commands.list->SetPipelineState(pipeline.Get());
	commands.list->SetGraphicsRootSignature(root.Get());
	ID3D12DescriptorHeap *heaps[]{visible.Get()};
	commands.list->SetDescriptorHeaps(1, heaps);
	commands.list->SetGraphicsRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
	commands.list->OMSetBlendFactor(originalFactor);
	native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const D3D12_VIEWPORT viewport{0,0,5,1,0,1};
	const D3D12_RECT scissor{0,0,5,1};
	native->RSSetViewports(1,&viewport);
	native->RSSetScissorRects(1,&scissor);
	commands.list->OMSetRenderTargets(1, &targetRtv, TRUE, &targetDsv);
	const auto generation = gDX12CallerOutputGeneration.load(std::memory_order_acquire);
	const auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
	Require(generation && runtime && runtime->callerOutputs.RestorableViews(generation),
		"caller output declaration enables capture of the wrapped OM binding");
	Require(!runtime->callerOutputs.RestorableViews(generation + 1), "a reload must not use an old OM capture");
	// Reuse the game's CPU descriptor slots after OMSetRenderTargets has consumed them.
	device->CreateRenderTargetView(redirected.Get(), nullptr, targetRtv);
	device->CreateDepthStencilView(redirectedDepth.Get(), nullptr, targetDsv);
	{
		DX12OutputViews redirect;
		redirect.colorCount = 1;
		redirect.colors[0] = redirectedRtv;
		redirect.depth = redirectedDsv;
		const DX12CallerOutputScope output(native, runtime->callerOutputs, generation, redirect);
		Require(static_cast<bool>(output), "bind offscreen color and depth for the scoped draw");
		DX12ModIaReplacement pixelDraws;
		Require(RunNamedCommandList(device, native, L"CommandListTestCallerPixel", &pixelDraws, nullptr) &&
			pixelDraws.draws.size() == 2 && pixelDraws.draws[0].callerPipeline &&
			pixelDraws.draws[0].requiresCallerPipeline && !pixelDraws.draws[1].callerPipeline &&
			pixelDraws.draws[1].requiresCallerPipeline, "prepare a pixel variant and reject an unavailable stage");
		DX12IaReplacementExecutorCallbacks outputCallbacks{};
		outputCallbacks.drawInstanced = [](ID3D12GraphicsCommandList *list, UINT count, UINT instances, UINT start, UINT first) {
			list->DrawInstanced(count, instances, start, first);
		};
		const auto original = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 0, 0);
		DX12IaReplacementDrawExecutor(native, outputCallbacks).ExecuteReplacementDraws(pixelDraws, {}, &original);
		native->ClearDepthStencilView(redirectedDsv, D3D12_CLEAR_FLAG_DEPTH, 0.f, 0, 0, nullptr);
	}
	std::filesystem::remove(callerPixelPath);
	std::vector<DX12CurrentShaderResourceBinding> bindings;
	Require(DX12BindingTracker::GetCurrentShaderResourceBindingsByRegister(native, false,
		D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, &bindings) && bindings.size() == 1, "live pixel SRV binding");
	DX12ModIaReplacement replacement;
	const bool recorded = RunNamedCommandList(device, native, L"CommandListTestPixelSrvMetadata", &replacement, nullptr);
	const bool selected = recorded && replacement.draws.size() == 2 && !replacement.draws[0].orderedSrvPatches &&
		replacement.draws[1].orderedSrvPatches && replacement.draws[1].orderedSrvPatches->size() == 1 &&
		replacement.draws[1].orderedSrvPatches->front().resourceName == L"ResourceTestGreen";
	if (!selected) {
		const auto &descriptor = bindings.front().descriptor;
		fprintf(stderr, "SRV metadata tracked=%d size=%llux%u mips=%u format=%u; recorded=%d draws=%zu\n",
			descriptor.hasResourceDesc, descriptor.resourceDesc.Width, descriptor.resourceDesc.Height,
			descriptor.resourceDesc.MipLevels, descriptor.viewFormat, recorded, replacement.draws.size());
		for (const auto &draw : replacement.draws)
			fprintf(stderr, "Draw start=%u patches=%zu\n", draw.start,
				draw.orderedSrvPatches ? draw.orderedSrvPatches->size() : 0);
	}
	Require(selected, "metadata selects the replacement and absent optional bindings preserve it");
	auto firstIndexed = replacement.draws[0];
	auto secondIndexed = replacement.draws[1];
	firstIndexed.indexed = secondIndexed.indexed = true;
	DX12OrderedDrawBatch firstBatch, promotedBatch, reusedBatch;
	Require(DX12ModPrepareOrderedDrawBatch(native, replacement, firstIndexed, secondIndexed, firstBatch) &&
		firstBatch.tables[0].size() == 1 && firstBatch.tables[1].size() == 1 &&
		firstBatch.tables[0][0].ptr != firstBatch.tables[1][0].ptr,
		"prepare the distinct textures as two versions in one heap");
	DX12RuntimeState::IncrementPresentCount(0);
	Require(DX12ModPrepareOrderedDrawBatch(native, replacement, firstIndexed, secondIndexed, promotedBatch) &&
		DX12ModPrepareOrderedDrawBatch(native, replacement, firstIndexed, secondIndexed, reusedBatch) &&
		promotedBatch.heap == reusedBatch.heap &&
		promotedBatch.tables[0][0].ptr == reusedBatch.tables[0][0].ptr &&
		promotedBatch.tables[1][0].ptr == reusedBatch.tables[1][0].ptr,
		"an unchanged pair reuses both table versions without copying descriptors");
	DX12IaReplacementExecutorCallbacks callbacks{};
	callbacks.drawInstanced = [](ID3D12GraphicsCommandList *list, UINT count, UINT instances, UINT start, UINT first) {
		const D3D12_VIEWPORT viewport{static_cast<float>(start / 3),0,1,1,0,1};
		list->RSSetViewports(1, &viewport);
		list->DrawInstanced(count, instances, start, first);
	};
	const auto original = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 0, 0);
	DX12IaReplacementDrawExecutor(native, callbacks).ExecuteReplacementDraws(replacement, {}, &original, true);
	DX12ModIaReplacement limitedDraws;
	Require(RunNamedCommandList(device, native, L"CommandListLimitedDraw", &limitedDraws, nullptr) &&
		limitedDraws.draws.size() == 1, "nested draw-only lists preserve shader admission when compiling static plans");
	DX12ModIaReplacement blendPasses;
	Require(RunNamedCommandList(device, native, L"CommandListTestScopedBlend", &blendPasses, nullptr) &&
		blendPasses.draws.size() == 3 && blendPasses.draws[0].callerPipeline && blendPasses.draws[1].callerPipeline &&
		!blendPasses.draws[2].callerPipeline && blendPasses.draws[0].blendFactorMask == 5,
		"INI caller scopes attach blend state only to their own draws");
	DX12IaReplacementDrawExecutor(native, callbacks).ExecuteReplacementDraws(blendPasses, {}, &original);
	DX12ModFlushDrawSrvReplacement(native);
	// Use the normal draw preparation and replay, with the callback above
	// assigning a separate one-pixel viewport to each draw's start vertex.
	const D3D12_RECT orderedScissor{5,0,9,1};
	native->RSSetScissorRects(1, &orderedScissor);
	const auto game = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 24, 0);
	DX12ModIaReplacement ordered;
	bool dynamic = false;
	if (dimensionMatch) {
		const auto matchingDraws = [&](UINT height) {
			DX12SetTextureMatchResolution(8, height);
			DX12ModIaReplacement candidate{};
			bool runtimeDependent = false;
			DX12ModPrepareShaderOverrideReplacement(native, runtime->pipelineState, true,
				{}, game.Parameters(), {}, &candidate, runtimeDependent, false, device);
			return candidate.draws.size();
		};
		Require(matchingDraws(8) == 0 && matchingDraws(4) == 3 && matchingDraws(8) == 0,
			"a cached descriptor hit and miss follow resolution changes on the same command list");
		DX12SetTextureMatchResolution(8, 4);
	}
	const bool prepared = DX12ModPrepareShaderOverrideReplacement(native, runtime->pipelineState, true,
		{}, game.Parameters(), {}, &ordered, dynamic, false, device);
	if (!prepared || ordered.draws.size() != 3 || !ordered.originalDraw.orderedSrvPatches) {
		uint32_t actualHash = 0;
		DX12TryGetTextureHash(nativeRed, &actualHash);
		fprintf(stderr, "TextureOverride preparation: matched=%d draws=%zu original=%d texture=%08x\n",
			prepared, ordered.draws.size(), !!ordered.originalDraw.orderedSrvPatches, actualHash);
	}
	Require(prepared && ordered.draws.size() == 3 && ordered.originalDraw.orderedSrvPatches,
		"prepare three TextureOverride draws and the final game binding");
	Require(DX12IaReplacementExecutor::ApplyAndExecute(native, game, {}, &ordered, *runtime, callbacks),
		"record the ordered TextureOverride and game draws");
	std::filesystem::remove(texturePath);
	barriers[0].Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
	barriers[1].Transition = {redirected.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
	native->ResourceBarrier(2, barriers);
	auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 768);
	D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 9, 1, 1, 256};
	const D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	native->CopyTextureRegion(&dst, 0,0,0, &src, nullptr);
	dst.PlacedFootprint.Offset = 512;
	const D3D12_TEXTURE_COPY_LOCATION redirectedSrc{redirected.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	native->CopyTextureRegion(&dst, 0, 0, 0, &redirectedSrc, nullptr);
	Check(commands.list->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *batch[]{native};
	// The raw queue bypasses the wrapper's wait for asynchronously uploaded DDS views.
	DX12UploadChannelWaitOnQueue(queue.Get());
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());
	void *mapped = nullptr;
	D3D12_RANGE read{0, 532};
	Check(readback->Map(0, &read, &mapped));
	const auto *colors = static_cast<const uint32_t*>(mapped);
	const auto mixed = [](uint32_t value, int expectedRed, int expectedBlue) {
		return (value & 0xff00ff00u) == 0xff000000u &&
			std::abs(static_cast<int>(value & 0xffu) - expectedRed) <= 1 &&
			std::abs(static_cast<int>((value >> 16) & 0xffu) - expectedBlue) <= 1;
	};
	const bool orderedPixels = colors[5] == 0xff0000ffu && colors[6] == 0xff003700u &&
		colors[7] == 0u && colors[8] == 0xff008000u;
	if (!orderedPixels)
		fprintf(stderr, "TextureOverride ordered pixels: %08x %08x %08x %08x\n", colors[5], colors[6], colors[7], colors[8]);
	const bool correct = colors[0] == 0xff0000ffu && colors[1] == 0xff003700u &&
		mixed(colors[2], 128, 128) && mixed(colors[3], 64, 191) && colors[4] == 0xff0000ffu &&
		colors[512 / sizeof(uint32_t)] == 0xff00ff00u;
	if (!correct) {
		fprintf(stderr, "Ordered SRV and blend pixels: %08x %08x %08x %08x %08x\n",
			colors[0], colors[1], colors[2], colors[3], colors[4]);
		ComPtr<ID3D12InfoQueue> info;
		if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info)))) {
			for (UINT64 index = 0; index < info->GetNumStoredMessages(); ++index) {
				SIZE_T size = 0;
				Check(info->GetMessage(index, nullptr, &size));
				std::vector<BYTE> storage(size);
				auto *message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
				Check(info->GetMessage(index, message, &size));
				if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
					fprintf(stderr, "%s\n", message->pDescription);
			}
		}
	}
	D3D12_RANGE noWrite{};
	readback->Unmap(0, &noWrite);
	Require(orderedPixels, "top-level slot assignments select distinct textures for explicit draws and the original draw");
	Require(correct, "offscreen redirection restores caller color and depth after descriptor reuse");
	Check(commands.allocator->Reset());
	Check(commands.list->Reset(commands.allocator.Get(), nullptr));
	Require(!runtime->callerOutputs.RestorableViews(generation), "reset invalidates the prior output binding");
	Check(commands.list->Close());
	if (!dimensionMatch) {
		// Verify 3-way cyclic caller-scope SRV mirror reuse (A -> B -> C -> A -> B -> C)
		// followed by an unpatched game draw restoring the original game heap/table.
		Check(commands.allocator->Reset());
		Check(commands.list->Reset(commands.allocator.Get(), nullptr));
		device->CreateRenderTargetView(target.Get(), nullptr, targetRtv);
		device->CreateDepthStencilView(depth.Get(), nullptr, targetDsv);
		D3D12_RESOURCE_BARRIER cycBarriers[1]{};
		cycBarriers[0].Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
		native->ResourceBarrier(1, cycBarriers);
		native->ClearRenderTargetView(targetRtv, blueColor, 0, nullptr);
		commands.list->SetPipelineState(pipeline.Get());
		commands.list->SetGraphicsRootSignature(root.Get());
		commands.list->SetDescriptorHeaps(1, heaps);
		commands.list->SetGraphicsRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
		native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_RECT fullScissor{0, 0, 9, 1};
		native->RSSetScissorRects(1, &fullScissor);
		commands.list->OMSetRenderTargets(1, &targetRtv, TRUE, &targetDsv);

		DX12ModIaReplacement cyclicDraws;
		Require(RunNamedCommandList(device, native, L"CommandListTestCyclicRing", &cyclicDraws, nullptr) &&
			cyclicDraws.draws.size() == 6 &&
			cyclicDraws.draws[0].orderedSrvPatches && !cyclicDraws.draws[0].orderedSrvPatches->empty(),
			"record 6 cyclic caller-scope draws with per-draw SRV patches");
		DX12IaReplacementDrawExecutor(native, callbacks).ExecuteReplacementDraws(cyclicDraws, {}, &original, true);
		DX12ModFlushDrawSrvReplacement(native);
		const D3D12_VIEWPORT unpatchedVp{6.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
		native->RSSetViewports(1, &unpatchedVp);
		native->DrawInstanced(3, 1, 0, 0);

		cycBarriers[0].Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, cycBarriers);
		dst.PlacedFootprint.Offset = 0;
		native->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		Check(commands.list->Close());
		DX12UploadChannelWaitOnQueue(queue.Get());
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());

		void *cycMapped = nullptr;
		D3D12_RANGE cycRead{0, 64};
		Check(readback->Map(0, &cycRead, &cycMapped));
		const auto *cycColors = static_cast<const uint32_t *>(cycMapped);
		const bool cycOk =
			cycColors[0] == 0xff118822u &&
			cycColors[1] == 0xff3344ccu &&
			cycColors[2] == 0xffdd7711u &&
			cycColors[3] == 0xff118822u &&
			cycColors[4] == 0xff3344ccu &&
			cycColors[5] == 0xffdd7711u &&
			cycColors[6] == 0xff0000ffu &&
			cycColors[7] == 0xffff0000u;
		if (!cycOk) {
			fprintf(stderr, "Cyclic ring SRV reuse pixels: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				cycColors[0], cycColors[1], cycColors[2], cycColors[3],
				cycColors[4], cycColors[5], cycColors[6], cycColors[7]);
		}
		readback->Unmap(0, &noWrite);
		Require(cycOk, "3-way cyclic caller-scope SRV ring reuse preserves per-draw textures and unpatched restore");
	}
	std::filesystem::remove(texA);
	std::filesystem::remove(texB);
	std::filesystem::remove(texC);
	if (dimensionMatch)
		TestTextureSubresourceMatching(device, wrappedDevice.Get(), pipeline.Get(), root.Get(), shaderInfo.ps);
	else
		TestDrawOverrideGate(wrappedDevice.Get(), pipeline.Get(), root.Get(), visible.Get(), shaderInfo.ps);
}

void TestSkinProbeAndReflection(ID3D12Device *device)
{
	// Part A: Static DXIL (PSV0 v1) + DXBC (RDEF) shader resource reflection.
	{
		// Build a synthetic DXBC container carrying PSV0 v1 (esize=24, matching SM6 DXIL).
		std::vector<uint8_t> psvChunk;
		auto appendU32 = [&](std::vector<uint8_t> &buf, uint32_t v) {
			const uint8_t *p = reinterpret_cast<const uint8_t *>(&v);
			buf.insert(buf.end(), p, p + 4);
		};
		appendU32(psvChunk, 48u); // sizeof(PSVRuntimeInfo3)
		psvChunk.resize(psvChunk.size() + 48u, 0);
		appendU32(psvChunk, 5u);  // resourceCount
		appendU32(psvChunk, 24u); // sizeof(PSVResourceBindInfo1)
		auto appendRes = [&](uint32_t resType, uint32_t space, uint32_t lo, uint32_t hi, uint32_t kind) {
			appendU32(psvChunk, resType);
			appendU32(psvChunk, space);
			appendU32(psvChunk, lo);
			appendU32(psvChunk, hi);
			appendU32(psvChunk, kind);
			appendU32(psvChunk, 0u);
		};
		appendRes(2, 0, 0, 0, 13); // b0 CBuffer
		appendRes(3, 0, 0, 0, 7);  // t0 Texture2DArray
		appendRes(5, 0, 1, 1, 12); // t1 StructuredBuffer
		appendRes(3, 0, 2, 2, 2);  // t2 Texture2D
		appendRes(3, 0, 3, 3, 2);  // t3 Texture2D

		std::vector<uint8_t> dxbc(36, 0);
		memcpy(dxbc.data(), "DXBC", 4);
		const uint32_t oneChunk = 1u;
		const uint32_t chunkOff = 36u;
		memcpy(dxbc.data() + 28, &oneChunk, 4);
		memcpy(dxbc.data() + 32, &chunkOff, 4);
		const uint32_t psvFourCC = dx12_shader_parse::MakeFourCC('P', 'S', 'V', '0');
		appendU32(dxbc, psvFourCC);
		appendU32(dxbc, static_cast<uint32_t>(psvChunk.size()));
		dxbc.insert(dxbc.end(), psvChunk.begin(), psvChunk.end());

		dx12_shader_reflection::ShaderResourceLayout psvLayout{};
		Require(dx12_shader_reflection::ParseShaderResourceLayout(dxbc.data(), dxbc.size(), &psvLayout),
			"PSV0 v1 container reflection parses cleanly");
		Require(psvLayout.source == "psv0", "PSV0 v1 reports psv0 source");
		Require(psvLayout.HasSrvTexture2d(2) && psvLayout.HasSrvTexture2d(3) &&
			!psvLayout.HasSrvTexture2d(0) && !psvLayout.HasSrvTexture2d(1),
			"PSV0 v1 distinguishes Texture2D slots t2/t3 from Texture2DArray t0 and StructuredBuffer t1");
		Require(psvLayout.HasSrvTexture(0) && psvLayout.HasSrvBuffer(1) && psvLayout.cbvMask == 1ull,
			"PSV0 v1 populates texture, buffer and CBV bitmasks");

		// Bounds safety against malformed blobs (overflowing chunk offset and resource count).
		std::vector<uint8_t> malformed(40, 0);
		memcpy(malformed.data(), "DXBC", 4);
		const uint32_t badCount = 0xFFFFFFFFu;
		memcpy(malformed.data() + 28, &badCount, 4);
		dx12_shader_reflection::ShaderResourceLayout emptyLayout{};
		Require(!dx12_shader_reflection::ParseShaderResourceLayout(malformed.data(), malformed.size(), &emptyLayout),
			"malformed DXBC container is rejected without OOB access");
	}

	// Part B: End-to-end DX12SkinProbe lineage + reflection under descriptor_native_palette_views=1.
	using namespace DX12StageGates;
	Bunny::IniDocument ordinary, sparse;
	Require(ordinary.Parse(L"") && sparse.Parse(L"[DX12Gates]\ndescriptor_native_palette_views=1\n"),
		"parse stage gate configs for skin probe audit");
	Configure(sparse, false);

	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap device for skin probe audit");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));

	const char csSrc[] =
		"cbuffer SkinParams : register(b0) { uint vertexCount; };\n"
		"StructuredBuffer<uint> PosIn : register(t0);\n"
		"StructuredBuffer<uint> BlendIn : register(t1);\n"
		"StructuredBuffer<float4> PaletteIn : register(t2);\n"
		"RWStructuredBuffer<uint> SkinnedOut : register(u0);\n"
		"[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
		"  if (id.x < vertexCount) SkinnedOut[id.x] = PosIn[id.x] ^ BlendIn[id.x] ^ asuint(PaletteIn[0].x);\n"
		"}\n";
	const char vsSrc[] =
		"float4 main(float3 pos : POSITION) : SV_Position { return float4(pos, 1.0); }\n";
	const char psMainSrc[] =
		"cbuffer PsParams : register(b0) { float4 tint; };\n"
		"StructuredBuffer<float4> LightBuf : register(t1);\n"
		"Texture2D OutlineTex : register(t2);\n"
		"Texture2D DiffuseTex : register(t3);\n"
		"SamplerState Samp : register(s0);\n"
		"float4 main(float4 p : SV_Position) : SV_Target {\n"
		"  return DiffuseTex.Sample(Samp, p.xy) * OutlineTex.Sample(Samp, p.xy) * LightBuf[0] * tint;\n"
		"}\n";
	const char psOutlineSrc[] =
		"Texture2D OutlineTex : register(t2);\n"
		"SamplerState Samp : register(s0);\n"
		"float4 main(float4 p : SV_Position) : SV_Target { return OutlineTex.Sample(Samp, p.xy); }\n";

	ComPtr<ID3DBlob> csBlob, vsBlob, psMainBlob, psOutlineBlob, errBlob;
	Check(D3DCompile(csSrc, sizeof(csSrc) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob));
	Check(D3DCompile(vsSrc, sizeof(vsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob));
	Check(D3DCompile(psMainSrc, sizeof(psMainSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psMainBlob, &errBlob));
	Check(D3DCompile(psOutlineSrc, sizeof(psOutlineSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psOutlineBlob, &errBlob));

	// Compute root signature: param 0 = root CBV b0, param 1 = descriptor table (t0..t2 SRV, u0 UAV).
	const D3D12_DESCRIPTOR_RANGE csRanges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}
	};
	D3D12_ROOT_PARAMETER csParams[2]{};
	csParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	csParams[0].Descriptor = {0, 0};
	csParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	csParams[1].DescriptorTable = {2, csRanges};
	const D3D12_ROOT_SIGNATURE_DESC csRsDesc{2, csParams};
	ComPtr<ID3DBlob> csRsBlob;
	Check(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &csRsBlob, &errBlob));
	ComPtr<ID3D12RootSignature> csRootSig;
	Check(wrapped->CreateRootSignature(0, csRsBlob->GetBufferPointer(), csRsBlob->GetBufferSize(), IID_PPV_ARGS(&csRootSig)));

	D3D12_COMPUTE_PIPELINE_STATE_DESC csPsoDesc{};
	csPsoDesc.pRootSignature = csRootSig.Get();
	csPsoDesc.CS = {csBlob->GetBufferPointer(), csBlob->GetBufferSize()};
	ComPtr<ID3D12PipelineState> csPso;
	Check(wrapped->CreateComputePipelineState(&csPsoDesc, IID_PPV_ARGS(&csPso)));

	// Graphics root signature matching psMain & psOutline.
	const D3D12_DESCRIPTOR_RANGE gfxRanges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}
	};
	D3D12_ROOT_PARAMETER gfxParams[2]{};
	gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	gfxParams[0].Descriptor = {0, 0};
	gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	gfxParams[1].DescriptorTable = {1, gfxRanges};
	D3D12_STATIC_SAMPLER_DESC staticSamp{};
	staticSamp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	staticSamp.AddressU = staticSamp.AddressV = staticSamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	staticSamp.ShaderRegister = 0;
	staticSamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	const D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{
		2, gfxParams, 1, &staticSamp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
	ComPtr<ID3DBlob> gfxRsBlob;
	Check(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxRsBlob, &errBlob));
	ComPtr<ID3D12RootSignature> gfxRootSig;
	Check(wrapped->CreateRootSignature(0, gfxRsBlob->GetBufferPointer(), gfxRsBlob->GetBufferSize(), IID_PPV_ARGS(&gfxRootSig)));

	const D3D12_INPUT_ELEMENT_DESC inputElems[]{
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPsoDesc{};
	gfxPsoDesc.pRootSignature = gfxRootSig.Get();
	gfxPsoDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
	gfxPsoDesc.PS = {psMainBlob->GetBufferPointer(), psMainBlob->GetBufferSize()};
	gfxPsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gfxPsoDesc.SampleMask = UINT_MAX;
	gfxPsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gfxPsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gfxPsoDesc.InputLayout = {inputElems, 1};
	gfxPsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gfxPsoDesc.NumRenderTargets = 1;
	gfxPsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gfxPsoDesc.SampleDesc.Count = 1;
	ComPtr<ID3D12PipelineState> psMainPso, psOutlinePso;
	Check(wrapped->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&psMainPso)));
	gfxPsoDesc.PS = {psOutlineBlob->GetBufferPointer(), psOutlineBlob->GetBufferSize()};
	Check(wrapped->CreateGraphicsPipelineState(&gfxPsoDesc, IID_PPV_ARGS(&psOutlinePso)));

	// Confirm PSO registration cached static reflection for CS and both PS shaders.
	const uint64_t psMainHash = DX12ModHashShaderBytecode(psMainBlob->GetBufferPointer(), psMainBlob->GetBufferSize());
	const uint64_t psOutlineHash = DX12ModHashShaderBytecode(psOutlineBlob->GetBufferPointer(), psOutlineBlob->GetBufferSize());
	const uint64_t csHash = DX12ModHashShaderBytecode(csBlob->GetBufferPointer(), csBlob->GetBufferSize());
	const auto psMainLayout = DX12GetShaderResourceLayout(psMainHash);
	const auto psOutlineLayout = DX12GetShaderResourceLayout(psOutlineHash);
	const auto csLayout = DX12GetShaderResourceLayout(csHash);
	Require(psMainLayout && psMainLayout->HasSrvTexture2d(2) && psMainLayout->HasSrvTexture2d(3) &&
		psMainLayout->HasSrvBuffer(1) && !psMainLayout->HasSrvTexture2d(0),
		"PSO creation caches main PS static SRV layout");
	Require(psOutlineLayout && psOutlineLayout->HasSrvTexture2d(2) && !psOutlineLayout->HasSrvTexture2d(3),
		"PSO creation caches outline PS static SRV layout (distinguishing t2-only outline from t2+t3 main)");
	Require(csLayout && csLayout->srvBufferMask == 0x7ull && csLayout->uavBufferMask == 0x1ull &&
		csLayout->cbvMask == 0x1ull, "PSO creation caches CS static buffer layout");

	// Create test buffers (64 vertices: pos=40B, blend=32B 4-bone, paletteA/B=32*64B, skinnedOut=40B UAV).
	auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS flags,
		D3D12_RESOURCE_STATES initial) -> ComPtr<ID3D12Resource> {
		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = heapType;
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = bytes;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Flags = flags;
		ComPtr<ID3D12Resource> res;
		Check(wrapped->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initial, nullptr, IID_PPV_ARGS(&res)));
		return res;
	};

	const auto posBuf = makeBuf(64 * 40, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto blendBuf = makeBuf(64 * 32, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto palBufA = makeBuf(32 * 64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto palBufB = makeBuf(32 * 64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto skinnedOutBuf = makeBuf(64 * 40, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const auto staticVbBuf = makeBuf(64 * 40, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto texcoordBuf = makeBuf(64 * 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto cbvBuf = makeBuf(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto ibBuf = makeBuf(24, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);

	// Populate upload IB, Blend, and Texcoord bytes so both IA view hashes and the DX11 hash bridge
	// produce deterministic bit-for-bit 3DMigoto CRC32C hashes.
	const uint16_t indices[12]{0, 1, 2, 2, 3, 0, 4, 5, 6, 6, 7, 4};
	constexpr UINT kSharedQuadPoolBytes = 196608;
	const auto sharedQuadIbBuf = makeBuf(kSharedQuadPoolBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	std::vector<uint8_t> blendBytes(64 * 32);
	std::vector<uint8_t> texcoordBytes(64 * 16);
	for (size_t i = 0; i < blendBytes.size(); ++i)
		blendBytes[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFF);
	for (size_t i = 0; i < texcoordBytes.size(); ++i)
		texcoordBytes[i] = static_cast<uint8_t>((i * 29 + 3) & 0xFF);
	{
		void *mapped = nullptr;
		Check(ibBuf->Map(0, nullptr, &mapped));
		memcpy(mapped, indices, sizeof(indices));
		ibBuf->Unmap(0, nullptr);

		Check(sharedQuadIbBuf->Map(0, nullptr, &mapped));
		auto *q = static_cast<uint16_t *>(mapped);
		for (UINT qi = 0; qi < kSharedQuadPoolBytes / 12; ++qi) {
			const uint16_t baseV = static_cast<uint16_t>(qi * 4);
			q[qi * 6 + 0] = baseV + 0;
			q[qi * 6 + 1] = baseV + 1;
			q[qi * 6 + 2] = baseV + 2;
			q[qi * 6 + 3] = baseV + 2;
			q[qi * 6 + 4] = baseV + 1;
			q[qi * 6 + 5] = baseV + 3;
		}
		sharedQuadIbBuf->Unmap(0, nullptr);

		Check(blendBuf->Map(0, nullptr, &mapped));
		memcpy(mapped, blendBytes.data(), blendBytes.size());
		blendBuf->Unmap(0, nullptr);

		Check(texcoordBuf->Map(0, nullptr, &mapped));
		memcpy(mapped, texcoordBytes.data(), texcoordBytes.size());
		texcoordBuf->Unmap(0, nullptr);
	}

	// Create a wrapped Direct queue and a DEFAULT-heap 4x4 RGBA8 texture uploaded + transitioned to
	// PIXEL_SHADER_RESOURCE, staged in a CPU descriptor heap and copied into the shader-visible heap
	// (testing NativePaletteViews provenance + Subresource-0 barrier tracking + one-shot readback).
	D3D12_COMMAND_QUEUE_DESC qDesc{};
	qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ComPtr<ID3D12CommandQueue> queue;
	Check(wrapped->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue)));

	D3D12_HEAP_PROPERTIES defaultHp{};
	defaultHp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC texDesc{};
	texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	texDesc.Width = 4;
	texDesc.Height = 4;
	texDesc.DepthOrArraySize = 1;
	texDesc.MipLevels = 1;
	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texDesc.SampleDesc.Count = 1;
	texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	ComPtr<ID3D12Resource> diffuseTex;
	Check(wrapped->CreateCommittedResource(
		&defaultHp, D3D12_HEAP_FLAG_NONE, &texDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&diffuseTex)));

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT texUploadFp{};
	UINT texUploadRows = 0;
	UINT64 texUploadRowBytes = 0, texUploadTotal = 0;
	wrapped->GetCopyableFootprints(&texDesc, 0, 1, 0, &texUploadFp, &texUploadRows, &texUploadRowBytes, &texUploadTotal);
	const auto texUploadBuf = makeBuf(texUploadTotal, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
	uint8_t texPixels[4 * 16]{};
	for (size_t i = 0; i < sizeof(texPixels); ++i)
		texPixels[i] = static_cast<uint8_t>((i * 17 + 0x5A) & 0xFF);
	{
		void *mapped = nullptr;
		Check(texUploadBuf->Map(0, nullptr, &mapped));
		auto *dst = static_cast<uint8_t *>(mapped) + texUploadFp.Offset;
		for (UINT r = 0; r < 4; ++r)
			memcpy(dst + r * texUploadFp.Footprint.RowPitch, texPixels + r * 16, 16);
		texUploadBuf->Unmap(0, nullptr);

		List uploadList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
		srcLoc.pResource = texUploadBuf.Get();
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		srcLoc.PlacedFootprint = texUploadFp;
		dstLoc.pResource = diffuseTex.Get();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = 0;
		uploadList.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		D3D12_RESOURCE_BARRIER texBarrier{};
		texBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		texBarrier.Transition.pResource = diffuseTex.Get();
		texBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		texBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		texBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		D3D12_RESOURCE_BARRIER batch[2]{};
		batch[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		batch[0].UAV.pResource = skinnedOutBuf.Get();
		batch[1] = texBarrier;
		uploadList.list->ResourceBarrier(2, batch);
		Check(uploadList.list->Close());
		ID3D12CommandList *uploadBatch[]{uploadList.list.Get()};
		queue->ExecuteCommandLists(1, uploadBatch);
		Drain(wrapped.Get(), queue.Get());
		auto *nativeTex = DX12WrapperRuntimeUtils::UnwrapResource(diffuseTex.Get());
		D3D12_RESOURCE_STATES state{};
		Require(DX12GetTextureSubresource0State(nativeTex, &state) && state == texBarrier.Transition.StateAfter,
			"track the texture transition after a wrapped UAV barrier");
	}

	auto targetDesc = texDesc;
	targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> target;
	Check(wrapped->CreateCommittedResource(&defaultHp, D3D12_HEAP_FLAG_NONE, &targetDesc,
		D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
	const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	Check(wrapped->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)));
	const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	wrapped->CreateRenderTargetView(target.Get(), nullptr, rtv);

	constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC stagingHeapDesc{heapType, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	ComPtr<ID3D12DescriptorHeap> stagingHeap;
	Check(wrapped->CreateDescriptorHeap(&stagingHeapDesc, IID_PPV_ARGS(&stagingHeap)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{heapType, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> descHeap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&descHeap)));
	const UINT inc = wrapped->GetDescriptorHandleIncrementSize(heapType);
	auto stagingSlot = [&](UINT i) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return {stagingHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * inc};
	};
	auto cpuSlot = [&](UINT i) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return {descHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * inc};
	};
	auto gpuSlot = [&](UINT i) -> D3D12_GPU_DESCRIPTOR_HANDLE {
		return {descHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * inc};
	};

	// Stage ps-t2 and ps-t3 Texture2D SRVs in the CPU staging heap and copy to shader-visible slots 8..11.
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv1{};
		bufSrv1.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		bufSrv1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		bufSrv1.Buffer = {0, 16, 16};
		wrapped->CreateShaderResourceView(texcoordBuf.Get(), &bufSrv1, stagingSlot(1));

		D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
		texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		texSrv.Texture2D.MipLevels = 1;
		wrapped->CreateShaderResourceView(diffuseTex.Get(), &texSrv, stagingSlot(2));
		wrapped->CreateShaderResourceView(diffuseTex.Get(), &texSrv, stagingSlot(3));
		wrapped->CopyDescriptorsSimple(3, cpuSlot(9), stagingSlot(1), heapType);
	}

	auto writeTable = [&](UINT base, ID3D12Resource *palRes) {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer = {0, 64, 40};
		wrapped->CreateShaderResourceView(posBuf.Get(), &srv, cpuSlot(base + 0));
		srv.Buffer = {0, 64, 32};
		wrapped->CreateShaderResourceView(blendBuf.Get(), &srv, cpuSlot(base + 1));
		srv.Buffer = {0, 32, 64};
		wrapped->CreateShaderResourceView(palRes, &srv, cpuSlot(base + 2));
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Buffer = {0, 64, 40};
		wrapped->CreateUnorderedAccessView(skinnedOutBuf.Get(), nullptr, &uav, cpuSlot(base + 3));
	};
	writeTable(0, palBufA.Get()); // Frame 0 table
	writeTable(4, palBufB.Get()); // Frame 1 table (rotating palette)

	DX12DescriptorSummary textureSlot{};
	wrapped->CopyDescriptorsSimple(1, cpuSlot(12), stagingSlot(2), heapType);
	Require(DX12FindNativeTexture2DSrv(cpuSlot(12).ptr, &textureSlot), "copied texture available before overwrite");
	D3D12_UNORDERED_ACCESS_VIEW_DESC bufferUav{};
	bufferUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	bufferUav.Buffer = {0, 64, 40};
	wrapped->CreateUnorderedAccessView(skinnedOutBuf.Get(), nullptr, &bufferUav, cpuSlot(12));
	Require(!DX12FindNativeTexture2DSrv(cpuSlot(12).ptr, &textureSlot), "buffer UAV invalidates prior texture");
	wrapped->CopyDescriptorsSimple(1, cpuSlot(12), stagingSlot(2), heapType);
	wrapped->CopyDescriptorsSimple(1, cpuSlot(12), stagingSlot(1), heapType);
	Require(!DX12FindNativeTexture2DSrv(cpuSlot(12).ptr, &textureSlot), "buffer copy invalidates prior texture");

	Require(DX12SkinProbe::Arm(0).find("\"error\"") != std::string::npos && DX12SkinProbe::Arm(9).find("\"error\"") != std::string::npos,
		"reject capture duration outside 1..8");
	// Arm 2-frame skin probe.
	const std::string armResp = DX12SkinProbe::Arm(2);
	Require(DX12Mcp::SkinProbeActive.load(std::memory_order_acquire) &&
		armResp.find("\"state\":\"armed\"") != std::string::npos,
		"SKIN_PROBE_ARM activates probe");

	for (unsigned frame = 0; frame < 2; ++frame) {
		List rec(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		ID3D12DescriptorHeap *heaps[]{descHeap.Get()};
		rec.list->SetDescriptorHeaps(1, heaps);
		rec.list->SetComputeRootSignature(csRootSig.Get());
		rec.list->SetPipelineState(csPso.Get());
		rec.list->SetComputeRootConstantBufferView(0, cbvBuf->GetGPUVirtualAddress());
		rec.list->SetComputeRootDescriptorTable(1, gpuSlot(frame * 4));
		rec.list->Dispatch(1, 1, 1);

		D3D12_RESOURCE_BARRIER toVertex{};
		toVertex.Transition = {skinnedOutBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
		rec.list->ResourceBarrier(1, &toVertex);
		rec.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		rec.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		const D3D12_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
		const D3D12_RECT scissor{0, 0, 4, 4};
		rec.list->RSSetViewports(1, &viewport);
		rec.list->RSSetScissorRects(1, &scissor);
		rec.list->SetGraphicsRootSignature(gfxRootSig.Get());
		rec.list->SetGraphicsRootConstantBufferView(0, cbvBuf->GetGPUVirtualAddress());
		rec.list->SetGraphicsRootDescriptorTable(1, gpuSlot(8));
		D3D12_INDEX_BUFFER_VIEW ibv{ibBuf->GetGPUVirtualAddress(), 24, DXGI_FORMAT_R16_UINT};
		D3D12_VERTEX_BUFFER_VIEW vbsSkinned[2]{
			{skinnedOutBuf->GetGPUVirtualAddress(), 64 * 40, 40},
			{texcoordBuf->GetGPUVirtualAddress(), 64 * 16, 16}
		};
		rec.list->IASetIndexBuffer(&ibv);
		rec.list->IASetVertexBuffers(0, 2, vbsSkinned);
		rec.list->SetPipelineState(psMainPso.Get());
		rec.list->DrawIndexedInstanced(6, 1, 0, 0, 0);
		rec.list->SetPipelineState(psOutlinePso.Get());
		rec.list->DrawIndexedInstanced(6, 1, 6, 0, 0);

		// Post-process 6-index quad draw using a 192 KB shared dynamic quad IB while VB0
		// still holds the previous skinned character's SkinnedOut buffer (stale IA binding),
		// plus a 12-index UI/sprite multi-quad batch on the same shared IB with a static VB0.
		// SkinProbe must NOT link either draw to preskin_id 0.
		D3D12_INDEX_BUFFER_VIEW sharedQuadIbv{sharedQuadIbBuf->GetGPUVirtualAddress(), kSharedQuadPoolBytes, DXGI_FORMAT_R16_UINT};
		rec.list->IASetIndexBuffer(&sharedQuadIbv);
		rec.list->SetPipelineState(psMainPso.Get());
		rec.list->DrawIndexedInstanced(6, 1, 0, 0, 0);

		D3D12_VERTEX_BUFFER_VIEW vbStatic{staticVbBuf->GetGPUVirtualAddress(), 64 * 40, 40};
		rec.list->IASetVertexBuffers(0, 1, &vbStatic);
		rec.list->DrawIndexedInstanced(12, 1, 0, 0, 0);

		// Unrelated static draw using non-skinned VB0.
		rec.list->IASetIndexBuffer(&ibv);
		rec.list->SetPipelineState(psMainPso.Get());
		rec.list->DrawIndexedInstanced(3, 1, 0, 0, 0);
		std::swap(toVertex.Transition.StateBefore, toVertex.Transition.StateAfter);
		rec.list->ResourceBarrier(1, &toVertex);
		Check(rec.list->Close());

		DX12SkinProbe::TickPresent();
	}

	Require(!DX12Mcp::SkinProbeActive.load(std::memory_order_acquire),
		"skin probe automatically disarms after requested frames");
	const std::string statusJson = DX12SkinProbe::Status();
	Require(statusJson.find("\"state\":\"ready\"") != std::string::npos &&
		statusJson.find("\"preskin_count\":1") != std::string::npos &&
		statusJson.find("\"draw_count\":5") != std::string::npos &&
		statusJson.find("\"linked_draw_count\":2") != std::string::npos &&
		statusJson.find("\"native_palette_views\":true") != std::string::npos,
		"skin probe status reports 1 merged preskin, 5 deduplicated draws, 2 linked draws (shared 192KB quad stays unlinked even with multi-quad batch)");

	const std::string preskinsJson = DX12SkinProbe::Results(0, "preskins", 0);
	DX12DescriptorSummary posSummary{}, blendSummary{};
	Require(DX12FindNativePaletteView(cpuSlot(0).ptr, &posSummary) &&
		DX12FindNativePaletteView(cpuSlot(1).ptr, &blendSummary),
		"read native palette summaries for hash comparison");
	char posHashHex[16], blendHashHex[16];
	sprintf_s(posHashHex, "%08x", DX12HashDescriptorBufferView(&posSummary, posBuf->GetGPUVirtualAddress(), 64 * 40));
	sprintf_s(blendHashHex, "%08x", DX12HashDescriptorBufferView(&blendSummary, blendBuf->GetGPUVirtualAddress(), 64 * 32));

	auto calcExpectedDx11BufHash = [](const void *bytes, UINT byteWidth, UINT bindFlags) -> std::string {
		const uint32_t dataCrc = bytes ? crc32c_append(0, static_cast<const uint8_t *>(bytes), byteWidth) : 0;
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = byteWidth;
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = bindFlags;
		const uint32_t h = crc32c_append(dataCrc, reinterpret_cast<const uint8_t *>(&bd), sizeof(bd));
		char hex[16];
		sprintf_s(hex, "%08x", h);
		return hex;
	};
	const std::string expectedVlrHex = calcExpectedDx11BufHash(
		nullptr, 64 * 40, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_STREAM_OUTPUT);
	const std::string expectedBlendFullHex = calcExpectedDx11BufHash(
		blendBytes.data(), 64 * 32, D3D11_BIND_VERTEX_BUFFER);
	const std::string expectedBlendReachHex = calcExpectedDx11BufHash(
		blendBytes.data(), 8 * 32, D3D11_BIND_VERTEX_BUFFER);
	const std::string expectedIbHex = calcExpectedDx11BufHash(
		indices, sizeof(indices), D3D11_BIND_INDEX_BUFFER);
	const std::string expectedVb1FullHex = calcExpectedDx11BufHash(
		texcoordBytes.data(), 64 * 16, D3D11_BIND_VERTEX_BUFFER);
	const std::string expectedVb1ReachHex = calcExpectedDx11BufHash(
		texcoordBytes.data(), 8 * 16, D3D11_BIND_VERTEX_BUFFER);
	uint32_t expectedTexHash = 0;
	Require(DX12TextureHashUtils::Texture2DTopMipHashFromRows(texDesc, texPixels, 16, 16, 4, &expectedTexHash) &&
		expectedTexHash != 0, "compute expected DX11 Texture2D hash");
	char expectedTexHex[16];
	sprintf_s(expectedTexHex, "%08x", expectedTexHash);

	Require(preskinsJson.find("\"position_slot\":0") != std::string::npos &&
		preskinsJson.find("\"blend_slot\":1") != std::string::npos &&
		preskinsJson.find("\"blend_stride\":32") != std::string::npos &&
		preskinsJson.find("\"palette_slot\":2") != std::string::npos &&
		preskinsJson.find("\"recommended_shader\":\"generic_lbs_skin_dx12.cso\"") != std::string::npos &&
		preskinsJson.find("\"dynamic\":true") != std::string::npos &&
		preskinsJson.find("\"cbvs\":[{\"slot\":0") != std::string::npos &&
		preskinsJson.find(posHashHex) != std::string::npos &&
		preskinsJson.find(blendHashHex) != std::string::npos &&
		preskinsJson.find(expectedVlrHex) != std::string::npos &&
		preskinsJson.find(expectedBlendFullHex) != std::string::npos &&
		preskinsJson.find(expectedBlendReachHex) != std::string::npos,
		"skin probe infers t0/t1/t2 roles, 4-bone shader, dynamic palette, root CBV, and exact DX11 VLR/Blend hashes");

	const std::string drawsJson = DX12SkinProbe::Results(0, "draws", 0);
	Require(drawsJson.find("\"preskin_id\":0") != std::string::npos &&
		drawsJson.find("\"preskin_id\":null") != std::string::npos &&
		drawsJson.find("\"first\":0,\"count\":6") != std::string::npos &&
		drawsJson.find("\"first\":6,\"count\":6") != std::string::npos &&
		drawsJson.find("\"first\":0,\"count\":3") != std::string::npos &&
		drawsJson.find(expectedIbHex) != std::string::npos &&
		drawsJson.find(expectedVb1FullHex) != std::string::npos &&
		drawsJson.find(expectedVb1ReachHex) != std::string::npos &&
		drawsJson.find("\"slot\":3") != std::string::npos &&
		drawsJson.find(expectedTexHex) != std::string::npos,
		"skin probe links skinned draws and populates exact DX11 IB, VB1, and PS Texture2D hashes");

	const std::string shadersJson = DX12SkinProbe::Results(0, "shaders", 0);
	Require(shadersJson.find("\"srv_texture2d_slots\":[2,3]") != std::string::npos &&
		shadersJson.find("\"srv_texture2d_slots\":[2]") != std::string::npos &&
		shadersJson.find("\"srv_buffer_slots\":[0,1,2]") != std::string::npos,
		"skin probe exports Phase 2 static shader resource layouts for PS and CS");

	Require(DX12SkinProbe::Results(0, "draws", 5).find("\"items\":[]") != std::string::npos &&
		DX12SkinProbe::Results(UINT64_MAX, "draws", 0).find("\"error\"") != std::string::npos,
		"skin probe pagination and stale ID rejection");

	// Stall a real queue through the probe timeout. Clearing results must not release GPU-owned objects.
	ComPtr<ID3D12Fence> gate;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	const auto previous = DX12ResourceDumpGpuCopy::RetiredCopyCount.load();
	DX12SkinProbe::Arm(1);
	auto context = std::make_unique<DX12SimulateContext>();
	context->ia.hasIndexBuffer = true;
	context->ia.indexBuffer = {ibBuf->GetGPUVirtualAddress(), 24, DXGI_FORMAT_R16_UINT};
	DX12SkinProbe::ObserveDrawIndexed(nullptr, *context, 3, 1, 0, 0, 0);
	Check(queue->Wait(gate.Get(), 1));
	DX12SkinProbe::TickPresent();
	DX12SkinProbe::Clear();
	const auto pending = DX12ResourceDumpGpuCopy::RetiredCopyCount.load();
	Check(gate->Signal(1));
	Drain(wrapped.Get(), queue.Get());
	DX12ResourceDumpGpuCopy::DrainRetiredCopies();
	Require(pending == previous + 1 && DX12ResourceDumpGpuCopy::RetiredCopyCount.load() == previous,
		"retain the timed-out batch until the queue finishes, then drain it");
	Require(DX12SkinProbe::Results(0, "draws", 0).find("\"error\"") != std::string::npos,
		"cleared results unavailable");
	Configure(ordinary, false);
}

void TestNativePalettePageFallback(ID3D12Device *device, ID3D12Device *wrapped, ID3D12CommandQueue *queue,
	const DX12DescriptorSummary &output, const D3D12_VERTEX_BUFFER_VIEW &view)
{
	constexpr UINT page = 512 * 1024;
	constexpr UINT row = 48, fullPose = 1024 * row, tail = 2 * row;
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto publish = [&](UINT stride, UINT rows, unsigned char value) {
		DX12PublishNativeDrawPalette(output, generation, stride, std::vector<unsigned char>(stride * rows, value));
	};
	auto &failures = DX12UploadPageAllocator::failPageCreationsForAudit;
	DX12NativeDrawPaletteUpload current;
	publish(512, 1024, 0x10);
	failures = 1;
	Require(!DX12AcquireNativeDrawPalette(device, view, &current) && !failures,
		"a full-page failure does not retry an identical allocation");
	Require(DX12AcquireNativeDrawPalette(device, view, &current) && !current.resourceOffset &&
		current.byteWidth == page && current.resource->GetDesc().Width == page,
		"a later draw can retry the same pose and fill a page exactly");

	List delayed(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, fullPose + tail);
	static std::atomic<bool> retired;
	retired = false;
	{
		publish(row, 1024, 0x21);
		failures = 1;
		DX12NativeDrawPaletteUpload first;
		Require(DX12AcquireNativeDrawPalette(device, view, &first) && !failures &&
			first.resource->GetDesc().Width == 64 * 1024 && !first.resourceOffset &&
			first.byteWidth == fullPose && first.stride == row, "failed large page falls back to a 64 KiB upload");
		ComPtr<ID3DDestructionNotifier> notifier;
		Check(first.resource.As(&notifier));
		UINT callback = 0;
		Check(notifier->RegisterDestructionCallback([](void *) { retired = true; }, nullptr, &callback));
		delayed.list->CopyBufferRegion(readback.Get(), 0, first.resource.Get(), 0, fullPose);

		publish(row, 1024, 0x32);
		failures = 2;
		DX12NativeDrawPaletteUpload missing;
		Require(!DX12AcquireNativeDrawPalette(device, view, &missing) && !missing.resource && !failures,
			"failure of both pages does not return a stale pose");
		publish(row, 2, 0x43);
		DX12CustomComputeSession session;
		Require(DX12CopyCustomComputeNativePalette(device, delayed.list.Get(), L"DelayedPose", view, session),
			"the remaining space is still usable after a failed rollover");
		const auto &slice = session.snapshots.at(L"delayedpose");
		Require(slice.resource.Get() == first.resource.Get() && slice.resourceOffset == fullPose &&
			slice.byteWidth == tail && slice.stride == row, "append without overwriting the first pose");
		delayed.list->CopyBufferRegion(readback.Get(), fullPose, slice.resource.Get(), slice.resourceOffset, tail);
		Check(delayed.list->Close());
	}

	DX12RuntimeState::IncrementPresentCount(0);
	publish(96, 1024, 0x54);
	failures = 1;
	Require(DX12AcquireNativeDrawPalette(device, view, &current) && !failures && !current.resourceOffset &&
		current.byteWidth == 96 * 1024 && current.resource->GetDesc().Width == current.byteWidth,
		"a fallback larger than 64 KiB fits the whole pose");
	{
		DX12NativeDrawPaletteUpload previous;
		Require(DX12AcquireNativeDrawPalette(device, view, &previous, true) &&
			previous.resource.Get() != current.resource.Get() && previous.resourceOffset == fullPose &&
			previous.byteWidth == tail, "the previous frame still resolves its original slice across pages");
	}
	DX12RuntimeState::IncrementPresentCount(0);
	publish(1024, 1024, 0x65);
	failures = 1;
	Require(!DX12AcquireNativeDrawPalette(device, view, &current) && !failures,
		"oversized poses do not retry an identical allocation");
	Require(DX12AcquireNativeDrawPalette(device, view, &current) && !current.resourceOffset &&
		current.byteWidth == 2 * page && current.resource->GetDesc().Width == current.byteWidth,
		"an oversized pose stays in one allocation");
	DX12RuntimeState::IncrementPresentCount(0);
	DX12RuntimeState::IncrementPresentCount(0);
	Require(!DX12AcquireNativeDrawPalette(device, view, &current, true), "frame gaps invalidate palette history");

	// Both frame caches, the allocator's active page and all local snapshots have
	// moved on. Only the recorded work should still own the fallback page.
	Require(!retired, "the delayed command allocator retains the old page");
	ID3D12CommandList *commands[] = {delayed.list.Get()};
	queue->ExecuteCommandLists(1, commands);
	Drain(wrapped, queue);
	std::vector<unsigned char> expected(fullPose, 0x21);
	expected.resize(fullPose + tail, 0x43);
	void *data = nullptr;
	const D3D12_RANGE range{0, expected.size()}, noWrite{};
	Check(readback->Map(0, &range, &data));
	const bool intact = !memcmp(data, expected.data(), expected.size());
	readback->Unmap(0, &noWrite);
	Require(intact, "delayed WARP copies preserve both old-page slices after multiple frame changes");
	Check(delayed.allocator->Reset());
	Require(retired, "allocator reset after the fence releases the old page");
	puts("PASS native palette page failures, exact and oversized poses, delayed readback and retirement");
}

void TestNativePaletteUploads(ID3D12Device *device)
{
	using Bytes = std::vector<unsigned char>;
	constexpr size_t row = 48;
	const Bytes expected(row * 2, 0x12);
	Bytes result;
	const auto path = std::filesystem::current_path() /
		(L"native-layout-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(path);
		ini << "[TextureOverrideLayout]\nhash=ab120230\n"
			"cs_palette_srv_slot=7\ncs_palette_srv_space=1\ncs_palette_capture_draw=1\n"
			"cs_palette_recording=ResourceNativeUpload\ncs_palette_previous_recording=ResourcePriorUpload\n"
			"[CommandListNativePaletteTest]\nResourceOwnedPalette = copy recording palette vb0\n"
			"[CommandListPublishNamedPalette]\nResourcePublishedPalette = copy recording ResourceOwnedPalette\n"
			"[CommandListPreviousPalette]\nResourcePreviousPalette = copy recording previous palette vb0\n"
			"[ResourcePaletteResult]\ntype=RWStructuredBuffer\nstride=48\narray=2\ncompute_scope=command_list\n";
	}
	const bool loaded = DX12ModRuntimeLoad(path.c_str());
	std::filesystem::remove(path);
	const auto match = gTextureOverrides.find(0xab120230u);
	Require(loaded && match != gTextureOverrides.end() && match->second.size() == 1, "load a generic native layout");
	const auto &layout = match->second.front();
	Require(layout.nativePaletteSrvSlot == 7 && layout.nativePaletteSrvSpace == 1 &&
		layout.nativePaletteDrawCapture, "read passive palette capture settings from INI");
	Require(layout.nativePaletteRecording == L"ResourceNativeUpload" &&
		layout.nativePreviousPaletteRecording == L"ResourcePriorUpload", "parse both upload destinations");

	ComPtr<ID3D12Device> wrapped = device;
	void *rawDevice = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &rawDevice), "wrap the native palette device");
	wrapped.Attach(static_cast<ID3D12Device *>(rawDevice));
	const auto target = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, row * 2);
	const auto upload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, expected.size());
	void *data = nullptr;
	const D3D12_RANGE noRead{};
	Check(upload->Map(0, &noRead, &data));
	memcpy(data, expected.data(), expected.size());
	upload->Unmap(0, nullptr);

	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *nativeList = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	const auto paletteView = [](ID3D12Resource *buffer) {
		DX12CurrentComputeUavBinding binding{};
		binding.hasDescriptor = true;
		binding.descriptor.kind = "SRV";
		binding.descriptor.structureByteStride = static_cast<UINT>(row);
		binding.descriptor.viewSize = buffer->GetDesc().Width;
		binding.descriptor.gpuVirtualAddress = buffer->GetGPUVirtualAddress();
		binding.descriptor.resource = DX12WrapperRuntimeUtils::UnwrapResource(buffer);
		return binding;
	};
	const auto ownView = paletteView(target.Get());
	ownView.descriptor.resource->SetName(L"native palette test destination");
	Bunny::TextureOverrideConfig ownerConfig{};
	ownerConfig.hash = 1;
	ownerConfig.nativePaletteDrawCapture = true;
	ownerConfig.nativePaletteRecording = layout.nativePaletteRecording;
	ownerConfig.nativePreviousPaletteRecording = layout.nativePreviousPaletteRecording;

	DX12ConfigureNativePaletteTracking(true);
	Require(!DX12ObserveNativePalette(nativeList, ownerConfig, ownView, result),
		"an unobserved upload cannot produce a palette");
	recording.list->CopyBufferRegion(target.Get(), 0, upload.Get(), 0, expected.size());
	UINT64 sourceGeneration = 0;
	Require(DX12ObserveNativePalette(nativeList, ownerConfig, ownView, result, &sourceGeneration) &&
		sourceGeneration && result == expected,
		"wrapped palette capture preserves exactly the copied source bytes");

	constexpr UINT vertexStride = 40;
	const auto output = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexStride * 4);
	const auto unrelated = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexStride * 4);
	auto outputDescriptor = paletteView(output.Get()).descriptor;
	outputDescriptor.kind = "UAV";
	outputDescriptor.structureByteStride = vertexStride;
	const D3D12_VERTEX_BUFFER_VIEW vertexView{
		output->GetGPUVirtualAddress(), vertexStride * 4, vertexStride};
	const auto generation = DX12ModGetReloadGenerationFast();
	DX12PublishNativePaletteRecording(nativeList, ownerConfig, sourceGeneration, generation, row, result);
	Require(DX12CustomComputeBufferSnapshotSize(nativeList, ownerConfig.nativePaletteRecording, nullptr) == result.size() &&
		DX12CustomComputeBufferSnapshotSize(nativeList, ownerConfig.nativePreviousPaletteRecording, nullptr) == 0,
		"the producer publishes a current input without needing a draw or a first-frame history");
	DX12NativeDrawPaletteUpload drawUpload;
	DX12PublishNativeDrawPalette(outputDescriptor, generation + 1, row, result);
	Require(!DX12AcquireNativeDrawPalette(wrapped.Get(), vertexView, &drawUpload), "reject an obsolete reload epoch");
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, result);
	Require(!DX12AcquireNativeDrawPalette(wrapped.Get(),
		{unrelated->GetGPUVirtualAddress(), vertexView.SizeInBytes, vertexStride}, &drawUpload) &&
		!DX12AcquireNativeDrawPalette(wrapped.Get(),
			{vertexView.BufferLocation, vertexView.SizeInBytes, vertexStride / 2}, &drawUpload) &&
		!DX12AcquireNativeDrawPalette(wrapped.Get(),
			{vertexView.BufferLocation + vertexStride, vertexView.SizeInBytes - vertexStride, vertexStride}, &drawUpload),
		"a matching allocation and IA layout are required to consume the palette");
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, Bytes(row * 2, 0x34));
	Require(DX12AcquireNativeDrawPalette(device, vertexView, &drawUpload),
		"reserve a distinct first pose in the upload page");
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, result);

	List drawRecording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	Require(DX12CustomComputeBufferSnapshotSize(drawRecording.list.Get(), ownerConfig.nativePaletteRecording, nullptr) == result.size(),
		"a separate command list sees the producer's immutable upload in the same frame");
	DX12IaHashState iaState;
	iaState.vertexBuffers.push_back({0, 0, vertexView});
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor executor(device, drawRecording.list.Get(), iaState, {}, &replacement);
	executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListNativePaletteTest"}, {}}, true);
	Require(executor.Changed(), "run the palette assignment through the compiled INI command list");
	Require(DX12CustomComputeBufferSnapshotSize(drawRecording.list.Get(), L"ResourceOwnedPalette", nullptr) == row * 2,
		"another draw in the same recording can bind the published palette");
	Require(DX12CustomComputeBufferSnapshotSize(recording.list.Get(), L"ResourceOwnedPalette", nullptr) == 0,
		"a different recording cannot bind the published palette");
	DX12CustomComputeSession session;
	Require(DX12CopyCustomComputeNativePalette(device, drawRecording.list.Get(), L"ResourceOwnedPalette", vertexView, session),
		"record a compute snapshot for a draw on a separate command list");
	const auto &snapshot = session.snapshots.at(L"resourceownedpalette");
	Require(snapshot.resource && snapshot.byteWidth == row * 2 && snapshot.stride == row &&
		snapshot.immutableUpload && snapshot.resourceOffset && snapshot.resourceOffset % row == 0,
		"compute snapshot preserves its exact byte width and structure stride");
	constexpr char shader[] =
		"struct Bone { uint4 a; uint4 b; uint4 c; };"
		"StructuredBuffer<Bone> pose : register(t0); RWStructuredBuffer<Bone> result : register(u0);"
		"[numthreads(1,1,1)] void main(uint3 id:SV_DispatchThreadID) { result[id.x] = pose[id.x]; }";
	ComPtr<ID3DBlob> compiled;
	Check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &compiled, nullptr));
	constexpr char idleShader[] = "[numthreads(1,1,1)] void main() {}";
	ComPtr<ID3DBlob> idle, rootBytes;
	Check(D3DCompile(idleShader, sizeof(idleShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &idle, nullptr));
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBytes, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = root.Get();
	psoDesc.CS = {idle->GetBufferPointer(), idle->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pso;
	Check(wrapped->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)));
	drawRecording.list->SetPipelineState(pso.Get());
	drawRecording.list->SetComputeRootSignature(root.Get());
	auto *drawNative = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(drawRecording.list.Get()));
	DX12CommandListRuntime::RememberPipelineState(drawNative, DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()));
	DX12CommandListRuntime::RememberComputeRootSignature(drawNative, DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get()));
	auto shaderPath = path;
	shaderPath.replace_extension(L".cso");
	{
		std::ofstream file(shaderPath, std::ios::binary);
		file.write(static_cast<const char *>(compiled->GetBufferPointer()), compiled->GetBufferSize());
		Require(file.good(), "write native palette compute fixture");
	}
	Bunny::DX12CustomShaderElementSpec spec;
	spec.section = L"CustomShaderNativePaletteSliceTest";
	spec.sourceDir = path.parent_path().wstring();
	spec.stageFiles[5] = shaderPath.filename().wstring();
	spec.hasStage[5] = true;
	const DX12DispatchSlotMap bindings{
		{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0}, DX12ComputeResourceRef::Capture(L"ResourceOwnedPalette")},
		{{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0}, DX12ComputeResourceRef::Capture(L"ResourcePaletteResult")}};
	Require(DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourcePaletteResult", nullptr) == 0,
		"the later draw sees no output before the producer has run");
	const bool ran = DX12RunCustomCompute(device, drawRecording.list.Get(), spec, bindings, {2, 1, 1}, session, nullptr);
	std::filesystem::remove(shaderPath);
	Require(ran, "bind the nonzero palette slice directly in the small compute table");
	const auto *skinned = DX12FindWrittenComputeBuffer(&session, L"ResourcePaletteResult");
	Require(skinned && skinned->view.byteWidth == snapshot.byteWidth, "write two GPU palette rows");
	const DX12IaHashState emptyIa;
	Require(DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourcePaletteResult", nullptr) == snapshot.byteWidth &&
		DX12CustomComputeBufferSnapshotSize(nativeList, L"ResourcePaletteResult", nullptr) == 0,
		"the result is visible to later draws only within the producer recording");
	for (UINT pass = 0; pass < 2; ++pass) {
		DX12ModIaReplacement replacement;
		Require(AppendResourceViewsForCommandList(device, drawNative, emptyIa, {}, {{0, L"ResourcePaletteResult"}}, &replacement),
			"bind the GPU result as a vertex buffer in a later draw");
		Require(replacement.vertexBuffers.size() == 1 &&
			replacement.vertexBuffers[0].BufferLocation == skinned->view.resource->GetGPUVirtualAddress() &&
			replacement.vertexBuffers[0].SizeInBytes == snapshot.byteWidth && replacement.vertexBuffers[0].StrideInBytes == row,
			"both passes bind the same allocation with its original stride");
	}
	DX12CommandListExecutor publish(device, drawNative, emptyIa, {}, nullptr);
	publish.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListPublishNamedPalette"}, {}}, true);
	Require(DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourcePublishedPalette", nullptr) == snapshot.byteWidth,
		"a named buffer copy is visible to another command invocation in the same recording");
	Require(DX12CustomComputeBufferSnapshotSize(recording.list.Get(), L"ResourcePublishedPalette", nullptr) == 0,
		"the named buffer copy is private to its recording");
	skinned->view.resource->SetName(L"native palette computed rows");
	snapshot.resource->SetName(L"native palette upload slice");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, snapshot.byteWidth * 2);
	// Copy by name exercises the same source offset and state that a later
	// command uses when consuming the published recording-scope input.
	Require(DX12CopyCustomComputeBuffer(device, drawRecording.list.Get(), L"CopiedPalette",
		L"ResourceOwnedPalette", session), "copy the exact slice when a command explicitly requests a deep copy");
	const auto &copied = session.snapshots.at(L"copiedpalette");
	copied.resource->SetName(L"native palette copied rows");
	D3D12_RESOURCE_BARRIER toReadback[2]{};
	toReadback[0].Transition = {copied.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
	toReadback[1].Transition = {skinned->view.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE};
	drawRecording.list->ResourceBarrier(2, toReadback);
	drawRecording.list->CopyBufferRegion(readback.Get(), 0, copied.resource.Get(), 0, copied.byteWidth);
	drawRecording.list->CopyBufferRegion(readback.Get(), copied.byteWidth,
		skinned->view.resource.Get(), 0, skinned->view.byteWidth);
	// The readback borrows both resources. Restore their recording states before Close.
	for (auto &barrier : toReadback)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	drawRecording.list->ResourceBarrier(2, toReadback);
	Check(recording.list->Close());
	Check(drawRecording.list->Close());
	// Force a page rollover before executing the recorded copies and shader.
	// Both still have to see the original pose after the allocator releases its page.
	Require(snapshot.resource->GetDesc().Width == 512 * 1024, "native pose snapshots use the palette page size");
	auto activePage = snapshot.resource;
	UINT64 nextOffset = snapshot.resourceOffset + snapshot.byteWidth;
	UINT rollovers = 0;
	DX12NativeDrawPaletteUpload rotated;
	for (unsigned i = 0; i < 12; ++i) {
		DX12PublishNativeDrawPalette(outputDescriptor, generation, row, Bytes(row * 1024, static_cast<unsigned char>(i)));
		Require(DX12AcquireNativeDrawPalette(device, vertexView, &rotated) &&
			rotated.stride == row && rotated.byteWidth == row * 1024 &&
			rotated.resourceOffset % row == 0 && rotated.resourceOffset + rotated.byteWidth <= rotated.resource->GetDesc().Width,
			"every full palette stays within one page on a structured-buffer boundary");
		if (rotated.resource.Get() != activePage.Get()) {
			Require(nextOffset + rotated.byteWidth > activePage->GetDesc().Width &&
				rotated.resource->GetDesc().Width == 512 * 1024, "roll over only when the next pose cannot fit");
			activePage = rotated.resource;
			nextOffset = 0;
			++rollovers;
		}
		Require(rotated.resourceOffset == nextOffset, "append each pose without overlap or gaps");
		nextOffset += rotated.byteWidth;
	}
	Require(rollovers == 1 && rotated.resource.Get() != snapshot.resource.Get(),
		"twelve full 48-byte-row poses require only one rollover");
	// The new page has two 48 KiB poses. Its next free byte is not an 80-byte boundary.
	constexpr UINT otherStride = 80;
	DX12PublishNativeDrawPalette(outputDescriptor, generation, otherStride, Bytes(otherStride, 0x76));
	Require(DX12AcquireNativeDrawPalette(device, vertexView, &rotated) && rotated.resource.Get() == activePage.Get() &&
		rotated.stride == otherStride && rotated.byteWidth == otherStride &&
		rotated.resourceOffset > nextOffset && rotated.resourceOffset - nextOffset < otherStride &&
		rotated.resourceOffset % otherStride == 0, "a different stride starts on the next complete row");
	printf("Native palette: 12 x 48 KiB, 512 KiB pages, %u rollover(s) before submission, mixed stride aligned\n", rollovers);
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, result);
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *const batch[]{recording.list.Get(), drawRecording.list.Get()};
	queue->ExecuteCommandLists(2, batch);
	Drain(wrapped.Get(), queue.Get());
	const D3D12_RANGE bytesToRead{0, static_cast<SIZE_T>(snapshot.byteWidth * 2)};
	Check(readback->Map(0, &bytesToRead, &data));
	const bool bytesMatch = memcmp(data, result.data(), result.size()) == 0 &&
		memcmp(static_cast<const unsigned char *>(data) + snapshot.byteWidth, result.data(), result.size()) == 0;
	readback->Unmap(0, &noRead);
	Require(bytesMatch, "GPU snapshot contains exactly the captured owner bytes");
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, {});
	Require(!DX12AcquireNativeDrawPalette(device, vertexView, &drawUpload), "a failed producer clears the previous sample");
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, result);
	DX12RuntimeState::IncrementPresentCount(0);
	Require(!DX12AcquireNativeDrawPalette(device, vertexView, &drawUpload), "a new frame cannot use the last pose");
	Require(DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourceOwnedPalette", nullptr) == snapshot.byteWidth &&
		DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourcePublishedPalette", nullptr) == snapshot.byteWidth,
		"Present does not invalidate snapshots owned by the same recording");
	Check(drawRecording.allocator->Reset());
	Check(drawRecording.list->Reset(drawRecording.allocator.Get(), nullptr));
	Require(DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourceOwnedPalette", nullptr) == 0 &&
		DX12CustomComputeBufferSnapshotSize(drawNative, L"ResourcePublishedPalette", nullptr) == 0,
		"Reset does not expose the previous recording's snapshots");
	Check(drawRecording.list->Close());
	DX12PublishNativeDrawPalette(outputDescriptor, generation, row, Bytes(row * 2, 0x56));
	Require(DX12AcquireNativeDrawPalette(device, vertexView, &drawUpload, true),
		"an explicit previous lookup uses the palette published for that view in the previous frame");
	const D3D12_RANGE previousBytes{static_cast<SIZE_T>(drawUpload.resourceOffset),
		static_cast<SIZE_T>(drawUpload.resourceOffset + drawUpload.byteWidth)};
	Check(drawUpload.resource->Map(0, &previousBytes, &data));
	const bool previousMatches = drawUpload.byteWidth == result.size() &&
		memcmp(static_cast<const unsigned char *>(data) + drawUpload.resourceOffset, result.data(), result.size()) == 0;
	drawUpload.resource->Unmap(0, &noRead);
	Require(previousMatches, "the previous and current palettes remain distinct when the capture uses the same view");
	List previousDraw(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	List poseProducer(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *previousNative = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(previousDraw.list.Get()));
	auto *producerNative = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(poseProducer.list.Get()));
	DX12IaHashState previousIa;
	previousIa.vertexBuffers.push_back({0, 0, vertexView});
	DX12CommandListExecutor previousCommands(device, previousNative, previousIa, {}, nullptr);
	previousCommands.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListPreviousPalette"}, {}}, true);
	Require(DX12CustomComputeBufferSnapshotSize(previousNative, L"ResourcePreviousPalette", nullptr) == result.size(),
		"the previous-palette command publishes its upload into the consuming recording");
	const Bytes nextUpload(row * 2, 0x56);
	DX12PublishNativePaletteRecording(producerNative, ownerConfig, sourceGeneration, generation, row, nextUpload);
	Require(DX12CustomComputeBufferSnapshotSize(previousNative, ownerConfig.nativePreviousPaletteRecording, nullptr) == result.size(),
		"the next recording accesses the previous upload by source identity with no VB binding");
	DX12CustomComputeSession historySession;
	Require(DX12CopyCustomComputeBuffer(device, previousNative, L"HistoryCurrent", ownerConfig.nativePaletteRecording, historySession) &&
		DX12CopyCustomComputeBuffer(device, previousNative, L"HistoryPrevious", ownerConfig.nativePreviousPaletteRecording, historySession),
		"consume both named uploads without native vertex views");
	const auto historyReadback = Buffer(device, D3D12_HEAP_TYPE_READBACK, result.size() * 2);
	const auto copyHistory = [&](const wchar_t *name, UINT64 offset) {
		const auto &sample = historySession.snapshots.at(name);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {sample.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
		previousDraw.list->ResourceBarrier(1, &barrier);
		previousDraw.list->CopyBufferRegion(historyReadback.Get(), offset, sample.resource.Get(), 0, sample.byteWidth);
	};
	copyHistory(L"historycurrent", 0);
	copyHistory(L"historyprevious", result.size());
	DX12BufferResourceSummary anotherSource;
	Require(DX12ResolveTrackedBufferResourceByGpuVa(unrelated->GetGPUVirtualAddress(), vertexStride * 4, &anotherSource),
		"resolve an independent allocation for the duplicate-source test");
	DX12PublishNativePaletteRecording(previousNative, ownerConfig, anotherSource.resourceGeneration, generation, row, result);
	Require(DX12CustomComputeBufferSnapshotSize(previousNative, ownerConfig.nativePaletteRecording, nullptr) == 0 &&
		DX12CustomComputeBufferSnapshotSize(previousNative, ownerConfig.nativePreviousPaletteRecording, nullptr) == 0,
		"different producer allocations sharing a configured name invalidate both inputs");
	Check(previousDraw.list->Close());
	ID3D12CommandList *historyCommands = previousDraw.list.Get();
	queue->ExecuteCommandLists(1, &historyCommands);
	Drain(wrapped.Get(), queue.Get());
	Check(historyReadback->Map(0, &bytesToRead, &data));
	const bool historyMatches = memcmp(data, nextUpload.data(), nextUpload.size()) == 0 &&
		memcmp(static_cast<const unsigned char *>(data) + nextUpload.size(), result.data(), result.size()) == 0;
	historyReadback->Unmap(0, &noRead);
	Require(historyMatches, "the named inputs preserve distinct current and previous uploaded bytes");

	const LONG currentFrame = DX12RuntimeState::GetPresentCount();
	const DX12FrameBufferSource genericSource{sourceGeneration, 16};
	const DX12ComputeBufferSnapshot typedRange{upload, 16, 4, DXGI_FORMAT_R32_UINT, 16, true};
	DX12PublishFrameBuffer(wrapped.Get(), generation, currentFrame - 1, genericSource, L"ResourceTypedUpload", {}, typedRange);
	Require(!DX12CustomComputeBufferSnapshotSize(producerNative, L"ResourceTypedUpload", nullptr),
		"an earlier recording cannot publish into the next frame");
	DX12PublishFrameBuffer(wrapped.Get(), generation, currentFrame, genericSource, L"ResourceTypedUpload", {}, typedRange);
	Require(DX12CustomComputeBufferSnapshotSize(producerNative, L"ResourceTypedUpload", nullptr) == 16,
		"the same publication path supports typed non-palette upload slices");
	DX12PublishFrameBuffer(wrapped.Get(), generation, currentFrame, genericSource, L"ResourceInvalidRange", {},
		{upload, 16, 4, DXGI_FORMAT_R32_UINT, upload->GetDesc().Width, true});
	Require(!DX12CustomComputeBufferSnapshotSize(producerNative, L"ResourceInvalidRange", nullptr),
		"an upload slice must fit its source allocation");
	Check(poseProducer.list->Close());
	DX12RuntimeState::IncrementPresentCount(0);
	DX12RuntimeState::IncrementPresentCount(0);
	Require(!DX12AcquireNativeDrawPalette(device, vertexView, &drawUpload, true),
		"an explicit previous lookup cannot use a palette after a frame gap");
	TestNativePalettePageFallback(device, wrapped.Get(), queue.Get(), outputDescriptor, vertexView);
	DX12ConfigureNativePaletteTracking(false);
}

#include "gpu_palette_uploads.inc"
#include "gpu_static_index_pages.inc"

void TestDeclaredModBufferArrays(ID3D12Device *device)
{
	Bunny::ResourceConfig boundary;
	boundary.type = L"Buffer";
	boundary.hasArraySize = boundary.hasStride = true;
	boundary.stride = 3;
	boundary.arraySize = UINT_MAX / 3;
	Require(ResolveModBufferLayout(boundary, 1).byteWidth == UINT_MAX,
		"maximum representable DX11 buffer size is calculated without allocation");
	++boundary.arraySize;
	Require(ResolveModBufferLayout(boundary, 1).byteWidth == 0,
		"oversized arrays cannot wrap a UINT or request a multi-GiB allocation");
	const auto path = std::filesystem::current_path() /
		(L"buffer-arrays-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	auto file = path;
	file.replace_extension(L".buf");
	std::ofstream(file, std::ios::binary) << "ABCD";
	{
		std::ofstream ini(path);
		ini << "[ResourceClothParticles]\ntype=RWStructuredBuffer\nstride=32\narray=2450\n"
			"[ResourceClothDecision]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=3\n"
			"[ResourceClothState]\ntype=RWBuffer\nformat=DXGI_FORMAT_R32G32B32A32_FLOAT\narray=14496\n"
			"[ResourceFloatScratch]\ntype=RWBuffer\nformat=R32_FLOAT\narray=10\n"
			"[ResourceMissingFormat]\ntype=RWBuffer\narray=10\n"
			"[ResourceMissingFile]\ntype=RWBuffer\nformat=R32_UINT\narray=2\n"
			"filename=expected-but-absent-cloth-fixture.buf\n"
			"[Constants]\nglobal $buffer_words=2\n"
			"[ResourceFileCut]\ntype=Buffer\nformat=R8_UINT\narray=8\nbyte_width=$buffer_words+1\nfilename="
			<< file.filename().string() << "\n[ResourceFileGrow]\ntype=StructuredBuffer\narray_size=2\nfilename="
			<< file.filename().string() <<
			"\n[ResourceInlineCut]\ntype=Buffer\nformat=R8_UINT\nstride=$buffer_words\narray=1\ndata=01020304\n"
			"[ResourceNoOverrides]\ntype=Buffer\nbyte_width=-1\narray=-1\nstride=-1\ndata=010203\n"
			"[ResourceZeroWidth]\ntype=Buffer\nbyte_width=0\narray=8\nstride=1\ndata=01\n"
			"[ResourceExplicitBytes]\ntype=Buffer\nbyte_width=$buffer_words+1\nwidth=7\nBYTE_WIDTH=8\ndata=01020304\n"
			"[ResourceAliasZero]\ntype=Buffer\nbyte_width=0\nwidth=7\ndata=01\n"
			"[ResourceAliasDefault]\ntype=Buffer\nwidth=2\nbyte_width=-1\ndata=010203\n"
			"[ResourceAliasInvalid]\ntype=Buffer\nbyte_width=$missing\nbyte_width=1\nwidth=3\ndata=0102\n"
			"[ResourceZeroArray]\ntype=Buffer\narray=0\nstride=1\ndata=01\n"
			"[ResourceNegativeArray]\ntype=Buffer\narray=-2\nstride=1\ndata=01\n"
			"[ResourceNegativeAlias]\ntype=Buffer\narray_size=-2\nstride=1\ndata=01\n"
			"[ResourceUnknownElement]\ntype=Buffer\narray=8\ndata=01\n"
			"[ResourceOverflow]\ntype=Buffer\nstride=4\narray=1073741825\ndata=01\n"
			"[ResourceWidthWins]\ntype=Buffer\nformat=R32_UINT\narray=1073741825\nbyte_width=4\ndata=01\n"
			"[ResourceBadStructure]\ntype=StructuredBuffer\narray=2\ndata=010203\n"
			"[ResourcePartialStructure]\ntype=StructuredBuffer\nbyte_width=6\ndata=01020304\n"
			"[ResourcePartialExplicit]\ntype=StructuredBuffer\nstride=4\nbyte_width=6\ndata=01020304\n"
			"[ResourcePartialPlain]\ntype=Buffer\nstride=4\nbyte_width=6\ndata=01020304\n"
			"[ResourceTypedFloats]\ntype=StructuredBuffer\nstride=8\ndata=R32G32_FLOAT 1.5 0x80000000\n"
			"[ResourceTypedSigned]\ntype=Buffer\nformat=R8_UINT\ndata=dxgi_format_r16_sint -32768 bad 32767 0xffff\n"
			"[ResourceTypedNorm]\ntype=Buffer\ndata=R8G8B8A8_SNORM -2 -0.5 0x3f800000 nan\n"
			"[ResourceTypedUnsigned]\ntype=Buffer\nbyte_width=5\ndata=R32_UINT 4294967295 256\n"
			"[ResourceUnsupportedInline]\ntype=Buffer\nbyte_width=4\ndata=R16_FLOAT 1.0\n"
			"[ResourceQuoted]\ntype=Buffer\ndata=\" Ab;\\n\xC3\xA9\xE4\xB8\xAD \"\n"
			"[ResourceQuotedSigned]\ntype=Buffer\nformat=R8_SINT\ndata=\"abc\"\n"
			"[ResourceQuotedEmpty]\ntype=Buffer\nformat=R8_UINT\nbyte_width=3\ndata=\"\"\n"
			"[ResourceUntypedEmpty]\ntype=Buffer\ndata=\"\"\n"
			"[ResourceQuotedWide]\ntype=Buffer\nformat=R16_UINT\nbyte_width=6\ndata=\"str\"\n"
			"[ResourceQuotedUnknown]\ntype=Buffer\nformat=not_a_format\nbyte_width=6\ndata=\"str\"\n"
			"[ResourceDeclaredFloats]\ntype=Buffer\nformat=R32_FLOAT\ndata=1.5 bad -2\n"
			"[ResourceSignedFloat]\ntype=Buffer\nformat=R32_FLOAT\ndata=-1\n"
			"[ResourceAmbiguousBytes]\ntype=Buffer\nformat=R32_UINT\ndata=11 22 33 44\n"
			"[ResourceInvalidInline]\ntype=Buffer\nbyte_width=4\ndata=R32_FLOAT broken\n";
	}
	const bool loaded = DX12ModRuntimeLoad(path.c_str());
	std::filesystem::remove(path);
	Require(loaded, "load declared cloth resources");
	Require(EnsureLoadedResourceForCommandList(device, L"ResourceClothDecision"),
		"allocate the zero-initialized array through the command-list entry point");
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto verify = [&](const wchar_t *name, UINT64 size, DXGI_FORMAT format) {
		auto resource = EnsureLoadedResourceForPreSkin(device, name);
		Require(resource && resource->byteWidth == size && resource->format == format,
			"allocate the declared array size and format");
		D3D12_HEAP_PROPERTIES heapProps{};
		Check(resource->resource->GetHeapProperties(&heapProps, nullptr));
		Require(heapProps.Type == D3D12_HEAP_TYPE_DEFAULT,
			"declared static buffer resides in default VRAM heap");
		if (size > 65536) {
			Require(!resource->immutableCpuBytes,
				"large static buffer does not retain a redundant CPU byte shadow");
		}
		const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, size);
		List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		copy.list->CopyBufferRegion(readback.Get(), 0, resource->resource, 0, size);
		Check(copy.list->Close());
		DX12UploadChannelWaitOnQueue(queue.Get());
		copy.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE read{0, static_cast<SIZE_T>(size)};
		void *mapped = nullptr;
		Check(readback->Map(0, &read, &mapped));
		const auto *bytes = static_cast<const unsigned char *>(mapped);
		const bool zero = std::all_of(bytes, bytes + size, [](unsigned char value) { return value == 0; });
		const D3D12_RANGE noWrite{};
		readback->Unmap(0, &noWrite);
		Require(zero, "declared array storage starts clear");
	};
	verify(L"ResourceClothParticles", 2450 * 32, DXGI_FORMAT_UNKNOWN);
	verify(L"ResourceClothDecision", 3 * 16, DXGI_FORMAT_R32G32B32A32_FLOAT);
	verify(L"ResourceClothState", 14496 * 16, DXGI_FORMAT_R32G32B32A32_FLOAT);
	verify(L"ResourceFloatScratch", 10 * 4, DXGI_FORMAT_R32_FLOAT);
	Require(!EnsureLoadedResourceForPreSkin(device, L"ResourceMissingFormat"),
		"reject a declared array with no known element width");
	Require(!EnsureLoadedResourceForPreSkin(device, L"ResourceMissingFile"),
		"a missing declared file cannot become a zero array");
	for (const auto *name : {L"ResourceZeroWidth", L"ResourceAliasZero", L"ResourceZeroArray", L"ResourceNegativeArray",
		L"ResourceNegativeAlias", L"ResourceUnknownElement", L"ResourceOverflow", L"ResourceBadStructure",
		L"ResourcePartialStructure", L"ResourcePartialExplicit"})
		Require(!EnsureLoadedResourceForCommandList(device, name), "invalid buffer size rejects initial data");
	for (const auto *name : {L"ResourceUnsupportedInline", L"ResourceInvalidInline",
		L"ResourceUntypedEmpty", L"ResourceQuotedWide", L"ResourceQuotedUnknown"})
		Require(!EnsureLoadedResourceForCommandList(device, name), "invalid typed initializer cannot become a zero buffer");

	const auto verifyInitialData = [&](const wchar_t *name, UINT stride, std::initializer_list<unsigned char> expected) {
		DX12BufferProperties properties{};
		Require(EnsureLoadedResourceForCommandList(device, name, &properties) &&
			properties.stride == stride && properties.byteWidth == expected.size(), "publish the declared buffer layout");
		auto resource = EnsureLoadedResourceForPreSkin(device, name);
		Require(resource && resource->resource->GetDesc().Width == expected.size(), "physical buffer matches the layout");
		const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, expected.size());
		List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		copy.list->CopyBufferRegion(readback.Get(), 0, resource->resource, 0, expected.size());
		Check(copy.list->Close());
		DX12UploadChannelWaitOnQueue(queue.Get());
		copy.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, expected.size()}, noWrite{};
		void *mapped = nullptr;
		Check(readback->Map(0, &range, &mapped));
		const bool correct = memcmp(mapped, expected.begin(), expected.size()) == 0;
		readback->Unmap(0, &noWrite);
		Require(correct, "GPU copied the initialization prefix and zero padding");
	};
	verifyInitialData(L"ResourceFileCut", 0, {'A', 'B', 'C'});
	verifyInitialData(L"ResourceFileGrow", 4, {'A', 'B', 'C', 'D', 0, 0, 0, 0});
	verifyInitialData(L"ResourceInlineCut", 2, {1, 2});
	verifyInitialData(L"ResourceExplicitBytes", 0, {1, 2, 3});
	verifyInitialData(L"ResourceAliasDefault", 0, {1, 2});
	verifyInitialData(L"ResourceAliasInvalid", 0, {1, 2, 0});
	verifyInitialData(L"ResourceNoOverrides", 0, {1, 2, 3});
	verifyInitialData(L"ResourceWidthWins", 0, {1, 0, 0, 0});
	verifyInitialData(L"ResourcePartialPlain", 4, {1, 2, 3, 4, 0, 0});
	verifyInitialData(L"ResourceTypedFloats", 8, {0, 0, 0xc0, 0x3f, 0, 0, 0, 0x80});
	verifyInitialData(L"ResourceTypedSigned", 0, {0, 0x80, 0xff, 0x7f, 0xff, 0xff});
	verifyInitialData(L"ResourceTypedNorm", 0, {0x81, 0xc1, 0x7f, 0});
	verifyInitialData(L"ResourceTypedUnsigned", 0, {0xff, 0xff, 0xff, 0xff, 0});
	verifyInitialData(L"ResourceQuoted", 0, {' ', 'A', 'b', ';', '\\', 'n', 0xe9, 0x2d, ' '});
	verifyInitialData(L"ResourceQuotedSigned", 0, {'a', 'b', 'c'});
	verifyInitialData(L"ResourceQuotedEmpty", 0, {0, 0, 0});
	verifyInitialData(L"ResourceDeclaredFloats", 0, {0, 0, 0xc0, 0x3f, 0, 0, 0, 0xc0});
	verifyInitialData(L"ResourceSignedFloat", 0, {0, 0, 0x80, 0xbf});
	verifyInitialData(L"ResourceAmbiguousBytes", 0, {0x11, 0x22, 0x33, 0x44});
	Require(EnsureLoadedResourceForPreSkin(device, L"ResourceQuoted")->format == DXGI_FORMAT_R8_UINT &&
		EnsureLoadedResourceForPreSkin(device, L"ResourceQuotedSigned")->format == DXGI_FORMAT_R8_SINT,
		"text initializes an unsigned byte view by default and retains a declared signed view");
	Require(EnsureLoadedResourceForPreSkin(device, L"ResourceTypedSigned")->format == DXGI_FORMAT_R8_UINT &&
		EnsureLoadedResourceForPreSkin(device, L"ResourceTypedFloats")->format == DXGI_FORMAT_UNKNOWN,
		"the inline numeric format only controls initialization bytes");
	{
		std::ofstream ini(path);
		ini << "[ResourceClothDecision]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=7\n"
			"[Constants]\nglobal $buffer_words=5\n"
			"[ResourceExplicitBytes]\ntype=Buffer\nwidth=1\nbyte_width=$buffer_words+1\ndata=01020304\n"
			"[ResourceFileCut]\ntype=Buffer\nformat=R8_UINT\narray=2\nbyte_width=$buffer_words+1\nfilename="
			<< file.filename().string() << "\n[ResourceZeroWidth]\ntype=Buffer\nstride=0x2\narray=2\ndata=0506\n"
			"[ResourceQuotedWide]\ntype=Buffer\ndata=\"new\"\n"
			"[ResourceInvalidInline]\ntype=Buffer\ndata=R16_UNORM 2 0.5 -1\n";
	}
	const bool reloaded = DX12ModRuntimeReload(DX12ModLoadReason::UserReload, path.c_str());
	std::filesystem::remove(path);
	Require(reloaded, "reload a differently sized cloth buffer");
	verify(L"ResourceClothDecision", 7 * 16, DXGI_FORMAT_R32G32B32A32_FLOAT);
	verifyInitialData(L"ResourceFileCut", 0, {'A', 'B', 'C', 'D', 0, 0});
	verifyInitialData(L"ResourceZeroWidth", 2, {5, 6, 0, 0});
	verifyInitialData(L"ResourceExplicitBytes", 0, {1, 2, 3, 4, 0, 0});
	verifyInitialData(L"ResourceQuotedWide", 0, {'n', 'e', 'w'});
	verifyInitialData(L"ResourceInvalidInline", 0, {0xff, 0xff, 0xff, 0x7f, 0, 0});

	// Verify widened SRV backing lands in DEFAULT VRAM with leading bytes + zero tail,
	// file-loaded DDS does not permanently pin upload staging, and DrainCompleted releases staging.
	{
		auto cut = EnsureLoadedResourceForPreSkin(device, L"ResourceFileCut");
		Require(cut && cut->resource, "load static buffer before SRV widening");
		DX12LoadedSrvView widenedView{};
		AcquireSRWLockExclusive(&gModLock);
		auto it = gLoadedResources.find(L"ResourceFileCut");
		const bool widened = it != gLoadedResources.end() &&
			EnsureResourceSrvLocked(device, &it->second, 4, 81920, DXGI_FORMAT_UNKNOWN, &widenedView, true);
		Microsoft::WRL::ComPtr<ID3D12Resource> srvRes = widened ? it->second.srvResource : nullptr;
		ReleaseSRWLockExclusive(&gModLock);
		Require(widened && srvRes && srvRes->GetDesc().Width == 81920,
			"widened static SRV backing allocates requested byte width");
		D3D12_HEAP_PROPERTIES srvHeap{};
		Check(srvRes->GetHeapProperties(&srvHeap, nullptr));
		Require(srvHeap.Type == D3D12_HEAP_TYPE_DEFAULT,
			"widened static SRV backing resides in default VRAM heap");
		const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 81920);
		List copy(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		copy.list->CopyBufferRegion(readback.Get(), 0, srvRes.Get(), 0, 81920);
		Check(copy.list->Close());
		DX12UploadChannelWaitOnQueue(queue.Get());
		copy.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, 81920}, noWrite{};
		void *mapped = nullptr;
		Check(readback->Map(0, &range, &mapped));
		const auto *bytes = static_cast<const unsigned char *>(mapped);
		const bool prefixOk = bytes[0] == 'A' && bytes[1] == 'B' && bytes[2] == 'C' && bytes[3] == 'D';
		const bool tailZero = std::all_of(bytes + 4, bytes + 81920, [](unsigned char v) { return v == 0; });
		readback->Unmap(0, &noWrite);
		Require(prefixOk && tailZero, "widened DEFAULT SRV preserves leading bytes and zeroes tail");
	}
	{
		auto ddsPath = path;
		ddsPath.replace_extension(L".dds");
		WriteSinglePixelDds(ddsPath, 0xff112233u);
		{
			std::ofstream ini(path);
			ini << "[ResourceStagingTex]\nfilename=" << ddsPath.filename().string() << "\n";
		}
		Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, path.c_str()), "load DDS staging test");
		std::filesystem::remove(path);
		std::shared_ptr<const DX12TextureView> texView;
		auto *tex = DX12DdsTextureLoadUtils::EnsureResidentTexture(device, L"ResourceStagingTex", true, &texView);
		Require(tex && texView && texView->resource,
			"load DDS texture into default VRAM");
		Require(!tex->drawSrvUploadResource && !texView->fileUpload &&
			texView->isFileTexture,
			"file DDS texture does not permanently pin upload staging buffer");
		DX12UploadChannelWaitOnQueue(queue.Get());
		Drain(device, queue.Get());
		DX12UploadChannelDrainCompleted();
		Require(!DX12DdsTextureLoadUtils::s_uploadHasInFlightResources.load(std::memory_order_acquire),
			"upload channel releases in-flight staging buffers once fence completes");
		std::filesystem::remove(ddsPath);
	}
	std::filesystem::remove(file);
}

void TestNamedComputeBufferViews(ID3D12Device *device)
{
	const auto path = std::filesystem::current_path() /
		(L"buffer-views-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(path);
		ini << "[ResourceTypedSource]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\narray=2\n"
			"data=0000803F000000400000404000008040\n"
			"[ResourceTypedOutput]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=2\n"
			"bind_flags=vertex_buffer shader_resource unordered_access\n"
			"[ResourceReadOnlyView]\ntype=RWBuffer\nformat=R32_UINT\narray=4\nbind_flags=bad shader_resource unknown\n"
			"[ResourceUnknownView]\ntype=Buffer\nformat=R32_UINT\narray=4\nbind_flags=unknown\n"
			"[ResourceMixedView]\ntype=Buffer\nformat=R32_UINT\narray=4\nbind_flags=constant_buffer unordered_access\n"
			"[ResourceStructuredOutput]\ntype=RWStructuredBuffer\nstride=16\narray=2\n";
	}
	const bool loaded = DX12ModRuntimeLoad(path.c_str());
	std::filesystem::remove(path);
	Require(loaded, "load named compute buffer views");
	List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	std::vector<DX12AssignedDescriptor> assignments;
	const auto resolve = [&](const wchar_t *name, Bunny::CommandListTargetKind kind, UINT slot) {
		Bunny::CommandListTarget target;
		target.stage = Bunny::CommandListShaderStage::Compute;
		target.kind = kind;
		target.slot = slot;
		auto &assigned = assignments.emplace_back();
		const auto &bindings = assigned.bindings;
		Require(BuildResolvedDescriptorBindingsForResourceOverride(device, recording.list.Get(), target,
			name, assigned) && bindings.size() == 1, "resolve a named compute buffer");
		Require(bindings.front().binding.descriptor.cpuHandle != 0, "resolved compute view has a descriptor");
		return bindings.front().binding.descriptor;
	};
	using Kind = Bunny::CommandListTargetKind;
	const auto source = resolve(L"ResourceTypedSource", Kind::ShaderResource, 0);
	const auto readOnly = resolve(L"ResourceReadOnlyView", Kind::ShaderResource, 1);
	Bunny::CommandListTarget denied;
	denied.stage = Bunny::CommandListShaderStage::Compute;
	denied.kind = Kind::UnorderedAccessView;
	denied.slot = 0;
	DX12AssignedDescriptor rejected;
	Require(readOnly.numElements == 4 && !BuildResolvedDescriptorBindingsForResourceOverride(device,
		recording.list.Get(), denied, L"ResourceReadOnlyView", rejected) && rejected.bindings.empty(),
		"a shader-resource-only declaration permits an SRV but blocks the UAV working allocation");
	Require(resolve(L"ResourceUnknownView", Kind::UnorderedAccessView, 0).numElements == 4 &&
		resolve(L"ResourceMixedView", Kind::UnorderedAccessView, 0).numElements == 4,
		"unknown-only flags preserve automatic UAV selection and known combinations retain their UAV bit");
	// Rebuild the same named SRV twice. The original typed view will also
	// be used by the GPU below after both of these descriptor replacements.
	auto loadedSource = EnsureLoadedResourceForPreSkin(device, L"ResourceTypedSource");
	Require(loadedSource && EnsureResourceSrvLocked(device, loadedSource.Get(), loadedSource->stride, 64),
		"prepare a widened graphics SRV");
	DX12CommandListExecutor draw(device, recording.list.Get(), {}, {}, nullptr);
	const Bunny::CommandListTarget pixel{Kind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 3};
	Require(draw.ApplySetDescriptorResourceAction(pixel, L"ResourceTypedSource"), "assign a named pixel buffer");
	const DX12TextureOverrideTargetCacheKey key{static_cast<uint32_t>(pixel.kind), static_cast<uint32_t>(pixel.stage), 3};
	const auto &stored = draw.mShaderResourceOverrideBindingsByTarget.at(key);
	Require(EnsureResourceSrvLocked(device, loadedSource.Get(), 8, 96, DXGI_FORMAT_R32G32_FLOAT),
		"resize and reinterpret the named buffer");
	auto secondPixel = pixel;
	secondPixel.slot = 4;
	Require(draw.ApplySetDescriptorResourceAction(secondPixel, L"ResourceTypedSource") &&
		draw.mVm.Evaluate(L"ps-t4->size") == 32 && draw.mVm.Evaluate(L"ps-t3->size") == 64,
		"two slots keep separate views of a rebuilt named buffer");
	Require(draw.ApplySetDescriptorResourceAction(secondPixel, L"null") &&
		draw.mVm.Evaluate(L"ps-t4->size") == -2 && draw.mVm.Evaluate(L"ps-t3->size") == 64,
		"clearing one slot preserves the earlier buffer assignment");
	const auto &saved = stored.bindings.front().binding.descriptor;
	Require(stored.srv.resource && stored.srv.heap && saved.resource == stored.srv.resource.Get() &&
		saved.cpuHandle == stored.srv.heap->GetCPUDescriptorHandleForHeapStart().ptr &&
		stored.srv.resource->GetDesc().Width == 64 && saved.viewSize == 32 &&
		saved.numElements * saved.structureByteStride == 32, "the old graphics SRV owns its heap and unpadded view");
	const auto typed = resolve(L"ResourceTypedOutput", Kind::UnorderedAccessView, 0);
	const auto structured = resolve(L"ResourceStructuredOutput", Kind::UnorderedAccessView, 1);
	Require(source.viewFormat == DXGI_FORMAT_R32G32B32A32_FLOAT && !source.structureByteStride &&
		source.numElements == 2 && typed.viewFormat == source.viewFormat && !typed.structureByteStride &&
		typed.numElements == 2 && structured.viewFormat == DXGI_FORMAT_UNKNOWN &&
		structured.structureByteStride == 16 && structured.numElements == 2, "typed and structured view contracts");

	const D3D12_DESCRIPTOR_RANGE ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1}};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {2, ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &table};
	ComPtr<ID3DBlob> rootBlob, shader;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char hlsl[] =
		"Buffer<float4> source : register(t0); RWBuffer<float4> dst : register(u0);"
		"RWStructuredBuffer<float4> other : register(u1);"
		"[numthreads(1,1,1)] void main() { uint n; source.GetDimensions(n); dst[1] = source[0] * n;"
		" other[1] = source[0] + source[1] + 3; }";
	Check(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = root.Get();
	pipelineDesc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
		3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	const UINT increment = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	for (const auto handle : {source.cpuHandle, typed.cpuHandle, structured.cpuHandle}) {
		device->CopyDescriptorsSimple(1, cpu, {handle}, heapDesc.Type);
		cpu.ptr += increment;
	}
	ID3D12DescriptorHeap *heaps[]{heap.Get()};
	recording.list->SetDescriptorHeaps(1, heaps);
	recording.list->SetComputeRootSignature(root.Get());
	recording.list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	recording.list->SetPipelineState(pipeline.Get());
	recording.list->Dispatch(1, 1, 1);
	// A new descriptor may reinterpret the working allocation. The already
	// recorded dispatch and its future readers must reference the same buffer.
	auto working = EnsureLoadedResourceForPreSkin(device, L"ResourceTypedOutput");
	Require(working && EnsureResourceUavLocked(device, recording.list.Get(), working.Get(), 16, 0, true) &&
		working->uavResource == typed.resource && working->uavFormat == DXGI_FORMAT_UNKNOWN,
		"reuse the written allocation for an equal-width structured view");
	const auto rebound = resolve(L"ResourceTypedOutput", Kind::UnorderedAccessView, 0);
	Require(rebound.resource == typed.resource && rebound.viewFormat == typed.viewFormat &&
		rebound.cpuHandle != typed.cpuHandle, "restore the typed view with a fresh descriptor");
	Require(!EnsureResourceUavLocked(device, recording.list.Get(), working.Get(), 0, 0, true, nullptr,
		DXGI_FORMAT_BC1_UNORM) && working->uavCpu.ptr == rebound.cpuHandle,
		"incompatible formats preserve the previous working view");
	using Values = std::array<float, 8>;
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(Values));
	UINT64 offset = 0;
	for (auto *resource : {typed.resource, structured.resource}) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->CopyBufferRegion(readback.Get(), offset, resource, 16, 16);
		offset += 16;
	}
	Check(recording.list->Close());
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());
	const D3D12_RANGE read{0, sizeof(Values)};
	void *mapped = nullptr;
	Check(readback->Map(0, &read, &mapped));
	Values actual{};
	memcpy(actual.data(), mapped, sizeof(actual));
	const D3D12_RANGE noWrite{};
	readback->Unmap(0, &noWrite);
	Require(actual == Values{2, 4, 6, 8, 4, 5, 6, 7}, "named compute inputs and typed/structured outputs");
}

void TestCapturedTextureRanges()
{
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.MipLevels = 4;
	image.DepthOrArraySize = 18;
	image.SampleDesc.Count = 1;
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
	view.TextureCubeArray = {2, UINT_MAX, 6, UINT_MAX};
	DX12CapturedTextureRange range;
	Require(range.Set(image, view, 7) && range.allocation == 7 && range.firstSubresource == 26 &&
		range.mipCount == 2 && range.sliceCount == 12 && range.sliceStride == 4,
		"cube array captures the remaining complete faces and mips");
	view.TextureCubeArray.NumCubes = 3;
	Require(!range.Set(image, view, 7), "cube array rejects a view ending past the allocation");
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 1, 3, 2, 1};
	Require(range.Set(image, view, 7) && range.firstSubresource == 85 && range.sliceCount == 2,
		"the plane index lies outside all slices of the preceding plane");
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
	uav.Texture2DArray = {1, 3, UINT_MAX, 0};
	Require(!range.OverlapsUav(image, &uav), "another plane does not conflict with the captured SRV");
	uav.Texture2DArray.PlaneSlice = 1;
	Require(range.OverlapsUav(image, &uav), "overlapping mip and array slices in the same plane conflict");
	uav.Texture2DArray.FirstArraySlice = 5;
	Require(!range.OverlapsUav(image, &uav), "adjacent array slices can be read and written independently");
	view.Texture2DArray.MostDetailedMip = 4;
	Require(!range.Set(image, view, 7), "out-of-range base mip is rejected");
	image.MipLevels = 1;
	image.SampleDesc.Count = 4;
	view = DX12DefaultTextureSrv(image);
	Require(view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY && range.Set(image, view, 7) &&
		range.mipCount == 1 && range.sliceCount == 18, "a default multisample array selects each slice");
	image.SampleDesc.Count = 1;
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	image.MipLevels = 4;
	view = DX12DefaultTextureSrv(image);
	Require(view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D && range.Set(image, view, 7) &&
		range.mipCount == 4 && range.sliceCount == 1, "volume depth slices share a subresource for each mip");
}

// An ordinary Dispatch uses a captured array SRV after the selection name is cleared.
// Null game inputs make fallback observable in the output buffer.
void TestCallerCapturedTexture(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3D12RootSignature *graphicsRoot, ID3D12DescriptorHeap *graphicsHeap,
	ID3D12Resource *image, ID3D12Resource *output)
{
	std::vector<unsigned char> code;
	Require(ReadFileBytes(shader.c_str(), &code), "read caller array shader");
	std::ofstream(iniPath) << "[CommandListCaptureImage]\nResourceImage=ref ps-t3\n[ResourceImage]\n"
		"[ShaderOverrideReadImage]\nhash=" << std::hex << DX12ModHashShaderBytecode(code.data(), code.size())
		<< "\nResourceBound=ref ResourceImage\nif resourcebound->width == 4 && ResourceBound->HEIGHT == 4"
		" && ResourceBound->Array == 3 && ResourceBound->MIPS == 3 && ResourceBound->Format == DXGI_FORMAT_R8G8B8A8_UNORM && cs-t1->format == -2\n"
		"cs-t1=ResourceBound\nendif\nResourceBound=null\nif ResourceBound->width == -2 && ResourceImage->height == 4"
		" && ResourceBound->array == -2 && ResourceBound->mips == -2 && ResourceBound->format == -2 && ResourceImage->mips == 3 && cs-t1->format == DXGI_FORMAT_R8G8B8A8_UNORM && cs-t2->format == -2\n"
		"cs-t2=ResourceImage\nendif\n[ResourceBound]\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load caller bindings without a custom compute shader");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 1, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {2, ranges};
	const D3D12_ROOT_SIGNATURE_DESC desc{1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = root.Get();
	pso.CS = {code.data(), code.size()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline)));
	const D3D12_DESCRIPTOR_HEAP_DESC visible{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&visible, IID_PPV_ARGS(&heap)));
	auto slot = heap->GetCPUDescriptorHandleForHeapStart();
	const UINT stride = device->GetDescriptorHandleIncrementSize(visible.Type);
	D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
	nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullSrv.Texture2DArray = {0, 1, 0, 1};
	for (UINT i = 0; i < 2; ++i, slot.ptr += stride)
		wrapped->CreateShaderResourceView(nullptr, &nullSrv, slot);
	D3D12_UNORDERED_ACCESS_VIEW_DESC result{};
	result.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	result.Format = DXGI_FORMAT_R32_UINT;
	result.Buffer.NumElements = 1;
	wrapped->CreateUnorderedAccessView(output, nullptr, &result, slot);
	slot.ptr += stride;
	D3D12_UNORDERED_ACCESS_VIEW_DESC extra{};
	extra.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
	extra.Format = nullSrv.Format;
	extra.Texture2DArray = {1, 1, 1, 0};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto check = [&](bool known, std::optional<UINT> writeMip, UINT expected) {
		extra.Texture2DArray.MipSlice = writeMip.value_or(0);
		wrapped->CreateUnorderedAccessView(writeMip ? image : nullptr, nullptr, &extra, slot);
		List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
		auto *list = recording.list.Get();
		list->SetDescriptorHeaps(1, &graphicsHeap);
		list->SetGraphicsRootSignature(graphicsRoot);
		list->SetGraphicsRootDescriptorTable(0, graphicsHeap->GetGPUDescriptorHandleForHeapStart());
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		DX12ModIaReplacement changes;
		std::vector<DX12PendingResourceViewRequest> pending;
		RunNamedCommandList(device, native, L"CommandListCaptureImage", &changes, &pending);
		D3D12_RESOURCE_BARRIER transition{};
		transition.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
		if (known)
			list->ResourceBarrier(1, &transition);
		ID3D12DescriptorHeap *tables[]{heap.Get()};
		list->SetDescriptorHeaps(1, tables);
		list->SetPipelineState(pipeline.Get());
		list->SetComputeRootSignature(root.Get());
		list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		list->Dispatch(1, 1, 1);
		if (known) {
			std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
			list->ResourceBarrier(1, &transition);
		}
		transition.Transition = {output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &transition);
		list->CopyBufferRegion(readback.Get(), 0, output, 0, sizeof(UINT));
		std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
		list->ResourceBarrier(1, &transition);
		Check(list->Close());
		recording.Submit(queue.Get());
		Drain(device, queue.Get());
		UINT *word = nullptr;
		const D3D12_RANGE bytes{0, sizeof(UINT)}, noWrite{};
		Check(readback->Map(0, &bytes, reinterpret_cast<void **>(&word)));
		const UINT actual = *word;
		readback->Unmap(0, &noWrite);
		if (actual != expected)
			fprintf(stderr, "Caller captured texture known=%d UAV mip=%u: got %08x expected %08x\n", known, writeMip.value_or(UINT_MAX), actual, expected);
		Require(actual == expected, "caller dispatch selects the pinned view only with safe states and inherited UAVs");
	};
	check(false, {}, 0);
	check(true, 1, 0);
	check(true, 0, 0x0d0c0b0a);
	check(true, {}, 0x0d0c0b0a);
}

void TestCapturedComputeTexture(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3D12RootSignature *computeRoot, ID3D12PipelineState *pipeline, ID3D12Resource *gameOutput)
{
	const auto reload = [&](std::string_view overrides = {}, DX12ModLoadReason reason = DX12ModLoadReason::Initial) {
		std::ofstream ini(iniPath);
		ini << "[CommandListCaptureImage]\nResourceImage=ref ps-t3\n[ResourceImage]\n"
			"[ResourcePixels]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n[CustomShaderCaptured]\ncs="
			<< shader.filename().string() << "\nResourceBound=ref ResourceImage\ncs-t1=ResourceBound\ncs-t2=ResourceBound\nResourceBound=null\ncs-u0=ResourcePixels\ndispatch=1,1,1\n" << overrides;
		ini.close();
		Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, reason), "load named game texture configuration");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	reload();
	D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = image.Height = 4;
	image.DepthOrArraySize = image.MipLevels = 3;
	image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	image.SampleDesc.Count = 1;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> texture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));

	const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {1, &range};
	parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_PARAMETER tables[]{parameter, parameter};
	tables[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{2, tables};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> graphicsRoot;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&graphicsRoot)));
	const D3D12_DESCRIPTOR_HEAP_DESC visible{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	const D3D12_DESCRIPTOR_HEAP_DESC targets{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
	ComPtr<ID3D12DescriptorHeap> heap, rtv;
	Check(wrapped->CreateDescriptorHeap(&visible, IID_PPV_ARGS(&heap)));
	Check(wrapped->CreateDescriptorHeap(&targets, IID_PPV_ARGS(&rtv)));
	const UINT stride = device->GetDescriptorHandleIncrementSize(visible.Type);
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = image.Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray = {1, 2, 1, 2};
	view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3);
	auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	wrapped->CreateShaderResourceView(texture.Get(), &view, cpu);
	cpu.ptr += stride;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	wrapped->CreateShaderResourceView(texture.Get(), &view, cpu);

	List old(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), capture(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT),
		fresh(wrapped, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	const auto run = [&](List &commands, const wchar_t *name) {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		return RunNamedCommandList(device, native, name, &result, &pending);
	};
	const auto bindView = [&](List &commands, UINT slot) {
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		commands.list->SetDescriptorHeaps(1, heaps);
		commands.list->SetGraphicsRootSignature(graphicsRoot.Get());
		auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
		gpu.ptr += UINT64(slot) * stride;
		commands.list->SetGraphicsRootDescriptorTable(0, gpu);
		commands.list->SetGraphicsRootDescriptorTable(1, {heap->GetGPUDescriptorHandleForHeapStart().ptr + stride});
	};
	const auto captureView = [&](List &commands, UINT slot) {
		bindView(commands, slot);
		run(commands, L"CommandListCaptureImage");
		const auto found = gLoadedResources.find(L"ResourceImage");
		Require(found != gLoadedResources.end() && found->second.capturedTexture.mipCount,
			"capture the actual graphics root table through the INI ref command");
	};
	const auto prepare = [&](List &commands) {
		commands.list->SetComputeRootSignature(computeRoot);
		commands.list->SetPipelineState(pipeline);
	};
	const auto transition = [&](List &commands, UINT sub, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
		D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Flags = flags;
		barrier.Transition = {texture.Get(), sub, before, after};
		commands.list->ResourceBarrier(1, &barrier);
	};
	const auto dispatch = [&](List &commands) {
		Require(run(commands, L"CustomShaderCaptured"), "dispatch from two overlapping named texture views");
		const auto output = EnsureLoadedResourceForPreSkin(device, L"ResourcePixels");
		Require(output && output->uavResource, "find the named captured-texture output");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output->uavResource, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		commands.list->ResourceBarrier(1, &barrier);
		commands.list->CopyBufferRegion(readback.Get(), 0, output->uavResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		commands.list->ResourceBarrier(1, &barrier);
	};
	constexpr auto copyDst = D3D12_RESOURCE_STATE_COPY_DEST, rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
		ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		copySrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
	constexpr UINT subs[]{4, 5, 7, 8};
	prepare(old);
	captureView(old, 0);
	Require(!run(old, L"CustomShaderCaptured"), "unknown local subresource states suppress dispatch");
	transition(old, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copyDst, rt);
	for (UINT i = 0; i < ARRAYSIZE(subs); ++i) {
		D3D12_RENDER_TARGET_VIEW_DESC target{};
		target.Format = image.Format;
		target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
		target.Texture2DArray = {subs[i] % 3, subs[i] / 3, 1, 0};
		auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += i * device->GetDescriptorHandleIncrementSize(targets.Type);
		wrapped->CreateRenderTargetView(texture.Get(), &target, handle);
		const float color[]{float(i + 1) / 255, 0, float(10 + i) / 255, 1};
		old.list->ClearRenderTargetView(handle, color, 0, nullptr);
	}
	transition(old, 4, rt, ps, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
	Require(!run(old, L"CustomShaderCaptured"), "an unfinished split prevents reading the view");
	transition(old, 4, rt, ps, D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
	transition(old, 5, rt, cs);
	transition(old, 7, rt, copySrc);
	dispatch(old);
	transition(old, 4, ps, rt);
	transition(old, 5, cs, rt);
	transition(old, 7, copySrc, rt);
	transition(old, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, rt, copyDst);
	Check(old.list->Close());

	captureView(capture, 1);
	Check(capture.list->Close());
	prepare(fresh);
	for (UINT sub : {4u, 5u, 7u})
		transition(fresh, sub, copyDst, copySrc);
	Require(!run(fresh, L"CustomShaderCaptured"), "another recording cannot supply the missing fourth subresource");
	transition(fresh, 8, copyDst, copySrc);
	dispatch(fresh);
	for (UINT sub : subs)
		transition(fresh, sub, copySrc, copyDst);
	Check(fresh.list->Close());
	std::ofstream(iniPath) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "retire the recaptured name before any submission");
	DX12ModRefreshRuntimeStateAfterReload();
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	const auto graphics = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), compute = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	const auto replay = [&](List &commands, ID3D12CommandQueue *queue, UINT expected) {
		commands.Submit(queue);
		Drain(device, queue);
		UINT *pixel = nullptr;
		const D3D12_RANGE read{0, sizeof(UINT)}, noWrite{};
		Check(readback->Map(0, &read, reinterpret_cast<void **>(&pixel)));
		const UINT actual = *pixel;
		readback->Unmap(0, &noWrite);
		if (actual != expected)
			fprintf(stderr, "Captured texture GPU value %08x, expected %08x\n", actual, expected);
		Require(actual == expected, "captured mip, slice, and component mapping survive recapture and F10");
	};
	replay(old, graphics.Get(), 0x0d0c0b0a);
	replay(fresh, compute.Get(), 0x04030201);
	replay(old, graphics.Get(), 0x0d0c0b0a);

	TestCallerCapturedTexture(device, wrapped, iniPath, shader, graphicsRoot.Get(), heap.Get(), texture.Get(), gameOutput);

	// Recapture a restricted SRV under the same name, then reload while the list is alive.
	const auto checkAllocation = [&](D3D12_RESOURCE_DIMENSION dimension, DXGI_FORMAT viewFormat, const char *expected) {
		reload(std::string("[CommandListCheckAllocation]\nif ") + expected + "\nhandling=skip\nendif\n");
		auto desc = image;
		desc.Dimension = dimension;
		desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
		desc.Width = 16;
		desc.Height = dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1 : 16;
		desc.DepthOrArraySize = dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ? 12 : 5;
		desc.MipLevels = 4;
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> allocation;
		Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, copyDst, nullptr, IID_PPV_ARGS(&allocation)));
		D3D12_SHADER_RESOURCE_VIEW_DESC restricted{};
		restricted.Format = viewFormat;
		restricted.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
			restricted.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
			restricted.Texture1DArray = {2, 1, 3, 1};
		} else if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
			restricted.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
			restricted.TextureCubeArray = {2, 1, 6, 1};
		} else {
			restricted.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
			restricted.Texture3D = {2, 1};
		}
		wrapped->CreateShaderResourceView(allocation.Get(), &restricted, heap->GetCPUDescriptorHandleForHeapStart());
		List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
		captureView(commands, 0);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
		DX12ModIaReplacement result;
		RunNamedCommandList(device, native, L"CommandListCheckAllocation", &result, nullptr);
		Require(result.skip, "getters use the allocation behind a restricted texture view");
		reload("[CommandListAfterReload]\nif ResourceImage->array == -2 && ResourceImage->mips == -2 && ResourceImage->format == -2\nhandling=skip\nendif\n",
			DX12ModLoadReason::UserReload);
		DX12ModIaReplacement empty;
		RunNamedCommandList(device, native, L"CommandListAfterReload", &empty, nullptr);
		Require(empty.skip, "reloaded empty resource cannot report a retired allocation");
		Check(commands.list->Close());
	};
	checkAllocation(D3D12_RESOURCE_DIMENSION_TEXTURE1D, DXGI_FORMAT_R8G8B8A8_UINT,
		"ResourceImage->array == 5 && ResourceImage->mips == 4 && ResourceImage->format == DXGI_FORMAT_R8G8B8A8_UINT");
	checkAllocation(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
		"ResourceImage->array == 12 && ResourceImage->mips == 4 && ResourceImage->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB");
	checkAllocation(D3D12_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_SNORM,
		"ResourceImage->array == -4 && ResourceImage->mips == 4 && ResourceImage->format == DXGI_FORMAT_R8G8B8A8_SNORM");

	// The game continues to identify this slot by its logical texture while
	// the native descriptor can point to a file or a different game texture.
	ComPtr<ID3D12Resource> logical;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, copyDst, nullptr, IID_PPV_ARGS(&logical)));
	const auto file = iniPath.parent_path() / (shader.stem().wstring() + L"-captured.dds");
	const std::string rule = "[TextureOverrideCarrier]\nhash=c5de0074\nthis=ResourceSource\n[ResourceSource]\n";
	const auto seedLogical = [&] {
		Require(DX12CacheTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(logical.Get()), 0xc5de0074, &image, "audit"),
			"seed only the texture hash for write-time replacement");
	};
	const auto firstSlot = heap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{visible.Type, 2};
	ComPtr<ID3D12DescriptorHeap> staging;
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	const auto stagingSlot = staging->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE savedSlot{stagingSlot.ptr + stride};
	view.Texture2DArray = {0, 1, 0, 1};
	WriteSinglePixelDds(file, 0xff000080);
	reload(rule + "color_space=sRGB\nfilename=" + file.filename().string() + "\n");
	seedLogical();
	wrapped->CreateShaderResourceView(logical.Get(), &view, stagingSlot);
	wrapped->CopyDescriptors(1, &savedSlot, nullptr, 1, &stagingSlot, nullptr, visible.Type);

	List srgb(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), linear(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	WriteSinglePixelDds(file, 0xff0000a0);
	reload(rule + "color_space=Linear\nfilename=" + file.filename().string() + "\n");
	seedLogical();
	// First capture the copied old descriptor *after* its original file was replaced.
	wrapped->CopyDescriptorsSimple(1, firstSlot, savedSlot, visible.Type);
	prepare(srgb);
	captureView(srgb, 0);
	dispatch(srgb);
	Check(srgb.list->Close());
	wrapped->CreateShaderResourceView(logical.Get(), &view, firstSlot);
	prepare(linear);
	captureView(linear, 0);
	dispatch(linear);
	Check(linear.list->Close());

	reload(rule + "[CommandListSelectSource]\nResourceSource=ref ps-t3\n");
	seedLogical();
	List chained(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	bindView(chained, 1);
	run(chained, L"CommandListSelectSource");
	view.Texture2DArray = {1, 2, 1, 2};
	wrapped->CreateShaderResourceView(logical.Get(), &view, firstSlot);
	prepare(chained);
	captureView(chained, 0);
	Require(!run(chained, L"CustomShaderCaptured"), "a game-backed physical replacement still requires observed states");
	transition(chained, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copyDst, copySrc);
	dispatch(chained);
	transition(chained, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copySrc, copyDst);
	Check(chained.list->Close());

	std::filesystem::remove(file);
	reload();
	wrapped->CreateShaderResourceView(nullptr, &view, firstSlot);
	staging.Reset();
	logical.Reset();
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	replay(srgb, graphics.Get(), 0x37373737);
	replay(linear, graphics.Get(), 0xa0a0a0a0);
	replay(chained, graphics.Get(), 0x04030201);
	replay(srgb, graphics.Get(), 0x37373737);

	// PS and VS both declare t3. Capture the PS swizzle, bind it to VS,
	// then overwrite the named source before the nested list reads VS.
	reload("[ResourceSelected]\n[ResourceDefault]\n[CommandListOrderedCapture]\nResourceDefault=ref vs-t3\n"
		"ResourceSelected=ref ps-t3\nvs-t3=ResourceSelected\nps-t3=ResourceDefault\nrun=CommandListOverwriteSource\n"
		"[CommandListOverwriteSource]\nResourceSelected=ref ps-t3\nvs-t3=ResourceMissing unless_null\nResourceImage=ref vs-t3\n"
		"[CommandListClearCapture]\nvs-t3=ResourceImage\nvs-t3=null\nResourceImage=ref vs-t3\n"
		"[CommandListTopLevelVs]\nchecktextureoverride=vs-t3\n[TextureOverrideStageView]\nhash=c5de0076\n"
		"ResourceSelected=ref ps-t3\nvs-t3=ResourceSelected\nrun=CommandListOverwriteSource\n");
	Require(DX12CacheTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(texture.Get()), 0xc5de0076, &image, "audit"),
		"register the vertex texture match");
	view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3);
	wrapped->CreateShaderResourceView(texture.Get(), &view, firstSlot);
	List ordered(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), cleared(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto recordOrdered = [&](List &commands, const wchar_t *section, bool pre, bool empty) {
		prepare(commands);
		bindView(commands, 0);
		if (pre) {
			auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
			DX12ModIaReplacement result;
			DX12CommandListExecutor executor(device, native, {}, {}, &result, nullptr);
			executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {section}, {}}, false);
		} else {
			run(commands, section);
		}
		Require(run(commands, L"CustomShaderCaptured") == empty, "only an empty view can dispatch before observing the game texture state");
		transition(commands, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copyDst, copySrc);
		dispatch(commands);
		transition(commands, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, copySrc, copyDst);
		Check(commands.list->Close());
	};
	recordOrdered(ordered, L"CommandListOrderedCapture", false, false);
	recordOrdered(cleared, L"CommandListClearCapture", false, true);
	List topLevelVs(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordOrdered(topLevelVs, L"CommandListTopLevelVs", true, false);
	// Replace a populated named capture with a null array SRV written by the game.
	D3D12_SHADER_RESOURCE_VIEW_DESC empty = view;
	empty.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	empty.Texture2DArray = {0, 1, 0, 1};
	wrapped->CreateShaderResourceView(nullptr, &empty, firstSlot);
	List nativeNull(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recordOrdered(nativeNull, L"CommandListCaptureImage", false, true);
	reload();
	replay(nativeNull, graphics.Get(), 0);
	replay(topLevelVs, graphics.Get(), 0x0d0c0b0a);
	replay(ordered, graphics.Get(), 0x0d0c0b0a);
	replay(cleared, graphics.Get(), 0);
	replay(ordered, graphics.Get(), 0x0d0c0b0a);

	// A copy uses all physical subresources and creates a fresh SRV. A reference
	// keeps the narrower PS view, including its channel mapping.
	wrapped->CreateShaderResourceView(texture.Get(), &view, firstSlot);
	constexpr UINT all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	const std::string copyRules = "[CommandListSnapshot]\nResourceImage=copy ps-t3\n"
		"[CommandListCopyAssigned]\nvs-t3=ResourceImage\nResourceImage=copy vs-t3\n"
		"vs-t3=null\nResourceImage=copy vs-t3 unless_null\n";
	std::ofstream(iniPath) << "[ResourceImage]\n[ResourceOperand]\n[CommandListCopyVertex]\n"
		"ResourceOperand=ref vs-t3\nResourceImage=ResourceOperand\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load graphics-only copy configuration");
	DX12ModRefreshRuntimeStateAfterReload();
	List graphicsOnly(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	bindView(graphicsOnly, 0);
	transition(graphicsOnly, all, copyDst, copySrc);
	auto *onlyList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(graphicsOnly.list.Get()));
	const auto *onlyState = DX12CommandListRuntime::GetStatePtrFast(onlyList);
	D3D12_RESOURCE_DIMENSION onlyDimension{};
	const auto allocation = DX12TrackedResourceGeneration(DX12WrapperRuntimeUtils::UnwrapResource(texture.Get()), onlyDimension);
	D3D12_RESOURCE_STATES onlySourceState{};
	Require(onlyState && onlyState->capturedTextureStates.Find(allocation, 0, onlySourceState) && onlySourceState == copySrc,
		"a graphics-only INI tracks explicit source barriers without enabling custom compute");
	run(graphicsOnly, L"CommandListCopyVertex");
	const auto only = gLoadedResources.find(L"ResourceImage");
	Require(only != gLoadedResources.end() && only->second.primaryTextureView &&
		only->second.primaryTextureView->resource.Get() != DX12WrapperRuntimeUtils::UnwrapResource(texture.Get()),
		"a VS copy without a custom CS owns an independent texture");
	transition(graphicsOnly, all, copySrc, copyDst);
	Check(graphicsOnly.list->Close());

	reload(copyRules);
	List producer(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), observer(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	prepare(producer);
	captureView(producer, 0);
	const auto original = gLoadedResources.at(L"ResourceImage").primaryTextureView;
	const auto paint = [&](UINT base) {
		for (UINT sub = 0; sub < UINT(image.DepthOrArraySize) * image.MipLevels; ++sub) {
			D3D12_RENDER_TARGET_VIEW_DESC target{};
			target.Format = image.Format;
			target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			target.Texture2DArray = {sub % image.MipLevels, sub / image.MipLevels, 1, 0};
			const auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
			wrapped->CreateRenderTargetView(texture.Get(), &target, handle);
			const float color[]{float(base + sub) / 255, 0, float(base + 20 + sub) / 255, 1};
			producer.list->ClearRenderTargetView(handle, color, 0, nullptr);
		}
	};
	transition(producer, all, copyDst, rt);
	paint(1);
	ComPtr<ID3D12GraphicsCommandList4> pass;
	Check(producer.list.As(&pass));
	pass->BeginRenderPass(0, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
	run(producer, L"CommandListSnapshot");
	pass->EndRenderPass();
	Require(gLoadedResources.at(L"ResourceImage").primaryTextureView == original,
		"a native render pass preserves the old destination");
	// Subresource zero is outside the narrow SRV and is still part of CopyResource.
	transition(producer, 0, rt, ps, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
	run(producer, L"CommandListSnapshot");
	Require(gLoadedResources.at(L"ResourceImage").primaryTextureView == original,
		"a split pending outside the source view preserves the previous destination");
	transition(producer, 0, rt, ps, D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
	transition(producer, 4, rt, copySrc);
	run(producer, L"CommandListSnapshot");
	const auto firstCopyId = gLoadedResources.at(L"ResourceImage").primaryTextureView->identity;
	Require(firstCopyId != original->identity, "copy the mixed-state mip chain");
	run(producer, L"CommandListCopyAssigned");
	const auto &secondCopy = gLoadedResources.at(L"ResourceImage").primaryTextureView;
	Require(secondCopy && secondCopy->identity != firstCopyId, "copy the assigned VS texture before an optional null source");
	transition(producer, 0, ps, rt);
	transition(producer, 4, copySrc, rt);
	paint(50);
	dispatch(producer);
	transition(producer, all, rt, copyDst);
	Check(producer.list->Close());

	prepare(observer);
	captureView(observer, 0);
	transition(observer, all, copyDst, copySrc);
	dispatch(observer);
	transition(observer, all, copySrc, copyDst);
	Check(observer.list->Close());
	reload();
	graphicsOnly.Submit(graphics.Get());
	Drain(device, graphics.Get());
	replay(producer, graphics.Get(), 0x05040201);
	replay(observer, graphics.Get(), 0x4e4d4b4a);
	replay(producer, graphics.Get(), 0x05040201);
}

#include "texture_ring_pool.inc"
#include "texture_fifo_pool.inc"
#include "native_index_region.inc"

void TestRecordedFileTexture(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3D12RootSignature *root, ID3D12PipelineState *pipeline)
{
	const auto file = iniPath.parent_path() / (shader.stem().wstring() + L".dds");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	const auto record = [&](List &commands, UINT pixel, const char *colorSpace, bool scanPng) {
		WriteSinglePixelDds(file, pixel);
		{
			std::ofstream ini(iniPath);
			ini << "[System]\nforce_detect_color_space=" << (scanPng ? "1 + 1" : "invalid_flag")
				<< "\n[ResourceAutomatic]\n[ResourceFileIn]\ntype=Texture2D\nfilename=" << file.filename().string()
				<< "\ncolor_space=" << colorSpace
				<< "\n[ResourceFileOut]\ntype=RWBuffer\nformat=R32_UINT\narray=1\n[CustomShaderReadFile]\ncs="
				<< shader.filename().string() << "\ncs-t1=ResourceFileIn\ncs-u0=ResourceFileOut\ndispatch=1,1,1\n";
		}
		bool warnings = false;
		Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, &warnings), "reload named DDS input");
		Require(gModResources.at(L"ResourceAutomatic").colorSpace == (scanPng ?
			Bunny::TextureColorSpace::ScanPng : Bunny::TextureColorSpace::Automatic) && (scanPng || warnings),
			"evaluate the global PNG option on reload and warn on an invalid expression");
		DX12ModRefreshRuntimeStateAfterReload();
		auto *list = commands.list.Get();
		list->SetPipelineState(pipeline);
		list->SetComputeRootSignature(root);
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		Require(RunNamedCommandList(device, list, L"CustomShaderReadFile", &result, &pending), "bind the Mod DDS without a game SRV");
		const auto output = EnsureLoadedResourceForPreSkin(device, L"ResourceFileOut");
		Require(output && output->uavResource, "read the named texture result");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output->uavResource, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		list->CopyBufferRegion(readback.Get(), 0, output->uavResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
		Check(list->Close());
	};
	List old(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), fresh(wrapped, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	record(old, 0x80000080, "linear", true);
	record(fresh, 0x80008000, "sRGB", false);
	std::filesystem::remove(file);
	std::ofstream(iniPath) << "[Constants]\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "retire both named texture generations before submitting");
	DX12ModRefreshRuntimeStateAfterReload();
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	const auto graphics = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), compute = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_COMPUTE);
	const auto replay = [&](List &commands, ID3D12CommandQueue *queue, UINT expected) {
		commands.Submit(queue);
		Drain(device, queue);
		UINT *pixel = nullptr;
		const D3D12_RANGE read{0, sizeof(UINT)}, noWrite{};
		Check(readback->Map(0, &read, reinterpret_cast<void **>(&pixel)));
		const UINT actual = *pixel;
		readback->Unmap(0, &noWrite);
		Require(actual == expected, "each recorded command list retains its own DDS after F10");
	};
	replay(old, graphics.Get(), 0x80000080);
	replay(fresh, compute.Get(), 0x80003700);
	replay(old, graphics.Get(), 0x80000080);
}

void TestInheritedSrvArray(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	const std::filesystem::path &shader, ID3DBlob *gameShader, ID3D12Resource *gameOutput)
{
	using Vector = std::array<float, 4>;
	{
		std::ofstream ini(iniPath);
		ini << "[ResourceSrvOut]\ntype=RWStructuredBuffer\nstride=16\narray=1\n[CustomShaderSrvArray]\ncs="
			<< shader.filename().string() << "\ncs-u0=ResourceSrvOut\ndispatch=1,1,1\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load the independent SRV array");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 2, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}};
	const D3D12_DESCRIPTOR_RANGE samplerRange{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 4, 0, 0};
	D3D12_ROOT_PARAMETER parameters[6]{};
	parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[5].DescriptorTable = {1, &samplerRange};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {ARRAYSIZE(ranges), ranges};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	for (UINT i = 2; i < 5; ++i) {
		parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		parameters[i].Descriptor.ShaderRegister = i + 3;
	}
	const D3D12_ROOT_SIGNATURE_DESC desc{ARRAYSIZE(parameters), parameters};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	pipelineDesc.CS = {gameShader->GetBufferPointer(), gameShader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const UINT stride = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const SIZE_T cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
	const D3D12_CPU_DESCRIPTOR_HANDLE firstSlot{cpu + 3 * stride}, secondSlot{cpu + 4 * stride}, textureSlot{cpu + 5 * stride};
	D3D12_SHADER_RESOURCE_VIEW_DESC bufferView{};
	bufferView.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bufferView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bufferView.Buffer = {1, 1, sizeof(Vector)};
	const Vector a{1, 2, 3, 4}, b{10, 20, 30, 40}, texel{3, 4, 5, 6};
	const auto upload = Buffer(wrapped, D3D12_HEAP_TYPE_UPLOAD, 768);
	void *bytes = nullptr;
	Check(upload->Map(0, nullptr, &bytes));
	memcpy(static_cast<char *>(bytes) + 16, a.data(), 16);
	memcpy(static_cast<char *>(bytes) + 32, b.data(), 16);
	memcpy(static_cast<char *>(bytes) + 512, texel.data(), 16);
	upload->Unmap(0, nullptr);
	wrapped->CreateShaderResourceView(upload.Get(), &bufferView, firstSlot);
	DescriptorRecord recorded;
	Require(DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(firstSlot.ptr, heapDesc.Type, &recorded) &&
		recorded.viewResourceGeneration, "the game SRV records its resource generation");
	ComPtr<ID3D12Resource> obsolete;
	obsolete.Attach(DX12AcquireTrackedViewResource(recorded.resource, recorded.viewResourceGeneration + 1));
	Require(!obsolete, "a recycled native address cannot acquire a different resource generation");
	bufferView.Buffer.FirstElement = 2;
	wrapped->CreateShaderResourceView(upload.Get(), &bufferView, secondSlot);
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = image.Height = image.DepthOrArraySize = image.MipLevels = 2;
	image.SampleDesc.Count = 1;
	image.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
	props.CreationNodeMask = props.VisibleNodeMask = 1;
	ComPtr<ID3D12Resource> texture;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
	D3D12_SHADER_RESOURCE_VIEW_DESC textureView{};
	textureView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	textureView.Format = image.Format;
	textureView.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3);
	textureView.Texture2DArray = {1, 1, 1, 1};
	wrapped->CreateShaderResourceView(texture.Get(), &textureView, textureSlot);
	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = recording.list.Get();
	D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	dst.SubresourceIndex = 3;
	D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	src.PlacedFootprint = {512, {image.Format, 1, 1, 1, 256}};
	list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	D3D12_RESOURCE_BARRIER transition{};
	transition.Transition = {texture.Get(), 3, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
	list->ResourceBarrier(1, &transition);
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	const D3D12_DESCRIPTOR_HEAP_DESC samplerHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> samplerHeap;
	Check(wrapped->CreateDescriptorHeap(&samplerHeapDesc, IID_PPV_ARGS(&samplerHeap)));
	ID3D12DescriptorHeap *heaps[]{heap.Get(), samplerHeap.Get()};
	list->SetDescriptorHeaps(2, heaps);
	list->SetComputeRootDescriptorTable(5, samplerHeap->GetGPUDescriptorHandleForHeapStart());
	list->SetComputeRootDescriptorTable(0, {heap->GetGPUDescriptorHandleForHeapStart().ptr + 2 * stride});
	list->SetComputeRootUnorderedAccessView(1, gameOutput->GetGPUVirtualAddress());
	const auto dispatch = [&] {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, list, L"CustomShaderSrvArray", &result, &pending);
	};
	auto output = EnsureLoadedResourceForPreSkin(device, L"ResourceSrvOut");
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	Require(output && EnsureResourceUavLocked(device, native, output.Get(), 16, 0, true, nullptr, DXGI_FORMAT_UNKNOWN), "create the mod output UAV");
	ComPtr<ID3D12Resource> modOutput = output->uavResource;
	list->SetComputeRootShaderResourceView(3, upload->GetGPUVirtualAddress());
	list->SetComputeRootShaderResourceView(4, upload->GetGPUVirtualAddress() + 32);
	Require(!dispatch(), "an unset game root SRV cannot be inherited");
	auto bufferDesc = upload->GetDesc();
	bufferDesc.Width = 70;
	ComPtr<ID3D12Resource> unknown;
	Check(wrapped->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &bufferDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&unknown)));
	list->SetComputeRootShaderResourceView(2, unknown->GetGPUVirtualAddress() + 16);
	Require(dispatch(), "an unobserved default-heap non-whole-element root SRV is copied in-state via Root SRV blit");
	list->SetComputeRootShaderResourceView(2, unknown->GetGPUVirtualAddress() + 64);
	Require(!dispatch(), "six trailing bytes cannot supply one twelve-byte structure");
	list->SetComputeRootShaderResourceView(2, modOutput->GetGPUVirtualAddress());
	Require(!dispatch(), "reject a game root SRV that aliases the independent UAV");
	list->SetComputeRootShaderResourceView(2, upload->GetGPUVirtualAddress() + 16);
	bufferView.Buffer.FirstElement = 0;
	wrapped->CreateShaderResourceView(modOutput.Get(), &bufferView, secondSlot);
	Require(!dispatch(), "reject a game SRV that aliases the independent UAV");
	bufferView.Buffer.FirstElement = 2;
	wrapped->CreateShaderResourceView(upload.Get(), &bufferView, secondSlot);
	Require(dispatch(), "inherit both structured SRVs and a swizzled single-slice mip view");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 32);
	const auto capture = [&](ID3D12Resource *resource, UINT offset) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		list->CopyBufferRegion(readback.Get(), offset, resource, 0, sizeof(Vector));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	};
	capture(modOutput.Get(), 0);
	list->Dispatch(1, 1, 1);
	capture(gameOutput, 16);
	std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
	list->ResourceBarrier(1, &transition);
	Check(list->Close());
	{
		std::ofstream ini(iniPath);
		ini << "[Constants]\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload after recording the inherited SRV array");
	DX12ModRefreshRuntimeStateAfterReload();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto replay = [&](const Vector &expected, float gameW = 4) {
		ID3D12CommandList *batch[]{list};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		const D3D12_RANGE read{0, 32}, noWrite{};
		void *mapped = nullptr;
		Check(readback->Map(0, &read, &mapped));
		std::array<Vector, 2> values{};
		memcpy(values.data(), mapped, sizeof(values));
		readback->Unmap(0, &noWrite);
		Require(values[0] == expected && values[1] == Vector{1, 2, 3, gameW}, "read the latest game SRVs and restore the original game table after F10");
	};
	// First populate the volatile sampler after Close and F10.
	const auto samplerSlot = samplerHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = FLT_MAX;
	wrapped->CreateSampler(&sampler, samplerSlot);
	replay({137, 157, 177, 201});
	// Both the copied root's contents and its original game address survive replay.
	Check(upload->Map(0, nullptr, &bytes));
	const float changed = 7;
	memcpy(static_cast<char *>(bytes) + 28, &changed, sizeof(changed));
	upload->Unmap(0, nullptr);
	sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
	wrapped->CreateSampler(&sampler, samplerSlot);
	replay({137, 157, 177, 201}, 7); // Only the game dispatch runs.
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	wrapped->CreateSampler(&sampler, samplerSlot);
	replay({140, 160, 180, 207}, 7);
	Check(upload->Map(0, nullptr, &bytes));
	memcpy(static_cast<char *>(bytes) + 28, &a[3], sizeof(float));
	upload->Unmap(0, nullptr);
	bufferView.Buffer.FirstElement = 0;
	wrapped->CreateShaderResourceView(nullptr, &bufferView, secondSlot);
	replay({117, 117, 117, 121});
	wrapped->CreateShaderResourceView(modOutput.Get(), &bufferView, secondSlot);
	replay({117, 117, 117, 121});
	bufferView.Buffer.FirstElement = 1;
	wrapped->CreateShaderResourceView(upload.Get(), &bufferView, secondSlot);
	replay({119, 121, 123, 129});
	// Seed the hash lookup for this isolated fixture. The wrapper still loads
	// real DDS files and writes and copies the native descriptors used by WARP.
	const auto replacementPath = iniPath.parent_path() / (iniPath.stem().wstring() + L"-replacement.dds");
	const auto replace = [&](uint32_t pixel) {
		WriteSinglePixelDds(replacementPath, pixel);
		{
			std::ofstream ini(iniPath);
			ini << "[TextureOverrideGameImage]\nhash=c5deb001\nmatch_width=999\nthis=ResourceGameImage\n"
				"[TextureOverrideDimensionGameImage]\nmatch_width=1\nthis=ResourceGameImage\n"
				"[ResourceGameImage]\ncolor_space=sRGB\nfilename=" << replacementPath.filename().string() << "\n";
		}
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload a static texture replacement");
		DX12ModRefreshRuntimeStateAfterReload();
		Require(DX12HasStaticTextureReplacements() && !DX12StaticTextureReplacementAllDescriptorOverridesStatic(),
			"a hash replacement can patch a descriptor while a dimension rule still needs a draw-time check");
		Require(DX12CacheTextureHash(DX12WrapperRuntimeUtils::UnwrapResource(texture.Get()), 0xc5deb001, &image, "audit"), "publish the fixture texture hash");
	};
	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{heapDesc.Type, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	ComPtr<ID3D12DescriptorHeap> staging;
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	const auto srcSlot = staging->GetCPUDescriptorHandleForHeapStart();
	textureView.Texture2DArray = {0, 1, 0, 1};
	replace(0xff0000ff);
	wrapped->CreateShaderResourceView(texture.Get(), &textureView, srcSlot);
	const D3D12_CPU_DESCRIPTOR_HANDLE savedRed{srcSlot.ptr + stride};
	wrapped->CopyDescriptors(1, &savedRed, nullptr, 1, &srcSlot, nullptr, heapDesc.Type);
	wrapped->CopyDescriptorsSimple(1, textureSlot, savedRed, heapDesc.Type);
	D3D12_SHADER_RESOURCE_VIEW_DESC flat{};
	flat.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	flat.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	flat.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	flat.Texture2D.MipLevels = 1;
	auto sameFlat = flat;
	memset(reinterpret_cast<char *>(&sameFlat.Texture2D) + sizeof(sameFlat.Texture2D), 0xa5,
		sizeof(sameFlat) - offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Texture2D) - sizeof(sameFlat.Texture2D));
	Require(DX12DrawTextureSrvViewUtils::HashSrvDesc(flat) == DX12DrawTextureSrvViewUtils::HashSrvDesc(sameFlat),
		"unused SRV union bytes do not allocate another physical view");
	std::weak_ptr<const DX12TextureView> oldView;
	{
		DescriptorRecord copied;
		Require(DX12DescriptorHeapShadowUtils::ReadDescriptorFromSlot(textureSlot.ptr, heapDesc.Type, &copied) &&
			copied.staticReplacement && copied.resource == DX12WrapperRuntimeUtils::UnwrapResource(texture.Get()),
			"the copied game SRV retains its physical DDS and original logical identity");
		Require(copied.staticReplacement->resource->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
			copied.staticReplacement->desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
			"the static array SRV preserves the file color space over a linear game view");
		oldView = copied.staticReplacement;
	}
	replace(0xffff0000);
	wrapped->CreateShaderResourceView(nullptr, &textureView, srcSlot);
	for (LONG frame = 0; frame <= RetiredLoadedResourcePresentDelay; ++frame)
		DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	RetireExpiredLoadedResources();
	// First encounter the red view after F10 and after its loader cache retired.
	replay({115, 117, 120, 124});
	wrapped->CreateShaderResourceView(texture.Get(), &textureView, srcSlot);
	wrapped->CopyDescriptorsSimple(1, textureSlot, srcSlot, heapDesc.Type);
	wrapped->CreateShaderResourceView(nullptr, &textureView, srcSlot);
	replay({114, 117, 121, 124});
	wrapped->CopyDescriptors(1, &textureSlot, nullptr, 1, &savedRed, nullptr, heapDesc.Type);
	replay({115, 117, 120, 124});
	wrapped->CreateShaderResourceView(nullptr, &textureView, savedRed);
	wrapped->CreateShaderResourceView(texture.Get(), &textureView, textureSlot);
	replay({114, 117, 121, 124});
	RetireExpiredLoadedResources();
	Require(oldView.expired(), "release the retired DDS view after its last descriptor is overwritten");
	Require(output->uavResource == modOutput.Get(), "a live reader still accesses its original resource generation");
	textureView.Texture2DArray = {1, 1, 1, 1};
	wrapped->CreateShaderResourceView(texture.Get(), &textureView, textureSlot);
	// The one-slice DDS cannot provide slice 1. The original game view survives.
	replay({119, 121, 123, 129});
	wrapped->CreateShaderResourceView(nullptr, &textureView, textureSlot);
	std::filesystem::remove(replacementPath);
}

void TestRecordedInlineConstants(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &path,
	const std::filesystem::path &shader, ID3DBlob *gameShader, ID3D12Resource *gameOutput)
{
	{
		std::ofstream ini(path);
		ini << "[ResourceInlineOut]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[CustomShaderInlineArray]\ncs=" << shader.filename().string() <<
			"\ncs-u0=ResourceInlineOut\ndispatch=1,1,1\n";
	}
	const auto reload = [&] {
		Require(DX12ModRuntimeLoad(path.c_str()), "reload independent inline constants");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	reload();
	D3D12_ROOT_PARAMETER parameters[4]{};
	parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[3].Constants = {9, 0, 1};
	parameters[0].ParameterType = parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[0].Constants = {2, 0, 4};
	parameters[1].Constants = {3, 0, 4};
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	const D3D12_ROOT_SIGNATURE_DESC layout{ARRAYSIZE(parameters), parameters};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	desc.CS = {gameShader->GetBufferPointer(), gameShader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
	List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = recording.list.Get();
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootUnorderedAccessView(2, gameOutput->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstant(3, 0, 0);
	using Vector = std::array<float, 4>;
	const Vector a{1, 2, 3, 4}, b{10, 20, 30, 40};
	list->SetComputeRoot32BitConstants(0, 4, a.data(), 0);
	list->SetComputeRoot32BitConstants(1, 4, b.data(), 0);
	const auto dispatch = [&] {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, list, L"CustomShaderInlineArray", &result, &pending);
	};
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 4 * sizeof(Vector));
	const auto capture = [&](ID3D12Resource *resource, UINT index) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		list->CopyBufferRegion(readback.Get(), index * sizeof(Vector), resource, 0, sizeof(Vector));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	};
	Require(dispatch(), "inherit both inline elements of the reflected array");
	const auto firstOutput = EnsureLoadedResourceForPreSkin(device, L"ResourceInlineOut");
	Require(firstOutput && firstOutput->uavResource, "capture the first inline result");
	capture(firstOutput->uavResource, 0);
	const float seven = 7;
	list->SetComputeRoot32BitConstants(0, 1, &seven, 2);
	Require(dispatch(), "capture the changed lane in a second immutable inline window");
	capture(firstOutput->uavResource, 1);
	const auto disabled = std::filesystem::path(path).replace_extension(L".disabled.ini");
	{
		std::ofstream ini(disabled);
		ini << "[Constants]\n";
	}
	Require(DX12ModRuntimeLoad(disabled.c_str()), "disable independent compute while the game changes another inline slot");
	std::filesystem::remove(disabled);
	DX12ModRefreshRuntimeStateAfterReload();
	const float nine = 9;
	list->SetComputeRoot32BitConstants(3, 1, &nine, 0);
	reload();
	list->SetComputeRoot32BitConstants(1, 4, b.data(), 0);
	list->SetComputeRoot32BitConstants(0, 1, a.data(), 0);
	list->SetComputeRoot32BitConstants(0, 1, &seven, 2);
	list->SetComputeRoot32BitConstants(0, 1, a.data() + 3, 3);
	Require(!dispatch(), "avoid inheriting a word observed only before F10");
	list->SetComputeRoot32BitConstants(0, 1, a.data() + 1, 1);
	Require(!dispatch(), "wait for the unrelated game inline root after a gap in tracking");
	list->SetComputeRoot32BitConstants(3, 1, &nine, 0);
	Require(dispatch(), "observing the game roots again permits an independent dispatch after F10");
	const auto nextOutput = EnsureLoadedResourceForPreSkin(device, L"ResourceInlineOut");
	Require(nextOutput && nextOutput->uavResource, "allocate reloaded inline result");
	capture(nextOutput->uavResource, 2);
	list->Dispatch(1, 1, 1);
	capture(gameOutput, 3);
	Check(list->Close());
	reload();
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const std::array<Vector, 4> expected{{{21, 42, 63, 84}, {21, 42, 67, 84}, {21, 42, 67, 84}, {20, 31, 46, 53}}};
	for (UINT submission = 0; submission < 2; ++submission) {
		recording.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, sizeof(expected)}, noWrite{};
		void *data = nullptr;
		Check(readback->Map(0, &range, &data));
		const bool matches = std::memcmp(data, expected.data(), sizeof(expected)) == 0;
		readback->Unmap(0, &noWrite);
		Require(matches, "replay immutable per-dispatch constants and restore the game's original inline arguments");
	}
}

#include "inherited_compute_uavs.inc"
#include "inherited_compute_counters.inc"

#include "named_buffer_dump.inc"
#include "graphics_buffer_store.inc"
#include "bound_buffer_store.inc"
#include "named_buffer_store.inc"
#include "named_indirect_dispatch.inc"
#include "bound_srv_formats.inc"
#include "named_texture_copies.inc"

#include "resource_setting_expressions.inc"

void TestNamedResourceExtents(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &path)
{
	using Vm = MigotoCommandVmUtils;
	const auto child = path.parent_path() / (path.stem().wstring() + L"-extents.ini");
	const auto file = path.parent_path() / (path.stem().wstring() + L"-extents.dds");
	WriteSinglePixelDds(file, 0xff00ff00);
	std::ofstream(child) << "namespace=Extent-Mod\n[ResourceLocal]\nwidth=0\nheight=7\narray=0\nmips=5\n[ResourceEmpty]\n"
		"[ResourceBufferDeclared]\ntype=Buffer\nformat=R32_UINT\nmatch_format=R16_UINT\ndata=01000000\narray=7\nmips=0\n"
		"[ResourceDeclaredNegative]\narray=-5\n"
		"[ResourceBufferAlias]\nformat=-1\n[ResourceFormatCopy]\n[ResourceUntyped]\ntype=Buffer\nstride=4\ndata=01000000\n"
		"[ResourceFormatDeclared]\nformat=DXGI_FORMAT_R32_FLOAT\n[ResourceFormatView]\nformat=R8G8B8A8_UINT\n"
		"[ResourceUnknownEmpty]\nformat=unknown\nmatch_format=UNKNOWN\n"
		"[ResourceBadMatch]\noriginal_format=R16_UINT\nmatch_format=bogus\nmatch_format=R32_UINT\n"
		"[ResourceBlankMatch]\noriginal_format=R16_UINT\nmatch_format=\nmatch_format=R32_UINT\n"
		"[ResourceMatchCopy]\n[ResourceMatchRetained]\n[ResourceLegacyMatch]\noriginal_format=DXGI_FORMAT_R32_UINT\n"
		"[ResourceBuffer]\ntype=Buffer\nformat=R32_UINT\ndata=01000000\n[ResourceCopyTarget]\n[CommandListCheckDimensions]\nResourceFormatView=ref ResourceBufferDeclared\n"
		"ResourceMatchCopy=copy ResourceBufferDeclared\nResourceMatchRetained=ref ResourceBufferDeclared\n"
		"ResourceMatchRetained=null\nResourceMatchRetained=copy ResourceEmpty unless_null\n"
		"ResourceFormatCopy=copy ResourceBuffer\nif ResourceFormatCopy->format == DXGI_FORMAT_R32_UINT\n"
		"ResourceFormatCopy=copy ResourceUntyped\nif ResourceFormatCopy->format == -1\nResourceBufferAlias=ref ResourceBufferDeclared\nResourceCopyTarget=ref ResourceBuffer\nResourceCopyTarget=copy ResourceUnavailable\nif ResourceCopyTarget->width == -2 && ResourceLocal->width == 0 && ResourceLocal->height == 7"
		" && Resource\\Extent-Mod\\Local->width == 0 && Resource-wide->height == 8"
		" && ResourceCopyTarget->array == -2 && ResourceCopyTarget->mips == -2 && ResourceCopyTarget->format == -2"
		" && ResourceBufferAlias->format == DXGI_FORMAT_R32_UINT && ResourceUntyped->format == -1"
		" && ResourceFormatDeclared->format == DXGI_FORMAT_R32_FLOAT && ResourceFormatView->format == DXGI_FORMAT_R8G8B8A8_UINT && ResourceFormatView->width == -4"
		" && ResourceUnknownEmpty->format == -2 && null->format == -2"
		" && ResourceBuffer->size == 4 && ResourceBufferAlias->size == 28 && ResourceFormatCopy->size == 4"
		" && ResourceGlobal->size == -3 && ResourceEmpty->size == -2 && ResourceCopyTarget->size == -2 && null->size == -2"
		" && ResourceBufferDeclared->stride == 4 && ResourceUntyped->stride == 4 && ResourceBufferAlias->stride == 4"
		" && ResourceFormatDeclared->stride == 4 && ResourceGlobal->stride == -3 && ResourceEmpty->stride == -2 && null->stride == -2"
		" && ResourceMatchCopy->getmatchformat == DXGI_FORMAT_R16_UINT && ResourceMatchRetained->originalformat == DXGI_FORMAT_R16_UINT"
		" && ResourceBufferAlias->getmatchformat == DXGI_FORMAT_R16_UINT && ResourceLegacyMatch->originalformat == DXGI_FORMAT_R32_UINT"
		" && ResourceBadMatch->getmatchformat == -1 && ResourceBlankMatch->originalformat == -1 && ResourceUnknownEmpty->getmatchformat == 0"
		" && ps-t0->getmatchformat == -1 && cs-cb0->originalformat == -1 && null->originalformat == -1 && o0->getmatchformat == -1"
		" && ResourceLocal->Array == 0 && ResourceLocal->Mips == 5 && ResourceEmpty->array == -2"
		" && ResourceBufferDeclared->array == 7 && ResourceBufferDeclared->mips == 0 && ResourceDeclaredNegative->array == -5"
		" && ResourceBufferAlias->array == -4 && ResourceBufferAlias->mips == -4 && null->mips == -2"
		" && ResourceGlobal->width == 1 && ResourceGlobal->height == 1 && ResourceGlobal->array == 1 && ResourceGlobal->mips == 1"
		" && ResourceGlobal->format == DXGI_FORMAT_R8G8B8A8_UNORM"
		" && ResourceBuffer->width == -4 && ResourceBuffer->height == -4 && null->height == -2\n"
		"handling=skip\nendif\nendif\nendif\n";
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(commands.list.Get()));
	const auto check = [&](const std::string &fileName, bool expectMatch, DX12ModLoadReason reason = DX12ModLoadReason::UserReload) {
		std::ofstream(path) << "[Include]\ninclude=" << child.filename().string() <<
			"\n[ResourceLocal]\nwidth=55\nheight=44\n[Resource-wide]\nheight=8\n[ResourceGlobal]\narray=-1\nmips=-1\nformat=UNKNOWN\nmatch_format=57\ncolor_space=Linear\nfilename=" << fileName <<
			"\n"
			"[ResourceMatchPinned]\noriginal_format=R32_FLOAT\n[ResourceMatchCopyTexture]\nmatch_format=R32_UINT\n"
			"[ResourceMatchLimited]\nmax_copies_per_frame=1\n[ResourceMatchMissing]\nfilename=missing-format.dds\n"
			"[ResourceMatchOther]\nmatch_format=R8G8_UNORM\nfilename=" << fileName << "\n"
			"[CommandListTextureMeta]\nResourceMatchPinned=ref ResourceGlobal\nResourceMatchLimited=ref ResourceGlobal\n"
			"ResourceMatchCopyTexture=copy ResourceMatchPinned\nResourceGlobal=null\n"
			"ResourceMatchLimited=ref ResourceMatchOther\nResourceMatchPinned=ref ResourceMatchMissing unless_null\n"
			"if ResourceMatchPinned->getmatchformat == 57 && ResourceMatchCopyTexture->originalformat == 57 && ResourceMatchLimited->getmatchformat == 57\nhandling=skip\nendif\n"
			"[CommandListExtentRoot]\nrun=CommandList\\Extent-Mod\\CheckDimensions\n"
			"[CommandListBadExtent]\nif ResourceUndeclared->width == -2\nhandling=skip\nendif\n";
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, reason), "load resource getter scopes");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12ModIaReplacement result;
		RunNamedCommandList(device, native, L"CommandListExtentRoot", &result, nullptr);
		Require(result.skip == expectMatch, "named getters honor namespace, backing resource, reload, and explicit zero");
		DX12CommandListExecutor formatCheck(device, native, {}, {}, &result);
		Require(formatCheck.mVm.Evaluate(L"ResourceGlobal->format", L"Extent-Mod") ==
			(expectMatch ? static_cast<float>(DXGI_FORMAT_R8G8B8A8_UNORM) : ResourcePropertyResult::RESOURCE_NOT_FOUND),
			"UNKNOWN uses the DDS view format and a missing file loses its former format on reload");
		DX12ModIaReplacement bad;
		RunNamedCommandList(device, native, L"CommandListBadExtent", &bad, nullptr);
		Require(!bad.skip, "an undeclared resource section is an invalid operand, not an empty resource");
		Require(formatCheck.mVm.Evaluate(L"ResourceMatchPinned->originalformat") == static_cast<float>(DXGI_FORMAT_R32_FLOAT),
			"reload restores matching metadata even after the previous reference was cleared");
		if (expectMatch) {
			DX12ModIaReplacement transfer;
			RunNamedCommandList(device, native, L"CommandListTextureMeta", &transfer, nullptr);
			Require(transfer.skip, "a texture ref and a distinct allocation copy preserve format across source clear and missing source");
		}
	};
	check(file.filename().string(), true, DX12ModLoadReason::Initial);
	check("absent-extent.dds", false);
	check(file.filename().string(), true);
	DX12IaHashState ia{};
	DX12ModIaReplacement result;
	DX12CommandListExecutor executor(device, native, ia, {}, &result);
	auto &vm = executor.mVm;
	const auto samples = GetExpressionRandomSampleCount();
	const std::wstring expression = L"ResourceLocalOnly->width + random(1)";
	Require(vm.Evaluate(expression, L"Extent-Mod") == 0 && GetExpressionRandomSampleCount() == samples,
		"an undeclared resource invalidates the entire expression before either operand runs");
	std::ofstream(child, std::ios::app) << "[ResourceLocalOnly]\nwidth=7\n";
	check(file.filename().string(), true);
	Require(vm.Evaluate(expression, L"MissingScope") == 0 && GetExpressionRandomSampleCount() == samples,
		"adding a local declaration does not bind an identically spelled getter in another namespace");
	const double bound = vm.Evaluate(expression, L"Extent-Mod");
	Require(bound >= 7 && bound <= 8 && GetExpressionRandomSampleCount() == samples + 1 &&
		vm.Evaluate(L"ResourceEmpty->width", L"Extent-Mod") == ResourcePropertyResult::RESOURCE_NOT_FOUND,
		"the cached expression binds to this namespace and distinguishes a declared empty resource");
	const Vm::ExpressionContext runtime;
	Require(Vm::ExpressionParser::ValidSyntax(L"ps-t3->height", runtime), "pixel SRV height is a runtime expression");
	for (const auto *malformed : {L"ResourceLocal->", L"ResourceLocal->widthx", L"ResourceLocal->width->height",
			L"$var->width", L"ps-t3->heights", L"ResourceLocal-> height", L"ResourceLocal->mip", L"ResourceLocal->arrays",
			L"ResourceLocal->array->mips", L"ps-t0->arrays", L"ResourceLocal->formats", L"cs-t128->format", L"xs-t0->format", L"ps-t0->formatxx"})
		Require(!Vm::ExpressionParser::ValidSyntax(malformed, runtime), "reject malformed or unsupported resource getters");
	Vm::ExpressionContext unscoped;
	unscoped.iniEvaluation = Vm::IniEvaluation::Setting;
	Require(!Vm::ExpressionParser::ValidSyntax(L"ResourceLocal->width", unscoped),
		"resource dimensions cannot be read in static INI settings");
	const std::wstring levels = L"ResourceLocalOnly->array + ResourceLocalOnly->mips + random(1)";
	Require(vm.Evaluate(levels, L"MissingScope") == 0 && GetExpressionRandomSampleCount() == samples + 1,
		"undeclared array and mip getters fail before taking a sample");
	std::ofstream(child, std::ios::app) << "array=3\nmips=9\n"
		<< "[ResourceDrawSlot]\nalias_scope=draw\n"
		<< "[CommandListBindDrawSlot]\nResourceDrawSlot = ref ResourceLocalOnly\n"
		<< "[CommandListClearDrawSlot]\nResourceDrawSlot = null\n";
	check(file.filename().string(), true);
	const double rebound = vm.Evaluate(levels, L"Extent-Mod");
	Require(rebound >= 12 && rebound <= 13 && GetExpressionRandomSampleCount() == samples + 2,
		"cached array and mip getters use the reloaded declaration in its own scope");
	{
		DX12ModIaReplacement resA, resB;
		DX12CommandListExecutor execA(device, native, ia, {}, &resA);
		DX12CommandListExecutor execB(device, native, ia, {}, &resB);
		execA.SetExecutionMode(true, true);
		execB.SetExecutionMode(true, true);
		const auto snap = CommandExecutionRuntimeSnapshotTlsRef();
		Require(snap != nullptr, "runtime snapshot loaded for draw-scoped alias test");
		const auto bindIt = snap->commandLists.find(L"CommandList\\Extent-Mod\\BindDrawSlot");
		const auto clearIt = snap->commandLists.find(L"CommandList\\Extent-Mod\\ClearDrawSlot");
		Require(bindIt != snap->commandLists.end() && clearIt != snap->commandLists.end(),
			"draw-scoped alias test command lists exist in snapshot");
		Require(execA.mVm.Evaluate(L"ResourceDrawSlot->width", L"Extent-Mod") == ResourcePropertyResult::RESOURCE_NOT_FOUND,
			"unset draw-scoped alias reports RESOURCE_NOT_FOUND");
		Require(execA.RunCommandList(*bindIt->second, 0, false, nullptr, false),
			"draw-scoped alias bind command list runs");
		Require(execA.mVm.Evaluate(L"ResourceDrawSlot->width", L"Extent-Mod") == 7,
			"draw-scoped alias resolves target property within the same executor");
		Require(execB.mVm.Evaluate(L"ResourceDrawSlot->width", L"Extent-Mod") == ResourcePropertyResult::RESOURCE_NOT_FOUND,
			"draw-scoped alias stays isolated from concurrent or subsequent executors");
		Require(gResourceAliases.Resolve(L"Resource\\Extent-Mod\\DrawSlot") == L"Resource\\Extent-Mod\\DrawSlot",
			"draw-scoped alias never mutates global gResourceAliases");
		Require(execA.RunCommandList(*clearIt->second, 0, false, nullptr, false) &&
			execA.mVm.Evaluate(L"ResourceDrawSlot->width", L"Extent-Mod") == ResourcePropertyResult::RESOURCE_NOT_FOUND,
			"clearing a draw-scoped alias resets it back to RESOURCE_NOT_FOUND");
	}
	const std::wstring format = L"ResourceFormatFresh->format + random(1)";
	const auto beforeFormat = GetExpressionRandomSampleCount();
	Require(vm.Evaluate(L"random(1) + ResourceUnboundMatch->getmatchformat", L"Extent-Mod") == 0 &&
		GetExpressionRandomSampleCount() == beforeFormat, "an undeclared metadata target rejects the expression before sampling");
	Require(vm.Evaluate(format, L"Extent-Mod") == 0 && GetExpressionRandomSampleCount() == beforeFormat,
		"undeclared format getter invalidates the expression before sampling");
	std::ofstream(child, std::ios::app) << "[ResourceFormatFresh]\nformat=DXGI_FORMAT_16\n";
	check(file.filename().string(), true);
	const double typed = vm.Evaluate(format, L"Extent-Mod");
	Require(typed >= 16 && typed <= 17 && GetExpressionRandomSampleCount() == beforeFormat + 1,
		"F10 binds a cached format getter to the new declaration");
	std::filesystem::remove(child);
	std::filesystem::remove(file);
	std::filesystem::remove(path);
}

template<class Fixture>
void WithComputeTestFixture(ID3D12Device *device, Fixture fixture)
{
	const auto directory = CreateAuditFixtureDirectory(L"compute-fixture-", "create isolated compute fixture");
	const auto cleanup = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path *)>(
		&directory, [](const std::filesystem::path *path) {
			std::error_code error;
			std::filesystem::remove_all(*path, error);
		});
	const auto path = directory / L"fixture.ini";
	ComPtr<ID3D12Device> wrapped = device;
	void *object = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &object), "wrap the compute fixture device");
	wrapped.Attach(static_cast<ID3D12Device*>(object));
	constexpr char code[] = "[numthreads(1,1,1)] void main() {}";
	ComPtr<ID3DBlob> compiled, serialized;
	Check(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &compiled, nullptr));
	const D3D12_ROOT_SIGNATURE_DESC empty{};
	Check(D3D12SerializeRootSignature(&empty, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	pipelineDesc.CS = {compiled->GetBufferPointer(), compiled->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
	fixture(device, wrapped.Get(), path, pipelineDesc.pRootSignature, pipeline.Get(),
		DX12ModHashShaderBytecode(pipelineDesc.CS.pShaderBytecode, pipelineDesc.CS.BytecodeLength));
}

void TestComputeUavCopyAndPool(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &iniPath,
	ID3D12RootSignature *root, ID3D12PipelineState *pipeline)
{
	const auto shader = iniPath.parent_path() / (iniPath.stem().wstring() + L"-shapekey.hlsl");
	std::ofstream(shader) <<
		"Texture1D<float4> IniParams : register(t120);\n"
		"Buffer<uint4> deltaBuf : register(t0);\n"
		"RWBuffer<uint4> outBuf : register(u5);\n"
		"[numthreads(1,1,1)] void main() {\n"
		"    uint w = (uint)round(IniParams[0].x);\n"
		"    outBuf[0] += deltaBuf[0] * w;\n"
		"}\n";
	const std::string config =
		"[Constants]\nglobal $weight=1\n"
		"[ResourceShapeBase]\ntype=Buffer\nformat=R32G32B32A32_UINT\nstride=16\ndata=R32_UINT 1 2 3 4\n"
		"[ResourceShapeDelta]\ntype=Buffer\nformat=R32G32B32A32_UINT\nstride=16\ndata=R32_UINT 10 20 30 40\n"
		"[ResourceShapeOut]\n"
		"[ResourceShapeAlias]\n"
		"[CustomShaderShapeKey]\n"
		"cs=" + shader.filename().string() + "\n"
		"x=$weight\n"
		"cs-u5=copy ResourceShapeBase\n"
		"cs-t0=ResourceShapeDelta\n"
		"dispatch=1,1,1\n"
		"ResourceShapeOut=copy cs-u5\n"
		"cs-u5=null\n"
		"[CommandListRunShape]\n"
		"run=CustomShaderShapeKey\n"
		"ResourceShapeAlias=ref ResourceShapeOut\n"
		"vb0=ResourceShapeAlias\n";
	std::ofstream(iniPath) << config;
	Require(DX12ModRuntimeLoad(iniPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"load shape-key UAV copy and pool fixture");
	DX12ModRefreshRuntimeStateAfterReload();

	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 16);
	const auto runFrame = [&](float weight, D3D12_GPU_VIRTUAL_ADDRESS &outVa, std::array<UINT, 4> &outValues) {
		MigotoCommandVmUtils::SetGlobal(L"$weight", weight);
		List recording(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
		recording.list->SetPipelineState(pipeline);
		recording.list->SetComputeRootSignature(root);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
		DX12ModIaReplacement replacement{};
		std::vector<DX12PendingResourceViewRequest> pending;
		Require(RunNamedCommandList(device, native, L"CommandListRunShape", &replacement, &pending),
			"run ShapeKey custom compute with cs-u5=copy and Resource=copy cs-u5");
		Require(!replacement.vertexBuffers.empty() && replacement.vertexBufferStartSlot == 0 &&
			replacement.vertexBuffers[0].BufferLocation != 0 && replacement.vertexBuffers[0].SizeInBytes == 16,
			"aliased cs-u5 copy binds cleanly as VB0");
		outVa = replacement.vertexBuffers[0].BufferLocation;
		ID3D12Resource *vbRes = nullptr;
		for (auto *retained : replacement.retainedResources) {
			if (retained && retained->GetGPUVirtualAddress() == outVa) {
				vbRes = retained;
				break;
			}
		}
		Require(vbRes != nullptr, "locate retained pooled VB0 output buffer");
		auto *rawVb = DX12WrapperRuntimeUtils::UnwrapResource(vbRes);
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Transition = {rawVb, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &toCopy);
		recording.list->CopyBufferRegion(readback.Get(), 0, rawVb, 0, 16);
		std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
		recording.list->ResourceBarrier(1, &toCopy);
		Check(recording.list->Close());
		DX12UploadChannelWaitOnQueue(queue.Get());
		recording.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, 16}, noWrite{};
		void *mapped = nullptr;
		Check(readback->Map(0, &range, &mapped));
		memcpy(outValues.data(), mapped, 16);
		readback->Unmap(0, &noWrite);
	};

	D3D12_GPU_VIRTUAL_ADDRESS va1 = 0, va2 = 0;
	std::array<UINT, 4> frame1{}, frame2{};
	runFrame(1.0f, va1, frame1);
	const std::array<UINT, 4> expected1{11, 22, 33, 44};
	Require(frame1 == expected1, "frame 1 cs-u5=copy computes base + 1*delta");

	DX12RuntimeState::IncrementPresentCount(DX12RuntimeState::BeginPresent());
	runFrame(2.0f, va2, frame2);
	const std::array<UINT, 4> expected2{21, 42, 63, 84};
	Require(frame2 == expected2, "frame 2 cs-u5=copy resets from base without accumulating frame 1 delta");
	Require(va1 == va2, "repeated buffer copy reuses pooled GPU buffer across frames without reallocation");
	std::filesystem::remove(shader);
}

void TestCustomComputeCommands(ID3D12Device *device)
{
	const auto compile = [](std::string_view source, const char *profile = "cs_5_0") {
		ComPtr<ID3DBlob> code;
		Check(D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr,
			"main", profile, 0, 0, &code, nullptr));
		return code;
	};
	const auto prefix = L"custom-compute-" + std::to_wstring(GetCurrentProcessId());
	const auto path = std::filesystem::current_path() / (prefix + L".ini");
	const auto first = std::filesystem::current_path() / (prefix + L"-a.cso");
	const auto second = std::filesystem::current_path() / (prefix + L"-b.cso");
	const auto textureWrite = std::filesystem::current_path() / (prefix + L"-texture-write.cso");
	const auto textureRead = std::filesystem::current_path() / (prefix + L"-texture-read.cso");
	const auto constantArray = std::filesystem::current_path() / (prefix + L"-constants.cso");
	const auto writeShader = [&](const std::filesystem::path &file, std::string_view source, const char *profile = "cs_5_0") {
		const auto code = compile(source, profile);
		std::ofstream output(file, std::ios::binary);
		output.write(static_cast<const char *>(code->GetBufferPointer()), code->GetBufferSize());
	};
	writeShader(first, "Texture1D<float4> params : register(t120); Buffer<float4> src : register(t0);"
		"RWBuffer<float4> work : register(u0);"
		"[numthreads(1,1,1)] void main() { work[0] = src[0] + params[87]; }");
	writeShader(second, "Buffer<float4> src : register(t0); RWStructuredBuffer<float4> outbuf : register(u0);"
		"[numthreads(1,1,1)] void main() { outbuf[0] = src[0] * 3; }");
	writeShader(constantArray, "struct Values { float4 head; float4 pad[14]; float4 tail; };"
		"ConstantBuffer<Values> blocks[2] : register(b2); RWStructuredBuffer<float4> dst : register(u0);"
		"[numthreads(1,1,1)] void main() { dst[0] = blocks[0].head + blocks[0].tail + 2 * blocks[1].head + blocks[1].tail; }",
		"cs_5_1");
	writeShader(textureWrite, "RWTexture2D<uint> flat : register(u0); RWTexture2DArray<uint4> layers : register(u2);"
		"[numthreads(2,1,2)] void main(uint3 thread : SV_DispatchThreadID) {"
		" if (thread.z == 0) flat[thread.xy] = thread.x + 30;"
		" layers[thread] = uint4(thread.x, thread.z, 11 + thread.x * 10 + thread.z, 0); }");
	writeShader(textureRead, "Texture2D<uint> flat : register(t20); Texture2DArray<uint4> layers : register(t21);"
		"RWStructuredBuffer<float4> outbuf : register(u0);"
		"[numthreads(1,1,1)] void main() {"
		" outbuf[0] = float4(flat.Load(int3(0,0,0)), flat.Load(int3(1,0,0)),"
		" layers.Load(int4(0,0,1,0)).z, layers.Load(int4(1,0,0,0)).z); }");
	{
		std::ofstream ini(path);
		ini << "[ResourceComputeInput]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\n"
			"data=0000803F000000400000404000008040\n"
			"[ResourceVertexSnapshot]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\n"
			"[ResourceComputeWork]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[ResourceComputeWriteView]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\n"
			"[ResourceComputeSnapshot]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\n"
			"[ResourceComputeSnapshotAlias]\n"
			"[ResourceComputeOutput]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[ResourceCBResult]\ntype=RWStructuredBuffer\nstride=16\narray=16\n"
			"[CustomShaderConstantArray]\ncs=" << constantArray.filename().string() <<
			"\ncs-cb2=ResourceComputeInput\ncs-cb3=ResourceComputeOutput\ncs-u0=ResourceCBResult\ndispatch=1,1,1\n"
			"[CustomShaderInheritedArray]\ncs=" << constantArray.filename().string() <<
			"\ncs-u0=ResourceCBResult\ndispatch=1,1,1\n"
			"[ResourceNativeOutput]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=1\n"
			"[ResourceRegionInput]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\ndata=R32_FLOAT 1 2 3 4 5 6 7 8 9 10 11 12\n"
			"[ResourceRegionGpu]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=3\n"
			"[ResourceRegionSlice]\n[ResourceRegionSaved]\n[ResourceRegionAlias]\n"
			"[ResourceRegionOut]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[CustomShaderReadRegion]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceRegionSlice\ncs-u0=ResourceRegionOut\ndispatch=1,1,1\n"
			"[CommandListRegionCpu]\nlocal $start=8\nResourceRegionAlias=ref ResourceRegionInput\n"
			"ResourceRegionSaved=copy ResourceRegionAlias->Region(($start*2)+0.75, 16.5)\n"
			"ResourceRegionAlias=null\nResourceRegionSlice=ResourceRegionSaved->Region(0,16)\n"
			"if ResourceRegionSlice->size == 16\nrun=CustomShaderReadRegion\nendif\n"
			"[CommandListRegionGpu]\nclear=ResourceRegionGpu 9 8 7 6\n"
			"ResourceRegionSlice=copy ResourceRegionGpu->region(16,16)\nclear=ResourceRegionGpu 1 1 1 1\n"
			"ResourceRegionSlice=copy ResourceRegionGpu->region(48,16)\n"
			"ResourceRegionSlice=copy ResourceRegionGpu->region(-1,16)\n"
			"ResourceRegionSlice=copy ResourceRegionGpu->region(0,0)\n"
			"ResourceRegionSlice=copy ResourceRegionGpu->region(inf,16)\n"
			"ResourceRegionSlice=copy ResourceEmpty->region(0,16)\nrun=CustomShaderReadRegion\n"
			"[CommandListRegionTail]\nResourceRegionSlice=copy ResourceRegionInput->region(32,96)\n"
			"if ResourceRegionSlice->size == 48\nrun=CustomShaderReadRegion\nendif\n"
			"[ResourceNativeSlice]\ntype=Buffer\nformat=R32G32_FLOAT\n"
			"[CustomShaderReadNativeSlice]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceNativeSlice\ncs-u0=ResourceRegionOut\ndispatch=1,1,1\n"
			"[CommandListRegionNative0]\nResourceNativeSlice=copy ResourceRegionInput->region(16,8)\n"
			"ResourceNativeSlice=copy vb0->Region(4,8)\nrun=CustomShaderReadNativeSlice\n"
			"[CommandListRegionNative31]\nResourceNativeSlice=copy ResourceRegionInput->region(16,8)\n"
			"ResourceNativeSlice=copy VB31->Region(4,8)\nrun=CustomShaderReadNativeSlice\n"
			"[ShaderOverrideObserveNativeVb]\nhash=173947dd0123abcd\n"
			"run=CommandListRegionNative0\nrun=CommandListRegionNative31\n"
			"[CommandListComputePair]\nResourceVertexSnapshot=copy vb0\nResourceComputeWriteView=ref ResourceComputeWork\n"
			"x87=0.5\ny87=2\nz87=3\nw87=4\nrun=CustomShaderComputeA\n"
			"ResourceComputeSnapshot=copy ResourceComputeWork\n"
			"ResourceComputeSnapshot=copy ResourceDoesNotExist unless_null\n"
			"ResourceComputeSnapshotAlias=ref ResourceComputeSnapshot\n"
			"x87=50\nrun=CustomShaderComputeA\nrun=CustomShaderComputeB\n"
			"[CustomShaderComputeA]\ncs=" << first.filename().string() <<
			"\ncs-t0=ref ResourceVertexSnapshot\ncs-u0=ref ResourceComputeWriteView\n"
			"dispatch=1+0.75,1,1\ncs-t0=null\ncs-u0=null\n"
			"[CustomShaderComputeB]\ncs=" << second.filename().string() <<
			"\nif ResourceComputeSnapshotAlias->format == DXGI_FORMAT_R32G32B32A32_FLOAT\n"
			"cs-t0=ref ResourceComputeSnapshotAlias\nendif\ncs-u0=ref ResourceComputeOutput\ndispatch=1,1,1\n"
			"[CustomShaderComputeMissing]\nmax_executions_per_frame=1\n$missing_attempts=$missing_attempts+1\ncs=" << second.filename().string() <<
			"\ncs-t0=ref ResourceNeverDeclared\ncs-u0=ref ResourceComputeOutput\ndispatch=1,1,1\n"
			"[ResourceClearFloat]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\narray=2\ncompute_scope=recording\n"
			"[ResourceClearOut]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[ResourceClearInvalidStride]\ntype=RWStructuredBuffer\nstride=3\narray=4\ncompute_scope=recording\n"
			"[ResourceClearBound]\ntype=Buffer\nformat=R32G32B32A32_UINT\narray=2\n"
			"bind_flags=\nbind_flags=shader_resource  Unordered_Access\nbind_flags=shader_resource\n"
			"[ResourceClearBoundWords]\ntype=StructuredBuffer\nstride=16\narray=2\nbind_flags=unknown unordered_access bad\n"
			"[ResourceWriteAlias]\ntype=RWStructuredBuffer\nstride=16\nbind_flags=unordered_access\n"
			"[ResourceMixedTarget]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\narray=1\nbind_flags=unordered_access\n"
			"[ResourceMixedAlias]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\narray=1\nbind_flags=unordered_access\n"
			"[ResourceMixedResult]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[ResourceMissingAlias]\ntype=Buffer\nformat=R32G32B32A32_FLOAT\narray=1\nbind_flags=unordered_access\n"
			"[ResourceEmptyTyped]\ntype=Buffer\nformat=R32_UINT\nbyte_width=0\n"
			"[ResourceShortTyped]\ntype=Buffer\nformat=R32_UINT\ndata=04000000\n"
			"[CommandListMissingAlias]\nResourceMissingAlias=ref ResourceMixedTarget\n"
			"ResourceMissingAlias=ref ResourceMissingAlias\nResourceMissingAlias=copy ResourceDoesNotExist\n"
			"if ResourceMissingAlias->size == -2\nhandling=skip\nendif\n"
			"ResourceMissingAlias=copy ResourceLockedScoped\nResourceMissingAlias=copy ResourceShortTyped\nResourceMissingAlias=copy ResourceEmptyTyped unless_null\n"
			"ResourceMissingAlias=ref ResourceEmptyTyped unless_null\nclear=ResourceMissingAlias 4 3 2 1\n"
			"ResourceMissingAlias=copy ResourceEmptyTyped\nclear=ResourceMissingAlias 23\n"
			"[CustomShaderReadMixed]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceMixedAlias\ncs-u0=ResourceMixedResult\ndispatch=1,1,1\n"
			"[CommandListMixedBinding]\nResourceMixedAlias=ref ResourceMixedTarget\ncs-u3=ResourceMixedAlias\n"
			"ResourceMixedAlias=ref ResourceLockedWork\ncs-u4=ResourceMixedAlias\n"
			"ResourceMixedAlias=copy recording ResourceComputeInput\nResourceMixedAlias=ref ResourceMixedAlias\n"
			"ResourceMixedAlias=copy recording ResourceMixedAlias\nclear=ResourceMixedAlias 23\ncs-u5=ResourceMixedAlias\n"
			"ResourceMixedAlias=copy ResourceDoesNotExist unless_null\nrun=CustomShaderReadMixed\n"
			"if compute_dispatch_succeeded\nhandling=skip\nendif\n"
			"[ResourceLockedWork]\ntype=RWStructuredBuffer\nstride=16\narray=1\nbind_flags=shader_resource\n"
			"[ResourceLockedScoped]\ntype=RWStructuredBuffer\nstride=16\narray=1\ncompute_scope=recording\nbind_flags=shader_resource\n"
			"[CustomShaderCheckWrite]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceComputeInput\ncs-u0=ResourceWriteAlias\ndispatch=1,1,1\n"
			"[CommandListCheckWrite]\nResourceWriteAlias=ref ResourceClearBoundWords\nrun=CustomShaderCheckWrite\n"
			"if compute_dispatch_succeeded\nResourceWriteAlias=ref ResourceLockedWork\nrun=CustomShaderCheckWrite\n"
			"if !compute_dispatch_succeeded\nResourceWriteAlias=ref ResourceLockedScoped\nrun=CustomShaderCheckWrite\n"
			"if !compute_dispatch_succeeded\nhandling=skip\nendif\nendif\nendif\n"
			"[ResourceClearReadOnly]\ntype=Buffer\nformat=R32_UINT\narray=4\nbind_flags=shader_resource\nbind_flags=unordered_access\n"
			"[ResourceClearUnknownFlag]\ntype=StructuredBuffer\nstride=16\narray=1\nbind_flags=unordered_access_bad\n"
			"[CommandListRejectClear]\nclear=ResourceClearInvalidStride 9\nclear=ResourceComputeInput 9\n"
			"clear=ResourceClearReadOnly 9\nclear=ResourceClearUnknownFlag 9\n"
			"clear=ResourceLockedWork 9\nclear=ResourceLockedScoped 9\n"
			"[ResourceClearWords]\ntype=RWStructuredBuffer\nstride=16\narray=2\nbind_flags=unknown\n"
			"[ResourceClearInt]\ntype=RWBuffer\nformat=R32G32B32A32_UINT\narray=2\n"
			"[ResourceClearAlias]\n"
			"[CommandListClearBuffers]\nResourceClearAlias=ref ResourceClearFloat\n"
			"clear=ResourceClearBound int 5 6 7 8\nclear=ResourceClearBoundWords 0x7abcdef0\n"
			"clear=ResourceClearAlias 2.5 -3 4\nrun=CustomShaderReadClear\n"
			"clear=ResourceClearWords 0xf1234567 0xffffffff\nclear=ResourceClearInt int 7.75 13 0XFEDCBA98\n"
			"if 0\nclear=ResourceClearInt\nendif\nclear=ResourceUnknown\nclear=ResourceComputeInput 3\n"
			"clear=ResourceClearInt 1 2 3 4 5\n"
			"[CommandListClearZero]\nclear=ResourceClearInt\n"
			"[CustomShaderReadClear]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceClearFloat\ncs-u0=ResourceClearOut\ndispatch=1,1,1\n"
			"[ResourceScopedScratch]\ntype=RWBuffer\nformat=R32G32B32A32_FLOAT\nbyte_width=16\narray=4\ncompute_scope=recording\n"
			"[ResourceScopedVertices]\ntype=RWStructuredBuffer\nstride=16\narray=4\nbyte_width=16\ncompute_scope=recording\n"
			"[CustomShaderScopedScratch]\ncs=" << first.filename().string() <<
			"\ncompute_ini_params=local\nlocal $prepared_value=0.25\nif $prepared_value == 0.25\nx87=$prepared_value\n"
			"else\nx87=99\nendif\nx87=x87+0.25\nw86=2\ny87=w86\nz87=3\npost y87=9\n"
			"cs-t0=ResourceComputeInput\ncs-u0=ResourceScopedScratch\ndispatch=1,1,1\n"
			"[CustomShaderScopedVertices]\ncs=" << second.filename().string() <<
			"\ncs-t0=ResourceScopedScratch\ncs-u0=ResourceScopedVertices\nif cs-t0->size == 16 && cs-t0->stride == -1\ndispatch=1,1,1\nendif\n"
			"[CommandListComputeScoped]\nx87=70\ny87=71\nz87=72\nw87=73\nrun=CustomShaderScopedScratch\n"
			"if compute_dispatch_succeeded && ResourceScopedScratch->size == 16 && x87 == 70 && y87 == 71 && z87 == 72 && w87 == 73\nrun=CustomShaderScopedVertices\n"
			"if compute_dispatch_succeeded && ResourceScopedVertices->size == 16\n"
			"vb0=ref ResourceScopedVertices\nhandling=skip\ndraw=1,0\nendif\nendif\n"
			"[CommandListComputeScopedMissing]\nrun=CustomShaderScopedVertices\n"
			"if compute_dispatch_succeeded\nhandling=skip\nvb0=ResourceScopedVertices\nendif\n"
			"[ResourceComputeImage]\ntype=RWTexture2D\nwidth=1+1\nheight=2-1\nformat=R32_UINT\ncompute_scope=recording\n"
			"[ResourceComputeLayers]\ntype=RWTexture2DArray\nwidth=1+1\nheight=2-1\narray=1+1\n"
			"format=R32G32B32A32_UINT\ncompute_scope=recording\n"
			"[ResourceComputeImageAlias]\n"
			"[ResourceTextureVertices]\ntype=RWStructuredBuffer\nstride=16\narray=1\ncompute_scope=recording\n"
			"[CustomShaderTextureWrite]\ncs=" << textureWrite.filename().string() <<
			"\ncs-u0=ResourceComputeImage\ncs-u2=ResourceComputeLayers\ndispatch=1,1,1\n"
			"[CustomShaderTextureWrongDimension]\ncs=" << textureWrite.filename().string() <<
			"\ncs-u0=ResourceComputeLayers\ncs-u2=ResourceComputeLayers\ndispatch=1,1,1\n"
			"[CustomShaderTextureRead]\ncs=" << textureRead.filename().string() <<
			"\ncs-t20=ref ResourceComputeImageAlias unless_null\ncs-t21=ResourceComputeLayers unless_null\ncs-t21=ResourceMissing unless_null\n"
			"cs-u0=ResourceTextureVertices\ndispatch=1,1,1\n"
			"[CommandListComputeTextures]\nResourceComputeImageAlias=ref ResourceComputeImage\n"
			"run=CustomShaderTextureWrite\nrun=CustomShaderTextureWrite\nrun=CustomShaderTextureRead\n"
			"if compute_dispatch_succeeded && ResourceComputeImageAlias->width == 2 && ResourceComputeImageAlias->height == 1"
			" && ResourceComputeImageAlias->array == 1 && ResourceComputeImageAlias->mips == 1 && ResourceComputeLayers->mips == 1"
			" && ResourceComputeImageAlias->format == DXGI_FORMAT_R32_UINT && ResourceTextureVertices->format == -1"
			" && ResourceTextureVertices->array == 1 && ResourceTextureVertices->mips == -4"
			" && ResourceTextureVertices->width == -4 && ResourceTextureVertices->height == -4\n"
			"vb0=ResourceTextureVertices\nhandling=skip\nendif\n"
			"[CommandListComputeTextureMissing]\nrun=CustomShaderTextureRead\n"
			"if compute_dispatch_succeeded\nhandling=skip\nendif\n"
			"[CommandListComputeTextureWrongDimension]\nrun=CustomShaderTextureWrongDimension\n"
			"if compute_dispatch_succeeded\nhandling=skip\nendif\n";
	}
	const bool loaded = DX12ModRuntimeLoad(path.c_str());
	std::filesystem::remove(path);
	Require(loaded, "load the custom compute command tree");
	DX12ModRefreshRuntimeStateAfterReload();

	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "wrap compute test device");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *nativeList = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	const D3D12_DESCRIPTOR_RANGE ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 2, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}};
	D3D12_ROOT_PARAMETER parameters[2]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {ARRAYSIZE(ranges), ranges};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[1].Constants = {0, 0, 4};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{2, parameters};
	ComPtr<ID3DBlob> serialized;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> trackedRoot;
	Check(wrapped->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&trackedRoot)));
	ComPtr<ID3D12RootSignature> nativeRoot = DX12WrapperRuntimeUtils::UnwrapRootSignature(trackedRoot.Get());
	const auto nativeCode = compile(
		"cbuffer Bias : register(b0) { float4 bias; }; Buffer<float4> src : register(t0);"
		"RWBuffer<float4> outbuf : register(u0); [numthreads(1,1,1)] void main() { outbuf[0] = src[0] + bias; }");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = nativeRoot.Get();
	pipelineDesc.CS = {nativeCode->GetBufferPointer(), nativeCode->GetBufferSize()};
	ComPtr<ID3D12PipelineState> nativePipeline;
	Check(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&nativePipeline)));
	// The next recording writes only the last word first. Old validity bits
	// must not make the other words appear restorable to custom shaders.
	const std::array previousBias{1u, 2u, 3u, 4u};
	recording.list->SetComputeRootSignature(nativeRoot.Get());
	recording.list->SetComputeRoot32BitConstants(1, 4, previousBias.data(), 0);
	Check(recording.list->Close());
	Check(recording.allocator->Reset());
	Check(recording.list->Reset(recording.allocator.Get(), nullptr));
	recording.list->SetComputeRootSignature(nativeRoot.Get());
	recording.list->SetComputeRoot32BitConstant(1, 17, 3);
	const auto *partial = DX12CommandListRuntime::GetStatePtrFast(nativeList);
	Require(partial && partial->computeRootConstants[1].maxSet == 4 &&
		!partial->computeRootConstants[1].valueValid[0] && !partial->computeRootConstants[1].valueValid[1] &&
		!partial->computeRootConstants[1].valueValid[2] && partial->computeRootConstants[1].valueValid[3] &&
		partial->computeRootConstants[1].values[3] == 17, "partial root constants after command-list reset");
	auto input = EnsureLoadedResourceForPreSkin(device, L"ResourceComputeInput");
	auto nativeOutput = EnsureLoadedResourceForPreSkin(device, L"ResourceNativeOutput");
	Require(input && EnsureResourceSrvLocked(device, input.Get(), 0, 0, input->format) &&
		nativeOutput && EnsureResourceUavLocked(device, nativeList, nativeOutput.Get(), 0, 0, true, nullptr,
		nativeOutput->format), "build original compute descriptors");
	// These two buffers belong to the simulated game and outlive its submitted commands.
	const ComPtr<ID3D12Resource> gameInput = input->resource;
	const ComPtr<ID3D12Resource> gameOutput = nativeOutput->uavResource;
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> nativeHeap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&nativeHeap)));
	auto cpu = nativeHeap->GetCPUDescriptorHandleForHeapStart();
	const UINT stride = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	cpu.ptr += stride;
	device->CopyDescriptorsSimple(1, cpu, input->srvCpu, heapDesc.Type);
	cpu.ptr += device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	device->CopyDescriptorsSimple(1, cpu, nativeOutput->uavCpu, heapDesc.Type);
	const D3D12_CPU_DESCRIPTOR_HANDLE b2{cpu.ptr + stride}, b3{cpu.ptr + 2 * stride};
	wrapped->CreateConstantBufferView(nullptr, b2);
	wrapped->CreateConstantBufferView(nullptr, b3);
	const D3D12_GPU_DESCRIPTOR_HANDLE tableStart{nativeHeap->GetGPUDescriptorHandleForHeapStart().ptr + stride};
	ID3D12DescriptorHeap *heaps[]{nativeHeap.Get()};
	recording.list->SetDescriptorHeaps(1, heaps);
	recording.list->SetComputeRootSignature(nativeRoot.Get());
	recording.list->SetComputeRootDescriptorTable(0, tableStart);
	recording.list->SetPipelineState(nativePipeline.Get());
	const std::array bias{10.f, 20.f, 30.f, 40.f};
	recording.list->SetComputeRoot32BitConstants(1, 4, bias.data(), 0);

	const auto *tracked = DX12CommandListRuntime::GetStatePtrFast(nativeList);
	if (!tracked || tracked->pipelineState != nativePipeline.Get() || tracked->computeRootSignature != nativeRoot.Get() ||
		!tracked->computeRootTables[0].valid || !tracked->computeRootConstants[1].valid)
		fprintf(stderr, "state=%p pso=%p expected=%p root=%p expected=%p table=%d constants=%d flags=%llx\n",
			tracked, tracked ? tracked->pipelineState : nullptr, nativePipeline.Get(),
			tracked ? tracked->computeRootSignature : nullptr, nativeRoot.Get(),
			tracked && tracked->computeRootTables[0].valid, tracked && tracked->computeRootConstants[1].valid,
			static_cast<unsigned long long>(DX12HotPathState::HookWorkFlags));
	Require(tracked && tracked->pipelineState == nativePipeline.Get() && tracked->computeRootSignature == nativeRoot.Get() &&
		tracked->computeRootTables[0].valid && tracked->computeRootConstants[1].valid,
		"track the original compute context before custom dispatches");
	const auto uploadVertex = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 64);
	const std::array vertexBytes{99.f, 11.f, 13.f, 99.f, 1.f, 2.f, 3.f, 4.f};
	void *vertexData = nullptr;
	const D3D12_RANGE noRead{};
	Check(uploadVertex->Map(0, &noRead, &vertexData));
	memcpy(vertexData, vertexBytes.data(), sizeof(vertexBytes));
	uploadVertex->Unmap(0, nullptr);
	DX12CustomComputeSession copyProbe;
	const D3D12_VERTEX_BUFFER_VIEW uploadView{uploadVertex->GetGPUVirtualAddress() + 16, 16, 16};
	Require(DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceUploadProbe", uploadView, copyProbe),
		"copy an upload vertex view without a recorded transition");

	D3D12_HEAP_PROPERTIES vertexHeap{};
	vertexHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	const auto vertexDesc = uploadVertex->GetDesc();
	ComPtr<ID3D12Resource> defaultVertex;
	Check(wrapped->CreateCommittedResource(&vertexHeap, D3D12_HEAP_FLAG_NONE, &vertexDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&defaultVertex)));
	const D3D12_VERTEX_BUFFER_VIEW vertexView{defaultVertex->GetGPUVirtualAddress() + 16, 16, 16};
	Require(!DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceDefaultProbe", vertexView, copyProbe),
		"reject an unproven state for a default-heap vertex view");
	const migoto::BufferRegion absoluteRegion{4, 8};
	Require(!DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceNativeSlice", vertexView, copyProbe,
		nullptr, &absoluteRegion), "a native VB region needs a known default-heap state");
	recording.list->CopyBufferRegion(defaultVertex.Get(), 0, uploadVertex.Get(), 0, sizeof(vertexBytes));
	constexpr auto vertexReadState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	D3D12_RESOURCE_BARRIER vertexBarrier{};
	vertexBarrier.Transition = {defaultVertex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, vertexReadState};
	recording.list->ResourceBarrier(1, &vertexBarrier);
	recording.list->IASetVertexBuffers(0, 1, &vertexView);
	DX12BufferResourceSummary vertexAllocation;
	Require(DX12ResolveBufferResourceByGpuVa(vertexView.BufferLocation, vertexView.SizeInBytes, &vertexAllocation) &&
		vertexAllocation.resource == DX12WrapperRuntimeUtils::UnwrapResource(defaultVertex.Get()) &&
		vertexAllocation.resourceOffset == 16, "resolve the default-heap vertex view and its backing offset");
	const auto knownVertex = tracked->computeBufferStates.find(vertexAllocation.resource);
	Require(knownVertex != tracked->computeBufferStates.end() &&
		knownVertex->second.resourceGeneration == DX12TrackedBufferGeneration(vertexAllocation.resource) &&
		knownVertex->second.state == vertexReadState,
		"qualifying vertex barriers record the live allocation and complete read state");
	auto nextRead = vertexBarrier;
	nextRead.Transition.StateBefore = vertexReadState;
	nextRead.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	const size_t knownCount = tracked->computeBufferStates.size();
	recording.list->ResourceBarrier(1, &nextRead);
	const auto updated = tracked->computeBufferStates.find(vertexAllocation.resource);
	Require(updated != tracked->computeBufferStates.end() && tracked->computeBufferStates.size() == knownCount &&
		updated->second.state == nextRead.Transition.StateAfter &&
		updated->second.resourceGeneration == DX12TrackedBufferGeneration(vertexAllocation.resource),
		"update a previously observed buffer to its latest complete state");
	std::swap(nextRead.Transition.StateBefore, nextRead.Transition.StateAfter);
	recording.list->ResourceBarrier(1, &nextRead);
	Require(DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceDefaultProbe", vertexView, copyProbe),
		"copy an explicitly transitioned default-heap vertex view");
	DX12IaHashState iaState;
	iaState.vertexBuffers.push_back({0, 0, vertexView});
	DX12ModIaReplacement replacement;
	const bool logOpened = DX12DiagLog::Open();
	DX12CommandListExecutor executor(device, nativeList, iaState, {}, &replacement);
	executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListComputePair"}, {}}, true);
	const bool ran = executor.Changed();
	const bool ranWithoutInput = RunNamedCommandList(device, nativeList, L"CustomShaderComputeMissing",
		&replacement, nullptr);
	RunNamedCommandList(device, nativeList, L"CustomShaderComputeMissing", &replacement, nullptr);
	Require(MigotoCommandVmUtils::State{}.Evaluate(L"$missing_attempts") == 1,
		"draw-origin compute consumes its allowance even when required shader input is missing");
	if (logOpened)
		DX12DiagLog::Close();
	if (!ran || ranWithoutInput || !replacement.dispatches.empty()) {
		const auto shaderElements = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
		fprintf(stderr, "ran=%d missing=%d delegated=%zu custom=%zu\n",
			ran, ranWithoutInput, replacement.dispatches.size(), shaderElements ? shaderElements->size() : 0);
		if (shaderElements)
			for (const auto &[name, spec] : *shaderElements)
				fwprintf(stderr, L"%ls compute=%d\n", name.c_str(), spec.IsComputeOnly());
	}
	Require(ran && !ranWithoutInput && replacement.dispatches.empty(),
		"named custom PSOs dispatch only with resolved inputs");
	std::vector<DX12PendingResourceViewRequest> pending;
	DX12ModIaReplacement cleared;
	Require(RunNamedCommandList(device, nativeList, L"CommandListClearBuffers", &cleared, &pending),
		"run ordered clears and a shader consuming a recording-scoped clear");
	constexpr UINT clearBytes = 240;
	const auto clearReadback = Buffer(device, D3D12_HEAP_TYPE_READBACK, clearBytes);
	const auto captureClear = [&](const wchar_t *name, UINT sourceOffset, UINT destOffset) {
		const auto buffer = EnsureLoadedResourceForPreSkin(device, name);
		Require(buffer && buffer->uavResource, "named clear produced a writable buffer");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {buffer->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->CopyBufferRegion(clearReadback.Get(), destOffset, buffer->uavResource, sourceOffset, 16);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		recording.list->ResourceBarrier(1, &barrier);
	};
	captureClear(L"ResourceClearOut", 0, 0);
	captureClear(L"ResourceClearWords", 16, 16);
	captureClear(L"ResourceClearInt", 16, 32);
	Require(RunNamedCommandList(device, nativeList, L"CommandListClearZero", &cleared, &pending),
		"an omitted clear value overwrites a nonzero resource");
	captureClear(L"ResourceClearInt", 16, 48);
	captureClear(L"ResourceClearBound", 16, 160);
	captureClear(L"ResourceClearBoundWords", 16, 176);
	DX12ModIaReplacement writeCheck;
	Require(RunNamedCommandList(device, nativeList, L"CommandListCheckWrite", &writeCheck, &pending) && writeCheck.skip &&
		gResourceAliases.Resolve(L"ResourceWriteAlias") == L"ResourceLockedScoped",
		"an alias writes the clearable buffer but cannot grant UAV access to resident or recording-only targets");
	captureClear(L"ResourceClearBoundWords", 0, 192);
	const auto firstWords = EnsureLoadedResourceForPreSkin(device, L"ResourceClearBoundWords");
	Require(firstWords && firstWords->allowBufferUav && firstWords->uavResource,
		"retain the original writable record across configuration reloads");
	DX12ModIaReplacement mixedBinding;
	Require(RunNamedCommandList(device, nativeList, L"CommandListMixedBinding", &mixedBinding, &pending) && mixedBinding.skip,
		"read a recording copy after alias reassignment, rejected writes and an unavailable optional replacement");
	const auto mixedTarget = EnsureLoadedResourceForPreSkin(device, L"ResourceMixedTarget");
	const auto mixedAlias = EnsureLoadedResourceForPreSkin(device, L"ResourceMixedAlias");
	const auto mixedLocked = EnsureLoadedResourceForPreSkin(device, L"ResourceLockedWork");
	Require(mixedTarget && mixedTarget->uavResource && mixedLocked && !mixedLocked->uavResource &&
		mixedAlias && !mixedAlias->uavResource && input && !input->uavResource &&
		DX12CustomComputeBufferSnapshotSize(nativeList, L"ResourceMixedAlias", nullptr) == 16,
		"only the writable terminal gets a working UAV; copies never promote the alias or the input upload");
	captureClear(L"ResourceMixedResult", 0, 208);
	DX12ModIaReplacement missingAlias;
	Require(RunNamedCommandList(device, nativeList, L"CommandListMissingAlias", &missingAlias, &pending) && missingAlias.skip &&
		gResourceAliases.Resolve(L"ResourceMissingAlias") == L"null",
		"unavailable and optional sources preserve the alias until a confirmed empty source clears it");
	captureClear(L"ResourceMixedTarget", 0, 224);
	UINT regionOutputOffset = 64;
	for (const auto *name : {L"CommandListRegionCpu", L"CommandListRegionGpu", L"CommandListRegionTail"}) {
		DX12ModIaReplacement regionResult;
		Require(RunNamedCommandList(device, nativeList, name, &regionResult, &pending), "run named region copy and GPU consumer");
		captureClear(L"ResourceRegionOut", 0, regionOutputOffset);
		regionOutputOffset += 16;
	}
	const D3D12_VERTEX_BUFFER_VIEW highSlot{uploadVertex->GetGPUVirtualAddress() + 16, 32, 16};
	recording.list->IASetVertexBuffers(31, 1, &highSlot);
	const auto captureNativeRegion = [&](const wchar_t *name) {
		DX12ModIaReplacement regionResult;
		Require(RunNamedCommandList(device, nativeList, name, &regionResult, &pending), "capture original VB bytes through a bound slot");
		captureClear(L"ResourceRegionOut", 0, regionOutputOffset);
		regionOutputOffset += 16;
	};
	captureNativeRegion(L"CommandListRegionNative0");
	captureNativeRegion(L"CommandListRegionNative31");
	recording.list->IASetVertexBuffers(31, 1, nullptr);
	captureNativeRegion(L"CommandListRegionNative31");
	DX12ModIaReplacement rejectedClear;
	Require(!RunNamedCommandList(device, nativeList, L"CommandListRejectClear", &rejectedClear, &pending),
		"unsupported structured strides and read-only buffers produce no clear");
	DX12ModIaReplacement scoped;
	Require(RunNamedCommandList(device, nativeList, L"CommandListComputeScoped", &scoped, &pending) &&
		scoped.skip && scoped.vertexBuffers.size() == 1 && scoped.vertexBuffers[0].StrideInBytes == 16 &&
		scoped.retainedResources.size() == 1 && pending.empty() && scoped.draws.size() == 1,
		"consume a recording-scoped result as a vertex buffer only after both dispatches succeed");
	DX12ModIaReplacement fallback;
	Require(!RunNamedCommandList(device, nativeList, L"CommandListComputeScopedMissing", &fallback, &pending) &&
		!fallback.skip && fallback.vertexBuffers.empty(), "an earlier invocation cannot supply a missing input");
	DX12ModIaReplacement textures, missingTexture, wrongDimension;
	Require(RunNamedCommandList(device, nativeList, L"CommandListComputeTextures", &textures, &pending) &&
		textures.skip && textures.vertexBuffers.size() == 1 && textures.retainedResources.size() == 1,
		"consuming a mod texture and array produces a scoped vertex result");
	Require(!RunNamedCommandList(device, nativeList, L"CommandListComputeTextureMissing", &missingTexture, &pending) &&
		!missingTexture.skip, "a new invocation cannot read textures written by an earlier invocation");
	Require(!RunNamedCommandList(device, nativeList, L"CommandListComputeTextureWrongDimension", &wrongDimension, &pending) &&
		!wrongDimension.skip, "reject a texture array bound as a flat UAV");
	DX12ModIaReplacement reused;
	Require(RunNamedCommandList(device, nativeList, L"CommandListComputeScoped", &reused, &pending) &&
		reused.vertexBuffers.size() == 1 && reused.vertexBuffers[0].BufferLocation == scoped.vertexBuffers[0].BufferLocation,
		"reuse the same physical allocation only within one list recording");
	List other(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	other.list->SetPipelineState(nativePipeline.Get());
	DX12ModIaReplacement isolated;
	Require(RunNamedCommandList(device, other.list.Get(), L"CommandListComputeScoped", &isolated, &pending) &&
		isolated.vertexBuffers.size() == 1 && isolated.vertexBuffers[0].BufferLocation != scoped.vertexBuffers[0].BufferLocation,
		"different recordings have isolated mod vertex allocations");
	DX12ModIaReplacement arrayResult;
	Require(RunNamedCommandList(device, nativeList, L"CustomShaderConstantArray", &arrayResult, &pending),
		"dispatch a compiled shader with two adjacent constant buffers from a draw command list");
	auto cbResult = EnsureLoadedResourceForPreSkin(device, L"ResourceCBResult");
	Require(cbResult && cbResult->uavResource, "constant array shader published its output");
	// Record once with two null CBVs, reload, then submit this exact list with different native views.
	List repeat(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	repeat.list->SetPipelineState(nativePipeline.Get());
	repeat.list->SetDescriptorHeaps(1, heaps);
	repeat.list->SetComputeRootSignature(trackedRoot.Get());
	repeat.list->SetComputeRootDescriptorTable(0, tableStart);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC conflictCb{cbResult->uavResource->GetGPUVirtualAddress(), 256};
	wrapped->CreateConstantBufferView(&conflictCb, b2);
	DX12ModIaReplacement invalid;
	Require(!RunNamedCommandList(device, repeat.list.Get(), L"CustomShaderInheritedArray", &invalid, &pending),
		"reject an inherited constant buffer that aliases the custom shader output");
	wrapped->CreateConstantBufferView(nullptr, b2);
	DX12ModIaReplacement inherited;
	Require(RunNamedCommandList(device, repeat.list.Get(), L"CustomShaderInheritedArray", &inherited, &pending),
		"inherit a version 1.0 array from the game table at a nonzero heap offset");
	const auto repeatedResult = Buffer(device, D3D12_HEAP_TYPE_READBACK, 16);
	D3D12_RESOURCE_BARRIER copyResult{};
	copyResult.Transition = {cbResult->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	repeat.list->ResourceBarrier(1, &copyResult);
	repeat.list->CopyBufferRegion(repeatedResult.Get(), 0, cbResult->uavResource, 0, 16);
	std::swap(copyResult.Transition.StateBefore, copyResult.Transition.StateAfter);
	repeat.list->ResourceBarrier(1, &copyResult);
	Check(repeat.list->Close());

	// Two root CBVs supply the same reflected array on a list with no descriptor heap.
	D3D12_ROOT_PARAMETER rootParameters[3]{};
	rootParameters[0].ParameterType = rootParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	rootParameters[0].Descriptor.ShaderRegister = 2;
	rootParameters[1].Descriptor.ShaderRegister = 3;
	rootParameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	const D3D12_ROOT_SIGNATURE_DESC rootOnlyDesc{ARRAYSIZE(rootParameters), rootParameters};
	ComPtr<ID3DBlob> rootBlob;
	Check(D3D12SerializeRootSignature(&rootOnlyDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr));
	ComPtr<ID3D12RootSignature> rootOnly;
	Check(wrapped->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&rootOnly)));
	const auto gameCode = compile("cbuffer A:register(b2){float4 a;};cbuffer B:register(b3){float4 b;};"
		"RWStructuredBuffer<float4> dst:register(u0);[numthreads(1,1,1)] void main(){dst[0]=a+b;}");
	D3D12_COMPUTE_PIPELINE_STATE_DESC gameDesc{};
	gameDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(rootOnly.Get());
	gameDesc.CS = {gameCode->GetBufferPointer(), gameCode->GetBufferSize()};
	ComPtr<ID3D12PipelineState> gamePipeline;
	Check(device->CreateComputePipelineState(&gameDesc, IID_PPV_ARGS(&gamePipeline)));
	List roots(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto shortUpload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 272);
	const auto alignedUpload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 512);
	const auto rootResult = Buffer(device, D3D12_HEAP_TYPE_READBACK, 32);
	roots.list->SetPipelineState(gamePipeline.Get());
	roots.list->SetComputeRootSignature(rootOnly.Get());
	roots.list->SetComputeRootConstantBufferView(0, shortUpload->GetGPUVirtualAddress() + 256);
	roots.list->SetComputeRootConstantBufferView(1, alignedUpload->GetGPUVirtualAddress() + 256);
	roots.list->SetComputeRootUnorderedAccessView(2, cbResult->uavResource->GetGPUVirtualAddress());
	// A signature created outside the proxy has no argument metadata. Require fresh
	// setters for every live root before switching to an independent pipeline.
	D3D12_INDIRECT_ARGUMENT_DESC dispatchArg{};
	dispatchArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	const D3D12_COMMAND_SIGNATURE_DESC opaqueDesc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &dispatchArg};
	ComPtr<ID3D12CommandSignature> opaque;
	Check(device->CreateCommandSignature(&opaqueDesc, nullptr, IID_PPV_ARGS(&opaque)));
	const auto noWork = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DISPATCH_ARGUMENTS));
	void *noWorkBytes = nullptr;
	Check(noWork->Map(0, nullptr, &noWorkBytes));
	std::memset(noWorkBytes, 0, sizeof(D3D12_DISPATCH_ARGUMENTS));
	noWork->Unmap(0, nullptr);
	roots.list->ExecuteIndirect(opaque.Get(), 1, noWork.Get(), 0, nullptr, 0);
	roots.list->SetComputeRootConstantBufferView(0, shortUpload->GetGPUVirtualAddress() + 256);
	roots.list->SetComputeRootConstantBufferView(1, alignedUpload->GetGPUVirtualAddress() + 256);
	DX12ModIaReplacement unknown;
	Require(!RunNamedCommandList(device, roots.list.Get(), L"CustomShaderInheritedArray", &unknown, &pending),
		"avoid restoring an unknown game UAV after an opaque indirect command");
	roots.list->SetComputeRootUnorderedAccessView(2, cbResult->uavResource->GetGPUVirtualAddress());
	DX12ModIaReplacement rootMod;
	Require(RunNamedCommandList(device, roots.list.Get(), L"CustomShaderInheritedArray", &rootMod, &pending),
		"inherit independent root constants from both GPU addresses with no game heap");
	const auto copyRootResult = [&](UINT offset) {
		auto barrier = copyResult;
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		roots.list->ResourceBarrier(1, &barrier);
		roots.list->CopyBufferRegion(rootResult.Get(), offset, cbResult->uavResource, 0, 16);
		roots.list->ResourceBarrier(1, &copyResult);
	};
	copyRootResult(0);
	roots.list->Dispatch(1, 1, 1);
	copyRootResult(16);
	Check(roots.list->Close());
	std::filesystem::remove(first);
	std::filesystem::remove(second);
	std::filesystem::remove(textureWrite);
	std::filesystem::remove(textureRead);
	Check(other.list->Close());
	recording.list->Dispatch(1, 1, 1);
	auto output = EnsureLoadedResourceForPreSkin(device, L"ResourceComputeOutput");
	Require(output && output->uavResource, "second shader created its output");

	using Values = std::array<float, 24>;
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(Values));
	UINT64 offset = 0;
	for (auto *resource : {output->uavResource, gameOutput.Get(), cbResult->uavResource}) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		recording.list->ResourceBarrier(1, &barrier);
		recording.list->CopyBufferRegion(readback.Get(), offset, resource, 0, 16);
		if (resource == cbResult->uavResource)
			recording.list->ResourceBarrier(1, &copyResult);
		offset += 16;
	}
	vertexBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
	vertexBarrier.Transition.StateBefore = vertexReadState;
	vertexBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	recording.list->ResourceBarrier(1, &vertexBarrier);
	Require(!DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceSplitProbe", vertexView, copyProbe),
		"reject a default-heap vertex view during a split barrier");
	Require(!DX12CopyCustomComputeVertexBuffer(device, nativeList, L"ResourceNativeSlice", vertexView, copyProbe,
		nullptr, &absoluteRegion), "a native VB region cannot transition across an unfinished split barrier");
	vertexBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
	recording.list->ResourceBarrier(1, &vertexBarrier);
	recording.list->CopyBufferRegion(readback.Get(), offset, defaultVertex.Get(), 16, 16);
	D3D12_RESOURCE_BARRIER scopedBarrier{};
	scopedBarrier.Transition = {scoped.retainedResources.front(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE};
	recording.list->ResourceBarrier(1, &scopedBarrier);
	recording.list->CopyBufferRegion(readback.Get(), offset + 16, scopedBarrier.Transition.pResource, 0, 16);
	std::swap(scopedBarrier.Transition.StateBefore, scopedBarrier.Transition.StateAfter);
	recording.list->ResourceBarrier(1, &scopedBarrier);
	scopedBarrier.Transition.pResource = textures.retainedResources.front();
	std::swap(scopedBarrier.Transition.StateBefore, scopedBarrier.Transition.StateAfter);
	recording.list->ResourceBarrier(1, &scopedBarrier);
	recording.list->CopyBufferRegion(readback.Get(), offset + 32, scopedBarrier.Transition.pResource, 0, 16);
	std::swap(scopedBarrier.Transition.StateBefore, scopedBarrier.Transition.StateAfter);
	recording.list->ResourceBarrier(1, &scopedBarrier);
	const auto srvShader = std::filesystem::current_path() / (prefix + L"-srv-array.cso");
	writeShader(srvShader, "SamplerState samplers[2]:register(s3);StructuredBuffer<float4> inputs[2]:register(t2); Texture2DArray<float4> image:register(t4);"
		"StructuredBuffer<float3> triples[2]:register(t5);ByteAddressBuffer raw:register(t7);"
		"RWStructuredBuffer<float4> dst:register(u0);[numthreads(1,1,1)] void main(){uint w,h,n;image.GetDimensions(w,h,n);"
		"uint count,stride,bytes;triples[0].GetDimensions(count,stride);raw.GetDimensions(bytes);"
		"float3 v=triples[0][1];float r=asfloat(raw.Load(4));"
		"dst[0]=count==62 && stride==12 && bytes==736 && v.y==10 && v.z==20 && r==20 && triples[1][1].y==1 ? "
		"inputs[0][0]+2*inputs[1][0]+image.SampleLevel(samplers[w&1],float3(2,2,0),0)+100*w+10*h+n+v.x-4:0;}", "cs_5_1");
	const auto srvCaller = compile("StructuredBuffer<float4> src:register(t2);StructuredBuffer<float3> triples:register(t5);"
		"ByteAddressBuffer raw:register(t7);RWStructuredBuffer<float4> dst:register(u0);"
		"[numthreads(1,1,1)] void main(){dst[0]=float4(src[0].xy,asfloat(raw.Load(0))-7,triples[1].x);}");
	TestInheritedSrvArray(device, wrapped.Get(), path, srvShader, srvCaller.Get(), gameOutput.Get());
	std::filesystem::remove(srvShader);
	const auto uavShader = std::filesystem::current_path() / (prefix + L"-uav-array.cso");
	writeShader(uavShader, "Buffer<uint> src:register(t2);RWBuffer<uint> dst[2]:register(u2);RWTexture2DArray<uint> image:register(u5);"
		"RWStructuredBuffer<uint3> roots[2]:register(u6);[numthreads(1,1,1)] void main(){"
		"uint n,s;roots[0].GetDimensions(n,s);roots[0][0]+=uint3(n,s,src[0]);"
		"roots[1].GetDimensions(n,s);roots[1][0]+=uint3(n,s,13);"
		"dst[0][0]=src[0]+10;dst[1][0]=src[0]+20;image[uint3(0,0,0)]=src[0]+30;}", "cs_5_1");
	const auto uavCaller = compile("RWBuffer<uint> dst:register(u2);RWByteAddressBuffer root:register(u6);"
		"[numthreads(1,1,1)] void main(){dst[1]=2*dst[0]+1;root.Store(12,root.Load(0)+1);}");
	TestInheritedUavArray(device, wrapped.Get(), path, uavShader, uavCaller.Get());
	writeShader(uavShader, "AppendStructuredBuffer<uint> a:register(u2);ConsumeStructuredBuffer<uint> b:register(u3);"
		"RWStructuredBuffer<uint> c:register(u4);[numthreads(1,1,1)] void main(){uint v=b.Consume();"
		"uint i=c.IncrementCounter();c[i]=v;a.Append(100+v);}");
	const auto counterCaller = compile("AppendStructuredBuffer<uint> a:register(u2);RWStructuredBuffer<uint> c:register(u4);"
		"[numthreads(1,1,1)] void main(){a.Append(777);c[2]=c.DecrementCounter();}");
	for (bool indirect : {false, true})
		TestInheritedCounters(device, wrapped.Get(), path, uavShader, counterCaller.Get(), indirect);
	std::filesystem::remove(uavShader);
	const auto inlineCaller = compile("cbuffer A:register(b2){float4 a;};cbuffer B:register(b3){float4 b;};"
		"cbuffer C:register(b9){float c;};RWStructuredBuffer<float4> dst:register(u0);"
		"[numthreads(1,1,1)] void main(){dst[0]=a+b+c;}");
	TestRecordedInlineConstants(device, wrapped.Get(), path, constantArray, inlineCaller.Get(), gameOutput.Get());
	std::filesystem::remove(constantArray);
	const auto argumentWriter = path.parent_path() / (prefix + L"-arguments.cso");
	const auto argumentCounter = path.parent_path() / (prefix + L"-argument-count.cso");
	writeShader(argumentWriter, "RWBuffer<uint> args:register(u0);RWBuffer<uint> count:register(u1);"
		"[numthreads(1,1,1)] void main(){args[0]=0;args[1]=3;args[2]=2;args[3]=2;count[0]=0;}");
	writeShader(argumentCounter, "RWBuffer<uint> count:register(u0);"
		"[numthreads(1,1,1)] void main(){InterlockedAdd(count[0],1);}");
	const auto indirectCaller = compile("[numthreads(1,1,1)] void main(){}");
	TestNamedIndirectDispatch(device, wrapped.Get(), path, argumentWriter, argumentCounter, indirectCaller.Get());
	std::filesystem::remove(argumentWriter);
	std::filesystem::remove(argumentCounter);
	const auto fileShader = path.parent_path() / (prefix + L"-file.cso");
	writeShader(fileShader, "Texture2D<float4> tex:register(t1);RWBuffer<uint> dst:register(u0);"
		"[numthreads(1,1,1)] void main(){uint4 c=(uint4)round(255*tex.Load(int3(0,0,0)));"
		"dst[0]=c.r|(c.g<<8)|(c.b<<16)|(c.a<<24);}");
	TestRecordedFileTexture(device, wrapped.Get(), path, fileShader, nativeRoot.Get(), nativePipeline.Get());
	TestTextureRingPool(device, wrapped.Get(), path, fileShader, nativeRoot.Get(), nativePipeline.Get());
	TestTextureFifoPool(device, wrapped.Get(), path, nativeRoot.Get(), nativePipeline.Get());
	TestIndexBufferRegions(device, wrapped.Get(), path, nativeRoot.Get(), nativePipeline.Get());
	TestComputeUavCopyAndPool(device, wrapped.Get(), path, nativeRoot.Get(), nativePipeline.Get());
	writeShader(fileShader, "Texture2DArray<float4> img[2]:register(t1);RWBuffer<uint> dst:register(u0);"
		"[numthreads(1,1,1)] void main(){uint w,h,n,m;img[0].GetDimensions(0,w,h,n,m);n=min(n-1,1);m=min(m-1,1);"
		"uint4 v=(uint4)round(255*float4(img[0].Load(int4(0,0,0,0)).r,"
		"img[1].Load(int4(0,0,0,m)).r,img[0].Load(int4(0,0,n,0)).r,img[1].Load(int4(0,0,n,m)).r));"
		"dst[0]=v.x|(v.y<<8)|(v.z<<16)|(v.w<<24);}");
	TestCapturedTextureRanges();
	TestCapturedComputeTexture(device, wrapped.Get(), path, fileShader, nativeRoot.Get(), nativePipeline.Get(), gameOutput.Get());
	std::filesystem::remove(fileShader);
	{
		std::ofstream reload(path);
		reload << "[Constants]\n[ResourceClearBound]\ntype=Buffer\nformat=R32G32B32A32_UINT\narray=2\n"
			"[ResourceClearBoundWords]\ntype=StructuredBuffer\nstride=16\narray=2\nbind_flags=shader_resource\n"
			"[CommandListClearRemoved]\nclear=ResourceClearBound 9\nclear=ResourceClearBoundWords 9\n";
	}
	Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
		"reload between recording the constant array and GPU submission");
	std::filesystem::remove(path);
	DX12ModRefreshRuntimeStateAfterReload();
	Require(CommandListRuntimeEffect(L"CommandListClearRemoved", true) &&
		!RunNamedCommandList(device, nativeList, L"CommandListClearRemoved", &rejectedClear, &pending),
		"removing bind_flags on reload revokes clear on the new named buffer");
	const auto reloadedWords = EnsureLoadedResourceForPreSkin(device, L"ResourceClearBoundWords");
	Require(reloadedWords && reloadedWords.Get() != firstWords.Get() && !reloadedWords->allowBufferUav &&
		!EnsureResourceUavLocked(device, nativeList, reloadedWords.Get(), 16, 0, true) && !reloadedWords->uavResource &&
		firstWords->allowBufferUav && firstWords->uavResource && firstWords->resource != reloadedWords->resource,
		"the old reader keeps its writable allocation while the reloaded name remains read-only");
	Check(recording.list->Close());
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());
	Values actual{};
	void *mapped = nullptr;
	const D3D12_RANGE read{0, sizeof(actual)};
	Check(readback->Map(0, &read, &mapped));
	memcpy(actual.data(), mapped, sizeof(actual));
	const D3D12_RANGE noWrite{};
	readback->Unmap(0, &noWrite);
	const D3D12_RANGE clearRange{0, clearBytes};
	Check(clearReadback->Map(0, &clearRange, &mapped));
	const std::array clearFloats{7.5f, -9.f, 12.f, 12.f};
	const std::array<unsigned, 12> clearWords{0xf1234567, 0xf1234567, 0xf1234567, 0xf1234567,
		7, 13, 0xfedcba98, 0xfedcba98, 0, 0, 0, 0};
	const bool clearsMatch = !memcmp(mapped, clearFloats.data(), 16) &&
		!memcmp(static_cast<const char *>(mapped) + 16, clearWords.data(), sizeof(clearWords));
	const std::array regionValues{15.f, 18.f, 21.f, 24.f, 27.f, 24.f, 21.f, 18.f, 27.f, 30.f, 33.f, 36.f};
	const bool regionsMatch = !memcmp(static_cast<const char *>(mapped) + 64, regionValues.data(), sizeof(regionValues));
	const std::array nativeRegions{33.f, 39.f, 0.f, 3.f, 33.f, 39.f, 0.f, 3.f, 15.f, 18.f, 0.f, 3.f};
	const bool nativeRegionsMatch = !memcmp(static_cast<const char *>(mapped) + 112, nativeRegions.data(), sizeof(nativeRegions));
	const std::array<UINT, 8> explicitClears{5, 6, 7, 8, 0x7abcdef0, 0x7abcdef0, 0x7abcdef0, 0x7abcdef0};
	const std::array<float, 4> writeResult{3, 6, 9, 12};
	const std::array<float, 4> preservedAlias{4, 3, 2, 1};
	const bool explicitMatch = !memcmp(static_cast<const char *>(mapped) + 160, explicitClears.data(), sizeof(explicitClears)) &&
		!memcmp(static_cast<const char *>(mapped) + 192, writeResult.data(), sizeof(writeResult)) &&
		!memcmp(static_cast<const char *>(mapped) + 208, writeResult.data(), sizeof(writeResult)) &&
		!memcmp(static_cast<const char *>(mapped) + 224, preservedAlias.data(), sizeof(preservedAlias));
	clearReadback->Unmap(0, &noWrite);
	Require(explicitMatch, "typed and structured explicit UAV clears survive a reload before GPU submission");
	Require(nativeRegionsMatch, "default and upload VB regions use allocation offsets; an empty high slot preserves the target");
	Require(regionsMatch, "upload and UAV regions, source mutation, invalid replacement and clipped tail");
	Require(clearsMatch, "GPU readback matched float, structured, exact integer and default-zero clear values after reload");
	const Values expected{4.5, 12, 18, 24, 11, 22, 33, 44, 10, 26, 39, 52, 1, 2, 3, 4, 4.5, 12, 18, 12, 30, 31, 12, 21};
	if (actual != expected) {
		for (float value : actual)
			fprintf(stderr, "%g ", value);
		fprintf(stderr, "\n");
	}
	using Vector = std::array<float, 4>;
	const auto gameConstants = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 512);
	const Vector firstValue{1, 2, 3, 4}, secondValue{10, 20, 30, 40};
	Check(gameConstants->Map(0, &noWrite, &mapped));
	std::memset(mapped, 0, 512);
	std::memcpy(mapped, firstValue.data(), 16);
	std::memcpy(static_cast<unsigned char *>(mapped) + 256, secondValue.data(), 16);
	gameConstants->Unmap(0, nullptr);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC firstCb{gameConstants->GetGPUVirtualAddress(), 256};
	const D3D12_CONSTANT_BUFFER_VIEW_DESC secondCb{gameConstants->GetGPUVirtualAddress() + 256, 256};
	const auto replay = [&](const Vector &expectedValue) {
		ID3D12CommandList *batch[]{repeat.list.Get()};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, 16};
		Check(repeatedResult->Map(0, &range, &mapped));
		Vector value;
		std::memcpy(value.data(), mapped, 16);
		repeatedResult->Unmap(0, &noWrite);
		Require(value == expectedValue, "repeated submissions read the current game views after F10");
	};
	wrapped->CreateConstantBufferView(&firstCb, b2);
	wrapped->CreateConstantBufferView(&secondCb, b3);
	replay({21, 42, 63, 84});
	wrapped->CreateConstantBufferView(nullptr, b2);
	replay({20, 40, 60, 80});
	wrapped->CreateConstantBufferView(&conflictCb, b2);
	replay({20, 40, 60, 80});
	replay({20, 40, 60, 80});
	const auto writeRoot = [&](ID3D12Resource *resource, const Vector &value) {
		const UINT64 bytes = resource->GetDesc().Width;
		Check(resource->Map(0, &noWrite, &mapped));
		std::memset(mapped, 0, static_cast<size_t>(bytes));
		std::memcpy(static_cast<unsigned char *>(mapped) + 256, value.data(), sizeof(value));
		resource->Unmap(0, nullptr);
	};
	writeRoot(alignedUpload.Get(), secondValue);
	for (const auto &shortValue : {firstValue, Vector{8, 7, 6, 5}}) {
		writeRoot(shortUpload.Get(), shortValue);
		ID3D12CommandList *batch[]{roots.list.Get()};
		queue->ExecuteCommandLists(1, batch);
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, 32};
		Check(rootResult->Map(0, &range, &mapped));
		std::array<Vector, 2> values;
		std::memcpy(values.data(), mapped, sizeof(values));
		rootResult->Unmap(0, &noWrite);
		for (size_t i = 0; i < shortValue.size(); ++i)
			Require(values[0][i] == shortValue[i] + 2 * secondValue[i] && values[1][i] == shortValue[i] + secondValue[i],
				"replay short root data after F10 and restore the game's PSO and both root CBVs");
	}
	Require(actual == expected,
		"read back both scoped vertex results and preserve default-heap vertices, aliases, and original compute bindings");
	TestNamedResourceExtents(device, wrapped.Get(), path);
	TestResourceSettingExpressions(device, wrapped.Get(), path);
	List reloadList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *reloadNative = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(reloadList.list.Get()));
	const auto loadVertexRegion = [&](bool active) {
		std::ofstream ini(path);
		ini << "[ResourceSlice]\ntype=Buffer\nformat=R32_UINT\nmax_copies_per_frame=1\n"
			"[CommandListSlice]\nResourceSlice=copy vb31->Region(128,4)\nResourceSlice=copy vb31->Region(4,8)\n"
			"if ResourceSlice->size == 8\nhandling=skip\nendif\n";
		if (active)
			ini << "[ShaderOverrideSlice]\nhash=173947dd0123abcd\nrun=CommandListSlice\n";
		ini.close();
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "reload native vertex region");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	const auto sliceAvailable = [&] {
		DX12ModIaReplacement result;
		RunNamedCommandList(device, reloadNative, L"CommandListSlice", &result, nullptr);
		return result.skip;
	};
	loadVertexRegion(true);
	reloadList.list->IASetVertexBuffers(31, 1, &vertexView);
	Require(!sliceAvailable(), "a fresh recording has no proven default buffer state");
	D3D12_RESOURCE_BARRIER transition{};
	transition.Transition = {defaultVertex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, vertexReadState, D3D12_RESOURCE_STATE_COPY_DEST};
	reloadList.list->ResourceBarrier(1, &transition);
	std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
	reloadList.list->ResourceBarrier(1, &transition);
	Require(sliceAvailable(), "a reachable region enables default buffer state tracking and invalid ranges preserve the copy budget");
	loadVertexRegion(false);
	loadVertexRegion(true);
	Require(!sliceAvailable(), "reactivation rejects the previous IA observation");
	reloadList.list->IASetVertexBuffers(31, 1, &vertexView);
	Require(!sliceAvailable(), "F10 invalidates the previous default buffer state");
	reloadList.list->IASetVertexBuffers(31, 1, &highSlot);
	Require(sliceAvailable(), "rebinding an upload buffer after reactivation enables the region");
	Check(reloadList.list->Close());
	Check(reloadList.allocator->Reset());
	Check(reloadList.list->Reset(reloadList.allocator.Get(), nullptr));
	loadVertexRegion(true);
	Require(!sliceAvailable(), "a new recording starts with an unobserved vertex slot");
	Check(reloadList.list->Close());
	DeleteFileW(path.c_str());
}

void TestPersistentRwTexture2D(ID3D12Device *device)
{
	const auto directory = CreateAuditFixtureDirectory(L"persistent-rw-tex-", "create persistent RWTexture2D fixture");
	const auto cleanup = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path *)>(
		&directory, [](const std::filesystem::path *path) {
			std::error_code error;
			std::filesystem::remove_all(*path, error);
		});
	const auto ini = directory / L"test.ini";
	{
		std::ofstream bake(directory / L"bake.hlsl");
		bake << "RWTexture2D<float4> outTex : register(u0);\n"
			"Texture1D<float4> IniParams : register(t120);\n"
			"[numthreads(4, 4, 1)]\n"
			"void main(uint3 dt : SV_DispatchThreadID) {\n"
			"    if (dt.x < 4 && dt.y < 4) outTex[dt.xy] = IniParams[87];\n"
			"}\n";
		std::ofstream sampleCs(directory / L"sample.hlsl");
		sampleCs << "Texture2D<float4> inTex : register(t0);\n"
			"SamplerState samLinear : register(s0);\n"
			"RWStructuredBuffer<float4> outBuf : register(u0);\n"
			"[numthreads(1, 1, 1)]\n"
			"void main() {\n"
			"    outBuf[0] = inTex.SampleLevel(samLinear, float2(0.5, 0.5), 0);\n"
			"}\n";
		std::ofstream layers(directory / L"layers.hlsl");
		layers << "RWTexture2DArray<uint> images : register(u0);\n"
			"[numthreads(1,1,1)] void main() { images[uint3(0,0,1)] = 123; }\n";
		std::ofstream conflict(directory / L"conflict.hlsl");
		conflict << "Texture2D<float4> src : register(t0);\nRWTexture2D<float4> dst : register(u0);\n"
			"[numthreads(1,1,1)] void main() { dst[uint2(0,0)] = src.Load(int3(0,0,0)); }\n";
		std::ofstream config(ini);
		config << "[ResourceLayers]\ntype=RWTexture2DArray\nwidth=1\nheight=1\narray=2\nformat=R32_UINT\n"
			"[ResourceInvalid]\ntype=RWTexture2D\nwidth=0\nheight=1\nformat=R32_UINT\n"
			"[CustomShaderLayers]\ncs=layers.hlsl\ncs-u0=ResourceLayers\ndispatch=1,1,1\n"
			"[CustomShaderConflict]\ncs=conflict.hlsl\ncs-t0=ResourceBakedSkin\ncs-u0=ResourceBakedSkin\ndispatch=1,1,1\n"
			"[ResourceBakedSkin]\ntype=Texture2D\nwidth=4\nheight=4\nformat=R8G8B8A8_UNORM\nmode=uav\n"
			"[ResourceSampleOut]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"[CustomShaderBake]\ncs=bake.hlsl\ndispatch=1,1,1\n"
			"[CustomShaderSample]\ncs=sample.hlsl\ndispatch=1,1,1\n"
			"[CommandListBakeOnce]\nx87=0.20\ny87=0.40\nz87=0.80\nw87=1.0\ncs-u0=ResourceBakedSkin\nrun=CustomShaderBake\ncs-u0=null\n"
			"[CommandListSampleLater]\ncs-t0=ResourceBakedSkin\ncs-u0=ResourceSampleOut\nrun=CustomShaderSample\ncs-t0=null\ncs-u0=null\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load persistent RWTexture2D INI");
	DX12ModRefreshRuntimeStateAfterReload();

	ComPtr<ID3D12Device> wrapped = device;
	void *rawDevice = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &rawDevice), "wrap persistent RWTexture2D device");
	wrapped.Attach(static_cast<ID3D12Device *>(rawDevice));

	// A declared but unbound sampler table must use the ordinary sampler fallback.
	const D3D12_DESCRIPTOR_RANGE samplerRange{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0};
	D3D12_ROOT_PARAMETER samplerParam{};
	samplerParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	samplerParam.DescriptorTable = {1, &samplerRange};
	const D3D12_ROOT_SIGNATURE_DESC samplerRootDesc{1, &samplerParam};
	ComPtr<ID3DBlob> rootBytes, dummyCs;
	Check(D3D12SerializeRootSignature(&samplerRootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBytes, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char noopCs[] = "[numthreads(1,1,1)] void main() {}";
	Check(D3DCompile(noopCs, sizeof(noopCs) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &dummyCs, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	psoDesc.CS = {dummyCs->GetBufferPointer(), dummyCs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pso;
	Check(wrapped->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)));

	D3D12_COMMAND_QUEUE_DESC qDesc{};
	qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ComPtr<ID3D12CommandQueue> queue;
	Check(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue)));

	// CommandList 1: bake color into persistent ResourceBakedSkin (mode=uav).
	List list1(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native1 = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list1.list.Get()));
	list1.list->SetPipelineState(pso.Get());
	list1.list->SetComputeRootSignature(root.Get());
	DX12ModIaReplacement rep1;
	Require(RunNamedCommandList(device, native1, L"CommandListBakeOnce", &rep1, nullptr), "bake persistent RWTexture2D");
	DX12ModIaReplacement conflict, layers;
	Require(!RunNamedCommandList(device, native1, L"CustomShaderConflict", &conflict, nullptr),
		"reject simultaneous SRV and UAV for one persistent texture");
	Require(RunNamedCommandList(device, native1, L"CustomShaderLayers", &layers, nullptr),
		"dispatch persistent RWTexture2DArray");
	Check(list1.list->Close());
	ID3D12CommandList *batch1[]{native1};
	queue->ExecuteCommandLists(1, batch1);
	Drain(device, queue.Get());

	// Verify ReadNamedView resolves ResourceBakedSkin as a persistent primaryTextureView for 3D ps-t* binding!
	std::shared_ptr<const DX12TextureView> namedView;
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, L"ResourceBakedSkin", namedView) ==
		DX12NamedTextureResult::Resolved && namedView && namedView->resource,
		"ReadNamedView resolves persistent RWTexture2D for 3D draw SRV binding");

	std::shared_ptr<const DX12TextureView> layerView, invalid;
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, L"ResourceLayers", layerView) ==
		DX12NamedTextureResult::Resolved && layerView && layerView->desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
		layerView->desc.Texture2DArray.ArraySize == 2, "persistent array retains both slices");
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, L"ResourceInvalid", invalid) ==
		DX12NamedTextureResult::Unavailable && !invalid, "invalid extent cannot publish a persistent texture");

	// Sample from a separate recording without re-baking.
	List list2(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native2 = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list2.list.Get()));
	list2.list->SetPipelineState(pso.Get());
	list2.list->SetComputeRootSignature(root.Get());
	DX12ModIaReplacement rep2;
	Require(RunNamedCommandList(device, native2, L"CommandListSampleLater", &rep2, nullptr), "sample persistent RWTexture2D across command lists");
	auto sampleOut = EnsureLoadedResourceForPreSkin(device, L"ResourceSampleOut");
	Require(sampleOut && sampleOut->uavResource, "sample output buffer allocated");

	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 16);
	D3D12_RESOURCE_BARRIER copyBarrier{};
	copyBarrier.Transition = {sampleOut->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	native2->ResourceBarrier(1, &copyBarrier);
	native2->CopyBufferRegion(readback.Get(), 0, sampleOut->uavResource, 0, 16);
	Check(list2.list->Close());
	ID3D12CommandList *batch2[]{native2};
	queue->ExecuteCommandLists(1, batch2);
	Drain(device, queue.Get());

	void *mapped = nullptr;
	const D3D12_RANGE readRange{0, 16};
	Check(readback->Map(0, &readRange, &mapped));
	std::array<float, 4> rgba{};
	std::memcpy(rgba.data(), mapped, sizeof(rgba));
	const D3D12_RANGE emptyRange{0, 0};
	readback->Unmap(0, &emptyRange);
	Require(std::fabs(rgba[0] - 0.20f) < 0.02f &&
		std::fabs(rgba[1] - 0.40f) < 0.02f &&
		std::fabs(rgba[2] - 0.80f) < 0.02f &&
		std::fabs(rgba[3] - 1.00f) < 0.02f,
		"persistent RWTexture2D retains baked RGBA8 texels across command lists");
	Require(DX12ModRuntimeLoad(ini.c_str()), "reload persistent texture INI");
	DX12ModRefreshRuntimeStateAfterReload();
	std::shared_ptr<const DX12TextureView> reloaded;
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, nullptr, nullptr, L"ResourceBakedSkin", reloaded) ==
		DX12NamedTextureResult::Resolved && reloaded && reloaded->resource.Get() != namedView->resource.Get(),
		"reload creates a new allocation while a pinned old view survives");
}

void TestNativeComputeTables(ID3D12Device *device, bool renderedClock = false)
{
	const auto directory = CreateAuditFixtureDirectory(L"native-compute-tables-", "create native compute tables fixture");
	const auto cleanup = std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path *)>(
		&directory, [](const std::filesystem::path *path) {
			std::error_code error;
			std::filesystem::remove_all(*path, error);
		});
	const auto ini = directory / L"test.ini";
	{
		std::ofstream shader(directory / L"sum.hlsl");
		shader << "cbuffer Params : register(b0) { uint bias; }; ByteAddressBuffer input : register(t0);"
			"cbuffer RecordingContext : register(b13) { uint4 recording; };"
			"RWByteAddressBuffer result : register(u0); RWStructuredBuffer<uint> stock : register(u1);"
			"RWByteAddressBuffer sharedResult : register(u2);"
			"[numthreads(1,1,1)] void main() { uint value = stock[0] + recording.x; sharedResult.Store(0, value);"
			"result.Store(0, input.Load(0) + bias + sharedResult.Load(0)); }";
		std::ofstream config(ini);
		config << "[CommandListDirect]\nrun=CustomShaderDirect\nif compute_dispatch_succeeded\n"
			"vb0=ResourceResult\nendif\n[CustomShaderDirect]\ncs=sum.hlsl\ncompute_native_inputs=cs-cb0, cs-t0, cs-u1\n"
			"compute_recording_context=cs-cb13" << (renderedClock ? ", rendered" : "") <<
			"\ncompute_shared_uavs=cs-u2\n"
			"cs-u0=ResourceResult\ncs-u2=ResourceSharedResult\ndispatch=1,1,1\n"
			"[ResourceResult]\ntype=RWStructuredBuffer\nstride=4\narray=1\ncompute_scope=command_list\n"
			"[ResourceSharedResult]\ntype=RWStructuredBuffer\nstride=4\narray=1\n";
	}
	Require(DX12ModRuntimeLoad(ini.c_str()), "load native table compute INI");
	const auto clearCoverage = DX12StageGates::LogicalContinuous | DX12StageGates::LogicalViewsContinuous;
	const UINT64 coverage = DX12StageGates::effective.fetch_and(~clearCoverage, std::memory_order_relaxed);
	DX12HotPathState::Update();
	ComPtr<ID3D12Device> wrapped = device;
	void *rawDevice = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &rawDevice), "wrap native compute table device");
	wrapped.Attach(static_cast<ID3D12Device *>(rawDevice));
	const D3D12_DESCRIPTOR_RANGE ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 2},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 3}};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {3, ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter};
	ComPtr<ID3DBlob> bytes, shader;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char writer[] = "RWStructuredBuffer<uint> stock : register(u1);"
		"[numthreads(1,1,1)] void main() { stock[0] = 7; }";
	Check(D3DCompile(writer, sizeof(writer) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
	compute.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	compute.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(wrapped->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pipeline)));
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const auto input = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
	const auto constants = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
	const auto otherConstants = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
	Write(input.Get(), 11);
	Write(constants.Get(), 31);
	Write(otherConstants.Get(), 33);
	const UINT stride = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto cpuBase = heap->GetCPUDescriptorHandleForHeapStart().ptr;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_TYPELESS;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer = {0, 64, 0, D3D12_BUFFER_SRV_FLAG_RAW};
	// Populate the application's heap directly. No logical CBV or SRV is published.
	device->CreateShaderResourceView(input.Get(), &srv, {cpuBase + stride});
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants->GetGPUVirtualAddress(), 256};
	device->CreateConstantBufferView(&cbv, {cpuBase + 2 * stride});
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC outputDesc = input->GetDesc();
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> stock;
	Check(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&stock)));
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer = {0, 1, sizeof(UINT), 0, D3D12_BUFFER_UAV_FLAG_NONE};
	device->CreateUnorderedAccessView(stock.Get(), nullptr, &uav, {cpuBase + 3 * stride});
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = recording.list.Get();
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootSignature(root.Get());
	auto *heapPtr = heap.Get();
	list->SetDescriptorHeaps(1, &heapPtr);
	list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
	list->Dispatch(1, 1, 1);
	if (renderedClock) {
		const auto initial = DX12RuntimeState::GetRenderedFrameCount();
		const auto firstStamp = DX12RuntimeState::RenderedSubmissionSerial();
		DX12RuntimeState::MarkRenderedSubmission();
		DX12RuntimeState::MarkRenderedSubmission();
		const auto renderedStamp = DX12RuntimeState::RenderedSubmissionSerial();
		DX12RuntimeState::IncrementPresentCount(1, firstStamp);
		Require(DX12RuntimeState::GetRenderedFrameCount() == initial,
			"work submitted after Present entry does not advance that render frame");
		DX12RuntimeState::IncrementPresentCount(2, renderedStamp);
		Require(DX12RuntimeState::GetRenderedFrameCount() == initial + 1,
			"multiple graphics submissions advance one rendered frame");
		DX12RuntimeState::IncrementPresentCount(3, renderedStamp);
		DX12RuntimeState::IncrementPresentCount(4, firstStamp);
		Require(DX12RuntimeState::GetRenderedFrameCount() == initial + 1,
			"generated and out-of-order Presents leave the render frame unchanged");
	}
	const UINT frame = static_cast<UINT>(renderedClock ? DX12RuntimeState::GetRenderedFrameCount() :
		DX12RuntimeState::GetPresentCount());
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor executor(device, native, {}, {}, &replacement);
	executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListDirect"}, {}}, true);
	const auto *buffer = DX12FindComputeVertexBuffer(native, nullptr, L"ResourceResult");
	Require(!DX12StageGates::CompleteLogical() && buffer && replacement.vertexBuffers.size() == 1 &&
		replacement.vertexBuffers[0].BufferLocation == buffer->view.resource->GetGPUVirtualAddress(),
		"record the GPU result using opaque native descriptor handles");
	DX12ModIaReplacement repeated;
	DX12CommandListExecutor repeatExecutor(device, native, {}, {}, &repeated);
	const unsigned previousVariants = DX12RecordingVariants::Mask();
	DX12RecordingVariants::Set(static_cast<unsigned>(DX12RecordingVariants::Option::NativeBindings));
	repeatExecutor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListDirect"}, {}}, true);
	Require(repeated.vertexBuffers.size() == 1 && repeated.vertexBuffers[0].BufferLocation ==
		replacement.vertexBuffers[0].BufferLocation, "record a cached native slot layout");
	DX12ModIaReplacement cached;
	DX12CommandListExecutor cachedExecutor(device, native, {}, {}, &cached);
	cachedExecutor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListDirect"}, {}}, true);
	Require(cached.vertexBuffers.size() == 1 &&
		cached.vertexBuffers[0].BufferLocation == replacement.vertexBuffers[0].BufferLocation,
		"reuse the native slot layout and record the same output on a repeated call");
	DX12RecordingVariants::Set(previousVariants);
	auto *output = buffer->view.resource.Get();
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT));
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE};
	list->ResourceBarrier(1, &barrier);
	list->CopyBufferRegion(readback.Get(), 0, output, 0, sizeof(UINT));
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	Check(list->Close());
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	const auto read = [&] {
		recording.Submit(queue.Get());
		Drain(device, queue.Get());
		const D3D12_RANGE range{0, sizeof(UINT)}, noWrite{};
		void *data = nullptr;
		Check(readback->Map(0, &range, &data));
		const UINT value = *static_cast<const UINT *>(data);
		readback->Unmap(0, &noWrite);
		return value;
	};
	Require(read() == 49 + frame, "the GPU reads the native SRV, CBV and ordered UAV plus the recording context");
	const D3D12_CONSTANT_BUFFER_VIEW_DESC updated{otherConstants->GetGPUVirtualAddress(), 256};
	device->CreateConstantBufferView(&updated, {cpuBase + 2 * stride});
	Require(read() == 51 + frame, "replay follows the native table without a CPU descriptor lookup or copy");
	DX12StageGates::effective.store(coverage, std::memory_order_relaxed);
}

class FaceNativeFixtureBindings
{
public:
	ComPtr<ID3D12DescriptorHeap> heap;
	std::array<ComPtr<ID3D12Resource>, 6> buffers;
	UINT stride = 0;

	void Create(ID3D12Device *device, const std::filesystem::path &directory)
	{
		constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		const D3D12_DESCRIPTOR_HEAP_DESC desc{type, 12, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
		stride = device->GetDescriptorHandleIncrementSize(type);
		const std::array names{L"native-expression-cbv.buf", L"second-expression-cbv.buf",
			L"native-expression-deltas.buf", L"native-geometry.buf", L"native-blend.buf", L"owner-palette.buf"};
		std::array<UINT, names.size()> sizes{};
		for (size_t i = 0; i < names.size(); ++i) {
			std::vector<unsigned char> data;
			Require(ReadFileBytes((directory / names[i]).c_str(), &data) && !data.empty() && data.size() <= UINT_MAX,
				"read the opaque native compute input");
			sizes[i] = static_cast<UINT>(data.size());
			buffers[i] = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, i < 2 ? 256 : sizes[i]);
			void *mapped = nullptr;
			const D3D12_RANGE noRead{};
			Check(buffers[i]->Map(0, &noRead, &mapped));
			memcpy(mapped, data.data(), i < 2 ? (std::min)(256u, sizes[i]) : sizes[i]);
			buffers[i]->Unmap(0, nullptr);
		}
		const auto start = heap->GetCPUDescriptorHandleForHeapStart();
		const auto srv = [&](UINT dest, UINT buffer, UINT element) {
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Buffer.StructureByteStride = element;
			view.Buffer.NumElements = sizes[buffer] / element;
			device->CreateShaderResourceView(buffers[buffer].Get(), &view, {start.ptr + SIZE_T(dest) * stride});
		};
		for (UINT table = 0; table < 3; ++table) {
			const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{buffers[table == 1 ? 1 : 0]->GetGPUVirtualAddress(), 256};
			device->CreateConstantBufferView(&cbv, {start.ptr + SIZE_T(table * 4) * stride});
			srv(table * 4 + 1, table == 2 ? 3 : 2, 40);
			srv(table * 4 + 2, 4, 32);
			srv(table * 4 + 3, 5, 64);
		}
	}

	void Bind(ID3D12GraphicsCommandList *list, UINT table) const
	{
		auto start = heap->GetGPUDescriptorHandleForHeapStart();
		auto *bound = heap.Get();
		list->SetDescriptorHeaps(1, &bound);
		list->SetComputeRootDescriptorTable(0, {start.ptr + UINT64(table * 4) * stride});
	}
};

class BodyWorldFixtureBindings
{
public:
	ComPtr<ID3D12DescriptorHeap> heap;
	ComPtr<ID3D12RootSignature> root;
	std::array<ComPtr<ID3D12Resource>, 2> buffers;
	UINT stride = 0;

	void Create(ID3D12Device *device, const std::filesystem::path &directory)
	{
		const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0};
		D3D12_ROOT_PARAMETER table{};
		table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		table.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		table.DescriptorTable = {1, &range};
		const D3D12_ROOT_SIGNATURE_DESC signature{1, &table};
		ComPtr<ID3DBlob> blob;
		Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
		Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
		constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		const D3D12_DESCRIPTOR_HEAP_DESC desc{type, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
		stride = device->GetDescriptorHandleIncrementSize(type);
		const auto base = heap->GetCPUDescriptorHandleForHeapStart();
		for (UINT i = 0; i < buffers.size(); ++i) {
			std::vector<unsigned char> data;
			Require(ReadFileBytes((directory / (i ? L"owner-cbv.buf" : L"donor-cbv.buf")).c_str(), &data) &&
				data.size() == 512, "load the captured vertex shader constants");
			buffers[i] = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 512);
			void *mapped = nullptr;
			const D3D12_RANGE noRead{};
			Check(buffers[i]->Map(0, &noRead, &mapped));
			memcpy(mapped, data.data(), data.size());
			buffers[i]->Unmap(0, nullptr);
			const D3D12_CONSTANT_BUFFER_VIEW_DESC view{buffers[i]->GetGPUVirtualAddress(), 512};
			device->CreateConstantBufferView(&view, {base.ptr + SIZE_T(i) * stride});
		}
	}

	void Bind(ID3D12GraphicsCommandList *list, UINT slot) const
	{
		auto *heapPtr = heap.Get();
		list->SetDescriptorHeaps(1, &heapPtr);
		list->SetGraphicsRootSignature(root.Get());
		const auto base = heap->GetGPUDescriptorHandleForHeapStart();
		list->SetGraphicsRootDescriptorTable(0, {base.ptr + UINT64(slot) * stride});
	}
};

void TestRecordedSkinFixture(ID3D12Device *device, const std::filesystem::path &config)
{
	std::vector<unsigned char> expected;
	Require(ReadFileBytes((config.parent_path() / L"expected-vertices.buf").c_str(), &expected) &&
		!expected.empty() && expected.size() % sizeof(float) == 0 && expected.size() <= UINT_MAX,
		"load the expected skinned vertices");
	Require(DX12ModRuntimeLoad(config.c_str()), "load the GPU skin compute chain");
	const bool nativeTables = config.filename() == L"face-native-history-test.ini";
	const bool vertexTable = config.filename() == L"body-native-world-test.ini";
	if (nativeTables || vertexTable) {
		Bunny::IniDocument settings;
		Require(settings.Parse(L"[DX12Gates]\ndescriptor_cbv=0\ndescriptor_mirror=0\n"), "parse native table test gates");
		DX12StageGates::Configure(settings, false);
	}
	DX12ModRefreshRuntimeStateAfterReload();
	DX12ConfigureNativePaletteTracking(true);

	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap skin fixture device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 1}};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{nativeTables ? 1u : 0u, nativeTables ? &table : nullptr};
	ComPtr<ID3DBlob> signature, shader;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char empty[] = "[numthreads(1,1,1)] void main() {}";
	Check(D3DCompile(empty, sizeof(empty) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
	compute.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	compute.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pipeline)));

	constexpr UINT nativeStride = 40;
	constexpr UINT paletteStride = 64;
	const auto owner = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, nativeStride);
	const auto donor = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, nativeStride);
	const auto publish = [&](ID3D12Resource *resource, const wchar_t *file) {
		std::vector<unsigned char> bytes;
		Require(ReadFileBytes((config.parent_path() / file).c_str(), &bytes) &&
			!bytes.empty() && bytes.size() % paletteStride == 0, "load a captured native palette");
		DX12DescriptorSummary output;
		output.kind = "UAV";
		output.resource = DX12WrapperRuntimeUtils::UnwrapResource(resource);
		output.gpuVirtualAddress = resource->GetGPUVirtualAddress();
		output.viewSize = nativeStride;
		output.structureByteStride = nativeStride;
		DX12PublishNativeDrawPalette(output, DX12ModGetReloadGenerationFast(), paletteStride, std::move(bytes));
	};
	publish(owner.Get(), L"owner-palette.buf");
	publish(donor.Get(), L"donor-palette.buf");
	const auto commands = [&](ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
		const wchar_t *section, DX12ModIaReplacement &replacement) {
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
		DX12IaHashState ia;
		ia.vertexBuffers.push_back({0, 0, {resource->GetGPUVirtualAddress(), nativeStride, nativeStride}});
		DX12CommandListExecutor executor(device, native, ia, {}, &replacement);
		executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {section}, {}}, true);
	};
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.list->SetComputeRootSignature(root.Get());
	recording.list->SetPipelineState(pipeline.Get());
	FaceNativeFixtureBindings native;
	if (nativeTables) {
		native.Create(wrapped.Get(), config.parent_path());
		native.Bind(recording.list.Get(), 0);
	}
	BodyWorldFixtureBindings world;
	if (vertexTable) {
		world.Create(wrapped.Get(), config.parent_path());
		world.Bind(recording.list.Get(), 0);
	}
	DX12ModIaReplacement captured, skinned;
	commands(recording.list.Get(), donor.Get(), L"CommandListFixtureCaptureDonor", captured);
	Require(DX12CustomComputeBufferSnapshotSize(recording.list.Get(), L"ResourcePortHeadNative", nullptr) != 0,
		"the donor draw publishes a native palette in its recording");
	const bool morphHistory = gCommandLists.contains(L"CommandListFixtureUpdateMorph");
	if (morphHistory) {
		Require(DX12CustomComputeBufferSnapshotSize(recording.list.Get(), L"ResourceFaceMorphWeights", nullptr) == 128,
			"initial morph dispatch publishes its recording-scoped weights");
		if (nativeTables)
			native.Bind(recording.list.Get(), 1);
		commands(recording.list.Get(), donor.Get(), L"CommandListFixtureUpdateMorph", captured);
		Require(DX12CustomComputeBufferSnapshotSize(recording.list.Get(), L"ResourceFaceMorphWeights", nullptr) == 128,
			"a separate morph invocation updates the same recording-scoped weights");
	}
	List independent(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	independent.list->SetComputeRootSignature(root.Get());
	independent.list->SetPipelineState(pipeline.Get());
	DX12ModIaReplacement fallback;
	if (morphHistory)
		Require(!DX12CustomComputeBufferSnapshotSize(independent.list.Get(), L"ResourceFaceMorphWeights", nullptr),
			"another command list cannot see this recording's morph weights");
	commands(independent.list.Get(), owner.Get(), L"CommandListFixtureSkin", fallback);
	if (vertexTable)
		Require(!DX12CustomComputeBufferSnapshotSize(independent.list.Get(), L"ResourceBodyDonorWorld", nullptr) &&
			fallback.vertexBuffers.size() == 1, "the original bind-pose anchor can draw before the donor");
	else
		Require(fallback.vertexBuffers.empty(), "a different recording cannot reuse the donor palette");
	Check(independent.list->Close());
	if (nativeTables)
		native.Bind(recording.list.Get(), 2);
	if (vertexTable)
		world.Bind(recording.list.Get(), 1);
	commands(recording.list.Get(), owner.Get(), L"CommandListFixtureSkin", skinned);
	DX12DiagLog::Flush();
	Require(skinned.vertexBufferStartSlot == 0 && skinned.vertexBuffers.size() == 1 &&
		skinned.vertexBuffers[0].SizeInBytes == expected.size() && skinned.retainedResources.size() == 1,
		"the GPU shader chain provides a complete vertex stream");
	auto *output = skinned.retainedResources.front();
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, expected.size());
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE};
	recording.list->ResourceBarrier(1, &barrier);
	recording.list->CopyBufferRegion(readback.Get(), 0, output, 0, expected.size());
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	recording.list->ResourceBarrier(1, &barrier);
	Check(recording.list->Close());
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());

	void *mapped = nullptr;
	const D3D12_RANGE read{0, expected.size()}, noWrite{};
	Check(readback->Map(0, &read, &mapped));
	float maxError = 0.f;
	for (size_t offset = 0; offset < expected.size(); offset += sizeof(float)) {
		float reference, observed;
		memcpy(&reference, expected.data() + offset, sizeof(reference));
		memcpy(&observed, static_cast<const unsigned char *>(mapped) + offset, sizeof(observed));
		Require(std::isfinite(observed), "skinning readback contains a non-finite value");
		maxError = (std::max)(maxError, std::abs(reference - observed));
	}
	readback->Unmap(0, &noWrite);
	DX12ConfigureNativePaletteTracking(false);
	printf("GPU skin readback bytes=%zu max_abs_error=%g\n", expected.size(), maxError);
	Require(maxError < 0.00005f, "GPU skin readback matches the independent reference");
}

void TestRecordedClothFixture(ID3D12Device *device, const std::filesystem::path &config)
{
	Require(DX12ModRuntimeLoad(config.c_str()), "load the capture-based cloth compute fixture");
	DX12ModRefreshRuntimeStateAfterReload();
	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap cloth fixture device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));

	const auto fixtureName = config.filename().wstring();
	const bool scopedSkin = fixtureName == L"runtime-fixture-compiled-body-skin-scoped-anchor.ini";
	std::vector<unsigned char> nativeBytes, wearBytes;
	Require(ReadFileBytes((config.parent_path() / L"native.buf").c_str(), &nativeBytes) &&
		ReadFileBytes((config.parent_path() / L"map.buf").c_str(), &wearBytes) &&
		!nativeBytes.empty() && nativeBytes.size() == wearBytes.size() * 10 &&
		nativeBytes.size() <= UINT_MAX, "load the native vertex stream and cloth particle map");
	const UINT64 vertexOffset = scopedSkin ? 0 : 64;
	const auto upload = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, nativeBytes.size());
	const auto vertices = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_DEFAULT, vertexOffset + nativeBytes.size());
	void *uploadData = nullptr;
	const D3D12_RANGE noRead{};
	Check(upload->Map(0, &noRead, &uploadData));
	memcpy(uploadData, nativeBytes.data(), nativeBytes.size());
	upload->Unmap(0, nullptr);
	recording.list->CopyBufferRegion(vertices.Get(), vertexOffset, upload.Get(), 0, nativeBytes.size());
	D3D12_RESOURCE_BARRIER vertexBarrier{};
	vertexBarrier.Transition = {vertices.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
	recording.list->ResourceBarrier(1, &vertexBarrier);
	const D3D12_VERTEX_BUFFER_VIEW view{vertices->GetGPUVirtualAddress() + vertexOffset,
		static_cast<UINT>(nativeBytes.size()), 40};
	recording.list->IASetVertexBuffers(0, 1, &view);
	if (scopedSkin) {
		std::vector<unsigned char> ownerPose;
		Require(ReadFileBytes((config.parent_path() / L"palette-Owner.buf").c_str(), &ownerPose) &&
			ownerPose.size() == 133 * 64, "load the capture-based native owner palette");
		DX12DescriptorSummary output;
		output.kind = "UAV";
		output.resource = DX12WrapperRuntimeUtils::UnwrapResource(vertices.Get());
		output.gpuVirtualAddress = view.BufferLocation;
		output.viewSize = view.SizeInBytes;
		output.structureByteStride = view.StrideInBytes;
		DX12ConfigureNativePaletteTracking(true);
		DX12PublishNativeDrawPalette(output, DX12ModGetReloadGenerationFast(), 64, std::move(ownerPose));
	}

	ComPtr<ID3D12Resource> ownerWorld;
	ComPtr<ID3D12Resource> donorWorld;
	ComPtr<ID3D12RootSignature> graphicsRoot;
	ComPtr<ID3D12DescriptorHeap> graphicsHeap;
	const bool testsBodySkin = fixtureName.starts_with(L"runtime-fixture-compiled-body-skin-");
	const bool recordingDonor = fixtureName == L"runtime-fixture-compiled-body-recording-rebase.ini" ||
		fixtureName == L"runtime-fixture-compiled-body-skin-rebase.ini";
	if (recordingDonor || config.filename() == L"runtime-fixture-compiled-body-rebase.ini") {
		std::vector<unsigned char> matrices;
		Require(ReadFileBytes((config.parent_path() / L"fixture-body-owner-cb1.buf").c_str(), &matrices) &&
			matrices.size() == 512, "load the fixture graphics constants");
		ownerWorld = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, matrices.size());
		void *mapped = nullptr;
		Check(ownerWorld->Map(0, &noRead, &mapped));
		memcpy(mapped, matrices.data(), matrices.size());
		ownerWorld->Unmap(0, nullptr);
		const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1, 0, 0};
		D3D12_ROOT_PARAMETER graphics[2]{};
		for (auto &parameter : graphics) {
			parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			parameter.DescriptorTable = {1, &range};
		}
		graphics[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		graphics[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		const D3D12_ROOT_SIGNATURE_DESC graphicsDesc{2, graphics};
		ComPtr<ID3DBlob> encoded;
		Check(D3D12SerializeRootSignature(&graphicsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &encoded, nullptr));
		Check(wrapped->CreateRootSignature(0, encoded->GetBufferPointer(), encoded->GetBufferSize(),
			IID_PPV_ARGS(&graphicsRoot)));
		const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, recordingDonor ? 3u : 2u,
			D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		Check(wrapped->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&graphicsHeap)));
		const auto increment = wrapped->GetDescriptorHandleIncrementSize(heapDesc.Type);
		const auto cpu = graphicsHeap->GetCPUDescriptorHandleForHeapStart();
		const auto gpu = graphicsHeap->GetGPUDescriptorHandleForHeapStart();
		const D3D12_CONSTANT_BUFFER_VIEW_DESC owner{ownerWorld->GetGPUVirtualAddress(), 512};
		const D3D12_CONSTANT_BUFFER_VIEW_DESC decoy{owner.BufferLocation + 256, 256};
		wrapped->CreateConstantBufferView(&owner, cpu);
		wrapped->CreateConstantBufferView(&decoy, {cpu.ptr + increment});
		ID3D12DescriptorHeap *heaps[]{graphicsHeap.Get()};
		recording.list->SetDescriptorHeaps(1, heaps);
		recording.list->SetGraphicsRootSignature(graphicsRoot.Get());
		recording.list->SetGraphicsRootDescriptorTable(1, {gpu.ptr + increment});
		if (recordingDonor) {
			Require(ReadFileBytes((config.parent_path() / L"fixture-body-donor-cb1.buf").c_str(), &matrices) &&
				matrices.size() == 512, "load the fixture donor graphics constants");
			donorWorld = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, matrices.size());
			Check(donorWorld->Map(0, &noRead, &mapped));
			memcpy(mapped, matrices.data(), matrices.size());
			donorWorld->Unmap(0, nullptr);
			const D3D12_CONSTANT_BUFFER_VIEW_DESC donor{donorWorld->GetGPUVirtualAddress(), 512};
			wrapped->CreateConstantBufferView(&donor, {cpu.ptr + SIZE_T(2) * increment});
			recording.list->SetGraphicsRootDescriptorTable(0, {gpu.ptr + UINT64{2} * increment});
			DX12ModIaReplacement donorReplacement;
			Require(RunNamedCommandList(device, native, L"CommandListFixtureCaptureBodyDonor",
				&donorReplacement, nullptr), "first matched draw publishes a recording-scoped CBV");
			Require(DX12CustomComputeBufferSnapshotSize(native, L"ResourceFixtureCapturedDonor", nullptr) == 512,
				"the following matched draw can see the recorded donor");
			List independent(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
			Require(DX12CustomComputeBufferSnapshotSize(independent.list.Get(),
				L"ResourceFixtureCapturedDonor", nullptr) == 0,
				"a different recording cannot use those donor constants");
			Check(independent.list->Close());
		}
		recording.list->SetGraphicsRootDescriptorTable(0, gpu);
	}

	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	ComPtr<ID3DBlob> signature, shader;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char empty[] = "[numthreads(1,1,1)] void main() {}";
	Check(D3DCompile(empty, sizeof(empty) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
	compute.pRootSignature = root.Get();
	compute.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pipeline)));
	recording.list->SetComputeRootSignature(root.Get());
	recording.list->SetPipelineState(pipeline.Get());
	DX12IaHashState iaState;
	iaState.vertexBuffers.push_back({0, 0, view});
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor executor(device, native, iaState, {}, &replacement);
	executor.RunCommandListLinks(Bunny::CommandListLinks{{}, {L"CommandListClothComputeFixture"}, {}}, true);
	Require(executor.Changed(),
		"record the source cloth shaders through the mod command-list runtime");

	const auto state = EnsureLoadedResourceForPreSkin(device, L"ResourceFixtureState");
	const auto mesh = EnsureLoadedResourceForPreSkin(device, L"ResourceFixtureVertices");
	Require(state && state->uavResource && mesh && mesh->uavResource, "cloth runtime produced state and vertex buffers");
	const auto stateBytes = UINT64{96 * sizeof(float)};
	const auto meshBytes = mesh->uavByteWidth;
	const auto palette = EnsureLoadedResourceForPreSkin(device, L"ResourceFixtureSelect2");
	const auto paletteBytes = palette && palette->uavResource ? palette->uavByteWidth : 0;
	const auto skin = testsBodySkin && !scopedSkin ?
		EnsureLoadedResourceForPreSkin(device, L"ResourceFixtureBodySkinOutput") : DX12LoadedResourceRead{};
	auto *skinResource = skin ? skin->uavResource : nullptr;
	UINT64 skinBytes = skin && skinResource ? skin->uavByteWidth : 0;
	if (scopedSkin) {
		Require(replacement.vertexBufferStartSlot == 0 && replacement.vertexBuffers.size() == 1 &&
			replacement.vertexBuffers[0].StrideInBytes == 40 && replacement.retainedResources.size() == 1,
			"bind the GPU skin result directly as the 40-byte vertex stream");
		skinResource = replacement.retainedResources.front();
		skinBytes = replacement.vertexBuffers[0].SizeInBytes;
	}
	Require(!testsBodySkin || skinBytes == meshBytes, "the original body shader produced one complete skinning buffer");
	const auto shaders = gCustomShaderElementSnapshot.load(std::memory_order_acquire);
	const bool testsPalette = shaders && std::any_of(shaders->begin(), shaders->end(), [](const auto &entry) {
		const auto name = Bunny::IniDocumentText::ToLower(entry.first);
		return name.starts_with(L"customshaderfixturebodypalette");
	});
	Require(!testsPalette || paletteBytes, "a configured palette pass must produce its GPU buffer");
	const auto readbackBytes = stateBytes + meshBytes + paletteBytes + skinBytes;
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, readbackBytes);
	D3D12_RESOURCE_BARRIER transitions[4]{};
	transitions[0].Transition = {state->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	transitions[1].Transition = {mesh->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	UINT transitionCount = 2;
	if (paletteBytes) {
		transitions[transitionCount++].Transition = {palette->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	}
	if (skinBytes) {
		transitions[transitionCount++].Transition = {skinResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			scopedSkin ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_COPY_SOURCE};
	}
	recording.list->ResourceBarrier(transitionCount, transitions);
	recording.list->CopyBufferRegion(readback.Get(), 0, state->uavResource, 0, stateBytes);
	recording.list->CopyBufferRegion(readback.Get(), stateBytes, mesh->uavResource, 0, meshBytes);
	if (paletteBytes)
		recording.list->CopyBufferRegion(readback.Get(), stateBytes + meshBytes, palette->uavResource, 0, paletteBytes);
	if (skinBytes)
		recording.list->CopyBufferRegion(readback.Get(), stateBytes + meshBytes + paletteBytes,
			skinResource, 0, skinBytes);
	if (scopedSkin) {
		auto &barrier = transitions[transitionCount - 1];
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		recording.list->ResourceBarrier(1, &barrier);
		DX12ConfigureNativePaletteTracking(false);
	}
	Check(recording.list->Close());
	const auto queue = Queue(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());

	Require(meshBytes == nativeBytes.size(), "the cloth output covers the native vertex stream");
	void *mapped = nullptr;
	const D3D12_RANGE read{0, static_cast<SIZE_T>(readbackBytes)};
	Check(readback->Map(0, &read, &mapped));
	std::array<float, 96> values{};
	memcpy(values.data(), mapped, sizeof(values));
	const auto *positions = static_cast<const unsigned char *>(mapped) + stateBytes;
	const auto *originalSkin = skinBytes ? positions + meshBytes + paletteBytes : nativeBytes.data();
	float paletteError = 0.f;
	if (paletteBytes) {
		std::vector<unsigned char> expected;
		Require(ReadFileBytes((config.parent_path() / L"expected-palette.buf").c_str(), &expected) &&
			expected.size() == paletteBytes && paletteBytes % sizeof(float) == 0,
			"load the reference for the generated GPU palette");
		const auto *observed = positions + meshBytes;
		for (size_t offset = 0; offset < paletteBytes; offset += sizeof(float)) {
			float a = 0.f, b = 0.f;
			memcpy(&a, observed + offset, sizeof(a));
			memcpy(&b, expected.data() + offset, sizeof(b));
			Require(std::isfinite(a), "generated palette rows are finite");
			paletteError = (std::max)(paletteError, std::abs(a - b));
		}
	}
	float skinError = 0.f;
	if (skinBytes) {
		std::vector<unsigned char> expected;
		Require(ReadFileBytes((config.parent_path() / L"expected-body-skin.buf").c_str(), &expected) &&
			expected.size() == skinBytes && skinBytes % sizeof(float) == 0,
			"load the reference for original body skinning");
		for (size_t offset = 0; offset < skinBytes; offset += sizeof(float)) {
			float a = 0.f, b = 0.f;
			memcpy(&a, originalSkin + offset, sizeof(a));
			memcpy(&b, expected.data() + offset, sizeof(b));
			Require(std::isfinite(a), "GPU skinned vertex components are finite");
			skinError = (std::max)(skinError, std::abs(a - b));
		}
	}
	size_t shifted = 0, untouched = 0;
	for (size_t i = 0; i < wearBytes.size() / sizeof(UINT); ++i) {
		UINT particle = 0;
		memcpy(&particle, wearBytes.data() + i * sizeof(UINT), sizeof(particle));
		const auto *before = originalSkin + i * 40;
		const auto *after = positions + i * 40;
		if (particle >= 2450) {
			untouched += memcmp(before, after, 40) == 0;
		} else {
			std::array<float, 3> oldPosition{}, newPosition{};
			memcpy(oldPosition.data(), before, sizeof(oldPosition));
			memcpy(newPosition.data(), after, sizeof(newPosition));
			shifted += std::abs(newPosition[0] - oldPosition[0] - 0.03f) < 0.00002f &&
				std::abs(newPosition[1] - oldPosition[1]) < 0.00002f &&
				std::abs(newPosition[2] - oldPosition[2]) < 0.00002f;
		}
	}
	const D3D12_RANGE noWrite{};
	readback->Unmap(0, &noWrite);
	printf("cloth runtime particles=%g edges=%g triangles=%g valid=%g startup=%g epoch=%g shifted=%zu untouched=%zu\n",
		values[92], values[93], values[94], values[95], values[7], values[8], shifted, untouched);
	if (paletteBytes) {
		printf("body palette GPU readback bytes=%llu max_abs_error=%.8g\n",
			static_cast<unsigned long long>(paletteBytes), paletteError);
		Require(paletteError < 0.00002f, "the original palette shader matches the CPU reference");
	}
	if (skinBytes) {
		printf("body skin GPU readback bytes=%llu max_abs_error=%.8g\n",
			static_cast<unsigned long long>(skinBytes), skinError);
		Require(skinError < 0.00005f, "the original body skin shader matches the CPU reference");
	}
	if (recordingDonor) {
		Check(recording.allocator->Reset());
		Check(recording.list->Reset(recording.allocator.Get(), nullptr));
		Require(DX12CustomComputeBufferSnapshotSize(native, L"ResourceFixtureCapturedDonor", nullptr) == 0,
			"reset invalidates donor constants on a reused command list");
		Check(recording.list->Close());
	}
	Require(values[92] == 2450 && values[93] == 14037 && values[94] == 11684 &&
		values[95] == 1 && values[7] == 1 && values[8] == 1 && shifted == 7616 && untouched == 184496,
		"production command-list runtime reproduces the cloth fixture");
}

void TestImmutableUploadAllocator(ID3D12Device *device)
{
	std::array<unsigned char, 80> vertices{};
	DX12UploadPageAllocator uploads;
	ComPtr<ID3D12Resource> first, second;
	D3D12_GPU_VIRTUAL_ADDRESS firstAddress = 0, secondAddress = 0;
	Require(uploads.Allocate(device, vertices.data(), 80, first.GetAddressOf(), &firstAddress, 40, 128 * 1024) &&
		uploads.Allocate(device, vertices.data(), 80, second.GetAddressOf(), &secondAddress, 40, 128 * 1024) &&
		first.Get() == second.Get() && firstAddress == first->GetGPUVirtualAddress() &&
		secondAddress == firstAddress + 80, "append immutable vertex packets at structured-buffer row offsets");
	uploads.Reset();
	Require(uploads.Allocate(device, vertices.data(), 80, first.ReleaseAndGetAddressOf(), &firstAddress) &&
		first->GetDesc().Width == 64 * 1024 && firstAddress == first->GetGPUVirtualAddress(),
		"non-palette uploads keep the original 64 KiB default");
}

struct ComputePipelineStream
{
	alignas(void *) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE rootType = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
	ID3D12RootSignature *root = nullptr;
	alignas(void *) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE shaderType = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
	D3D12_SHADER_BYTECODE shader{};
};

void CountPipelineDestruction(ID3D12PipelineState *pipeline, std::atomic<UINT> &counter)
{
	ComPtr<ID3DDestructionNotifier> notifier;
	Check(pipeline->QueryInterface(IID_PPV_ARGS(&notifier)));
	UINT callback;
	Check(notifier->RegisterDestructionCallback([](void *ptr) {
		static_cast<std::atomic<UINT> *>(ptr)->fetch_add(1);
	}, &counter, &callback));
}

void TestRecordedPipelineLifetime(ID3D12Device *device, ID3D12Device *wrapped,
	ID3D12RootSignature *root, ID3DBlob *gameCode)
{
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root;
	desc.CS = {gameCode->GetBufferPointer(), gameCode->GetBufferSize()};
	ComPtr<ID3D12PipelineState> game;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&game)));
	auto *nativeGame = DX12WrapperRuntimeUtils::UnwrapPipelineState(game.Get());
	auto binary = DX12ModGetReplacementPipelineState(nativeGame);
	Require(binary && binary->pipeline, "native game has the shader binary replacement");
	static std::atomic<UINT> destroyedGame{}, destroyedBinary{};
	destroyedGame = destroyedBinary = 0;
	CountPipelineDestruction(nativeGame, destroyedGame);
	CountPipelineDestruction(binary->pipeline.Get(), destroyedBinary);
	// Warm both CPU caches that previously pinned the original COM object.
	DX12GetDirectDrawPassLayout(nativeGame);
	std::shared_ptr<const std::vector<Bunny::ShaderOverrideConfig>> configs;
	std::shared_ptr<const std::vector<DX12CompiledShaderOverridePlan>> plans;
	bool miss = false;
	Require(gPsoOverridePlans.contains(nativeGame), "pipeline creation publishes the eager shader plan");
	Require(TryLoadCompiledPsoPlan(nativeGame, DX12ModGetReloadGenerationFast(), &configs, &plans, &miss),
		"warm the thread's compiled shader plan");
	List commands(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *list = commands.list.Get();
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	ComPtr<ID3D12QueryHeap> queries;
	D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
	Check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries)));
	const auto output = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	list->SetComputeRootSignature(root);
	list->SetPipelineState(game.Get());
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native);
	Require(state && state->BoundPipeline() == binary->pipeline.Get() && state->recordingPipelines,
		"the normal binding path records the physical pipeline with its allocator");
	native->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
	list->Dispatch(1, 1, 1);
	native->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
	native->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, output.Get(), 0);
	Check(list->Close());
	binary.reset();
	game.Reset();
	auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12Fence> gate;
	ComPtr<ID3D12CommandAllocator> next;
	Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
	Check(wrapped->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&next)));
	Check(queue->Wait(gate.Get(), 1));
	ID3D12CommandList *batch[]{list};
	queue->ExecuteCommandLists(1, batch);
	const HRESULT recycled = list->Reset(next.Get(), nullptr);
	const HRESULT closed = SUCCEEDED(recycled) ? list->Close() : recycled;
	const auto retainedRecords = gPsoRecords.count(nativeGame);
	const bool held = destroyedGame == 1 && retainedRecords == 0 && destroyedBinary == 0;
	fprintf(stderr, "Before fence: original destroyed=%u live records=%zu binary destroyed=%u\n",
		destroyedGame.load(), retainedRecords, destroyedBinary.load());
	Check(gate->Signal(1));
	Drain(device, queue.Get());
	Check(closed);
	Require(held, "headless submission collects the original and keeps the recorded physical pipeline alive");
	void *mapped = nullptr;
	Check(output->Map(0, nullptr, &mapped));
	const auto calls = static_cast<D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(mapped)->CSInvocations;
	D3D12_RANGE written{};
	output->Unmap(0, &written);
	Require(calls == 1, "GPU uses the one-thread replacement after the two-thread original is destroyed");
	Check(commands.allocator->Reset());
	Require(destroyedBinary == 1, "allocator reset releases the final replacement reference");
	printf("After fence: CS invocations=%llu binary destroyed after allocator reset=%u\n",
		static_cast<unsigned long long>(calls), destroyedBinary.load());
}

void TestPipelineLifetime(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrapped = device;
	void *object = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &object), "wrap pipeline lifetime device");
	wrapped.Attach(static_cast<ID3D12Device *>(object));
	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	ComPtr<ID3DBlob> serialized;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	std::array<ComPtr<ID3DBlob>, 2> code;
	std::array<UINT64, 2> hashes;
	for (size_t i = 0; i < code.size(); ++i) {
		const std::string shader = "[numthreads(" + std::to_string(i + 1) + ",1,1)] void main() {}";
		Check(D3DCompile(shader.data(), shader.size(), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code[i], nullptr));
		hashes[i] = DX12ModHashShaderBytecode(code[i]->GetBufferPointer(), code[i]->GetBufferSize());
	}
	const auto fixture = std::filesystem::current_path() / (L"lifetime-" + std::to_wstring(GetCurrentProcessId()) +
		L"-" + std::to_wstring(GetTickCount64()));
	const auto fixes = fixture / L"ShaderFixes";
	Require(std::filesystem::create_directories(fixes), "create PSO lifetime fixture");
	const auto config = fixture / L"d3dx.ini";
	std::ofstream(config) << "[ShaderOverrideLifetime]\nhash=" << std::hex << hashes[0] << "\nhandling=skip\n"
		<< "[ShaderOverrideLifetimeReplay]\nhash=" << hashes[1] << "\nchecktextureoverride=cs-t0\n";
	Require(DX12ModRuntimeLoad(config.c_str()), "load PSO lifetime configuration");
	DX12ModRefreshRuntimeStateAfterReload();

	static std::atomic<UINT> destroyed{};
	destroyed = 0;
	std::unordered_map<ID3D12PipelineState *, UINT64> seen;
	size_t reusedWithDifferentShader = 0;
	const size_t baseline = gPsoRecords.size();
	for (size_t round = 0; round < 12; ++round) {
		std::vector<ComPtr<ID3D12PipelineState>> owners(16);
		std::vector<ID3D12PipelineState *> address;
		std::vector<UINT64> history;
		for (size_t i = 0; i < owners.size(); ++i) {
			const size_t stage = (round + i) % 2;
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			desc.pRootSignature = root.Get();
			desc.CS = {code[stage]->GetBufferPointer(), code[stage]->GetBufferSize()};
			Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&owners[i])));
			auto *native = DX12WrapperRuntimeUtils::UnwrapPipelineState(owners[i].Get());
			CountPipelineDestruction(native, destroyed);
			DX12PsoShaderInfo info;
			Require(DX12GetPipelineStateShaderInfo(native, &info) && info.cs == hashes[stage], "live shader identity");
			const auto decision = DX12CommandListRuntime::BuildDispatchDecision(native, true, false);
			Require(decision.computeShaderHash == hashes[stage] && decision.hasShaderOverrideSkip == (stage == 0),
				"recording thread selects the new shader and skip rule after address reuse");
			auto old = seen.find(native);
			if (old != seen.end() && old->second != info.cs)
				++reusedWithDifferentShader;
			seen[native] = info.cs;
			address.push_back(native);
			history.push_back(info.psoIndex);
		}
		ComPtr<ID3D12PipelineState> extraNative = address.front();
		std::thread releaser([&] { owners.clear(); });
		releaser.join();
		DX12ModRunPresentMaintenance();
		DX12PsoShaderInfo live;
		Require(DX12GetPipelineStateShaderInfo(extraNative.Get(), &live) && live.psoIndex == history.front() &&
			gPsoRecords.contains(extraNative.Get()), "releasing a wrapper preserves an independently retained native PSO");
		extraNative.Reset();
		DX12ModRunPresentMaintenance();
		fprintf(stderr, "PSO round %zu: destroyed=%u stored=%zu baseline=%zu\n", round, destroyed.load(), gPsoRecords.size(), baseline);
		Require(destroyed.load() == (round + 1) * address.size(), "all native game PSOs released");
		for (size_t i = 0; i < address.size(); ++i) {
			DX12PsoShaderSummary summary;
			Require(!DX12GetPipelineStateShaderInfo(address[i], &live) && !gPsoRecords.contains(address[i]) &&
				!gPsoOverridePlans.contains(address[i]) && !gShaderOverridePsoMatchCache.contains(address[i]),
				"native destruction retires live identity, creation inputs, compiled plans and match caches");
			Require(DX12GetPsoShaderSummary(history[i], &summary) && summary.hasCS, "archived shader summary survives release");
		}
		Require(gPsoRecords.size() == baseline, "live PSO registry returns to baseline");
	}
	printf("native PSOs=%u different-shader address reuses=%zu\n", destroyed.load(), reusedWithDifferentShader);
	wchar_t filename[32];
	swprintf_s(filename, L"%016llx-cs.bin", static_cast<unsigned long long>(hashes[1]));
	const auto file = fixes / filename;
	std::ofstream(file, std::ios::binary).write(static_cast<const char *>(code[0]->GetBufferPointer()), code[0]->GetBufferSize());
	Require(DX12ModRuntimeLoad(config.c_str()), "reload a binary for the submitted command list");
	DX12ModRefreshRuntimeStateAfterReload();
	TestRecordedPipelineLifetime(device, wrapped.Get(), root.Get(), code[1].Get());
	std::filesystem::remove(file);
	std::filesystem::remove(fixes);
	std::filesystem::remove(config);
	std::filesystem::remove(fixture);
}

#include "dxil_shader_regex.inc"
#include "dxbc_listing_options.inc"

void TestCachedComputePipeline(ID3D12Device *device)
{
	ComPtr<ID3D12Device2> native;
	Check(device->QueryInterface(IID_PPV_ARGS(&native)));
	ComPtr<ID3D12Device> wrapped = device;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "pipeline library device wrapper");
	wrapped.Attach(static_cast<ID3D12Device *>(pointer));
	ComPtr<ID3D12Device1> libraryDevice;
	Check(wrapped.As(&libraryDevice));
	ComPtr<ID3D12PipelineLibrary1> library;
	Check(libraryDevice->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));

	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	ComPtr<ID3DBlob> serialized, code;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char shader[] = "[numthreads(64,1,1)] void main() {}";
	Check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
	ComputePipelineStream stream;
	stream.root = root.Get();
	stream.shader = desc.CS;
	const D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{sizeof(stream), &stream};

	ComPtr<ID3D12PipelineState> source, loaded, streamed;
	Require(FAILED(library->LoadComputePipeline(L"missing", &desc, IID_PPV_ARGS(&loaded))) && !loaded,
		"a missing cache entry does not publish a pipeline");
	Check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&source)));
	Check(library->StorePipeline(L"compute", source.Get()));
	source.Reset();
	Check(native->CreatePipelineState(&streamDesc, IID_PPV_ARGS(&source)));
	Check(library->StorePipeline(L"stream", source.Get()));
	source.Reset();
	Check(library->LoadComputePipeline(L"compute", &desc, IID_PPV_ARGS(&loaded)));
	Check(library->LoadPipeline(L"stream", &streamDesc, IID_PPV_ARGS(&streamed)));
	DX12PsoShaderInfo directInfo{}, streamInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(loaded.Get()), &directInfo) &&
		directInfo.hasCS && directInfo.cs, "cached compute shader is available to mod matching and capture");
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(streamed.Get()), &streamInfo) &&
		streamInfo.hasCS && streamInfo.cs == directInfo.cs, "cached compute stream preserves the shader identity");

	const auto fixture = std::filesystem::current_path() /
		(L"cached-compute-pipeline-" + std::to_wstring(GetCurrentProcessId()));
	const auto fixes = fixture / L"ShaderFixes";
	Require(std::filesystem::create_directories(fixes), "create pipeline override fixture");
	const auto config = fixture / L"d3dx.ini";
	std::ofstream(config) << "[ShaderOverrideCachedCompute]\nhash=" << std::hex << directInfo.cs <<
		"\nchecktextureoverride=cs-t0\n";
	wchar_t filename[32];
	swprintf_s(filename, L"%016llx-cs.bin", static_cast<unsigned long long>(directInfo.cs));
	const auto dump = fixes / filename;
	std::ofstream(dump, std::ios::binary).write(static_cast<const char *>(desc.CS.pShaderBytecode), desc.CS.BytecodeLength);
	Require(DX12ModRuntimeLoad(config.c_str()), "load shader action with an exported original shader");
	const auto nativeLoaded = DX12WrapperRuntimeUtils::UnwrapPipelineState(loaded.Get());
	Require(!DX12ModGetReplacementPipelineState(nativeLoaded), "an original shader dump preserves the existing PSO");
	constexpr char changed[] = "[numthreads(32,1,1)] void main() {}";
	ComPtr<ID3DBlob> replacement;
	Check(D3DCompile(changed, sizeof(changed) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &replacement, nullptr));
	std::ofstream(dump, std::ios::binary).write(static_cast<const char *>(replacement->GetBufferPointer()),
		replacement->GetBufferSize());
	std::ofstream(config) << "[Hunting]\nhunting=0\n";
	Require(DX12ModRuntimeReload(), "discover the changed compute shader without an INI declaration");
	DX12ModRefreshRuntimeStateAfterReload();
	Require(bool(DX12ModGetReplacementPipelineState(nativeLoaded)), "real shader bytecode differences still create a replacement PSO");
	List lateObserved(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *lateList = lateObserved.list.Get();
	Require(!DX12CommandListRuntime::GetStatePtrFast(lateList), "native recorder first seen after creation");
	auto *physical = DX12CommandListStateCapture::PipelineState(lateList, nativeLoaded);
	auto *lateState = DX12CommandListRuntime::GetStatePtrFast(lateList);
	Require(physical != nativeLoaded && lateState && lateState->pipelineState == nativeLoaded &&
		lateState->BoundPipeline() == physical, "first native bind tracks both game and replacement PSOs");
	lateList->SetPipelineState(physical);
	Check(lateList->Close());

	ComPtr<ID3D12PipelineState> withFix;
	Check(wrapped->CreateComputePipelineState(&desc, IID_PPV_ARGS(&withFix)));
	DX12PsoShaderInfo fixedInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(withFix.Get()), &fixedInfo)
		&& fixedInfo.cs == directInfo.cs, "compute PSO creation retains the game shader hash");
	ComPtr<ID3D12Device2> wrapped2;
	Check(wrapped.As(&wrapped2));
	ComPtr<ID3D12PipelineState> createdStream;
	Check(wrapped2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(&createdStream)));
	List commands(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, withFix.Get());
	auto *list = commands.list.Get();
	auto *nativeList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(list));
	ComPtr<ID3D12QueryHeap> queries;
	constexpr UINT64 expected[]{32, 32, 32, 64, 64, 64, 64, 8, 16, 7, 7, 13, 16, 64, 5, 5, 5, 64, 64, 9, 9, 64, 9, 11, 64};
	D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, ARRAYSIZE(expected)};
	Check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries)));
	const auto results = Buffer(device, D3D12_HEAP_TYPE_READBACK, ARRAYSIZE(expected) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
	list->SetComputeRootSignature(root.Get());
	const auto dispatch = [&](UINT index) {
		nativeList->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, index);
		list->Dispatch(1, 1, 1);
		nativeList->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, index);
	};
	dispatch(0);
	list->SetPipelineState(createdStream.Get());
	dispatch(1);
	list->SetPipelineState(streamed.Get());
	dispatch(2);
	std::filesystem::remove(dump);
	Require(DX12ModRuntimeLoad(config.c_str()), "reload after removing compute replacement");
	list->SetPipelineState(streamed.Get());
	dispatch(3);
	list->SetPipelineState(createdStream.Get());
	dispatch(4);
	list->SetPipelineState(withFix.Get());
	dispatch(5);

	const auto dxbcText = std::filesystem::path((fixes / dump.stem()).wstring() + L"_replace.txt");
	std::ofstream(dxbcText) << "[numthreads(8,1,1)] void main() {}";
	const auto lock = CreateFileW(dxbcText.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(lock != INVALID_HANDLE_VALUE, "hold shader source across the first compute bind");
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	list->SetPipelineState(withFix.Get());
	dispatch(6);
	CloseHandle(lock);
	list->SetPipelineState(withFix.Get());
	dispatch(7);
	std::filesystem::remove(dxbcText);

	const auto dxilGameFile = fixture / L"game.hlsl";
	std::ofstream(dxilGameFile) << "[numthreads(16,1,1)] void main() {}";
	auto dxilCode = Bunny::DX12CustomShaderCompile::CompileStage(dxilGameFile.wstring(), 5, nullptr);
	Require(bool(dxilCode), "compile the game's SM6 compute shader with the shipped DXC");
	auto dxilDesc = desc;
	dxilDesc.CS = {dxilCode.data, dxilCode.size};
	ComPtr<ID3D12PipelineState> dxilGame;
	Check(wrapped->CreateComputePipelineState(&dxilDesc, IID_PPV_ARGS(&dxilGame)));
	list->SetPipelineState(dxilGame.Get());
	dispatch(8);
	wchar_t dxilName[40];
	swprintf_s(dxilName, L"%016llx-cs_replace.txt", DX12ModHashShaderBytecode(dxilCode.data, dxilCode.size));
	const auto dxilText = fixes / dxilName;
	auto dxilBinary = dxilText;
	dxilBinary.replace_extension(L".bin");
	const auto included = fixes / L"threads.h";
	std::ofstream(included) << "#define THREADS 7\n";
	std::ofstream(dxilText) << "#include \"threads.h\"\n[numthreads(THREADS,1,1)] void main() {}";
	std::ostringstream indirectRules;
	indirectRules << "[Rendering]\ncache_shaders=1\n[Constants]\nglobal $ihash=0\nglobal $iregex=0\n"
		"[ShaderOverrideIndirect]\nhash=" << std::hex << DX12ModHashShaderBytecode(dxilCode.data, dxilCode.size) <<
		"\nif draw_type == 9\n$ihash=$ihash+1\nendif\n"
		"[ShaderRegexIndirect]\nshader_model=cs_6_0\nif draw_type == 9\n$iregex=$iregex+1\nendif\n";
	std::ofstream(config) << indirectRules.str() << "[ShaderRegexMasked]\nshader_model=cs_6_0\nps-t0=null\n";
	const auto indirectSignature = DX12IndirectCommand::CreateSignature(wrapped.Get(),
		D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS));
	Require(bool(indirectSignature), "create indirect signature for explicit DXIL replacement");
	const auto noWork = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_DISPATCH_ARGUMENTS));
	const auto checkIndirect = [&](bool masked) {
		MigotoCommandVmUtils::State vm;
		const auto hashHits = vm.Evaluate(L"$ihash"), regexHits = vm.Evaluate(L"$iregex");
		list->ExecuteIndirect(indirectSignature.Get(), 0, noWork.Get(), 0, nullptr, 0);
		Require(vm.Evaluate(L"$ihash") == hashHits + 1 && vm.Evaluate(L"$iregex") == regexHits + !masked,
			"explicit DXIL shader fixes mask only regex commands on ExecuteIndirect");
	};
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	list->SetPipelineState(dxilGame.Get());
	dispatch(9);
	checkIndirect(true);
	std::ofstream(config) << indirectRules.str();
	std::vector<unsigned char> dxilBytes;
	std::string targetModel;
	Require(ReadFileBytes(dxilBinary.c_str(), &dxilBytes) &&
		dx12_shader_parse::GetDxilShaderModel(dxilBytes.data(), dxilBytes.size(), &targetModel) && targetModel == "cs_6_0",
		"SM6 cache contains DXIL in the original shader model");
	std::filesystem::remove(dxilBinary);
	std::filesystem::remove(included);
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	list->SetPipelineState(dxilGame.Get());
	dispatch(10);
	Require(!std::filesystem::exists(dxilBinary), "DXC include error leaves no cache");
	std::filesystem::remove(dxilText);
	const auto csAsm = std::filesystem::path((fixes / dump.stem()).wstring() + L".txt");
	const auto sm6Asm = fixes / (std::wstring(dxilName, 19) + L".txt");
	constexpr char computeListing[] = "cs_5_0\ndcl_thread_group 13, 1, 1\nret\n";
	std::ofstream(csAsm) << computeListing;
	std::ofstream(sm6Asm) << computeListing;
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	list->SetPipelineState(withFix.Get());
	dispatch(11);
	ComPtr<ID3D12PipelineState> cleanDxil;
	Check(wrapped->CreateComputePipelineState(&dxilDesc, IID_PPV_ARGS(&cleanDxil)));
	list->SetPipelineState(cleanDxil.Get());
	dispatch(12); // Never feed a DXIL game container to the DXBC assembler.
	checkIndirect(false);
	std::ofstream(config) << "[Rendering]\ncache_shaders=1\n";
	Require(!std::filesystem::exists(fixes / (std::wstring(dxilName, 19) + L".bin")), "rejected DXIL assembly leaves no cache");
	std::filesystem::remove(csAsm);
	std::filesystem::remove(dump);
	std::filesystem::remove(sm6Asm);
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	list->SetPipelineState(withFix.Get());
	dispatch(13);

	wchar_t module[MAX_PATH]{};
	Require(GetModuleFileNameW(DX12RuntimeState::GetModule(), module, ARRAYSIZE(module)) > 0, "locate the audit module");
	const auto custom = fixture / L"Selected";
	const auto relative = custom.lexically_relative(std::filesystem::path(module).parent_path());
	const auto select = [&](const std::string &value) {
		std::ofstream(config) << "[Rendering]\noverride_directory=" << value << "\n";
	};
	select(relative.generic_string());
	Require(DX12ModRuntimeLoad(config.c_str()) && DX12GetShaderFixesDirectory() == custom.native()
		&& std::filesystem::is_directory(custom), "relative directory is created beside the module even with a separate main INI");
	const auto selectedSource = custom / dxbcText.filename();
	std::ofstream(selectedSource) << "[numthreads(5,1,1)] void main() {}";
	const auto bindAndDispatch = [&](UINT index) {
		list->SetPipelineState(withFix.Get());
		dispatch(index);
	};
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	bindAndDispatch(14);
	std::ofstream(selectedSource) << "#error keep the previous five threads";
	select(relative.generic_string() + "/./");
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	bindAndDispatch(15);
	Require(!DX12ModRuntimeLoad((fixture / L"missing.ini").c_str()) && DX12GetShaderFixesDirectory() == custom.native(),
		"failed config load preserves the selected directory");
	bindAndDispatch(16);
	DX12RequestShaderDump();
	Require(DX12ShaderDumpIsCaptureRequested(), "arm a dump before the directory changes");
	const auto blocked = fixture / L"ordinary-file";
	std::ofstream(blocked) << "occupied";
	select(blocked.string());
	bool warnings = false;
	Require(DX12ModRuntimeLoad(config.c_str(), nullptr, &warnings) && warnings &&
		DX12GetShaderFixesDirectory() == blocked.native(), "report an unusable directory without reusing previous shaders");
	bindAndDispatch(17);
	std::ofstream(dxbcText) << "[numthreads(9,1,1)] void main() {}";
	std::ofstream(config) << "[Rendering]\noverride_directory=\n[ShaderOverrideExplicit]\nhash=" << std::hex << directInfo.cs << "\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	Require(DX12GetShaderFixesDirectory().empty(), "an explicit empty directory disables file matching");
	bindAndDispatch(18);
	std::ofstream(config) << "[Rendering]\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	Require(DX12GetShaderFixesDirectory() == fixes.native(), "omitting the option selects the existing INI-relative default");
	bindAndDispatch(19);
	const auto nineThreads = DX12ModGetReplacementPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(withFix.Get()));
	Require(nineThreads && nineThreads->pipeline, "the current compute fix has a native PSO");

	// Keep the arm, reload, and frame boundaries deterministic in this test.
	// Use the actual captured PSO identity as the ledger input to the dump worker.
	DXGIHookRuntime::BeginShaderDumpCapture();
	BindingEvent event{};
	event.shaderInfo = directInfo;
	event.captureSessionId = DX12CaptureLedger::CurrentCaptureSessionId();
	Require(DX12CaptureLedger::RecordEvent(&event) == DX12CaptureLedgerRecordResult::Stored, "record the captured compute PSO");
	Require(DX12ShaderDumpEndCapture() && DX12ShaderDumpIsBusy(), "the worker handoff stays busy");
	DXGIHookRuntime::FinishShaderDumpCapture();
	const auto deadline = GetTickCount64() + 10000;
	while (DX12ShaderDumpIsBusy() && GetTickCount64() < deadline)
		Sleep(5);
	Require(!DX12ShaderDumpIsBusy() && std::filesystem::exists(custom / filename) &&
		!std::filesystem::exists(fixes / filename), "an armed F9 dump finishes in its original directory across F10");
	for (const auto &entry : std::filesystem::directory_iterator(custom))
		std::filesystem::remove(entry.path());
	std::ofstream(dxbcText) << "RWByteAddressBuffer unbound:register(u7);"
		"[numthreads(3,1,1)] void main(uint id:SV_GroupIndex){unbound.Store(id*4,id);}";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATECOMPUTEPIPELINESTATE_CS_ROOT_SIGNATURE_MISMATCH,
		[&] { bindAndDispatch(20); });
	ExpectPipelineRejection(device, D3D12_MESSAGE_ID_CREATECOMPUTEPIPELINESTATE_CS_ROOT_SIGNATURE_MISMATCH, [&] {
		list->SetPipelineState(streamed.Get());
		dispatch(21);
	});
	bindAndDispatch(22);
	const auto restoredCompute = DX12ModGetReplacementPipelineState(DX12WrapperRuntimeUtils::UnwrapPipelineState(withFix.Get()));
	Require(restoredCompute && restoredCompute->pipeline == nineThreads->pipeline && restoredCompute->generation != nineThreads->generation,
		"rejection reuses the accepted native compute object and publishes it in the current generation");
	std::ofstream(dxbcText) << "[numthreads(11,1,1)] void main() {}";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	bindAndDispatch(23);
	std::filesystem::remove(dxbcText);
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	bindAndDispatch(24);
	std::filesystem::remove(custom);
	std::filesystem::remove(blocked);
	std::filesystem::remove(dxilGameFile);
	nativeList->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, ARRAYSIZE(expected), results.Get(), 0);
	Check(list->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *batch[]{lateList, nativeList};
	queue->ExecuteCommandLists(2, batch);
	DX12ModNotifyCommandListsSubmitted(queue.Get(), 2, batch);
	Drain(device, queue.Get());
	DX12CommandListRuntime::Unregister(lateList);
	void *mapped = nullptr;
	Check(results->Map(0, nullptr, &mapped));
	const auto *stats = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS *>(mapped);
	bool countsMatch = true;
	for (size_t index = 0; index < ARRAYSIZE(expected); ++index) {
		if (stats[index].CSInvocations != expected[index]) {
			fprintf(stderr, "compute query %zu: got %llu, expected %llu\n", index, stats[index].CSInvocations, expected[index]);
			countsMatch = false;
		}
	}
	D3D12_RANGE written{};
	results->Unmap(0, &written);
	Require(countsMatch, "binary and DXBC/DXIL text fixes, retry and compile failure execute expected thread counts");
	// Evaluate a named command list on a real compute recording, including a
	// config with only a metadata group and no ordinary dispatch commands.
	const std::string filterCommands = "[Hunting]\nhunting=0\n[Rendering]\noverride_directory=\n"
		"[Constants]\nglobal $filter=0\nglobal $absent=0\n[CommandListFilter]\n$filter=cs\n$absent=ps === -0.0\n";
	std::ofstream(config) << filterCommands << "[ShaderRegexCompute]\nshader_model=cs_5_0\n"
		"filter_index=12.25\n[ShaderRegexCompute.Pattern]\n^dcl_thread_group 64, 1, 1\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	List filterRecording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
	filterRecording.list->SetPipelineState(loaded.Get());
	auto *filterList = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(filterRecording.list.Get()));
	const auto readFilter = [&](float value) {
		DX12ModIaReplacement effect;
		std::vector<DX12PendingResourceViewRequest> views;
		RunNamedCommandList(device, filterList, L"CommandListFilter", &effect, &views);
		const auto actual = MigotoCommandVmUtils::State{}.Evaluate(L"$filter");
		const auto absent = MigotoCommandVmUtils::State{}.Evaluate(L"$absent");
		if (actual != value || absent != 1)
			fprintf(stderr, "compute filter %g (expected %g), unbound PS %g (expected 1)\n", actual, value, absent);
		Require(actual == value && absent == 1, "compute recording exposes CS and an unbound PS");
	};
	readFilter(12.25f);
	std::ofstream(config) << filterCommands << "[ShaderOverrideCompute]\nhash=" << std::hex << directInfo.cs <<
		"\nfilter_index=-7\n[ShaderRegexCompute]\nshader_model=cs_5_0\nfilter_index=12.25\n";
	DX12Input::CompleteReload(DX12ModLoadReason::UserReload, config.c_str());
	readFilter(-7); // Existing binding, new rule generation.
	Check(filterRecording.list->Close());

	auto *knownPipeline = DX12WrapperRuntimeUtils::UnwrapPipelineState(streamed.Get());
	Require(gPsoRecords.contains(knownPipeline), "a complete compute stream has a creation record");
	auto unknown = stream;
	unknown.shaderType = static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(0x7000);
	const D3D12_PIPELINE_STATE_STREAM_DESC newer{sizeof(unknown), &unknown};
	dx12stream::RecordModPipeline(knownPipeline, newer);
	Require(!gPsoRecords.contains(knownPipeline), "opaque native identity cannot reuse an old reconstruction");
	std::filesystem::remove(fixes);
	std::filesystem::remove(config);
	std::filesystem::remove(fixture);
}

void TestPreSkinDispatchParameters(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer), "compute device wrapper");
	wrappedDevice.Attach(static_cast<ID3D12Device*>(pointer));

	D3D12_DESCRIPTOR_RANGE ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
	D3D12_ROOT_PARAMETER parameters[3]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {2, ranges};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[2].Constants = {1, 0, 1};
	D3D12_ROOT_SIGNATURE_DESC rootDesc{3, parameters};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrappedDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	constexpr char shader[] =
		"StructuredBuffer<uint> src : register(t0); RWStructuredBuffer<uint> dst : register(u0);"
		"cbuffer Params:register(b0) { uint bias; };"
		"cbuffer Inline:register(b1) { uint extra; };"
		"[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {"
		" if (extra ? all(id==uint3(1,2,3)) : all(id==0)) dst[0]=src[0]+bias+extra; }";
	ComPtr<ID3DBlob> cs;
	Check(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = root.Get();
	desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pso;
	Check(wrappedDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
	DX12PsoShaderInfo shaderInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaderInfo)
		&& shaderInfo.hasCS, "registered compute pipeline");
	TestHuntingKeyDispatch(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), shaderInfo.cs);

	const auto stem = L"dispatch-context-" + std::to_wstring(GetCurrentProcessId());
	const auto iniPath = std::filesystem::current_path() / (stem + L".ini");
	const auto dataPath = std::filesystem::current_path() / (stem + L".buf");
	auto load = [&](uint32_t viewHash, bool supplyResource, bool requireSecondSrv = false) {
		std::ofstream ini(iniPath);
		ini << "[Rendering]\ndraw_has_override_slots=vb7\n[Constants]\nglobal $after = -1\n[ShaderOverrideCompute]\nhash=" << std::hex << shaderInfo.cs
			<< "\nchecktextureoverride=cs-t0\nif thread_group_count_y == 11\npost draw=from_caller\nendif\n"
			"[TextureOverrideSkin]\nhash=01234567\ncs_hash="
			<< shaderInfo.cs << "\nmatch_cs_t0_hash=" << viewHash
			<< "\ncs-t0=ResourceInput\nhandling=skip\nlocal $gy=1+2*(thread_group_count_y == 8)\nif thread_group_count_y == 10\n$gy=65536\nendif\ndispatch=2,$gy,4\n"
			"$visits=$visits+1\n$kind=draw_type\n$gate=draw_has_override\n$x=thread_group_count_x\n"
			"local $y=thread_group_count_y\nif draw_type == 8\nx87=$y\nendif\n"
			"$number=dispatch_number\npost $after_kind=draw_type\npost $after_number=dispatch_number\n"
			"$arg_offset=indirect_offset\npost $after_offset=indirect_offset\n"
			"post $after=$y + thread_group_count_z + $boundary\n";
		if (requireSecondSrv)
			ini << "cs-t1=ResourceInput\n";
		if (supplyResource) {
			std::array<UINT, 64> contents{77};
			std::ofstream data(dataPath, std::ios::binary);
			data.write(reinterpret_cast<const char*>(contents.data()), sizeof(contents));
			ini << "[ResourceInput]\ntype=Buffer\nstride=4\nfilename=" << dataPath.filename().string() << '\n';
		}
		ini.close();
		const bool loaded = DX12ModRuntimeLoad(iniPath.c_str());
		std::filesystem::remove(iniPath);
		Require(loaded && DX12ModNeedsPreSkinningUavProbe(), "loaded compute texture override");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load(1, false);
	auto input = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD);
	Write(input.Get(), 11);
	auto gameConstants = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD);
	Write(gameConstants.Get(), 0);
	auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK);
	D3D12_RESOURCE_DESC outputDesc = input->GetDesc();
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES properties{};
	properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	ComPtr<ID3D12Resource> output, initialOutput;
	Check(wrappedDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&initialOutput)));
	Check(wrappedDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 257,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const UINT stride = wrappedDevice->GetDescriptorHandleIncrementSize(heapDesc.Type);
	auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
	cpu.ptr += 255 * SIZE_T(stride);
	auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
	gpu.ptr += 255 * UINT64(stride);
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	heapDesc.NumDescriptors = 3;
	ComPtr<ID3D12DescriptorHeap> staging;
	Check(wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&staging)));
	auto stagingSrv = staging->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE stagingUav{stagingSrv.ptr + 2 * stride};
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Buffer.StructureByteStride = 4;
	srv.Buffer.NumElements = 64;
	wrappedDevice->CreateShaderResourceView(input.Get(), &srv, cpu);
	wrappedDevice->CreateShaderResourceView(input.Get(), &srv, stagingSrv);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.StructureByteStride = 4;
	uav.Buffer.NumElements = 64;
	D3D12_CPU_DESCRIPTOR_HANDLE liveUav{cpu.ptr + stride}, stagingOutput{stagingSrv.ptr + stride};
	wrappedDevice->CreateUnorderedAccessView(initialOutput.Get(), nullptr, &uav, stagingOutput);
	wrappedDevice->CreateUnorderedAccessView(nullptr, nullptr, &uav, stagingUav);
	D3D12_CPU_DESCRIPTOR_HANDLE sources[]{stagingSrv, stagingUav};
	UINT count = 2;
	wrappedDevice->CopyDescriptors(1, &cpu, &count, 2, sources, nullptr, heapDesc.Type);
	wrappedDevice->CopyDescriptorsSimple(1, stagingUav, stagingOutput, heapDesc.Type);
	wrappedDevice->CopyDescriptorsSimple(1, liveUav, stagingUav, heapDesc.Type);
	// An interop producer can write the CPU slot through a native device. The
	// repeated copy must observe its actual contents even with unchanged logical metadata.
	device->CreateUnorderedAccessView(DX12WrapperRuntimeUtils::UnwrapResource(output.Get()), nullptr, &uav, stagingUav);
	wrappedDevice->CopyDescriptorsSimple(1, liveUav, stagingUav, heapDesc.Type);
	wrappedDevice->CreateShaderResourceView(nullptr, &srv, cpu);
	wrappedDevice->CopyDescriptorsSimple(1, cpu, stagingSrv, heapDesc.Type);
	// Reusing the CPU sources must not change either live table descriptor.
	wrappedDevice->CreateShaderResourceView(nullptr, &srv, stagingSrv);
	wrappedDevice->CreateUnorderedAccessView(nullptr, nullptr, &uav, stagingUav);

	List recording(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList*>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	auto bind = [&] {
		recording.list->SetPipelineState(pso.Get());
		recording.list->SetComputeRootSignature(root.Get());
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		recording.list->SetDescriptorHeaps(1, heaps);
		recording.list->SetComputeRootDescriptorTable(0, gpu);
		recording.list->SetComputeRootConstantBufferView(1, gameConstants->GetGPUVirtualAddress());
		recording.list->SetComputeRoot32BitConstant(2, 0, 0);
	};
	bind();
	std::vector<DX12CurrentComputeUavBinding> uavs, srvs, cbvs;
	std::vector<DX12CurrentRootConstants> constants;
	Require(DX12BindingTracker::GetCurrentComputeAll(native, &uavs, &srvs, &cbvs, &constants)
		&& uavs.size() == 1 && srvs.size() == 1, "collect real compute views");
	std::vector<DX12CurrentComputeUavBinding> paletteUavs, paletteSrvs;
	Require(DX12BindingTracker::CollectNativePaletteBindings(native, UINT64{1}, paletteUavs, paletteSrvs) &&
		paletteUavs.size() == 1 && paletteSrvs.size() == 1 &&
		paletteUavs.front().descriptor.resource == uavs.front().descriptor.resource &&
		paletteSrvs.front().descriptor.resource == srvs.front().descriptor.resource,
		"the palette-only query resolves the same original SRV and output UAV");
	Require(DX12BindingTracker::CollectNativePaletteBindings(native, UINT64{2}, paletteUavs, paletteSrvs) &&
		paletteUavs.size() == 1 && paletteSrvs.empty(),
		"excluding t0 from the palette mask skips the unrelated SRV");
	// Reuse the same shader-visible table. Neither the root address nor the
	// descriptor-heap lifetime changes when the application rewrites a slot.
	const std::vector<DX12CurrentComputeUavBinding> *residentSrvs = nullptr;
	const auto resident = [&] {
		return DX12BindingTracker::GetSimulateContextPreSkinBindings(native, nullptr, &residentSrvs,
			nullptr, nullptr, nullptr, nullptr);
	};
	const auto collect = [&] {
		return DX12BindingTracker::CollectPreSkinBindings(native, nullptr, &paletteSrvs, nullptr, nullptr);
	};
	Require(collect() && resident() && residentSrvs && residentSrvs->size() == 1 &&
		residentSrvs->front().descriptor.resource == srvs.front().descriptor.resource,
		"pre-skin resident snapshot holds the original table SRV");
	wrappedDevice->CreateShaderResourceView(gameConstants.Get(), &srv, heap->GetCPUDescriptorHandleForHeapStart());
	Require(resident(), "an unrelated write on the same heap keeps the original pre-skin bindings");
	wrappedDevice->CreateShaderResourceView(gameConstants.Get(), &srv, cpu);
	Require(!resident(), "pre-skin snapshot reused a rewritten SRV at an unchanged table address");
	Require(collect() && paletteSrvs.size() == 1 &&
		paletteSrvs.front().descriptor.resource == DX12WrapperRuntimeUtils::UnwrapResource(gameConstants.Get()),
		"pre-skin collection did not resolve the replacement SRV");
	wrappedDevice->CreateShaderResourceView(input.Get(), &srv, cpu);
	Require(collect() && paletteSrvs.size() == 1 &&
		paletteSrvs.front().descriptor.resource == srvs.front().descriptor.resource,
		"pre-skin collection failed to restore the original SRV");
	const uint32_t viewHash = HashComputeBufferBinding(srvs.front());
	Require(viewHash != 0 && viewHash != 1, "resolved live SRV hash");
	const auto value = [](const wchar_t *name) { return MigotoCommandVmUtils::LookupVariable({}, name); };
	const auto dispatch = [](ID3D12GraphicsCommandList *list, UINT x, UINT y, UINT z) {
		recordedDraws.push_back({x, y, z, static_cast<int64_t>(MigotoCommandVmUtils::LookupVariable({}, L"$after"))});
		MigotoCommandVmUtils::SetGlobal(L"$boundary", 10);
		list->Dispatch(x, y, z);
	};
	auto captureOutput = [&](UINT offset, ID3D12Resource *resource = nullptr) {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {DX12WrapperRuntimeUtils::UnwrapResource(resource ? resource : output.Get()), 0,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &barrier);
		native->CopyBufferRegion(readback.Get(), offset, barrier.Transition.pResource, 0, sizeof(UINT));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		native->ResourceBarrier(1, &barrier);
	};
	recordedDraws.clear();
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	Require(value(L"$visits") == 0 && value(L"$after") == -1, "SRV mismatch bypasses the script");
	captureOutput(0);
	load(viewHash, false);
	bind();
	for (UINT y : {3u, 3u, 7u}) {
		MigotoCommandVmUtils::SetGlobal(L"$boundary", 0);
		const auto previous = value(L"$after");
		DX12WrapperRuntimeUtils::Dispatch(native, 0, y, 5, dispatch);
		Require(value(L"$kind") == 8 && value(L"$gate") == 1 && value(L"$x") == 0 && value(L"x87") == y &&
			value(L"$after") == y + 15 && recordedDraws.back()[3] == previous,
			"pre and post resolve original groups across the native call on failed replacement");
	}
	Require(value(L"$visits") == 3 && recordedDraws.size() == 4 && recordedDraws.back()[1] == 7,
		"failed patch retries the matched script on identical bindings and arguments");
	load(viewHash, true, true);
	bind();
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	Require(recordedDraws.back()[0] == 1 && recordedDraws.back()[1] == 1 &&
		recordedDraws.back()[2] == 1, "missing required SRV leaves the original dispatch intact");
	captureOutput(3 * sizeof(UINT));
	load(viewHash, true);
	bind();
	DX12WrapperRuntimeUtils::Dispatch(native, 6, 8, 9, dispatch);
	Require(recordedDraws.back() == std::array<int64_t, 6>{2, 3, 4, -1, 0, 0} &&
		value(L"$x") == 6 && value(L"x87") == 8 && value(L"$after") == 27,
		"successful patch forwards replacement groups and exposes original groups in post");
	captureOutput(sizeof(UINT));
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 5, 1, dispatch);
	Require(recordedDraws.back()[1] == 1 && value(L"$visits") == 2 && value(L"$x") == 2 && value(L"x87") == 5 && value(L"$after") == 16,
		"cached replacement executes commands with this dispatch's parameters");
	captureOutput(2 * sizeof(UINT));
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 10, 1, dispatch);
	Require(recordedDraws.back()[1] == 10, "out-of-range groups on a warm pre-skin match restore the original dispatch");
	captureOutput(8 * sizeof(UINT));
	const auto beforeReplay = recordedDraws.size();
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 11, 1, dispatch);
	Require(recordedDraws.size() == beforeReplay + 2 && recordedDraws[beforeReplay][1] == 1 &&
		recordedDraws.back()[1] == 11, "post replay sees the original caller after a successful pre-skin replacement");
	captureOutput(9 * sizeof(UINT));
	DX12UavHashTextureOverrideMatch retainedMatch;
	AcquireSRWLockShared(&gModLock);
	const bool matched = FindMatchCsTextureOverrideLocked(shaderInfo.cs, uavs, srvs, cbvs, constants, &retainedMatch);
	ReleaseSRWLockShared(&gModLock);
	Require(matched && retainedMatch.config, "recording retained its matched pre-skin section");
	// Reload on this already-bound list. A nested abort in pre ends the linked
	// shader chain before its skip. Post starts a fresh chain after native.
	{
		std::ofstream ini(iniPath);
		ini << "[Constants]\nglobal $scope_value=42\n[ShaderOverrideOrdinary]\nhash=" << std::hex << shaderInfo.cs
			<< "\nlocal $xy=thread_group_count_x+thread_group_count_y\n"
			"if thread_group_count_y == 4\nlocal $scope_value=5\nx85=$scope_value\n"
			"else\nlocal $scope_value=6\nx85=$scope_value\nendif\ny85=$scope_value\n"
			"run=CommandListStop\nhandling=skip\npost $after=$xy+thread_group_count_z+$boundary\n"
			"[CommandListStop]\nif thread_group_count_y == 7\npre handling=abort\nendif\n"
			"[ShaderRegexTail]\nshader_model=cs_5_0\n$tail=$tail+1\npost $posttail=$posttail+1\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload ordinary dispatch rules");
	Require(retainedMatch.config->hash == 0x01234567 && HasExplicitPreSkinDispatchOverride(*retainedMatch.config),
		"the previous recording still owns its dispatch program after F10 removes the whole section");
	std::filesystem::remove(iniPath);
	DX12ModRefreshRuntimeStateAfterReload();
	recordedDraws.clear();
	MigotoCommandVmUtils::SetGlobal(L"$boundary", 0);
	DX12WrapperRuntimeUtils::Dispatch(native, 0, 7, 5, dispatch);
	Require(recordedDraws.size() == 1 && recordedDraws.back()[0] == 0 &&
		value(L"$after") == 22 && value(L"$tail") == 0 && value(L"$posttail") == 1,
		"nested pre abort bypasses subsequent skip and regex, then post reads the native boundary");
	MigotoCommandVmUtils::SetGlobal(L"$boundary", 0);
	DX12WrapperRuntimeUtils::Dispatch(native, 3, 4, 2, dispatch);
	Require(recordedDraws.size() == 1 && value(L"$after") == 9 && value(L"$tail") == 1 && value(L"$posttail") == 2,
		"cached ordinary dispatch evaluates skip at its script position and runs post with current groups");
	const unsigned savedVariants = DX12RecordingVariants::Mask();
	const auto interpret = static_cast<unsigned>(DX12RecordingVariants::Option::InterpretComputeActions);
	for (const auto mask : {savedVariants & ~interpret, savedVariants | interpret}) {
		DX12RecordingVariants::Set(mask);
		for (UINT y : {4u, 5u}) {
			MigotoCommandVmUtils::SetGlobal(L"x85", -1);
			MigotoCommandVmUtils::SetGlobal(L"y85", -1);
			DX12WrapperRuntimeUtils::Dispatch(native, 3, y, 2, dispatch);
			Require(value(L"x85") == y + 1 && value(L"y85") == 42 && recordedDraws.size() == 1,
				"prepared and interpreted dispatch parameters read branch locals then the unshadowed global");
		}
	}
	DX12RecordingVariants::Set(savedVariants);
	// One thread increments the current UAV per non-empty dispatch. Read back
	// after each invocation to check GPU ordering independently of the recorder.
	constexpr char increment[] = "RWStructuredBuffer<uint> dst : register(u0);"
		"[numthreads(1,1,1)] void main(uint3 id:SV_DispatchThreadID) { if (all(id==0)) dst[0]=dst[0]+1; }";
	ComPtr<ID3DBlob> incrementCode;
	Check(D3DCompile(increment, sizeof(increment)-1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &incrementCode, nullptr));
	desc.CS = {incrementCode->GetBufferPointer(), incrementCode->GetBufferSize()};
	ComPtr<ID3D12PipelineState> incrementPipeline;
	Check(wrappedDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&incrementPipeline)));
	DX12ModRestorePreSkinningUavReplacement(native);
	bind();
	captureOutput(4 * sizeof(UINT));
	recording.list->SetPipelineState(incrementPipeline.Get());
	{
		std::ofstream ini(iniPath);
		ini << "[ShaderOverrideReplay]\nhash=" << std::hex << DX12ModHashShaderBytecode(desc.CS.pShaderBytecode, desc.CS.BytecodeLength)
			<< "\n$after=1\nrun=CommandListCaller\n$after=2\nif thread_group_count_y == 4\nhandling=skip\nendif\n"
			"post $after=3\npost draw=from_caller\n[CommandListCaller]\nlocal $n=thread_group_count_x+1.75\n"
			"dispatch=$n,thread_group_count_z,1\ndispatch=65535,0,1\ndispatch=65536,1,1\n"
			"dispatch=1,thread_group_count_y*65536,1\ndispatch=1,1,-$n\ndispatch=1,1,0/0\n"
			"if thread_group_count_y == 9\ncs-u0=null\ndispatch=7,7,7\nendif\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload caller dispatch rules");
	std::filesystem::remove(iniPath);
	DX12ModRefreshRuntimeStateAfterReload();
	recordedDraws.clear();
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 4, 3, dispatch);
	captureOutput(5 * sizeof(UINT));
	DX12WrapperRuntimeUtils::Dispatch(native, 5, 2, 1, dispatch);
	captureOutput(6 * sizeof(UINT));
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 9, 1, dispatch);
	captureOutput(7 * sizeof(UINT));
	const decltype(recordedDraws) expectedCalls{
		{3,3,1,1}, {65535,0,1,1}, {2,4,3,3},
		{6,1,1,1}, {65535,0,1,1}, {5,2,1,2}, {5,2,1,3},
		{2,1,1,1}, {65535,0,1,1}, {7,7,7,1}, {1,9,1,2}, {1,9,1,3}};
	Require(recordedDraws == expectedCalls, "caller dispatch preserves groups, command position, skip, bounds and pending bindings");
	const auto customPath = std::filesystem::current_path() / (stem + L".hlsl");
	{
		std::ofstream source(customPath);
		source << "Texture1D<float4> params : register(t120); RWStructuredBuffer<uint> dst : register(u0);"
			"[numthreads(1,1,1)] void main(uint3 id:SV_DispatchThreadID) {"
			" if (id.y==0 && id.z==0 && id.x<2) dst[(uint)params[87].y+id.x]=(uint)params[87].x+id.x; }";
		std::ofstream ini(iniPath);
		ini << "[ResourceResult]\ntype=RWStructuredBuffer\nstride=4\narray=6\n"
			"[ShaderOverrideCustom]\nhash=" << std::hex << DX12ModHashShaderBytecode(desc.CS.pShaderBytecode, desc.CS.BytecodeLength)
			<< "\nx87=97\nrun=CommandListOuter\n$ok=compute_dispatch_succeeded\nrun=CustomShaderWrite\n$limited=compute_dispatch_succeeded\npost run=CustomShaderMissing\npost run=CustomShaderMissing\n"
			"post reset_per_frame_limits=CustomShaderMissing\npost run=CustomShaderMissing\npost $failed=compute_dispatch_succeeded\npost draw=from_caller\n"
			"[CommandListOuter]\nrun=CustomShaderWrite\n"
			"[CustomShaderWrite]\nmax_executions_per_frame=1\n$write_attempts=$write_attempts+1\ncs=" << customPath.filename().string() << "\ncompute_ini_params=local\n"
			"cs-u0=ResourceResult\nlocal $prepared_value=10\nif $prepared_value == 10\nx87=$prepared_value\n"
			"else\nx87=99\nendif\ny87=0\nrun=CustomShaderInner\ndraw=from_caller\npost x87=30\npost y87=2\n"
			"post run=CommandListWrite\n[CommandListWrite]\ndispatch=thread_group_count_x,1,1\n"
			"[CustomShaderInner]\ncs=" << customPath.filename().string() << "\ncompute_ini_params=local\n"
			"x87=60\ny87=4\ndraw=from_caller\n"
			"[CustomShaderMissing]\nmax_executions_per_frame=1\n$post_attempts=$post_attempts+1\ncs=" << customPath.filename().string() << "\ncs-u0=ResourceMissingOutput\ndispatch=1,1,1\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load independent dispatch shader");
	DX12ModRefreshRuntimeStateAfterReload();
	recordedDraws.clear();
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 1, 1, dispatch);
	Require(recordedDraws.size() == 2 && value(L"$ok") == 1 && value(L"$failed") == 0 && value(L"$limited") == 0 &&
		value(L"$post_attempts") == 2 && value(L"x87") == 97, "custom phases report success, isolate parameters and leave game dispatch available");
	DX12ModIaReplacement exhausted;
	RunNamedCommandList(device, native, L"CustomShaderWrite", &exhausted, nullptr);
	Require(value(L"$write_attempts") == 1,
		"ordinary Dispatch and draw-origin compute share the same shader allowance");
	captureOutput(10 * sizeof(UINT));
	const auto result = EnsureLoadedResourceForPreSkin(device, L"ResourceResult");
	Require(result && result->uavResource, "custom dispatch allocated its configured UAV");
	D3D12_RESOURCE_BARRIER toCopy{};
	toCopy.Transition = {result->uavResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	native->ResourceBarrier(1, &toCopy);
	native->CopyBufferRegion(readback.Get(), 11 * sizeof(UINT), result->uavResource, 0, 6 * sizeof(UINT));
	std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
	native->ResourceBarrier(1, &toCopy);
	std::filesystem::remove(iniPath);
	std::filesystem::remove(customPath);
	// Use the original copy shader and its real SRV/UAV table. Changing t0
	// must preserve u0, then changing u0 must preserve the t0 replacement.
	{
		std::ofstream ini(iniPath);
		ini << "[ResourceSource]\ntype=Buffer\nstride=4\nfilename=" << dataPath.filename().string()
			<< "\n[ResourceTarget]\ntype=RWStructuredBuffer\nstride=4\narray=64\n"
			   "[ShaderOverrideSlots]\nhash=" << std::hex << shaderInfo.cs
			<< "\nResourceAlias=ref ResourceSource\ncs-t0=ref ResourceAlias\nResourceAlias=ref ResourceMissing\nif thread_group_count_y==1\ndraw=from_caller\ncs-u0=ResourceTarget\n"
			   "else\ncs-t0=ResourceMissing\ndraw=from_caller\nendif\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load ordinary compute slot overrides");
	DX12ModRefreshRuntimeStateAfterReload();
	Require((DX12ModGetHotPathFlags() & DX12_MOD_HOT_DISPATCH_BINDINGS) != 0,
		"slot assignments enable compute binding tracking without live readback");
	bind();
	recordedDraws.clear();
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(17 * sizeof(UINT));
	const auto target = EnsureLoadedResourceForPreSkin(device, L"ResourceTarget");
	Require(target && target->uavResource && recordedDraws.size() == 2, "host and replay used the assigned slots");
	std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
	toCopy.Transition.pResource = target->uavResource;
	native->ResourceBarrier(1, &toCopy);
	native->CopyBufferRegion(readback.Get(), 18 * sizeof(UINT), target->uavResource, 0, sizeof(UINT));
	std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
	native->ResourceBarrier(1, &toCopy);
	// No rebinding between these calls. A missing resource prevents explicit
	// replay but the game's dispatch retains its own input and output.
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 2, 1, dispatch);
	Require(recordedDraws.size() == 3, "a missing mod SRV suppresses only the explicit dispatch");
	captureOutput(19 * sizeof(UINT));
	{
		std::ofstream clean(iniPath);
		clean << "[Constants]\nglobal $unbound=1\n";
	}
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "remove dispatch bindings before GPU execution");
	DX12ModRefreshRuntimeStateAfterReload();
	Require((DX12ModGetHotPathFlags() & DX12_MOD_HOT_DISPATCH_BINDINGS) == 0,
		"removing slot assignments releases compute binding tracking");
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(20 * sizeof(UINT));
	// Both short files need padded root CBVs. Reload twice before the GPU
	// sees this list; each dispatch must retain the constants from its own F10.
	for (UINT index = 0; index < 2; ++index) {
		const UINT value = index ? 83 : 37;
		{
			std::ofstream data(dataPath, std::ios::binary);
			data.write(reinterpret_cast<const char *>(&value), sizeof(value));
			std::ofstream ini(iniPath);
			ini << "[ShaderOverrideCB]\nhash=" << std::hex << shaderInfo.cs << "\ncs-cb0=ResourceSmall\n"
				"[ResourceSmall]\ntype=Buffer\nfilename=" << dataPath.filename().string() << '\n';
		}
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload short compute constants");
		DX12ModRefreshRuntimeStateAfterReload();
		Require((DX12ModGetHotPathFlags() & DX12_MOD_HOT_DISPATCH_BINDINGS) != 0,
			"a constant-only override captures the game root CBV");
		bind();
		DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
		captureOutput((21 + index) * sizeof(UINT));
	}
	// The producer, explicit replay, and host all execute on one list. Two
	// reloads before submission must keep both argument records and sources alive.
	for (UINT index = 0; index < 2; ++index) {
		const UINT value = index ? 83 : 37;
		{
			std::ofstream data(dataPath, std::ios::binary);
			data.write(reinterpret_cast<const char *>(&value), sizeof(value));
			std::ofstream ini(iniPath);
			ini << "[ShaderOverrideGPUConstants]\nhash=" << std::hex << shaderInfo.cs
				<< "\nif thread_group_count_y==1\ncs-u0=ResourceProduced\ncs-cb0=ResourceSmall\n"
				   "else if thread_group_count_y==2\nhandling=skip\nResourceCopy=copy ResourceProduced\n"
				   "cs-cb1=ResourceCopy\ndispatch=2,3,4\nelse\ncs-cb1=ResourceProduced\n"
				   "if thread_group_count_y==4\ncs-u0=ResourceProduced\nendif\nendif\n"
				   "[ResourceProduced]\ntype=RWStructuredBuffer\nstride=4\narray=64\n"
				   "[ResourceSmall]\ntype=Buffer\nfilename=" << dataPath.filename().string() << '\n';
		}
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "reload GPU inline constant producer");
		DX12ModRefreshRuntimeStateAfterReload();
		bind();
		DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
		DX12WrapperRuntimeUtils::Dispatch(native, 1, 2, 1, dispatch);
		captureOutput((24 + 2 * index) * sizeof(UINT));
		DX12WrapperRuntimeUtils::Dispatch(native, 2, 3, 4, dispatch);
		captureOutput((25 + 2 * index) * sizeof(UINT));
		DX12WrapperRuntimeUtils::Dispatch(native, 2, 4, 4, dispatch);
		DX12WrapperRuntimeUtils::Dispatch(native, 2, 3, 4, dispatch);
		captureOutput((28 + index) * sizeof(UINT));
	}
	std::ofstream(iniPath) << "[Constants]\nglobal $done=1\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "drop both constant cache entries before submit");
	DX12ModRefreshRuntimeStateAfterReload();
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(23 * sizeof(UINT));
	// The table layout stays identical while the game alternates its output UAV.
	// A copied table for the first dispatch must not write into its buffer again.
	const D3D12_CPU_DESCRIPTOR_HANDLE alternateCpu{cpu.ptr - 2 * SIZE_T(stride)};
	const D3D12_GPU_DESCRIPTOR_HANDLE alternateGpu{gpu.ptr - 2 * UINT64(stride)};
	wrappedDevice->CreateShaderResourceView(input.Get(), &srv, alternateCpu);
	wrappedDevice->CreateUnorderedAccessView(initialOutput.Get(), nullptr, &uav,
		{alternateCpu.ptr + stride});
	bind();
	recording.list->SetComputeRootDescriptorTable(0, alternateGpu);
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(32 * sizeof(UINT), initialOutput.Get());
	load(viewHash, true);
	bind();
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(30 * sizeof(UINT));
	recording.list->SetComputeRootDescriptorTable(0, alternateGpu);
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(31 * sizeof(UINT), initialOutput.Get());
	DX12ModRestorePreSkinningUavReplacement(native);
	std::filesystem::remove(iniPath);
	Check(recording.list->Close());
	auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *batch[]{native};
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	// Rewrite the UAV at the same table address after the first submission
	// has finished. The next dispatch must use the new output descriptor.
	Check(recording.allocator->Reset());
	Check(recording.list->Reset(recording.allocator.Get(), nullptr));
	wrappedDevice->CreateUnorderedAccessView(output.Get(), nullptr, &uav,
		{alternateCpu.ptr + stride});
	Write(gameConstants.Get(), 5);
	bind();
	recording.list->SetComputeRootDescriptorTable(0, alternateGpu);
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(33 * sizeof(UINT));
	captureOutput(34 * sizeof(UINT), initialOutput.Get());
	DX12ModRestorePreSkinningUavReplacement(native);
	Check(recording.list->Close());
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	// A native producer changes only the physical descriptor in CPU staging.
	// The wrapped copy into the live slot still carries its old logical ID.
	Check(recording.allocator->Reset());
	Check(recording.list->Reset(recording.allocator.Get(), nullptr));
	wrappedDevice->CreateUnorderedAccessView(output.Get(), nullptr, &uav, stagingUav);
	device->CreateUnorderedAccessView(DX12WrapperRuntimeUtils::UnwrapResource(initialOutput.Get()),
		nullptr, &uav, stagingUav);
	wrappedDevice->CopyDescriptorsSimple(1, {alternateCpu.ptr + stride}, stagingUav, heapDesc.Type);
	Write(gameConstants.Get(), 9);
	bind();
	recording.list->SetComputeRootDescriptorTable(0, alternateGpu);
	DX12WrapperRuntimeUtils::Dispatch(native, 1, 1, 1, dispatch);
	captureOutput(35 * sizeof(UINT));
	captureOutput(36 * sizeof(UINT), initialOutput.Get());
	DX12ModRestorePreSkinningUavReplacement(native);

	// The same compute PSO can be used with both registered and opaque signatures.
	// The two counts precede the argument array. Enable only the second API call after Close.
	const auto known = DX12IndirectCommand::CreateSignature(wrappedDevice.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,
		sizeof(D3D12_DISPATCH_ARGUMENTS));
	const auto opaque = DX12IndirectCommand::CreateSignature(device, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,
		sizeof(D3D12_DISPATCH_ARGUMENTS) + sizeof(UINT));
	Require(known && opaque, "create wrapped and native indirect dispatch signatures");
	constexpr UINT words[10]{0, 0, 2, 3, 4};
	const auto arguments = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(words));
	void *bytes = nullptr;
	Check(arguments->Map(0, nullptr, &bytes));
	std::memcpy(bytes, words, sizeof(words));
	arguments->Unmap(0, nullptr);
	bind();
	recording.list->SetComputeRoot32BitConstant(2, 1, 0);
	MigotoCommandVmUtils::SetGlobal(L"$boundary", 0);
	const auto indirect = [&](ID3D12CommandSignature *signature, UINT offset, UINT kind, UINT number) {
		const auto visits = value(L"$visits");
		const auto expectedOffset = kind ? 2 * sizeof(UINT) : 0;
		recording.list->ExecuteIndirect(signature, 2, arguments.Get(), 2 * sizeof(UINT), arguments.Get(), offset);
		Require(value(L"$arg_offset") == expectedOffset && value(L"$after_offset") == expectedOffset,
			"indirect_offset is the start of the argument array, independent of the count buffer offset");
		Require(value(L"$visits") == visits + 1 && value(L"$kind") == kind && value(L"$after_kind") == kind &&
			value(L"$number") == number && value(L"$after_number") == number &&
			value(L"$x") == 0 && value(L"$after") == 0 && value(L"$gate") == 1,
			"one pre/post context per indirect API call with zero group sizes and no inferred type");
	};
	indirect(known.Get(), sizeof(UINT), 9, 1);
	captureOutput(37 * sizeof(UINT));
	indirect(known.Get(), 0, 9, 2);
	captureOutput(38 * sizeof(UINT));
	indirect(opaque.Get(), sizeof(UINT), 0, 2);
	bind();
	DX12WrapperRuntimeUtils::Dispatch(native, 2, 5, 1, dispatch);
	Require(value(L"$kind") == 8 && value(L"$after_kind") == 8 && value(L"$x") == 2 && value(L"x87") == 5,
		"direct dispatch restores its own argument context after ExecuteIndirect");
	Require(value(L"$arg_offset") == 0 && value(L"$after_offset") == 0 && value(L"indirect_offset") == 0,
		"direct dispatch and expressions outside a call have no argument offset");
	MigotoCommandVmUtils::State largeOffset;
	largeOffset.call.type = DrawCall::DispatchIndirect;
	largeOffset.call.IndirectOffset = (UINT64{1} << 32) + 4;
	Require(largeOffset.Evaluate(L"indirect_offset") == 4294967296.0f,
		"the VM converts the full 64-bit offset to float32 without truncating it to UINT");
	DX12ModRestorePreSkinningUavReplacement(native);
	Check(recording.list->Close());
	Write(arguments.Get(), 1);
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	void *mapped = nullptr;
	D3D12_RANGE reads{0, 39 * sizeof(UINT)};
	Check(readback->Map(0, &reads, &mapped));
	const auto *values = static_cast<const UINT*>(mapped);
	const bool indirectWrites = values[24] == 59 && values[25] == 59 && values[26] == 105 && values[27] == 105;
	const bool sameUavWrites = values[28] == 70 && values[29] == 116;
	const bool constantWrites = values[21] == 48 && values[22] == 94 && values[23] == 11;
	const bool slotWrites = values[17] == 77 && values[18] == 77 && values[19] == 11 && values[20] == 11;
	const bool customWrites = values[10] == values[7] + 2 && values[11] == 10 && values[12] == 11 &&
		values[13] == 30 && values[14] == 31 && values[15] == 60 && values[16] == 61;
	const bool replayed = values[5] == values[4] + 2 && values[6] == values[5] + 3 && values[7] == values[6] + 1;
	const bool correct = values[0] == 11 && values[1] == 77 && values[2] == 77 && values[3] == 11 && values[8] == 11 && values[9] == 11;
	const bool alternatingUavs = values[32] == 11 && values[30] == 77 && values[31] == 77;
	const bool rewrittenUav = values[33] == 82 && values[34] == 77;
	const bool copiedUav = values[35] == 82 && values[36] == 86;
	const bool indirectGroups = values[37] == 82 && values[38] == 87;
	if (!copiedUav)
		std::fprintf(stderr, "Opaque UAV copy: previous=%u new=%u\n", values[35], values[36]);
	if (!alternatingUavs)
		std::fprintf(stderr, "Alternating UAVs: first=%u second=%u initial=%u\n", values[30], values[31], values[32]);
	if (!rewrittenUav)
		std::fprintf(stderr, "Rewritten UAV: new=%u previous=%u\n", values[33], values[34]);
	D3D12_RANGE noWrites{};
	readback->Unmap(0, &noWrites);
	std::filesystem::remove(dataPath);
	Require(indirectWrites, "GPU-produced inline constants retain their groups, root signature and bytes across F10");
	Require(sameUavWrites, "the dispatch reads its inline constants before writing the same UAV");
	Require(constantWrites, "recorded constant bindings survive F10 before submission and restore the game address");
	Require(slotWrites, "scripted SRV and UAV target mod buffers and recover the original game table");
	Require(customWrites, "independent pre/post shader writes and restored game PSO, heap and UAV");
	Require(replayed, "ordered GPU writes include each injected dispatch and only the unskipped game calls");
	Require(correct, "native CS reads original then replacement SRVs and preserves the live UAV across staging reuse");
	Require(alternatingUavs, "equal-layout pre-skin dispatches write each alternating UAV");
	Require(rewrittenUav, "pre-skin dispatch observes a UAV rewritten at the same table address");
	Require(copiedUav, "pre-skin dispatch observes physical copies with an unchanged logical UAV identity");
	Require(indirectGroups, "indirect dispatch honors the GPU count, argument offset and original groups despite a script override");

	// Exercise the ordinary hash + regex path without a pre-skin rule.
	Check(recording.allocator->Reset());
	Check(recording.list->Reset(recording.allocator.Get(), nullptr));
	const auto loadIndirect = [&](const char *extra) {
		std::ofstream(iniPath) << "[Constants]\nglobal $ihits=0\nglobal $itail=0\nglobal $ipost=0\n"
			"global $ioffset=0\nglobal $ikind=0\nglobal $igroups=-1\nglobal $ipre=0\nglobal $ilast=0\nglobal $unsafe=0\n"
			"global $later=17\nglobal $early=-1\nglobal $late=-1\n"
			"global $twicepre=0\nglobal $twicepost=0\nglobal $twicelocal=0\n"
			"global $arm=91\nglobal $iinside=0\nglobal $iafter=0\nglobal $itime=0\nglobal $iphases=0\n"
			"global $postonly=77\nglobal $iobserved=-1\nglobal $flip=0\n"
			"global $childvalue=99\nglobal $childpost=77\nglobal $childseen=-1\n"
			"global $boundary=0\nglobal $saw_pre=-1\nglobal $saw_post=-1\n"
			"[ShaderOverrideInspect]\nhash=" << std::hex << shaderInfo.cs <<
			"\nmodel=cs_5_0\nif draw_type == 9\nrun=CommandListInspect\nendif\n"
			"[CommandListInspect]\nlocal $saved=dispatch_number\n$ihits=$ihits+1\n$ioffset=indirect_offset\n"
			"post $ipost=$saved\npost $ikind=draw_type\npost $igroups=thread_group_count_x+thread_group_count_y+thread_group_count_z\n"
			<< extra << "\n[ShaderRegexInspect]\nshader_model=cs_5_0\nexclude_hash=" << (shaderInfo.cs ^ 1ull)
			<< "\n$itail=$itail+1\n$ipre=$ihits\npost $ilast=$ipost\n"
			"[ShaderRegexExcluded]\nshader_model=cs_5_0\nexclude_hash=" << shaderInfo.cs << "\nps-t0=null\n";
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "load ordinary indirect dispatch commands");
		DX12ModRefreshRuntimeStateAfterReload();
		std::filesystem::remove(iniPath);
		bind();
	};
	loadIndirect("post $early=$later\nlocal $later=42\npost $late=$later\n"
		"if draw_type == 9\nlocal $arm=indirect_offset\npre $arm=$arm+1\npre  $itime=$arm\n"
		"if $arm >= 9\nlocal $inner=3\npre $arm=$arm+$inner\npost $iinside=$arm+$inner\nendif\n"
		"endif\npost $iafter=$arm\nif $flip\nlocal $postonly=42\npost $iobserved=$postonly\n"
		"run=CommandListLateChild\nendif\n$flip=1\n"
		"$twicepre=0\n$twicepost=0\n$twicelocal=0\n$iphases=0\npre run=CommandListBoth\npost run=CommandListBoth\n"
		"[CommandListLateChild]\nlocal $childvalue=7\npost local $childpost\npre $childpost=8\n"
		"post $childseen=$childvalue*10+$childpost\npost $childvalue=42\npost $childpost=43\n"
		"[CommandListBoth]\npre $iphases=$iphases*10+1\npost $iphases=$iphases*10+2\n"
		"pre $twicepre=$twicepre*100+$later\npost $twicepost=$twicepost*100+$later\n"
		"local $later=$later+1\npost $twicelocal=$twicelocal*10+$later\n");
	const auto prior = DX12CommandListRuntime::GetCallNumbers(native);
	Require(prior.has_value(), "ordinary indirect dispatch has a recording context");
	recording.list->ExecuteIndirect(known.Get(), 0, arguments.Get(), 8, nullptr, 0);
	Require(value(L"$ihits") == 1 && value(L"$itail") == 1 && value(L"$ipre") == 1 && value(L"$ipost") == prior->dispatch + 1 &&
		value(L"$ilast") == prior->dispatch + 1 && value(L"$ikind") == 9 && value(L"$igroups") == 0 &&
		value(L"$ioffset") == 8, "zero maximum still runs both phases with a shared child local before the regex tail");
	Require(value(L"$itime") == 9 && value(L"$iinside") == 15 && value(L"$iafter") == 91 &&
		value(L"$early") == 17 && value(L"$late") == 42 && value(L"$later") == 17 &&
		value(L"$iobserved") == 0 && value(L"$postonly") == 77 && value(L"$iphases") == 1212,
		"indirect compute restores nested branch locals, shadows a post-only arm and normalizes explicit phases");
	const auto checkLateChild = [&](int expected) {
		Require(value(L"$childseen") == expected && value(L"$childvalue") == 99 && value(L"$childpost") == 77,
			"a named child first reached in post shadows globals even when its pre declarations were skipped");
		// Both explicit runs visit pre and post. Share the initializer's value
		// within this call, without exposing it before the next declaration.
		Require(value(L"$twicepre") == 1717 && value(L"$twicepost") == 1717 &&
			value(L"$twicelocal") == 12 && value(L"$later") == 17,
			"repeated indirect child calls see the global before the declaration in both phases");
	};
	checkLateChild(0);
	recording.list->ExecuteIndirect(known.Get(), 2, arguments.Get(), 8, arguments.Get(), sizeof(UINT));
	Require(value(L"$ihits") == 2 && value(L"$ipost") == prior->dispatch + 2,
		"GPU count zero is still one recording invocation");
	Require(value(L"$iobserved") == 42, "a pre arm entered on the next call initializes its post import");
	checkLateChild(78);
	MigotoCommandVmUtils::SetGlobal(L"$flip", 0);
	recording.list->SetComputeRoot32BitConstant(2, 7, 0);
	recording.list->ExecuteIndirect(known.Get(), 2, arguments.Get(), 8, arguments.Get(), 0);
	captureOutput(39 * sizeof(UINT));
	Require(value(L"$iobserved") == 0, "branch values never leak from an earlier indirect call");
	checkLateChild(0);
	recording.list->SetComputeRoot32BitConstant(2, 8, 0);
	recording.list->ExecuteIndirect(opaque.Get(), 1, arguments.Get(), 8, nullptr, 0);
	Require(value(L"$ihits") == 3 && value(L"$itail") == 3 && value(L"$ipost") == prior->dispatch + 3,
		"an unknown signature cannot run the ordinary linked commands");
	captureOutput(40 * sizeof(UINT));
	loadIndirect("pre $saw_pre=$boundary\npost $saw_post=$boundary");
	MigotoCommandVmUtils::SetGlobal(L"$boundary", 17);
	MigotoCommandVmUtils::SetGlobal(L"$saw_post", -1);
	const auto boundary = [](ID3D12GraphicsCommandList *list, ID3D12CommandSignature *signature, UINT maximum,
		ID3D12Resource *args, UINT64 offset, ID3D12Resource *counts, UINT64 countOffset) {
		MigotoCommandVmUtils::State vm;
		Require(vm.Evaluate(L"$saw_pre") == 17 && vm.Evaluate(L"$saw_post") == -1,
			"ordinary pre has run but post is still pending when the game call is forwarded");
		list->ExecuteIndirect(signature, maximum, args, offset, counts, countOffset);
		MigotoCommandVmUtils::SetGlobal(L"$boundary", 23);
	};
	auto *indirectState = DX12CommandListRuntime::GetStatePtrFast(native);
	Require(indirectState != nullptr, "the indirect boundary uses the wrapper's registered state");
	DX12WrapperRuntimeUtils::ExecuteIndirect(native, *indirectState, known.Get(), DrawCall::DispatchIndirect,
		0, arguments.Get(), 8, nullptr, 0, boundary);
	Require(value(L"$saw_post") == 23, "post observes the return from the native ExecuteIndirect");
	// No graphics root or hash override is present. The synthetic import is
	// qualified by the compiler, although a source local cannot be qualified.
	const auto childIni = std::filesystem::current_path() / (stem + L"-indirect.ini");
	std::ofstream(childIni) << "namespace=Indirect Scope.ini\n[CommandListRead]\nif draw_type == 9\n"
		"local $temp=1\npre $temp=$temp+indirect_offset\npre $found=$temp\npost $restored=$temp\n"
		"endif\npost $outside=$temp\n";
	std::ofstream(iniPath) << "[Constants]\nglobal $temp=91\nglobal $found=0\nglobal $restored=0\nglobal $outside=0\n"
		"[ShaderRegexOnly]\nshader_model=cs_5_0\nrun=CommandList\\Indirect Scope.ini\\Read\n"
		"[Include]\ninclude=" << childIni.filename().string() << '\n';
	const bool loadedScope = DX12ModRuntimeLoad(iniPath.c_str());
	std::filesystem::remove(iniPath);
	std::filesystem::remove(childIni);
	Require(loadedScope, "load a namespaced compute-only indirect list");
	DX12ModRefreshRuntimeStateAfterReload();
	bind();
	recording.list->ExecuteIndirect(known.Get(), 0, arguments.Get(), 8, nullptr, 0);
	Require(value(L"$found") == 9 && value(L"$restored") == 9 && value(L"$outside") == 91,
		"compute-only regexes resolve named pre writes and restore qualified branch locals without leaking them");
	for (bool rejectHash : {true, false}) {
		const char *unsupported = "ps-t0=null\n";
		const char *scalar = "$sibling=$sibling+1\n";
		std::ofstream(iniPath) << "[Constants]\nglobal $sibling=0\n[ShaderOverrideRoot]\nhash=" << std::hex
			<< shaderInfo.cs << '\n' << (rejectHash ? unsupported : scalar)
			<< "[ShaderRegexRoot]\nshader_model=cs_5_0\n" << (rejectHash ? scalar : unsupported);
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "load linked root with only filtered actions");
		DX12ModRefreshRuntimeStateAfterReload();
		std::filesystem::remove(iniPath);
		bind();
		recording.list->ExecuteIndirect(known.Get(), 0, arguments.Get(), 8, nullptr, 0);
		Require(value(L"$sibling") == 0, "filtered empty roots still reject sibling commands on ExecuteIndirect");
		recording.list->Dispatch(0, 1, 1);
		Require(value(L"$sibling") == 1, "filtering ordinary direct dispatch actions remains unchanged");
	}
	UINT writeIndex = 41;
	std::vector<UINT> expectedResults;
	for (const char *unsafe : {"post handling=skip",
		"pre $undeclared=3", "pre $saved=$unknown+4", "local $\\bad\\name=2", "pre $saved=",
		"$undeclared=3", "post $undeclared=3", "local $saved=cs-t3",
		"post $unsafe=vs", "if ps\n$unsafe=1\nendif",
		"post $saved=ps-t1->height",
		"run=CustomShaderMissing", "run=CommandListMissing", "run=CommandListInspect",
		"post $unsafe=ResourceMissing->size"}) {
		loadIndirect(unsafe);
		recording.list->SetComputeRoot32BitConstant(2, writeIndex, 0);
		recording.list->ExecuteIndirect(known.Get(), 1, arguments.Get(), 8, nullptr, 0);
		Require(value(L"$ihits") == 0 && value(L"$ipost") == 0 && value(L"$itail") == 0,
			"a rejected child prevents partial execution of the entire linked program");
		expectedResults.push_back(20 + writeIndex);
		captureOutput(writeIndex++ * sizeof(UINT));
	}
	for (const char *supported : {"if 0\ncs-t0=null\nendif",
		"if 0\npre $saved=cs-t0->width\nendif", "checktextureoverride=cs-t0",
		"post $unsafe=Random(1)", "dispatch=1,1,1", "post draw=from_caller"}) {
		loadIndirect(supported);
		recording.list->SetComputeRoot32BitConstant(2, writeIndex, 0);
		recording.list->ExecuteIndirect(known.Get(), 1, arguments.Get(), 8, nullptr, 0);
		Require(value(L"$ihits") == 1 && value(L"$ipost") > 0 && value(L"$itail") == 1,
			"supported compute actions execute on ExecuteIndirect");
		expectedResults.push_back(20 + writeIndex);
		captureOutput(writeIndex++ * sizeof(UINT));
	}
	{
		loadIndirect("handling=skip");
		recording.list->SetComputeRoot32BitConstant(2, writeIndex, 0);
		recording.list->ExecuteIndirect(known.Get(), 1, arguments.Get(), 8, nullptr, 0);
		Require(value(L"$ihits") == 1 && value(L"$ipost") > 0 && value(L"$itail") == 1,
			"handling=skip executes pre/post and suppresses the indirect dispatch");
		expectedResults.push_back(expectedResults.back());
		captureOutput(writeIndex++ * sizeof(UINT));
	}
	std::ofstream(iniPath) << "[ShaderOverrideOnlySkip]\nhash=" << std::hex << shaderInfo.cs << "\nhandling=skip\n";
	Require(DX12ModRuntimeLoad(iniPath.c_str()), "load an unconditional root-only compute skip");
	DX12ModRefreshRuntimeStateAfterReload();
	std::filesystem::remove(iniPath);
	bind();
	recording.list->SetComputeRoot32BitConstant(2, writeIndex, 0);
	recording.list->ExecuteIndirect(known.Get(), 1, arguments.Get(), 8, nullptr, 0);
	recording.list->SetComputeRoot32BitConstant(2, 0, 0);
	recording.list->Dispatch(1, 1, 1); // Must skip both the indirect and direct calls.
	expectedResults.push_back(expectedResults.back());
	captureOutput(writeIndex++ * sizeof(UINT));
	Check(recording.list->Close());
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());
	D3D12_RANGE indirectReads{39 * sizeof(UINT), writeIndex * sizeof(UINT)};
	Check(readback->Map(0, &indirectReads, &mapped));
	const auto *results = static_cast<const UINT *>(mapped);
	bool preserved = results[39] == 27 && results[40] == 28;
	for (UINT i = 41; i < writeIndex; ++i)
		preserved &= results[i] == expectedResults[i - 41];
	readback->Unmap(0, &noWrites);
	Require(preserved, "ordinary, opaque, rejected and skipped indirect compute calls preserve exact GPU outputs");
}

void TestPreSkinOutputResizeAndDescriptorCache(ID3D12Device *device)
{
	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer),
		"wrap device for PreSkin output resize and descriptor cache test");
	wrappedDevice.Attach(static_cast<ID3D12Device *>(pointer));

	const D3D12_DESCRIPTOR_RANGE ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 2},
	};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrappedDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));

	constexpr char shader[] =
		"StructuredBuffer<uint> src : register(t0);"
		"RWStructuredBuffer<uint> dst : register(u0);"
		"cbuffer Params : register(b0) { uint vertexCount; uint bias; };"
		"[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {"
		" if (id.x < vertexCount) dst[id.x] = src[id.x] + bias; }";
	ComPtr<ID3DBlob> cs;
	Check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, nullptr));
	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
	psoDesc.pRootSignature = root.Get();
	psoDesc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pso;
	Check(wrappedDevice->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)));
	DX12PsoShaderInfo shaderInfo{};
	Require(DX12GetPipelineStateShaderInfo(DX12WrapperRuntimeUtils::UnwrapPipelineState(pso.Get()), &shaderInfo) &&
		shaderInfo.hasCS, "registered compute pipeline for output resize test");

	const auto stem = L"preskin-resize-cache-" + std::to_wstring(GetCurrentProcessId());
	const auto iniPath = std::filesystem::current_path() / (stem + L".ini");
	const auto dataPath = std::filesystem::current_path() / (stem + L".buf");
	constexpr UINT kOriginalCount = 64;
	constexpr UINT kOverrideCount = 128;
	{
		std::array<UINT, kOverrideCount> modData{};
		for (UINT i = 0; i < kOverrideCount; ++i)
			modData[i] = 1000 + i;
		std::ofstream data(dataPath, std::ios::binary);
		data.write(reinterpret_cast<const char *>(modData.data()), sizeof(modData));
	}
	const auto loadConfig = [&](uint32_t matchHash) {
		std::ofstream ini(iniPath);
		ini << "[ShaderOverrideSkinResize]\nhash=" << std::hex << shaderInfo.cs
			<< "\nchecktextureoverride=cs-t0\n"
			"[TextureOverrideSkinResize]\nhash=01234567\ncs_hash=" << shaderInfo.cs
			<< "\nmatch_cs_t0_hash=" << matchHash << std::dec
			<< "\ncs-t0=ResourceSkinWide\nhandling=skip\ndispatch=" << kOverrideCount << ",1,1\n"
			"[ResourceSkinWide]\ntype=Buffer\nstride=4\nfilename=" << dataPath.filename().string() << '\n';
		ini.close();
		const bool loaded = DX12ModRuntimeLoad(iniPath.c_str());
		std::filesystem::remove(iniPath);
		Require(loaded && DX12ModNeedsPreSkinningUavProbe(), "load PreSkin output resize config");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	// Enable PreSkin descriptor tracking before creating descriptors and recording bindings.
	loadConfig(1);

	const auto input = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, kOriginalCount * sizeof(UINT));
	{
		void *mapped = nullptr;
		Check(input->Map(0, nullptr, &mapped));
		auto *words = static_cast<UINT *>(mapped);
		for (UINT i = 0; i < kOriginalCount; ++i)
			words[i] = i + 1;
		input->Unmap(0, nullptr);
	}
	const auto cbvBuf = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, 256);
	const auto writeCbv = [&](UINT vertexCount, UINT bias) {
		void *mapped = nullptr;
		Check(cbvBuf->Map(0, nullptr, &mapped));
		std::memset(mapped, 0, 256);
		auto *words = static_cast<UINT *>(mapped);
		words[0] = vertexCount;
		words[1] = bias;
		cbvBuf->Unmap(0, nullptr);
	};
	writeCbv(kOriginalCount, 100);

	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC outputDesc = input->GetDesc();
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> output;
	Check(wrappedDevice->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const UINT inc = wrappedDevice->GetDescriptorHandleIncrementSize(heapDesc.Type);
	const auto cpuBase = heap->GetCPUDescriptorHandleForHeapStart();
	const auto gpuBase = heap->GetGPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Buffer.StructureByteStride = sizeof(UINT);
	srv.Buffer.NumElements = kOriginalCount;
	wrappedDevice->CreateShaderResourceView(input.Get(), &srv, cpuBase);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.StructureByteStride = sizeof(UINT);
	uav.Buffer.NumElements = kOriginalCount;
	wrappedDevice->CreateUnorderedAccessView(output.Get(), nullptr, &uav, {cpuBase.ptr + inc});
	D3D12_CONSTANT_BUFFER_VIEW_DESC cbvView{cbvBuf->GetGPUVirtualAddress(), 256};
	wrappedDevice->CreateConstantBufferView(&cbvView, {cpuBase.ptr + 2 * SIZE_T(inc)});

	List recording(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	auto *native = static_cast<ID3D12GraphicsCommandList *>(
		DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	const auto bind = [&]() {
		recording.list->SetPipelineState(pso.Get());
		recording.list->SetComputeRootSignature(root.Get());
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		recording.list->SetDescriptorHeaps(1, heaps);
		recording.list->SetComputeRootDescriptorTable(0, gpuBase);
	};
	bind();

	std::vector<DX12CurrentComputeUavBinding> uavs, srvs, cbvs;
	Require(DX12BindingTracker::GetCurrentComputeAll(native, &uavs, &srvs, &cbvs, nullptr) &&
		uavs.size() == 1 && srvs.size() == 1 && cbvs.size() == 1,
		"collect SRV, UAV and table CBV for PreSkin output resize test");
	const uint32_t viewHash = HashComputeBufferBinding(srvs.front());
	Require(viewHash != 0, "resolved live SRV hash for PreSkin output resize test");
	loadConfig(viewHash);

	const auto persistentCacheSize = []() {
		AcquireSRWLockShared(&gPreSkinPersistentDescriptorPatchLock);
		const size_t count = gPreSkinPersistentDescriptorPatchCache.size();
		ReleaseSRWLockShared(&gPreSkinPersistentDescriptorPatchLock);
		return count;
	};
	const auto rawDispatch = [](ID3D12GraphicsCommandList *list, UINT x, UINT y, UINT z) {
		list->Dispatch(x, y, z);
	};

	const auto readbackResized = Buffer(device, D3D12_HEAP_TYPE_READBACK, kOverrideCount * sizeof(UINT) * 2);
	const auto readbackOriginal = Buffer(device, D3D12_HEAP_TYPE_READBACK, kOriginalCount * sizeof(UINT));
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);

	// Dispatch #1: cold cache -> creates single self-output resized buffer and caches descriptor patch heap.
	DX12WrapperRuntimeUtils::Dispatch(native, kOriginalCount, 1, 1, rawDispatch);
	DX12ModRestorePreSkinningUavReplacement(native);
	Require(persistentCacheSize() == 1,
		"resized + count-patched PreSkin dispatch stores a persistent descriptor patch cache entry");

	DX12PreSkinOutputResizeBinding redirect;
	Require(DX12ModResolvePreSkinOutputResizeByGpuVa(native, output->GetGPUVirtualAddress(), &redirect) &&
		redirect.resizedResource && redirect.resizedByteWidth == kOverrideCount * sizeof(UINT),
		"resized output redirect resolves to the expanded vertex buffer");

	ID3D12Resource *cachedUav = nullptr;
	ID3D12Resource *cachedVertex = nullptr;
	ID3D12DescriptorHeap *cachedHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE cachedCpu{};
	bool cacheHit = false;
	Require(AcquirePreSkinOutputResizeCacheEntry(
			device, native, DX12WrapperRuntimeUtils::UnwrapResource(output.Get()),
			kOverrideCount * sizeof(UINT), sizeof(UINT), kOverrideCount, kOriginalCount * sizeof(UINT),
			&cachedUav, &cachedVertex, &cachedHeap, &cachedCpu, &cacheHit, nullptr) &&
		cacheHit && cachedUav == cachedVertex && cachedUav == redirect.resizedResource,
		"PreSkin output resize cache uses single-buffer self-output instead of a twin copy buffer");
	if (cachedUav)
		cachedUav->Release();
	if (cachedVertex)
		cachedVertex->Release();
	if (cachedHeap)
		cachedHeap->Release();

	// Dispatch #2: identical bindings and CBV -> hits persistent/TLS descriptor patch cache without growing it.
	DX12WrapperRuntimeUtils::Dispatch(native, kOriginalCount, 1, 1, rawDispatch);
	DX12ModRestorePreSkinningUavReplacement(native);
	Require(persistentCacheSize() == 1,
		"repeated resized + count-patched PreSkin dispatch reuses the cached descriptor patch heap");

	native->CopyBufferRegion(readbackResized.Get(), 0, redirect.resizedResource, 0, kOverrideCount * sizeof(UINT));
	{
		D3D12_RESOURCE_BARRIER copyOriginal{};
		copyOriginal.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		copyOriginal.Transition = {DX12WrapperRuntimeUtils::UnwrapResource(output.Get()),
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(1, &copyOriginal);
		native->CopyBufferRegion(readbackOriginal.Get(), 0, copyOriginal.Transition.pResource, 0,
			kOriginalCount * sizeof(UINT));
		std::swap(copyOriginal.Transition.StateBefore, copyOriginal.Transition.StateAfter);
		native->ResourceBarrier(1, &copyOriginal);
	}
	Check(recording.list->Close());
	DX12UploadChannelWaitOnQueue(queue.Get());
	ID3D12CommandList *batch[]{native};
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	// Dispatch #3 & #4: mutate CBV bias in place (100 -> 200). Must not serve stale cached CBV, then reuse new entry.
	writeCbv(kOriginalCount, 200);
	Check(recording.allocator->Reset());
	Check(recording.list->Reset(recording.allocator.Get(), nullptr));
	bind();
	DX12WrapperRuntimeUtils::Dispatch(native, kOriginalCount, 1, 1, rawDispatch);
	DX12ModRestorePreSkinningUavReplacement(native);
	Require(persistentCacheSize() == 2,
		"mutating CBV bytes invalidates the old fingerprint and caches the new patched descriptor heap");
	DX12WrapperRuntimeUtils::Dispatch(native, kOriginalCount, 1, 1, rawDispatch);
	DX12ModRestorePreSkinningUavReplacement(native);
	Require(persistentCacheSize() == 2,
		"repeated dispatch with the updated CBV reuses the new cached descriptor patch heap");
	native->CopyBufferRegion(readbackResized.Get(), kOverrideCount * sizeof(UINT),
		redirect.resizedResource, 0, kOverrideCount * sizeof(UINT));
	Check(recording.list->Close());
	queue->ExecuteCommandLists(1, batch);
	Drain(device, queue.Get());

	void *mappedResized = nullptr;
	Check(readbackResized->Map(0, nullptr, &mappedResized));
	const auto *resizedWords = static_cast<const UINT *>(mappedResized);
	bool pass1Ok = true;
	bool pass2Ok = true;
	for (UINT i = 0; i < kOverrideCount; ++i) {
		pass1Ok &= resizedWords[i] == 1000 + i + 100;
		pass2Ok &= resizedWords[kOverrideCount + i] == 1000 + i + 200;
	}
	const D3D12_RANGE noWrites{};
	readbackResized->Unmap(0, &noWrites);

	void *mappedOriginal = nullptr;
	Check(readbackOriginal->Map(0, nullptr, &mappedOriginal));
	const auto *originalWords = static_cast<const UINT *>(mappedOriginal);
	bool copyBackOk = true;
	for (UINT i = 0; i < kOriginalCount; ++i)
		copyBackOk &= originalWords[i] == 1000 + i + 100;
	readbackOriginal->Unmap(0, &noWrites);

	std::filesystem::remove(dataPath);
	Require(pass1Ok, "single-buffer self-output resized PreSkin writes all expanded elements on cached hit");
	Require(copyBackOk, "self-output PreSkin restore copies the leading original span back to the game UAV");
	Require(pass2Ok, "mutated CBV produces updated PreSkin outputs across all expanded elements");
}

void TestAutomaticDraws(ID3D12Device *device)
{
	Bunny::IniDocument ini;
	Require(ini.Parse(L"[Present]\nrun=CommandListAuto\n[CommandListAuto]\n"
		L"draw=auto\ndrawindexed=auto\ndrawindexedinstanced=auto\n"), "automatic draw config");
	Bunny::CommandListMap lists;
	Bunny::MigotoCommandListParser::ParseSections(ini, &lists);
	const bool needsIa = DrawCommandsNeedIaState(lists, {}, {}, {});
	Require(needsIa, "Present-only mod needs resident IA through a nested list");
	lists.erase(L"Present");
	Require(!DrawCommandsNeedIaState(lists, {}, {}, {}), "unused automatic draws leave IA tracking idle");
	std::unordered_map<std::wstring, DX12CompiledCommandListPlan> plans;
	BuildDx12CompiledCommandListPlans(lists, &plans);
	const auto &plan = plans.at(L"CommandListAuto");
	Require(!plan.unsupported, "automatic draws compile without freezing their counts");

	const LONG previousIa = InterlockedExchange(&gHasIaResidentStateRequirements, needsIa);
	const LONG previousPresent = InterlockedExchange(&gHasPresentRuntimeEffect, 1);
	DX12HotPathState::Update();
	List native(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ComPtr<ID3D12GraphicsCommandList> wrapped = native.list;
	void *pointer = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12GraphicsCommandList), &pointer), "auto draw wrapper");
	wrapped.Attach(static_cast<ID3D12GraphicsCommandList*>(pointer));
	auto *state = DX12CommandListRuntime::GetStatePtrFast(native.list.Get());
	Require(state != nullptr, "auto draw wrapper state");
	auto buffer = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	const auto address = buffer->GetGPUVirtualAddress();
	D3D12_VERTEX_BUFFER_VIEW vb{address + 16, 35, 8};
	D3D12_INDEX_BUFFER_VIEW ib{address + 32, 18, DXGI_FORMAT_R16_UINT};
	wrapped->IASetVertexBuffers(0, 1, &vb);
	wrapped->IASetIndexBuffer(&ib);

	const DX12IaHashState hashes{};
	DX12ModIaReplacement replacement;
	DX12CommandListExecutor vm(device, native.list.Get(), hashes, {}, &replacement);
	vm.SetExecutionMode(true, true);
	vm.ExecuteCompiledCommandListPlan(plan, 0, false);
	auto callbacks = RecordingDrawCallbacks();
	callbacks.setIndexBuffer = [](ID3D12GraphicsCommandList *list, const D3D12_INDEX_BUFFER_VIEW *view) {
		list->IASetIndexBuffer(view);
	};
	callbacks.setVertexBuffers = [](ID3D12GraphicsCommandList *list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW *views) {
		list->IASetVertexBuffers(start, count, views);
	};
	const DX12IaReplacementDrawExecutor draws(native.list.Get(), callbacks);
	const auto caller = DX12IaDrawInvocation::ForDrawInstanced(7, 3, 0, 5);
	const auto execute = [&](const DX12IaDrawInvocation *original) {
		recordedDraws.clear();
		draws.ExecuteReplacementDraws(replacement, state->ia, original);
	};
	using Draws = std::vector<std::array<int64_t, 6>>;
	execute(&caller);
	Require(recordedDraws == Draws{{0,4,1,0,0,0}, {1,9,1,0,0,0}, {1,9,3,0,0,5}},
		"effective subviews supply truncated counts, only instanced auto inherits the caller");
	execute(nullptr);
	Require(recordedDraws == Draws{{0,4,1,0,0,0}, {1,9,1,0,0,0}}, "no calling draw for instanced auto");

	replacement.vertexBuffers = {{}, {address, 40, 4}};
	replacement.hasIndexBuffer = true;
	replacement.indexBuffer = {address, 20, DXGI_FORMAT_R32_UINT};
	DX12IaReplacementBindingExecutor binding(native.list.Get(), callbacks);
	const DX12ActiveIaState originalIa = state->ia;
	binding.Apply(replacement);
	execute(&caller);
	Require(recordedDraws == Draws{{0,4,1,0,0,0}, {1,5,1,0,0,0}, {1,5,3,0,0,5}},
		"sparse VB replacement preserves slot zero and IB replacement changes count");
	binding.Restore(replacement, originalIa);
	replacement.vertexBuffers.clear();
	replacement.hasIndexBuffer = false;
	vb.StrideInBytes = 0;
	wrapped->IASetVertexBuffers(0, 1, &vb);
	wrapped->IASetIndexBuffer(nullptr);
	execute(&caller);
	Require(recordedDraws.empty(), "zero stride and unbound index buffer skip automatic draws");
	replacement.hasIndexBuffer = true;
	replacement.indexBuffer = {address, 20, DXGI_FORMAT_UNKNOWN};
	replacement.vertexBuffers = {{address, 3, 4}};
	execute(&caller);
	Require(recordedDraws.empty(), "invalid index format and incomplete vertex skip automatic draws");
	replacement.indexBuffer = {};
	replacement.vertexBuffers = {{address, 24, 4}};
	execute(&caller);
	Require(recordedDraws == Draws{{0,6,1,0,0,0}}, "new slot-zero replacement restores automatic vertex count");

	Check(wrapped->Close());
	InterlockedExchange(&gHasPresentRuntimeEffect, previousPresent);
	InterlockedExchange(&gHasIaResidentStateRequirements, previousIa);
	DX12HotPathState::Update();
}

void TestNativePaletteViewCoverage(ID3D12Device *device)
{
	using namespace DX12StageGates;
	Bunny::IniDocument palette, ordinary;
	Require(palette.Parse(L"[DX12Gates]\ndescriptor_native_palette_views=1\n") &&
		ordinary.Parse(L"[DX12Gates]\ndescriptor_mirror=0\n"), "parse descriptor modes");
	Configure(palette, false);
	Require(!CompleteLogicalViews() && !Enabled(Gate::DescriptorLogical) &&
		Enabled(Gate::DescriptorMirror) && Enabled(Gate::ModDrawSrvLegacy) &&
		Enabled(Gate::NativePaletteViews) && Enabled(Gate::ModPreskinProbe),
		"palette input tracking keeps the producer hook and draw SRV mirror independent of global logical descriptors");
	Configure(ordinary, false, true);
	Require(!Enabled(Gate::DescriptorMirror) && Enabled(Gate::NativePaletteViews) && !CompleteLogicalViews(),
		"F10 does not change the view creation policy for existing heaps");

	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap palette audit device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{type, 6, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{type, 6, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> staging, visible;
	Check(wrapped->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&staging)));
	Check(wrapped->CreateDescriptorHeap(&visibleDesc, IID_PPV_ARGS(&visible)));
	const UINT stride = wrapped->GetDescriptorHandleIncrementSize(type);
	const auto slot = [stride](ID3D12DescriptorHeap *heap, UINT index) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * stride};
	};

	const auto input = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC buffer = input->GetDesc();
	buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> output;
	Check(wrapped->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer = {1, 15, 16};
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer = {0, 16, 16};
	D3D12_SHADER_RESOURCE_VIEW_DESC texture{};
	texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	texture.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	texture.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	texture.Texture2D.MipLevels = 1;
	wrapped->CreateShaderResourceView(input.Get(), &srv, slot(staging.Get(), 0));
	wrapped->CreateUnorderedAccessView(output.Get(), nullptr, &uav, slot(staging.Get(), 1));
	wrapped->CreateShaderResourceView(nullptr, &texture, slot(staging.Get(), 2));
	wrapped->CopyDescriptorsSimple(3, slot(visible.Get(), 0), slot(staging.Get(), 0), type);
	DX12DescriptorSummary view{};
	Require(DX12FindNativePaletteView(slot(visible.Get(), 0).ptr, &view) &&
		view.structureByteStride == 16 && view.huntHash, "copied native SRV is visible to the producer");
	const UINT paletteHash = DX12HashDescriptorBufferView(&view, 0, view.viewSize);
	Require(DX12FindNativePaletteView(slot(visible.Get(), 1).ptr, &view) &&
		view.kind == "UAV" && view.resource == DX12WrapperRuntimeUtils::UnwrapResource(output.Get()),
		"copied output UAV preserves resource identity");
	Require(!DX12FindDescriptorSummaryByCpuHandle(slot(visible.Get(), 0).ptr, &view) &&
		!DX12FindNativePaletteView(slot(visible.Get(), 2).ptr, &view),
		"generic lookup and unrelated descriptors are outside the palette path");
	wrapped->CopyDescriptorsSimple(1, slot(visible.Get(), 2), slot(staging.Get(), 2), type);
	Require(!DX12FindNativePaletteView(slot(visible.Get(), 2).ptr, &view) &&
		DX12FindNativePaletteView(slot(visible.Get(), 1).ptr, &view) && view.kind == "UAV",
		"an empty slot copy leaves the neighboring palette view intact");

	const auto config = std::filesystem::current_path() /
		(L"sparse-palette-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	const auto shaderPath = std::filesystem::path(config).replace_extension(L".cso");
	const auto uiTexPath = std::filesystem::path(config).replace_extension(L".dds");
	WriteSinglePixelDds(uiTexPath, 0xff00ff00);
	constexpr char shaderSource[] =
		"StructuredBuffer<uint4> palette:register(t0); RWStructuredBuffer<uint4> dst:register(u0);"
		"[numthreads(1,1,1)] void main(){dst[0]=palette[0];}";
	ComPtr<ID3DBlob> shader;
	Check(D3DCompile(shaderSource, sizeof(shaderSource)-1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr));
	{
		std::ofstream binary(shaderPath, std::ios::binary);
		binary.write(static_cast<const char *>(shader->GetBufferPointer()), shader->GetBufferSize());
		std::ofstream ini(config);
		ini << "[ShaderOverridePalette]\nhash=0123456789abcdef\nchecktextureoverride=cs-t0\n"
			"[TextureOverridePalette]\nhash=01234567\ncs_hash=0123456789abcdef\nmatch_cs_t0_hash=" << std::hex << paletteHash <<
			"\ncs_palette_srv_slot=0\ncs_preskin_palette_resource=ResourcePaletteInput\n"
			"cs_preskin_command_list=CommandListSkin\ncs_preskin_output_resource=ResourceSkinned\nhandling=skip\n"
			"[ResourcePaletteInput]\n[ResourceSkinned]\ntype=RWStructuredBuffer\nstride=16\narray=1\n"
			"compute_scope=command_list\ncompute_full_write=1\n"
			"[CommandListSkin]\nif thread_group_count_x == 2\nrun=CustomShaderSkin\nendif\n"
			"[CustomShaderSkin]\ncs=" << shaderPath.filename().string() <<
			"\ncs-t0=ResourcePaletteInput\ncs-u0=ResourceSkinned\ndispatch=1,1,1\n"
			"[ResourceOverlayUi]\nfilename=" << uiTexPath.filename().string() << "\n";
	}
	const bool loaded = DX12ModRuntimeLoad(config.c_str());
	std::filesystem::remove(config);
	Require(loaded && DX12ModNeedsPreSkinningUavProbe(), "enable recording hooks for the loaded palette producer");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_DESCRIPTOR_RANGE ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
	D3D12_ROOT_PARAMETER parameter{};
	parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameter.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &parameter};
	ComPtr<ID3DBlob> signature;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)));
	{
		auto state = std::make_unique<DX12SimulateContext>();
		using Runtime = DX12CommandListRuntime;
		Runtime::RememberComputeRootDescriptor(state.get(), 2, D3D12_ROOT_PARAMETER_TYPE_SRV, input->GetGPUVirtualAddress());
		Runtime::RememberComputeRootSignature(state.get(), DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get()));
		Require(!state->computeRootDescriptors[2].valid, "changing compute signature invalidates root descriptors");
	}
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.list->SetComputeRootSignature(root.Get());
	ID3D12DescriptorHeap *heaps[]{visible.Get()};
	recording.list->SetDescriptorHeaps(1, heaps);
	recording.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	std::vector<DX12CurrentComputeUavBinding> uavs, srvs;
	Require(DX12BindingTracker::CollectNativePaletteBindings(native, 1, uavs, srvs) &&
		srvs.size() == 1 && uavs.size() == 1 &&
		uavs.front().descriptor.resource == DX12WrapperRuntimeUtils::UnwrapResource(output.Get()),
		"the actual producer collector resolves the native table in sparse mode");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
	pipelineDesc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	ComPtr<ID3D12PipelineState> pipeline;
	Check(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
	recording.list->SetPipelineState(pipeline.Get());
	const std::array<UINT, 4> expected{41, 42, 43, 44};
	void *mapped = nullptr;
	const D3D12_RANGE noRead{};
	Check(input->Map(0, &noRead, &mapped));
	memset(mapped, 0, 48);
	memcpy(static_cast<char *>(mapped) + 16, expected.data(), sizeof(expected));
	input->Unmap(0, nullptr);

	bool skipNative = false;
	constexpr UINT64 producerHash = 0x0123456789abcdef;
	Require(DX12ModTryCapturePaletteOnly(native, producerHash, {2, 1, 1}, &skipNative) && skipNative,
		"a named PreSkin dispatch publishes its written output and honors handling=skip");
	DX12PreSkinOutputResizeBinding redirect;
	Require(DX12ModResolvePreSkinOutputResizeByGpuVa(native, output->GetGPUVirtualAddress(), &redirect) &&
		redirect.resizedByteWidth == sizeof(expected), "IA resolves the buffer from this dispatch");
	Require(DX12ModTryCapturePaletteOnly(native, producerHash, {1, 1, 1}, &skipNative) && !skipNative,
		"a condition that issues no dispatch cannot skip the game using last invocation's output");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(expected));
	native->CopyBufferRegion(readback.Get(), 0, redirect.resizedResource, 0, sizeof(expected));
	Check(recording.list->Close());
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12CommandList *submitted[]{native};
	queue->ExecuteCommandLists(1, submitted);
	Drain(device, queue.Get());
	Check(readback->Map(0, nullptr, &mapped));
	const bool matched = memcmp(mapped, expected.data(), sizeof(expected)) == 0;
	readback->Unmap(0, &noRead);
	std::filesystem::remove(shaderPath);
	Require(matched, "PreSkin reads a nonzero first element once and copies its result to the IA buffer");

	{
		// Re-enable real NativePaletteViews + DescriptorMirror (ModDrawSrvLegacy=1) and
		// activate draw-SRV tracking so useLayoutDirectSrv actually runs DX12QueueDirectDrawTexture.
		Configure(palette, false);
		const auto uiConfig = std::filesystem::current_path() /
			(L"sparse-palette-ui-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
		{
			std::ofstream ini(uiConfig);
			ini << "[ShaderOverrideOverlayUi]\nhash=0123456789abcdef\nchecktextureoverride=ib\n"
				"[TextureOverrideOverlayUi]\nhash=11223344\nmatch_first_index=0\nps-t127=ResourceOverlayUi\n"
				"[ResourceOverlayUi]\nfilename=" << uiTexPath.filename().string() << "\n";
		}
		Require(DX12ModRuntimeLoad(uiConfig.c_str()), "load NativePaletteViews UI overlay fixture");
		std::filesystem::remove(uiConfig);
		DX12ModRefreshRuntimeStateAfterReload();
		Require(!CompleteLogicalViews() && Enabled(Gate::NativePaletteViews) && Enabled(Gate::ModDrawSrvLegacy) &&
			(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed) & 1u) != 0,
			"NativePaletteViews=1 activates layout-direct SRV path with graphics SRV observation");

		List gfxList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		gfxList.list->SetDescriptorHeaps(1, heaps);
		gfxList.list->SetGraphicsRootSignature(root.Get());
		gfxList.list->SetGraphicsRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
		auto *nativeGfx = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(gfxList.list.Get()));
		DX12ModIaReplacement uiRep;
		DX12CommandListExecutor uiExec(device, nativeGfx, {}, {DrawCall::DrawInstanced, 4}, &uiRep);
		const Bunny::CommandListTarget ps127{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 127};
		const Bunny::CommandListTarget ps0{Bunny::CommandListTargetKind::ShaderResource, Bunny::CommandListShaderStage::Pixel, 0};
		std::shared_ptr<DX12DirectDrawPatchList> probePatches;
		bool slotAbsent = false;
		Require(!DX12QueueDirectDrawTexture(device, nativeGfx, ps127, L"ResourceOverlayUi",
				DX12ModGetReloadGenerationFast(), probePatches, &slotAbsent) && slotAbsent,
			"DX12QueueDirectDrawTexture reports slot_not_declared via outSlotAbsentInRoot for undeclared ps-t127");
		std::shared_ptr<const DX12TextureView> uiSaved;
		Require(uiExec.ApplySetDescriptorResourceAction(ps127, L"ResourceOverlayUi") &&
			(!uiExec.mOrderedGraphicsSrvPatches || uiExec.mOrderedGraphicsSrvPatches->empty()) &&
			uiExec.mPixelShaderResourceNames.contains(127) &&
			uiExec.ReadGraphicsTexture(ps127, uiSaved) && uiSaved && uiSaved->resource,
			"NativePaletteViews=1 preserves high-slot ps-t127 custom UI texture bookkeeping when absent from host 3D root");
		std::shared_ptr<const DX12TextureView> uiPreserved;
		Require(!uiExec.ApplySetDescriptorResourceAction(ps127, L"ResourceMissingUi", true) &&
			uiExec.mPixelShaderResourceNames.contains(127) &&
			uiExec.ReadGraphicsTexture(ps127, uiPreserved) && uiPreserved && uiPreserved->resource,
			"NativePaletteViews=1 preserves existing ps-t127 custom UI texture on missing unless_null source");
		std::shared_ptr<const DX12TextureView> uiCleared;
		Require(uiExec.ApplySetDescriptorResourceAction(ps127, L"null") &&
			uiExec.mPixelShaderResourceNames.contains(127) &&
			uiExec.mPixelShaderResourceNames.at(127) == L"null" &&
			(!uiExec.ReadGraphicsTexture(ps127, uiCleared) || !uiCleared || !uiCleared->resource),
			"NativePaletteViews=1 clears ps-t127 custom UI texture on explicit null");
		Check(gfxList.list->Close());

		List heaplessList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		heaplessList.list->SetGraphicsRootSignature(root.Get());
		auto *nativeHeapless = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(heaplessList.list.Get()));
		DX12ModIaReplacement heaplessRep;
		DX12CommandListExecutor heaplessExec(device, nativeHeapless, {}, {DrawCall::DrawInstanced, 4}, &heaplessRep);
		std::shared_ptr<const DX12TextureView> heaplessSaved;
		Require(heaplessExec.ApplySetDescriptorResourceAction(ps127, L"ResourceOverlayUi") &&
			(!heaplessExec.mOrderedGraphicsSrvPatches || heaplessExec.mOrderedGraphicsSrvPatches->empty()) &&
			heaplessExec.mPixelShaderResourceNames.contains(127) &&
			heaplessExec.ReadGraphicsTexture(ps127, heaplessSaved) && heaplessSaved && heaplessSaved->resource,
			"NativePaletteViews=1 preserves undeclared ps-t127 custom UI texture even on heapless 3D draws");
		Require(!heaplessExec.ApplySetDescriptorResourceAction(ps0, L"ResourceOverlayUi") &&
			!heaplessExec.mPixelShaderResourceNames.contains(0),
			"NativePaletteViews=1 still rejects declared ps-t0 on heapless 3D draws");
		Check(heaplessList.list->Close());

		// When no TextureOverride draw-SRV replacement is loaded (srvPropertyEpoch[0] is even),
		// NativePaletteViews=1 must still preserve custom UI SRV bindings (e.g. fallback Present UI).
		const auto uiNoDrawSrvConfig = std::filesystem::current_path() /
			(L"sparse-palette-ui-nodraw-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
		{
			std::ofstream ini(uiNoDrawSrvConfig);
			ini << "[ResourceOverlayUi]\nfilename=" << uiTexPath.filename().string() << "\n";
		}
		Require(DX12ModRuntimeLoad(uiNoDrawSrvConfig.c_str()), "load NativePaletteViews no-draw-SRV UI fixture");
		std::filesystem::remove(uiNoDrawSrvConfig);
		DX12ModRefreshRuntimeStateAfterReload();
		Require(Enabled(Gate::ModDrawSrvLegacy) &&
			(DX12HotPathState::srvPropertyEpoch[0].load(std::memory_order_relaxed) & 1u) == 0,
			"graphics SRV observation stays idle without draw-SRV TextureOverrides");
		List idleList(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		idleList.list->SetGraphicsRootSignature(root.Get());
		auto *nativeIdle = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(idleList.list.Get()));
		DX12ModIaReplacement idleRep;
		DX12CommandListExecutor idleExec(device, nativeIdle, {}, {DrawCall::DrawInstanced, 4}, &idleRep);
		std::shared_ptr<const DX12TextureView> idleSaved;
		Require(idleExec.ApplySetDescriptorResourceAction(ps127, L"ResourceOverlayUi") &&
			idleExec.mPixelShaderResourceNames.contains(127) &&
			idleExec.ReadGraphicsTexture(ps127, idleSaved) && idleSaved && idleSaved->resource,
			"NativePaletteViews=1 preserves custom UI ps-t127 binding when graphics SRV observation is idle");
		Check(idleList.list->Close());
	}
	std::filesystem::remove(uiTexPath);

	const auto dest = slot(visible.Get(), 0);
	const auto untracked = slot(staging.Get(), 2);
	wrapped->CopyDescriptors(1, &dest, nullptr, 1, &untracked, nullptr, type);
	Require(!DX12FindNativePaletteView(dest.ptr, &view), "untracked copy clears the overwritten palette view");
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{input->GetGPUVirtualAddress(), 256};
	wrapped->CreateConstantBufferView(&cbv, slot(staging.Get(), 1));
	Require(!DX12FindNativePaletteView(slot(staging.Get(), 1).ptr, &view), "direct CBV overwrite clears the prior UAV");
	wrapped->CreateShaderResourceView(nullptr, &srv, slot(staging.Get(), 0));
	Require(!DX12FindNativePaletteView(slot(staging.Get(), 0).ptr, &view), "null SRV clears the prior input");
	Configure(ordinary, false);
}

void TestLogicalViewsWithoutCbv(ID3D12Device *device)
{
	using namespace DX12StageGates;
	Bunny::IniDocument full, partial;
	Require(full.Parse(L"[DX12Gates]\ndescriptor_mirror=0\n") &&
		partial.Parse(L"[DX12Gates]\ndescriptor_mirror=0\ndescriptor_cbv=0\n"), "parse CBV coverage profiles");
	Configure(full, false);

	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap partial descriptor audit device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC cpuDesc{type, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	const D3D12_DESCRIPTOR_HEAP_DESC gpuDesc{type, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> cpu, gpu;
	Check(wrapped->CreateDescriptorHeap(&cpuDesc, IID_PPV_ARGS(&cpu)));
	Check(wrapped->CreateDescriptorHeap(&gpuDesc, IID_PPV_ARGS(&gpu)));
	const auto stride = wrapped->GetDescriptorHandleIncrementSize(type);
	const auto slot = [stride](ID3D12DescriptorHeap *heap, UINT index) -> D3D12_CPU_DESCRIPTOR_HANDLE {
		return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * stride};
	};
	const auto input = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 256);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{input->GetGPUVirtualAddress(), 256};
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = 64;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.Format = DXGI_FORMAT_R32_UINT;
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.NumElements = 1;

	wrapped->CreateShaderResourceView(input.Get(), &srv, slot(cpu.Get(), 0));
	wrapped->CreateUnorderedAccessView(nullptr, nullptr, &uav, slot(cpu.Get(), 1));
	wrapped->CreateConstantBufferView(&cbv, slot(cpu.Get(), 2));
	wrapped->CreateShaderResourceView(input.Get(), &srv, slot(cpu.Get(), 3));
	DX12DescriptorSummary summary{};
	Require(DX12FindDescriptorSummaryByCpuHandleLight(slot(cpu.Get(), 2).ptr, &summary) &&
		summary.kind == "CBV", "complete recording exposes original CBV");

	Configure(partial, false, true);
	Require(CompleteLogicalViews() && !CompleteLogical() && Enabled(Gate::ModPreskinProbe) &&
		!Enabled(Gate::ModPreskinApply) && Enabled(Gate::DescriptorHistory), "partial coverage keeps the probe and view history");
	wrapped->CreateConstantBufferView(&cbv, slot(cpu.Get(), 3));
	Require(!DX12FindDescriptorSummaryByCpuHandleLight(slot(cpu.Get(), 3).ptr, &summary) &&
		!DX12FindDescriptorSummaryByCpuHandleLight(slot(cpu.Get(), 2).ptr, &summary),
		"CBV overwrite removes former SRV and earlier CBVs are no longer exposed");

	wrapped->CopyDescriptorsSimple(3, slot(gpu.Get(), 0), slot(cpu.Get(), 0), type);
	constexpr UINT slots[]{0, 1, 2};
	DX12DescriptorSummary recorded[3];
	uint8_t found[3];
	auto *nativeHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(gpu.Get());
	DX12FindDescriptorSummariesByHeapSlot(nativeHeap, slots, std::size(slots), recorded, found, true);
	Require(found[0] && recorded[0].kind == "SRV" && found[1] && recorded[1].kind == "UAV" && !found[2],
		"mixed copies preserve typed views and omit previous CBVs");

	const auto config = std::filesystem::current_path() /
		(L"palette-coverage-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	{
		std::ofstream ini(config);
		ini << "[ShaderOverridePalette]\nhash=0123456789abcdef\nchecktextureoverride=cs-t0\n"
			"[TextureOverridePalette]\nhash=01234567\ncs_hash=0123456789abcdef\n"
			"match_cs_t0_hash=abcdef01\ncs_palette_srv_slot=0\ncs_palette_capture_draw=1\n";
	}
	const bool loaded = DX12ModRuntimeLoad(config.c_str());
	std::filesystem::remove(config);
	Require(loaded && DX12ModNeedsPreSkinningUavProbe(), "enable the real producer binding hooks");
	DX12ModRefreshRuntimeStateAfterReload();
	const D3D12_DESCRIPTOR_RANGE ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, 2}};
	D3D12_ROOT_PARAMETER table{};
	table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	table.DescriptorTable = {static_cast<UINT>(std::size(ranges)), ranges};
	const D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &table};
	ComPtr<ID3DBlob> blob;
	Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(wrapped->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	List recording(wrapped.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.list->SetComputeRootSignature(root.Get());
	ID3D12DescriptorHeap *heaps[]{gpu.Get()};
	recording.list->SetDescriptorHeaps(1, heaps);
	recording.list->SetComputeRootDescriptorTable(0, gpu->GetGPUDescriptorHandleForHeapStart());
	auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(recording.list.Get()));
	std::vector<DX12CurrentComputeUavBinding> uavs, srvs;
	Require(DX12BindingTracker::CollectNativePaletteBindings(native, 1, uavs, srvs) &&
		srvs.size() == 1 && uavs.size() == 1 &&
		srvs.front().descriptor.resource == DX12WrapperRuntimeUtils::UnwrapResource(input.Get()),
		"the native palette probe resolves both copied views without CBV coverage");
	Check(recording.list->Close());

	DescriptorRecord record;
	Require(!DX12DescriptorHeapShadowUtils::FindLatestDescriptor(slot(gpu.Get(), 2).ptr, &record),
		"copy did not publish an old CBV in the new destination slot");
	const auto destination = slot(gpu.Get(), 0);
	const auto source = slot(cpu.Get(), 3);
	const unsigned huntingMode = DX12HuntGetMode();
	DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED, 0);
	Require(DX12FrameAnalysis::Begin(), "open a real capture for partial descriptor history");
	DX12FrameAnalysis::RequestCapture();
	DX12FrameAnalysis::BeginCapture();
	const auto initialEpoch = CurrentDescriptorEpoch();
	auto smallerSrv = srv;
	smallerSrv.Buffer.FirstElement = 1;
	smallerSrv.Buffer.NumElements--;
	wrapped->CreateShaderResourceView(input.Get(), &smallerSrv, destination);
	const auto updatedEpoch = CurrentDescriptorEpoch();
	DX12PrimeDescriptorHistoryForHunting();
	Require(updatedEpoch > initialEpoch &&
		FindDescriptorSummaryByCpuHandleAtEpochAndKind(destination.ptr, initialEpoch, "SRV", &summary) &&
		summary.firstElement == 0 &&
		FindDescriptorSummaryByCpuHandleAtEpochAndKind(destination.ptr, updatedEpoch, "SRV", &summary) &&
		summary.firstElement == 1, "capture distinguishes views written into the same slot");
	wrapped->CopyDescriptors(1, &destination, nullptr, 1, &source, nullptr, type);
	const auto erasedEpoch = CurrentDescriptorEpoch();
	Require(!DX12FindDescriptorSummaryByCpuHandleLight(destination.ptr, &summary),
		"copy from an untracked CBV replaces a previously tracked GPU SRV");
	UINT64 slotVersion = 0, slotValue = 0;
	Require(DX12GetDescriptorSlotIdentities(nativeHeap, slots, 1, &slotVersion, &slotValue) && !slotValue,
		"an erased materialized slot does not republish its old chunk value");
	wrapped->CopyDescriptorsSimple(1, destination, slot(cpu.Get(), 0), type);
	const auto copiedEpoch = CurrentDescriptorEpoch();
	Require(copiedEpoch > erasedEpoch && erasedEpoch > updatedEpoch &&
		!FindDescriptorSummaryByCpuHandleAtEpochAndKind(destination.ptr, erasedEpoch, "SRV", &summary) &&
		FindDescriptorSummaryByCpuHandleAtEpoch(destination.ptr, erasedEpoch, &summary) && summary.kind.empty() &&
		FindDescriptorSummaryByCpuHandleAtEpochAndKind(destination.ptr, copiedEpoch, "SRV", &summary) &&
		summary.firstElement == 0, "capture records an unknown overwrite and a later restored SRV");
	wrapped->CreateConstantBufferView(&cbv, destination);
	Require(DX12GetDescriptorSlotIdentities(nativeHeap, slots, 1, &slotVersion, &slotValue) && !slotValue,
		"direct overwrite also leaves the materialized slot identity empty");
	const auto capture = DX12FrameAnalysis::EndCapture();
	Require(capture != 0 && CurrentDescriptorEpoch() == 0, "capture epochs are disabled outside frame capture");
	DX12FrameAnalysis::End(capture);
	DX12HuntApplyConfiguration(huntingMode, 0);

	Configure(full, false, true);
	Require(CompleteLogicalViews() && !CompleteLogical(), "re-enabling CBV writes cannot fill missed history");
	Configure(partial, false);
	TestNativePaletteUploads(device);
}

void TestPhysicalDescriptorShadowAllocation(ID3D12Device *device, bool testPaletteCopies = false)
{
	if (testPaletteCopies) {
		Bunny::IniDocument defaults;
		DX12StageGates::Configure(defaults, false);
	}
	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw),
		"wrap the device used by the descriptor copy test");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	constexpr UINT slots = 262144;
	constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{type, slots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	const D3D12_DESCRIPTOR_HEAP_DESC cpuDesc{type, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
	ComPtr<ID3D12DescriptorHeap> visible, cpu;
	Check(wrapped->CreateDescriptorHeap(&visibleDesc, IID_PPV_ARGS(&visible)));
	Check(wrapped->CreateDescriptorHeap(&cpuDesc, IID_PPV_ARGS(&cpu)));
	const auto base = visible->GetCPUDescriptorHandleForHeapStart();
	const auto staging = cpu->GetCPUDescriptorHandleForHeapStart();
	const auto increment = wrapped->GetDescriptorHandleIncrementSize(type);
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot source;
	Require(DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(base.ptr, type, &source) &&
		source.heap->readable && !source.heap->readable->GetFootprint().heaps,
		"creating a game heap allocates no native shadow storage");
	D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
	nullView.Format = DXGI_FORMAT_R32_UINT;
	nullView.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullView.Buffer.NumElements = 1;
	for (UINT index = 0; index < cpuDesc.NumDescriptors; ++index)
		wrapped->CreateShaderResourceView(nullptr, &nullView, {staging.ptr + SIZE_T(index) * increment});

	for (UINT slot = 0; slot < slots; slot += 256)
		wrapped->CopyDescriptorsSimple(1, {base.ptr + SIZE_T(slot) * increment}, staging, type);
	constexpr UINT boundary = 8192;
	wrapped->CopyDescriptorsSimple(4, {base.ptr + SIZE_T(boundary - 2) * increment}, staging, type);
	Require(source.heap->readable->CopyTo(boundary - 2, 4, staging),
		"the physical mirror can read a range spanning two backing heaps");
	const auto footprint = source.heap->readable->GetFootprint();
	printf("descriptor shadow slots=%u nativeHeaps=%u mirroredSlots=%u\n",
		slots, footprint.heaps, footprint.slots);
	Require(footprint.heaps > 0 && footprint.heaps <= 32 && footprint.slots == slots,
		"large game heaps do not create hundreds of native descriptor heap objects");
	visible.Reset();
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot released;
	Require(!DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(base.ptr, type, &released),
		"releasing the application heap removes its shadow");
	std::weak_ptr<DescriptorHeapRecord> retired = source.heap;
	Require(source.heap->readable->GetFootprint().slots == slots,
		"an in-flight reader keeps the retired mirror alive");
	source.heap.reset();
	Require(retired.expired(), "the last reader releases the retired mirror without another heap event");

	if (testPaletteCopies) {
		Bunny::IniDocument palette;
		Require(palette.Parse(L"[DX12Gates]\ndescriptor_native_palette_views=1\n"), "parse native palette mode");
		DX12StageGates::Configure(palette, false);
	}
	const D3D12_DESCRIPTOR_HEAP_DESC smallVisibleDesc{type, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	Check(wrapped->CreateDescriptorHeap(&smallVisibleDesc, IID_PPV_ARGS(&visible)));
	const auto cbvBase = visible->GetCPUDescriptorHandleForHeapStart();
	const auto uploadBuffer = Buffer(wrapped.Get(), D3D12_HEAP_TYPE_UPLOAD, 512);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC first{uploadBuffer->GetGPUVirtualAddress(), 256};
	const D3D12_CONSTANT_BUFFER_VIEW_DESC second{first.BufferLocation + 256, 256};
	wrapped->CreateConstantBufferView(&second, {cbvBase.ptr + increment});
	DX12DescriptorHeapShadowUtils::ResolvedHeapSlot cbvSource;
	Require(DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(cbvBase.ptr, type, &cbvSource) &&
		cbvSource.heap->readable && cbvSource.heap->readable->GetFootprint().heaps == 0,
		"a directly created CBV consumes no native mirror until a patch needs it");

	// The logical record still names the second address after the native
	// interop write. Copying adjacent source ranges to scattered destinations
	// must preserve both the opaque descriptor and destination ordering.
	wrapped->CreateConstantBufferView(&second, staging);
	device->CreateConstantBufferView(&first, staging);
	const D3D12_CPU_DESCRIPTOR_HANDLE scatterDst[]{cbvBase, {cbvBase.ptr + 2 * SIZE_T(increment)}};
	const D3D12_CPU_DESCRIPTOR_HANDLE adjacentSrc[]{staging, {staging.ptr + increment}};
	wrapped->CreateConstantBufferView(&second, adjacentSrc[1]);
	wrapped->CopyDescriptors(2, scatterDst, nullptr, 2, adjacentSrc, nullptr, type);
	// The application owns the CPU staging slots and can reuse them as
	// soon as CopyDescriptors returns. The destination still names 'first'.
	wrapped->CreateConstantBufferView(&second, staging);

	void *uploadData = nullptr;
	const D3D12_RANGE noRead{};
	Check(uploadBuffer->Map(0, &noRead, &uploadData));
	const UINT expected[]{41, 106, 106};
	memcpy(uploadData, expected, sizeof(UINT));
	memcpy(static_cast<char *>(uploadData) + 256, expected + 1, sizeof(UINT));
	uploadBuffer->Unmap(0, nullptr);
	ComPtr<ID3D12DescriptorHeap> patched;
	Check(device->CreateDescriptorHeap(&smallVisibleDesc, IID_PPV_ARGS(&patched)));
	const auto patchedBase = patched->GetCPUDescriptorHandleForHeapStart();
	Require(DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(cbvSource, 3, patchedBase),
		"a table patch preserves scattered opaque copies and materializes the deferred CBV");

	D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 3, 0, 0, 0};
	D3D12_ROOT_PARAMETER roots[2]{};
	roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	roots[0].DescriptorTable = {1, &range};
	roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	const D3D12_ROOT_SIGNATURE_DESC signature{2, roots};
	ComPtr<ID3DBlob> serialized, shader;
	Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr));
	constexpr char code[] = "cbuffer A:register(b0){uint a;}; cbuffer B:register(b1){uint b;};"
		"cbuffer C:register(b2){uint c;};"
		"RWStructuredBuffer<uint> result:register(u0);"
		"[numthreads(1,1,1)] void main(){result[0]=a;result[1]=b;result[2]=c;}";
	Check(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0,
		&shader, nullptr));
	ComPtr<ID3D12RootSignature> root;
	Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&root)));
	ComPtr<ID3D12PipelineState> pipeline;
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = root.Get();
	pipelineDesc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
	Check(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)));
	D3D12_HEAP_PROPERTIES outputHeap{};
	outputHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	auto outputDesc = uploadBuffer->GetDesc();
	outputDesc.Width = sizeof(expected);
	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> output;
	Check(device->CreateCommittedResource(&outputHeap, D3D12_HEAP_FLAG_NONE, &outputDesc,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output)));
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(expected));
	List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	ID3D12DescriptorHeap *bound[]{patched.Get()};
	recording.list->SetDescriptorHeaps(1, bound);
	recording.list->SetComputeRootSignature(root.Get());
	recording.list->SetComputeRootDescriptorTable(0, patched->GetGPUDescriptorHandleForHeapStart());
	recording.list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
	recording.list->SetPipelineState(pipeline.Get());
	recording.list->Dispatch(1, 1, 1);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	recording.list->ResourceBarrier(1, &barrier);
	recording.list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, sizeof(expected));
	Check(recording.list->Close());
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.Submit(queue.Get());
	Drain(device, queue.Get());
	void *readData = nullptr;
	const D3D12_RANGE read{0, sizeof(expected)};
	Check(readback->Map(0, &read, &readData));
	const bool correct = memcmp(readData, expected, sizeof(expected)) == 0;
	const D3D12_RANGE noWrite{};
	readback->Unmap(0, &noWrite);
	Require(correct, "the patched shader reads the opaque and deferred CBV values in table order");
	wrapped->CreateShaderResourceView(nullptr, &nullView, {cbvBase.ptr + increment});
	Require(DX12DescriptorHeapShadowUtils::CopyReadableDescriptors(cbvSource, 2, patchedBase),
		"an opaque overwrite clears the previous deferred CBV marker");
}

void TestDescriptorCopyStress(ID3D12Device *device, UINT resourcesPerScene)
{
	constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	constexpr UINT descriptorsPerResource = 20;
	constexpr UINT batch = 8;
	const UINT copiesPerFrame = resourcesPerScene * descriptorsPerResource;
	const D3D12_DESCRIPTOR_HEAP_DESC uploadDesc{type, resourcesPerScene * 2};
	const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{
		type, copiesPerFrame, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	ComPtr<ID3D12DescriptorHeap> upload, visible;
	Check(device->CreateDescriptorHeap(&uploadDesc, IID_PPV_ARGS(&upload)));
	Check(device->CreateDescriptorHeap(&visibleDesc, IID_PPV_ARGS(&visible)));
	void *uploadPtr = upload.Get();
	void *visiblePtr = visible.Get();
	DX12ResourceTrackerHookRuntime::RecordCreatedDescriptorHeap(S_OK, device, &uploadDesc, &uploadPtr);
	DX12ResourceTrackerHookRuntime::RecordCreatedDescriptorHeap(S_OK, device, &visibleDesc, &visiblePtr);
	const auto stride = device->GetDescriptorHandleIncrementSize(type);
	const auto uploadBase = upload->GetCPUDescriptorHandleForHeapStart();
	const auto visibleBase = visible->GetCPUDescriptorHandleForHeapStart();

	constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	D3D12_HEAP_DESC backingDesc{};
	backingDesc.SizeInBytes = alignment * resourcesPerScene;
	backingDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
	backingDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	ComPtr<ID3D12Heap> backing;
	Check(device->CreateHeap(&backingDesc, IID_PPV_ARGS(&backing)));
	D3D12_RESOURCE_DESC bufferDesc{};
	bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufferDesc.Width = 256;
	bufferDesc.Height = 1;
	bufferDesc.DepthOrArraySize = 1;
	bufferDesc.MipLevels = 1;
	bufferDesc.SampleDesc.Count = 1;
	bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	std::vector<ComPtr<ID3D12Resource>> buffers(resourcesPerScene);
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = 8;
	for (UINT i = 0; i < resourcesPerScene; ++i) {
		Check(device->CreatePlacedResource(backing.Get(), i * alignment, &bufferDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffers[i])));
		for (UINT variant = 0; variant < 2; ++variant) {
			const D3D12_CPU_DESCRIPTOR_HANDLE handle{
				uploadBase.ptr + SIZE_T(variant * resourcesPerScene + i) * stride};
			srv.Buffer.FirstElement = variant;
			device->CreateShaderResourceView(buffers[i].Get(), &srv, handle);
			DX12ResourceTrackerHookRuntime::RecordCreatedShaderResourceView(
				device, buffers[i].Get(), &srv, handle);
		}
	}
	std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> destinations(copiesPerFrame);
	std::array<std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>, 2> sources;
	for (auto &handles : sources)
		handles.resize(copiesPerFrame);
	for (UINT i = 0; i < copiesPerFrame; ++i) {
		destinations[i].ptr = visibleBase.ptr + SIZE_T(i) * stride;
		const UINT resource = (i * 13) % resourcesPerScene;
		for (UINT variant = 0; variant < 2; ++variant)
			sources[variant][i].ptr = uploadBase.ptr +
				SIZE_T(resource + variant * resourcesPerScene) * stride;
	}

	const auto previousMode = DX12HuntGetMode();
	for (const bool hunting : {false, true}) {
		DX12HuntApplyConfiguration(hunting ? HUNTING_MODE_ENABLED : HUNTING_MODE_DISABLED);
		std::vector<double> milliseconds;
		for (UINT frame = 0; frame < 42; ++frame) {
			const auto start = std::chrono::steady_clock::now();
			const auto &src = sources[frame % 2];
			for (UINT i = 0; i < copiesPerFrame; i += batch) {
				device->CopyDescriptors(batch, &destinations[i], nullptr, batch, &src[i], nullptr, type);
				DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
					device, batch, &destinations[i], nullptr, batch, &src[i], nullptr, type);
			}
			if (frame >= 6) {
				milliseconds.push_back(std::chrono::duration<double, std::milli>(
					std::chrono::steady_clock::now() - start).count());
			}
		}
		DescriptorRecord last;
		Require(DX12DescriptorHeapShadowUtils::FindLatestDescriptor(destinations.back().ptr, &last) &&
			last.resource == buffers[((copiesPerFrame - 1) * 13) % resourcesPerScene].Get() &&
			last.srv.Buffer.FirstElement == 1, "stress copy preserves the final descriptor binding");
		std::sort(milliseconds.begin(), milliseconds.end());
		printf("resources=%u copies_per_frame=%u hunting=%u samples=%zu median_ms=%.3f p95_ms=%.3f\n",
			resourcesPerScene, copiesPerFrame, hunting ? 1u : 0u, milliseconds.size(),
			milliseconds[milliseconds.size() / 2], milliseconds[(milliseconds.size() * 95 + 99) / 100 - 1]);
	}
	DX12HuntApplyConfiguration(previousMode);
}

static void ProfileHardwareDescriptorCopies(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type,
	const D3D12_CPU_DESCRIPTOR_HANDLE (&dst)[8], const D3D12_CPU_DESCRIPTOR_HANDLE (&src)[8],
	const D3D12_CPU_DESCRIPTOR_HANDLE (&reversed)[8])
{
	ComPtr<ID3D12Device> wrapped = device;
	void *raw = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &raw), "wrap the profile device");
	wrapped.Attach(static_cast<ID3D12Device *>(raw));
	for (bool changing : {false, true}) {
		for (int pass = 0; pass < 6; ++pass) {
			for (int run = 0; run < 2; ++run) {
				const bool native = (pass + run) % 2 == 0;
				auto *target = native ? device : wrapped.Get();
				constexpr int calls = 50000;
				const auto start = std::chrono::steady_clock::now();
				for (int i = 0; i < calls; ++i)
					target->CopyDescriptors(8, dst, nullptr, 8,
						changing && i % 2 == 0 ? reversed : src, nullptr, type);
				const auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start);
				printf("hardware descriptor %s %s ns/call %.1f\n", native ? "native" : "wrapper",
					changing ? "changed" : "unchanged", ns.count() / calls);
			}
		}
	}
}

void TestDescriptors(ID3D12Device *device, bool benchmark, bool hardwareProfile)
{
	constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	desc.NumDescriptors = 256;
	desc.Type = type;
	ComPtr<ID3D12DescriptorHeap> source, dest;
	Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&source)));
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&dest)));
	for (auto *heap : {source.Get(), dest.Get()}) {
		void *ptr = heap;
		const auto heapDesc = heap->GetDesc();
		DX12ResourceTrackerHookRuntime::RecordCreatedDescriptorHeap(S_OK, device, &heapDesc, &ptr);
	}
	const UINT stride = device->GetDescriptorHandleIncrementSize(type);
	D3D12_CPU_DESCRIPTOR_HANDLE src[8], dst[8];
	for (UINT i = 0; i < 8; ++i) {
		src[i].ptr = source->GetCPUDescriptorHandleForHeapStart().ptr + i * 13 * stride;
		dst[i].ptr = dest->GetCPUDescriptorHandleForHeapStart().ptr + (7 - i) * stride;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
		srv.Format = DXGI_FORMAT_R32_UINT;
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.NumElements = i + 1;
		device->CreateShaderResourceView(nullptr, &srv, src[i]);
		DX12ResourceTrackerHookRuntime::RecordCreatedShaderResourceView(device, nullptr, &srv, src[i]);
	}
	D3D12_CPU_DESCRIPTOR_HANDLE reversed[8];
	std::reverse_copy(src, src + 8, reversed);
	if (hardwareProfile) {
		ProfileHardwareDescriptorCopies(device, type, dst, src, reversed);
	} else {
		for (bool changing : {false, true}) {
			const int calls = benchmark ? 50000 : 2;
			for (int pass = 0; pass < (benchmark ? 5 : 1); ++pass) {
				const auto begin = std::chrono::steady_clock::now();
				for (int i = 0; i < calls; ++i) {
					const auto *sources = changing && !(i % 2) ? reversed : src;
					DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
						device, 8, dst, nullptr, 8, sources, nullptr, type);
				}
				if (benchmark) {
					auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin);
					printf("descriptor %s ns/call %.1f\n", changing ? "changed" : "unchanged", ns.count() / calls);
				}
			}
		}
	}
	for (UINT i = 0; i < 8; ++i) {
		DescriptorRecord record;
		Require(DX12DescriptorHeapShadowUtils::FindLatestDescriptor(dst[i].ptr, &record) &&
			record.srv.Buffer.NumElements == i + 1, "scattered descriptor value");
	}

	if (!benchmark) {
		DX12DescriptorHeapShadowUtils::ResolvedHeapSlot resolved;
		Require(DX12DescriptorHeapShadowUtils::ResolveHeapSlotFast(dst[0].ptr, type, &resolved),
			"resolve descriptor slot for version reuse");
		const auto &versions = *resolved.heap->stateLocks;
		DescriptorHeapRecord::StateLocks::SlotIdentity first, reused, changed;
		Require(versions.ObserveSlotIdentity(resolved.slot, &first) && first.valueId != 0,
			"read published descriptor identity");
		const UINT64 heapVersion = versions.ReadVersion();
		DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
			device, 8, dst, nullptr, 8, src, nullptr, type);
		Require(versions.ObserveSlotIdentity(resolved.slot, &reused) &&
			reused.version == first.version && reused.valueId == first.valueId &&
			versions.ReadVersion() == heapVersion, "identical descriptors reuse their slot and heap versions");
		DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
			device, 8, dst, nullptr, 8, reversed, nullptr, type);
		Require(versions.ObserveSlotIdentity(resolved.slot, &changed) &&
			changed.version > reused.version && changed.valueId != reused.valueId &&
			versions.ReadVersion() > heapVersion, "changed descriptors advance their slot and heap versions");
		DX12DescriptorHeapShadowUtils::EraseDescriptor(dst[0].ptr);
		Require(versions.ObserveSlotIdentity(resolved.slot, &reused) &&
			reused.valueId == 0 && reused.version > changed.version, "erasing a descriptor invalidates its identity");
		DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
			device, 8, dst, nullptr, 8, src, nullptr, type);
		Require(versions.ObserveSlotIdentity(resolved.slot, &first) && first.valueId != 0 &&
			first.version > reused.version, "a copy repopulates an invalidated slot");

		const auto mode = DX12HuntGetMode();
		DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED);
		AcquireSRWLockShared(&gDescriptorLock);
		const auto heap = gDescriptorHeapByPtr.find(dest.Get());
		const bool keptSparse = heap != gDescriptorHeapByPtr.end() &&
			!gDescriptorHeaps[heap->second]->IsMaterialized();
		ReleaseSRWLockShared(&gDescriptorLock);

		DX12ResourceTrackerHookRuntime::RecordCopiedDescriptors(
			device, 8, dst, nullptr, 8, reversed, nullptr, type);
		DescriptorRecord record;
		const bool copiedInHunting = DX12DescriptorHeapShadowUtils::FindLatestDescriptor(dst[0].ptr, &record) &&
			record.srv.Buffer.NumElements == 8;
		DX12HuntApplyConfiguration(mode);
		Require(keptSparse, "Hunting outside a frame capture keeps sparse descriptor storage");
		Require(copiedInHunting, "Hunting preserves sparse descriptor reads and writes");

		const auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD, 2048);
		const UINT64 address = upload->GetGPUVirtualAddress();
		const D3D12_CONSTANT_BUFFER_VIEW_DESC views[]{
			{address, 256}, {address + 256, 512}, {address + 1024, 1024}
		};
		for (size_t i = 0; i < ARRAYSIZE(views); ++i) {
			const auto handle = src[i == 1 ? 1 : 0];
			device->CreateConstantBufferView(&views[i], handle);
			DX12ResourceTrackerHookRuntime::RecordCreatedConstantBufferView(device, &views[i], handle);
		}
		DescriptorRecord firstCbv, secondCbv;
		Require(DX12DescriptorHeapShadowUtils::FindLatestDescriptor(src[0].ptr, &firstCbv) &&
			DX12DescriptorHeapShadowUtils::FindLatestDescriptor(src[1].ptr, &secondCbv) &&
			firstCbv.kindId == DescriptorKind::CBV_ID && secondCbv.kindId == DescriptorKind::CBV_ID &&
			firstCbv.cbv.BufferLocation == views[2].BufferLocation && firstCbv.cbv.SizeInBytes == views[2].SizeInBytes &&
			secondCbv.cbv.BufferLocation == views[1].BufferLocation && secondCbv.cbv.SizeInBytes == views[1].SizeInBytes,
			"rewriting one CBV preserves values in other destination slots");
	}
}
#include "sparse_draw_scene.inc"
#include "direct_srv_slot_lifetime.inc"
}

static int FinishGpuAudit(ID3D12Device *device, bool debug)
{
	if (!gSkippedAuditCases.empty())
		fprintf(stderr, "DX12 audit skipped %zu case(s)\n", gSkippedAuditCases.size());
	if (debug) {
		ComPtr<ID3D12InfoQueue> info;
		Check(device->QueryInterface(IID_PPV_ARGS(&info)));
		for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
			SIZE_T size = 0;
			Check(info->GetMessage(i, nullptr, &size));
			std::vector<BYTE> storage(size);
			auto *msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			Check(info->GetMessage(i, msg, &size));
			Require(msg->Severity > D3D12_MESSAGE_SEVERITY_ERROR, msg->pDescription);
		}
		puts("D3D12 debug layer checked");
	}
	Check(device->GetDeviceRemovedReason());
	return 0;
}

struct DX12RecordingConditionTestInputs
{
	uint64_t bytes = 7684480;
	unsigned targets = 4;
	std::vector<unsigned> reads;
};

static void TestRecordingConditions()
{
	using Vm = MigotoCommandVmUtils;
	const unsigned previousVariants = DX12RecordingVariants::Mask();
	DX12RecordingVariants::Set(static_cast<unsigned>(DX12RecordingVariants::Option::PreparedVariables));
	DX12RecordingConditionTestInputs legacyInput, compiledInput;
	Vm::State legacy, compiled;
	const auto configure = [](Vm::State &vm, DX12RecordingConditionTestInputs &input) {
		vm.resourceContext = &input;
		vm.drawContext = &input;
		vm.resourceDeclared = [](const void *, const std::wstring &name, std::wstring_view, bool) {
			return _wcsicmp(name.c_str(), L"ResourceMissing") != 0;
		};
		vm.resourceProperty = [](const void *data, const std::wstring &name, std::wstring_view, migoto::ResourceProperty property) -> std::optional<float> {
			if (property != migoto::ResourceProperty::ByteSize || !_wcsicmp(name.c_str(), L"ResourceUnavailable"))
				return std::nullopt;
			if (!_wcsicmp(name.c_str(), L"ResourceMissing"))
				return 0.0f;
			return static_cast<float>(static_cast<const DX12RecordingConditionTestInputs *>(data)->bytes);
		};
		vm.pixelSrvProperty = [](void *data, unsigned slot, Vm::PixelSrvProperty property) -> uint64_t {
			auto &input = *static_cast<DX12RecordingConditionTestInputs *>(data);
			input.reads.push_back(property == Vm::PixelSrvProperty::ColorTargetCount ? 99 : slot);
			return property == Vm::PixelSrvProperty::ColorTargetCount ? input.targets : slot != 2;
		};
	};
	configure(legacy, legacyInput);
	configure(compiled, compiledInput);
	const std::wstring lines[] = {
		L"if ResourceBodyVertices->size == 7684480 && compute_dispatch_succeeded",
		L"if draw_rt_count() == 4 && ps_declares_texture(3) && ps_declares_texture(4) && ps_declares_texture(6)",
		L"elif ps_declares_texture(2)",
		L"else",
		L"endif",
		L"else if ResourceBodyVertices->size > 0 ",
		L"if !$missing",
		L"endif",
		L"else",
		L"endif",
	};
	std::vector<DX12RecordingCondition> plan;
	for (const auto &line : lines) {
		auto condition = DX12RecordingCondition::Compile(line, L"yixuan");
		Require(condition.has_value(), "compile a complete branch");
		if (line.find(L"if ") != std::wstring::npos)
			Require(condition->HasTypedExpression(),
				"recording predicates compile resource property and stage conditions");
		plan.push_back(std::move(*condition));
	}
	for (unsigned frame = 0; frame < 4; ++frame) {
		legacy.computeDispatchSucceeded = compiled.computeDispatchSucceeded = frame % 2 == 0;
		legacyInput.targets = compiledInput.targets = frame < 2 ? 4 : 1;
		for (size_t index = 0; index < plan.size(); ++index) {
			legacy.ApplyControlFlow(lines[index], L"yixuan");
			plan[index].Apply(compiled, L"yixuan");
			Require(legacy.Active() == compiled.Active() && legacy.branches.size() == compiled.branches.size(),
				"compiled predicates preserve each active branch across recordings");
			Require(legacyInput.reads == compiledInput.reads, "compiled predicates preserve resource query order");
		}
	}
	for (const auto *line : {L"if ResourceMissing->size == 0", L"if ResourceUnavailable->size == 0"}) {
		const auto condition = DX12RecordingCondition::Compile(line, L"yixuan");
		Require(condition && condition->HasTypedExpression(), "resource queries compile with pre-declaration validation");
		legacy.ApplyControlFlow(line, L"yixuan");
		condition->Apply(compiled, L"yixuan");
		Require(!legacy.Active() && !compiled.Active(), "undeclared or unavailable resource cannot match zero size");
		legacy.ApplyControlFlow(L"endif", L"yixuan");
		compiled.ApplyControlFlow(L"endif", L"yixuan");
	}
	const auto wardrobe = DX12RecordingCondition::Compile(L"if $WaRdRoBe == 2", L"yixuan");
	Require(wardrobe && wardrobe->HasTypedExpression(), "precompute a qualified user variable lookup");
	Vm::SetGlobal(L"$wardrobe", 2.0);
	Vm::SetGlobal(L"$\\yixuan\\wardrobe", 1.0);
	wardrobe->Apply(compiled, L"yixuan");
	Require(!compiled.Active(), "a scoped global shadows the unqualified global");
	compiled.ApplyControlFlow(L"endif", L"yixuan");
	Vm::SetGlobal(L"$\\yixuan\\wardrobe", 2.0);
	wardrobe->Apply(compiled, L"yixuan");
	Require(compiled.Active(), "a prepared variable reads the updated value");
	compiled.ApplyControlFlow(L"endif", L"yixuan");
	Vm::SetGlobal(L"$\\other\\wardrobe", 1.0);
	wardrobe->Apply(compiled, L"other");
	Require(!compiled.Active(), "reusing a plan in another scope still resolves that scope");
	compiled.ApplyControlFlow(L"endif", L"other");
	const std::wstring groupedLines[] = {
		L"if $wardrobe == 2 && ($variation == 0 || $variation == 2 || $variation == 4)",
		L"elif ($wardrobe != 2 && ($variation == 1 || $variation == 3)) || ($variation == 6)",
		L"if ((($variation == 1)))",
		L"endif",
		L"else",
		L"endif",
	};
	std::vector<DX12RecordingCondition> groupedPlan;
	for (const auto &line : groupedLines) {
		auto condition = DX12RecordingCondition::Compile(line, L"yixuan");
		Require(condition && (line.find(L'(') == std::wstring::npos || condition->HasTypedExpression()),
			"ordinary parenthesized conditions compile into recording operands");
		groupedPlan.push_back(std::move(*condition));
	}
	const double variations[] = {0, 1, 2, 2.5, 3, 4, 5, 6, std::numeric_limits<double>::quiet_NaN()};
	for (const unsigned mask : {0u, static_cast<unsigned>(DX12RecordingVariants::Option::InterpretGroupedConditions)}) {
		DX12RecordingVariants::Set(mask);
		for (const double wardrobeValue : {1.0, 2.0}) {
			Vm::SetGlobal(L"$\\yixuan\\wardrobe", wardrobeValue);
			for (const double value : variations) {
				Vm::SetGlobal(L"$\\yixuan\\variation", value);
				for (size_t index = 0; index < groupedPlan.size(); ++index) {
					legacy.ApplyControlFlow(groupedLines[index], L"yixuan");
					groupedPlan[index].Apply(compiled, L"yixuan");
					Require(legacy.Active() == compiled.Active() && legacy.branches.size() == compiled.branches.size(),
						"grouped comparisons match the shared VM across if, elif and nested branches");
				}
			}
		}
	}
	const auto effectful = DX12RecordingCondition::Compile(L"if (missingresource->size > 0) || $wardrobe == 2");
	Require(effectful && !effectful->HasTypedExpression(), "invalid non-Resource prefix keeps the shared VM");
	const auto pbCoreCond1 = DX12RecordingCondition::Compile(L"if ps == 2 || ps == 4 || ps-t4->format == 53", L"PB");
	const auto pbCoreCond2 = DX12RecordingCondition::Compile(L"if $rfx_draw_mode < 0 && $rfx_draw_mode == -1", L"PB");
	const auto pbCoreCond3 = DX12RecordingCondition::Compile(L"if o0->width > 0 && o0->height > 0 && (o0->format == 10 || o0->format == 26)", L"PB");
	Require(pbCoreCond1 && pbCoreCond1->HasTypedExpression() &&
		pbCoreCond2 && pbCoreCond2->HasTypedExpression() &&
		pbCoreCond3 && pbCoreCond3->HasTypedExpression(),
		"pb_core stage, signed literal, bound SRV and output target conditions compile to typed predicates");
	const auto fallback = DX12RecordingCondition::Compile(L"if (4 + 2) % 2 == 0");
	Require(fallback && !fallback->HasTypedExpression(), "general syntax keeps shared VM semantics");
	fallback->Apply(compiled, {});
	Require(compiled.Active(), "general expression remains executable");
	compiled.ApplyControlFlow(L"endif", {});
	DX12RecordingVariants::Set(previousVariants);
	puts("PASS compiled recording conditions");
}

static void TestPerRtBlendAndDynamicBlendFactor()
{
	// 1. Per-RT blend[0] promotes IndependentBlendEnable and leaves RT1 untouched.
	Bunny::CommandListConfig cfg;
	cfg.section = L"CustomShaderTTLBlend";
	Bunny::CommandListAction a1;
	a1.kind = Bunny::CommandListActionKind::SetRenderState;
	a1.key = L"scope";
	a1.value = L"caller";
	Bunny::CommandListAction a2;
	a2.kind = Bunny::CommandListActionKind::SetRenderState;
	a2.key = L"blend[0]";
	a2.value = L"ADD BLEND_FACTOR INV_BLEND_FACTOR";
	Bunny::CommandListAction a3;
	a3.kind = Bunny::CommandListActionKind::SetRenderState;
	a3.key = L"depth_write_mask";
	a3.value = L"zero";
	Bunny::CommandListAction a4;
	a4.kind = Bunny::CommandListActionKind::SetRenderState;
	a4.key = L"blend_factor[0]";
	a4.value = L"$ttl_alpha";
	cfg.actions = {a1, a2, a3, a4};

	Bunny::DX12CustomShaderElementSpec spec;
	Bunny::IniNumericParseContext ctx{};
	Require(Bunny::DX12CustomShaderElementParser::BuildSpec(cfg, &spec, ctx),
		"blend[0] + dynamic blend_factor[0] spec should parse cleanly");
	Require(spec.callerGraphics && (spec.rtBlendOverrideMask & 1u) != 0u && spec.rtBlendSlots[0].hasBlend,
		"rtBlendSlots[0] should be populated");
	Require(spec.blendFactorMask == 0u,
		"dynamic blend_factor[0] expression must not bake a static blendFactorMask");

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.NumRenderTargets = 3;
	desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.RTVFormats[2] = DXGI_FORMAT_R32_UINT;
	desc.BlendState.IndependentBlendEnable = FALSE;
	desc.BlendState.RenderTarget[0].BlendEnable = FALSE;
	desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.DepthStencilState.DepthEnable = TRUE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

	Require(Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(spec, desc),
		"MergeCallerDrawState should accept blend[0] + dynamic blend_factor");
	Require(desc.BlendState.IndependentBlendEnable == TRUE,
		"blend[0] must promote IndependentBlendEnable");
	Require(desc.BlendState.RenderTarget[0].BlendEnable == TRUE &&
		desc.BlendState.RenderTarget[0].SrcBlend == D3D12_BLEND_BLEND_FACTOR &&
		desc.BlendState.RenderTarget[0].DestBlend == D3D12_BLEND_INV_BLEND_FACTOR,
		"RT0 should use BLEND_FACTOR / INV_BLEND_FACTOR");
	Require(desc.BlendState.RenderTarget[1].BlendEnable == FALSE &&
		desc.BlendState.RenderTarget[2].BlendEnable == FALSE,
		"RT1 and RT2 must remain unblended");
	Require(desc.DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO,
		"depth_write_mask=zero must disable depth writes");

	// 2. All-RT blend on mixed float + integer MRT must guard integer RT2.
	Bunny::CommandListConfig allRtCfg;
	allRtCfg.section = L"CustomShaderAllRtBlend";
	Bunny::CommandListAction b2;
	b2.kind = Bunny::CommandListActionKind::SetRenderState;
	b2.key = L"blend";
	b2.value = L"ADD SRC_ALPHA INV_SRC_ALPHA";
	allRtCfg.actions = {a1, b2};
	Bunny::DX12CustomShaderElementSpec allRtSpec;
	Require(Bunny::DX12CustomShaderElementParser::BuildSpec(allRtCfg, &allRtSpec, ctx),
		"all-RT blend spec should parse");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC mrtDesc{};
	mrtDesc.NumRenderTargets = 3;
	mrtDesc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	mrtDesc.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
	mrtDesc.RTVFormats[2] = DXGI_FORMAT_R32_UINT;
	mrtDesc.BlendState.IndependentBlendEnable = FALSE;
	Require(Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(allRtSpec, mrtDesc),
		"MergeCallerDrawState should succeed on mixed float + integer MRT");
	Require(mrtDesc.BlendState.IndependentBlendEnable == TRUE &&
		mrtDesc.BlendState.RenderTarget[0].BlendEnable == TRUE &&
		mrtDesc.BlendState.RenderTarget[1].BlendEnable == TRUE &&
		mrtDesc.BlendState.RenderTarget[2].BlendEnable == FALSE,
		"integer RT2 must stay BlendEnable=FALSE to prevent CreateGraphicsPipelineState failure");

	// 3. defer = end_render_pass is accepted by MergeCallerDrawState, and blend[1] stays disabled on 1-RT passes.
	Bunny::CommandListConfig deferCfg;
	deferCfg.section = L"CustomShaderTTLDefer";
	Bunny::CommandListAction cDefer;
	cDefer.kind = Bunny::CommandListActionKind::SetRenderState;
	cDefer.key = L"defer";
	cDefer.value = L"end_render_pass";
	Bunny::CommandListAction cBlend1;
	cBlend1.kind = Bunny::CommandListActionKind::SetRenderState;
	cBlend1.key = L"blend[1]";
	cBlend1.value = L"ADD BLEND_FACTOR INV_BLEND_FACTOR";
	deferCfg.actions = {a1, a2, cBlend1, a3, a4, cDefer};
	Bunny::DX12CustomShaderElementSpec deferSpec;
	Require(Bunny::DX12CustomShaderElementParser::BuildSpec(deferCfg, &deferSpec, ctx),
		"defer=end_render_pass + blend[0/1] spec should parse");
	Require(deferSpec.deferToRenderPassEnd, "deferSpec.deferToRenderPassEnd must be true");
	D3D12_GRAPHICS_PIPELINE_STATE_DESC singleRtDesc{};
	singleRtDesc.NumRenderTargets = 1;
	singleRtDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	singleRtDesc.BlendState.IndependentBlendEnable = FALSE;
	Require(Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(deferSpec, singleRtDesc),
		"MergeCallerDrawState must accept defer=end_render_pass without rejecting caller state");
	Require(singleRtDesc.BlendState.RenderTarget[0].BlendEnable == TRUE &&
		singleRtDesc.BlendState.RenderTarget[1].BlendEnable == FALSE,
		"unbound RT1 (DXGI_FORMAT_UNKNOWN) must force BlendEnable=FALSE on 1-RT passes");

	// 4. Depth-only pass (NumRenderTargets == 0) must disable BlendEnable on all slots.
	D3D12_GRAPHICS_PIPELINE_STATE_DESC depthOnlyDesc{};
	depthOnlyDesc.NumRenderTargets = 0;
	depthOnlyDesc.BlendState.IndependentBlendEnable = FALSE;
	Require(Bunny::DX12CustomShaderPipelineAssembler::MergeCallerDrawState(deferSpec, depthOnlyDesc),
		"MergeCallerDrawState must accept depth-only pass");
	Require(depthOnlyDesc.BlendState.RenderTarget[0].BlendEnable == FALSE &&
		depthOnlyDesc.BlendState.RenderTarget[1].BlendEnable == FALSE,
		"depth-only pass (NumRenderTargets=0) must force BlendEnable=FALSE");
	puts("PASS per-RT blend[N] and integer MRT guard");
}

static void TestLightOutputViewLifetime(ID3D12Device *device)
{
	const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
	ComPtr<ID3D12DescriptorHeap> heap;
	Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
	const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	const auto base = heap->GetCPUDescriptorHandleForHeapStart();
	auto handleAt = [&](UINT idx) { return D3D12_CPU_DESCRIPTOR_HANDLE{ base.ptr + SIZE_T(idx) * stride }; };

	D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd{};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = 16;
	rd.Height = 16;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	ComPtr<ID3D12Resource> texA, texB;
	Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texA)));
	rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texB)));

	DX12RecordLightOutputView(texA.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, false, handleAt(0));
	DX12RecordLightOutputView(texB.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, false, handleAt(1));
	// Overlapping copy [0..1] -> [1..2] must not clobber slot 1 before copying it to slot 2.
	DX12CopyLightOutputViewsSimple(device, 2, handleAt(1), handleAt(0), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	DX12DescriptorSummary s1{}, s2{};
	Require(DX12LookupLightOutputView(handleAt(1).ptr, &s1) && s1.resource == texA.Get() &&
		s1.viewFormat == static_cast<UINT>(DXGI_FORMAT_R8G8B8A8_UNORM),
		"overlapping simple copy writes slot 0 -> slot 1");
	Require(DX12LookupLightOutputView(handleAt(2).ptr, &s2) && s2.resource == texB.Get() &&
		s2.viewFormat == static_cast<UINT>(DXGI_FORMAT_R16G16B16A16_FLOAT),
		"overlapping simple copy preserves original slot 1 -> slot 2");

	// Releasing texA must evict all light output view entries referencing it via the destruction sentinel.
	texA.Reset();
	DX12DescriptorSummary afterRelease{};
	Require(!DX12LookupLightOutputView(handleAt(0).ptr, &afterRelease) &&
		!DX12LookupLightOutputView(handleAt(1).ptr, &afterRelease),
		"destroying resource automatically evicts its light output view entries");
	Require(DX12LookupLightOutputView(handleAt(2).ptr, &afterRelease) && afterRelease.resource == texB.Get(),
		"evicting texA preserves unrelated live texB entry");
	DX12ForgetLightOutputViewsRange(base.ptr, base.ptr + SIZE_T(4) * stride);
	Require(!DX12LookupLightOutputView(handleAt(2).ptr, &afterRelease),
		"forgetting descriptor heap range clears remaining entries");
	puts("PASS light output view overlapping copy and lifetime eviction");
}

static void TestVramEvictionAndDdsGuards()
{
	{
		Bunny::ResourceConfig ddsCfg;
		ddsCfg.filename = L"CharacterDiffuse.dds";
		Require(!ResourceConfigLooksLikeBuffer(ddsCfg),
			"typeless .dds resource must not be classified as a buffer");
		Bunny::ResourceConfig pngCfg;
		pngCfg.filename = L"MenuIcon.PNG";
		Require(!ResourceConfigLooksLikeBuffer(pngCfg),
			"typeless .png resource must not be classified as a buffer");
		Bunny::ResourceConfig bufCfg;
		bufCfg.filename = L"Position.buf";
		Require(ResourceConfigLooksLikeBuffer(bufCfg),
			"typeless .buf resource remains classified as a buffer");
		Bunny::ResourceConfig explicitBufCfg;
		explicitBufCfg.type = L"StructuredBuffer";
		explicitBufCfg.filename = L"WeirdName.dds";
		Require(ResourceConfigLooksLikeBuffer(explicitBufCfg),
			"explicit StructuredBuffer type overrides image filename heuristic");
	}
	{
		DX12DdsTextureInfo info{};
		info.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		info.width = 8192;
		info.height = 8192;
		info.arraySize = 1;
		info.mipLevels = 4;
		info.format = DXGI_FORMAT_BC7_UNORM;
		info.subresources = {
			{32768, 2048, 0, 1},
			{16384, 1024, 67108864, 1},
			{8192, 512, 83886080, 1},
			{4096, 256, 88080384, 1},
		};
		Require(DX12DdsTextureLoadUtils::TrySkipOversizedDdsTopMips(info, L"ResourceTest8K"),
			"8K mipmapped BC7 2D DDS skips top mip");
		Require(info.width == 4096 && info.height == 4096 && info.mipLevels == 3 && info.subresources.size() == 3,
			"8K mip-0 skip lands on 4K with remaining mip chain intact");
		Require(info.subresources.front().dataOffset == 67108864,
			"8K mip-0 skip advances first subresource offset to original mip-1");
		Require(!DX12DdsTextureLoadUtils::TrySkipOversizedDdsTopMips(info, L"ResourceTest4K"),
			"4K DDS is not downgraded");

		DX12DdsTextureInfo singleMip{};
		singleMip.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		singleMip.width = 8192;
		singleMip.height = 8192;
		singleMip.arraySize = 1;
		singleMip.mipLevels = 1;
		singleMip.format = DXGI_FORMAT_BC7_UNORM;
		singleMip.subresources = {{32768, 2048, 0, 1}};
		Require(!DX12DdsTextureLoadUtils::TrySkipOversizedDdsTopMips(singleMip, L"ResourceTest8KSingleMip"),
			"single-mip 8K DDS is preserved when no lower mip exists");
	}
	{
		DX12LoadedResource rec;
		rec.TouchLastUsedPresent(1234ull);
		Require(rec.ReadLastUsedPresent() == 1234ull, "DX12LoadedResource::TouchLastUsedPresent stores frame");
		DX12TextureView tv;
		tv.TouchLastUsedPresent(5678ull);
		Require(tv.ReadLastUsedPresent() == 5678ull, "DX12TextureView::TouchLastUsedPresent stores frame");
	}
	puts("PASS DX12 VRAM eviction and DDS guard checks");
}

static void TestVramEvictionLifecycle(ID3D12Device *device)
{
	const auto iniPath = std::filesystem::current_path() /
		(L"vram-evict-lifecycle-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
	auto ddsPath = iniPath;
	ddsPath.replace_extension(L".dds");
	WriteSinglePixelDds(ddsPath, 0xff445566u);
	{
		std::ofstream ini(iniPath);
		ini << "[ResourceEvictTex]\nfilename=" << ddsPath.filename().string() << "\n"
			<< "[ResourceEvictAlias]\n";
	}
	Require(DX12ModRuntimeReload(DX12ModLoadReason::UserReload, iniPath.c_str()),
		"load VRAM eviction lifecycle INI");
	std::filesystem::remove(iniPath);

	const UINT64 reloadGen = DX12ModGetReloadGenerationFast();
	std::shared_ptr<const DX12TextureView> pinnedView;
	auto *tex = DX12DdsTextureLoadUtils::EnsureResidentTexture(
		device, L"ResourceEvictTex", true, &pinnedView);
	Require(tex && pinnedView && pinnedView->resource && !tex->resource && tex->evictableFileTexture,
		"typeless .dds loads as evictable file texture without duplicate buffer allocation");

	Require(DX12DrawTextureCaptureUtils::Save(L"ResourceEvictAlias", pinnedView, reloadGen, 0),
		"save <captured> alias referencing file texture view");

	auto advancePresents = [](int count) {
		for (int i = 0; i < count; ++i)
			DX12RuntimeState::IncrementPresentCount(0);
	};

	// While externally pinned, idle sweep must not evict ResourceEvictTex or cause duplicate reload.
	advancePresents(960);
	RetireExpiredLoadedResources();
	{
		AcquireSRWLockShared(&gModLock);
		const bool stillResident = gLoadedResources.contains(L"ResourceEvictTex");
		ReleaseSRWLockShared(&gModLock);
		Require(stillResident, "externally pinned file texture is not evicted");
	}

	// Drop external pin, then read through <captured> alias so shared primaryTextureView stays fresh.
	pinnedView.reset();
	{
		std::shared_ptr<const DX12TextureView> aliasView;
		Require(DX12DrawTextureCaptureUtils::ReadNamedView(
				device, nullptr, nullptr, L"ResourceEvictAlias", aliasView) == DX12NamedTextureResult::Resolved &&
			aliasView != nullptr,
			"read active <captured> alias");
	}
	advancePresents(120);
	RetireExpiredLoadedResources();
	{
		AcquireSRWLockShared(&gModLock);
		const bool texAlive = gLoadedResources.contains(L"ResourceEvictTex");
		const bool aliasAlive = gLoadedResources.contains(L"ResourceEvictAlias");
		ReleaseSRWLockShared(&gModLock);
		Require(texAlive && aliasAlive, "active <captured> alias keeps underlying file texture alive");
	}

	// Under ample VRAM headroom (< 70% budget), a 5-minute dungeon idle window
	// must keep squad textures resident, then evict cleanly past the 20-minute limit.
	extern void DX12AdvanceVramEvictTestClockMs(UINT64 deltaMs);
	advancePresents(360);
	DX12AdvanceVramEvictTestClockMs(301000ull);
	RetireExpiredLoadedResources();
	{
		AcquireSRWLockShared(&gModLock);
		const bool texStillResident = gLoadedResources.contains(L"ResourceEvictTex");
		const bool aliasStillResident = gLoadedResources.contains(L"ResourceEvictAlias");
		ReleaseSRWLockShared(&gModLock);
		Require(texStillResident && aliasStillResident,
			"ample VRAM headroom keeps squad file texture resident across 5-minute combat window");
	}
	advancePresents(120);
	DX12AdvanceVramEvictTestClockMs(900000ull);
	RetireExpiredLoadedResources();
	{
		AcquireSRWLockShared(&gModLock);
		const bool texEvicted = !gLoadedResources.contains(L"ResourceEvictTex");
		const bool aliasEvicted = !gLoadedResources.contains(L"ResourceEvictAlias");
		ReleaseSRWLockShared(&gModLock);
		Require(texEvicted && aliasEvicted, "unpinned idle file texture and stale <captured> alias evict cleanly");
	}

	// Drain retirement delay and confirm on-demand reload still succeeds.
	advancePresents(RetiredLoadedResourcePresentDelay + 2);
	RetireExpiredLoadedResources();
	std::shared_ptr<const DX12TextureView> reloadedView;
	auto *reloaded = DX12DdsTextureLoadUtils::EnsureResidentTexture(
		device, L"ResourceEvictTex", true, &reloadedView);
	Require(reloaded && reloadedView && reloadedView->resource,
		"evicted file texture reloads cleanly on next demand");
	reloadedView.reset();
	std::filesystem::remove(ddsPath);
	puts("PASS DX12 VRAM eviction lifecycle");
}

static void TestPreSkinVb0IdentityGuard()
{
	// 1. Explicit match_preskin_output tag guard prevents equal-index-count world
	//    or other-character meshes (vb0PreSkinProducerTag == 0 or different tag)
	//    from matching a character's draw override.
	DX12ModResetPreSkinNamespaceActivity();
	const uint64_t bodyTag = DX12HashPreSkinResourceTag(L"mods\\charA\\resourcebody_skinnedout");
	const uint64_t otherTag = DX12HashPreSkinResourceTag(L"mods\\charB\\resourcebody_skinnedout");
	Require(bodyTag != 0 && otherTag != 0 && bodyTag != otherTag,
		"distinct PreSkin output resources produce distinct non-zero producer tags");

	Bunny::TextureOverrideConfig bodyDrawCfg;
	bodyDrawCfg.hasMatchPreSkinOutput = true;
	bodyDrawCfg.matchPreSkinOutputTag = bodyTag;
	Require(!DX12ModTextureOverrideMatchesPreSkinIdentity(bodyDrawCfg, 0),
		"world/unskinned mesh (tag=0) must not match PreSkin-guarded draw override");
	Require(!DX12ModTextureOverrideMatchesPreSkinIdentity(bodyDrawCfg, otherTag),
		"other character PreSkin output must not match this draw override");
	Require(DX12ModTextureOverrideMatchesPreSkinIdentity(bodyDrawCfg, bodyTag),
		"matching PreSkin vb0 producer tag satisfies draw override guard");

	// 2. Namespace activity window guards non-PreSkin sections (Face/EyeBrows/PureSkip)
	//    within a character mod namespace so off-screen mods cannot hijack world meshes.
	Bunny::TextureOverrideConfig faceCfg;
	faceCfg.matchNamespacePreSkinIndex = 7;
	Require(!DX12ModTextureOverrideMatchesPreSkinIdentity(faceCfg, 0),
		"inactive character namespace must not match before its PreSkin runs");
	DX12ModMarkNamespacePreSkinActive(7, DX12RuntimeState::GetPresentCount());
	Require(DX12ModTextureOverrideMatchesPreSkinIdentity(faceCfg, 0),
		"recently active character namespace satisfies PreSkin activity guard");

	// 3. Auto-linkage on load: a namespaced v3 mod with cs_preskin_output_resource=
	//    ResourceCharBody_SkinnedOut automatically links its draw override referencing
	//    ResourceCharBody_IB to that producer tag and links non-PreSkin Face to namespace activity.
	const auto tempDir = std::filesystem::temp_directory_path() / L"pb_preskin_vb0_guard_test";
	std::filesystem::create_directories(tempDir);
	const auto rootIniPath = tempDir / L"d3dx.ini";
	const auto modIniPath = tempDir / L"char_mod.ini";
	{
		std::ofstream rootIni(rootIniPath);
		rootIni << "[Include]\ninclude = char_mod.ini\n";
		std::ofstream ini(modIniPath);
		ini << "namespace = TestCharGuard\n"
			<< "[TextureOverrideBodyPreSkin]\n"
			<< "hash = 11223344\n"
			<< "cs_hash = 0123456789abcdef\n"
			<< "cs_preskin_command_list = CommandListRunPreSkin\n"
			<< "cs_preskin_output_resource = ResourceCharBody_SkinnedOut\n"
			<< "[TextureOverrideBodyDraw]\n"
			<< "hash = 55667788\n"
			<< "match_first_index = 0\n"
			<< "ib = ResourceCharBody_IB\n"
			<< "[TextureOverrideFaceDraw]\n"
			<< "hash = 99aabbcc\n"
			<< "ps-t3 = ResourceCharFace\n"
			<< "[CommandListRunPreSkin]\n"
			<< "[ResourceCharBody_SkinnedOut]\n"
			<< "[ResourceCharBody_IB]\n"
			<< "[ResourceCharFace]\n";
	}
	bool warned = false;
	Require(DX12ModRuntimeLoad(rootIniPath.c_str(), nullptr, &warned), "load namespaced PreSkin guard fixture");
	std::error_code ec;
	std::filesystem::remove_all(tempDir, ec);

	const auto preSkinIt = gTextureOverrides.find(0x11223344u);
	const auto bodyDrawIt = gTextureOverrides.find(0x55667788u);
	const auto faceDrawIt = gTextureOverrides.find(0x99aabbccu);
	const Bunny::TextureOverrideConfig *bodyPreSkin =
		(preSkinIt != gTextureOverrides.end() && !preSkinIt->second.empty()) ? &preSkinIt->second.front() : nullptr;
	const Bunny::TextureOverrideConfig *bodyDraw =
		(bodyDrawIt != gTextureOverrides.end() && !bodyDrawIt->second.empty()) ? &bodyDrawIt->second.front() : nullptr;
	const Bunny::TextureOverrideConfig *faceDraw =
		(faceDrawIt != gTextureOverrides.end() && !faceDrawIt->second.empty()) ? &faceDrawIt->second.front() : nullptr;
	Require(bodyPreSkin != nullptr && bodyDraw != nullptr && faceDraw != nullptr,
		"all three fixture TextureOverride sections loaded");
	Require(bodyPreSkin->preSkinOutputProducerTag != 0 && bodyPreSkin->preSkinNamespaceIndex >= 0,
		"PreSkin producer receives non-zero producer tag and valid namespace index");
	Require(bodyDraw->hasMatchPreSkinOutput &&
		bodyDraw->matchPreSkinOutputTag == bodyPreSkin->preSkinOutputProducerTag,
		"draw override referencing ResourceCharBody_IB auto-links to ResourceCharBody_SkinnedOut producer tag");
	Require(!faceDraw->hasMatchPreSkinOutput &&
		faceDraw->matchNamespacePreSkinIndex == bodyPreSkin->preSkinNamespaceIndex,
		"non-PreSkin Face section auto-links to namespace PreSkin activity window");
	Require(!DX12ModTextureOverrideMatchesPreSkinIdentity(*bodyDraw, 0) &&
		DX12ModTextureOverrideMatchesPreSkinIdentity(*bodyDraw, bodyPreSkin->preSkinOutputProducerTag),
		"auto-linked draw override rejects unskinned world draws and accepts matching PreSkin vb0");
	Require(!DX12ModTextureOverrideMatchesPreSkinIdentity(*faceDraw, 0),
		"auto-linked Face section rejects draws while namespace PreSkin is inactive");
	DX12ModMarkNamespacePreSkinActive(bodyPreSkin->preSkinNamespaceIndex, DX12RuntimeState::GetPresentCount());
	Require(DX12ModTextureOverrideMatchesPreSkinIdentity(*faceDraw, 0),
		"auto-linked Face section accepts draws once namespace PreSkin runs");
	puts("PASS DX12 PreSkin VB0 identity and namespace activity guard");
}

static void TestPreSkinVb0ResizeTagPropagation(ID3D12Device *device)
{
	ClearPreSkinOutputResizeCache();
	DX12ModClearPreSkinOutputResizeMap();

	ComPtr<ID3D12Device> wrappedDevice = device;
	void *pointer = wrappedDevice.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &pointer),
		"wrap device for PreSkin VB0 resize tag propagation test");
	wrappedDevice.Attach(static_cast<ID3D12Device *>(pointer));

	D3D12_HEAP_PROPERTIES hp{};
	hp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC bd{};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = 4096;
	bd.Height = 1;
	bd.DepthOrArraySize = 1;
	bd.MipLevels = 1;
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> origBuf;
	Check(wrappedDevice->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&origBuf)));
	ID3D12Resource *rawOrig = DX12WrapperRuntimeUtils::UnwrapResource(origBuf.Get());
	Require(rawOrig != nullptr, "unwrap tracked PreSkin original buffer");

	ID3D12Resource *resizedUav = nullptr;
	ID3D12Resource *resizedVertex = nullptr;
	ID3D12DescriptorHeap *resizedHeap = nullptr;
	D3D12_CPU_DESCRIPTOR_HANDLE resizedCpu{};
	bool cacheHit = false;
	Require(AcquirePreSkinOutputResizeCacheEntry(
			device, nullptr, rawOrig, 8192, 40, 204, 4096,
			&resizedUav, &resizedVertex, &resizedHeap, &resizedCpu, &cacheHit, nullptr) &&
		resizedVertex != nullptr,
		"create PreSkin output resize cache entry");

	// Warm thread-local cache while producerTag is still 0 (e.g. preload path).
	DX12PreSkinOutputResizeBinding binding;
	const UINT64 origVa = rawOrig->GetGPUVirtualAddress();
	Require(DX12ModResolvePreSkinOutputResizeCacheByGpuVa(nullptr, origVa, &binding) &&
		binding.producerTag == 0,
		"initial TLS-warmed resize cache entry has producerTag 0");
	binding.Clear();

	// Native PreSkin registers a non-zero producerTag; cache TLS must invalidate and expose it.
	const uint64_t expectedTag = DX12HashPreSkinResourceTag(L"mods\\charA\\resourcebody_skinnedout");
	DX12ModRegisterPreSkinOutputResize(nullptr, rawOrig, resizedVertex, 4096, 8192, 40, expectedTag);
	Require(DX12ModResolvePreSkinOutputResizeCacheByGpuVa(nullptr, origVa, &binding) &&
		binding.producerTag == expectedTag,
		"registering producerTag bumps cache generation and updates warm TLS resolve");
	binding.Clear();

	// Generic/preload re-registration with producerTag=0 must preserve the non-zero producerTag.
	DX12ModRegisterPreSkinOutputResize(nullptr, rawOrig, resizedVertex, 4096, 8192, 40, 0);
	Require(DX12ModResolvePreSkinOutputResizeByGpuVa(nullptr, origVa, &binding) &&
		binding.producerTag == expectedTag,
		"re-registering with producerTag=0 preserves existing non-zero producerTag in map");
	binding.Clear();
	Require(DX12ModResolvePreSkinOutputResizeCacheByGpuVa(nullptr, origVa, &binding) &&
		binding.producerTag == expectedTag,
		"re-registering with producerTag=0 preserves existing non-zero producerTag in cache");
	binding.Clear();

	if (resizedUav)
		resizedUav->Release();
	if (resizedVertex)
		resizedVertex->Release();
	if (resizedHeap)
		resizedHeap->Release();
	DX12ModClearPreSkinOutputResizeMap();
	ClearPreSkinOutputResizeCache();

	// Verify active-namespace async background preload warms secondary skill
	// buffers and textures in the activated namespace without touching other mods.
	{
		const auto preloadDir = CreateAuditFixtureDirectory(L"ns-preload-", "create namespace preload fixture");
		const auto rootPath = preloadDir / L"d3dx.ini";
		const auto activeIni = preloadDir / L"active_char.ini";
		const auto idleIni = preloadDir / L"idle_char.ini";
		const auto skillIb = preloadDir / L"skill.ib";
		const auto idleIb = preloadDir / L"idle.ib";
		const auto skillDds = preloadDir / L"skill.dds";
		{
			const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
			std::ofstream ib1(skillIb, std::ios::binary);
			ib1.write(reinterpret_cast<const char *>(indices), sizeof(indices));
			std::ofstream ib2(idleIb, std::ios::binary);
			ib2.write(reinterpret_cast<const char *>(indices), sizeof(indices));
			WriteSinglePixelDds(skillDds, 0xff804020u);

			std::ofstream rootOut(rootPath);
			rootOut << "[Include]\ninclude = active_char.ini\ninclude = idle_char.ini\n";
			std::ofstream actOut(activeIni);
			actOut << "namespace = TestActiveCharNs\n"
				<< "[ResourceSkillIb]\ntype = Buffer\nformat = DXGI_FORMAT_R16_UINT\nfilename = skill.ib\n"
				<< "[ResourceSkillTex]\nfilename = skill.dds\n";
			std::ofstream idleOut(idleIni);
			idleOut << "namespace = TestIdleCharNs\n"
				<< "[ResourceIdleIb]\ntype = Buffer\nformat = DXGI_FORMAT_R16_UINT\nfilename = idle.ib\n";
		}
		Require(DX12ModRuntimeLoad(rootPath.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload),
			"load active namespace preload fixture");
		DX12ModRefreshRuntimeStateAfterReload();
		DX12SetAuditActiveNamespacePreloadEnabled(true);
		DX12ModScheduleActiveNamespacePreload(device, 0, L"TestActiveCharNs", DX12ModGetReloadGenerationFast());
		DX12WaitActiveNamespacePreloadForAudit();
		DX12SetAuditActiveNamespacePreloadEnabled(false);
		if (DX12DdsTextureLoadUtils::s_uploadPendingFenceValue)
			Require(DX12DdsTextureLoadUtils::WaitUploadFence(
				DX12DdsTextureLoadUtils::s_uploadPendingFenceValue, 10000), "wait preloaded texture upload");
		DX12UploadChannelDrainCompleted();
		{
			DX12_LOCK_ACQUIRE_SHARED(&gModLock, "Lock.modShared");
			const auto itSkillIb = gLoadedResources.find(L"Resource\\TestActiveCharNs\\SkillIb");
			const auto itSkillTex = gLoadedResources.find(L"Resource\\TestActiveCharNs\\SkillTex");
			const auto itIdleIb = gLoadedResources.find(L"Resource\\TestIdleCharNs\\IdleIb");
			const bool skillIbReady = itSkillIb != gLoadedResources.end() && itSkillIb->second.resource != nullptr;
			const bool skillTexReady = itSkillTex != gLoadedResources.end() && itSkillTex->second.drawSrvTextureResource != nullptr;
			const bool idleIbUntouched = itIdleIb == gLoadedResources.end() || itIdleIb->second.resource == nullptr;
			ReleaseSRWLockShared(&gModLock);
			Require(skillIbReady && skillTexReady && idleIbUntouched,
				"active namespace background preload warms skill IB + DDS without loading inactive mod namespaces");
		}
		DX12ShutdownActiveNamespacePreload();
		std::error_code ec;
		std::filesystem::remove_all(preloadDir, ec);
	}

	puts("PASS DX12 PreSkin VB0 resize tag propagation");
}

struct PerfBatchGateResetGuard
{
	~PerfBatchGateResetGuard()
	{
		Bunny::IniDocument resetIni;
		DX12StageGates::Configure(resetIni, false, false);
	}
};

void TestPerfBatch20261219(ID3D12Device *device)
{
	auto readGlobal = [](const wchar_t *name) -> double {
		if (const auto *ft = MigotoCommandVmUtils::GetThreadFastTable()) {
			const auto it = ft->indexByName.find(name);
			if (it != ft->indexByName.end())
				return ft->values[it->second].load(std::memory_order_relaxed);
		}
		MigotoCommandVmUtils::State vm;
		return vm.Evaluate(name);
	};
	auto makeTex2D = [](ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
		D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = w;
		desc.Height = h;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = fmt;
		desc.SampleDesc = {1, 0};
		desc.Flags = flags;
		ComPtr<ID3D12Resource> res;
		Check(dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&res)));
		return res;
	};
	// 1. Step 1-A & 1-B: namespaced DX12PreparedVariableAssign + [Present] execution.
	{
		Bunny::IniDocument ini;
		Require(ini.Parse(
			L"namespace = PB\n"
			L"[Constants]\n"
			L"global $rfx_count = 0\n"
			L"global $rfx_tmp = 7\n"
			L"global $flag = 1\n"
			L"global $out_a = 0\n"
			L"global $out_b = 99\n"
			L"[CommandListTest]\n"
			L"$\\pb\\rfx_count = $\\pb\\rfx_tmp\n"
			L"$\\pb\\rfx_count = 11\n"),
			"parse namespaced prepared variable test INI");
		Bunny::CommandListMap flat;
		Require(Bunny::DX12ConstantsVmUtils::Initialize(ini, {}, nullptr, {}, MigotoCommandVmUtils::AllowShortcuts,
			MigotoCommandVmUtils::UnknownSettingsPolicy::Observe, {},
			[&](MigotoCommandVmUtils::GlobalVariables &globals) {
				Bunny::MigotoCommandListParser::ParseSections(ini, &flat, {}, nullptr, &globals);
			}).status == MigotoCommandVmUtils::SettingsPublishStatus::Applied,
			"init constants for namespaced prepared writes");
		const auto foundList = std::find_if(flat.begin(), flat.end(), [](const auto &kv) {
			return kv.first.find(L"test") != std::wstring::npos || kv.first.find(L"Test") != std::wstring::npos;
		});
		Require(foundList != flat.end(), "parsed namespaced CommandListTest section");
		const auto plan = BuildDx12InterpretedTextureActionsPlan(foundList->second.actions, false);
		Require(plan.assignments.size() == 2 && plan.assignments[0].has_value() && plan.assignments[1].has_value(),
			"namespaced LHS variables compile into DX12PreparedVariableAssign");

		const auto presentIni = std::filesystem::current_path() /
			(L"perf-batch-present-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
		{
			std::ofstream f(presentIni);
			f << "namespace = PB\n"
				"[Constants]\n"
				"global $rfx_count = 0\n"
				"global $rfx_tmp = 7\n"
				"global $flag = 1\n"
				"global $out_a = 0\n"
				"global $out_b = 99\n"
				"[Present]\n"
				"$\\pb\\rfx_count = $\\pb\\rfx_tmp\n"
				"if $flag == 1\n"
				"$\\pb\\out_a = 42\n"
				"else\n"
				"$\\pb\\out_b = 55\n"
				"endif\n";
		}
		Require(DX12ModRuntimeLoad(presentIni.c_str()), "load [Present] prepared write INI");
		std::filesystem::remove(presentIni);
		DX12ModRefreshRuntimeStateAfterReload();
		DX12PresentCall call{};
		DX12ModRunPresentPhase(nullptr, call, false);
		Require(readGlobal(L"$\\pb\\rfx_count") == 7.0 &&
			readGlobal(L"$\\pb\\out_a") == 42.0 &&
			readGlobal(L"$\\pb\\out_b") == 99.0,
			"[Present] runs prepared namespaced assignments respecting branch guards");
	}

	// 2. Step 2B (part 2): DirectDrawPatchListPool reuse + COW skip on identical patch.
	{
		auto list = DX12AcquireDirectDrawPatchList();
		Require(list && list.use_count() == 1, "pooled patch list starts with unique ownership");
		DX12ModIaReplacement::DrawSrvTablePatch patch{};
		patch.binding.rootParameterIndex = 0;
		patch.binding.rangeIndex = 0;
		patch.binding.descriptorOffset = 0;
		patch.binding.shaderRegister = 3;
		patch.binding.registerSpace = 0;
		patch.binding.tableGpuStart.ptr = 0x1000;
		patch.binding.tableCpuStart = 0x2000;
		patch.binding.descriptorIncrement = 32;
		patch.binding.shaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		patch.replacementCpu.ptr = 0x3000;
		patch.source = "ps-t3";
		DX12AuditStoreDirectDrawPatch(list, patch);
		auto sharedRef = list;
		Require(list.use_count() == 2, "shared reference bumps use_count to 2");
		const auto *beforePtr = list.get();
		DX12AuditStoreDirectDrawPatch(list, patch);
		Require(list.get() == beforePtr, "identical patch write on shared list skips COW");
		DX12ModIaReplacement::DrawSrvTablePatch diffPatch = patch;
		diffPatch.replacementCpu.ptr = 0x4000;
		DX12AuditStoreDirectDrawPatch(list, diffPatch);
		Require(list.get() != beforePtr && sharedRef->front().replacementCpu.ptr == 0x3000 &&
			list->front().replacementCpu.ptr == 0x4000,
			"modified patch write still performs COW cleanly");
		sharedRef.reset();
		list.reset();
		auto recycled = DX12AcquireDirectDrawPatchList();
		Require(recycled && recycled.use_count() == 1 && recycled->empty(),
			"recycled patch list returns empty with unique ownership");
	}

	// 3. Step 2A: IndependentDraw cross-pass cache with draw-local alias, local var, ps filter, side-effect replay, rebind & invalidation.
	{
		ComPtr<ID3D12Device> wrappedDevice = device;
		void *ptr = wrappedDevice.Detach();
		Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap device for perf batch");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.DescriptorTable = {1, &range};
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &rootParam};
		ComPtr<ID3DBlob> sigBlob, vs, ps;
		Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, nullptr));
		ComPtr<ID3D12RootSignature> root;
		Check(wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&root)));
		constexpr char vsSrc[] = "float4 main(uint id:SV_VertexID):SV_Position{uint c=id%3;return float4(c==1?3:-1,c==2?3:-1,0.5,1);}";
		constexpr char psSrc[] = "Texture2D<float4> tex:register(t0); float4 main():SV_Target{return tex.Load(int3(0,0,0));}";
		Check(D3DCompile(vsSrc, sizeof(vsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
		Check(D3DCompile(psSrc, sizeof(psSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));
		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &psoDesc);
		psoDesc.pRootSignature = root.Get();
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
		psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
		ComPtr<ID3D12PipelineState> pso;
		Check(wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)));

		const auto ibData = std::array<uint16_t, 6>{0, 1, 2, 0, 1, 2};
		const auto ibBuf = Buffer(wrappedDevice.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(ibData));
		void *ibMap = nullptr;
		const D3D12_RANGE noRead{};
		Check(ibBuf->Map(0, &noRead, &ibMap));
		memcpy(ibMap, ibData.data(), sizeof(ibData));
		ibBuf->Unmap(0, nullptr);
		D3D12_INDEX_BUFFER_VIEW ibView{ibBuf->GetGPUVirtualAddress(), sizeof(ibData), DXGI_FORMAT_R16_UINT};
		const uint32_t ibHash = DX12HashIaBufferContentView(ibView.BufferLocation, ibView.SizeInBytes, 0, ibView.Format, 0);

		const auto pid = std::to_wstring(GetCurrentProcessId());
		const auto texPath = std::filesystem::current_path() / (L"perf-batch-tex-" + pid + L".dds");
		const auto iniPath = std::filesystem::current_path() / (L"perf-batch-indep-" + pid + L".ini");
		WriteSinglePixelDds(texPath, 0xff22aa55u);
		{
			std::ofstream f(iniPath);
			f << "namespace = PB\n"
				"[Constants]\n"
				"global $active = 0\n"
				"global $toggle = 1\n"
				"[ResourceDiffuse]\n"
				"alias_scope = draw\n"
				"[ResourceAuditTex]\n"
				"filename = " << texPath.filename().string() << "\n"
				"[CommandListApply]\n"
				"local $censor = 0\n"
				"if ps != 2 && $censor == 0 && Resource\\PB\\Diffuse->width > 0\n"
				"ps-t0 = ref Resource\\PB\\Diffuse unless_null\n"
				"endif\n"
				"[TextureOverrideIndep]\n"
				"hash = " << std::hex << ibHash << std::dec << "\n"
				"match_indexed_draw = 1\n"
				"match_first_index = 0\n"
				"match_index_count = 6\n"
				"match_instance_count = 1\n"
				"handling = skip\n"
				"$active = 1\n"
				"if $toggle == 1\n"
				"Resource\\PB\\Diffuse = ref Resource\\PB\\AuditTex\n"
				"run = CommandList\\PB\\Apply\n"
				"drawindexed = 6, 0, 0\n"
				"endif\n";
		}
		Bunny::IniDocument defaultGates;
		DX12StageGates::Configure(defaultGates, false);
		Require(DX12ModRuntimeLoad(iniPath.c_str()), "load IndependentDraw cache test INI");
		std::filesystem::remove(iniPath);
		DX12ModRefreshRuntimeStateAfterReload();

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 4;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		ComPtr<ID3D12DescriptorHeap> heap;
		Check(wrappedDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)));
		const UINT inc = wrappedDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const auto dummyTex = makeTex2D(wrappedDevice.Get(), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		for (UINT i = 0; i < 4; ++i) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Texture2D.MipLevels = 1;
			wrappedDevice->CreateShaderResourceView(dummyTex.Get(), &srv, {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * inc});
		}

		List cmd(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		ID3D12DescriptorHeap *heaps[]{heap.Get()};
		cmd.list->SetDescriptorHeaps(1, heaps);
		cmd.list->SetGraphicsRootSignature(root.Get());
		cmd.list->SetPipelineState(pso.Get());
		cmd.list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
		cmd.list->IASetIndexBuffer(&ibView);
		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(cmd.list.Get()));
		auto *runtime = DX12CommandListRuntime::GetStatePtrFast(native);
		Require(runtime != nullptr, "runtime state present for IndependentDraw cache test");
		const auto drawCall = DX12IaDrawInvocation::ForDrawIndexedInstanced(6, 1, 0, 0, 0).Parameters();

		DX12ModIaReplacement *out1 = nullptr;
		const bool ok1 = DX12ModPrepareIndependentIndexedDraw(native, *runtime, drawCall, out1);
		if (!ok1 || !out1 || out1->draws.size() != 1 || !out1->draws[0].orderedSrvPatches ||
			out1->draws[0].orderedSrvPatches->empty()) {
			fprintf(stderr, "indep cold diag: ok=%d out=%p draws=%zu origPatches=%zu drawPatches=%zu active=%g toggle=%g texW=%g legacy=%d logical=%d table0=%llx heap=%p\n",
				ok1 ? 1 : 0, out1, out1 ? out1->draws.size() : 0,
				out1 ? out1->drawSrvPatches.size() : 0,
				(out1 && !out1->draws.empty() && out1->draws[0].orderedSrvPatches) ? out1->draws[0].orderedSrvPatches->size() : 0,
				readGlobal(L"$\\pb\\active"), readGlobal(L"$\\pb\\toggle"),
				DX12ReadNamedResourceProperty(device, native, nullptr, L"Resource\\PB\\AuditTex", L"PB", migoto::ResourceProperty::Width).value_or(-99.0f),
				DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) ? 1 : 0,
				DX12StageGates::CompleteLogical() ? 1 : 0,
				static_cast<unsigned long long>(runtime->graphicsRootTables[0].baseDescriptor.ptr),
				runtime->cbvSrvUavHeap);
		}
		Require(ok1 && out1 &&
			out1->draws.size() == 1 && out1->draws[0].orderedSrvPatches &&
			!out1->draws[0].orderedSrvPatches->empty(),
			"IndependentDraw cold run produces SRV patch replacement");
		const UINT64 firstTableGpu = (*out1->draws[0].orderedSrvPatches)[0].binding.tableGpuStart.ptr;
		Require(readGlobal(L"$\\pb\\active") == 1.0, "cold run sets $active = 1");

		// Shift root table offset and clear $active to verify both side-effect replay and handle rebinding.
		const D3D12_GPU_DESCRIPTOR_HANDLE shiftedGpu{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(2) * inc};
		cmd.list->SetGraphicsRootDescriptorTable(0, shiftedGpu);
		MigotoCommandVmUtils::SetGlobal(L"$\\pb\\active", 0.0);
		DX12ModIaReplacement *out2 = nullptr;
		Require(DX12ModPrepareIndependentIndexedDraw(native, *runtime, drawCall, out2) && out2 &&
			out2->draws.size() == 1 && out2->draws[0].orderedSrvPatches &&
			!out2->draws[0].orderedSrvPatches->empty(),
			"IndependentDraw cache hit produces replacement");
		// Zero-copy cache hit returns the stored cache entry pointer (not tlsOutput).
		Require(out2 != out1,
			"IndependentDraw cache hit returns cached entry pointer instead of re-executing VM into tlsOutput");
		DX12ModIaReplacement *out2b = nullptr;
		Require(DX12ModPrepareIndependentIndexedDraw(native, *runtime, drawCall, out2b) && out2b == out2,
			"Repeated IndependentDraw cache hit returns identical cached entry pointer");
		Require(readGlobal(L"$\\pb\\active") == 1.0,
			"IndependentDraw cache hit replays $active = 1 side effect");
		Require((*out2->draws[0].orderedSrvPatches)[0].binding.tableGpuStart.ptr == shiftedGpu.ptr &&
			firstTableGpu != shiftedGpu.ptr,
			"IndependentDraw cache hit rebinds patch handle to shifted root table");

		// Releasing transient refs must drop strong textureView pins so VRAM LRU eviction is never blocked,
		// while a subsequent hit cleanly re-locks the live weak_ptr into the same cached entry.
		DX12ModReleaseIndependentDrawTransientRefs();
		Require(!(*out2->draws[0].orderedSrvPatches)[0].textureView,
			"DX12ModReleaseIndependentDrawTransientRefs clears cached textureView pin between draws");
		DX12ModIaReplacement *out2c = nullptr;
		Require(DX12ModPrepareIndependentIndexedDraw(native, *runtime, drawCall, out2c) && out2c == out2 &&
			(*out2c->draws[0].orderedSrvPatches)[0].textureView != nullptr,
			"IndependentDraw cache hit re-locks weak textureView after transient release");

		// Different FirstVertex must not collide with the FirstVertex=0 cache entry.
		const auto shiftedVertexCall = DX12IaDrawInvocation::ForDrawIndexedInstanced(6, 1, 0, 12, 0).Parameters();
		DX12ModIaReplacement *outShiftedVertex = nullptr;
		Require(DX12ModPrepareIndependentIndexedDraw(native, *runtime, shiftedVertexCall, outShiftedVertex) &&
			outShiftedVertex && outShiftedVertex != out2,
			"IndependentDraw cache key distinguishes FirstVertex");
		DX12ModReleaseIndependentDrawTransientRefs();

		// Flipping external dependency $toggle = 0 must invalidate cache and emit no replacement draw (handling=skip still active).
		MigotoCommandVmUtils::SetGlobal(L"$\\pb\\toggle", 0.0);
		DX12ModIaReplacement *out3 = nullptr;
		const bool ok3 = DX12ModPrepareIndependentIndexedDraw(native, *runtime, drawCall, out3);
		Require(ok3 && out3 && out3->skip && out3->draws.empty(),
			"flipping $toggle invalidates IndependentDraw cache and omits drawindexed");
		Check(cmd.list->Close());
		std::filesystem::remove(texPath);
	}

	// 4. Step 2B (part 1): Interleaved color-only offscreen tail-batching + late-clear guard GPU pixel readback.
	{
		ComPtr<ID3D12Device> wrappedDevice = device;
		void *ptr = wrappedDevice.Detach();
		Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap device for tail-batch test");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		rootParam.Constants = {0, 0, 4};
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &rootParam};
		ComPtr<ID3DBlob> sigBlob, vs, ps;
		Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, nullptr));
		ComPtr<ID3D12RootSignature> root;
		Check(wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&root)));
		constexpr char vsSrc[] = "float4 main(uint id:SV_VertexID):SV_Position{uint c=id%3;return float4(c==1?3:-1,c==2?3:-1,0.5,1);}";
		constexpr char psSrc[] = "cbuffer C:register(b0){float4 col;}; float4 main():SV_Target{return col;}";
		Check(D3DCompile(vsSrc, sizeof(vsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
		Check(D3DCompile(psSrc, sizeof(psSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));

		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &psoDesc);
		psoDesc.pRootSignature = root.Get();
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		psoDesc.DepthStencilState.DepthEnable = TRUE;
		psoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		psoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
		psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
		psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
		ComPtr<ID3D12PipelineState> mainPso, glowPso;
		Check(wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&mainPso)));
		psoDesc.pRootSignature = DX12WrapperRuntimeUtils::UnwrapRootSignature(root.Get());
		Check(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&glowPso)));

		const auto mainRt = makeTex2D(wrappedDevice.Get(), 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		const auto glowRt = makeTex2D(device, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		const auto dsvTex = makeTex2D(wrappedDevice.Get(), 4, 1, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		ComPtr<ID3D12DescriptorHeap> rtvHeap, glowRtvHeap, dsvHeap;
		Check(wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)));
		Check(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&glowRtvHeap)));
		Check(wrappedDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)));
		const auto mainRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const auto glowRtv = glowRtvHeap->GetCPUDescriptorHandleForHeapStart();
		const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		wrappedDevice->CreateRenderTargetView(mainRt.Get(), nullptr, mainRtv);
		device->CreateRenderTargetView(glowRt.Get(), nullptr, glowRtv);
		wrappedDevice->CreateDepthStencilView(dsvTex.Get(), nullptr, dsv);

		auto glowOut = std::make_shared<DX12ModIaReplacement::OutputOverrideState>();
		glowOut->rtMask = 1;
		glowOut->rts[0] = glowRtv;
		glowOut->rtResources[0] = glowRt;
		glowOut->rtFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		glowOut->rtRestoreStates[0] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		glowOut->retainedHeaps.push_back(glowRtvHeap);

		auto clearGlow = std::make_shared<DX12ModIaReplacement::DrawCall::ClearRenderTargetOp>();
		clearGlow->resource = glowRt;
		clearGlow->rtv = glowRtv;
		clearGlow->heap = glowRtvHeap;
		clearGlow->restoreState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		clearGlow->color[0] = 0.0f; clearGlow->color[1] = 0.0f; clearGlow->color[2] = 0.0f; clearGlow->color[3] = 1.0f;

		DX12ModIaReplacement rep;
		{
			DX12ModIaReplacement::DrawCall c;
			c.explicitInstances = true; c.instanceCount = 1;
			c.clearRenderTarget = clearGlow;
			rep.draws.push_back(c);
		}
		for (UINT x = 0; x < 3; ++x) {
			DX12ModIaReplacement::DrawCall m;
			m.count = 3; m.start = x * 3; m.explicitInstances = true; m.instanceCount = 1;
			rep.draws.push_back(m);
			DX12ModIaReplacement::DrawCall g;
			g.count = 3; g.start = (10 + x) * 3; g.explicitInstances = true; g.instanceCount = 1;
			g.outputOverride = glowOut;
			g.callerPipeline = glowPso;
			rep.draws.push_back(g);
		}

		DX12IaReplacementExecutorCallbacks callbacks{};
		callbacks.drawInstanced = [](ID3D12GraphicsCommandList *list, UINT, UINT instances, UINT start, UINT first) {
			const bool isGlow = start >= 30;
			const UINT slot = isGlow ? (start - 30) / 3 : start / 3;
			const D3D12_VIEWPORT vp{static_cast<float>(slot), 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
			const float mainColors[3][4] = {{1,0,0,1}, {0,1,0,1}, {0,0,1,1}};
			const float glowColors[3][4] = {{1,1,0,1}, {0,1,1,1}, {1,0,1,1}};
			list->RSSetViewports(1, &vp);
			list->SetGraphicsRoot32BitConstants(0, 4, isGlow ? glowColors[slot] : mainColors[slot], 0);
			list->DrawInstanced(3, instances, 0, first);
		};

		const auto readM = Buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
		const auto readG = Buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
		const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
		const auto runAndCheck = [&](const DX12ModIaReplacement &plan, const std::array<uint32_t, 4> &expM, const std::array<uint32_t, 4> &expG, const char *label) {
			List cmd(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
			auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(cmd.list.Get()));
			const float zero[4]{0, 0, 0, 1};
			cmd.list->ClearRenderTargetView(mainRtv, zero, 0, nullptr);
			cmd.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
			cmd.list->OMSetRenderTargets(1, &mainRtv, TRUE, &dsv);
			const D3D12_RECT fullRect{0, 0, 4, 1};
			cmd.list->RSSetScissorRects(1, &fullRect);
			cmd.list->SetGraphicsRootSignature(root.Get());
			cmd.list->SetPipelineState(mainPso.Get());
			cmd.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			const auto original = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 0, 0);
			DX12IaReplacementDrawExecutor(native, callbacks).ExecuteReplacementDraws(plan, {}, &original, true);
			D3D12_RESOURCE_BARRIER barriers[2]{};
			barriers[0].Transition = {DX12WrapperRuntimeUtils::UnwrapResource(mainRt.Get()), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
			barriers[1].Transition = {glowRt.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
			native->ResourceBarrier(2, barriers);
			D3D12_TEXTURE_COPY_LOCATION srcM{}, srcG{}, dstM{}, dstG{};
			srcM.pResource = barriers[0].Transition.pResource;
			srcG.pResource = glowRt.Get();
			dstM.pResource = readM.Get();
			dstM.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dstM.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 1, 256};
			dstG = dstM;
			dstG.pResource = readG.Get();
			native->CopyTextureRegion(&dstM, 0, 0, 0, &srcM, nullptr);
			native->CopyTextureRegion(&dstG, 0, 0, 0, &srcG, nullptr);
			barriers[0].Transition = {barriers[0].Transition.pResource, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
			barriers[1].Transition = {glowRt.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
			native->ResourceBarrier(2, barriers);
			Check(cmd.list->Close());
			ID3D12CommandList *submitBatch[]{native};
			queue->ExecuteCommandLists(1, submitBatch);
			Drain(device, queue.Get());
			void *mPtr = nullptr, *gPtr = nullptr;
			const D3D12_RANGE rd{0, 16}, nw{};
			Check(readM->Map(0, &rd, &mPtr));
			Check(readG->Map(0, &rd, &gPtr));
			const bool ok = memcmp(mPtr, expM.data(), 16) == 0 && memcmp(gPtr, expG.data(), 16) == 0;
			if (!ok) {
				const auto *mp = static_cast<const uint32_t *>(mPtr);
				const auto *gp = static_cast<const uint32_t *>(gPtr);
				fprintf(stderr, "%s M=%08x %08x %08x %08x G=%08x %08x %08x %08x\n",
					label, mp[0], mp[1], mp[2], mp[3], gp[0], gp[1], gp[2], gp[3]);
			}
			readM->Unmap(0, &nw);
			readG->Unmap(0, &nw);
			Require(ok, label);
		};

		// Interleaved [Clear(G), M0, G0, M1, G1, M2, G2]
		runAndCheck(rep,
			{0xff0000ffu, 0xff00ff00u, 0xffff0000u, 0xff000000u},
			{0xff00ffffu, 0xffffff00u, 0xffff00ffu, 0xff000000u},
			"interleaved color-only offscreen tail-batching preserves M and G pixels");

		// Late-clear guard [G0, Clear(G), G1, M0] -> G must only contain G1.
		DX12ModIaReplacement lateClear;
		{
			DX12ModIaReplacement::DrawCall g0;
			g0.count = 3; g0.start = 30; g0.explicitInstances = true; g0.instanceCount = 1;
			g0.outputOverride = glowOut; g0.callerPipeline = glowPso;
			lateClear.draws.push_back(g0);
			DX12ModIaReplacement::DrawCall c;
			c.explicitInstances = true; c.instanceCount = 1;
			c.clearRenderTarget = clearGlow;
			lateClear.draws.push_back(c);
			DX12ModIaReplacement::DrawCall g1;
			g1.count = 3; g1.start = 33; g1.explicitInstances = true; g1.instanceCount = 1;
			g1.outputOverride = glowOut; g1.callerPipeline = glowPso;
			lateClear.draws.push_back(g1);
			DX12ModIaReplacement::DrawCall m0;
			m0.count = 3; m0.start = 0; m0.explicitInstances = true; m0.instanceCount = 1;
			lateClear.draws.push_back(m0);
		}
		runAndCheck(lateClear,
			{0xff0000ffu, 0xff000000u, 0xff000000u, 0xff000000u},
			{0xff000000u, 0xffffff00u, 0xff000000u, 0xff000000u},
			"late clear guard prevents reordering G0 past Clear(G)");
	}

	// 5. Mirror-free DirectDraw (descriptor_mirror = 0) with callerPipeline + blendFactorMask + outputOverride + deferred batch.
	{
		PerfBatchGateResetGuard gateGuard;
		DX12DirectDraw::reserveSlotsAtCreation.store(true, std::memory_order_relaxed);
		Bunny::IniDocument mirrorOffIni;
		Require(mirrorOffIni.Parse(L"[DX12Gates]\ndescriptor_native_palette_views = 1\ndescriptor_mirror = 0\n"),
			"parse mirror-free DirectDraw gates");
		DX12StageGates::Configure(mirrorOffIni, false, false);
		Require(!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorMirror) &&
			!DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvLegacy) &&
			DX12StageGates::Enabled(DX12StageGates::Gate::ModDrawSrvDirect),
			"mirror-free DirectDraw test configured with descriptor_mirror=0 and ModDrawSrvDirect=1");

		ComPtr<ID3D12Device> wrappedDevice = device;
		void *ptr = wrappedDevice.Detach();
		Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &ptr), "wrap device for mirror-free DirectDraw test");
		wrappedDevice.Attach(static_cast<ID3D12Device *>(ptr));

		D3D12_DESCRIPTOR_RANGE srvRange{};
		srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		srvRange.NumDescriptors = 4;
		srvRange.BaseShaderRegister = 0;
		D3D12_ROOT_PARAMETER rootParam{};
		rootParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		rootParam.DescriptorTable = {1, &srvRange};
		rootParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{1, &rootParam};
		ComPtr<ID3DBlob> sigBlob, vs, ps;
		Check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, nullptr));
		ComPtr<ID3D12RootSignature> root;
		Check(wrappedDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&root)));

		constexpr char vsSrc[] = "float4 main(uint id:SV_VertexID):SV_Position{return float4(id==1?3:-1,id==2?3:-1,0.5,1);}";
		constexpr char psSrc[] = "Texture2D<float4> tex0:register(t0); float4 main():SV_Target{return tex0.Load(int3(0,0,0));}";
		Check(D3DCompile(vsSrc, sizeof(vsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, nullptr));
		Check(D3DCompile(psSrc, sizeof(psSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, nullptr));

		D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
		Bunny::DX12CustomShaderPipelineAssembler::FillGraphicsPipelineDesc({}, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, &psoDesc);
		psoDesc.pRootSignature = root.Get();
		psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
		psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
		ComPtr<ID3D12PipelineState> gamePso;
		Check(wrappedDevice->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&gamePso)));
		ID3D12PipelineState *nativeGamePso = DX12WrapperRuntimeUtils::UnwrapPipelineState(gamePso.Get());

		// Build a derived callerPipeline with BLEND_FACTOR blending (Transparency model).
		Bunny::DX12CustomShaderElementSpec blendSpec;
		blendSpec.section = L"CustomShaderPerfAuditBlend";
		blendSpec.hasBlend = true;
		blendSpec.hasAlphaBlend = true;
		Bunny::DX12CustomShaderBlendSlot blendSlot;
		blendSlot.enabled = true;
		blendSlot.hasBlend = true;
		blendSlot.op = Bunny::DX12CustomShaderBlendOp::Add;
		blendSlot.src = Bunny::DX12CustomShaderBlendFactor::BlendFactor;
		blendSlot.dst = Bunny::DX12CustomShaderBlendFactor::InvBlendFactor;
		blendSlot.hasAlpha = true;
		blendSlot.alphaOp = Bunny::DX12CustomShaderBlendOp::Add;
		blendSlot.alphaSrc = Bunny::DX12CustomShaderBlendFactor::One;
		blendSlot.alphaDst = Bunny::DX12CustomShaderBlendFactor::Zero;
		blendSpec.blendSlots.push_back(blendSlot);
		const std::vector<const Bunny::DX12CustomShaderElementSpec *> blendStates{&blendSpec};
		const auto resolvedBlend = DX12ResolveCallerGraphicsPipelineFull(nativeGamePso, nullptr, blendStates, {});
		Require(resolvedBlend.pipeline != nullptr, "derived blend callerPipeline created");

		// Upload solid RED (original game texture) and solid GREEN (mod replacement texture).
		const auto makeSolidTex = [&](uint32_t rgba, ID3D12CommandQueue *q) {
			auto tex = makeTex2D(device, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
			D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD};
			D3D12_RESOURCE_DESC upDesc{};
			upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			upDesc.Width = 256;
			upDesc.Height = 1;
			upDesc.DepthOrArraySize = 1;
			upDesc.MipLevels = 1;
			upDesc.SampleDesc.Count = 1;
			upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			ComPtr<ID3D12Resource> up;
			Check(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)));
			void *mapped = nullptr;
			Check(up->Map(0, nullptr, &mapped));
			*static_cast<uint32_t *>(mapped) = rgba;
			up->Unmap(0, nullptr);
			List uploadCmd(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
			D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
			src.pResource = up.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
			dst.pResource = tex.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			uploadCmd.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Transition = {tex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
			uploadCmd.list->ResourceBarrier(1, &b);
			Check(uploadCmd.list->Close());
			ID3D12CommandList *cl[]{uploadCmd.list.Get()};
			q->ExecuteCommandLists(1, cl);
			Drain(device, q);
			return tex;
		};

		D3D12_COMMAND_QUEUE_DESC qDesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
		ComPtr<ID3D12CommandQueue> queue;
		Check(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue)));
		const auto redTex = makeSolidTex(0xff0000ffu, queue.Get());   // R=255, G=0, B=0
		const auto greenTex = makeSolidTex(0xff00ff00u, queue.Get()); // R=0, G=255, B=0

		// Shader-visible heap via wrappedDevice (gets reserved DirectDraw slots automatically).
		D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
		ComPtr<ID3D12DescriptorHeap> srvHeap;
		Check(wrappedDevice->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&srvHeap)));
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		wrappedDevice->CreateShaderResourceView(redTex.Get(), &srvDesc, srvHeap->GetCPUDescriptorHandleForHeapStart());

		// Staging CPU heap holding the Mod GREEN SRV.
		D3D12_DESCRIPTOR_HEAP_DESC modHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		ComPtr<ID3D12DescriptorHeap> modHeap;
		Check(device->CreateDescriptorHeap(&modHeapDesc, IID_PPV_ARGS(&modHeap)));
		device->CreateShaderResourceView(greenTex.Get(), &srvDesc, modHeap->GetCPUDescriptorHandleForHeapStart());
		auto greenView = std::make_shared<DX12TextureView>(device, greenTex.Get(), srvDesc, modHeap.Get(), 0);

		const auto mainRt = makeTex2D(wrappedDevice.Get(), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
		const auto glowRt = makeTex2D(device, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		ComPtr<ID3D12DescriptorHeap> rtvHeap, glowRtvHeap;
		Check(wrappedDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)));
		Check(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&glowRtvHeap)));
		wrappedDevice->CreateRenderTargetView(mainRt.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
		device->CreateRenderTargetView(glowRt.Get(), nullptr, glowRtvHeap->GetCPUDescriptorHandleForHeapStart());

		D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK};
		D3D12_RESOURCE_DESC rbDesc{};
		rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rbDesc.Width = 256;
		rbDesc.Height = 1;
		rbDesc.DepthOrArraySize = 1;
		rbDesc.MipLevels = 1;
		rbDesc.SampleDesc.Count = 1;
		rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		ComPtr<ID3D12Resource> readM, readG;
		Check(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readM)));
		Check(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readG)));

		List cmd(wrappedDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		const float blue[4]{0.f, 0.f, 1.f, 1.f};
		const float black[4]{0.f, 0.f, 0.f, 1.f};
		const D3D12_CPU_DESCRIPTOR_HANDLE mainRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
		const D3D12_CPU_DESCRIPTOR_HANDLE glowRtv = glowRtvHeap->GetCPUDescriptorHandleForHeapStart();
		ID3D12DescriptorHeap *heaps[]{srvHeap.Get()};
		cmd.list->SetDescriptorHeaps(1, heaps);
		cmd.list->SetGraphicsRootSignature(root.Get());
		cmd.list->SetPipelineState(gamePso.Get());
		cmd.list->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
		cmd.list->OMSetRenderTargets(1, &mainRtv, FALSE, nullptr);
		cmd.list->ClearRenderTargetView(mainRtv, blue, 0, nullptr);
		const D3D12_VIEWPORT vp{0.f, 0.f, 1.f, 1.f, 0.f, 1.f};
		const D3D12_RECT sc{0, 0, 1, 1};
		cmd.list->RSSetViewports(1, &vp);
		cmd.list->RSSetScissorRects(1, &sc);
		cmd.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		auto *native = static_cast<ID3D12GraphicsCommandList *>(DX12WrapperRuntimeUtils::UnwrapCommandList(cmd.list.Get()));
		ID3D12DescriptorHeap *nativeSrvHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(srvHeap.Get());
		DX12ModIaReplacement::DrawSrvTablePatch greenPatch{};
		greenPatch.binding.rootParameterIndex = 0;
		greenPatch.binding.rangeIndex = 0;
		greenPatch.binding.descriptorOffset = 0;
		greenPatch.binding.shaderRegister = 0;
		greenPatch.binding.registerSpace = 0;
		greenPatch.binding.shaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		greenPatch.binding.tableHeap = nativeSrvHeap;
		greenPatch.binding.tableGpuStart = nativeSrvHeap->GetGPUDescriptorHandleForHeapStart();
		greenPatch.binding.tableCpuStart = nativeSrvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
		greenPatch.binding.descriptorIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		greenPatch.originalTable = greenPatch.binding.tableGpuStart;
		greenPatch.targetCpu = nativeSrvHeap->GetCPUDescriptorHandleForHeapStart();
		greenPatch.replacementCpu = modHeap->GetCPUDescriptorHandleForHeapStart();
		greenPatch.textureView = greenView;
		greenPatch.layoutOnlyStage = D3D12_SHADER_VISIBILITY_PIXEL;
		auto patchList = DX12AcquireDirectDrawPatchList(nullptr);
		patchList->push_back(greenPatch);
		// Add an unused layoutOnly patch at t1 (not declared by PS, mimicking SetTextures t4..t6
		// inherited by t3-only custom PS like pb_rfx_glow_capture.hlsl).
		DX12ModIaReplacement::DrawSrvTablePatch unusedT1Patch = greenPatch;
		unusedT1Patch.binding.descriptorOffset = 1;
		unusedT1Patch.binding.shaderRegister = 1;
		unusedT1Patch.targetCpu.ptr += greenPatch.binding.descriptorIncrement;
		patchList->push_back(unusedT1Patch);

		auto glowOut = std::make_shared<DX12ModIaReplacement::OutputOverrideState>();
		glowOut->rtMask = 1u;
		glowOut->rts[0] = glowRtv;
		glowOut->rtResources[0] = glowRt;
		glowOut->rtFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		glowOut->rtRestoreStates[0] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		glowOut->retainedHeaps.push_back(glowRtvHeap);

		DX12ModIaReplacement rep;
		{
			// Draw 0: Transparency draw (callerPipeline + blendFactor 0.5 + GREEN patch) into mainRt (BLUE).
			DX12ModIaReplacement::DrawCall d0;
			d0.count = 3; d0.start = 0; d0.explicitInstances = true; d0.instanceCount = 1;
			d0.callerPipeline = resolvedBlend.pipeline;
			d0.blendFactorMask = 0xFu;
			d0.blendFactor = {0.5f, 0.5f, 0.5f, 1.0f};
			d0.orderedSrvPatches = patchList;
			rep.draws.push_back(d0);
			// Draw 1: RFXCaptureGlow draw (outputOverride to glowRt + GREEN patch).
			DX12ModIaReplacement::DrawCall d1;
			d1.count = 3; d1.start = 0; d1.explicitInstances = true; d1.instanceCount = 1;
			d1.outputOverride = glowOut;
			d1.orderedSrvPatches = patchList;
			rep.draws.push_back(d1);
		}

		// Also verify deferred SRV batch preparation succeeds via DirectDraw (mirror OFF) for callerPipeline + blendFactorMask.
		DX12OrderedDrawBatch deferredBatch;
		Require(DX12ModPrepareDeferredSrvBatch(native, rep, rep.draws[0], deferredBatch) && deferredBatch.direct != nullptr,
			"DX12ModPrepareDeferredSrvBatch uses DirectDraw with callerPipeline+blendFactorMask when descriptor_mirror=0");

		// Clear glowRt before executing.
		D3D12_RESOURCE_BARRIER clrB{};
		clrB.Transition = {glowRt.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
		native->ResourceBarrier(1, &clrB);
		native->ClearRenderTargetView(glowRtv, black, 0, nullptr);
		std::swap(clrB.Transition.StateBefore, clrB.Transition.StateAfter);
		native->ResourceBarrier(1, &clrB);

		const UINT64 batchesBefore = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		DX12IaReplacementExecutorCallbacks callbacks{};
		callbacks.drawInstanced = [](ID3D12GraphicsCommandList *l, UINT vc, UINT ic, UINT sv, UINT si) {
			l->DrawInstanced(vc, ic, sv, si);
		};
		const DX12IaDrawInvocation original = DX12IaDrawInvocation::ForDrawInstanced(3, 1, 0, 0);
		DX12IaReplacementDrawExecutor(native, callbacks).ExecuteReplacementDraws(rep, {}, &original, true);
		const UINT64 batchesAfter = DX12DirectDraw::auditedBatches.load(std::memory_order_relaxed);
		Require(batchesAfter >= batchesBefore + 2, "mirror-free callerPipeline+blendFactor and outputOverride both used DirectDraw batches");

		D3D12_RESOURCE_BARRIER barriers[2]{};
		barriers[0].Transition = {DX12WrapperRuntimeUtils::UnwrapResource(mainRt.Get()), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
		barriers[1].Transition = {glowRt.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
		native->ResourceBarrier(2, barriers);
		D3D12_TEXTURE_COPY_LOCATION srcM{}, srcG{}, dstM{}, dstG{};
		srcM.pResource = barriers[0].Transition.pResource;
		srcG.pResource = glowRt.Get();
		dstM.pResource = readM.Get();
		dstM.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dstM.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
		dstG = dstM;
		dstG.pResource = readG.Get();
		native->CopyTextureRegion(&dstM, 0, 0, 0, &srcM, nullptr);
		native->CopyTextureRegion(&dstG, 0, 0, 0, &srcG, nullptr);
		Check(cmd.list->Close());
		ID3D12CommandList *submitBatch[]{native};
		queue->ExecuteCommandLists(1, submitBatch);
		Drain(device, queue.Get());

		void *mPtr = nullptr, *gPtr = nullptr;
		const D3D12_RANGE rd{0, 4}, nw{};
		Check(readM->Map(0, &rd, &mPtr));
		Check(readG->Map(0, &rd, &gPtr));
		const uint32_t mPx = *static_cast<const uint32_t *>(mPtr);
		const uint32_t gPx = *static_cast<const uint32_t *>(gPtr);
		readM->Unmap(0, &nw);
		readG->Unmap(0, &nw);
		const uint32_t mR = mPx & 0xFFu, mG = (mPx >> 8) & 0xFFu, mB = (mPx >> 16) & 0xFFu;
		const uint32_t gR = gPx & 0xFFu, gG = (gPx >> 8) & 0xFFu, gB = (gPx >> 16) & 0xFFu;
		if (!(mR == 0 && mG >= 126 && mG <= 129 && mB >= 126 && mB <= 129 && gR == 0 && gG == 255 && gB == 0)) {
			fprintf(stderr, "mirror-free DirectDraw pixel mismatch: main=%08x (R=%u G=%u B=%u) glow=%08x (R=%u G=%u B=%u)\n",
				mPx, mR, mG, mB, gPx, gR, gG, gB);
			Require(false, "mirror-free DirectDraw callerPipeline+blendFactor and outputOverride render GREEN replacement texture");
		}
	}

	// 6. Audit regressions: VRAM eviction epoch decoupling, FastIniParams reload isolation,
	//    and held-key condition flip without spurious press edge.
	{
		const UINT64 retireBefore = DX12PipelineRetirementVersion();
		const UINT64 vramBefore = DX12VramEvictionVersion();
		DX12BumpVramEvictionVersion();
		Require(DX12VramEvictionVersion() == vramBefore + 1 &&
			DX12PipelineRetirementVersion() == retireBefore,
			"DX12BumpVramEvictionVersion advances VRAM epoch without mutating pipeline retirement ring ticket");

		Bunny::IniDocument keyIni;
		Require(keyIni.Parse(
			L"[Constants]\n"
			L"global $cond = 0\n"
			L"global $hits = 0\n"
			L"global $act = 0\n"
			L"[KeyHeldCond]\n"
			L"key = F4\n"
			L"condition = $cond == 1\n"
			L"type = cycle\n"
			L"$hits = 0, 1\n"
			L"[KeyHeldCondActivate]\n"
			L"key = F5\n"
			L"condition = $cond == 1\n"
			L"type = activate\n"
			L"$act = 1\n"),
			"parse held-key condition regression INI");
		Require(Bunny::DX12ConstantsVmUtils::Initialize(keyIni, {}, nullptr, {},
			MigotoCommandVmUtils::AllowShortcuts).status == MigotoCommandVmUtils::SettingsPublishStatus::Applied,
			"publish globals for held-key condition regression");
		std::vector<Bunny::MigotoKeyBindingUtils::Binding> bindings;
		Bunny::MigotoKeyBindingUtils::ParseSections(keyIni, &bindings);
		Require(bindings.size() == 2, "parsed KeyHeldCond and KeyHeldCondActivate bindings");
		Bunny::MigotoKeyBindingUtils::FrameState keyState;
		auto noopRun = [](const std::wstring &, bool) {};
		// Press and hold F4/F5 while $cond == 0: must record wasDown without triggering.
		Bunny::MigotoKeyBindingUtils::ProcessBindings(bindings, keyState,
			[](int vk) { return vk == VK_F4 || vk == VK_F5; }, {}, noopRun);
		Require(readGlobal(L"$hits") == 0.0 && readGlobal(L"$act") == 0.0,
			"holding key while condition==0 does not fire");
		// Flip $cond = 1 while F4/F5 stay held: must NOT fire a spurious press edge.
		MigotoCommandVmUtils::SetGlobal(L"$cond", 1.0);
		Bunny::MigotoKeyBindingUtils::ProcessBindings(bindings, keyState,
			[](int vk) { return vk == VK_F4 || vk == VK_F5; }, {}, noopRun);
		Require(readGlobal(L"$hits") == 0.0 && readGlobal(L"$act") == 0.0,
			"held key must not fire spurious press edge when condition turns true");
		// Release then re-press F4/F5 while $cond == 1: must now fire cleanly.
		Bunny::MigotoKeyBindingUtils::ProcessBindings(bindings, keyState,
			[](int) { return false; }, {}, noopRun);
		Bunny::MigotoKeyBindingUtils::ProcessBindings(bindings, keyState,
			[](int vk) { return vk == VK_F4 || vk == VK_F5; }, {}, noopRun);
		Require(readGlobal(L"$hits") == 1.0 && readGlobal(L"$act") == 1.0,
			"fresh press after release fires when condition==1");

		// FastIniParamsTable snapshot replacement on PublishGlobals isolates reloaded values.
		MigotoCommandVmUtils::SetGlobal(L"x0", 123.5);
		float iniParams[8]{};
		MigotoCommandVmUtils::CopyFastIniParams(iniParams, std::size(iniParams));
		Require(iniParams[0] == 123.5f, "CopyFastIniParams reads live x0 before reload");
		MigotoCommandVmUtils::ClearGlobals();
		std::fill(std::begin(iniParams), std::end(iniParams), 0.0f);
		MigotoCommandVmUtils::CopyFastIniParams(iniParams, std::size(iniParams));
		Require(iniParams[0] == 0.0f, "PublishGlobals replaces FastIniParamsTable without leaking stale x0");
	}

	puts("PASS TestPerfBatch20261219 (namespaced writes, Present, patch pool, IndependentDraw cache, offscreen tail-batching, mirror-free DirectDraw)");
}

#include "lifetime_tracker.inc"

int main(int argc, char **argv)
{
	try {
		if (argc == 2 && !strcmp(argv[1], "--lifetime-tracker")) {
			TestLifetimeTracker();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--indexed-selector")) {
			TestIndexedSelector();
			puts("PASS independent indexed draw selector");
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--json-fields")) {
			char value[10];
			Require(DX12JsonUtils::EscapeString(value, 4, "a") && !strcmp(value, "\"a\""), "exact-fit ASCII field");
			const char text[] = "a\xf0\x9f\x90\x87";
			Require(DX12JsonUtils::EscapeString(value, 8, text) && !strcmp(value, "\"a\xf0\x9f\x90\x87\""),
				"the full UTF-8 scalar fits");
			Require(!DX12JsonUtils::EscapeString(value, 7, text) && !strcmp(value, "\"a\""),
				"a truncated field ends on a UTF-8 boundary");
			Require(DX12JsonUtils::EscapeWString(value, 7, L"\U0001f407") && !strcmp(value, "\"\xf0\x9f\x90\x87\""),
				"a UTF-16 surrogate pair fits exactly");
			Require(DX12JsonUtils::EscapeString(value, 9, "\x01") && !strcmp(value, "\"\\u0001\""),
				"a control escape fits exactly");
			Require(!DX12JsonUtils::EscapeString(value, 2, "") && !value[0], "insufficient space for two quotes");
			const std::wstring path(2200, L'x');
			char fields[3000] = "{}";
			Require(!DX12JsonUtils::AppendWStringField(fields, sizeof(fields), "path", path.c_str()) &&
				!strcmp(fields, "{}"), "an oversized source field leaves the record intact");
			puts("PASS bounded diagnostic JSON fields");
			return 0;
		}

		if (argc == 2 && !strcmp(argv[1], "--present-foreground-only")) {
			using Window = migoto::tests::InputTestWindow;
			Window window;
			Require(window.Valid(), "create the hidden foreground audit window");
			constexpr const wchar_t *title = L"Bunny Unused Audit Window";
			Require(migoto::ForegroundAllowsInput(true, title, Window::Own()),
				"own foreground process passes the filter");
			Require(!migoto::ForegroundAllowsInput(true, title, Window::Foreign()),
				"foreign foreground process with a mismatched title is filtered");
			puts("PASS DX12 injected foreground policy");
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--rendered-clock-only")) {
			const auto original = DX12RuntimeState::SnapshotRenderedRecording();
			{
				RenderedRecordingRestore restore;
				const DX12RuntimeState::RenderedRecordingSnapshot seeded{
					!original.clock, original.submission + 3, original.frameCount + 4, original.lastPresented + 2};
				DX12RuntimeState::RestoreRenderedRecording(seeded);
				const auto active = DX12RuntimeState::SnapshotRenderedRecording();
				Require(active.clock == seeded.clock && active.submission == seeded.submission &&
					active.frameCount == seeded.frameCount && active.lastPresented == seeded.lastPresented,
					"seed each component of the process-wide rendered recording clock");
			}
			const auto restored = DX12RuntimeState::SnapshotRenderedRecording();
			Require(restored.clock == original.clock && restored.submission == original.submission &&
				restored.frameCount == original.frameCount && restored.lastPresented == original.lastPresented,
				"the scope restores every component of the process-wide rendered recording clock");
			puts("PASS DX12 rendered recording clock restoration");
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--recording-conditions")) {
			TestRecordingConditions();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--random-expression")) {
			TestRandomExpression();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--early-config")) {
			TestEarlyConfig();
			TestIncludeGlobsAndGlobalSettings();
			TestCommandListProxies();
			TestPoolIndexGetter();
			TestPoolGetterGeneration();
			TestComputeRootInvalidation();
			TestDispatchPhaseReload();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--shader-regex-runtime")) {
			TestShaderRegexExclusions();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--vram-eviction-guards")) {
			TestVramEvictionAndDdsGuards();
			return 0;
		}
		if (argc == 2 && !strcmp(argv[1], "--preskin-vb0-identity-guard")) {
			TestPreSkinVb0IdentityGuard();
			return 0;
		}
		if (argc == 3 && !strcmp(argv[1], "--yixuan-hair-config")) {
			Require(DX12ModRuntimeLoad(std::filesystem::path(argv[2]).c_str()), "load hair preview INI");
			const auto producer = gTextureOverrides.find(0x06775445u);
			const auto donor = gTextureOverrides.find(0x22e04b98u);
			Require(producer != gTextureOverrides.end() && producer->second.size() == 1 &&
				donor != gTextureOverrides.end() && donor->second.size() == 1, "loaded hair and head IB overrides");
			const auto &hair = producer->second.front();
			const auto &head = donor->second.front();
			Require(IsComputePreSkinTextureOverride(hair) && IsComputePreSkinTextureOverride(head) &&
				head.nativePaletteDrawCapture && hair.nativePaletteDrawCapture &&
				head.preSkinCsSrvResources.empty() && hair.preSkinCsSrvResources.empty() &&
				head.preSkinMatchCsSrvHashes.size() == 3 && hair.preSkinMatchCsSrvHashes.size() == 3,
				"native dispatch matcher selects the two passive palette captures");
			puts("PASS ZZMIDX12 hair and native palette configuration");
			return 0;
		}
		if (argc == 3 && !strcmp(argv[1], "--yixuan-face-config")) {
			std::wstring status;
			Require(DX12ModRuntimeLoad(std::filesystem::path(argv[2]).c_str(), &status), "load installed face preview INI");
			const auto candidates = gTextureOverrides.find(0xda5661acu);
			if (candidates == gTextureOverrides.end() || candidates->second.size() != 1) {
				fwprintf(stderr, L"Load: %ls\n", status.c_str());
				for (const auto &[hash, sections] : gTextureOverrides)
					for (const auto &section : sections)
						fwprintf(stderr, L"%08x %ls\n", hash, section.section.c_str());
			}
			Require(candidates != gTextureOverrides.end() && candidates->second.size() == 1,
				"one installed override for the validated face IB");
			const auto &face = candidates->second.front();
			Require(face.hasCsHash && face.csHash == 0x0e413398e86f7c2dull &&
				face.preSkinMatchCsSrvHashes.size() == 3 && face.preSkinCsSrvResources.size() == 2,
				"face producer selects three native inputs and replaces position and blend");
			Require(HasExplicitPreSkinDispatchOverride(face) && std::any_of(face.actions.begin(), face.actions.end(),
				[](const auto &action) { return action.kind == Bunny::CommandListActionKind::Dispatch &&
					action.args[0] == 59 && action.args[1] == 1 && action.args[2] == 1; }),
				"face uses all 59 groups for the replacement vertices");
			Require(gCommandLists.find(L"commandlist\\zzmi\\settextures") != gCommandLists.end() ||
				gCommandLists.find(L"CommandList\\ZZMI\\SetTextures") != gCommandLists.end(),
				"installed ZZMI texture command list resolves");
			Require(Bunny::MigotoCommandListParserText::ResolveCommandListReference(
				L"CommandList\\ZZMI\\SetTextures", L"Mods\\Yixuan\\DX12-Face.ini") == L"CommandList\\ZZMI\\SetTextures" &&
				Bunny::MigotoCommandListParserText::ResolveCommandListReference(
					L"CustomShaderLocal", L"Mods\\Yixuan") == L"CustomShader\\Mods\\Yixuan\\Local",
				"qualified calls stay absolute while local custom shader calls keep their namespace");
			MigotoCommandVmUtils::State vm;
			vm.call.PixelShaderHash = 0xeede8fa1d6bc98fcull;
			Require(vm.EvaluateBool(L"ps_hash0 == 39164 && ps_hash1 == 54972 && ps_hash2 == 36769 && ps_hash3 == 61150"),
				"pixel shader hash can be compared exactly in the texture profile");
			puts("PASS installed ZZMIDX12 face preview and texture core configuration");
			return 0;
		}
		const bool huntingBenchmark = argc == 2 && !strcmp(argv[1], "--descriptors-hunting");
		const bool descriptorStress = argc == 3 && !strcmp(argv[1], "--descriptor-stress");
		const bool barrierProfile = argc == 2 && !strcmp(argv[1], "--barrier-recording-profile");
		const bool hardwareDescriptors = argc == 2 && !strcmp(argv[1], "--descriptors-hardware");
		const bool benchmark = hardwareDescriptors || descriptorStress || huntingBenchmark || barrierProfile || (argc == 2 && !strcmp(argv[1], "--descriptors"));
		ComPtr<ID3D12Debug> debug;
		if (!benchmark && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
			debug->EnableDebugLayer();
		ComPtr<IDXGIFactory4> factory;
		Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
		ComPtr<IDXGIAdapter1> adapter;
		const bool textureCopies = argc >= 2 && !strcmp(argv[1], "--named-texture-copies");
		const bool hardwareSkin = argc == 3 && !strcmp(argv[1], "--recorded-skin-fixture-hardware");
		const bool hardwareGpuPalette = argc == 2 && !strcmp(argv[1], "--gpu-native-palette-uploads-hardware");
		const bool hardwareTypedIb = argc == 2 && !strcmp(argv[1], "--gpu-index-gate-typed-hardware");
		const bool hardwareIndexPages = argc == 2 && !strcmp(argv[1], "--gpu-static-index-pages-hardware");
		if (textureCopies && argc == 3 && !strcmp(argv[2], "--hardware")) {
			DXGI_ADAPTER_DESC1 desc{};
			for (UINT index = 0; ; ++index) {
				Check(factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf()));
				Check(adapter->GetDesc1(&desc));
				if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
					break;
			}
			printf("Texture copy adapter: %ls\n", desc.Description);
		} else if (hardwareSkin || hardwareGpuPalette || hardwareTypedIb || hardwareIndexPages || hardwareDescriptors || barrierProfile) {
			ComPtr<IDXGIFactory6> adapterFactory;
			Check(factory.As(&adapterFactory));
			Check(adapterFactory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
			DXGI_ADAPTER_DESC1 desc{};
			Check(adapter->GetDesc1(&desc));
			printf("Testing with hardware adapter %ls\n", desc.Description);
			Require(!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE), "use a physical GPU for the hardware fixture");
		} else {
			Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
		}
		ComPtr<ID3D12Device> device;
		Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
		if (hardwareIndexPages || (argc == 2 && !strcmp(argv[1], "--gpu-static-index-pages"))) {
			TestGpuStaticIndexPages(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (textureCopies) {
			TestNamedTextureCopies(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (barrierProfile || (argc == 2 && !strcmp(argv[1], "--legacy-barrier-resources"))) {
			TestLegacyBarrierResourceIdentity(device.Get());
			if (barrierProfile)
				ProfileLegacyBarrierRecording(device.Get());
			puts("PASS DX12 legacy barrier resource identity");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && (!strcmp(argv[1], "--gpu-draw-arguments") || !strcmp(argv[1], "--gpu-indexed-draw-arguments"))) {
			TestGpuDrawArguments(device.Get(), !strcmp(argv[1], "--gpu-indexed-draw-arguments"));
			puts("PASS WARP same-list GPU-written indirect graphics arguments, F10 and replay");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--fixed-indexed-replay")) {
			TestFixedIndexedReplay(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--static-draw-abort")) {
			TestStaticDrawAbort(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		const bool typedIb = hardwareTypedIb || (argc == 2 && !strcmp(argv[1], "--gpu-index-gate-typed"));
		if (typedIb || (argc == 2 && !strcmp(argv[1], "--gpu-index-gate"))) {
			DX12DiagLog::Open();
			TestGpuIndexGate(device.Get(), typedIb);
			DX12DiagLog::Close();
			puts(typedIb ? "PASS DX12 typed GPU indexed draw gate" : "PASS DX12 GPU indexed draw gate");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--present-pixel-geometry")) {
			TestSwapChain(factory.Get(), device.Get(), SwapChainAudit::ReadbackGeometry);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--present-command-lists")) {
			TestSwapChain(factory.Get(), device.Get());
			puts("PASS WARP Present, Present1, direct and indirect graphics command lists");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--gpu-timeline-reload")) {
			TestGpuTimelineReload(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--game-graphics-shaders")) {
			TestSwapChain(factory.Get(), device.Get(), SwapChainAudit::GameShaders);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--graphics-preset-signals")) {
			TestSwapChain(factory.Get(), device.Get(), SwapChainAudit::PresentPresets);
			puts("PASS DX12 drawn graphics preset signals");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--texture-staging-reuse")) {
			TestTextureStagingReuse(device.Get());
			puts("PASS DX12 texture staging reuse");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--sparse-draw-scene")) {
			TestSparseDrawScene(device.Get());
			puts("PASS DX12 sparse draw scene");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--direct-srv-slot-lifetime")) {
			TestDirectSrvSlotLifetime(device.Get());
			puts("PASS DX12 direct SRV slots are reused after allocator retirement");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--pipeline-lifetime")) {
			TestPipelineLifetime(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		{
			extern bool RunDx12ParityAuditFlag(int argc, char **argv, ID3D12Device *device);
			if (RunDx12ParityAuditFlag(argc, argv, device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
			extern bool RunDx12ParityGapAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device);
			if (RunDx12ParityGapAuditFlag(argc, argv, factory.Get(), device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
			extern bool RunDx12ParityHAuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device);
			if (RunDx12ParityHAuditFlag(argc, argv, factory.Get(), device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
			extern bool RunDx12ParityH6AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device);
			if (RunDx12ParityH6AuditFlag(argc, argv, factory.Get(), device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
			extern bool RunDx12ParityH7AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device);
			if (RunDx12ParityH7AuditFlag(argc, argv, factory.Get(), device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
			extern bool RunDx12ParityH8AuditFlag(int argc, char **argv, IDXGIFactory4 *factory, ID3D12Device *device);
			if (RunDx12ParityH8AuditFlag(argc, argv, factory.Get(), device.Get()))
				return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--dxil-shader-regex")) {
			TestDxilShaderRegex(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--dxbc-listing-options")) {
			TestDxbcListingOptions(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && (!strcmp(argv[1], "--dxil-patch-cache-write") || !strcmp(argv[1], "--dxil-patch-cache-read"))) {
			TestDxilShaderRegex(device.Get(), !strcmp(argv[1], "--dxil-patch-cache-write") ? DxilCachePass::Write : DxilCachePass::Read);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--cached-compute-pipeline")) {
			TestCachedComputePipeline(device.Get());
			puts("PASS DX12 cached compute pipeline audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--async-barrier-collect")) {
			TestAsyncBarrierCollect(device.Get());
			TestCollectorRestart<DX12ResourceCollectQueue>();
			TestCollectorRestart<DX12BindingCollectQueue>();
			puts("PASS DX12 async barrier collect audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (descriptorStress) {
			Require(!strcmp(argv[2], "2000") || !strcmp(argv[2], "3000"), "use 2000 or 3000 stress resources");
			TestDescriptorCopyStress(device.Get(), !strcmp(argv[2], "2000") ? 2000u : 3000u);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--physical-descriptor-shadow")) {
			TestPhysicalDescriptorShadowAllocation(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--logical-without-cbv")) {
			TestLogicalViewsWithoutCbv(device.Get());
			puts("PASS DX12 logical views without CBV and native palette uploads");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--native-palette-views")) {
			TestNativePaletteViewCoverage(device.Get());
			TestPhysicalDescriptorShadowAllocation(device.Get(), true);
			puts("PASS DX12 native palette views without global descriptors");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--immutable-upload")) {
			TestImmutableUploadAllocator(device.Get());
			puts("PASS DX12 immutable upload audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--native-palette-uploads")) {
			TestNativePaletteUploads(device.Get());
			puts("PASS DX12 native palette uploads audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (hardwareGpuPalette || (argc == 2 && !strcmp(argv[1], "--gpu-native-palette-uploads"))) {
			TestGpuNativePaletteUploads(device.Get());
			puts("PASS DX12 GPU palette snapshots for current and previous frame");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--declared-mod-buffer-arrays")) {
			TestDeclaredModBufferArrays(device.Get());
			puts("PASS DX12 declared mod buffer arrays");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--named-compute-buffer-views")) {
			TestNamedComputeBufferViews(device.Get());
			puts("PASS DX12 named compute buffer views");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--capture-directory-reuse")) {
			WithComputeTestFixture(device.Get(), TestGpuCommandDumpLifetime);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--texture-fifo-recording")) {
			WithComputeTestFixture(device.Get(), [](ID3D12Device *native, ID3D12Device *wrapped,
				const std::filesystem::path &path, ID3D12RootSignature *root, ID3D12PipelineState *pipeline, UINT64) {
				TestTextureFifoPool(native, wrapped, path, root, pipeline, FifoAuditScope::Recording);
			});
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--custom-compute-commands")) {
			TestCustomComputeCommands(device.Get());
			puts("PASS DX12 custom compute commands");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--preskin-reload-retirement")) {
			TestPreSkinReloadRetirement(device.Get());
			puts("PASS DX12 reload retirement");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 3 && !strcmp(argv[1], "--recorded-cloth-fixture")) {
			TestRecordedClothFixture(device.Get(), std::filesystem::absolute(argv[2]));
			puts("PASS DX12 recorded cloth fixture");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (hardwareSkin || (argc == 3 && !strcmp(argv[1], "--recorded-skin-fixture"))) {
			DX12DiagLog::Open();
			TestRecordedSkinFixture(device.Get(), std::filesystem::absolute(argv[2]));
			DX12DiagLog::Close();
			puts("PASS DX12 recorded skin fixture");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && (!strcmp(argv[1], "--graphics-stream") || !strcmp(argv[1], "--library-graphics-stream"))) {
			TestPipelineStreamBoundaries();
			TestCallerInputLayout(device.Get(), !strcmp(argv[1], "--graphics-stream") ?
				LayoutPipelinePath::Stream : LayoutPipelinePath::Library);
			puts("PASS DX12 pipeline stream layout and shader replay");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--texture-dimensions")) {
			TestOrderedGraphicsSrv(device.Get(), true);
			puts("PASS DX12 WARP hashless texture dimension matching");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--bound-srv-formats")) {
			try {
				TestBoundSrvProperties(device.Get());
			} catch (...) {
				// Report the offending descriptor before the generic device-removed HRESULT.
				if (debug && FAILED(device->GetDeviceRemovedReason()))
					FinishGpuAudit(device.Get(), true);
				throw;
			}
			puts("PASS DX12 WARP bound SRV formats");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--ordered-graphics-srv")) {
			TestOrderedGraphicsSrv(device.Get());
			TestCallerInputLayout(device.Get());
			puts("PASS DX12 WARP ordered graphics SRV audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--latency-caches")) {
			TestLatencyCaches(device.Get());
			TestLatencyCommandRouting(device.Get());
			puts("PASS DX12 latency caches");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--hud-slots")) {
			TestOverlay(device.Get());
			puts("PASS DX12 HUD slots");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--preskin-dispatch")) {
			TestPreSkinDispatchParameters(device.Get());
			TestPreSkinOutputResizeAndDescriptorCache(device.Get());
			puts("PASS DX12 WARP pre-skin dispatch audit");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--static-ia-bindings")) {
			TestStaticIaBindings(device.Get());
			puts("PASS DX12 WARP static IA bindings");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--hotkey-draw-branch")) {
			TestHotkeyDrawBranch(device.Get());
			puts("PASS DX12 WARP hotkey draw branch");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--enhanced-texture-readback")) {
			TestTexture(device.Get(), false, true);
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--texture-hash-demand")) {
			TestTextureHashDemand(device.Get());
			puts("PASS DX12 WARP demand-driven texture hash readback");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		const bool renderedComputeTables = argc == 2 && !strcmp(argv[1], "--rendered-native-compute-tables");
		if (renderedComputeTables || (argc == 2 && !strcmp(argv[1], "--native-compute-tables"))) {
			TestNativeComputeTables(device.Get(), renderedComputeTables);
			puts("PASS DX12 direct native compute tables");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--hunting-ia-navigation")) {
			TestHuntingKeyBindings();
			TestHuntingActiveIaBuffers(device.Get());
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--skin-probe")) {
			TestSkinProbeAndReflection(device.Get());
			puts("PASS DX12 skin probe and static shader reflection");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc == 2 && !strcmp(argv[1], "--persistent-rw-texture")) {
			TestPersistentRwTexture2D(device.Get());
			puts("PASS DX12 persistent RWTexture2D");
			return FinishGpuAudit(device.Get(), debug != nullptr);
		}
		if (argc != 1 && !benchmark && !(argc == 2 && !strcmp(argv[1], "--hunting-descriptors"))) {
			fprintf(stderr, "Invalid DX12 audit arguments beginning with '%s'\n", argv[1]);
			return 2;
		}
		if (huntingBenchmark)
			DX12HuntApplyConfiguration(HUNTING_MODE_ENABLED);
		TestDescriptors(device.Get(), benchmark, hardwareDescriptors);
		if (benchmark || (argc == 2 && !strcmp(argv[1], "--hunting-descriptors")))
			return FinishGpuAudit(device.Get(), debug != nullptr);
		TestConfiguredInputScopes();
		TestFileConditions();
		TestShaderRegexExclusions();
		TestLockedVariables();
		TestSectionLocalPostOrder();
		TestLocalDeclarationOrder();
		TestPhasedBranchLocals();
		TestConstantsAbort();
		TestInactiveUserSettings();
		TestUnknownSettingsCleanup();
		TestSettingsHotkeys();
		TestHuntingKeyBindings();
		TestHuntingModes();
		TestHuntingActiveIaBuffers(device.Get());
		TestProfilingStageOverview();
		TestKeyStaticSettings();
		TestKeyConditions();
		TestControllerInputs();
		TestSharedModTriggers();
		TestKeyTransitionClock();
		TestKeyIniParamCycles();
		TestWipeUserConfig();
		TestRecordingConditions();
		TestLogicalExpressions();
		TestGraphicsConstants();
		TestExpressionNumbers();
		TestNamedScalarWrites();
		TestFlatPostBranchLocals();
		TestUnaryMath();
		TestPerRtBlendAndDynamicBlendFactor();
		TestVramEvictionAndDdsGuards();
		TestLightOutputViewLifetime(device.Get());
		DpiProbe::Test();
		TestFrameTiming();
		TestRandomExpression();
		TestLatencyCaches(device.Get());
		TestLatencyCommandRouting(device.Get());
		TestInstancedDraws(device.Get());
		TestAutomaticDraws(device.Get());
		TestReadback(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
		TestReadback(device.Get(), D3D12_COMMAND_LIST_TYPE_COPY);
		TestQueueHandoff(device.Get());
		TestGpuTimelineReload(device.Get());
		TestTexture(device.Get(), false);
		TestTexture(device.Get(), true);
		TestTexture(device.Get(), true, true);
		TestUploadFailure(device.Get());
		TestBarrierGroups(device.Get());
		TestWrapperState(device.Get());
		TestRenderPass(device.Get());
		TestSwapChain(factory.Get(), device.Get());
		TestOverlay(device.Get());
		TestDrawCallParameters(device.Get());
		TestHotkeyDrawBranch(device.Get());
		TestBoundSrvProperties(device.Get());
		TestOrderedGraphicsSrv(device.Get());
		TestCallerInputLayout(device.Get());
		TestPreSkinDispatchParameters(device.Get());
		TestPreSkinOutputResizeAndDescriptorCache(device.Get());
		TestStaticIaBindings(device.Get());
		TestImmutableUploadAllocator(device.Get());
		TestVramEvictionLifecycle(device.Get());
		TestPreSkinVb0IdentityGuard();
		TestPreSkinVb0ResizeTagPropagation(device.Get());
		TestNativePaletteUploads(device.Get());
		TestSkinProbeAndReflection(device.Get());
		TestPersistentRwTexture2D(device.Get());
		TestDeclaredModBufferArrays(device.Get());
		TestNamedComputeBufferViews(device.Get());
		TestCustomComputeCommands(device.Get());
		TestPerfBatch20261219(device.Get());
		const int result = FinishGpuAudit(device.Get(), debug != nullptr);
		puts("PASS DX12 WARP runtime audit");
		return result;
	} catch (const std::exception &error) {
		fprintf(stderr, "FAIL %s\n", error.what());
		return 1;
	}
}
