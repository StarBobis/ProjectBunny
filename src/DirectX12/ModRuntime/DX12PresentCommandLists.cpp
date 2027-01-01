#include "DX12ModRuntimeInternal.h"

class DX12PresentInputs;

struct DX12PresentPureVarRef {
	std::wstring name;
	std::wstring qualifiedName;
	bool operator==(const DX12PresentPureVarRef &) const = default;
	bool operator<(const DX12PresentPureVarRef &rhs) const
	{
		return name != rhs.name ? name < rhs.name : qualifiedName < rhs.qualifiedName;
	}
};

struct DX12PresentPureVarSegment {
	size_t startIndex = 0;
	size_t endIndex = 0;
	std::vector<DX12PresentPureVarRef> readVars;
	std::vector<DX12PresentPureVarRef> writeVars;

	// Lazily resolved against FastGlobalTable for the active revision.
	std::uint64_t fastRevision = 0;
	bool resolvable = false;
	bool initialized = false;
	std::vector<size_t> readSlots;
	std::vector<size_t> writeSlots;
	std::vector<double> lastReadVals;
	std::vector<double> lastWriteVals;

	void Resolve(const MigotoCommandVmUtils::FastGlobalTable &ft)
	{
		fastRevision = ft.revision;
		resolvable = false;
		initialized = false;
		readSlots.clear();
		writeSlots.clear();
		lastReadVals.clear();
		lastWriteVals.clear();
		auto resolveOne = [&](const DX12PresentPureVarRef &ref) -> size_t {
			if (!ref.qualifiedName.empty()) {
				if (const auto it = ft.indexByName.find(ref.qualifiedName); it != ft.indexByName.end())
					return it->second;
			}
			if (const auto it = ft.indexByName.find(ref.name); it != ft.indexByName.end())
				return it->second;
			return MigotoCommandVmUtils::CachedGlobalSlot::kUnresolved;
		};
		readSlots.reserve(readVars.size());
		for (const auto &ref : readVars) {
			const size_t slot = resolveOne(ref);
			if (slot >= ft.count)
				return;
			readSlots.push_back(slot);
		}
		writeSlots.reserve(writeVars.size());
		for (const auto &ref : writeVars) {
			const size_t slot = resolveOne(ref);
			if (slot >= ft.count)
				return;
			writeSlots.push_back(slot);
		}
		std::sort(readSlots.begin(), readSlots.end());
		readSlots.erase(std::unique(readSlots.begin(), readSlots.end()), readSlots.end());
		std::sort(writeSlots.begin(), writeSlots.end());
		writeSlots.erase(std::unique(writeSlots.begin(), writeSlots.end()), writeSlots.end());
		lastReadVals.resize(readSlots.size(), 0.0);
		lastWriteVals.resize(writeSlots.size(), 0.0);
		resolvable = true;
	}

	bool Matches(const MigotoCommandVmUtils::FastGlobalTable &ft) const
	{
		for (size_t k = 0; k < readSlots.size(); ++k) {
			if (ft.values[readSlots[k]].load(std::memory_order_relaxed) != lastReadVals[k])
				return false;
		}
		for (size_t k = 0; k < writeSlots.size(); ++k) {
			if (ft.values[writeSlots[k]].load(std::memory_order_relaxed) != lastWriteVals[k])
				return false;
		}
		return true;
	}

	void CaptureReads(const MigotoCommandVmUtils::FastGlobalTable &ft)
	{
		for (size_t k = 0; k < readSlots.size(); ++k)
			lastReadVals[k] = ft.values[readSlots[k]].load(std::memory_order_relaxed);
	}

	void CaptureWrites(const MigotoCommandVmUtils::FastGlobalTable &ft)
	{
		for (size_t k = 0; k < writeSlots.size(); ++k)
			lastWriteVals[k] = ft.values[writeSlots[k]].load(std::memory_order_relaxed);
		initialized = true;
	}
};

struct DX12PresentPhasePlan {
	DX12InterpretedTextureActionsPlan plan;
	std::vector<DX12PresentPureVarSegment> pureSegments;
};

struct DX12PresentProgram {
	Bunny::CpuCommandLists lists;
	std::unordered_map<const Bunny::CpuCommandList *, std::pair<DX12PresentPhasePlan, DX12PresentPhasePlan>> variablePlans;
	DX12CustomShaderElementMap elements;
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits;
	DX12PresentInputs *inputs = nullptr;
	int iniParamsRegister = -1;
	bool firstSample = true;
	bool hasPost = false;
};

// List-local variables survive pre/post, while the inputs belong to one swap
// chain call. Every nested VM refers to the program throughout its lifetime.
class DX12PresentInputs {
public:
	DX12PresentInputs(DX12PresentProgram &program, const DX12PresentCall &bindings, IDXGISwapChain *chain)
		: program(program), bindings(bindings), chain(chain) { program.inputs = this; }
	~DX12PresentInputs() { program.inputs = nullptr; }

	ID3D12Device *Device()
	{
		if (!device && chain)
			chain->GetDevice(IID_PPV_ARGS(&device));
		return device.Get();
	}

	static float IaProperty(const void *context, std::optional<unsigned> vertexSlot, migoto::ResourceProperty property,
		const DrawCallParameters &call)
	{
		auto *inputs = static_cast<const DX12PresentProgram *>(context)->inputs;
		if (!inputs)
			return ResourcePropertyResult::RESOURCE_NOT_FOUND;
		const auto &bindings = inputs->bindings;
		const std::wstring *name = &bindings.indexResource;
		if (vertexSlot) {
			const auto it = std::ranges::find(bindings.vertexBuffers, *vertexSlot,
				&std::pair<UINT, std::wstring>::first);
			if (it == bindings.vertexBuffers.end())
				return ResourcePropertyResult::RESOURCE_NOT_FOUND;
			name = &it->second;
		}
		return name->empty() ? ResourcePropertyResult::RESOURCE_NOT_FOUND :
			DX12PresentIaProperty(inputs->Device(), *name, vertexSlot.has_value(), property, call);
	}

	static std::optional<float> ResourceProperty(const void *context, const std::wstring &name,
		std::wstring_view iniNamespace, migoto::ResourceProperty property)
	{
		auto *inputs = context ? static_cast<const DX12PresentProgram *>(context)->inputs : nullptr;
		if (property == migoto::ResourceProperty::MatchFormat)
			return DX12CpuResourceMatchFormat(context, name, iniNamespace, property);
		return DX12ReadNamedResourceProperty(inputs ? inputs->Device() : nullptr, nullptr, nullptr, name, iniNamespace, property);
	}

	static float HammingDistance(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		std::wstring_view argName, const DrawCallParameters *)
	{
		auto *inputs = context ? static_cast<const DX12PresentProgram *>(context)->inputs : nullptr;
		return DX12EvaluateHammingDistance(inputs ? inputs->Device() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, argName);
	}

	static float TargetIdentity(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace)
	{
		auto *inputs = context ? static_cast<const DX12PresentProgram *>(context)->inputs : nullptr;
		return DX12EvaluateTargetIdentity(inputs ? inputs->Device() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace);
	}

	static float OutputProperty(const void *, std::wstring_view targetName, migoto::ResourceProperty property)
	{
		return DX12EvaluateOutputProperty(nullptr, targetName, property);
	}

	static float RegionHash(const void *context, std::wstring_view targetName, std::wstring_view iniNamespace,
		const migoto::BufferHashQuery &query, const DrawCallParameters *call)
	{
		auto *inputs = context ? static_cast<const DX12PresentProgram *>(context)->inputs : nullptr;
		return DX12EvaluateBufferRegionOrSpatialHash(inputs ? inputs->Device() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, query, call);
	}

	static float TargetTextureFilter(void *context, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly)
	{
		auto *inputs = context ? static_cast<const DX12PresentProgram *>(context)->inputs : nullptr;
		const DrawCallParameters emptyCall{};
		return DX12EvaluateTargetTextureFilter(inputs ? inputs->Device() : nullptr, nullptr, nullptr, nullptr,
			targetName, iniNamespace, emptyCall, candidateOnly);
	}

private:
	DX12PresentProgram &program;
	const DX12PresentCall &bindings;
	IDXGISwapChain *chain;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
};

namespace {
// The load and frame callbacks serialize access to the VM and its list-local variables.
std::shared_ptr<DX12PresentProgram> presentProgram;
std::atomic<bool> hasPresentProgram = false;
std::atomic<bool> hasPresentPost = false;
std::atomic<bool> presentFirstSampleDone = false;
std::atomic<bool> hasDrawTriggeredPresentPresets = false;

bool ExtractPureConditionVars(const Bunny::CommandListAction &action,
	const std::unordered_set<std::wstring> &localNames,
	std::vector<DX12PresentPureVarRef> &readsOut,
	bool &isConditionExpr)
{
	isConditionExpr = false;
	const std::wstring line = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(
		action.rawLine.empty() ? action.key : action.rawLine));
	if (line == L"else" || line == L"endif")
		return true;
	size_t exprStart = 0;
	if (line.starts_with(L"if "))
		exprStart = 3;
	else if (line.starts_with(L"elif "))
		exprStart = 5;
	else if (line.starts_with(L"else if "))
		exprStart = 8;
	else
		return false;
	isConditionExpr = true;
	const std::wstring_view expr(line.data() + exprStart, line.size() - exprStart);
	size_t pos = 0;
	bool expectOperand = true;
	while (pos < expr.size()) {
		while (pos < expr.size() && (expr[pos] == L' ' || expr[pos] == L'\t'))
			++pos;
		if (pos >= expr.size())
			break;
		const wchar_t c = expr[pos];
		if (c == L'(') {
			if (!expectOperand)
				return false;
			++pos;
			continue;
		}
		if (c == L')') {
			if (expectOperand)
				return false;
			++pos;
			continue;
		}
		if (c == L'&' || c == L'|') {
			if (expectOperand || pos + 1 >= expr.size() || expr[pos + 1] != c)
				return false;
			pos += 2;
			expectOperand = true;
			continue;
		}
		if (c == L'!') {
			if (pos + 1 < expr.size() && expr[pos + 1] == L'=') {
				if (expectOperand || (pos + 2 < expr.size() && expr[pos + 2] == L'='))
					return false;
				pos += 2;
				expectOperand = true;
				continue;
			}
			if (!expectOperand)
				return false;
			++pos;
			continue;
		}
		if (c == L'=') {
			if (expectOperand || pos + 1 >= expr.size() || expr[pos + 1] != L'=' ||
				(pos + 2 < expr.size() && expr[pos + 2] == L'='))
				return false;
			pos += 2;
			expectOperand = true;
			continue;
		}
		if (c == L'<' || c == L'>') {
			if (expectOperand || (pos + 1 < expr.size() && expr[pos + 1] == c))
				return false;
			pos += (pos + 1 < expr.size() && expr[pos + 1] == L'=') ? 2 : 1;
			expectOperand = true;
			continue;
		}
		if (c == L'$') {
			if (!expectOperand)
				return false;
			const size_t end = migoto::VariableTokenEnd(expr, pos + 1, true);
			if (end <= pos + 1)
				return false;
			if (end < expr.size() && (expr[end] == L'[' || (expr[end] == L'-' && end + 1 < expr.size() && expr[end + 1] == L'>')))
				return false;
			std::wstring varName(expr.substr(pos, end - pos));
			std::wstring qualified;
			if (varName.size() > 1 && varName[1] != L'\\' && !action.iniNamespace.empty())
				qualified = migoto::NamespacedVariable(varName, action.iniNamespace);
			if (localNames.contains(varName) || (!qualified.empty() && localNames.contains(qualified)))
				return false;
			readsOut.push_back({std::move(varName), std::move(qualified)});
			pos = end;
			expectOperand = false;
			continue;
		}
		if (expectOperand && (c == L'+' || c == L'-' || (c >= L'0' && c <= L'9') || c == L'.')) {
			size_t p = pos;
			if (c == L'+' || c == L'-') {
				++p;
				while (p < expr.size() && (expr[p] == L' ' || expr[p] == L'\t'))
					++p;
			}
			bool hasDigit = false;
			bool hasDot = false;
			while (p < expr.size()) {
				const wchar_t d = expr[p];
				if (d >= L'0' && d <= L'9') {
					hasDigit = true;
					++p;
				} else if (d == L'.' && !hasDot) {
					hasDot = true;
					++p;
				} else {
					break;
				}
			}
			if (!hasDigit)
				return false;
			if (p < expr.size() && (iswalnum(expr[p]) || expr[p] == L'_' || expr[p] == L'$' || expr[p] == L'.'))
				return false;
			pos = p;
			expectOperand = false;
			continue;
		}
		return false;
	}
	return !expectOperand;
}

std::vector<DX12PresentPureVarSegment> BuildPureVarSegments(
	const std::vector<Bunny::CommandListAction> &actions,
	const DX12InterpretedTextureActionsPlan &plan)
{
	using Kind = Bunny::CommandListActionKind;
	constexpr size_t kMinPureSegmentActions = 8;
	std::vector<DX12PresentPureVarSegment> segments;
	if (actions.size() < kMinPureSegmentActions)
		return segments;

	std::unordered_set<std::wstring> localNames;
	for (const auto &action : actions) {
		if (action.kind == Kind::LocalVariableAssignment) {
			const auto name = MigotoCommandVmUtils::ExtractVariableName(action.key);
			if (!name.empty()) {
				localNames.insert(name);
				if (name.size() > 1 && name[1] != L'\\' && !action.iniNamespace.empty())
					localNames.insert(migoto::NamespacedVariable(name, action.iniNamespace));
			}
		}
	}

	auto classifyControlFlow = [](const Bunny::CommandListAction &action) -> int {
		const std::wstring line = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(
			action.rawLine.empty() ? action.key : action.rawLine));
		if (line.starts_with(L"if "))
			return 1;
		if (line == L"endif")
			return -1;
		if (line == L"else" || line.starts_with(L"elif ") || line.starts_with(L"else if "))
			return 0;
		return -2;
	};

	bool spanOpen = false;
	size_t spanStart = 0;
	size_t spanEnd = 0;
	std::vector<DX12PresentPureVarRef> spanReads;
	std::vector<DX12PresentPureVarRef> spanWrites;

	auto flushSpan = [&] {
		if (spanOpen && spanEnd > spanStart && (spanEnd - spanStart) >= kMinPureSegmentActions) {
			DX12PresentPureVarSegment seg;
			seg.startIndex = spanStart;
			seg.endIndex = spanEnd;
			std::sort(spanReads.begin(), spanReads.end());
			spanReads.erase(std::unique(spanReads.begin(), spanReads.end()), spanReads.end());
			std::sort(spanWrites.begin(), spanWrites.end());
			spanWrites.erase(std::unique(spanWrites.begin(), spanWrites.end()), spanWrites.end());
			seg.readVars = std::move(spanReads);
			seg.writeVars = std::move(spanWrites);
			segments.push_back(std::move(seg));
		}
		spanOpen = false;
		spanReads.clear();
		spanWrites.clear();
	};

	size_t i = 0;
	while (i < actions.size()) {
		const size_t unitStart = i;
		size_t unitEnd = i + 1;
		bool balanced = true;
		if (actions[i].kind == Kind::ControlFlow) {
			const int cf = classifyControlFlow(actions[i]);
			if (cf != 1) {
				flushSpan();
				++i;
				continue;
			}
			int depth = 1;
			size_t j = i + 1;
			while (j < actions.size() && depth > 0) {
				if (actions[j].kind == Kind::ControlFlow) {
					const int c = classifyControlFlow(actions[j]);
					if (c == -2) {
						balanced = false;
						break;
					}
					depth += c;
				}
				++j;
			}
			if (!balanced || depth != 0) {
				flushSpan();
				break;
			}
			unitEnd = j;
		}

		bool unitPure = true;
		std::vector<DX12PresentPureVarRef> unitReads;
		std::vector<DX12PresentPureVarRef> unitWrites;
		for (size_t k = unitStart; k < unitEnd; ++k) {
			const auto &action = actions[k];
			if (action.branchLocalSlot != 0) {
				unitPure = false;
				break;
			}
			if (action.kind == Kind::ControlFlow) {
				if (k >= plan.conditions.size() || !plan.conditions[k]) {
					unitPure = false;
					break;
				}
				bool isCondExpr = false;
				if (!ExtractPureConditionVars(action, localNames, unitReads, isCondExpr)) {
					unitPure = false;
					break;
				}
				if (isCondExpr && !plan.conditions[k]->HasTypedExpression()) {
					unitPure = false;
					break;
				}
			} else if (action.kind == Kind::VariableAssignment) {
				if (k >= plan.assignments.size() || !plan.assignments[k]) {
					unitPure = false;
					break;
				}
				const auto &assign = *plan.assignments[k];
				if (localNames.contains(assign.name) ||
					(!assign.qualifiedName.empty() && localNames.contains(assign.qualifiedName))) {
					unitPure = false;
					break;
				}
				unitWrites.push_back({assign.name, assign.qualifiedName});
				if (!assign.literal) {
					if (assign.rhsName.empty() || localNames.contains(assign.rhsName) ||
						(!assign.rhsQualifiedName.empty() && localNames.contains(assign.rhsQualifiedName))) {
						unitPure = false;
						break;
					}
					unitReads.push_back({assign.rhsName, assign.rhsQualifiedName});
				}
			} else {
				unitPure = false;
				break;
			}
		}

		if (unitPure) {
			if (!spanOpen) {
				spanOpen = true;
				spanStart = unitStart;
			}
			spanEnd = unitEnd;
			spanReads.insert(spanReads.end(), std::make_move_iterator(unitReads.begin()), std::make_move_iterator(unitReads.end()));
			spanWrites.insert(spanWrites.end(), std::make_move_iterator(unitWrites.begin()), std::make_move_iterator(unitWrites.end()));
		} else {
			flushSpan();
		}
		i = unitEnd;
	}
	flushSpan();
	return segments;
}

bool AreLocalScopesEmpty(const MigotoCommandVmUtils::State &vm)
{
	for (const auto &scope : vm.localScopes) {
		if (!scope.empty())
			return false;
	}
	return true;
}

struct DX12PresentPreparedRunner {
	DX12PresentProgram &program;

	struct Bound {
		const DX12InterpretedTextureActionsPlan *plan = nullptr;
		std::vector<DX12PresentPureVarSegment> *segments = nullptr;
		size_t nextSegIdx = 0;
		DX12PresentPureVarSegment *recordingSeg = nullptr;
		const MigotoCommandVmUtils::FastGlobalTable *recordingFt = nullptr;

		Bound() = default;
		Bound(const Bound &) = delete;
		Bound &operator=(const Bound &) = delete;
		Bound(Bound &&other) noexcept
			: plan(other.plan), segments(other.segments), nextSegIdx(other.nextSegIdx),
			  recordingSeg(std::exchange(other.recordingSeg, nullptr)),
			  recordingFt(std::exchange(other.recordingFt, nullptr)) {}
		~Bound() { FinishRecording(); }

		void FinishRecording()
		{
			if (!recordingSeg)
				return;
			if (recordingFt && MigotoCommandVmUtils::GetThreadFastTable() == recordingFt)
				recordingSeg->CaptureWrites(*recordingFt);
			recordingSeg = nullptr;
			recordingFt = nullptr;
		}

		bool operator()(MigotoCommandVmUtils::State &vm, size_t &index, const Bunny::CommandListAction &action)
		{
			if (recordingSeg && index >= recordingSeg->endIndex)
				FinishRecording();
			if (segments && nextSegIdx < segments->size()) {
				while (nextSegIdx < segments->size() && (*segments)[nextSegIdx].startIndex < index)
					++nextSegIdx;
				if (nextSegIdx < segments->size() && index == (*segments)[nextSegIdx].startIndex &&
					vm.branches.empty() && AreLocalScopesEmpty(vm)) {
					auto &seg = (*segments)[nextSegIdx];
					if (const auto *ft = MigotoCommandVmUtils::GetThreadFastTable()) {
						if (seg.fastRevision != ft->revision)
							seg.Resolve(*ft);
						if (seg.resolvable) {
							if (seg.initialized && seg.Matches(*ft)) {
								index = seg.endIndex - 1;
								++nextSegIdx;
								return true;
							}
							seg.CaptureReads(*ft);
							recordingSeg = &seg;
							recordingFt = ft;
						}
						++nextSegIdx;
					}
				}
			}
			if (!plan)
				return false;
			if (action.kind == Bunny::CommandListActionKind::ControlFlow) {
				if (index < plan->conditions.size() && plan->conditions[index]) {
					plan->conditions[index]->Apply(vm, action.iniNamespace, true);
					if (!vm.Active() && index < plan->inactiveBranchTargets.size() &&
						plan->inactiveBranchTargets[index] > index)
						index = plan->inactiveBranchTargets[index] - 1;
					return true;
				}
				return false;
			}
			if (action.kind == Bunny::CommandListActionKind::VariableAssignment &&
				index < plan->assignments.size() && plan->assignments[index]) {
				if (vm.Active())
					plan->assignments[index]->Apply(vm, action.iniNamespace);
				return true;
			}
			return false;
		}
	};

	Bound Bind(const Bunny::CpuCommandList &commands, bool post) const
	{
		Bound bound;
		const auto it = program.variablePlans.find(&commands);
		if (it != program.variablePlans.end()) {
			auto &phase = post ? it->second.second : it->second.first;
			bound.plan = &phase.plan;
			if (!post && !phase.pureSegments.empty())
				bound.segments = &phase.pureSegments;
		}
		return bound;
	}
};

bool StandaloneElement(const Bunny::DX12CustomShaderElementSpec &spec, bool hasDepthBinding)
{
	if (spec.IsComputeOnly(true))
		return true;
	if (spec.callerGraphics || !spec.hasStage[0] || !_wcsicmp(spec.stageFiles[0].c_str(), L"null"))
		return false;
	const bool hasPs = spec.hasStage[4] && _wcsicmp(spec.stageFiles[4].c_str(), L"null");
	const bool hasSo = spec.HasStreamOutputConfig();
	return hasPs || hasSo || hasDepthBinding;
}

bool NeedsGameInputLayout(const Bunny::DX12CustomShaderElementSpec &spec)
{
	const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(spec.stageFiles[0], spec.sourceDir, L"");
	const auto shader = Bunny::DX12CustomShaderCompile::CompileStage(path, 0, nullptr, spec.compileFlags);
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	D3D12_SHADER_DESC desc{};
	if (!shader || FAILED(Bunny::DX12CustomShaderCompile::Reflect(shader.data, shader.size, &reflection)) ||
		FAILED(reflection->GetDesc(&desc)))
		return true;
	for (UINT i = 0; i < desc.InputParameters; ++i) {
		D3D12_SIGNATURE_PARAMETER_DESC input{};
		if (FAILED(reflection->GetInputParameterDesc(i, &input)) ||
			(input.SystemValueType != D3D_NAME_VERTEX_ID && input.SystemValueType != D3D_NAME_INSTANCE_ID))
			return true;
	}
	return false;
}

bool IsPresentDraw(Bunny::CommandListActionKind kind)
{
	using Kind = Bunny::CommandListActionKind;
	return kind == Kind::Draw || kind == Kind::DrawAuto || kind == Kind::DrawAutoStreamOut ||
		kind == Kind::DrawIndexed || kind == Kind::DrawIndexedAuto ||
		kind == Kind::DrawIndexedInstancedAuto || Bunny::IsIndirectGraphicsDraw(kind);
}

std::optional<DX12GraphicsTextureSource> ParsePresentPixelTextureSlotReference(
	const Bunny::CommandListAction &action, int iniParamsRegister)
{
	if (action.poolReference || action.preparedResourceReference)
		return std::nullopt;
	const auto source = DX12GraphicsTextureSource::Parse(action.value);
	if (!source || !source->resource.empty() ||
		source->operation != DX12GraphicsTextureSource::Operation::Reference ||
		source->target.HasDynamicTarget() ||
		source->target.kind != Bunny::CommandListTargetKind::ShaderResource ||
		source->target.stage != Bunny::CommandListShaderStage::Pixel ||
		source->target.slot >= Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount ||
		source->target.slot == static_cast<UINT>(iniParamsRegister))
		return std::nullopt;
	constexpr uint32_t kAllowedOptions =
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::Reference) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::UnlessNull) |
		static_cast<uint32_t>(Bunny::ResourceCopyOptionFlags::Mono);
	if ((static_cast<uint32_t>(source->options) & ~kAllowedOptions) != 0)
		return std::nullopt;
	return source;
}

bool CanRunAtPresent(const Bunny::CommandListAction &action, bool element, int iniParamsRegister)
{
	using Kind = Bunny::CommandListActionKind;
	switch (action.kind) {
	case Kind::SignalPreset:
	case Kind::ControlFlow:
	case Kind::HandlingAbort:
	case Kind::AnalyseOptions:
	case Kind::ResetPerFrameLimit:
	case Kind::VariableAssignment:
	case Kind::LocalVariableAssignment:
	case Kind::SetShaderConstant:
	case Kind::SetCommandListProxy:
	case Kind::SetFilterReference:
	case Kind::DrawOverlay:
	case Kind::UpscalingSwitchBb:
	case Kind::ClearUav:
	case Kind::StoreBufferFloat:
	case Kind::DumpResource:
	case Kind::SnapshotOriginalTextures:
	case Kind::RestoreOriginalTextures:
		return true;
	case Kind::CheckTextureOverride:
		return action.target.kind == Bunny::CommandListTargetKind::BackBuffer ||
			action.target.kind == Bunny::CommandListTargetKind::CursorMask ||
			action.target.kind == Bunny::CommandListTargetKind::CursorColor ||
			action.target.kind == Bunny::CommandListTargetKind::IniParams ||
			action.target.kind == Bunny::CommandListTargetKind::NamedResource ||
			action.target.kind == Bunny::CommandListTargetKind::PoolRange;
	case Kind::Run:
		return !action.batchDraws;
	case Kind::ResourceAssignment:
		if (action.sourceTarget && action.sourceTarget->kind == Bunny::CommandListTargetKind::BackBuffer)
			return true;
		if (action.poolReference && !action.sourceTarget)
			return true;
		if (action.preparedResourceReference)
			return true;
		if (action.bufferRegion && !action.sourceTarget)
			return true;
		if (const auto source = DX12GraphicsTextureSource::Parse(action.value)) {
			if (!source->resource.empty() || source->target.kind == Bunny::CommandListTargetKind::BackBuffer)
				return true;
		}
		return ParsePresentPixelTextureSlotReference(action, iniParamsRegister).has_value();
	case Kind::SetVertexBuffer:
		return !action.target.HasDynamicTarget() && !action.sourceTarget &&
			action.target.slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
			(action.poolReference || DX12IsNamedGraphicsBinding(action));
	case Kind::SetIndexBuffer:
		return !action.sourceTarget && (action.poolReference || DX12IsNamedGraphicsBinding(action));
	case Kind::SetShaderResource: {
		if (action.target.stage == Bunny::CommandListShaderStage::Compute)
			return element;
		if (action.target.HasDynamicTarget() || action.bufferRegion ||
			action.target.slot >= Bunny::DX12CustomShaderPipelineAssembler::kTableRegisterCount ||
			action.target.slot == static_cast<UINT>(iniParamsRegister))
			return false;
		if (action.poolReference)
			return true;
		if (action.sourceTarget) {
			if (action.sourceTarget->kind != Bunny::CommandListTargetKind::BackBuffer || action.sourceCopy)
				return false;
			const auto src = Bunny::IniDocumentText::ToLower(
				Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource));
			return src == L"bb" || src == L"r_bb" || src == L"f_bb";
		}
		return DX12IsNamedGraphicsBinding(action);
	}
	case Kind::SetConstantBuffer:
		if (action.target.stage == Bunny::CommandListShaderStage::Compute)
			return element;
		return !action.target.HasDynamicTarget() && !action.sourceTarget &&
			action.target.slot < 14 && (action.poolReference || DX12IsNamedGraphicsBinding(action));
	case Kind::SetUnorderedAccessView:
		if (action.target.stage == Bunny::CommandListShaderStage::Compute)
			return element;
		return !action.target.HasDynamicTarget() && !action.sourceTarget &&
			action.target.stage == Bunny::CommandListShaderStage::Pixel &&
			action.target.slot < 8 && (action.poolReference || DX12IsNamedGraphicsBinding(action));
	case Kind::SetStreamOutput:
		return !action.target.HasDynamicTarget() && !action.sourceTarget &&
			action.target.slot < D3D12_SO_BUFFER_SLOT_COUNT &&
			(action.poolReference || DX12IsNamedGraphicsBinding(action));
	case Kind::SetShader:
		return element;
	case Kind::Dispatch:
	case Kind::DispatchIndirect:
		return element;
	case Kind::SetRenderTarget:
	case Kind::SetDepthStencil:
	case Kind::SetRenderState:
		if (action.key == L"od" || (action.key.size() == 2 && action.key.front() == L'o' && iswdigit(action.key[1]))) {
			Bunny::ResourceCopyOptionFlags copyFlags = Bunny::ResourceCopyOptionFlags::None;
			const auto stripped = Bunny::IniDocumentText::ToLower(
				Bunny::IniDocumentText::Trim(
					Bunny::MigotoCommandListParserText::StripCopyOptions(action.value, copyFlags)));
			if (stripped == L"bb" || stripped == L"r_bb" || stripped == L"f_bb")
				return action.key == L"o0";
			return action.poolReference || stripped == L"null" || DX12IsNamedGraphicsBinding(action);
		}
		return element;
	case Kind::DrawInstancedIndirect:
	case Kind::DrawIndexedInstancedIndirect:
	case Kind::Draw:
	case Kind::DrawAuto:
	case Kind::DrawAutoStreamOut:
	case Kind::DrawIndexed:
	case Kind::DrawIndexedAuto:
	case Kind::DrawIndexedInstancedAuto:
		return element;
	default:
		return false;
	}
}

std::wstring ResolvePresentBinding(const std::wstring &resource)
{
	auto name = gResourceAliases.Resolve(Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(resource));
	if (!_wcsicmp(name.c_str(), L"null"))
		name.clear();
	return name;
}

template<typename T>
void BindPresentSlot(std::vector<std::pair<UINT, T>> &slots, UINT slot, T value)
{
	auto found = std::find_if(slots.begin(), slots.end(), [slot](const auto &item) { return item.first == slot; });
	if (value == T{}) {
		if (found != slots.end())
			slots.erase(found);
	} else if (found == slots.end()) {
		slots.emplace_back(slot, std::move(value));
	} else {
		found->second = std::move(value);
	}
}
// Calculate which IA slots must already be owned when a phase starts. Slot
// writes persist through calls and explicit null bindings. An abort exits the
// whole phase; native Present still starts post after an aborted pre.
using IaSlots = std::optional<UINT64>;

void IntersectExits(IaSlots &allPaths, IaSlots path)
{
	if (path)
		allPaths = allPaths ? *allPaths & *path : *path;
}

struct PresentIaFlow {
	UINT64 readsBeforeWrite = 0;
	IaSlots normal = 0, aborted;

	void Append(const PresentIaFlow &next)
	{
		if (!normal)
			return;
		readsBeforeWrite |= next.readsBeforeWrite & ~*normal;
		if (next.aborted)
			IntersectExits(aborted, *normal | *next.aborted);
		normal = next.normal ? IaSlots(*normal | *next.normal) : std::nullopt;
	}

	void Merge(const PresentIaFlow &other)
	{
		readsBeforeWrite |= other.readsBeforeWrite;
		IntersectExits(normal, other.normal);
		IntersectExits(aborted, other.aborted);
	}
};

struct PresentIaBranch {
	PresentIaFlow prefix;
	PresentIaFlow alternatives{0, std::nullopt, std::nullopt};
	bool hasElse = false;
};

class PresentIaAnalysis {
public:
	using Reads = std::unordered_map<const Bunny::CommandListAction *, UINT64>;

	static Reads CollectReads(const Bunny::CpuCommandLists &lists)
	{
		Reads reads;
		for (const auto &[name, list] : lists) {
			for (const auto *phase : {&list.pre, &list.post}) {
				for (const auto &action : *phase) {
					UINT64 slots = 0;
					Dx12CommandBindingProperties(action, &slots);
					if (slots)
						reads.emplace(&action, slots);
				}
			}
		}
		return reads;
	}

	PresentIaAnalysis(const Bunny::CpuCommandLists &lists, const Bunny::CommandFrameLimits *limits, const Reads &reads,
		const std::unordered_set<std::wstring> &proxyDestinations)
		: lists(lists), limits(limits), reads(reads), proxyDestinations(proxyDestinations) {}

	bool IsSelfContained()
	{
		auto pre = Phase(L"present", false, 0);
		IntersectExits(pre.normal, pre.aborted);
		pre.Append(Phase(L"present", true, 0));
		return valid && !pre.readsBeforeWrite;
	}

private:
	const Bunny::CpuCommandLists &lists;
	const Bunny::CommandFrameLimits *limits;
	const Reads &reads;
	const std::unordered_set<std::wstring> &proxyDestinations;
	// A list can be reached from several parents. Analyze each phase at most
	// once per call depth. Recursive graphs retain the game recording path.
	std::unordered_map<const Bunny::CpuCommandList *, std::unordered_map<unsigned, PresentIaFlow>> cache;
	std::unordered_set<const Bunny::CpuCommandList *> active;
	bool valid = true;

	PresentIaFlow Phase(const std::wstring &name, bool post, unsigned depth)
	{
		using Kind = Bunny::CommandListActionKind;
		const auto listIt = lists.find(name);
		if (listIt == lists.end())
			return {};
		const auto &list = listIt->second;
		const auto &actions = post ? list.post : list.pre;
		if (actions.empty() || !valid)
			return {};
		if (depth > Bunny::MaxCommandListDepth || active.contains(&list)) {
			valid = false;
			return {};
		}
		auto &phases = cache[&list];
		const unsigned key = 2 * depth + static_cast<unsigned>(post);
		if (const auto it = phases.find(key); it != phases.end())
			return it->second;
		active.insert(&list);
		std::vector<PresentIaBranch> branches;
		PresentIaFlow flow;
		for (const auto &action : actions) {
			const auto found = reads.find(&action);
			PresentIaFlow step;
			if (found != reads.end())
				step.readsBeforeWrite = found->second;
			if (action.kind == Kind::ControlFlow) {
				if (action.key.starts_with(L"if ")) {
					flow.Append(step);
					branches.push_back({flow});
					flow = {};
				} else if (!branches.empty()) {
					auto &branch = branches.back();
					branch.alternatives.Merge(flow);
					if (action.key == L"endif") {
						if (!branch.hasElse)
							branch.alternatives.Merge({});
						flow = branch.prefix;
						flow.Append(branch.alternatives);
						branches.pop_back();
					} else {
						branch.hasElse |= action.key == L"else";
						flow = step;
					}
				}
				continue;
			}
			if (action.kind == Kind::HandlingAbort) {
				step.normal.reset();
				step.aborted = 0;
			} else if (action.kind == Kind::SetIndexBuffer) {
				step.normal = DX12ActiveIaState::IndexPropertyBit;
			} else if (action.kind == Kind::SetVertexBuffer) {
				step.normal = UINT64{1} << action.target.slot;
			} else if (action.kind == Kind::Run && flow.normal) {
				const auto child = Bunny::IniDocumentText::ToLower(action.commandList);
				if (proxyDestinations.contains(child)) {
					valid = false;
					return {};
				}
				const bool shader = Bunny::IsCpuCustomShader(child);
				bool childPost = post;
				migoto::RunExplicitCommandListPhases(shader || action.key != L"run", childPost, [&] {
					if (step.normal)
						step.Append(Phase(child, childPost, depth + 1));
				});
				if (shader && Bunny::FindCommandFrameLimit(limits, child))
					step.Merge({}); // A shader over its quota executes neither phase.
			}
			flow.Append(step);
		}
		valid &= branches.empty();
		active.erase(&list);
		phases.emplace(key, flow);
		return flow;
	}
};

} // namespace

std::shared_ptr<DX12PresentProgram> BuildDx12PresentProgram(const Bunny::IniDocument &ini, const DX12CustomShaderElementMap &elements,
	std::shared_ptr<const Bunny::CommandFrameLimits> frameLimits, int iniParamsRegister, bool &hasElementPresets, bool &readsGameIa)
{
	hasElementPresets = false;
	readsGameIa = false;
	auto lists = Bunny::CompileCpuCommandLists(ini, {L"Present"}, true);
	const auto root = lists.find(L"present");
	if (root == lists.end() || (root->second.pre.empty() && root->second.post.empty()))
		return {};
	const auto iaReads = PresentIaAnalysis::CollectReads(lists);
	readsGameIa = !iaReads.empty(); // Any early fallback can still reach explicit post calls.
	// The first game draw can arrive concurrently with Present. Choose the
	// sampling point from the reachable configuration, never a racy queue probe.
	hasElementPresets = std::ranges::any_of(elements, [&](const auto &item) {
		return item.second.deferredPresetBody && lists.contains(Bunny::IniDocumentText::ToLower(item.first));
	});
	auto program = std::make_shared<DX12PresentProgram>();
	bool hasAnyDepthBinding = false;
	for (const auto &[listName, body] : lists) {
		for (const auto *actions : {&body.pre, &body.post}) {
			for (const auto &action : *actions) {
				if ((action.kind == Bunny::CommandListActionKind::SetDepthStencil ||
					 (action.kind == Bunny::CommandListActionKind::SetRenderState && action.key == L"od")) &&
					_wcsicmp(action.value.c_str(), L"null") != 0) {
					hasAnyDepthBinding = true;
					break;
				}
			}
			if (hasAnyDepthBinding)
				break;
		}
		if (hasAnyDepthBinding)
			break;
	}
	for (const auto &[name, spec] : elements) {
		const auto key = Bunny::IniDocumentText::ToLower(name);
		if (lists.contains(key)) {
			if (!StandaloneElement(spec, hasAnyDepthBinding)) {
				DX12_LOG("DX12PresentProgram", "event=rejected reason=not_standalone element=%S", name.c_str());
				return {};
			}
			program->elements.emplace(key, spec);
		}
	}
	using Kind = Bunny::CommandListActionKind;
	bool hasVertexBindings = false;
	bool hasVertexBinding0 = false;
	bool hasAutoVertexDraw = false;
	bool hasIndexBinding = false;
	bool hasIndexedDraw = false;
	for (const auto &[name, body] : lists) {
		const bool element = program->elements.contains(name);
		bool draws = false;
		for (const auto *actions : {&body.pre, &body.post}) {
			for (const auto &action : *actions) {
				if (action.kind == Kind::Run &&
					!lists.contains(Bunny::IniDocumentText::ToLower(action.commandList))) {
					DX12_LOG_WARNING("DX12PresentProgram", "event=ignored_missing_run list=%S target=%S",
						name.c_str(), action.commandList.c_str());
					DX12OverlayStatusState::SetWarning(
						(L"Unrecognized command list in [" + body.sectionName + L"]: " + action.commandList).c_str());
					continue;
				}
				if (program->elements.empty() && (action.kind == Kind::SetShaderResource ||
					action.kind == Kind::SetIndexBuffer || action.kind == Kind::SetVertexBuffer ||
					(action.kind == Kind::ResourceAssignment &&
						ParsePresentPixelTextureSlotReference(action, iniParamsRegister).has_value()))) {
					DX12_LOG("DX12PresentProgram", "event=rejected reason=no_elements_gpu_action list=%S key=%S val=%S", name.c_str(), action.key.c_str(), action.value.c_str());
					return {};
				}
				if (!CanRunAtPresent(action, element, iniParamsRegister)) {
					DX12_LOG("DX12PresentProgram", "event=rejected reason=cannot_run_at_present list=%S element=%d kind=%d key=%S val=%S",
						name.c_str(), element ? 1 : 0, static_cast<int>(action.kind), action.key.c_str(), action.value.c_str());
					return {};
				}
				if (action.kind == Kind::SetVertexBuffer) {
					hasVertexBindings = true;
					hasVertexBinding0 |= action.target.slot == 0;
				}
				hasAutoVertexDraw |= action.kind == Kind::DrawAuto || action.kind == Kind::DrawAutoStreamOut;
				hasIndexBinding |= action.kind == Kind::SetIndexBuffer;
				hasIndexedDraw |= action.kind == Kind::DrawIndexed ||
					action.kind == Kind::DrawIndexedAuto ||
					action.kind == Kind::DrawIndexedInstancedAuto ||
					action.kind == Kind::DrawIndexedInstancedIndirect;
				draws |= IsPresentDraw(action.kind) ||
					action.kind == Kind::Dispatch || action.kind == Kind::DispatchIndirect;
			}
		}
		// Preserve the historical implicit quad path for elements with no explicit draw.
		if (element && !draws) {
			DX12_LOG("DX12PresentProgram", "event=rejected reason=element_no_draw list=%S", name.c_str());
			return {};
		}
	}
	// Counts derived from a game binding need the original recording context.
	if ((hasIndexedDraw && !hasIndexBinding) || (hasAutoVertexDraw && !hasVertexBinding0)) {
		DX12_LOG("DX12PresentProgram", "event=rejected reason=missing_ia_binding indexed=%d hasIb=%d auto=%d hasVb0=%d",
			hasIndexedDraw ? 1 : 0, hasIndexBinding ? 1 : 0, hasAutoVertexDraw ? 1 : 0, hasVertexBinding0 ? 1 : 0);
		return {};
	}
	if (hasVertexBindings && std::any_of(program->elements.begin(), program->elements.end(),
		[](const auto &entry) { return !entry.second.IsComputeOnly(true) && NeedsGameInputLayout(entry.second); })) {
		DX12_LOG("DX12PresentProgram", "event=rejected reason=needs_game_input_layout");
		return {};
	}
	if (!iaReads.empty()) {
		const auto proxyGraph = Bunny::CollectCommandListProxyGraph(ini);
		if (!PresentIaAnalysis(lists, frameLimits.get(), iaReads, proxyGraph.destinations).IsSelfContained()) {
			DX12_LOG("DX12PresentProgram", "event=rejected reason=ia_reads_not_self_contained count=%zu", iaReads.size());
			return {};
		}
		for (auto &[name, list] : lists) {
			list.vm.resourceContext = program.get();
			list.vm.iaProperty = DX12PresentInputs::IaProperty;
		}
	}
	readsGameIa = false;
	for (auto &[name, list] : lists) {
		list.vm.resourceContext = program.get();
		list.vm.drawContext = program.get();
		list.vm.resourceDeclared = DX12NamedResourceDeclared;
		list.vm.resourceProperty = DX12PresentInputs::ResourceProperty;
		list.vm.hammingDistance = DX12PresentInputs::HammingDistance;
		list.vm.targetIdentity = DX12PresentInputs::TargetIdentity;
		list.vm.outputProperty = DX12PresentInputs::OutputProperty;
		list.vm.regionHash = DX12PresentInputs::RegionHash;
		list.vm.targetTextureFilter = DX12PresentInputs::TargetTextureFilter;
		list.vm.targetPoolIndex = DX12EvaluateTargetPoolIndex;
	}
	program->iniParamsRegister = iniParamsRegister;
	program->frameLimits = std::move(frameLimits);
	program->lists = std::move(lists);
	for (const auto &[name, body] : program->lists) {
		if (!body.post.empty())
			program->hasPost = true;
		auto prePlan = BuildDx12InterpretedTextureActionsPlan(body.pre, false);
		auto postPlan = BuildDx12InterpretedTextureActionsPlan(body.post, false);
		if (!prePlan.assignments.empty() || !postPlan.assignments.empty() ||
			!prePlan.conditions.empty() || !postPlan.conditions.empty()) {
			DX12PresentPhasePlan prePhase;
			prePhase.pureSegments = BuildPureVarSegments(body.pre, prePlan);
			prePhase.plan = std::move(prePlan);
			DX12PresentPhasePlan postPhase;
			postPhase.plan = std::move(postPlan);
			program->variablePlans.emplace(&body, std::make_pair(std::move(prePhase), std::move(postPhase)));
		}
	}
	return program;
}

bool DX12ModHasDrawTriggeredPresentPresets()
{
	return hasDrawTriggeredPresentPresets.load(std::memory_order_acquire);
}

void PublishDx12PresentProgram(std::shared_ptr<DX12PresentProgram> program, bool hasElementPresets)
{
	hasDrawTriggeredPresentPresets.store(!program && hasElementPresets, std::memory_order_release);
	const bool post = program && program->hasPost;
	presentProgram = std::move(program);
	presentFirstSampleDone.store(false, std::memory_order_release);
	hasPresentPost.store(post, std::memory_order_release);
	hasPresentProgram.store(bool(presentProgram), std::memory_order_release);
}

bool DX12ModRunPresentPhase(IDXGISwapChain *swapChain, DX12PresentCall &call, bool post)
{
	if (!DX12RuntimeState::IsModsMasterEnabled() ||
		!hasPresentProgram.load(std::memory_order_acquire) ||
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModPresent))
		return false;
	if (post && !hasPresentPost.load(std::memory_order_acquire) &&
		presentFirstSampleDone.load(std::memory_order_acquire))
		return false;
	std::lock_guard lock(gKeyFrameMutex);
	if (!presentProgram)
		return false;
	auto &program = *presentProgram;
	const auto generation = DX12ModGetReloadGenerationFast();
	if (call.generation != generation) {
		call.pixelTextures.clear();
		call.bufferSrvSlots.clear();
		call.constantBuffers.clear();
		call.uavBuffers.clear();
		call.indexResource.clear();
		call.vertexBuffers.clear();
		call.renderTargets = {};
		call.renderTargetMask = 0;
		call.depthTarget.clear();
		call.hasDepthTarget = false;
		call.streamOutputs = {};
		call.streamOutputMask = 0;
		call.generation = generation;
	}
	if (!post || program.firstSample) {
		DX12VmFrameVariablesUtils::UpdateForSwapChain(swapChain, program.firstSample);
		program.firstSample = false;
		presentFirstSampleDone.store(true, std::memory_order_release);
	}
	if (post && !program.hasPost)
		return false;
	std::vector<DX12ModIaReplacement::CustomElementRecord> records;
	size_t totalRecordsQueued = 0;
	size_t totalRecordsFlushed = 0;
	const Bunny::DX12CustomShaderElementSpec *shader = nullptr;
	std::vector<std::shared_ptr<const Bunny::PresetCommand>> *elementSignals = nullptr;
	DX12ImmediatePresentGpuRunner gpu(swapChain, generation);
	const auto flushRecords = [&]() {
		if (records.empty())
			return;
		totalRecordsFlushed += records.size();
		gpu.Flush(true);
		DX12PresentOverlayCompose(swapChain, std::move(records), false);
		records.clear();
	};
	const auto runChild = [&](const Bunny::CommandListAction &action, bool childPost, const auto &run, MigotoCommandVmUtils::State &vm) {
		if (!Bunny::IsCpuCustomShader(action.commandList))
			return Bunny::RunNamedCpuChild{}(action, childPost, run, vm);
		const auto name = Bunny::IniDocumentText::ToLower(action.commandList);
		if (auto *limit = Bunny::FindCommandFrameLimit(program.frameLimits.get(), name); limit && !limit->Enter())
			return true;
		const auto found = program.elements.find(name);
		if (found != program.elements.end() && found->second.IsComputeOnly(true)) {
			flushRecords();
			const auto &csSpec = found->second;
			if (csSpec.hasStage[5] && _wcsicmp(csSpec.stageFiles[5].c_str(), L"null") != 0) {
				const auto path = Bunny::DX12CustomShaderCompile::ResolveStageFilePath(
					csSpec.stageFiles[5], csSpec.sourceDir, L"");
				if (!Bunny::DX12CustomShaderCompile::CompileStage(path, 5, nullptr, csSpec.compileFlags))
					return true;
			}
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				return exec->RunNamedRootBothPhases(action.commandList);
			return true;
		}
		const auto parent = std::exchange(shader, found == program.elements.end() ? nullptr : &found->second);
		std::vector<std::shared_ptr<const Bunny::PresetCommand>> signals;
		auto *parentSignals = std::exchange(elementSignals, shader ? &signals : nullptr);
		const auto firstDraw = records.size();
		const auto startQueued = totalRecordsQueued;
		const auto startFlushed = totalRecordsFlushed;
		const bool completed = run(false) && run(true);
		if (!signals.empty()) {
			if (totalRecordsQueued == startQueued) {
				for (const auto &cmd : signals)
					cmd->Run();
			} else if (totalRecordsFlushed > startFlushed) {
				if (records.empty()) {
					for (const auto &cmd : signals)
						cmd->Run();
				} else {
					for (auto &rec : records)
						rec.presetCommands.insert(rec.presetCommands.end(), signals.begin(), signals.end());
				}
			} else {
				for (size_t i = firstDraw; i < records.size(); ++i)
					records[i].presetCommands.insert(records[i].presetCommands.end(), signals.begin(), signals.end());
			}
		}
		elementSignals = parentSignals;
		shader = parent;
		return completed;
	};
	DX12PresentInputs inputs(program, call, swapChain);
	const auto resolvePresentBindingOrPool = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) -> std::wstring {
		if (action.poolReference) {
			std::wstring slotName;
			if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace, vm, generation, false, false, slotName))
				return ResolvePresentBinding(slotName);
			return {};
		}
		return ResolvePresentBinding(action.resource);
	};
	const auto apply = [&](MigotoCommandVmUtils::State &vm, const Bunny::CommandListAction &action) -> bool {
		using Kind = Bunny::CommandListActionKind;
		if (action.kind == Kind::SignalPreset && elementSignals) {
			if (action.presetCommand)
				elementSignals->push_back(action.presetCommand);
		} else if (action.kind == Kind::CheckTextureOverride) {
			if (auto *exec = gpu.EnsureExecutor(vm.call)) {
				const bool explicitBoth = action.phase != Bunny::CommandListActionPhase::Default;
				return exec->RunCheckTextureOverrideAction(action, 1, post, explicitBoth);
			}
		} else if (action.kind == Kind::ClearUav) {
			flushRecords();
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->ApplyUavClear(action, generation);
		} else if (action.kind == Kind::StoreBufferFloat) {
			flushRecords();
			gpu.Flush(true);
			if (ID3D12Device *dev = inputs.Device())
				DX12StoreBufferFloat(dev, nullptr, nullptr, generation, vm, action);
		} else if (action.kind == Kind::DumpResource) {
			if (DX12FrameAnalysisState::IsCapturing()) {
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					DX12DumpNamedResource(exec->mDevice, exec->mCommandList, exec->mComputeSession.get(), generation, action, &vm);
			}
		} else if (action.kind == Kind::SnapshotOriginalTextures) {
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->SnapshotOriginalTextures();
		} else if (action.kind == Kind::RestoreOriginalTextures) {
			if (auto *exec = gpu.EnsureExecutor(vm.call))
				exec->RestoreOriginalTextures();
		} else if (action.kind == Kind::SetShaderResource) {
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				flushRecords();
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
				return true;
			}
			std::wstring source = Bunny::DX12ResourceAliasStore::BindingNameWithoutRefPrefix(action.resource);
			std::shared_ptr<const DX12TextureView> view;
			bool boundBufferSrv = false;
			if (action.poolReference) {
				std::wstring slotName;
				if (DX12ResolveGeneralPoolSlotName(action.poolReference->source, action.iniNamespace, vm, generation, false, false, slotName)) {
					const auto name = gResourceAliases.Resolve(slotName);
					if (!name.empty()) {
						const auto texRes = DX12DrawTextureCaptureUtils::ReadNamedView(inputs.Device(), nullptr, nullptr, name, view);
						if (texRes == DX12NamedTextureResult::OtherResource) {
							BindPresentSlot(call.bufferSrvSlots, action.target.slot, name);
							BindPresentSlot(call.pixelTextures, action.target.slot, std::shared_ptr<const DX12TextureView>{});
							boundBufferSrv = true;
						} else if (texRes != DX12NamedTextureResult::Resolved) {
							view.reset();
						}
					}
				} else if (auto *exec = gpu.EnsureExecutor(vm.call)) {
					std::wstring label;
					exec->ReadPoolSingleTextureView(action.poolReference->source, action.iniNamespace, view, &label);
				}
			} else {
				const auto loweredSource = Bunny::IniDocumentText::ToLower(source);
				if (loweredSource == L"bb" || loweredSource == L"r_bb" || loweredSource == L"f_bb") {
					const DX12BackBufferSelect select =
						loweredSource == L"r_bb" ? DX12BackBufferSelect::Real :
						loweredSource == L"f_bb" ? DX12BackBufferSelect::Fake :
						DX12BackBufferSelect::Active;
					view = DX12DrawTextureCaptureUtils::ReadBackBuffer(inputs.Device(), nullptr, generation, false, select);
				} else {
					const auto name = gResourceAliases.Resolve(source);
					if (!name.empty()) {
						const auto texRes = DX12DrawTextureCaptureUtils::ReadNamedView(inputs.Device(), nullptr, nullptr, name, view);
						if (texRes == DX12NamedTextureResult::OtherResource) {
							BindPresentSlot(call.bufferSrvSlots, action.target.slot, name);
							BindPresentSlot(call.pixelTextures, action.target.slot, std::shared_ptr<const DX12TextureView>{});
							boundBufferSrv = true;
						} else if (texRes != DX12NamedTextureResult::Resolved) {
							view.reset();
						}
					}
				}
			}
			if (!boundBufferSrv && (view || !action.preserveSrvOnNull || !_wcsicmp(source.c_str(), L"null"))) {
				BindPresentSlot(call.bufferSrvSlots, action.target.slot, std::wstring{});
				BindPresentSlot(call.pixelTextures, action.target.slot, std::move(view));
			}
		} else if (action.kind == Kind::SetConstantBuffer) {
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				flushRecords();
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
			} else {
				BindPresentSlot(call.constantBuffers, action.target.slot, resolvePresentBindingOrPool(vm, action));
			}
		} else if (action.kind == Kind::SetUnorderedAccessView) {
			if (action.target.stage == Bunny::CommandListShaderStage::Compute) {
				flushRecords();
				if (auto *exec = gpu.EnsureExecutor(vm.call))
					exec->ApplyDescriptorTargetAction(action);
			} else {
				BindPresentSlot(call.uavBuffers, action.target.slot, resolvePresentBindingOrPool(vm, action));
			}
		} else if (action.kind == Kind::SetStreamOutput) {
			if (action.target.slot < D3D12_SO_BUFFER_SLOT_COUNT) {
				call.streamOutputs[action.target.slot] = resolvePresentBindingOrPool(vm, action);
				call.streamOutputMask |= (1u << action.target.slot);
			}
		} else if (action.kind == Kind::SetRenderTarget) {
			if (action.target.slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
				Bunny::ResourceCopyOptionFlags copyFlags = Bunny::ResourceCopyOptionFlags::None;
				const auto bareTarget = Bunny::IniDocumentText::ToLower(
					Bunny::IniDocumentText::Trim(
						Bunny::MigotoCommandListParserText::StripCopyOptions(action.value, copyFlags)));
				if (bareTarget == L"null" || bareTarget == L"r_bb" ||
					(bareTarget == L"bb" && !DX12DeviceConfig::BbIsUpscalingBb())) {
					call.renderTargets[action.target.slot].clear();
					call.renderTargetMask &= ~(1u << action.target.slot);
				} else if (bareTarget == L"f_bb" ||
					(bareTarget == L"bb" && DX12DeviceConfig::BbIsUpscalingBb())) {
					call.renderTargets[action.target.slot] = L"__dx12_fake_bb__";
					call.renderTargetMask |= (1u << action.target.slot);
				} else {
					auto resolvedRt = resolvePresentBindingOrPool(vm, action);
					if (resolvedRt.empty()) {
						call.renderTargets[action.target.slot].clear();
						call.renderTargetMask &= ~(1u << action.target.slot);
					} else {
						call.renderTargets[action.target.slot] = std::move(resolvedRt);
						call.renderTargetMask |= (1u << action.target.slot);
					}
				}
			}
		} else if (action.kind == Kind::SetDepthStencil) {
			auto resolvedDs = resolvePresentBindingOrPool(vm, action);
			if (resolvedDs.empty()) {
				call.depthTarget.clear();
				call.hasDepthTarget = false;
			} else {
				call.depthTarget = std::move(resolvedDs);
				call.hasDepthTarget = true;
			}
		} else if (action.kind == Kind::SetVertexBuffer) {
			BindPresentSlot(call.vertexBuffers, action.target.slot, resolvePresentBindingOrPool(vm, action));
		} else if (action.kind == Kind::SetIndexBuffer) {
			call.indexResource = resolvePresentBindingOrPool(vm, action);
		} else if (action.kind == Kind::ResourceAssignment) {
			Bunny::ResourceCopyAdmission admission(program.frameLimits.get(), action.resource);
			if (DX12CommandListExecutor::AssignNamedReference(action, inputs.Device(), nullptr, nullptr, generation, &admission, &vm)) {
				if (DX12ProfilingHud::IsEnabled())
					DX12ProfilingHud::AddModOpResourceCopy();
			} else {
				if (const auto source = ParsePresentPixelTextureSlotReference(action, program.iniParamsRegister)) {
					const auto found = std::find_if(call.pixelTextures.begin(), call.pixelTextures.end(),
						[slot = source->target.slot](const auto &item) { return item.first == slot; });
					std::shared_ptr<const DX12TextureView> view = found != call.pixelTextures.end() ? found->second : nullptr;
					if ((!view || !view->resource) && source->unlessNull)
						return true;
					if (view && view->resource && !admission.Enter())
						return true;
					DX12DrawTextureCaptureUtils::Save(action.resource, view, generation);
					if (DX12ProfilingHud::IsEnabled())
						DX12ProfilingHud::AddModOpResourceCopy();
				} else {
					flushRecords();
					if (auto *exec = gpu.EnsureExecutor(vm.call))
						exec->ApplyResourceAssignment(action, program.frameLimits.get(), vm);
				}
			}
		} else if (action.kind == Kind::DrawOverlay) {
			auto &record = records.emplace_back();
			++totalRecordsQueued;
			record.generation = generation;
			record.drawOverlayHere = true;
			call.overlayDrawn = true;
			DX12SuppressAutoOverlayForCurrentPresent();
		} else if (action.kind == Kind::UpscalingSwitchBb) {
			DX12DeviceConfig::SwitchBbToReal();
		} else if ((action.kind == Kind::Dispatch || action.kind == Kind::DispatchIndirect) && shader &&
			shader->hasStage[5] && _wcsicmp(shader->stageFiles[5].c_str(), L"null") != 0) {
			flushRecords();
			if (auto *exec = gpu.EnsureExecutor(vm.call)) {
				const bool ok = exec->DispatchCustomShaderAction(*shader, action, vm, generation);
				vm.computeDispatchSucceeded = ok;
				gpu.Flush(true);
			}
		} else if (IsPresentDraw(action.kind) && shader) {
			DX12ModIaReplacement::DrawCall draw;
			std::wstring argumentBuffer;
			UINT offset = 0;
			if (Bunny::IsIndirectGraphicsDraw(action.kind)) {
				std::array<uint32_t, 5> args;
				if (action.argCount != 1 || !ResolveDx12CommandArguments(vm, action, args) || args[0] % sizeof(UINT))
					return true;
				argumentBuffer = ResolvePresentBinding(action.resource);
				if (argumentBuffer.empty())
					return true;
				offset = args[0];
				draw.indexed = action.kind == Kind::DrawIndexedInstancedIndirect;
			} else if (action.kind == Kind::DrawAutoStreamOut) {
				draw.indexed = false;
				draw.autoCount = true;
			} else if (!ResolveDx12Draw(vm, action, draw) || (!draw.count && !draw.autoCount) ||
				(draw.explicitInstances && !draw.instanceCount)) {
				return true;
			}
			if (draw.indexed && call.indexResource.empty())
				return true;
			auto &record = records.emplace_back();
			++totalRecordsQueued;
			record.spec = *shader;
			record.indirectResource = std::move(argumentBuffer);
			record.indirectOffset = offset;
			if (shader->iniParamsRegister >= 0 || shader->cacheOnIniParams)
				record.iniParams = SnapshotDx12ElementIniParams();
			record.textureSlots = call.pixelTextures;
			record.bufferSrvSlots = call.bufferSrvSlots;
			record.cbvSlots = call.constantBuffers;
			record.uavSlots = call.uavBuffers;
			if (call.streamOutputMask != 0) {
				auto soState = std::make_shared<DX12ModIaReplacement::StreamOutputOverrideState>();
				for (UINT s = 0; s < D3D12_SO_BUFFER_SLOT_COUNT; ++s) {
					if (!(call.streamOutputMask & (1u << s)) || call.streamOutputs[s].empty())
						continue;
					Microsoft::WRL::ComPtr<ID3D12Resource> buf, counter;
					UINT64 bytes = 0;
					D3D12_RESOURCE_STATES restoreState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
					if (DX12EnsureNamedStreamOutputBuffer(inputs.Device(), call.streamOutputs[s],
							buf, counter, bytes, restoreState) && buf && counter) {
						soState->slotMask |= (1u << s);
						soState->views[s] = { buf->GetGPUVirtualAddress(), bytes, counter->GetGPUVirtualAddress() };
						soState->resources[s] = std::move(buf);
						soState->counterResources[s] = std::move(counter);
						soState->restoreStates[s] = restoreState;
					}
				}
				if (soState->Any())
					record.streamOutputOverride = std::move(soState);
			}
			if (call.renderTargetMask != 0 || call.hasDepthTarget) {
				auto outState = std::make_shared<DX12ModIaReplacement::OutputOverrideState>();
				for (UINT s = 0; s < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++s) {
					if (!(call.renderTargetMask & (1u << s)))
						continue;
					outState->rtMask |= (1u << s);
					if (call.renderTargets[s].empty())
						continue;
					Microsoft::WRL::ComPtr<ID3D12Resource> res;
					D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
					Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
					D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
					bool bound = false;
					if (call.renderTargets[s] == L"__dx12_fake_bb__") {
						if (DX12RuntimeState::AcquireCurrentBackBuffer(&res, DX12BackBufferSelect::Fake) && res) {
							D3D12_DESCRIPTOR_HEAP_DESC hd{};
							hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
							hd.NumDescriptors = 1;
							if (SUCCEEDED(inputs.Device()->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) && heap) {
								rtv = heap->GetCPUDescriptorHandleForHeapStart();
								D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
								rtvDesc.Format = Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(res->GetDesc().Format);
								rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
								inputs.Device()->CreateRenderTargetView(res.Get(), &rtvDesc, rtv);
								restoreState = D3D12_RESOURCE_STATE_PRESENT;
								bound = true;
							}
						}
					} else {
						bound = DX12EnsureNamedRenderTargetView(inputs.Device(), call.renderTargets[s],
							res, rtv, heap, restoreState) && res && rtv.ptr;
					}
					if (bound) {
						outState->rts[s] = rtv;
						outState->rtFormats[s] = Bunny::DX12CustomShaderSurfaceCache::MakeTypedRtvFormat(res->GetDesc().Format);
						outState->rtResources[s] = std::move(res);
						outState->rtRestoreStates[s] = restoreState;
						if (heap)
							outState->retainedHeaps.push_back(std::move(heap));
					}
				}
				if (call.hasDepthTarget) {
					outState->hasDepth = true;
					if (!call.depthTarget.empty()) {
						Microsoft::WRL::ComPtr<ID3D12Resource> res;
						D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
						Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
						D3D12_RESOURCE_STATES restoreState = DX12ModTextureReadState;
						if (DX12EnsureNamedDepthStencilView(inputs.Device(), call.depthTarget,
								res, dsv, heap, restoreState) && res && dsv.ptr) {
							outState->dsv = dsv;
							const auto dfmt = res->GetDesc().Format;
							outState->dsvFormat =
								dfmt == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_D16_UNORM :
								dfmt == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT :
								dfmt == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT :
								dfmt == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_D32_FLOAT : dfmt;
							outState->dsvResource = std::move(res);
							outState->dsvRestoreState = restoreState;
							if (heap)
								outState->retainedHeaps.push_back(std::move(heap));
						}
					}
				}
				if (outState->Any())
					record.outputOverride = std::move(outState);
			}
			record.generation = generation;
			if (draw.indexed) {
				record.indexResource = call.indexResource;
				record.baseVertex = draw.baseVertex;
			}
			record.vertexBuffers = call.vertexBuffers;
			record.autoCount = draw.autoCount;
			record.drawCount = draw.count;
			record.drawStart = draw.start;
			record.drawInstanceCount = draw.explicitInstances ? draw.instanceCount : 1;
			record.drawFirstInstance = draw.firstInstance;
		} else {
			ApplyDx12CommandVmAction(vm, action, false, program.frameLimits.get());
		}
		return true;
	};
	const DX12PresentPreparedRunner prepare{program};
	Bunny::RunPhasedCommandList(program.lists, L"present", post,
		[](Bunny::CpuCommandList &list) -> Bunny::CommandListExecution & { return list; },
		[](const auto &) { return true; }, apply, 0, runChild, prepare);
	gpu.Flush(true);
	if (records.empty())
		return false;
	return DX12PresentOverlayCompose(swapChain, std::move(records), !post && !call.overlayDrawn);
}
