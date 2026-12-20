#pragma once

#include "../../../common/MigotoCommandVmUtils.hpp"
#include "../DX12RecordingVariants.h"

#include <memory>
#include <optional>
#include <vector>

// Recording-time fast path for the side-effect-free conditions used by draw overrides.
// More general INI expressions keep the shared VM's existing evaluator.
class DX12RecordingCondition
{
	using Vm = MigotoCommandVmUtils;

	enum class Input {
		Literal,
		Variable,
		ComputeSucceeded,
		RenderTargetCount,
		DeclaresTexture,
		ShaderFilter,
		OutputProperty,
		BoundProperty,
		ResourceProperty
	};
	enum class Compare { Truth, Not, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual };

	struct Operand
	{
		Input input = Input::Literal;
		float literal = 0;
		unsigned slot = 0;
		Vm::SrvStage stage = Vm::SrvStage::Unknown;
		migoto::BoundView boundView = migoto::BoundView::Srv;
		migoto::ResourceProperty property = migoto::ResourceProperty::Width;
		std::wstring name;
		std::wstring qualifiedName;
		Vm::CachedGlobalSlot slotCache;

		float Read(const Vm::ExpressionContext &context, bool prepared, bool preparedNamespace, bool &evalOk) const
		{
			switch (input) {
			case Input::Literal: return literal;
			case Input::Variable:
				return static_cast<float>(prepared ? Vm::ReadCachedUserVariable(context, name,
					preparedNamespace && !qualifiedName.empty() ? &qualifiedName : nullptr, slotCache) :
					Vm::LookupVariable(context, name));
			case Input::ComputeSucceeded:
				return prepared ? static_cast<float>(context.computeDispatchSucceeded) :
					static_cast<float>(Vm::LookupVariable(context, name));
			case Input::RenderTargetCount:
			case Input::DeclaresTexture: {
				const bool targets = input == Input::RenderTargetCount;
				if (!context.pixelSrvProperty)
					return targets ? -1.f : 0.f;
				const auto value = context.pixelSrvProperty(context.drawContext, slot, targets ?
					Vm::PixelSrvProperty::ColorTargetCount : Vm::PixelSrvProperty::DeclaredTexture);
				return targets && value == (std::numeric_limits<unsigned>::max)() ? -1.f : static_cast<float>(value);
			}
			case Input::ShaderFilter:
				return context.shaderFilter ? context.shaderFilter(context.resourceContext, slot) : 0.0f;
			case Input::OutputProperty:
				return context.outputProperty ?
					context.outputProperty(context.resourceContext, name, property) :
					(property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
			case Input::BoundProperty:
				return context.boundProperty ?
					context.boundProperty(context.resourceContext, stage, slot, property, boundView) :
					(property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
			case Input::ResourceProperty:
				if (name == L"null")
					return property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
				if (context.resourceProperty) {
					if (const auto value = context.resourceProperty(context.resourceContext, name, context.iniNamespace, property))
						return *value;
				}
				evalOk = false;
				return 0.0f;
			}
			return 0;
		}
	};

	struct Term
	{
		Operand lhs, rhs;
		Compare compare = Compare::Truth;

		bool Evaluate(const Vm::ExpressionContext &context, bool prepared, bool preparedNamespace, bool &evalOk) const
		{
			const float left = lhs.Read(context, prepared, preparedNamespace, evalOk);
			const float right = rhs.Read(context, prepared, preparedNamespace, evalOk);
			if (!evalOk)
				return false;
			switch (compare) {
			case Compare::Truth: return Vm::Truthy(left);
			case Compare::Not: return !Vm::Truthy(left);
			case Compare::Equal: return left == right;
			case Compare::NotEqual: return left != right;
			case Compare::Less: return left < right;
			case Compare::LessEqual: return left <= right;
			case Compare::Greater: return left > right;
			case Compare::GreaterEqual: return left >= right;
			}
			return false;
		}
	};

	struct ExpressionNode
	{
		size_t index;
		bool isGroup;
	};

	struct LogicalGroup
	{
		std::vector<ExpressionNode> operands;
		size_t safePrefix = 0;
		bool isAnd = false;
	};

	template <typename Read>
	static bool EvaluateChain(size_t count, size_t prefix, bool isAnd, Read read)
	{
		bool suffix = isAnd;
		// The shared VM evaluates the eager suffix from right to left.
		for (size_t i = count - 1; i > prefix; --i) {
			const bool value = read(i);
			suffix = isAnd ? suffix && value : suffix || value;
		}
		bool left = read(0);
		for (size_t i = 1; i <= prefix && left == isAnd; ++i)
			left = read(i);
		return isAnd ? left && suffix : left || suffix;
	}

	struct GroupedExpression
	{
		std::vector<Term> predicates;
		std::vector<LogicalGroup> groups;
		ExpressionNode root{};

		bool Evaluate(ExpressionNode node, const Vm::ExpressionContext &context,
			bool preparedNamespace, bool maySkip, bool &evalOk) const
		{
			if (!node.isGroup)
				return predicates[node.index].Evaluate(context, true, preparedNamespace, evalOk);
			const auto &group = groups[node.index];
			return EvaluateChain(group.operands.size(), maySkip ? group.safePrefix : 0, group.isAnd,
				[&](size_t i) { return Evaluate(group.operands[i], context, preparedNamespace, maySkip, evalOk); });
		}
	};

	enum class Branch { If, ElseIf, Else, EndIf };
	Branch branch = Branch::If;
	std::wstring expression;
	std::wstring preparedNamespace;
	std::vector<Term> terms;
	std::shared_ptr<const GroupedExpression> grouped;
	std::vector<std::wstring> namedResources;
	bool namedPropertiesAreMatchFormats = true;
	bool isAnd = false;
	size_t safePrefix = 0;

	static std::wstring_view Trim(std::wstring_view text)
	{
		const auto start = text.find_first_not_of(L" \t");
		return start == text.npos ? std::wstring_view{} : text.substr(start, text.find_last_not_of(L" \t") - start + 1);
	}

	std::optional<Operand> CompileOperand(std::wstring_view text) const
	{
		text = Trim(text);
		if (text.empty())
			return {};
		Operand result;
		if (text == L"compute_dispatch_succeeded") {
			result.input = Input::ComputeSucceeded;
			result.name = text;
			return result;
		}
		if (text == L"draw_rt_count()") {
			result.input = Input::RenderTargetCount;
			return result;
		}
		if (text.starts_with(L"ps_declares_texture(") && text.ends_with(L")")) {
			const auto slot = Trim(text.substr(20, text.size() - 21));
			if (slot.empty() || slot.size() > 3 || slot.find_first_not_of(L"0123456789") != slot.npos)
				return {};
			result.input = Input::DeclaresTexture;
			for (const wchar_t digit : slot)
				result.slot = result.slot * 10 + (digit - L'0');
			return result;
		}
		if (const auto filterStage = migoto::ShaderFilterStage(text); filterStage != std::wstring_view::npos) {
			result.input = Input::ShaderFilter;
			result.slot = static_cast<unsigned>(filterStage);
			return result;
		}
		const std::wstring_view digits = (text.front() == L'-' || text.front() == L'+') ? Trim(text.substr(1)) : text;
		if (!digits.empty() && digits != L"." && digits.find_first_not_of(L"0123456789.") == digits.npos) {
			const std::wstring number(text);
			Vm::ExpressionParser parser(number, {});
			result.literal = parser.Parse();
			return parser.ok ? std::optional{result} : std::nullopt;
		}
		if (const size_t arrow = text.find(L"->"); arrow != text.npos) {
			if (text.find(L"->", arrow + 2) != text.npos ||
				text.find_first_of(L"[]()+*/%&|^~@#$") != text.npos)
				return {};
			const auto targetView = Trim(text.substr(0, arrow));
			const auto memberView = Trim(text.substr(arrow + 2));
			if (targetView.empty() || memberView.empty() ||
				targetView.find_first_of(L" \t") != targetView.npos ||
				memberView.find_first_of(L" \t-") != memberView.npos)
				return {};
			const auto prop = Vm::ExpressionParser::ParseResourceProperty(memberView);
			if (!prop || *prop == migoto::ResourceProperty::MatchFormat ||
				*prop == migoto::ResourceProperty::SourceStride)
				return {};
			const std::wstring target(targetView);
			if (Vm::ExpressionParser::IsOutputOrSpecialTargetName(target)) {
				result.input = Input::OutputProperty;
				result.name = target;
				result.property = *prop;
				return result;
			}
			if (target.size() > 4 && target[2] == L'-' && target[1] == L's') {
				const bool cbv = target.compare(3, 2, L"cb") == 0;
				const bool uav = target[3] == L'u';
				const bool srv = target[3] == L't';
				const auto stage = Bunny::ShaderStageFromInitial(target[0]);
				uint32_t slot = 0;
				if (stage == Vm::SrvStage::Unknown || (!cbv && !uav && !srv) ||
					(uav && stage != Vm::SrvStage::Compute && stage != Vm::SrvStage::Pixel) ||
					!MigotoIniCommandListUtils::ParseUnsignedSuffix(target, cbv ? 5 : 4, &slot) ||
					slot >= (cbv ? 14u : uav ? 64u : 128u))
					return {};
				if (cbv && *prop == migoto::ResourceProperty::Stride) {
					result.input = Input::Literal;
					result.literal = ResourcePropertyResult::ConstantBufferStride;
					return result;
				}
				result.input = Input::BoundProperty;
				result.stage = stage;
				result.slot = slot;
				result.boundView = cbv ? migoto::BoundView::Cbv : uav ? migoto::BoundView::Uav : migoto::BoundView::Srv;
				result.property = *prop;
				return result;
			}
			if (target == L"null" || (target.size() > 8 && target.starts_with(L"resource") &&
				target.find(L'-') == target.npos)) {
				result.input = Input::ResourceProperty;
				result.name = target;
				result.property = *prop;
				return result;
			}
			return {};
		}
		if (text.front() != L'$' || migoto::VariableTokenEnd(text, 1, true) != text.size())
			return {};
		result.input = Input::Variable;
		result.name = text;
		if (text.size() > 1 && text[1] != L'\\' && !preparedNamespace.empty())
			result.qualifiedName = migoto::NamespacedVariable(result.name, preparedNamespace);
		return result;
	}

	std::optional<Term> CompileTerm(std::wstring_view text) const
	{
		text = Trim(text);
		for (size_t i = 0; i < text.size(); ++i) {
			const wchar_t c = text[i];
			if (c == L'>' && i > 0 && text[i - 1] == L'-')
				continue;
			if ((c == L'<' || c == L'>') &&
				((i + 1 < text.size() && text[i + 1] == c) || (i > 0 && text[i - 1] == c)))
				return {};
			const bool equal = i + 1 < text.size() && text[i + 1] == L'=';
			if ((c == L'=' || c == L'!') && equal && i + 2 < text.size() && text[i + 2] == L'=')
				return {};
			Compare op;
			switch (c) {
			case L'=': if (!equal) return {}; op = Compare::Equal; break;
			case L'!': if (!equal) continue; op = Compare::NotEqual; break;
			case L'<': op = equal ? Compare::LessEqual : Compare::Less; break;
			case L'>': op = equal ? Compare::GreaterEqual : Compare::Greater; break;
			default: continue;
			}
			auto lhs = CompileOperand(text.substr(0, i));
			auto rhs = CompileOperand(text.substr(i + (equal ? 2 : 1)));
			return lhs && rhs ? std::optional{Term{std::move(*lhs), std::move(*rhs), op}} : std::nullopt;
		}
		const bool invert = text.starts_with(L"!");
		auto operand = CompileOperand(invert ? text.substr(1) : text);
		return operand ? std::optional{Term{std::move(*operand), {}, invert ? Compare::Not : Compare::Truth}}
			: std::nullopt;
	}

	std::optional<ExpressionNode> CompileGroupedOperand(std::wstring_view text,
		const migoto::logical::Plan &syntax, size_t start, size_t end, GroupedExpression &program) const
	{
		const auto segment = Trim(text.substr(start, end - start));
		if (segment.empty())
			return {};
		start = static_cast<size_t>(segment.data() - text.data());
		if (segment.front() == L'(' && segment.back() == L')') {
			size_t depth = 0;
			for (size_t i = 0; i < segment.size(); ++i) {
				if (segment[i] == L'(')
					++depth;
				else if (segment[i] == L')' && !--depth) {
					if (i + 1 == segment.size())
						return CompileGroupedOperand(text, syntax, start + 1, start + i, program);
					break;
				}
			}
		}

		const auto *chain = syntax.Find(start, false);
		const bool isAnd = !chain;
		if (isAnd)
			chain = syntax.Find(start, true);
		if (!chain || chain->end > end) {
			auto term = CompileTerm(segment);
			if (!term)
				return {};
			const size_t index = program.predicates.size();
			program.predicates.push_back(std::move(*term));
			return ExpressionNode{index, false};
		}
		if (!Trim(text.substr(chain->end, end - chain->end)).empty())
			return {};

		LogicalGroup group;
		group.isAnd = isAnd;
		group.safePrefix = chain->safePrefix;
		for (const size_t next : chain->rightOperands) {
			if (next < start + 2 || next > end)
				return {};
			const auto child = CompileGroupedOperand(text, syntax, start, next - 2, program);
			if (!child)
				return {};
			group.operands.push_back(*child);
			start = next;
		}
		const auto child = CompileGroupedOperand(text, syntax, start, end, program);
		if (!child)
			return {};
		group.operands.push_back(*child);
		const size_t index = program.groups.size();
		program.groups.push_back(std::move(group));
		return ExpressionNode{index, true};
	}

	void CompileTerms(std::wstring_view text, const migoto::logical::Plan &syntax)
	{
		const auto *chain = syntax.Find(0, false);
		if (!chain) {
			chain = syntax.Find(0, true);
			isAnd = chain != nullptr;
		}
		if (!chain) {
			if (auto term = CompileTerm(text))
				terms.push_back(std::move(*term));
			return;
		}
		safePrefix = chain->safePrefix;
		size_t start = 0;
		for (const size_t next : chain->rightOperands) {
			auto term = CompileTerm(text.substr(start, next - 2 - start));
			if (!term) {
				terms.clear();
				return;
			}
			terms.push_back(std::move(*term));
			start = next;
		}
		if (auto term = CompileTerm(text.substr(start)))
			terms.push_back(std::move(*term));
		else
			terms.clear();
	}

	bool ValidateDeclaredResources(const Vm::ExpressionContext &context, std::wstring_view iniNamespace) const
	{
		for (const auto &resName : namedResources) {
			if (!context.resourceDeclared ||
				!context.resourceDeclared(context.resourceContext, resName, iniNamespace, namedPropertiesAreMatchFormats))
				return false;
		}
		return true;
	}

	bool Evaluate(Vm::State &vm, std::wstring_view iniNamespace, bool preparedKeys) const
	{
		const auto context = vm.Context(iniNamespace);
		if (context.iniEvaluation != Vm::IniEvaluation::Runtime || context.requireDeclaredVariables)
			return vm.EvaluateBool(expression, iniNamespace);
		if (terms.empty()) {
			if (!grouped || DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::InterpretGroupedConditions))
				return vm.EvaluateBool(expression, iniNamespace);
			if (!ValidateDeclaredResources(context, iniNamespace))
				return false;
			const auto allow = context.initializing ? context.initializing->shortcuts :
				Vm::runtimeShortcuts.load(std::memory_order_acquire);
			const bool maySkip = allow && allow();
			bool evalOk = true;
			const bool value = grouped->Evaluate(grouped->root, context, iniNamespace == preparedNamespace, maySkip, evalOk);
			return evalOk ? value : false;
		}
		if (!ValidateDeclaredResources(context, iniNamespace))
			return false;
		const bool prepared = preparedKeys || DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::PreparedVariables);
		const bool usePreparedNamespace = prepared && iniNamespace == preparedNamespace;
		bool evalOk = true;
		if (terms.size() == 1) {
			const bool value = terms.front().Evaluate(context, prepared, usePreparedNamespace, evalOk);
			return evalOk ? value : false;
		}

		const auto allow = context.initializing ? context.initializing->shortcuts :
			Vm::runtimeShortcuts.load(std::memory_order_acquire);
		const size_t prefix = allow && allow() ? safePrefix : 0;
		const bool value = EvaluateChain(terms.size(), prefix, isAnd,
			[&](size_t i) { return terms[i].Evaluate(context, prepared, usePreparedNamespace, evalOk); });
		return evalOk ? value : false;
	}

public:
	static std::optional<DX12RecordingCondition> Compile(const std::wstring &rawLine, std::wstring_view ns = {})
	{
		const auto line = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(rawLine));
		DX12RecordingCondition result;
		if (line == L"endif")
			result.branch = Branch::EndIf;
		else if (line == L"else")
			result.branch = Branch::Else;
		else {
			size_t start;
			if (line.starts_with(L"if ")) {
				start = 3;
			} else if (line.starts_with(L"elif ") || line.starts_with(L"else if ")) {
				result.branch = Branch::ElseIf;
				start = line.starts_with(L"elif ") ? 5 : 8;
			} else {
				return {};
			}
			result.expression = line.substr(start);
			result.preparedNamespace = ns;
			// Keep the original expression for the general evaluator. The typed
			// path does not need its leading spaces when finding logical chains.
			const std::wstring text(Trim(result.expression));
			const auto syntax = Vm::ExpressionParser::AnalyzeSyntax(text);
			if (syntax->valid && !syntax->hasPoolOperand && syntax->namedFilters.empty() && syntax->namedPools.empty()) {
				result.namedResources = syntax->namedResources;
				result.namedPropertiesAreMatchFormats = syntax->namedPropertiesAreMatchFormats;
				result.CompileTerms(text, *syntax);
				if (result.terms.empty() && text.find(L'(') != text.npos) {
					auto program = std::make_shared<GroupedExpression>();
					if (const auto root = result.CompileGroupedOperand(text, *syntax, 0, text.size(), *program)) {
						program->root = *root;
						result.grouped = std::move(program);
					}
				}
			}
		}
		return result;
	}

	bool HasTypedExpression() const { return !terms.empty() || grouped; }

	void Apply(Vm::State &vm, std::wstring_view iniNamespace, bool preparedKeys = false) const
	{
		if (branch == Branch::If) {
			const bool parent = vm.Active();
			const bool active = parent && Evaluate(vm, iniNamespace, preparedKeys);
			vm.branches.push_back({parent, active, active, vm.localScopes.size()});
			return;
		}
		if (!vm.HasControlBranch())
			return;
		vm.LeaveBranchScope();
		if (branch == Branch::EndIf) {
			vm.branches.pop_back();
			return;
		}
		auto &frame = vm.branches.back();
		frame.active = frame.parentActive && !frame.branchTaken &&
			(branch == Branch::Else || Evaluate(vm, iniNamespace, preparedKeys));
		frame.branchTaken = frame.branchTaken || frame.active || branch == Branch::Else;
	}
};
