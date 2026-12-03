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

	enum class Input { Literal, Variable, ComputeSucceeded, ResourceSize, RenderTargetCount, DeclaresTexture };
	enum class Compare { Truth, Not, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual };

	struct Operand
	{
		Input input = Input::Literal;
		float literal = 0;
		unsigned slot = 0;
		std::wstring name;
		std::wstring qualifiedName;

		float Read(const Vm::ExpressionContext &context, bool prepared, bool preparedNamespace) const
		{
			switch (input) {
			case Input::Literal: return literal;
			case Input::Variable:
				return static_cast<float>(prepared ? Vm::ReadPreparedUserVariable(context, name,
					preparedNamespace && !qualifiedName.empty() ? &qualifiedName : nullptr) :
					Vm::LookupVariable(context, name));
			case Input::ComputeSucceeded:
				return prepared ? static_cast<float>(context.computeDispatchSucceeded) :
					static_cast<float>(Vm::LookupVariable(context, name));
			case Input::ResourceSize:
				return context.resourceSize ? static_cast<float>(
					context.resourceSize(context.resourceContext, name, context.iniNamespace)) : 0;
			case Input::RenderTargetCount:
			case Input::DeclaresTexture:
				const bool targets = input == Input::RenderTargetCount;
				if (!context.pixelSrvProperty)
					return targets ? -1.f : 0.f;
				const auto value = context.pixelSrvProperty(context.drawContext, slot, targets ?
					Vm::PixelSrvProperty::ColorTargetCount : Vm::PixelSrvProperty::DeclaredTexture);
				return targets && value == (std::numeric_limits<unsigned>::max)() ? -1.f : static_cast<float>(value);
			}
			return 0;
		}
	};

	struct Term
	{
		Operand lhs, rhs;
		Compare compare = Compare::Truth;

		bool Evaluate(const Vm::ExpressionContext &context, bool prepared, bool preparedNamespace) const
		{
			const float left = lhs.Read(context, prepared, preparedNamespace);
			const float right = rhs.Read(context, prepared, preparedNamespace);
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
			bool preparedNamespace, bool maySkip) const
		{
			if (!node.isGroup)
				return predicates[node.index].Evaluate(context, true, preparedNamespace);
			const auto &group = groups[node.index];
			return EvaluateChain(group.operands.size(), maySkip ? group.safePrefix : 0, group.isAnd,
				[&](size_t i) { return Evaluate(group.operands[i], context, preparedNamespace, maySkip); });
		}
	};

	enum class Branch { If, ElseIf, Else, EndIf };
	Branch branch = Branch::If;
	std::wstring expression;
	std::wstring preparedNamespace;
	std::vector<Term> terms;
	std::shared_ptr<const GroupedExpression> grouped;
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
		if (text.find_first_not_of(L"0123456789.") == text.npos) {
			const std::wstring number(text);
			Vm::ExpressionParser parser(number, {});
			result.literal = parser.Parse();
			return parser.ok ? std::optional{result} : std::nullopt;
		}
		const bool size = text.starts_with(L"resource") && text.ends_with(L"->size");
		const auto name = size ? text.substr(0, text.size() - 6) : text;
		if (!size && text.front() != L'$')
			return {};
		if (!Vm::ExpressionParser::IsIdentifierStart(name.front()) ||
			!std::all_of(name.begin(), name.end(), Vm::ExpressionParser::IsIdentifierChar))
			return {};
		result.input = size ? Input::ResourceSize : Input::Variable;
		result.name = name;
		if (!size && name.size() > 1 && name[1] != L'\\' && !preparedNamespace.empty())
			result.qualifiedName = migoto::NamespacedVariable(result.name, preparedNamespace);
		return result;
	}

	std::optional<Term> CompileTerm(std::wstring_view text) const
	{
		text = Trim(text);
		// The only greater-than sign inside an operand belongs to a resource member.
		for (size_t i = 0; i < text.size(); ++i) {
			const wchar_t c = text[i];
			if (c == L'>' && i && text[i - 1] == L'-')
				continue;
			const bool equal = i + 1 < text.size() && text[i + 1] == L'=';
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
			// Property lookups can validate declarations or touch native bindings.
			// Keep grouped expressions with those effects in the shared VM.
			const auto pure = [](const Operand &operand) {
				return operand.input == Input::Literal || operand.input == Input::Variable;
			};
			if (!term || !pure(term->lhs) || !pure(term->rhs))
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

	bool Evaluate(Vm::State &vm, std::wstring_view iniNamespace, bool preparedKeys) const
	{
		if (terms.empty()) {
			if (!grouped || DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::InterpretGroupedConditions))
				return vm.EvaluateBool(expression, iniNamespace);
			const auto context = vm.Context(iniNamespace);
			const auto allow = context.initializing ? context.initializing->shortcuts :
				Vm::runtimeShortcuts.load(std::memory_order_acquire);
			const bool maySkip = context.iniEvaluation == Vm::IniEvaluation::Runtime &&
				!context.requireDeclaredVariables && allow && allow();
			if (context.requireDeclaredVariables)
				return vm.EvaluateBool(expression, iniNamespace);
			return grouped->Evaluate(grouped->root, context, iniNamespace == preparedNamespace, maySkip);
		}
		const auto context = vm.Context(iniNamespace);
		const bool prepared = preparedKeys || DX12RecordingVariants::Enabled(DX12RecordingVariants::Option::PreparedVariables);
		const bool usePreparedNamespace = prepared && iniNamespace == preparedNamespace;
		if (terms.size() == 1)
			return terms.front().Evaluate(context, prepared, usePreparedNamespace);

		const auto allow = context.initializing ? context.initializing->shortcuts :
			Vm::runtimeShortcuts.load(std::memory_order_acquire);
		const size_t prefix = allow && allow() ? safePrefix : 0;
		return EvaluateChain(terms.size(), prefix, isAnd,
			[&](size_t i) { return terms[i].Evaluate(context, prepared, usePreparedNamespace); });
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
			if (syntax->valid) {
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
			vm.branches.push_back({parent, active, active});
			return;
		}
		if (vm.branches.empty())
			return;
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
