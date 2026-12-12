#pragma once

#include "StagedFile.h"
#include <math.h>
#include <share.h>
#include <stdio.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <optional>
#include <cwchar>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "MigotoIniCommandListUtils.hpp"
#include "IniExpressionNumbers.h"
#include "IniShaderStage.h"
#include "ShaderFilter.h"
#include "IniSavedSettings.h"
#include "IniBitwise.h"
#include "IniLogicalPlan.h"
#include "IniIncludeCondition.h"
#include "IniGraphicsConstants.h"
#include "ResourcePropertyResult.h"
#include "IniExpressionOperands.h"
#include "IniUnaryMath.h"
#include "ExpressionFunctions.h"
#include "DrawCallParameters.h"

class MigotoCommandVmUtils
{
public:
	using ShortcutPermission = bool (*)();
	using PoolCapacities = std::unordered_map<std::wstring, std::uint32_t>;
	static void PublishPoolCapacities(std::shared_ptr<const PoolCapacities> sizes)
	{
		std::lock_guard lock(poolRegistryMutex);
		runtimePoolCapacities.swap(sizes);
	}
	static bool AllowShortcuts() { return true; }
	inline static std::atomic<ShortcutPermission> runtimeShortcuts{AllowShortcuts};
	struct RuntimeDiagnostics {
		unsigned (*huntingMode)();
		bool (*frameAnalysis)();
		unsigned (*effectiveDpi)();
	};
	inline static std::atomic<const RuntimeDiagnostics *> runtimeDiagnostics{nullptr};

	class GlobalVariables
	{
	public:
		std::shared_ptr<const PoolCapacities> poolCapacities;
		std::unordered_map<std::wstring, double> values;
		std::unordered_set<std::wstring> locked;
		std::vector<std::wstring> persistentNames;
		std::unordered_set<std::wstring> persistentKeys;
		std::unordered_map<std::wstring, float> savedUnknowns;
		migoto::UnknownSettingsSnapshot confirmedUnknowns;
		std::wstring savePath;
		std::wstring saveOwner;
		bool referencedFrameVariable = false;
		bool initializationPersistDirty = false;
		ShortcutPermission shortcuts = AllowShortcuts;
	};

	class VariableStore
	{
	public:
		inline static std::mutex globalsMutex;
		inline static GlobalVariables current;
		inline static std::atomic<int> persistDirty = 0;
		inline static uint64_t settingsRevision = 0; // guarded by globalsMutex
		// Set once a command-list expression references any per-frame variable
		// (window size, cursor or DPI, for example). DX11 evaluates
		// these lazily at match time; DX12 pre-collects them at Present, so
		// without this gate a game with command lists that never reference
		// frame variables still pays swap-chain desc queries, cursor polls and
		// ~20 global-map writes on every frame. Cleared on reload; re-armed by
		// the next expression evaluation.
		inline static std::atomic<int> frameVariableReferenced = 0;
	};

	class FrameTiming
	{
	public:
		float time = 0;
		float frameTime = 0;
		float fps = 0;
		float frameNumber = 0;

		using Field = float FrameTiming::*;
		static Field Find(const std::wstring &name)
		{
			if (name == L"time") return &FrameTiming::time;
			if (name == L"frame_time") return &FrameTiming::frameTime;
			if (name == L"fps") return &FrameTiming::fps;
			if (name == L"frame_number") return &FrameTiming::frameNumber;
			return nullptr;
		}
	};

	inline static std::atomic<FrameTiming> frameTiming{FrameTiming{0, 0, 0, 0}};

	enum class IniEvaluation { Runtime, Setting, FileCondition, KeyCondition };
	using SrvStage = Bunny::CommandListShaderStage;
	// SRV and CBV getters share stage binding observations. The fixed CBV stride needs none.
	static constexpr unsigned GraphicsSrvProperties = 1, ComputeSrvProperties = 2, IaProperties = 4, TextureFilterProperty = 8;
	using IaPropertyReader = float (*)(const void *, std::optional<unsigned> vertexSlot, migoto::ResourceProperty, const DrawCallParameters &);
	using BoundPropertyReader = float (*)(const void *, SrvStage, unsigned, migoto::ResourceProperty, bool constantBuffer);
	using TextureFilterReader = float (*)(void *, SrvStage, unsigned, bool candidateOnly);
	using ScissorReader = float (*)(const void *, unsigned, ParamOverrideType);
	enum class PixelSrvProperty { Format, Width, Height, Mips, DeclaredTexture, ColorTargetCount };
	using ResourcePropertyReader = std::optional<float> (*)(const void *, const std::wstring &, std::wstring_view, migoto::ResourceProperty);

	class ExpressionContext
	{
	public:
		std::vector<std::unordered_map<std::wstring, double>> *localScopes = nullptr;
		const DrawCallParameters *call = nullptr;
		const DrawDispatchNumbers *callNumbers = nullptr;
		std::wstring_view iniNamespace;
		GlobalVariables *initializing = nullptr;
		bool requireDeclaredVariables = false;
		IniEvaluation iniEvaluation = IniEvaluation::Runtime;
		std::optional<unsigned> huntingMode;
		const void *resourceContext = nullptr;

		ResourcePropertyReader resourceProperty = nullptr;
		BoundPropertyReader boundProperty = nullptr;
		TextureFilterReader textureFilter = nullptr;
		IaPropertyReader iaProperty = nullptr;
		ScissorReader scissor = nullptr;
		bool (*resourceDeclared)(const void *, const std::wstring &, std::wstring_view, bool matchFormatOnly) = nullptr;
		float (*shaderFilter)(const void *, size_t stage) = nullptr;
		bool (*drawHasOverride)(void *) = nullptr;
		std::uint64_t (*pixelSrvProperty)(void *, unsigned, PixelSrvProperty) = nullptr;
		void *drawContext = nullptr;
		const float *localIniParams = nullptr;
		unsigned localIniParamSlots = 0;
		bool computeDispatchSucceeded = false;
	};

	class ExpressionParser
	{
	public:
		enum class Mode { Evaluate, Validate, Validated };
		const std::wstring *text = nullptr;
		size_t pos = 0;
		ExpressionContext context;
		bool ok = true;
		bool usesWindowSnapshot = false;
		unsigned bindingProperties = 0;
		std::uint64_t iaSlots = 0;
		Mode mode;
		std::optional<FrameTiming> timingSample;
	private:
		migoto::logical::PlanBuilder *analysis = nullptr;
		std::shared_ptr<const migoto::logical::Plan> plan;
		std::shared_ptr<const PoolCapacities> poolCapacities;
		struct OperandReplay {
			const migoto::logical::EagerGroup &group;
			std::vector<float> values;
			size_t next = 0;
		};
		OperandReplay *replay = nullptr;
		bool maySkip = false;
		struct CachedPlan {
			std::wstring source;
			std::shared_ptr<const migoto::logical::Plan> plan;
		};

		bool parsedPoolOperand = false;
		static bool HasRandomCall(std::wstring_view source)
		{
			for (auto pos = source.find(L'('); pos != source.npos; pos = source.find(L'(', pos + 1)) {
				auto end = pos;
				while (end && (source[end - 1] == L' ' || source[end - 1] == L'\t'))
					--end;
				if (end >= 6 && (source[end - 1] == L'm' || source[end - 1] == L'M') &&
					_wcsnicmp(source.data() + end - 6, L"random", 6) == 0 &&
					(end == 6 || !IsIdentifierChar(source[end - 7])))
					return true;
			}
			return false;
		}

		static std::shared_ptr<const migoto::logical::Plan> BuildPlan(const std::wstring &source)
		{
			auto result = std::make_shared<migoto::logical::Plan>();
			migoto::logical::PlanBuilder builder(*result, HasRandomCall(source));
			ExpressionParser syntax(source, {}, Mode::Validate);
			syntax.analysis = &builder;
			syntax.Parse();
			result->valid = syntax.ok;
			std::sort(result->chains.begin(), result->chains.end(), [](const auto &a, const auto &b) { return a.key < b.key; });
			std::sort(result->eagerGroups.begin(), result->eagerGroups.end(), [](const auto &a, const auto &b) { return a.start < b.start; });
			return result;
		}

		std::shared_ptr<const migoto::logical::Plan> GetPlan()
		{
			// Plans depend only on text. They retain offsets, never variable addresses
			// or draw state. A resource getter may re-enter the VM and evict this
			// cache entry; the evaluating parser retains its own reference.
			if (text->size() > 4096)
				return BuildPlan(*text);
			static thread_local std::array<CachedPlan, 16> cache;
			auto &entry = cache[std::hash<std::wstring_view>{}(*text) % cache.size()];
			if (entry.source != *text)
				entry = {*text, BuildPlan(*text)};
			return entry.plan;
		}

		template<bool IsAnd, float (ExpressionParser::*ReadOperand)()>
		float ParseLogical()
		{
			SkipSpaces();
			const size_t start = pos;
			if (plan) {
				const auto *chain = plan->Find(start, IsAnd);
				if (!chain)
					return (this->*ReadOperand)();
				const size_t prefix = maySkip ? chain->safePrefix : 0;
				// The Windows DX11 eager binary evaluator consumes the right operand
				// first. A left-associated chain therefore visits its eager suffix backwards.
				bool suffix = IsAnd;
				for (size_t i = chain->rightOperands.size(); i > prefix; --i) {
					pos = chain->rightOperands[i - 1];
					const bool value = Truthy((this->*ReadOperand)());
					suffix = IsAnd ? suffix && value : suffix || value;
				}
				pos = start;
				float left = (this->*ReadOperand)();
				for (size_t i = 0; i < prefix && !migoto::logical::LeftDecides<IsAnd>(left); ++i) {
					pos = chain->rightOperands[i];
					left = (this->*ReadOperand)();
				}
				pos = chain->end;
				return IsAnd ? Truthy(left) && suffix : Truthy(left) || suffix;
			}

			const size_t unsafe = analysis ? analysis->unsafeNodes : 0;
			float left = (this->*ReadOperand)();
			auto match = [&] { return IsAnd ? Match(L"&&") : Match(L"||"); };
			if (!match())
				return left;
			migoto::logical::Chain chain{migoto::logical::Chain::Key(start, IsAnd)};
			do {
				if (analysis)
					chain.rightOperands.push_back(pos);
				const float right = (this->*ReadOperand)();
				left = IsAnd ? Truthy(left) && Truthy(right) : Truthy(left) || Truthy(right);
				if (analysis && analysis->unsafeNodes == unsafe)
					++chain.safePrefix;
			} while (match());
			if (analysis) {
				chain.end = pos;
				analysis->plan.chains.push_back(std::move(chain));
			}
			return left;
		}

	public:

		ExpressionParser(const std::wstring &value, const ExpressionContext &evalContext, Mode mode = Mode::Evaluate)
			: text(&value), context(evalContext), mode(mode)
		{
		}

		bool RejectedPoolOperand() const { return !ok && (parsedPoolOperand || (plan && plan->hasPoolOperand)); }

		static bool ValidSyntax(const std::wstring &value, const ExpressionContext &context)
		{
			ExpressionParser syntax(value, context, Mode::Validate);
			syntax.Parse();
			return syntax.ok;
		}

		static bool ValidSyntax(const std::wstring &value) { return ValidSyntax(value, {}); }

		static std::shared_ptr<const migoto::logical::Plan> AnalyzeSyntax(const std::wstring &value)
		{
			return BuildPlan(value);
		}

		static unsigned BindingProperties(const std::wstring &value, std::uint64_t *readIaSlots = nullptr)
		{
			if (value.find(L'-') == value.npos)
				return 0;
			ExpressionParser parser(value, {}, Mode::Validate);
			parser.Parse();
			if (parser.ok && readIaSlots)
				*readIaSlots |= parser.iaSlots;
			return parser.ok ? parser.bindingProperties : 0;
		}

		float Parse()
		{
			if (mode != Mode::Validate && (text->find(L"&&") != text->npos || text->find(L"||") != text->npos ||
				HasRandomCall(*text) || text->find(L"->") != text->npos || text->find(L'#') != text->npos)) {
				plan = GetPlan();
				if (!plan->valid) {
					ok = false;
					return 0;
				}
				// A cached plan contains only spellings. Resolve declarations in this
				// namespace and generation before any operand can sample or load a file.
				if (!plan->namedPools.empty()) {
					if (context.initializing) {
						poolCapacities = context.initializing->poolCapacities;
					} else {
						std::lock_guard lock(poolRegistryMutex);
						poolCapacities = runtimePoolCapacities;
					}
					for (const auto &name : plan->namedPools) {
						if (context.iniEvaluation != IniEvaluation::Runtime || !FindPoolCapacity(name)) {
							ok = false;
							return 0.f;
						}
					}
				}
				for (const auto &name : plan->namedResources) {
					if (context.iniEvaluation != IniEvaluation::Runtime || !context.resourceDeclared ||
						!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, plan->namedPropertiesAreMatchFormats)) {
						ok = false;
						return 0;
					}
				}
				// Strict declarations must bind all variables before a random call
				// can consume a sample. Values are still read in operand order.
				if (context.requireDeclaredVariables && context.iniEvaluation == IniEvaluation::Runtime) {
					for (const auto &name : plan->variables) {
						if (!FindLocal(context, name) && !ValidUnscopedIdentifier(name)) {
							ok = false;
							return 0;
						}
					}
				}
				if (!plan->chains.empty()) {
					const auto allow = context.initializing ? context.initializing->shortcuts : runtimeShortcuts.load(std::memory_order_acquire);
					maySkip = context.iniEvaluation == IniEvaluation::Runtime && !context.requireDeclaredVariables && allow && allow();
				}
				mode = Mode::Validated;
			}
			float value = ParseOr();
			SkipSpaces();
			if (pos < text->size())
				ok = false;
			return ok ? value : 0.0f;
		}

		float ParseOr()
		{
			return ParseLogical<false, &ExpressionParser::ParseAnd>();
		}

		float ParseAnd()
		{
			return ParseLogical<true, &ExpressionParser::ParseBitwiseOr>();
		}

		float ParseBitwiseOr()
		{
			// Between logical operators every binary subtree is eager. Visiting
			// each right child first visits its primary operands in reverse text
			// order, regardless of precedence. Parentheses and function arguments
			// enter the grammar recursively and retain their own logical policy.
			if (analysis && analysis->collectEager) {
				migoto::logical::EagerGroup group{pos};
				auto *outer = analysis->operands;
				analysis->operands = &group.operands;
				const float value = ParseBitwiseOrForward();
				analysis->operands = outer;
				if (group.operands.size() > 1)
					analysis->plan.eagerGroups.push_back(std::move(group));
				return value;
			}
			if (plan && !plan->eagerGroups.empty()) {
				if (const auto *group = plan->FindEager(pos)) {
					OperandReplay operands{*group, std::vector<float>(group->operands.size())};
					for (size_t i = operands.values.size(); i > 0; --i) {
						pos = group->operands[i - 1].start;
						operands.values[i - 1] = ParsePrimaryValue();
					}
					// Apply the normal grammar to the captured values. Reads and
					// random samples occur exactly once, including nested calls.
					pos = group->start;
					replay = &operands;
					const float value = ParseBitwiseOrForward();
					replay = nullptr;
					return value;
				}
			}
			return ParseBitwiseOrForward();
		}

		float ParseBitwiseOrForward()
		{
			float lhs = ParseBitwiseXor();
			while (MatchSingleBitOperator(L'|'))
				lhs = migoto::bitwise::Or(lhs, ParseBitwiseXor());
			return lhs;
		}

		float ParseBitwiseXor()
		{
			float lhs = ParseBitwiseAnd();
			while (Match(L"^"))
				lhs = migoto::bitwise::Xor(lhs, ParseBitwiseAnd());
			return lhs;
		}

		float ParseBitwiseAnd()
		{
			float lhs = ParseEquality();
			while (MatchSingleBitOperator(L'&'))
				lhs = migoto::bitwise::And(lhs, ParseEquality());
			return lhs;
		}

		float ParseEquality()
		{
			float lhs = ParseRelational();
			for (;;) {
				if (Match(L"===")) {
					lhs = migoto::EqualFloatBits(lhs, ParseRelational());
				} else if (Match(L"!==")) {
					lhs = !migoto::EqualFloatBits(lhs, ParseRelational());
				} else if (Match(L"==")) {
					lhs = lhs == ParseRelational();
				} else if (Match(L"!=")) {
					lhs = lhs != ParseRelational();
				} else {
					return lhs;
				}
			}
		}

		float ParseRelational()
		{
			float lhs = ParseShift();
			for (;;) {
				if (Match(L">=")) {
					lhs = lhs >= ParseShift();
				} else if (Match(L"<=")) {
					lhs = lhs <= ParseShift();
				} else if (Match(L">")) {
					lhs = lhs > ParseShift();
				} else if (Match(L"<")) {
					lhs = lhs < ParseShift();
				} else {
					return lhs;
				}
			}
		}

		float ParseShift()
		{
			float lhs = ParseAdditive();
			for (;;) {
				if (Match(L"<<"))
					lhs = migoto::bitwise::ShiftLeft(lhs, ParseAdditive());
				else if (Match(L">>"))
					lhs = migoto::bitwise::ShiftRight(lhs, ParseAdditive());
				else
					return lhs;
			}
		}

		float ParseAdditive()
		{
			float lhs = ParseMultiplicative();
			for (;;) {
				if (Match(L"+")) {
					lhs = migoto::arithmetic::Add(lhs, ParseMultiplicative());
				} else if (Match(L"-")) {
					lhs = migoto::arithmetic::Subtract(lhs, ParseMultiplicative());
				} else {
					return lhs;
				}
			}
		}

		float ParseMultiplicative()
		{
			const size_t beforeLeft = analysis ? analysis->nodes : 0;
			float lhs = ParsePower();
			for (;;) {
				if (Match(L"//")) {
					const float rhs = ParsePower();
					if (mode != Mode::Validate)
						lhs = migoto::arithmetic::FloorDivide(lhs, rhs);
				} else if (Match(L"*")) {
					lhs = migoto::arithmetic::Multiply(lhs, ParsePower());
				} else if (Match(L"/")) {
					const float rhs = ParsePower();
					if (mode != Mode::Validate)
						lhs = migoto::arithmetic::Divide(lhs, rhs);
				} else if (Match(L"%")) {
					const size_t beforeRight = analysis ? analysis->nodes : 0;
					const bool drawType = analysis && analysis->lastDrawType && beforeRight == beforeLeft + 2;
					const float rhs = ParsePower();
					if (analysis && !(drawType && analysis->nodes == beforeRight + 1 && analysis->lastFiniteNonzeroLiteral))
						++analysis->unsafeNodes;
					if (mode != Mode::Validate)
						lhs = migoto::arithmetic::Remainder(lhs, rhs);
				} else {
					return lhs;
				}
			}
		}

		// Unary signs bind more tightly than ** in the DX11 grammar.
		// Fold from the right without recursing once per exponent.
		float ParsePower()
		{
			float value = ParseUnary();
			if (!Match(L"**"))
				return value;
			std::vector<float> bases;
			do {
				bases.push_back(value);
				value = ParseUnary();
			} while (Match(L"**"));
			if (mode == Mode::Validate)
				return 0.0f;
			for (auto it = bases.rbegin(); it != bases.rend(); ++it)
				value = migoto::arithmetic::Power(*it, value);
			return value;
		}

		float ParseUnary()
		{
			if (Match(L"~"))
				return migoto::bitwise::Not(ParseUnary());
			if (Match(L"!"))
				return !Truthy(ParseUnary());
			if (Match(L"-"))
				return -ParseUnary();
			if (Match(L"+"))
				return ParseUnary();
			return ParsePrimary();
		}

		float ParsePrimary()
		{
			if (replay) {
				const size_t index = replay->next++;
				pos = replay->group.operands[index].end;
				return replay->values[index];
			}
			if (analysis && analysis->operands) {
				const auto start = pos;
				const float value = ParsePrimaryValue();
				analysis->operands->push_back({start, pos});
				return value;
			}
			return ParsePrimaryValue();
		}

		static std::optional<migoto::ResourceProperty> ParseResourceProperty(std::wstring_view member)
		{
			using Property = migoto::ResourceProperty;
			if (member == L"width") return Property::Width;
			if (member == L"height") return Property::Height;
			if (member == L"array") return Property::ArraySize;
			if (member == L"mips") return Property::MipLevels;
			if (member == L"format") return Property::Format;
			if (member == L"getmatchformat" || member == L"originalformat") return Property::MatchFormat;
			if (member == L"size") return Property::ByteSize;
			if (member == L"stride") return Property::Stride;
			return {};
		}

		std::optional<std::uint32_t> FindPoolCapacity(const std::wstring &name) const
		{
			if (!poolCapacities)
				return {};
			auto found = poolCapacities->end();
			if (!context.iniNamespace.empty() && name[4] != L'\\') {
				const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
					L"\\" + name.substr(4);
				found = poolCapacities->find(scoped);
			}
			if (found == poolCapacities->end())
				found = poolCapacities->find(name);
			return found == poolCapacities->end() ? std::nullopt : std::optional<std::uint32_t>(found->second);
		}

		float ParsePoolCapacity(bool shorthand)
		{
			parsedPoolOperand = true;
			if (analysis)
				analysis->plan.hasPoolOperand = true;
			const size_t start = pos;
			migoto::NamespaceScanner scope;
			for (; pos < text->size(); ++pos) {
				const wchar_t ch = (*text)[pos];
				if (scope.Consume(ch, *text, pos))
					continue;
				if (iswspace(ch) || wcschr(L"[]()+*/%=<>!&|^~$@#,", ch) ||
					(ch == L'-' && text->compare(pos, 2, L"->") == 0))
					break;
			}
			const auto name = MigotoIniCommandListUtils::ToLower(text->substr(start, pos - start));
			if (context.iniEvaluation != IniEvaluation::Runtime || name.size() <= 4 || name.compare(0, 4, L"pool") ||
				(!shorthand && (pos + 6 > text->size() || _wcsnicmp(text->data() + pos, L"->size", 6)))) {
				ok = false;
				return 0.f;
			}
			if (!shorthand)
				pos += 6;
			if (mode == Mode::Validate) {
				if (analysis) {
					auto &pools = analysis->plan.namedPools;
					if (std::find(pools.begin(), pools.end(), name) == pools.end())
						pools.push_back(name);
				}
				return 0.f;
			}
			const auto size = FindPoolCapacity(name);
			if (!size)
				ok = false;
			return static_cast<float>(size.value_or(0));
		}

		float ParseTextureFilter(const std::wstring &name, bool candidateOnly)
		{
			const auto stage = Bunny::ShaderStageFromInitial(towlower(name.front()));
			uint32_t slot;
			if (context.iniEvaluation != IniEvaluation::Runtime || stage == SrvStage::Unknown ||
				name.size() < 5 || _wcsnicmp(name.c_str() + 1, L"s-t", 3) ||
				!MigotoIniCommandListUtils::ParseUnsignedSuffix(name, 4, &slot) || slot >= 128) {
				ok = false;
				return 0;
			}
			if (mode == Mode::Validate) {
				bindingProperties |= TextureFilterProperty | (stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties);
				if (analysis)
					analysis->Identifier(name, !candidateOnly);
				return 0;
			}
			if (context.textureFilter)
				return context.textureFilter(context.drawContext, stage, slot, candidateOnly);
			return candidateOnly ? 0.0f : std::numeric_limits<float>::quiet_NaN();
		}

		float ParsePrimaryValue()
		{
			SkipSpaces();
			if (Match(L"(")) {
				float value = ParseOr();
				if (!Match(L")"))
					ok = false;
				return value;
			}
			if (pos < text->size() && IsNumberStart((*text)[pos]))
				return ParseNumber();
			if (pos < text->size() && (*text)[pos] == L'#') {
				++pos;
				return ParsePoolCapacity(true);
			}
			if (pos + 4 <= text->size() && ((*text)[pos] == L'p' || (*text)[pos] == L'P') &&
				!_wcsnicmp(text->data() + pos, L"pool", 4))
				return ParsePoolCapacity(false);
			if (pos < text->size() && IsIdentifierStart((*text)[pos])) {
				const std::wstring name = ParseIdentifier();
				if (!Match(L"(")) {
					if (pos < text->size() && (*text)[pos] == L'-' && Match(L"->")) {
						if (context.iniEvaluation != IniEvaluation::Runtime || name.front() == L'$') {
							ok = false;
							return 0.f;
						}
						const size_t memberStart = pos;
						while (pos < text->size() && IsIdentifierChar((*text)[pos]))
							++pos;
						const auto member = MigotoIniCommandListUtils::ToLower(text->substr(memberStart, pos - memberStart));
						if (member == L"tocandidate")
							return ParseTextureFilter(name, true);
						const auto property = ParseResourceProperty(member);
						if (property == migoto::ResourceProperty::MatchFormat) {
							const auto key = MigotoIniCommandListUtils::ToLower(name);
							uint32_t slot = 0;
							if (key == L"od" || key == L"bb" || key == L"r_bb" || key == L"f_bb" || key == L"iniparams" ||
								key == L"cursor_mask" || key == L"cursor_color" ||
								(key.front() == L'o' && MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 1, &slot) && slot < 8) ||
								(key.compare(0, 2, L"so") == 0 && MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) && slot < 4))
								return ResourcePropertyResult::UNKNOWN;
						}
						const bool index = !_wcsicmp(name.c_str(), L"ib");
						if (index || !_wcsnicmp(name.c_str(), L"vb", 2)) {
							uint32_t slot = 0;
							const auto iaMember = member == L"offset" ? migoto::ResourceProperty::Offset : property;
							if (!iaMember || (!index && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(name, 2, &slot) || slot >= 32))) {
								ok = false;
								return 0;
							}
							if (*iaMember == migoto::ResourceProperty::MatchFormat)
								return ResourcePropertyResult::UNKNOWN;
							if (mode == Mode::Validate) {
								bindingProperties |= IaProperties;
								iaSlots |= std::uint64_t{1} << (index ? 32u : slot);
								return 0;
							}
							return context.iaProperty && context.call ? context.iaProperty(context.resourceContext,
								index ? std::nullopt : std::optional<unsigned>(slot), *iaMember, *context.call) :
								ResourcePropertyResult::RESOURCE_NOT_FOUND;
						}
						if (name.size() > 4 && name[2] == L'-') {
							const bool cbv = !_wcsnicmp(name.c_str() + 3, L"cb", 2);
							const bool uav = towlower(name[3]) == L'u';
							const auto slotProperty = cbv && member == L"offset" ? migoto::ResourceProperty::Offset : property;
							uint32_t slot;
							if (!slotProperty || !MigotoIniCommandListUtils::ParseUnsignedSuffix(name, cbv ? 5 : 4, &slot) ||
								slot >= (cbv ? 14u : uav ? 64u : 128u) ||
								(uav && (*slotProperty != migoto::ResourceProperty::MatchFormat ||
									(towlower(name[0]) != L'c' && towlower(name[0]) != L'p')))) {
								ok = false;
								return 0;
							}
							if (*slotProperty == migoto::ResourceProperty::MatchFormat)
								return ResourcePropertyResult::UNKNOWN;
							if (cbv) {
								if (*slotProperty == migoto::ResourceProperty::Stride)
									return ResourcePropertyResult::ConstantBufferStride;
								if (*slotProperty != migoto::ResourceProperty::ByteSize && *slotProperty != migoto::ResourceProperty::Offset) {
									ok = false;
									return 0;
								}
							}
							const auto stage = Bunny::ShaderStageFromInitial(towlower(name[0]));
							if (mode == Mode::Validate) {
								bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
								return 0;
							}
							return context.boundProperty ? context.boundProperty(context.resourceContext, stage, slot, *slotProperty, cbv) :
								ResourcePropertyResult::RESOURCE_NOT_FOUND;
						}
						if (!property ||
							(!MigotoIniCommandListUtils::StartsWithI(name, L"Resource") && _wcsicmp(name.c_str(), L"null"))) {
							ok = false;
							return 0.f;
						}
						if (mode == Mode::Validate) {
							if (analysis && _wcsicmp(name.c_str(), L"null")) {
								analysis->plan.namedPropertiesAreMatchFormats &= *property == migoto::ResourceProperty::MatchFormat;
								auto &names = analysis->plan.namedResources;
								const auto key = MigotoIniCommandListUtils::ToLower(name);
								if (std::find(names.begin(), names.end(), key) == names.end())
									names.push_back(key);
							}
							return 0.f;
						}
						if (!_wcsicmp(name.c_str(), L"null"))
							return *property == migoto::ResourceProperty::MatchFormat ? ResourcePropertyResult::UNKNOWN : ResourcePropertyResult::RESOURCE_NOT_FOUND;
						if (ok && context.resourceProperty) {
							const auto value = context.resourceProperty(context.resourceContext, name, context.iniNamespace, *property);
							if (value)
								return *value;
						}
						ok = false;
						return 0.f;
					}
					if (name.size() > 4 && name[0] != L'$' && name[2] == L'-')
						return ParseTextureFilter(name, false);
					float constant;
					switch (migoto::ReadGraphicsConstant(name, constant)) {
					case migoto::GraphicsConstant::Value:
						if (analysis)
							analysis->Literal(constant);
						return constant;
					case migoto::GraphicsConstant::Invalid:
						ok = false;
						return 0;
					case migoto::GraphicsConstant::Unmatched:
						break;
					}
					if (name.size() == 6 && _wcsicmp(name.c_str(), L"random") == 0) {
						ok = false;
						return 0.0f;
					}
					if (mode == Mode::Validate && context.iniEvaluation != IniEvaluation::Runtime &&
						!ValidUnscopedIdentifier(name))
						ok = false;
					if (analysis)
						analysis->Identifier(MigotoIniCommandListUtils::ToLower(name));
					return mode == Mode::Validate ? 0.0f : LookupIdentifier(name);
				}
				const auto normalized = MigotoIniCommandListUtils::ToLower(name);
				if (const auto property = GetPixelSrvProperty(normalized)) {
					const float slot = *property == PixelSrvProperty::ColorTargetCount ? 0.0f : ParseOr();
					if (!Match(L")") || context.iniEvaluation != IniEvaluation::Runtime)
						ok = false;
					if (analysis)
						analysis->Operator(normalized);
					if (!ok || mode == Mode::Validate || !context.pixelSrvProperty ||
						!(slot >= 0 && slot < 4294967296.0f) || std::floor(slot) != slot)
						return *property == PixelSrvProperty::ColorTargetCount ? -1.0f : 0.0f;
					const auto value = context.pixelSrvProperty(context.drawContext, static_cast<unsigned>(slot), *property);
					if (*property == PixelSrvProperty::ColorTargetCount && value == (std::numeric_limits<unsigned>::max)())
						return -1.0f;
					return static_cast<float>(value);
				}
				const bool random = normalized == L"random";
				const auto *function = random ? nullptr : migoto::unary::Find(normalized);
				if (!random && !function) {
					ok = false;
					return 0.0f;
				}
				if (analysis)
					analysis->Operator(normalized); // Function calls are never elided by DX11.
				const float argument = ParseOr();
				if (!Match(L")"))
					ok = false;
				if (!ok || mode == Mode::Validate)
					return 0.0f;
				if (!random)
					return function->evaluate(argument);

				if (context.iniEvaluation == IniEvaluation::FileCondition) {
					ok = false;
					return 0.0f;
				}

				return RandomExpressionValue(argument);
			}
			ok = false;
			return 0.0f;
		}

		bool MatchSingleBitOperator(wchar_t op)
		{
			SkipSpaces();
			if (pos >= text->size() || (*text)[pos] != op ||
				(pos + 1 < text->size() && (*text)[pos + 1] == op))
				return false;
			++pos;
			if (analysis)
				analysis->Operator(std::wstring_view(&op, 1));
			return true;
		}

		template <size_t N>
		bool Match(const wchar_t (&op)[N])
		{
			SkipSpaces();
			// All grammar operators are literals. Compare them directly instead
			// of constructing a temporary string at every precedence level.
			constexpr size_t length = N - 1;
			if (pos == text->size() || (*text)[pos] != op[0])
				return false;
			if constexpr (length > 1) {
				if (text->size() - pos < length || std::char_traits<wchar_t>::compare(text->data() + pos + 1, op + 1, length - 1) != 0)
					return false;
			}
			pos += length;
			if (analysis)
				analysis->Operator(std::wstring_view(op, length));
			return true;
		}

		void SkipSpaces()
		{
			while (pos < text->size() && ((*text)[pos] == L' ' || (*text)[pos] == L'\t'))
				++pos;
		}

		static bool IsNumberStart(wchar_t ch)
		{
			return (ch >= L'0' && ch <= L'9') || ch == L'.';
		}

		static std::optional<PixelSrvProperty> GetPixelSrvProperty(std::wstring_view name)
		{
			if (name == L"ps_srv_format") return PixelSrvProperty::Format;
			if (name == L"ps_srv_width") return PixelSrvProperty::Width;
			if (name == L"ps_srv_height") return PixelSrvProperty::Height;
			if (name == L"ps_srv_mips") return PixelSrvProperty::Mips;
			if (name == L"ps_declares_texture") return PixelSrvProperty::DeclaredTexture;
			if (name == L"draw_rt_count") return PixelSrvProperty::ColorTargetCount;
			return std::nullopt;
		}

		static bool IsIdentifierStart(wchar_t ch)
		{
			return ch == L'$' || ch == L'_' ||
				(ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
		}

		static bool IsIdentifierChar(wchar_t ch)
		{
			// '\\' is legal inside namespaced variable references of the form
			// $\namespace\var (DX11 CommandList.cpp tokenizes them the same
			// way); no expression operator uses it.
			return IsIdentifierStart(ch) || ch == L'\\' ||
				(ch >= L'0' && ch <= L'9');
		}

		float ParseNumber()
		{
			float value;
			size_t length;
			if (!migoto::ReadExpressionNumber(std::wstring_view(*text).substr(pos), value, length, true)) {
				ok = false;
				return 0.0f;
			}
			pos += length;
			if (analysis)
				analysis->Literal(value);
			return mode == Mode::Validate ? 0.0f : value;
		}

		std::wstring ParseIdentifier()
		{
			size_t start = pos;
			if ((*text)[pos] == L'$') {
				pos = migoto::VariableTokenEnd(*text, pos + 1, true);
				return text->substr(start, pos - start);
			}
			while (pos < text->size() && IsIdentifierChar((*text)[pos]))
				++pos;
			// A contiguous stage/register spelling is a target. A spaced minus remains subtraction.
			if (pos == start + 2 && pos + 2 < text->size() && (*text)[pos] == L'-' &&
				towlower((*text)[start + 1]) == L's' && Bunny::ShaderStageFromInitial(towlower((*text)[start])) != SrvStage::Unknown) {
				size_t digits = pos + 1;
				if (towlower((*text)[digits]) == L't' || towlower((*text)[digits]) == L'u')
					++digits;
				else if (!_wcsnicmp(text->c_str() + digits, L"cb", 2))
					digits += 2;
				size_t end = digits;
				while (end < text->size() && (*text)[end] >= L'0' && (*text)[end] <= L'9')
					++end;
				const bool texture = towlower((*text)[pos + 1]) == L't';
				if (digits > pos + 1 && end > digits && (text->compare(end, 2, L"->") == 0 ||
					(texture && (end == text->size() || !IsIdentifierChar((*text)[end])))))
					pos = end;
			}
			// DX11 permits UTF and hyphens in resource section names. Consume
			// an extended spelling only when it is followed by member access.
			if (pos < text->size() && pos - start >= 8 && _wcsnicmp(text->data() + start, L"resource", 8) == 0) {
				for (size_t end = pos; end < text->size(); ++end) {
					const wchar_t c = (*text)[end];
					if (c == L'-' && end + 1 < text->size() && (*text)[end + 1] == L'>') {
						pos = end;
						break;
					}
					if (iswspace(c) || wcschr(L"[]()+*/%=<>!&|^~$@#", c))
						break;
				}
			}
			return text->substr(start, pos - start);
		}

		bool ValidUnscopedIdentifier(const std::wstring &raw)
		{
			const auto name = MigotoIniCommandListUtils::ToLower(raw);
			if (name.front() == L'$') {
				if (const auto *globals = context.initializing)
					return FindGlobal(*globals, name, context.iniNamespace) != globals->values.end();
				std::lock_guard lock(VariableStore::globalsMutex);
				const auto &globals = VariableStore::current;
				return FindGlobal(globals, name, context.iniNamespace) != globals.values.end();
			}
			if (name == L"inf" || name == L"infinity" || name == L"nan")
				return true;
			migoto::IniParameterName parameter;
			if (migoto::ParseIniParameterName(name.c_str(), parameter))
				return true;
			const auto type = lookup_enum_val(ParamOverrideTypeNames, name.c_str(), ParamOverrideType::INVALID);
			if (type == ParamOverrideType::RES_WIDTH || type == ParamOverrideType::RES_HEIGHT || type == ParamOverrideType::EFFECTIVE_DPI)
				usesWindowSnapshot = true;
			return migoto::AllowedOutsideCommandList(type);
		}

		float LookupIdentifier(const std::wstring &name)
		{
			if (context.iniEvaluation == IniEvaluation::Setting || context.iniEvaluation == IniEvaluation::FileCondition) {
				if (name == L"sli" || name == L"stereo_active" || name == L"stereo_available")
					return 0;
				// DX11 accepts hunting here; frame_analysis requires command-list scope.
				if (name == L"hunting") {
					if (LookupVariable(context, L"hunting") == 0)
						return 0;
				}
				const bool snapshot = context.iniEvaluation == IniEvaluation::Setting &&
					(name.front() == L'$' || name == L"time" || name == L"frame_number");
				if (!snapshot && name != L"inf" && name != L"infinity" && name != L"nan") {
					ok = false;
					return 0;
				}
			}
			bool missing = false;
			const auto value = LookupVariable(context, name, &timingSample,
				context.requireDeclaredVariables && name.front() == L'$' ? &missing : nullptr);
			if (missing)
				ok = false;
			return static_cast<float>(value);
		}
	};

	static bool ValidKeyCondition(const std::wstring &text, std::wstring_view iniNamespace, bool &usesWindowSnapshot,
		GlobalVariables *declarations = nullptr)
	{
		ExpressionContext context;
		context.initializing = declarations;
		context.iniNamespace = iniNamespace;
		context.iniEvaluation = IniEvaluation::KeyCondition;
		ExpressionParser syntax(text, context, ExpressionParser::Mode::Validate);
		syntax.Parse();
		if (syntax.ok && syntax.usesWindowSnapshot)
			usesWindowSnapshot = true;
		return syntax.ok;
	}

	static std::optional<float> ReadStaticIniExpression(const std::wstring &text, std::wstring_view iniNamespace = {},
		std::optional<unsigned> huntingMode = {}, GlobalVariables *declarations = nullptr)
	{
		ExpressionContext context;
		context.initializing = declarations;
		context.requireDeclaredVariables = true;
		context.iniEvaluation = IniEvaluation::Setting;
		context.huntingMode = huntingMode;
		context.iniNamespace = iniNamespace;
		if (!ExpressionParser::ValidSyntax(text, context))
			return {};
		ExpressionParser parser(text, context, ExpressionParser::Mode::Validated);
		const float value = parser.Parse();
		return parser.ok ? std::optional<float>{value} : std::nullopt;
	}

	static migoto::IncludeDecision ReadIncludeCondition(const std::wstring &text, unsigned huntingMode)
	{
		const auto normalized = MigotoIniCommandListUtils::ToLower(text);
		ExpressionContext context;
		context.iniEvaluation = IniEvaluation::FileCondition;
		context.huntingMode = huntingMode;
		ExpressionParser parser(normalized, context, ExpressionParser::Mode::Validated);
		return migoto::EvaluateIncludeCondition(
			[&] { return ExpressionParser::ValidSyntax(normalized, context); },
			[&](float &value) { value = parser.Parse(); return parser.ok; });
	}

	static std::optional<float> ReadStaticIniFloat(const std::wstring &text, std::wstring_view iniNamespace = {},
		std::optional<unsigned> huntingMode = {}, GlobalVariables *declarations = nullptr)
	{
		float value;
		if (migoto::ReadIniFloatLiteral(text.c_str(), value))
			return value;
		return ReadStaticIniExpression(text, iniNamespace, huntingMode, declarations);
	}

	static std::optional<int> ReadStaticIniInteger(const std::wstring &text, std::wstring_view iniNamespace = {},
		std::optional<unsigned> huntingMode = {}, GlobalVariables *declarations = nullptr)
	{
		int value;
		if (migoto::ReadIniIntegerLiteral(text.c_str(), value))
			return value;
		if (const auto expression = ReadStaticIniExpression(text, iniNamespace, huntingMode, declarations)) {
			migoto::ConvertExpressionToInt(*expression, value);
			return value;
		}
		return {};
	}

	// The caller supplies trimmed, lowercase INI text, as in DX11 ParseBoolValue.
	static std::optional<bool> ReadStaticIniBoolean(const std::wstring &text, std::wstring_view iniNamespace = {},
		std::optional<unsigned> huntingMode = {}, GlobalVariables *declarations = nullptr)
	{
		bool value;
		if (migoto::ReadIniBooleanAlias(text, value))
			return value;
		if (auto expression = ReadStaticIniExpression(text, iniNamespace, huntingMode, declarations))
			return migoto::IniBooleanValue(*expression);
		return {};
	}

	// EarlyConfigRegistries in DX11 hides the outgoing Mod variables before
	// reading early INI settings. Reject unbound names before
	// evaluating the rest of the expression, including random().
	static std::optional<bool> ReadEarlyIniBoolean(const std::wstring &text)
	{
		if (text.find(L'$') != std::wstring::npos)
			return {};
		return ReadStaticIniBoolean(MigotoIniCommandListUtils::ToLower(text));
	}

	static std::optional<int> ReadEarlyIniInteger(const std::wstring &text, std::optional<unsigned> huntingMode = {})
	{
		if (text.find(L'$') != std::wstring::npos)
			return {};
		return ReadStaticIniInteger(MigotoIniCommandListUtils::ToLower(text), {}, huntingMode);
	}

	class BranchFrame
	{
	public:
		bool parentActive = true;
		bool active = true;
		bool branchTaken = false;
	};

	// Defer expression evaluation in the originating INI namespace.
	class PostAssignment
	{
	public:
		std::wstring name;
		std::wstring expression;
		std::wstring iniNamespace;
	};

	class State
	{
	public:
		std::vector<std::unordered_map<std::wstring, double>> localScopes;
		DrawCallParameters call;
		std::optional<DrawDispatchNumbers> callNumbers;
		std::optional<unsigned> huntingMode;
		GlobalVariables *initializing = nullptr;
		const void *resourceContext = nullptr;

		ResourcePropertyReader resourceProperty = nullptr;
		BoundPropertyReader boundProperty = nullptr;
		TextureFilterReader textureFilter = nullptr;
		IaPropertyReader iaProperty = nullptr;
		ScissorReader scissor = nullptr;
		bool (*resourceDeclared)(const void *, const std::wstring &, std::wstring_view, bool matchFormatOnly) = nullptr;
		float (*shaderFilter)(const void *, size_t stage) = nullptr;
		bool (*drawHasOverride)(void *) = nullptr;
		std::uint64_t (*pixelSrvProperty)(void *, unsigned, PixelSrvProperty) = nullptr;
		void *drawContext = nullptr;
		float *localIniParams = nullptr;
		unsigned localIniParamSlots = 0;
		bool computeDispatchSucceeded = false;
		std::vector<BranchFrame> branches;
		std::vector<PostAssignment> postAssignments;

		void PushLocalScope()
		{
			localScopes.emplace_back();
		}

		void PopLocalScope()
		{
			if (!localScopes.empty())
				localScopes.pop_back();
		}

		bool Active() const
		{
			return branches.empty() ? true : branches.back().active;
		}

		ExpressionContext Context(std::wstring_view iniNamespace = {})
		{
			ExpressionContext context;
			context.localScopes = &localScopes;
			context.call = &call;
			context.callNumbers = callNumbers ? &*callNumbers : nullptr;
			context.iniNamespace = iniNamespace;
			context.initializing = initializing;
			context.huntingMode = huntingMode;
			context.resourceContext = resourceContext;
			context.resourceProperty = resourceProperty;
			context.boundProperty = boundProperty;
			context.textureFilter = textureFilter;
			context.iaProperty = iaProperty;
			context.scissor = scissor;
			context.resourceDeclared = resourceDeclared;
			context.shaderFilter = shaderFilter;
			context.drawHasOverride = drawHasOverride;
			context.pixelSrvProperty = pixelSrvProperty;
			context.drawContext = drawContext;
			context.localIniParams = localIniParams;
			context.localIniParamSlots = localIniParamSlots;
			context.computeDispatchSucceeded = computeDispatchSucceeded;
			return context;
		}

		double Evaluate(const std::wstring &expression, std::wstring_view iniNamespace = {})
		{
			ExpressionParser parser(expression, Context(iniNamespace));
			return parser.Parse();
		}

		bool EvaluateBool(const std::wstring &expression, std::wstring_view iniNamespace = {})
		{
			return Truthy(Evaluate(expression, iniNamespace));
		}

		void DeclareLocal(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			if (localScopes.empty())
				PushLocalScope();
			const auto name = ExtractVariableName(key);
			if (migoto::ValidVariableName(name)) {
				const auto key = iniNamespace.empty() ? name : migoto::NamespacedVariable(name, iniNamespace);
				localScopes.back()[key] = value.empty() ? 0.0 : Evaluate(value, iniNamespace);
			}
		}

		void Assign(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			const auto name = ExtractVariableName(key);
			if (!name.empty())
				AssignExpression(name, value, iniNamespace);
		}

		void AssignSymbol(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			AssignExpression(NormalizeVariableName(key), value, iniNamespace);
		}

		void AssignExpression(const std::wstring &name, const std::wstring &expression, std::wstring_view iniNamespace)
		{
			if (name.empty())
				return;
			const auto context = Context(iniNamespace);
			const auto read = [&]() -> std::optional<float> {
				if (expression.empty())
					return 0.f;
				ExpressionParser parser(expression, context);
				const float value = parser.Parse();
				if (parser.RejectedPoolOperand())
					return {};
				return value;
			};
			migoto::IniParameterName parameter{};
			if (localIniParams && migoto::ParseIniParameterName(name.c_str(), parameter)) {
				if (static_cast<unsigned>(parameter.index) < localIniParamSlots) {
					if (const auto value = read())
						localIniParams[IniParamComponentOffset(parameter)] = *value;
				}
				return;
			}
			if (auto *local = FindLocal(context, name)) {
				if (const auto value = read())
					*local = *value;
				return;
			}
			if (IsLockedGlobal(context, name))
				return;
			if (const auto value = read())
				SetScopedGlobal(context, name, *value);
		}

		void QueuePostAssign(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			const auto text = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(key));
			const auto name = text.rfind(L"post ", 0) == 0 ?
				MigotoIniCommandListUtils::Trim(text.substr(5)) : text;
			if ((!name.empty() && name.front() == L'$') || MigotoIniCommandListUtils::IsShaderConstantKey(name))
				postAssignments.push_back({name, value, std::wstring(iniNamespace)});
		}

		void FlushPostAssignments(size_t first = 0)
		{
			for (size_t i = first; i < postAssignments.size(); ++i) {
				const auto &assignment = postAssignments[i];
				AssignExpression(assignment.name, assignment.expression, assignment.iniNamespace);
			}
			postAssignments.resize(first);
		}

		void ApplyControlFlow(const std::wstring &rawLine, std::wstring_view iniNamespace = {})
		{
			std::wstring line = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(rawLine));
			if (line.rfind(L"if ", 0) == 0) {
				bool parent = Active();
				bool condition = parent && EvaluateBool(line.substr(3), iniNamespace);
				BranchFrame frame;
				frame.parentActive = parent;
				frame.active = condition;
				frame.branchTaken = condition;
				branches.push_back(frame);
				return;
			}
			if (line.rfind(L"elif ", 0) == 0 || line.rfind(L"else if ", 0) == 0) {
				if (branches.empty())
					return;
				BranchFrame &frame = branches.back();
				size_t prefix = line.rfind(L"elif ", 0) == 0 ? 5 : 8;
				bool condition = frame.parentActive && !frame.branchTaken && EvaluateBool(line.substr(prefix), iniNamespace);
				frame.active = condition;
				frame.branchTaken = frame.branchTaken || condition;
				return;
			}
			if (line == L"else") {
				if (branches.empty())
					return;
				BranchFrame &frame = branches.back();
				frame.active = frame.parentActive && !frame.branchTaken;
				frame.branchTaken = true;
				return;
			}
			if (line == L"endif") {
				if (!branches.empty())
					branches.pop_back();
			}
		}
	};

	static bool Truthy(double value)
	{
		return value != 0.0;
	}

	static double EvaluateExpression(ExpressionContext context, const std::wstring &expression)
	{
		ExpressionParser parser(expression, context);
		return parser.Parse();
	}

	static std::wstring NormalizeVariableName(const std::wstring &value)
	{
		auto name = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(value));
		if (name.empty() || (name[0] != L'x' && name[0] != L'y' && name[0] != L'z' && name[0] != L'w'))
			return name;
		if (name.size() == 1) {
			name.push_back(L'0');
			return name;
		}
		// Only a leading zero, whitespace or sign can spell an index differently.
		if ((name[1] == L'0' && name.size() > 2) || name[1] == L'+' || name[1] == L'-' || std::iswspace(name[1])) {
			migoto::IniParameterName parameter;
			if (migoto::ParseIniParameterName(name.c_str(), parameter))
				return std::wstring(1, parameter.component) + std::to_wstring(parameter.index);
		}
		return name;
	}

	// Cold path: runs once per referenced variable per command-list execution,
	// so a linear scan over the ~22 per-frame variable names is fine. The flag
	// gate first makes the common case (already referenced) a single relaxed
	// load.
	static void MarkFrameVariableReferenced(const std::wstring &normalized, GlobalVariables *initializing)
	{
		if (initializing ? initializing->referencedFrameVariable : VariableStore::frameVariableReferenced.load(std::memory_order_relaxed))
			return;
		static const wchar_t *const kFrameVariables[] = {
			L"window_width", L"window_height",
			L"res_width", L"res_height",
			L"rt_width", L"rt_height",
			L"cursor_screen_x", L"cursor_screen_y",
			L"cursor_window_x", L"cursor_window_y",
			L"cursor_x", L"cursor_y",
			L"cursor_showing", L"cursor_visible",
			L"cursor_hotspot_x", L"cursor_hotspot_y",
			L"effective_dpi", L"sli",
			L"stereo_active", L"stereo_available",
		};
		for (const wchar_t *candidate : kFrameVariables) {
			if (normalized == candidate) {
				if (initializing)
					initializing->referencedFrameVariable = true;
				else
					VariableStore::frameVariableReferenced.store(1, std::memory_order_release);
				return;
			}
		}
	}

	static std::wstring ExtractVariableName(const std::wstring &key)
	{
		std::wstring text = MigotoIniCommandListUtils::ToLower(MigotoIniCommandListUtils::Trim(key));
		const wchar_t *prefixes[] = { L"post ", L"local ", L"global persist ", L"global ", L"persist " };
		for (const wchar_t *prefix : prefixes) {
			std::wstring p(prefix);
			if (text.rfind(p, 0) == 0) {
				text = MigotoIniCommandListUtils::Trim(text.substr(p.size()));
				break;
			}
		}
		return text.empty() || text[0] != L'$' ? L"" : text;
	}

	static double *FindLocal(ExpressionContext context, const std::wstring &name,
		const std::wstring *preparedQualified = nullptr)
	{
		if (!context.localScopes || name.size() < 2 || name[0] != L'$' || name[1] == L'\\')
			return nullptr;
		std::wstring qualified;
		const std::wstring *key = preparedQualified;
		for (auto scope = context.localScopes->rbegin(); scope != context.localScopes->rend(); ++scope) {
			if (scope->empty())
				continue;
			if (!key && !context.iniNamespace.empty()) {
				qualified = migoto::NamespacedVariable(name, context.iniNamespace);
				key = &qualified;
			}
			auto found = scope->find(key && !key->empty() ? *key : name);
			if (found != scope->end())
				return &found->second;
		}
		return nullptr;
	}

	static unsigned IniParamComponentOffset(const migoto::IniParameterName &name)
	{
		return static_cast<unsigned>(name.index) * 4 +
			static_cast<unsigned>(std::wstring_view(L"xyzw").find(name.component));
	}

	static double LookupVariable(ExpressionContext context, const std::wstring &name,
		std::optional<FrameTiming> *timingSample = nullptr, bool *missing = nullptr)
	{
		std::wstring normalized = NormalizeVariableName(name);
		if (auto *local = FindLocal(context, normalized))
			return *local;
		migoto::IniParameterName parameter{};
		if (context.localIniParams && migoto::ParseIniParameterName(normalized.c_str(), parameter))
			return static_cast<unsigned>(parameter.index) < context.localIniParamSlots ?
				context.localIniParams[IniParamComponentOffset(parameter)] : 0.0;

		if (normalized == L"hunting") {
			if (context.huntingMode)
				return *context.huntingMode;
			const auto *read = runtimeDiagnostics.load(std::memory_order_acquire);
			return read ? read->huntingMode() : 0;
		}
		if (normalized == L"effective_dpi") {
			MarkFrameVariableReferenced(normalized, context.initializing);
			const auto *read = runtimeDiagnostics.load(std::memory_order_acquire);
			return read ? read->effectiveDpi() : 96;
		}
		if (normalized == L"frame_analysis") {
			const auto *read = runtimeDiagnostics.load(std::memory_order_acquire);
			return read && read->frameAnalysis();
		}
		if (!normalized.empty() && (normalized.front() == L't' || normalized.front() == L'f')) {
			if (const auto field = FrameTiming::Find(normalized)) {
				if (!timingSample)
					return frameTiming.load(std::memory_order_acquire).*field;
				if (!*timingSample)
					timingSample->emplace(frameTiming.load(std::memory_order_acquire));
				return (**timingSample).*field;
			}
		}
		if (!normalized.empty() && normalized.front() != L'$') {
			if (normalized.compare(0, 7, L"scissor") == 0) {
				unsigned slot = 0;
				const auto edge = normalized.compare(0, 8, L"scissor_") == 0 ? migoto::ScissorEdge(normalized.c_str() + 8) :
					migoto::ParseIndexedScissor(normalized, slot);
				if (edge != ParamOverrideType::INVALID)
					return context.scissor ? context.scissor(context.resourceContext, slot, edge) : 0.0f;
			}
			if (const auto stage = migoto::ShaderFilterStage(normalized); stage != std::wstring_view::npos)
				return context.shaderFilter ? context.shaderFilter(context.resourceContext, stage) : 0.0f;
			static constexpr DrawCallParameters noCall{};
			const auto &call = context.call ? *context.call : noCall;
			if (normalized == L"draw_has_override")
				return !context.drawHasOverride || call.type == DrawCall::Invalid ||
					call.type == DrawCall::Dispatch || call.type == DrawCall::DispatchIndirect ||
					context.drawHasOverride(context.drawContext);
			if (normalized == L"draw_type") return static_cast<float>(call.type);
			if (normalized == L"draw_number") return context.callNumbers ?
				static_cast<float>(context.callNumbers->draw) : std::numeric_limits<float>::quiet_NaN();
			if (normalized == L"dispatch_number") return context.callNumbers ?
				static_cast<float>(context.callNumbers->dispatch) : std::numeric_limits<float>::quiet_NaN();
			if (normalized == L"compute_dispatch_succeeded") return context.computeDispatchSucceeded;
			if (normalized == L"vertex_count") return static_cast<float>(call.VertexCount);
			if (normalized == L"index_count") return static_cast<float>(call.IndexCount);
			if (normalized == L"instance_count") return static_cast<float>(call.InstanceCount);
			if (normalized == L"first_vertex") return static_cast<float>(call.FirstVertex);
			if (normalized == L"first_index") return static_cast<float>(call.FirstIndex);
			if (normalized == L"first_instance") return static_cast<float>(call.FirstInstance);
			if (normalized == L"thread_group_count_x") return static_cast<float>(call.ThreadGroupCountX);
			if (normalized == L"thread_group_count_y") return static_cast<float>(call.ThreadGroupCountY);
			if (normalized == L"thread_group_count_z") return static_cast<float>(call.ThreadGroupCountZ);
			if (normalized == L"indirect_offset") return static_cast<float>(call.IndirectOffset);
			if (normalized.size() == 8 && normalized.compare(0, 7, L"ps_hash") == 0 &&
				normalized.back() >= L'0' && normalized.back() <= L'3')
				return static_cast<std::uint16_t>(call.PixelShaderHash >> (16 * (normalized.back() - L'0')));
		}
		if (normalized == L"inf" || normalized == L"infinity")
			return std::numeric_limits<double>::infinity();
		if (normalized == L"nan")
			return std::numeric_limits<double>::quiet_NaN();

		if (!normalized.empty() && normalized.front() != L'$')
			MarkFrameVariableReferenced(normalized, context.initializing);

		auto read = [&](const GlobalVariables &globals) {
			const auto found = FindGlobal(globals, normalized, context.iniNamespace);
			if (found != globals.values.end())
				return found->second;
			if (missing)
				*missing = true;
			return 0.0;
		};
		if (context.initializing)
			return read(*context.initializing);
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return read(VariableStore::current);
	}

	static auto FindGlobal(const GlobalVariables &globals, const std::wstring &name, std::wstring_view iniNamespace,
		const std::wstring *preparedQualified = nullptr)
		-> std::unordered_map<std::wstring, double>::const_iterator
	{
		if (!iniNamespace.empty() && name.size() > 1 && name[0] == L'$' && name[1] != L'\\') {
			const auto found = preparedQualified ? globals.values.find(*preparedQualified) :
				globals.values.find(migoto::NamespacedVariable(name, iniNamespace));
			if (found != globals.values.end())
				return found;
		}
		return globals.values.find(name);
	}

	static double ReadPreparedUserVariable(ExpressionContext context, const std::wstring &name,
		const std::wstring *qualified)
	{
		if (const auto *local = FindLocal(context, name, qualified))
			return *local;
		const auto read = [&](const GlobalVariables &globals) {
			const auto it = FindGlobal(globals, name, context.iniNamespace, qualified);
			return it == globals.values.end() ? 0.0 : it->second;
		};
		if (context.initializing)
			return read(*context.initializing);
		std::lock_guard lock(VariableStore::globalsMutex);
		return read(VariableStore::current);
	}

	static std::wstring ResolveGlobalName(const std::wstring &name, std::wstring_view iniNamespace)
	{
		std::lock_guard lock(VariableStore::globalsMutex);
		const auto &globals = VariableStore::current;
		const auto found = FindGlobal(globals, name, iniNamespace);
		return found == globals.values.end() ? name : found->first;
	}

	static bool IsLockedGlobal(ExpressionContext context, const std::wstring &name)
	{
		auto test = [&](const GlobalVariables &globals) {
			if (globals.locked.empty())
				return false;
			const auto found = FindGlobal(globals, name, context.iniNamespace);
			return found != globals.values.end() && globals.locked.count(found->first) != 0;
		};
		if (context.initializing)
			return test(*context.initializing);
		if (!hasLockedGlobals.load(std::memory_order_acquire))
			return false;
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return test(VariableStore::current);
	}

	static void SetScopedGlobal(ExpressionContext context, const std::wstring &name, double value, bool requireDeclared = false)
	{
		auto write = [&](GlobalVariables &globals) {
			const auto found = FindGlobal(globals, name, context.iniNamespace);
			if (requireDeclared && found == globals.values.end())
				return;
			const auto &key = found == globals.values.end() ? name : found->first;
			if (!globals.locked.empty() && globals.locked.count(key))
				return;
			if ((found == globals.values.end() || found->second != value) && globals.persistentKeys.count(key)) {
				if (context.initializing)
					globals.initializationPersistDirty = true;
				else
					MarkPersistChangedLocked();
			}
			globals.values[key] = value;
		};
		if (context.initializing) {
			write(*context.initializing);
			return;
		}
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		write(VariableStore::current);
	}

	static void SetGlobal(const std::wstring &name, double value)
	{
		SetScopedGlobal({}, NormalizeVariableName(name), value);
	}

	static void CopyGlobals(std::unordered_map<std::wstring, double> *out)
	{
		if (out) {
			std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
			*out = VariableStore::current.values;
		}
	}

	enum class UnknownSettingsPolicy { Observe, Preserve, ClearUnchanged };

	enum class SettingsPublishStatus { Applied, SaveFailed, WipeFailed, ChangedDuringLoad };

	class SettingsReloadSnapshot
	{
	public:
		std::optional<uint64_t> revision;
		std::wstring wipePath;
	};

	static SettingsReloadSnapshot BeginSettingsReload(bool wipe = false)
	{
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return { VariableStore::settingsRevision, wipe ? VariableStore::current.savePath : std::wstring{} };
	}

	static void MarkPersistChangedLocked()
	{
		++VariableStore::settingsRevision;
		VariableStore::persistDirty.store(1, std::memory_order_release);
	}

	class SettingsLoadResult
	{
	public:
		SettingsPublishStatus status = SettingsPublishStatus::Applied;
		DWORD fileError = ERROR_SUCCESS;
		bool cleanupArmed = false;
		size_t unknown = 0;
		size_t removed = 0;
	};

	static SettingsLoadResult PublishGlobals(GlobalVariables globals,
		UnknownSettingsPolicy policy = UnknownSettingsPolicy::Observe,
		const SettingsReloadSnapshot &reload = {})
	{
		SettingsLoadResult result;
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		auto &live = VariableStore::current;
		const bool wiping = !reload.wipePath.empty();
		const bool stale = reload.revision && *reload.revision != VariableStore::settingsRevision;
		if (stale || (wiping && (!reload.revision || reload.wipePath != live.savePath)) ||
			(reload.revision && !wiping && !live.savePath.empty() && PersistDirty())) {
			result.status = SettingsPublishStatus::ChangedDuringLoad;
			return result;
		}
		if (wiping) {
			// The generation check also protects ownership. Serialize the delete
			// and swap with autosave so the discarded values cannot be resurrected.
			result.fileError = migoto::RemoveSavedSettingsFile(live.savePath);
			if (result.fileError != ERROR_SUCCESS) {
				result.status = SettingsPublishStatus::WipeFailed;
				return result;
			}
		} else if (policy != UnknownSettingsPolicy::Observe) {
			auto &snapshot = globals.confirmedUnknowns;
			result.unknown = snapshot.size();
			const auto action = migoto::CompareUnknownSettings(policy == UnknownSettingsPolicy::ClearUnchanged,
				snapshot, globals.saveOwner == live.saveOwner ? &live.confirmedUnknowns : nullptr);
			if (action == migoto::UnknownSettingsAction::Remove) {
				for (const auto &[name, bits] : snapshot)
					globals.savedUnknowns.erase(name);
				result.removed = snapshot.size();
				snapshot.clear();
			}
			result.cleanupArmed = policy == UnknownSettingsPolicy::ClearUnchanged && !snapshot.empty();
			if (action != migoto::UnknownSettingsAction::Keep &&
				!WriteSettingsFile(globals, globals.savePath, true)) {
				result.status = SettingsPublishStatus::SaveFailed;
				result.removed = 0;
				return result;
			}
		}
		std::swap(live, globals);
		++VariableStore::settingsRevision;
		VariableStore::frameVariableReferenced.store(live.referencedFrameVariable, std::memory_order_release);
		runtimeShortcuts.store(live.shortcuts, std::memory_order_release);
		hasLockedGlobals.store(!live.locked.empty(), std::memory_order_release);
		VariableStore::persistDirty.store(live.initializationPersistDirty, std::memory_order_release);
		return result;
	}

	inline static std::atomic<bool> hasLockedGlobals{false};
	inline static std::mutex poolRegistryMutex;
	inline static std::shared_ptr<const PoolCapacities> runtimePoolCapacities;

	// True once a config has registered at least one persist declaration; the
	// offline persistence test uses it to prove the registry was rebuilt.
	static bool HasPersistedVariables()
	{
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return !VariableStore::current.persistentNames.empty();
	}

	// Fast, lock-free "is there anything to write" probe for the per-frame
	// autosave check.
	static bool PersistDirty()
	{
		return VariableStore::persistDirty.load(std::memory_order_acquire) != 0;
	}

	static void ClearPersistDirty()
	{
		VariableStore::persistDirty.store(0, std::memory_order_release);
	}

	// Split form of the resolved persist path, for the writer.
	class PersistTarget
	{
	public:
		std::wstring directory;
		std::wstring fileName;
	};

	// Splits a resolved user-config path into the directory and file name the
	// save side needs.
	static PersistTarget MakePersistTarget(const std::wstring &path)
	{
		PersistTarget target;
		const size_t separator = path.find_last_of(L"\\/");
		if (separator == std::wstring::npos) {
			target.fileName = path;
			return target;
		}
		target.directory = path.substr(0, separator);
		target.fileName = path.substr(separator + 1);
		return target;
	}

	// Optional sink for persist-save failure diagnostics. This header is shared
	// and has no logger of its own; the DX12 runtime installs a sink that writes
	// to d3d12_log.txt. Without one (tests, early startup) the failure still
	// goes to stderr instead of being silent.
	using PersistFailureSink = void (*)(const char *stage, const wchar_t *path, int error);
	inline static std::atomic<PersistFailureSink> persistFailureSink{nullptr};

	static void SetPersistFailureSink(PersistFailureSink sink)
	{
		persistFailureSink = sink;
	}

	static void ReportPersistFailure(const char *stage, const std::wstring &path, int error)
	{
		if (const auto sink = persistFailureSink.load(std::memory_order_acquire)) {
			sink(stage, path.c_str(), error);
			return;
		}
		fprintf(stderr, "persist save failed at %s (error %d): %ls\n",
			stage ? stage : "", error, path.c_str());
	}

	static bool SaveCurrentIfDirty(std::wstring &savedPath)
	{
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		const auto &path = VariableStore::current.savePath;
		if (!PersistDirty() || path.empty())
			return true;
		if (!WriteSettingsLocked(path))
			return false;
		savedPath = path;
		return true;
	}

	static bool SavePersistedVariables(const PersistTarget &target)
	{
		if (target.directory.empty() || target.fileName.empty())
			return false;
		std::wstring path = target.directory;
		if (path.back() != L'\\' && path.back() != L'/')
			path += L'\\';
		path += target.fileName;
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return WriteSettingsLocked(path);
	}

	// Write live mutable declarations in their registration order. A failed
	// write, close or replacement leaves the old file and dirty flag intact.
	static bool WriteSettingsLocked(const std::wstring &path)
	{
		const auto &globals = VariableStore::current;
		const bool hasUnknowns = !globals.savedUnknowns.empty() &&
			globals.saveOwner == migoto::NormalizePersistentConfigPath(path);
		if (globals.persistentNames.empty() && !hasUnknowns) {
			ClearPersistDirty();
			return false;
		}
		if (!WriteSettingsFile(globals, path, hasUnknowns))
			return false;
		++VariableStore::settingsRevision;
		ClearPersistDirty();
		return true;
	}

	static bool WriteSettingsFile(const GlobalVariables &globals, const std::wstring &path, bool includeUnknowns)
	{
		migoto::StagedFile staged;
		FILE *file = nullptr;
		const int opened = staged.Open(&file, path, [](FILE **out, const wchar_t *candidate, const wchar_t *) {
			*out = _wfsopen(candidate, L"wx", _SH_DENYRW);
			return *out ? 0 : errno;
		});
		if (opened) {
			ReportPersistFailure("fopen", path, opened);
			return false;
		}

		// This file is the only copy of the user's persisted settings, so every
		// stdio step is checked. A failed write/flush/close keeps the dirty flag
		// armed and reports one line to the platform log; the next autosave or
		// reload then retries the complete file. The success-path bytes are the
		// same DX11-compatible format as before this check.
		bool ok = true;
		const char *failedStage = "fputs";
		if (fputs("; AUTOMATICALLY GENERATED FILE - DO NOT EDIT\n"
		      ";\n"
		      "; 3DMigoto will overwrite this file whenever any persistent settings are\n"
		      "; altered by hot key or command list. Tag global variables with the \"persist\"\n"
		      "; keyword to save them in this file. Use the post keyword in the [Constants]\n"
		      "; command list if you need to do any intialisation after this file is loaded.\n"
		      ";\n"
		      "[Constants]\n", file) < 0) {
			ok = false;
		}

		auto writeValue = [&](const std::wstring &name, double value) {
			const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.c_str(), -1,
				nullptr, 0, nullptr, nullptr);
			std::string utf8(size, '\0');
			if (!size || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.c_str(), -1,
				utf8.data(), size, nullptr, nullptr)) {
				failedStage = "UTF-8";
				return false;
			}
			failedStage = "fprintf_s";
			return fprintf_s(file, "%s = %.9g\n", utf8.c_str(), value) >= 0;
		};
		for (const auto &name : globals.persistentNames) {
			if (!ok)
				break;
			ok = writeValue(name, globals.values.at(name));
		}
		if (includeUnknowns) {
			for (const auto &[name, value] : globals.savedUnknowns) {
				if (!ok)
					break;
				ok = writeValue(name, value);
			}
		}

		if (ferror(file)) {
			if (ok)
				failedStage = "ferror";
			ok = false;
		}
		if (fflush(file) != 0) {
			if (ok)
				failedStage = "fflush";
			ok = false;
		}
		if (fclose(file) != 0) {
			if (ok)
				failedStage = "fclose";
			ok = false;
		}
		if (!ok) {
			ReportPersistFailure(failedStage, path, errno);
			return false;
		}

		if (const auto error = staged.Replace(path)) {
			ReportPersistFailure("replace", path, static_cast<int>(error));
			return false;
		}
		return true;
	}

	static void SetGlobals(std::initializer_list<std::pair<const wchar_t *, double>> values)
	{
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		for (const auto &value : values)
			WriteGlobalLocked(NormalizeVariableName(value.first), value.second);
	}

	// Writes a normalized variable name only when its value changed. The
	// per-frame frame-variable update used to insert all ~20 keys into the
	// map on every Present (wstring hash + node alloc each), even though only
	// the cursor coordinates move between frames.
	static void SetGlobalIfChanged(const std::wstring &normalizedName, double value)
	{
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		auto found = VariableStore::current.values.find(normalizedName);
		if (found != VariableStore::current.values.end() && found->second == value)
			return;
		WriteGlobalLocked(normalizedName, value);
	}

	static void ClearGlobals()
	{
		PublishGlobals({});
	}

	// The frame publisher supplies built-in names. These writes never target
	// user declarations, which start with '$'.
	static void WriteGlobalLocked(const std::wstring &name, double value)
	{
		auto &globals = VariableStore::current;
		if (globals.locked.count(name))
			return;
		auto [it, inserted] = globals.values.try_emplace(name, value);
		const bool changed = inserted || it->second != value;
		it->second = value;
		if (changed && globals.persistentKeys.count(name))
			MarkPersistChangedLocked();
	}
};
