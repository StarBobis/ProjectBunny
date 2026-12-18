#include "DX12ModRuntimeInternal.h"

namespace {
class DX12KeyEvalContext
{
public:
	explicit DX12KeyEvalContext(IDXGISwapChain *chain) : mSwapChain(chain) {}

	ID3D12Device *EnsureDevice()
	{
		if (!mDevice && mSwapChain)
			mSwapChain->GetDevice(IID_PPV_ARGS(&mDevice));
		return mDevice.Get();
	}

	static std::optional<float> ResourceProperty(const void *context, const std::wstring &name,
		std::wstring_view iniNamespace, migoto::ResourceProperty property)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		if (property == migoto::ResourceProperty::MatchFormat)
			return DX12CpuResourceMatchFormat(context, name, iniNamespace, property);
		return DX12ReadNamedResourceProperty(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, name, iniNamespace, property);
	}

	static float TargetIdentity(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateTargetIdentity(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr, targetName, iniNamespace);
	}

	static float OutputProperty(const void *, std::wstring_view targetName, migoto::ResourceProperty property)
	{
		return DX12EvaluateOutputProperty(nullptr, targetName, property);
	}

	static float RegionHash(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		const migoto::BufferHashQuery &query, const DrawCallParameters *call)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateBufferRegionOrSpatialHash(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, query, call);
	}

	static float HammingDistance(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		std::wstring_view argName, const DrawCallParameters *)
	{
		auto *ctx = const_cast<DX12KeyEvalContext *>(static_cast<const DX12KeyEvalContext *>(context));
		return DX12EvaluateHammingDistance(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, argName);
	}

	static float TargetTextureFilter(void *context, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly)
	{
		auto *ctx = static_cast<DX12KeyEvalContext *>(context);
		const DrawCallParameters emptyCall{};
		return DX12EvaluateTargetTextureFilter(ctx ? ctx->EnsureDevice() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, emptyCall, candidateOnly);
	}

private:
	IDXGISwapChain *mSwapChain = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Device> mDevice;
};

class DX12KeyVmContextScope
{
public:
	DX12KeyVmContextScope(Bunny::CpuCommandLists &lists, DX12KeyEvalContext *ctx) : mLists(lists)
	{
		for (auto &[name, list] : mLists) {
			list.vm.resourceContext = ctx;
			list.vm.drawContext = ctx;
		}
	}

	~DX12KeyVmContextScope()
	{
		for (auto &[name, list] : mLists) {
			list.vm.resourceContext = nullptr;
			list.vm.drawContext = nullptr;
		}
	}

private:
	Bunny::CpuCommandLists &mLists;
};
} // namespace

Bunny::CpuCommandLists BuildKeyCommandLists(const Bunny::IniDocument &ini,
	const std::vector<Bunny::MigotoKeyBindingUtils::Binding> &bindings, const Bunny::Presets &presets)
{
	std::vector<std::wstring> roots;
	for (const auto &binding : bindings)
		roots.insert(roots.end(), binding.runCommandLists.begin(), binding.runCommandLists.end());
	for (const auto &[name, preset] : presets)
		roots.insert(roots.end(), preset.binding.runCommandLists.begin(), preset.binding.runCommandLists.end());
	auto lists = Bunny::CompileCpuCommandLists(ini, std::move(roots), true);
	// Input and preset callbacks have no recording context. Do not run part
	// of a shader body or consume its allowance when its stages need a GPU.
	std::erase_if(lists, [](const auto &item) {
		if (!Bunny::IsCpuCustomShader(item.first))
			return false;
		const auto setsStage = [](const Bunny::CommandListAction &action) {
			return action.kind == Bunny::CommandListActionKind::SetShader;
		};
		return std::ranges::any_of(item.second.pre, setsStage) || std::ranges::any_of(item.second.post, setsStage);
	});
	for (auto &[name, list] : lists) {
		list.vm.resourceDeclared = DX12NamedResourceDeclared;
		list.vm.resourceProperty = DX12KeyEvalContext::ResourceProperty;
		list.vm.targetIdentity = DX12KeyEvalContext::TargetIdentity;
		list.vm.outputProperty = DX12KeyEvalContext::OutputProperty;
		list.vm.regionHash = DX12KeyEvalContext::RegionHash;
		list.vm.hammingDistance = DX12KeyEvalContext::HammingDistance;
		list.vm.targetTextureFilter = DX12KeyEvalContext::TargetTextureFilter;
		list.vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
	}
	return lists;
}

bool DX12CommandListExecutor::RunKeyCommandPhase(const std::wstring &name, bool post, unsigned depth, IDXGISwapChain *swapChain)
{
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	DX12KeyEvalContext evalCtx(swapChain);
	DX12KeyVmContextScope ctxScope(gKeyCommandLists, &evalCtx);
	const auto generation = DX12ModGetReloadGenerationFast();
	const auto *snapshot = LoadCommandExecutionRuntimeSnapshot();
	const auto *limits = snapshot ? snapshot->frameLimits.get() : nullptr;
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run, MigotoCommandVmUtils::State &vm) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, vm);
		const auto shader = Bunny::IniDocumentText::ToLower(action.commandList);
		if (!gKeyCommandLists.contains(shader))
			return true;
		auto *limit = Bunny::FindCommandFrameLimit(limits, shader);
		if (limit && !limit->Enter())
			return true;
		return run(false) && run(true);
	};
	return Bunny::RunCpuCommandPhase(gKeyCommandLists, name, post,
		[](const std::wstring &section) { return !IsRegisteredCustomShaderElement(section); },
		[&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) {
			if (ApplyDx12CommandVmAction(vm, action, false, limits) || action.kind != Bunny::CommandListActionKind::ResourceAssignment)
				return;
			const bool readsSource = action.poolReference ? !action.poolReference->source.name.empty() :
				action.preparedResourceReference && !action.preparedResourceReference->target.empty();
			if (!device && swapChain && readsSource) {
				const HRESULT hr = swapChain->GetDevice(IID_PPV_ARGS(&device));
				if (FAILED(hr) || !device) {
					device.Reset();
					DX12_LOG("DX12ResourceAliasDiag",
						"event=copy_device_unavailable,target=%S,phase=Key,hr=0x%08lx",
						action.value.c_str(), static_cast<unsigned long>(hr));
					return;
				}
			}
			Bunny::ResourceCopyAdmission admission(limits, action.resource);
			if (!AssignNamedReference(action, device.Get(), nullptr, nullptr, generation, &admission, &vm))
				DX12_LOG("DX12ResourceAliasDiag", "event=unsupported_copy target=%S phase=Key", action.value.c_str());
		}, depth, runChild);
}
