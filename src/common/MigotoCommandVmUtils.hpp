#pragma once

#include "StagedFile.h"
#include <math.h>
#include <share.h>
#include <stdio.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <cwchar>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef _MSC_VER
#include <intrin.h>
#endif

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
	static constexpr size_t kFastIniParamSlots = 512;
	static constexpr size_t kFastIniParamComponents = kFastIniParamSlots * 4;
	static constexpr size_t kFastIniParamWords = kFastIniParamComponents / 64;

	static unsigned CountTrailingZeros64(std::uint64_t mask) noexcept
	{
#if defined(_MSC_VER) && defined(_M_X64)
		unsigned long idx = 0;
		_BitScanForward64(&idx, mask);
		return static_cast<unsigned>(idx);
#elif defined(__GNUC__) || defined(__clang__)
		return static_cast<unsigned>(__builtin_ctzll(mask));
#else
		unsigned idx = 0;
		while ((mask & 1u) == 0u) {
			mask >>= 1;
			++idx;
		}
		return idx;
#endif
	}

	template <typename T, typename = void>
	struct HasIniParamOffset : std::false_type {};
	template <typename T>
	struct HasIniParamOffset<T, std::void_t<decltype(std::declval<const T &>().iniParamOffset)>> : std::true_type {};

	static wchar_t LowerAsciiFast(wchar_t ch) noexcept
	{
		return (ch >= L'A' && ch <= L'Z')
			? static_cast<wchar_t>(ch + (L'a' - L'A'))
			: ((ch < 128) ? ch : static_cast<wchar_t>(std::towlower(ch)));
	}

	static std::wstring ToLowerFast(std::wstring_view text)
	{
		std::wstring out;
		out.resize(text.size());
		for (size_t i = 0; i < text.size(); ++i)
			out[i] = LowerAsciiFast(text[i]);
		return out;
	}

	static bool EqualsAsciiI(std::wstring_view lhs, std::wstring_view rhs) noexcept
	{
		if (lhs.size() != rhs.size())
			return false;
		for (size_t i = 0; i < lhs.size(); ++i) {
			if (LowerAsciiFast(lhs[i]) != LowerAsciiFast(rhs[i]))
				return false;
		}
		return true;
	}

	static bool StartsWithAsciiI(std::wstring_view text, std::wstring_view prefix) noexcept
	{
		return text.size() >= prefix.size() &&
			EqualsAsciiI(text.substr(0, prefix.size()), prefix);
	}

	static bool TryParseCanonicalFastIniParamOffset(std::wstring_view name, unsigned *outOffset) noexcept
	{
		const size_t n = name.size();
		if (n < 2 || n > 4 || (n > 2 && name[1] == L'0'))
			return false;
		unsigned comp = 0;
		switch (name[0]) {
		case L'x': comp = 0; break;
		case L'y': comp = 1; break;
		case L'z': comp = 2; break;
		case L'w': comp = 3; break;
		default: return false;
		}
		unsigned slot = 0;
		for (size_t i = 1; i < n; ++i) {
			const unsigned d = static_cast<unsigned>(name[i] - L'0');
			if (d > 9u)
				return false;
			slot = slot * 10u + d;
		}
		if (slot >= kFastIniParamSlots)
			return false;
		if (outOffset)
			*outOffset = slot * 4u + comp;
		return true;
	}

	enum class PoolProperty { Index, MatchFormat, Variable, LastFrame };
	struct PoolDeclaration {
		std::uint32_t size = 0;
		bool staticIndex = false;
		std::function<std::optional<float>(float, PoolProperty)> readProperty;
		std::function<bool(float, float)> writeVariable;
		std::function<std::uint32_t()> readSize;
		std::function<float()> readIdentity;
		std::function<std::optional<std::wstring>(float)> resolveSlotName;
		std::function<std::optional<float>(float, migoto::ResourceProperty)> readTextureProperty;
		std::function<bool(float)> writeAllVariables;
		std::function<bool(std::optional<float>)> clearVariables;
	};
	static bool ParsePoolVariableSyntax(const std::wstring &text, std::wstring &outPoolName, std::wstring &outIndexExpr)
	{
		size_t start = 0;
		while (start < text.size() && iswspace(text[start]))
			++start;
		size_t end = text.size();
		while (end > start && iswspace(text[end - 1]))
			--end;
		if (end - start < 7 || text[start] != L'$' || text[end - 1] != L']')
			return false;
		if (_wcsnicmp(text.data() + start + 1, L"pool", 4) != 0)
			return false;
		size_t p = start + 1;
		migoto::NamespaceScanner scope;
		for (; p < end; ++p) {
			const wchar_t ch = text[p];
			if (scope.Consume(ch, text, p))
				continue;
			if (ch == L'[')
				break;
			if (iswspace(ch) || wcschr(L"]()+*/%=<>!&|^~$@#,", ch))
				return false;
		}
		if (p >= end || text[p] != L'[' || p <= start + 5)
			return false;
		outPoolName = MigotoIniCommandListUtils::ToLower(text.substr(start + 1, p - (start + 1)));
		outIndexExpr = text.substr(p + 1, (end - 1) - (p + 1));
		size_t idxStart = 0;
		while (idxStart < outIndexExpr.size() && iswspace(outIndexExpr[idxStart]))
			++idxStart;
		size_t idxEnd = outIndexExpr.size();
		while (idxEnd > idxStart && iswspace(outIndexExpr[idxEnd - 1]))
			--idxEnd;
		outIndexExpr = outIndexExpr.substr(idxStart, idxEnd - idxStart);
		return !outPoolName.empty() && !outIndexExpr.empty();
	}
	struct FilterDeclaration {
		std::function<float(migoto::FilterProperty)> readProperty;
	};
	using FilterRegistry = std::unordered_map<std::wstring, FilterDeclaration>;
	using FilterBinding = std::shared_ptr<const FilterRegistry>;
	using PoolRegistry = std::unordered_map<std::wstring, PoolDeclaration>;
	using PoolBinding = std::shared_ptr<const PoolRegistry>;
	static void PublishFilterRegistry(FilterBinding filters, bool globalsPublished)
	{
		if (!globalsPublished) {
			std::lock_guard lock(VariableStore::globalsMutex);
			VariableStore::current.filterRegistry = filters;
		}
		std::lock_guard lock(poolRegistryMutex);
		runtimeFilterRegistry.swap(filters);
	}
	static void PublishPoolRegistry(PoolBinding pools, bool globalsPublished, std::uint64_t generation)
	{
		// With Constants disabled no PublishGlobals call installs this identity.
		if (!globalsPublished) {
			std::lock_guard lock(VariableStore::globalsMutex);
			VariableStore::current.poolRegistry = pools;
			VariableStore::current.poolGeneration = generation;
			VariableStore::poolGenerationAtomic.store(generation, std::memory_order_release);
		}
		std::lock_guard lock(poolRegistryMutex);
		runtimePoolRegistry.swap(pools);
	}
	static bool AllowShortcuts() { return true; }
	inline static std::atomic<ShortcutPermission> runtimeShortcuts{AllowShortcuts};
	struct RuntimeDiagnostics {
		unsigned (*huntingMode)();
		bool (*frameAnalysis)();
		unsigned (*effectiveDpi)();
		bool (*cursorShowing)() = nullptr;
	};
	inline static std::atomic<const RuntimeDiagnostics *> runtimeDiagnostics{nullptr};

	class GlobalVariables
	{
	public:
		PoolBinding poolRegistry;
		FilterBinding filterRegistry;
		std::uint64_t poolGeneration = 0;
		std::unordered_map<std::wstring, double> values;
		std::unordered_set<std::wstring> locked;
		std::vector<std::wstring> persistentNames;
		std::unordered_set<std::wstring> persistentKeys;
		std::unordered_map<std::wstring, float> savedUnknowns;
		migoto::UnknownSettingsSnapshot confirmedUnknowns;
		std::wstring savePath;
		std::wstring saveOwner;
		bool referencedFrameVariable = false;
		int referencedFrameVariableMask = 0;
		bool initializationPersistDirty = false;
		ShortcutPermission shortcuts = AllowShortcuts;
	};

	// Bitmask categories for VariableStore::frameVariableReferenced. Any non-zero
	// value keeps boolean checks true for compatibility while letting Present skip
	// cursor queries when only window/resolution dimensions are referenced.
	static constexpr int kFrameVarWindow = 1;
	static constexpr int kFrameVarCursor = 2;
	static constexpr int kFrameVarOther  = 4;
	static constexpr int kFrameVarAll    = kFrameVarWindow | kFrameVarCursor | kFrameVarOther;

	struct FastGlobalTable
	{
		static constexpr std::uint8_t kLocked = 1;
		static constexpr std::uint8_t kPersistent = 2;
		std::uint64_t revision = 0;
		size_t count = 0;
		std::unique_ptr<std::atomic<double>[]> values;
		std::vector<std::uint8_t> flags;
		std::unordered_map<std::wstring, size_t> indexByName;
	};

	struct CachedGlobalSlot
	{
		static constexpr size_t kUnresolved = static_cast<size_t>(-1);
		mutable std::atomic<std::uint64_t> revision{0};
		mutable std::atomic<size_t> index{kUnresolved};
		CachedGlobalSlot() = default;
		CachedGlobalSlot(const CachedGlobalSlot &) {}
		CachedGlobalSlot &operator=(const CachedGlobalSlot &)
		{
			revision.store(0, std::memory_order_relaxed);
			index.store(kUnresolved, std::memory_order_relaxed);
			return *this;
		}
		CachedGlobalSlot(CachedGlobalSlot &&) noexcept {}
		CachedGlobalSlot &operator=(CachedGlobalSlot &&) noexcept
		{
			revision.store(0, std::memory_order_relaxed);
			index.store(kUnresolved, std::memory_order_relaxed);
			return *this;
		}
	};

	struct FastIniParamsTable
	{
		std::array<std::atomic<float>, kFastIniParamComponents> values{};
		std::array<std::atomic<std::uint64_t>, kFastIniParamWords> present{};
		std::array<std::atomic<std::uint64_t>, kFastIniParamWords> locked{};
		std::array<std::atomic<std::uint64_t>, kFastIniParamWords> persistent{};
		std::atomic<std::uint64_t> hasAnyPresent{0};

		void PopulateFromGlobals(const GlobalVariables &globals)
		{
			std::uint64_t any = 0;
			for (const auto &[k, v] : globals.values) {
				unsigned off = 0;
				if (TryParseCanonicalFastIniParamOffset(k, &off)) {
					values[off].store(static_cast<float>(v), std::memory_order_relaxed);
					const size_t wIdx = off >> 6;
					const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
					present[wIdx].store(present[wIdx].load(std::memory_order_relaxed) | bit, std::memory_order_relaxed);
					any = 1;
				}
			}
			for (const auto &k : globals.locked) {
				unsigned off = 0;
				if (TryParseCanonicalFastIniParamOffset(k, &off)) {
					const size_t wIdx = off >> 6;
					const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
					locked[wIdx].store(locked[wIdx].load(std::memory_order_relaxed) | bit, std::memory_order_relaxed);
				}
			}
			for (const auto &k : globals.persistentKeys) {
				unsigned off = 0;
				if (TryParseCanonicalFastIniParamOffset(k, &off)) {
					const size_t wIdx = off >> 6;
					const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
					persistent[wIdx].store(persistent[wIdx].load(std::memory_order_relaxed) | bit, std::memory_order_relaxed);
				}
			}
			hasAnyPresent.store(any, std::memory_order_release);
		}

		void MergeIntoMap(std::unordered_map<std::wstring, double> &out) const
		{
			if (!hasAnyPresent.load(std::memory_order_acquire))
				return;
			static constexpr wchar_t kComponents[4] = { L'x', L'y', L'z', L'w' };
			for (size_t w = 0; w < kFastIniParamWords; ++w) {
				std::uint64_t mask = present[w].load(std::memory_order_acquire);
				if (!mask)
					continue;
				const size_t base = w << 6;
				while (mask) {
					const unsigned bit = CountTrailingZeros64(mask);
					const size_t idx = base + bit;
					const unsigned slot = static_cast<unsigned>(idx >> 2);
					const unsigned comp = static_cast<unsigned>(idx & 3u);
					std::wstring key;
					key.reserve(4);
					key.push_back(kComponents[comp]);
					key += std::to_wstring(slot);
					out[std::move(key)] = static_cast<double>(values[idx].load(std::memory_order_relaxed));
					mask &= mask - 1;
				}
			}
		}
	};

	class VariableStore
	{
	public:
		inline static std::mutex globalsMutex;
		inline static GlobalVariables current;
		inline static std::shared_ptr<FastGlobalTable> fastTable;
		inline static std::atomic<std::uint64_t> fastRevision{0};
		inline static std::atomic<std::uint64_t> poolGenerationAtomic{0};
		inline static std::atomic<int> persistDirty = 0;
		inline static uint64_t settingsRevision = 0; // guarded by globalsMutex
		inline static std::shared_ptr<FastIniParamsTable> fastIniParams = std::make_shared<FastIniParamsTable>();
		inline static std::atomic<std::uint64_t> fastIniParamsRevision{1};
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

	enum class IniEvaluation { Runtime, Setting, FileCondition, KeyCondition, IndirectDispatch, IndirectDraw };
	using SrvStage = Bunny::CommandListShaderStage;
	// SRV, CBV and UAV getters share stage binding observations. The fixed CBV stride needs none.
	static constexpr unsigned GraphicsSrvProperties = 1, ComputeSrvProperties = 2, IaProperties = 4, TextureFilterProperty = 8;
	using IaPropertyReader = float (*)(const void *, std::optional<unsigned> vertexSlot, migoto::ResourceProperty, const DrawCallParameters &);
	using BoundPropertyReader = float (*)(const void *, SrvStage, unsigned, migoto::ResourceProperty, migoto::BoundView);
	using TextureFilterReader = float (*)(void *, SrvStage, unsigned, bool candidateOnly);
	using ScissorReader = float (*)(const void *, unsigned, ParamOverrideType);
	enum class BindingScope : std::uint8_t { All, Dispatch };
	enum class PixelSrvProperty { Format, Width, Height, Mips, DeclaredTexture, ColorTargetCount };
	using ResourcePropertyReader = std::optional<float> (*)(const void *, const std::wstring &, std::wstring_view, migoto::ResourceProperty);
	using ShaderReflectionReader = float (*)(const void *, SrvStage, migoto::ShaderReflectionProperty, int slot);
	using LayoutElementReader = float (*)(const void *, unsigned vbSlot, std::wstring_view semantic, unsigned semanticIndex, bool isOffset);
	using TargetIdentityReader = float (*)(const void *, std::wstring_view targetName, std::wstring_view iniNamespace);
	using RegionHashReader = float (*)(const void *, std::wstring_view targetName, std::wstring_view iniNamespace,
		const migoto::BufferHashQuery &, const DrawCallParameters *);
	using OutputPropertyReader = float (*)(const void *, std::wstring_view targetName, migoto::ResourceProperty);
	using HammingDistanceReader = float (*)(const void *, std::wstring_view targetName, std::wstring_view iniNamespace,
		std::wstring_view argName, const DrawCallParameters *);
	using RtDimensionReader = float (*)(const void *, bool height);
	using TargetTextureFilterReader = float (*)(void *, std::wstring_view targetName, std::wstring_view iniNamespace, bool candidateOnly);
	using TargetPoolIndexReader = float (*)(const void *, std::wstring_view targetName, std::wstring_view iniNamespace);

	struct LocalScopeBloom
	{
		std::uint64_t mask = 0;
		size_t knownSize = 0;
	};

	class ExpressionContext
	{
	public:
		std::vector<std::unordered_map<std::wstring, double>> *localScopes = nullptr;
		std::vector<LocalScopeBloom> *localScopeBlooms = nullptr;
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
		TargetTextureFilterReader targetTextureFilter = nullptr;
		TargetPoolIndexReader targetPoolIndex = nullptr;
		RtDimensionReader rtDimension = nullptr;
		IaPropertyReader iaProperty = nullptr;
		ScissorReader scissor = nullptr;
		ShaderReflectionReader shaderReflection = nullptr;
		LayoutElementReader layoutElement = nullptr;
		TargetIdentityReader targetIdentity = nullptr;
		RegionHashReader regionHash = nullptr;
		OutputPropertyReader outputProperty = nullptr;
		HammingDistanceReader hammingDistance = nullptr;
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
		int frameVarMask = 0;
		BindingScope bindingScope = BindingScope::All;
		unsigned bindingProperties = 0;
		std::uint64_t iaSlots = 0;
		Mode mode;
		std::optional<FrameTiming> timingSample;
	private:
		migoto::logical::PlanBuilder *analysis = nullptr;
		std::shared_ptr<const migoto::logical::Plan> plan;
		std::shared_ptr<const PoolRegistry> poolRegistry;
		std::shared_ptr<const FilterRegistry> filterRegistry;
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
			// An allocating FIFO read can change the next operand's result, just like random().
			migoto::logical::PlanBuilder builder(*result, HasRandomCall(source) || source.find(L'[') != source.npos);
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
		const PoolBinding *BoundPools() const { return poolRegistry ? &poolRegistry : nullptr; }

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

		static unsigned BindingProperties(const std::wstring &value, std::uint64_t *readIaSlots = nullptr,
			BindingScope scope = BindingScope::All)
		{
			const bool hasAlpha = std::any_of(value.begin(), value.end(), [](wchar_t ch) {
				return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
			});
			if (!hasAlpha)
				return 0;
			ExpressionParser parser(value, {}, Mode::Validate);
			parser.bindingScope = scope;
			parser.Parse();
			if (parser.ok && readIaSlots)
				*readIaSlots |= parser.iaSlots;
			return parser.ok ? parser.bindingProperties : 0;
		}

		float Parse(const PoolBinding *queuedPools = nullptr)
		{
			if (mode != Mode::Validate && (text->find(L"&&") != text->npos || text->find(L"||") != text->npos ||
				HasRandomCall(*text) || text->find(L"->") != text->npos || text->find(L'#') != text->npos ||
				text->find(L'[') != text->npos || text->find(L'@') != text->npos)) {
				plan = GetPlan();
				if (!plan->valid) {
					ok = false;
					return 0;
				}
				// A cached plan contains only spellings. Resolve declarations in this
				// namespace and generation before any operand can sample or load a file.
				if (!plan->namedFilters.empty()) {
					if (context.initializing) {
						filterRegistry = context.initializing->filterRegistry;
					} else {
						std::lock_guard lock(poolRegistryMutex);
						filterRegistry = runtimeFilterRegistry;
					}
					for (const auto &fname : plan->namedFilters) {
						if (context.iniEvaluation != IniEvaluation::Runtime || !FindFilter(fname)) {
							ok = false;
							return 0.f;
						}
					}
				}
				if (!plan->namedPools.empty()) {
					if (context.initializing) {
						poolRegistry = context.initializing->poolRegistry;
					} else if (queuedPools) {
						// Reload can race the preflight check. Never select a new FIFO from an old post.
						poolRegistry = *queuedPools;
					} else {
						std::lock_guard lock(poolRegistryMutex);
						poolRegistry = runtimePoolRegistry;
					}
					for (const auto &use : plan->namedPools) {
						const auto *pool = FindPool(use.name);
						if (context.iniEvaluation != IniEvaluation::Runtime || !pool ||
							(pool->staticIndex && use.requiresDynamicIndex)) {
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
				if ((context.requireDeclaredVariables || plan->hasIndexedPool) && context.iniEvaluation == IniEvaluation::Runtime) {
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

	public:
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
			if (member == L"offset") return Property::Offset;
			if (member == L"bindflags") return Property::BindFlags;
			if (member == L"sourcestride") return Property::SourceStride;
			return {};
		}

		static std::optional<migoto::ShaderReflectionProperty> ParseShaderReflectionProperty(
			std::wstring_view member, bool &needsSlot)
		{
			using Prop = migoto::ShaderReflectionProperty;
			needsSlot = false;
			if (member == L"cb_mask") return Prop::CbMask;
			if (member == L"cb_first_slot") return Prop::CbFirstSlot;
			if (member == L"cb_last_slot") return Prop::CbLastSlot;
			if (member == L"cb_slot_count") return Prop::CbSlotCount;
			if (member == L"srv_mask") return Prop::SrvMask;
			if (member == L"srv_first_slot") return Prop::SrvFirstSlot;
			if (member == L"srv_last_slot") return Prop::SrvLastSlot;
			if (member == L"srv_slot_count") return Prop::SrvSlotCount;
			needsSlot = true;
			if (member == L"cb_type") return Prop::CbType;
			if (member == L"cb_size") return Prop::CbSize;
			if (member == L"srv_type") return Prop::SrvType;
			if (member == L"srv_stride") return Prop::SrvStride;
			if (member == L"srv_dimension") return Prop::SrvDimension;
			needsSlot = false;
			return {};
		}

		bool ParseHashQueryArgs(migoto::BufferRegionHashKind kind, migoto::BufferHashQuery &out)
		{
			out.kind = kind;
			if (!Match(L"("))
				return false;
			const size_t count = kind == migoto::BufferRegionHashKind::RegionHash ? 2u : 4u;
			for (size_t i = 0; i < count; ++i) {
				if (i > 0 && !Match(L","))
					return false;
				out.args[i] = static_cast<double>(ParseOr());
			}
			return Match(L")");
		}

		bool ParseLayoutElementArgs(std::wstring &semantic, float &semanticIndex)
		{
			if (!Match(L"("))
				return false;
			SkipSpaces();
			if (pos >= text->size())
				return false;
			if ((*text)[pos] == L'"' || (*text)[pos] == L'\'') {
				const wchar_t quote = (*text)[pos++];
				const size_t start = pos;
				while (pos < text->size() && (*text)[pos] != quote)
					++pos;
				if (pos >= text->size())
					return false;
				semantic = text->substr(start, pos - start);
				++pos;
			} else {
				const size_t start = pos;
				while (pos < text->size() && (iswalnum((*text)[pos]) || (*text)[pos] == L'_'))
					++pos;
				semantic = text->substr(start, pos - start);
			}
			if (semantic.empty() || !Match(L","))
				return false;
			semanticIndex = ParseOr();
			return Match(L")");
		}

		static bool IsOutputOrSpecialTargetName(const std::wstring &key)
		{
			uint32_t slot = 0;
			return key == L"od" || key == L"bb" || key == L"r_bb" || key == L"f_bb" ||
				key == L"iniparams" || key == L"cursor_mask" || key == L"cursor_color" ||
				key == L"this" ||
				(key.size() >= 2 && key.front() == L'o' && MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 1, &slot) && slot < 8) ||
				(key.size() >= 3 && key.compare(0, 2, L"so") == 0 && MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) && slot < 4);
		}

		const FilterDeclaration *FindFilter(const std::wstring &name) const
		{
			if (!filterRegistry || name.size() <= 6 || name.compare(0, 6, L"filter") != 0)
				return nullptr;
			auto found = filterRegistry->end();
			if (!context.iniNamespace.empty() && name[6] != L'\\') {
				const auto scoped = L"filter\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
					L"\\" + name.substr(6);
				found = filterRegistry->find(scoped);
			}
			if (found == filterRegistry->end())
				found = filterRegistry->find(name);
			return found == filterRegistry->end() ? nullptr : &found->second;
		}

		bool TryConsumeDynamicSlot(std::wstring &name, bool &outDynamicSlot, bool &outOutOfRange)
		{
			outDynamicSlot = false;
			outOutOfRange = false;
			if (pos >= text->size() || (*text)[pos] != L'[')
				return false;
			const std::wstring prefix = MigotoIniCommandListUtils::ToLower(name);
			uint32_t maxSlot = 0;
			bool isVb = false;
			if (prefix == L"vb") {
				maxSlot = 32;
				isVb = true;
			} else if (prefix == L"o") {
				maxSlot = 8;
			} else if (prefix == L"so") {
				maxSlot = 4;
			} else if (prefix.size() >= 4 && prefix[2] == L'-') {
				const auto stage = Bunny::ShaderStageFromInitial(prefix[0]);
				if (stage == SrvStage::Unknown || prefix[1] != L's')
					return false;
				if (prefix.size() == 4 && prefix[3] == L't')
					maxSlot = 128;
				else if (prefix.size() == 4 && prefix[3] == L'u' && (stage == SrvStage::Compute || stage == SrvStage::Pixel))
					maxSlot = 64;
				else if (prefix.size() == 5 && prefix.compare(3, 2, L"cb") == 0)
					maxSlot = 14;
				else
					return false;
			} else {
				return false;
			}
			++pos;
			const float slotVal = ParseOr();
			if (!Match(L"]")) {
				ok = false;
				return true;
			}
			outDynamicSlot = true;
			if (mode == Mode::Validate) {
				if (isVb)
					iaSlots |= (std::uint64_t{1} << 32) - 1;
				name = prefix + L"0";
				return true;
			}
			if (std::isfinite(slotVal) && slotVal >= 0.0f && slotVal < static_cast<float>(maxSlot)) {
				name = prefix + std::to_wstring(static_cast<uint32_t>(slotVal));
			} else {
				outOutOfRange = true;
				name = prefix + L"0";
			}
			return true;
		}

		bool ParseHammingArg(std::wstring &outArg, bool &outIsFilter, bool &outIsResource, bool &outIsPool,
			std::wstring &outPoolName, float &outPoolIndex, bool &outPoolDynamic, bool &outIsSlotTarget, bool &outSlotOutOfRange)
		{
			outIsFilter = outIsResource = outIsPool = outPoolDynamic = outIsSlotTarget = outSlotOutOfRange = false;
			outPoolIndex = 0.0f;
			if (!Match(L"("))
				return false;
			SkipSpaces();
			if (pos >= text->size() || !IsIdentifierStart((*text)[pos]) || (*text)[pos] == L'$')
				return false;
			const size_t start = pos;
			migoto::NamespaceScanner scope;
			for (; pos < text->size(); ++pos) {
				const wchar_t ch = (*text)[pos];
				if (scope.Consume(ch, *text, pos))
					continue;
				if (iswspace(ch) || wcschr(L"[]()+*/%=<>!&|^~$@#,", ch))
					break;
			}
			outArg = text->substr(start, pos - start);
			std::wstring key = MigotoIniCommandListUtils::ToLower(outArg);
			if (key.size() > 6 && key.compare(0, 6, L"filter") == 0) {
				outIsFilter = true;
			} else if (key.size() > 8 && key.compare(0, 8, L"resource") == 0) {
				outIsResource = true;
			} else if (key.size() > 4 && key.compare(0, 4, L"pool") == 0) {
				outIsPool = true;
				outPoolName = key;
				if (pos < text->size() && (*text)[pos] == L'[') {
					const size_t idxStart = ++pos;
					outPoolIndex = ParseOr();
					wchar_t *end = nullptr;
					const float lit = std::wcstof(text->c_str() + idxStart, &end);
					outPoolDynamic = end != text->data() + pos || !std::isfinite(lit);
					if (!Match(L"]"))
						return false;
				}
			} else {
				bool dynSlot = false;
				TryConsumeDynamicSlot(outArg, dynSlot, outSlotOutOfRange);
				if (!ok)
					return false;
				key = MigotoIniCommandListUtils::ToLower(outArg);
				uint32_t slot = 0;
				const bool isNull = key == L"null";
				const bool isOutputOrSpecial = IsOutputOrSpecialTargetName(key);
				bool validStageSlot = false;
				if (key.size() > 4 && key[1] == L's' && key[2] == L'-') {
					const bool uav = key[3] == L'u';
					const bool srv = key[3] == L't';
					const auto stage = Bunny::ShaderStageFromInitial(key[0]);
					validStageSlot = stage != SrvStage::Unknown && (uav || srv) &&
						(!uav || stage == SrvStage::Compute || stage == SrvStage::Pixel) &&
						MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 4, &slot) &&
						slot < (uav ? 64u : 128u);
				}
				if (!isNull && !isOutputOrSpecial && !validStageSlot)
					return false;
				outArg = key;
				outIsSlotTarget = true;
			}
			return Match(L")");
		}

		std::wstring ResolvePoolHammingArg(const std::wstring &poolName, float poolIndex)
		{
			if (!poolRegistry) {
				if (context.initializing)
					poolRegistry = context.initializing->poolRegistry;
				else {
					std::lock_guard lock(poolRegistryMutex);
					poolRegistry = runtimePoolRegistry;
				}
			}
			const auto *argPool = FindPool(poolName);
			if (!argPool)
				return {};
			if (argPool->resolveSlotName) {
				if (const auto sn = argPool->resolveSlotName(poolIndex))
					return *sn;
			}
			const auto physSlot = argPool->readProperty(poolIndex, PoolProperty::Index);
			if (physSlot && *physSlot >= 0.0f)
				return L"\x1epool:" + poolName + L":" + std::to_wstring(static_cast<unsigned>(*physSlot));
			const auto tmplFrame = argPool->readProperty(poolIndex, PoolProperty::LastFrame);
			if (tmplFrame && *tmplFrame >= 0.0f)
				return L"\x1epool:" + poolName + L":template";
			return {};
		}

		const PoolDeclaration *FindPool(const std::wstring &name) const
		{
			if (!poolRegistry)
				return {};
			auto found = poolRegistry->end();
			if (!context.iniNamespace.empty() && name[4] != L'\\') {
				const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
					L"\\" + name.substr(4);
				found = poolRegistry->find(scoped);
			}
			if (found == poolRegistry->end())
				found = poolRegistry->find(name);
			return found == poolRegistry->end() ? nullptr : &found->second;
		}

		float ParsePoolOperand(bool shorthand, bool variableAccess = false, bool identityAccess = false)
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
			const auto name = ToLowerFast(std::wstring_view(*text).substr(start, pos - start));
			if (context.iniEvaluation != IniEvaluation::Runtime || name.size() <= 4 || name.compare(0, 4, L"pool")) {
				ok = false;
				return 0.f;
			}
			const bool binding = mode == Mode::Validate && context.requireDeclaredVariables && context.initializing;
			const bool indexed = pos < text->size() && (*text)[pos] == L'[';
			auto property = variableAccess ? PoolProperty::Variable : PoolProperty::Index;
			std::optional<migoto::ResourceProperty> resourceProp;
			std::optional<migoto::BufferHashQuery> hashQuery;
			std::optional<std::wstring> hammingArg;
			bool hammingArgIsFilter = false, hammingArgIsResource = false, hammingArgIsPool = false, hammingArgPoolDynamic = false;
			bool hammingArgIsSlot = false, hammingArgSlotOutOfRange = false;
			bool poolTextureFilter = false, poolCandidateOnly = false;
			std::wstring hammingArgPoolName;
			float hammingArgPoolIndex = 0.0f;
			float index = 0.f;
			bool dynamic = false;
			if (variableAccess && !indexed) {
				ok = false;
				return 0.f;
			}
			if (indexed) {
				const size_t startIndex = ++pos;
				index = ParseOr();
				if (analysis || binding) {
					wchar_t *end;
					const float literal = std::wcstof(text->c_str() + startIndex, &end);
					dynamic = end != text->data() + pos || !std::isfinite(literal);
					if (analysis)
						analysis->plan.hasIndexedPool = true;
				}
				if (!Match(L"]")) {
					ok = false;
					return 0.f;
				}
				if (identityAccess) {
					resourceProp = migoto::ResourceProperty::Identity;
				} else if (!shorthand && !variableAccess) {
					if (!Match(L"->")) {
						poolTextureFilter = true;
					} else {
						const size_t member = pos;
						while (pos < text->size() && IsIdentifierChar((*text)[pos]))
							++pos;
						auto key = ToLowerFast(std::wstring_view(*text).substr(member, pos - member));
						bool hasRegionPrefix = false;
						double regOff = 0.0, regLen = 0.0;
						if (key == L"region") {
							if (!Match(L"(")) {
								ok = false;
								return 0.f;
							}
							regOff = static_cast<double>(ParseOr());
							if (!Match(L",")) {
								ok = false;
								return 0.f;
							}
							regLen = static_cast<double>(ParseOr());
							if (!Match(L")") || !Match(L"->")) {
								ok = false;
								return 0.f;
							}
							const size_t nextStart = pos;
							while (pos < text->size() && IsIdentifierChar((*text)[pos]))
								++pos;
							key = ToLowerFast(std::wstring_view(*text).substr(nextStart, pos - nextStart));
							if (key != L"hashregion" && key != L"spatialhash") {
								ok = false;
								return 0.f;
							}
							hasRegionPrefix = true;
						}
						if (key == L"tocandidate") {
							poolTextureFilter = true;
							poolCandidateOnly = true;
						} else if (key == L"hashregion" || key == L"spatialhash") {
							migoto::BufferHashQuery q{};
							if (!ParseHashQueryArgs(key == L"hashregion" ?
									migoto::BufferRegionHashKind::RegionHash : migoto::BufferRegionHashKind::SpatialHash, q)) {
								ok = false;
								return 0.f;
							}
							q.hasRegion = hasRegionPrefix;
							q.regionOffset = regOff;
							q.regionLength = regLen;
							hashQuery = q;
						} else if (key == L"hammingdistance") {
							std::wstring hArg;
							if (!ParseHammingArg(hArg, hammingArgIsFilter, hammingArgIsResource, hammingArgIsPool,
									hammingArgPoolName, hammingArgPoolIndex, hammingArgPoolDynamic, hammingArgIsSlot, hammingArgSlotOutOfRange)) {
								ok = false;
								return 0.f;
							}
							hammingArg = std::move(hArg);
						} else if (key == L"lastframe") {
							property = PoolProperty::LastFrame;
						} else if (key == L"index") {
							property = PoolProperty::Index;
						} else if (const auto rp = ParseResourceProperty(key)) {
							if (*rp == migoto::ResourceProperty::MatchFormat)
								property = PoolProperty::MatchFormat;
							else
								resourceProp = *rp;
						} else {
							ok = false;
							return 0.f;
						}
					}
				}
			} else if (!shorthand && !identityAccess) {
				// DX11 treats an unindexed Index as the pool size, just like #PoolName.
				if (pos + 6 <= text->size() && !_wcsnicmp(text->data() + pos, L"->size", 6))
					pos += 6;
				else if (pos + 7 <= text->size() && !_wcsnicmp(text->data() + pos, L"->index", 7))
					pos += 7;
				else {
					ok = false;
					return 0.f;
				}
			}
			if (mode == Mode::Validate) {
				if (analysis) {
					analysis->plan.namedPools.push_back({name, dynamic});
					if (identityAccess || resourceProp || hashQuery || hammingArg || poolTextureFilter)
						analysis->Operator(L"pool");
					if (hammingArg) {
						const std::wstring argKey = MigotoIniCommandListUtils::ToLower(*hammingArg);
						if (hammingArgIsFilter)
							analysis->plan.namedFilters.push_back(argKey);
						else if (hammingArgIsResource) {
							analysis->plan.namedPropertiesAreMatchFormats = false;
							if (std::find(analysis->plan.namedResources.begin(), analysis->plan.namedResources.end(), argKey) ==
								analysis->plan.namedResources.end())
								analysis->plan.namedResources.push_back(argKey);
						} else if (hammingArgIsPool) {
							analysis->plan.namedPools.push_back({hammingArgPoolName, hammingArgPoolDynamic});
						} else if (hammingArgIsSlot && argKey.size() > 4 && argKey[2] == L'-') {
							const auto stage = Bunny::ShaderStageFromInitial(argKey[0]);
							bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
						}
					}
				}
				if (poolTextureFilter)
					bindingProperties |= TextureFilterProperty;
				if (binding) {
					poolRegistry = context.initializing->poolRegistry;
					const auto *pool = FindPool(name);
					if (!pool || (dynamic && pool->staticIndex))
						ok = false;
					if (hammingArgIsFilter) {
						filterRegistry = context.initializing->filterRegistry;
						if (!FindFilter(MigotoIniCommandListUtils::ToLower(*hammingArg)))
							ok = false;
					} else if (hammingArgIsPool) {
						const auto *argPool = FindPool(hammingArgPoolName);
						if (!argPool || (hammingArgPoolDynamic && argPool->staticIndex))
							ok = false;
					}
				}
				return 0.f;
			}
			if (const auto *pool = FindPool(name); ok && pool) {
				if (!indexed) {
					if (identityAccess)
						return pool->readIdentity ? pool->readIdentity() : 0.0f;
					return static_cast<float>(pool->readSize ? pool->readSize() : pool->size);
				}
				if (poolTextureFilter) {
					if (!context.targetTextureFilter)
						return poolCandidateOnly ? 0.0f : std::numeric_limits<float>::quiet_NaN();
					std::wstring targetSpec;
					if (pool->resolveSlotName) {
						if (const auto sn = pool->resolveSlotName(index); sn && !sn->empty())
							targetSpec = *sn;
					}
					if (targetSpec.empty()) {
						const auto physSlot = pool->readProperty(index, PoolProperty::Index);
						if (physSlot && *physSlot >= 0.0f)
							targetSpec = L"\x1epool:" + name + L":" + std::to_wstring(static_cast<unsigned>(*physSlot));
					}
					if (targetSpec.empty())
						return poolCandidateOnly ? 0.0f : -0.0f;
					return context.targetTextureFilter(context.drawContext, targetSpec, context.iniNamespace, poolCandidateOnly);
				}
				if (hammingArg) {
					if (hammingArgSlotOutOfRange)
						return ResourcePropertyResult::RESOURCE_NOT_FOUND;
					if (!context.hammingDistance)
						return ResourcePropertyResult::UNKNOWN;
					std::wstring targetSpec;
					if (pool->resolveSlotName) {
						if (const auto slotName = pool->resolveSlotName(index); slotName && !slotName->empty())
							targetSpec = *slotName;
					}
					if (targetSpec.empty()) {
						const auto physSlot = pool->readProperty(index, PoolProperty::Index);
						if (physSlot && *physSlot >= 0.0f) {
							targetSpec = L"\x1epool:" + name + L":" + std::to_wstring(static_cast<unsigned>(*physSlot));
						} else {
							const auto tmplFrame = pool->readProperty(index, PoolProperty::LastFrame);
							if (!tmplFrame || *tmplFrame < 0.0f)
								return ResourcePropertyResult::RESOURCE_NOT_FOUND;
							targetSpec = L"\x1epool:" + name + L":template";
						}
					}
					const std::wstring resolvedArg = hammingArgIsPool ?
						ResolvePoolHammingArg(hammingArgPoolName, hammingArgPoolIndex) : *hammingArg;
					return context.hammingDistance(context.resourceContext, targetSpec, context.iniNamespace, resolvedArg, context.call);
				}
				if (hashQuery) {
					if (pool->resolveSlotName && context.regionHash) {
						if (const auto slotName = pool->resolveSlotName(index))
							return context.regionHash(context.resourceContext, *slotName, {}, *hashQuery, context.call);
					}
					return ResourcePropertyResult::RESOURCE_NOT_FOUND;
				}
				if (resourceProp) {
					if (pool->resolveSlotName && context.resourceProperty) {
						if (const auto slotName = pool->resolveSlotName(index)) {
							if (const auto v = context.resourceProperty(context.resourceContext, *slotName, {}, *resourceProp))
								return *v;
						}
					}
					if (pool->readTextureProperty) {
						if (const auto v = pool->readTextureProperty(index, *resourceProp))
							return *v;
					}
					return *resourceProp == migoto::ResourceProperty::Identity ? 0.0f :
						(*resourceProp == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
				}
				if (const auto value = pool->readProperty(index, property))
					return *value;
			}
			ok = false;
			return 0.f;
		}

		bool ValidateGenericTargetName(const std::wstring &key, bool &isIb, bool &isVb, bool &isStageSlot,
			bool &isResource, bool &isOutputOrSpecial, uint32_t &slot, SrvStage &stage, bool &isCbv, bool &isUav, bool &isSrv) const
		{
			isIb = key == L"ib";
			isVb = key.size() > 2 && key.compare(0, 2, L"vb") == 0;
			isStageSlot = key.size() > 4 && key[1] == L's' && key[2] == L'-';
			isResource = key.size() > 8 && MigotoIniCommandListUtils::StartsWithI(key, L"resource");
			isOutputOrSpecial = IsOutputOrSpecialTargetName(key);
			slot = 0;
			stage = SrvStage::Unknown;
			isCbv = isUav = isSrv = false;
			if (isVb)
				return MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) && slot < 32;
			if (isStageSlot) {
				isCbv = key.compare(3, 2, L"cb") == 0;
				isUav = key[3] == L'u';
				isSrv = key[3] == L't';
				stage = Bunny::ShaderStageFromInitial(key[0]);
				return stage != SrvStage::Unknown && (isCbv || isUav || isSrv) &&
					(!isUav || stage == SrvStage::Compute || stage == SrvStage::Pixel) &&
					MigotoIniCommandListUtils::ParseUnsignedSuffix(key, isCbv ? 5 : 4, &slot) &&
					slot < (isCbv ? 14u : isUav ? 64u : 128u);
			}
			return isIb || isResource || isOutputOrSpecial;
		}

		float EvaluateTargetPoolIndex(const std::wstring &target, bool dynOutOfRange, bool dynSlot = false)
		{
			const std::wstring key = ToLowerFast(target);
			if (key == L"null") {
				if (analysis)
					analysis->Literal(-3.0f);
				return -3.0f;
			}
			bool isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, isCbv, isUav, isSrv;
			uint32_t slot = 0;
			SrvStage stage = SrvStage::Unknown;
			if (!ValidateGenericTargetName(key, isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, slot, stage, isCbv, isUav, isSrv)) {
				ok = false;
				return 0.0f;
			}
			if (mode == Mode::Validate) {
				if (isIb || isVb) {
					bindingProperties |= IaProperties;
					if (!dynSlot)
						iaSlots |= std::uint64_t{1} << (isIb ? 32u : slot);
				} else if (isStageSlot) {
					bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
				}
				if (isResource && context.requireDeclaredVariables && context.resourceDeclared &&
					!context.resourceDeclared(context.resourceContext, target, context.iniNamespace, false)) {
					ok = false;
					return 0.0f;
				}
				if (analysis) {
					analysis->Operator(L"#");
					if (isResource) {
						analysis->plan.namedPropertiesAreMatchFormats = false;
						auto &names = analysis->plan.namedResources;
						if (std::find(names.begin(), names.end(), key) == names.end())
							names.push_back(key);
					}
				}
				return 0.0f;
			}
			if (dynOutOfRange)
				return -3.0f;
			if (context.targetPoolIndex)
				return context.targetPoolIndex(context.resourceContext, isResource ? std::wstring_view(target) : std::wstring_view(key), context.iniNamespace);
			return isResource ? -2.0f : -3.0f;
		}

		float ParseTextureFilter(const std::wstring &name, bool candidateOnly, bool dynOutOfRange = false, bool dynSlot = false)
		{
			if (context.iniEvaluation != IniEvaluation::Runtime) {
				ok = false;
				return 0;
			}
			const std::wstring key = ToLowerFast(name);
			if (key == L"null") {
				if (analysis)
					analysis->Identifier(key, !candidateOnly);
				return candidateOnly ? 0.0f : -0.0f;
			}
			bool isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, isCbv, isUav, isSrv;
			uint32_t slot = 0;
			SrvStage stage = SrvStage::Unknown;
			if (!ValidateGenericTargetName(key, isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, slot, stage, isCbv, isUav, isSrv)) {
				ok = false;
				return 0;
			}
			// Match DX11 CommandListOperand::IsSafeToSkipEvaluation: only fixed
			// SRV/CBV/RTV/DSV targets (no dynamic slot, no ib/vb/uav/Resource/this/bb/so).
			const bool safeFixedOutput = key == L"od" ||
				(key.size() == 2 && key[0] == L'o' && key[1] >= L'0' && key[1] <= L'7');
			const bool safeFixedTarget = !candidateOnly && !dynSlot &&
				((isStageSlot && (isSrv || isCbv)) || safeFixedOutput);
			if (isStageSlot && isSrv) {
				if (mode == Mode::Validate) {
					if (stage == SrvStage::Compute || bindingScope == BindingScope::All)
						bindingProperties |= TextureFilterProperty | (stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties);
					if (analysis)
						analysis->Identifier(name, safeFixedTarget);
					return 0;
				}
				if (dynOutOfRange)
					return candidateOnly ? 0.0f : -0.0f;
				if (context.textureFilter)
					return context.textureFilter(context.drawContext, stage, slot, candidateOnly);
				if (context.targetTextureFilter)
					return context.targetTextureFilter(context.drawContext, key, context.iniNamespace, candidateOnly);
				return candidateOnly ? 0.0f : std::numeric_limits<float>::quiet_NaN();
			}
			if (mode == Mode::Validate) {
				if (isIb || isVb) {
					bindingProperties |= TextureFilterProperty | IaProperties;
					if (!dynSlot)
						iaSlots |= std::uint64_t{1} << (isIb ? 32u : slot);
				} else if (isStageSlot) {
					if (stage == SrvStage::Compute || bindingScope == BindingScope::All)
						bindingProperties |= TextureFilterProperty | (stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties);
				} else {
					bindingProperties |= TextureFilterProperty;
				}
				if (analysis) {
					analysis->Identifier(name, safeFixedTarget);
					if (isResource) {
						analysis->plan.namedPropertiesAreMatchFormats = false;
						auto &names = analysis->plan.namedResources;
						if (std::find(names.begin(), names.end(), key) == names.end())
							names.push_back(key);
					}
				}
				return 0;
			}
			if (dynOutOfRange)
				return candidateOnly ? 0.0f : -0.0f;
			if (context.targetTextureFilter)
				return context.targetTextureFilter(context.drawContext, isResource ? std::wstring_view(name) : std::wstring_view(key),
					context.iniNamespace, candidateOnly);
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
				if (context.iniEvaluation != IniEvaluation::Runtime || pos >= text->size()) {
					ok = false;
					return 0.0f;
				}
				if (pos + 4 <= text->size() && ((*text)[pos] == L'p' || (*text)[pos] == L'P') &&
					!_wcsnicmp(text->data() + pos, L"pool", 4))
					return ParsePoolOperand(true);
				if (!IsIdentifierStart((*text)[pos]) || (*text)[pos] == L'$') {
					ok = false;
					return 0.0f;
				}
				std::wstring target = ParseIdentifier(true);
				bool dynSlot = false, dynOutOfRange = false;
				TryConsumeDynamicSlot(target, dynSlot, dynOutOfRange);
				if (!ok)
					return 0.0f;
				return EvaluateTargetPoolIndex(target, dynOutOfRange, dynSlot);
			}
			if (pos < text->size() && (*text)[pos] == L'@') {
				++pos;
				if (context.iniEvaluation != IniEvaluation::Runtime || pos >= text->size()) {
					ok = false;
					return 0.0f;
				}
				if (pos + 4 <= text->size() && ((*text)[pos] == L'p' || (*text)[pos] == L'P') &&
					!_wcsnicmp(text->data() + pos, L"pool", 4))
					return ParsePoolOperand(false, false, true);
				if (!IsIdentifierStart((*text)[pos]) || (*text)[pos] == L'$') {
					ok = false;
					return 0.0f;
				}
				std::wstring target = ParseIdentifier(true);
				bool dynSlot = false, dynOutOfRange = false;
				TryConsumeDynamicSlot(target, dynSlot, dynOutOfRange);
				if (!ok)
					return 0.0f;
				const std::wstring key = ToLowerFast(target);
				if (key == L"null") {
					if (analysis)
						analysis->Literal(0.0f);
					return 0.0f;
				}
				const bool isFilter = key.size() > 6 && key.compare(0, 6, L"filter") == 0;
				if (isFilter) {
					if (mode == Mode::Validate) {
						if (analysis) {
							analysis->Operator(L"@");
							analysis->plan.namedFilters.push_back(key);
						}
						if (context.requireDeclaredVariables && context.initializing) {
							filterRegistry = context.initializing->filterRegistry;
							if (!FindFilter(key))
								ok = false;
						}
						return 0.0f;
					}
					if (!filterRegistry) {
						if (context.initializing)
							filterRegistry = context.initializing->filterRegistry;
						else {
							std::lock_guard lock(poolRegistryMutex);
							filterRegistry = runtimeFilterRegistry;
						}
					}
					const auto *filter = FindFilter(key);
					if (!filter || !filter->readProperty) {
						ok = false;
						return 0.0f;
					}
					return filter->readProperty(migoto::FilterProperty::Identity);
				}
				bool isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, isCbv, isUav, isSrv;
				uint32_t slot = 0;
				SrvStage stage = SrvStage::Unknown;
				if (!ValidateGenericTargetName(key, isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, slot, stage, isCbv, isUav, isSrv)) {
					ok = false;
					return 0.0f;
				}
				if (mode == Mode::Validate) {
					if (isResource && context.requireDeclaredVariables && context.resourceDeclared &&
						!context.resourceDeclared(context.resourceContext, target, context.iniNamespace, false)) {
						ok = false;
						return 0.0f;
					}
					if (analysis) {
						analysis->Operator(L"@");
						if (isResource) {
							analysis->plan.namedPropertiesAreMatchFormats = false;
							auto &names = analysis->plan.namedResources;
							if (std::find(names.begin(), names.end(), key) == names.end())
								names.push_back(key);
						}
					}
					if (isIb || isVb) {
						bindingProperties |= IaProperties;
						if (!dynSlot)
							iaSlots |= std::uint64_t{1} << (isIb ? 32u : slot);
					} else if (isStageSlot) {
						bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
					}
					return 0.0f;
				}
				if (dynOutOfRange)
					return 0.0f;
				if (isResource) {
					if (ok && context.resourceProperty) {
						if (const auto value = context.resourceProperty(context.resourceContext, target, context.iniNamespace, migoto::ResourceProperty::Identity))
							return *value;
					}
					ok = false;
					return 0.0f;
				}
				if (context.targetIdentity)
					return context.targetIdentity(context.resourceContext, key, context.iniNamespace);
				return 0.0f;
			}
			if (pos + 5 <= text->size() && (*text)[pos] == L'$' &&
				!_wcsnicmp(text->data() + pos + 1, L"pool", 4)) {
				size_t probe = pos + 1;
				migoto::NamespaceScanner scope;
				for (; probe < text->size(); ++probe) {
					const wchar_t ch = (*text)[probe];
					if (scope.Consume(ch, *text, probe))
						continue;
					if (iswspace(ch) || wcschr(L"[]()+*/%=<>!&|^~$@#,", ch) ||
						(ch == L'-' && text->compare(probe, 2, L"->") == 0))
						break;
				}
				if (probe > pos + 5 && probe < text->size() && (*text)[probe] == L'[') {
					++pos;
					return ParsePoolOperand(false, true);
				}
			}
			if (pos + 4 <= text->size() && ((*text)[pos] == L'p' || (*text)[pos] == L'P') &&
				!_wcsnicmp(text->data() + pos, L"pool", 4))
				return ParsePoolOperand(false);
			if (pos < text->size() && IsIdentifierStart((*text)[pos])) {
				std::wstring name = ParseIdentifier();
				bool dynSlot = false, dynOutOfRange = false;
				TryConsumeDynamicSlot(name, dynSlot, dynOutOfRange);
				if (!ok)
					return 0.0f;
				if (!Match(L"(")) {
					if (pos < text->size() && (*text)[pos] == L'-' && Match(L"->")) {
						if (context.iniEvaluation != IniEvaluation::Runtime || name.front() == L'$') {
							ok = false;
							return 0.f;
						}
						const size_t memberStart = pos;
						while (pos < text->size() && IsIdentifierChar((*text)[pos]))
							++pos;
						auto member = ToLowerFast(std::wstring_view(*text).substr(memberStart, pos - memberStart));
						bool hasRegionPrefix = false;
						double regOff = 0.0, regLen = 0.0;
						if (member == L"region") {
							if (!Match(L"(")) {
								ok = false;
								return 0.f;
							}
							regOff = static_cast<double>(ParseOr());
							if (!Match(L",")) {
								ok = false;
								return 0.f;
							}
							regLen = static_cast<double>(ParseOr());
							if (!Match(L")") || !Match(L"->")) {
								ok = false;
								return 0.f;
							}
							const size_t nextStart = pos;
							while (pos < text->size() && IsIdentifierChar((*text)[pos]))
								++pos;
							member = ToLowerFast(std::wstring_view(*text).substr(nextStart, pos - nextStart));
							if (member != L"hashregion" && member != L"spatialhash") {
								ok = false;
								return 0.f;
							}
							hasRegionPrefix = true;
						}
						if (member == L"tocandidate")
							return ParseTextureFilter(name, true, dynOutOfRange);
						if (member == L"index")
							return EvaluateTargetPoolIndex(name, dynOutOfRange);
						if (member == L"lastframe") {
							const std::wstring key = ToLowerFast(name);
							bool isIb = false, isVb = false, isStageSlot = false, isResource = false,
								isOutputOrSpecial = false, isCbv = false, isUav = false, isSrv = false;
							uint32_t slot = 0;
							SrvStage stage = SrvStage::Unknown;
							if (key != L"null" && !ValidateGenericTargetName(key, isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, slot, stage, isCbv, isUav, isSrv)) {
								ok = false;
								return 0.0f;
							}
							if (mode == Mode::Validate) {
								if (analysis) {
									analysis->Operator(member);
									if (key != L"null" && isResource) {
										analysis->plan.namedPropertiesAreMatchFormats = false;
										auto &names = analysis->plan.namedResources;
										if (std::find(names.begin(), names.end(), key) == names.end())
											names.push_back(key);
									}
								}
								if (key != L"null" && isResource && context.requireDeclaredVariables && context.resourceDeclared &&
									!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false))
									ok = false;
								return 0.0f;
							}
							if (key != L"null" && isResource && context.resourceDeclared &&
								!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false)) {
								ok = false;
								return 0.0f;
							}
							return -1.0f;
						}
						if (name.size() > 6 && !_wcsnicmp(name.c_str(), L"filter", 6)) {
							migoto::FilterProperty fProp{};
							if (member == L"format")
								fProp = migoto::FilterProperty::Format;
							else if (member == L"confidence")
								fProp = migoto::FilterProperty::Confidence;
							else {
								ok = false;
								return 0.0f;
							}
							const std::wstring fKey = ToLowerFast(name);
							if (mode == Mode::Validate) {
								if (analysis) {
									analysis->Operator(member);
									analysis->plan.namedFilters.push_back(fKey);
								}
								if (context.requireDeclaredVariables && context.initializing) {
									filterRegistry = context.initializing->filterRegistry;
									if (!FindFilter(fKey))
										ok = false;
								}
								return 0.0f;
							}
							if (!filterRegistry) {
								if (context.initializing)
									filterRegistry = context.initializing->filterRegistry;
								else {
									std::lock_guard lock(poolRegistryMutex);
									filterRegistry = runtimeFilterRegistry;
								}
							}
							const auto *filter = FindFilter(fKey);
							if (!filter || !filter->readProperty) {
								ok = false;
								return 0.0f;
							}
							return filter->readProperty(fProp);
						}
						if (member == L"hammingdistance") {
							std::wstring hArg, hArgPoolName;
							bool hIsFilter = false, hIsResource = false, hIsPool = false, hPoolDyn = false;
							bool hIsSlot = false, hSlotOutOfRange = false;
							float hArgPoolIdx = 0.0f;
							if (!ParseHammingArg(hArg, hIsFilter, hIsResource, hIsPool, hArgPoolName, hArgPoolIdx, hPoolDyn, hIsSlot, hSlotOutOfRange)) {
								ok = false;
								return 0.0f;
							}
							const std::wstring key = ToLowerFast(name);
							const bool isNull = key == L"null";
							const bool isStageSlot = key.size() > 4 && key[2] == L'-';
							const bool isResource = MigotoIniCommandListUtils::StartsWithI(key, L"resource");
							const bool isOutputOrSpecial = IsOutputOrSpecialTargetName(key);
							uint32_t slot = 0;
							if (isStageSlot) {
								const bool uav = key[3] == L'u';
								const bool srv = key[3] == L't';
								const auto stage = Bunny::ShaderStageFromInitial(key[0]);
								if (key[1] != L's' || stage == SrvStage::Unknown || (!uav && !srv) ||
									(uav && stage != SrvStage::Compute && stage != SrvStage::Pixel) ||
									!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 4, &slot) ||
									slot >= (uav ? 64u : 128u)) {
									ok = false;
									return 0.0f;
								}
							}
							if (!isNull && !isStageSlot && !isResource && !isOutputOrSpecial) {
								ok = false;
								return 0.0f;
							}
							if (mode == Mode::Validate) {
								if (isResource && context.requireDeclaredVariables && context.resourceDeclared &&
									!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false)) {
									ok = false;
									return 0.0f;
								}
								if (hIsResource && context.requireDeclaredVariables && context.resourceDeclared &&
									!context.resourceDeclared(context.resourceContext, hArg, context.iniNamespace, false)) {
									ok = false;
									return 0.0f;
								}
								if (analysis) {
									analysis->Operator(member);
									if (isResource) {
										analysis->plan.namedPropertiesAreMatchFormats = false;
										if (std::find(analysis->plan.namedResources.begin(), analysis->plan.namedResources.end(), key) ==
											analysis->plan.namedResources.end())
											analysis->plan.namedResources.push_back(key);
									}
									const std::wstring argKey = MigotoIniCommandListUtils::ToLower(hArg);
									if (hIsFilter)
										analysis->plan.namedFilters.push_back(argKey);
									else if (hIsResource) {
										analysis->plan.namedPropertiesAreMatchFormats = false;
										if (std::find(analysis->plan.namedResources.begin(), analysis->plan.namedResources.end(), argKey) ==
											analysis->plan.namedResources.end())
											analysis->plan.namedResources.push_back(argKey);
									} else if (hIsPool) {
										analysis->plan.namedPools.push_back({hArgPoolName, hPoolDyn});
									} else if (hIsSlot && argKey.size() > 4 && argKey[2] == L'-') {
										const auto argStage = Bunny::ShaderStageFromInitial(argKey[0]);
										bindingProperties |= argStage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
									}
								}
								if (isStageSlot) {
									const auto stage = Bunny::ShaderStageFromInitial(key[0]);
									bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
								}
								if (context.requireDeclaredVariables && context.initializing) {
									if (hIsFilter) {
										filterRegistry = context.initializing->filterRegistry;
										if (!FindFilter(MigotoIniCommandListUtils::ToLower(hArg)))
											ok = false;
									} else if (hIsPool) {
										poolRegistry = context.initializing->poolRegistry;
										const auto *argPool = FindPool(hArgPoolName);
										if (!argPool || (hPoolDyn && argPool->staticIndex))
											ok = false;
									}
								}
								return 0.0f;
							}
							if (isNull || dynOutOfRange || hSlotOutOfRange)
								return ResourcePropertyResult::RESOURCE_NOT_FOUND;
							const std::wstring resolvedArg = hIsPool ?
								ResolvePoolHammingArg(hArgPoolName, hArgPoolIdx) : hArg;
							return context.hammingDistance ?
								context.hammingDistance(context.resourceContext, isResource ? std::wstring_view(name) : std::wstring_view(key),
									context.iniNamespace, resolvedArg, context.call) :
								ResourcePropertyResult::UNKNOWN;
						}
						bool shaderRefNeedsSlot = false;
						if (const auto shaderProp = ParseShaderReflectionProperty(member, shaderRefNeedsSlot)) {
							const auto stage = (name.size() == 2 && MigotoIniCommandListUtils::ToLowerChar(name[1]) == L's') ?
								Bunny::ShaderStageFromInitial(MigotoIniCommandListUtils::ToLowerChar(name[0])) : SrvStage::Unknown;
							if (stage == SrvStage::Unknown) {
								ok = false;
								return 0.0f;
							}
							int slotArg = -1;
							if (shaderRefNeedsSlot) {
								if (!Match(L"(")) {
									ok = false;
									return 0.0f;
								}
								const float slotVal = ParseOr();
								if (!Match(L")")) {
									ok = false;
									return 0.0f;
								}
								if (std::isfinite(slotVal) && slotVal >= 0.0f && slotVal < 1024.0f)
									slotArg = static_cast<int>(slotVal);
							}
							if (mode == Mode::Validate) {
								if (analysis)
									analysis->Operator(member);
								return 0.0f;
							}
							return context.shaderReflection ?
								context.shaderReflection(context.resourceContext, stage, *shaderProp, slotArg) : -0.0f;
						}
						if (member == L"elementformat" || member == L"elementoffset") {
							uint32_t vbSlot = 0;
							if (_wcsnicmp(name.c_str(), L"vb", 2) != 0 ||
								!MigotoIniCommandListUtils::ParseUnsignedSuffix(name, 2, &vbSlot) || vbSlot >= 32) {
								ok = false;
								return 0.0f;
							}
							std::wstring semantic;
							float semanticIndex = 0.0f;
							if (!ParseLayoutElementArgs(semantic, semanticIndex)) {
								ok = false;
								return 0.0f;
							}
							if (mode == Mode::Validate) {
								if (analysis)
									analysis->Operator(member);
								return 0.0f;
							}
							if (dynOutOfRange || !context.layoutElement || !std::isfinite(semanticIndex) || semanticIndex < 0.0f ||
								semanticIndex >= 4294967296.0f || std::floor(semanticIndex) != semanticIndex)
								return ResourcePropertyResult::UNKNOWN;
							return context.layoutElement(context.resourceContext, vbSlot, semantic,
								static_cast<unsigned>(semanticIndex), member == L"elementoffset");
						}
						if (member == L"hashregion" || member == L"spatialhash") {
							migoto::BufferHashQuery query{};
							if (!ParseHashQueryArgs(member == L"hashregion" ?
									migoto::BufferRegionHashKind::RegionHash : migoto::BufferRegionHashKind::SpatialHash, query)) {
								ok = false;
								return 0.0f;
							}
							query.hasRegion = hasRegionPrefix;
							query.regionOffset = regOff;
							query.regionLength = regLen;
							const std::wstring key = ToLowerFast(name);
							const bool isNull = key == L"null";
							const bool isThis = key == L"this";
							const bool isIb = key == L"ib";
							const bool isVb = key.size() > 2 && key.compare(0, 2, L"vb") == 0;
							const bool isStageSlot = key.size() > 4 && key[2] == L'-';
							const bool isSo = key.size() >= 3 && key.compare(0, 2, L"so") == 0;
							const bool isResource = MigotoIniCommandListUtils::StartsWithI(key, L"resource");
							uint32_t slot = 0;
							if (isVb && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) || slot >= 32)) {
								ok = false;
								return 0.0f;
							}
							if (isSo && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, 2, &slot) || slot >= 4)) {
								ok = false;
								return 0.0f;
							}
							if (isStageSlot) {
								const bool cbv = key.compare(3, 2, L"cb") == 0;
								const bool uav = key[3] == L'u';
								const bool srv = key[3] == L't';
								const auto stage = Bunny::ShaderStageFromInitial(key[0]);
								if (key[1] != L's' || stage == SrvStage::Unknown || (!cbv && !uav && !srv) ||
									(uav && stage != SrvStage::Compute && stage != SrvStage::Pixel) ||
									!MigotoIniCommandListUtils::ParseUnsignedSuffix(key, cbv ? 5 : 4, &slot) ||
									slot >= (cbv ? 14u : uav ? 64u : 128u)) {
									ok = false;
									return 0.0f;
								}
							}
							if (!isNull && !isThis && !isIb && !isVb && !isStageSlot && !isSo && !isResource) {
								ok = false;
								return 0.0f;
							}
							if (mode == Mode::Validate) {
								if (isResource && context.requireDeclaredVariables && context.resourceDeclared &&
									!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false)) {
									ok = false;
									return 0.0f;
								}
								if (analysis) {
									analysis->Operator(member);
									if (isResource) {
										analysis->plan.namedPropertiesAreMatchFormats = false;
										auto &names = analysis->plan.namedResources;
										if (std::find(names.begin(), names.end(), key) == names.end())
											names.push_back(key);
									}
								}
								if (isIb || isVb) {
									bindingProperties |= IaProperties;
									if (!dynSlot)
										iaSlots |= std::uint64_t{1} << (isIb ? 32u : slot);
								} else if (isStageSlot) {
									const auto stage = Bunny::ShaderStageFromInitial(key[0]);
									bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
								}
								return 0.0f;
							}
							if (isNull || dynOutOfRange)
								return ResourcePropertyResult::RESOURCE_NOT_FOUND;
							return context.regionHash ?
								context.regionHash(context.resourceContext, isResource ? std::wstring_view(name) : std::wstring_view(key),
									context.iniNamespace, query, context.call) :
								ResourcePropertyResult::UNKNOWN;
						}
						const auto property = ParseResourceProperty(member);
						if (property) {
							const auto key = MigotoIniCommandListUtils::ToLower(name);
							if (IsOutputOrSpecialTargetName(key)) {
								if (*property == migoto::ResourceProperty::MatchFormat ||
									*property == migoto::ResourceProperty::SourceStride)
									return ResourcePropertyResult::UNKNOWN;
								if (mode == Mode::Validate) {
									if (analysis)
										analysis->Operator(member);
									return 0.0f;
								}
								if (dynOutOfRange)
									return *property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
								return context.outputProperty ?
									context.outputProperty(context.resourceContext, key, *property) :
									(*property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
							}
						}
						const bool index = !_wcsicmp(name.c_str(), L"ib");
						if (index || !_wcsnicmp(name.c_str(), L"vb", 2)) {
							uint32_t slot = 0;
							if (!property || (!index && (!MigotoIniCommandListUtils::ParseUnsignedSuffix(name, 2, &slot) || slot >= 32))) {
								ok = false;
								return 0;
							}
							if (*property == migoto::ResourceProperty::MatchFormat ||
								*property == migoto::ResourceProperty::SourceStride)
								return ResourcePropertyResult::UNKNOWN;
							if (mode == Mode::Validate) {
								bindingProperties |= IaProperties;
								if (!dynSlot)
									iaSlots |= std::uint64_t{1} << (index ? 32u : slot);
								return 0;
							}
							if (dynOutOfRange)
								return *property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
							return context.iaProperty && context.call ? context.iaProperty(context.resourceContext,
								index ? std::nullopt : std::optional<unsigned>(slot), *property, *context.call) :
								(*property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
						}
						if (name.size() > 4 && name[2] == L'-') {
							const bool cbv = !_wcsnicmp(name.c_str() + 3, L"cb", 2);
							const bool uav = MigotoIniCommandListUtils::ToLowerChar(name[3]) == L'u';
							const bool srv = MigotoIniCommandListUtils::ToLowerChar(name[3]) == L't';
							const auto stage = Bunny::ShaderStageFromInitial(MigotoIniCommandListUtils::ToLowerChar(name[0]));
							uint32_t slot;
							if (!property || MigotoIniCommandListUtils::ToLowerChar(name[1]) != L's' ||
								stage == SrvStage::Unknown || (!cbv && !uav && !srv) ||
								!MigotoIniCommandListUtils::ParseUnsignedSuffix(name, cbv ? 5 : 4, &slot) ||
								(uav && stage != SrvStage::Compute && stage != SrvStage::Pixel) ||
								slot >= (cbv ? 14u : uav ? 64u : 128u)) {
								ok = false;
								return 0;
							}
							if (*property == migoto::ResourceProperty::MatchFormat ||
								*property == migoto::ResourceProperty::SourceStride)
								return ResourcePropertyResult::UNKNOWN;
							if (cbv && *property == migoto::ResourceProperty::Stride)
								return ResourcePropertyResult::ConstantBufferStride;
							if (mode == Mode::Validate) {
								bindingProperties |= stage == SrvStage::Compute ? ComputeSrvProperties : GraphicsSrvProperties;
								return 0;
							}
							if (dynOutOfRange)
								return *property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND;
							const auto view = cbv ? migoto::BoundView::Cbv : uav ? migoto::BoundView::Uav : migoto::BoundView::Srv;
							return context.boundProperty ? context.boundProperty(context.resourceContext, stage, slot, *property, view) :
								(*property == migoto::ResourceProperty::BindFlags ? 0.0f : ResourcePropertyResult::RESOURCE_NOT_FOUND);
						}
						if (!property ||
							(!MigotoIniCommandListUtils::StartsWithI(name, L"Resource") && _wcsicmp(name.c_str(), L"null"))) {
							ok = false;
							return 0.f;
						}
						if (mode == Mode::Validate) {
							if (_wcsicmp(name.c_str(), L"null") && context.requireDeclaredVariables && context.resourceDeclared &&
								!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false)) {
								ok = false;
								return 0.f;
							}
							if (analysis && _wcsicmp(name.c_str(), L"null")) {
								analysis->plan.namedPropertiesAreMatchFormats &= *property == migoto::ResourceProperty::MatchFormat;
								auto &names = analysis->plan.namedResources;
								const auto key = MigotoIniCommandListUtils::ToLower(name);
								if (std::find(names.begin(), names.end(), key) == names.end())
									names.push_back(key);
							}
							return 0.f;
						}
						if (!_wcsicmp(name.c_str(), L"null")) {
							if (*property == migoto::ResourceProperty::MatchFormat || *property == migoto::ResourceProperty::SourceStride)
								return ResourcePropertyResult::UNKNOWN;
							if (*property == migoto::ResourceProperty::BindFlags)
								return 0.0f;
							return ResourcePropertyResult::RESOURCE_NOT_FOUND;
						}
						if (ok && context.resourceProperty) {
							const auto value = context.resourceProperty(context.resourceContext, name, context.iniNamespace, *property);
							if (value)
								return *value;
						}
						ok = false;
						return 0.f;
					}
					if (name.front() != L'$') {
						const std::wstring lowerBare = MigotoIniCommandListUtils::ToLower(name);
						bool isIb = false, isVb = false, isStageSlot = false, isResource = false,
							isOutputOrSpecial = false, isCbv = false, isUav = false, isSrv = false;
						uint32_t bareSlot = 0;
						SrvStage bareStage = SrvStage::Unknown;
						if ((!dynSlot && lowerBare == L"null") ||
							ValidateGenericTargetName(lowerBare, isIb, isVb, isStageSlot, isResource, isOutputOrSpecial, bareSlot, bareStage, isCbv, isUav, isSrv)) {
							if (lowerBare != L"null" && isResource && mode == Mode::Validate && context.requireDeclaredVariables && context.resourceDeclared &&
								!context.resourceDeclared(context.resourceContext, name, context.iniNamespace, false)) {
								ok = false;
								return 0.0f;
							}
							return ParseTextureFilter(name, false, dynOutOfRange, dynSlot);
						}
						if ((name.size() > 4 && name[2] == L'-') || dynSlot) {
							ok = false;
							return 0.0f;
						}
					}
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
					if (mode == Mode::Validate) {
						// Cached plans defer $names to their execution scope. Reject invalid
						// fixed operands before any FIFO selection or random sample.
						const bool checkFixed = analysis && analysis->collectEager &&
							name.front() != L'$' && text->find(L'[') != text->npos;
						if ((checkFixed || context.iniEvaluation != IniEvaluation::Runtime || context.requireDeclaredVariables) &&
							!ValidUnscopedIdentifier(name))
							ok = false;
					}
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
				if ((!random && !function) || (random && (context.iniEvaluation == IniEvaluation::IndirectDispatch ||
					context.iniEvaluation == IniEvaluation::IndirectDraw))) {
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

		std::wstring ParseIdentifier(bool allowIdentityTarget = false)
		{
			(void)allowIdentityTarget;
			size_t start = pos;
			if ((*text)[pos] == L'$') {
				pos = migoto::VariableTokenEnd(*text, pos + 1, true);
				return text->substr(start, pos - start);
			}
			// DX11 permits UTF, hyphens, dots, and spaced namespaces in Resource*
			// and Filter* target names across bare, @, #, and -> member expressions.
			auto startsExtendedTarget = [&](const wchar_t *prefix, size_t prefixLen) {
				if (start + prefixLen >= text->size() || _wcsnicmp(text->data() + start, prefix, prefixLen) != 0)
					return false;
				const wchar_t next = (*text)[start + prefixLen];
				if (iswspace(next) || wcschr(L"[]()+*/%=<>!&|^~$@#,", next))
					return false;
				if (next == L'-' && text->compare(start + prefixLen, 2, L"->") == 0)
					return false;
				return true;
			};
			if (startsExtendedTarget(L"resource", 8) || startsExtendedTarget(L"filter", 6)) {
				migoto::NamespaceScanner scope;
				for (; pos < text->size(); ++pos) {
					const wchar_t ch = (*text)[pos];
					if (scope.Consume(ch, *text, pos))
						continue;
					if (iswspace(ch) || wcschr(L"[]()+*/%=<>!&|^~$@#,", ch) ||
						(ch == L'-' && text->compare(pos, 2, L"->") == 0))
						break;
				}
				return text->substr(start, pos - start);
			}
			while (pos < text->size() && IsIdentifierChar((*text)[pos]))
				++pos;
			// A contiguous stage/register spelling is a target. A spaced minus remains subtraction.
			if (pos == start + 2 && pos + 2 < text->size() && (*text)[pos] == L'-' &&
				MigotoIniCommandListUtils::ToLowerChar((*text)[start + 1]) == L's' &&
				Bunny::ShaderStageFromInitial(MigotoIniCommandListUtils::ToLowerChar((*text)[start])) != SrvStage::Unknown) {
				size_t digits = pos + 1;
				const wchar_t regChar = MigotoIniCommandListUtils::ToLowerChar((*text)[digits]);
				if (regChar == L't' || regChar == L'u')
					++digits;
				else if (!_wcsnicmp(text->c_str() + digits, L"cb", 2))
					digits += 2;
				size_t end = digits;
				while (end < text->size() && (*text)[end] >= L'0' && (*text)[end] <= L'9')
					++end;
				if (digits > pos + 1 && end == digits && end < text->size() && (*text)[end] == L'[') {
					pos = digits;
				} else if (digits > pos + 1 && end > digits && (text->compare(end, 2, L"->") == 0 ||
					end == text->size() || !IsIdentifierChar((*text)[end]))) {
					pos = end;
				}
			}
			return text->substr(start, pos - start);
		}

		bool ValidUnscopedIdentifier(const std::wstring &raw)
		{
			const auto name = ToLowerFast(raw);
			if (context.iniEvaluation == IniEvaluation::IndirectDispatch || context.iniEvaluation == IniEvaluation::IndirectDraw) {
				if (migoto::ValidScalarVariableName(name) || name == L"draw_type" || name == L"draw_number" ||
					name == L"dispatch_number" || name == L"indirect_offset")
					return true;
				if (context.iniEvaluation == IniEvaluation::IndirectDraw) {
					if (migoto::ShaderFilterStage(name) != std::wstring_view::npos)
						return name != L"cs";
					return name == L"vertex_count" || name == L"index_count" || name == L"instance_count" ||
						name == L"first_vertex" || name == L"first_index" || name == L"first_instance";
				}
				return name == L"cs" || name == L"thread_group_count_x" || name == L"thread_group_count_y" ||
					name == L"thread_group_count_z";
			}
			if (name.front() == L'$') {
				if (context.iniEvaluation == IniEvaluation::Runtime && FindLocal(context, name))
					return true;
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
			if (context.iniEvaluation == IniEvaluation::Runtime) {
				unsigned slot = 0;
				return type != ParamOverrideType::INVALID || FrameTiming::Find(name) ||
					migoto::ShaderFilterStage(name) != std::wstring_view::npos ||
					(name.compare(0, 7, L"scissor") == 0 && migoto::ParseIndexedScissor(name, slot) != ParamOverrideType::INVALID) ||
					name == L"compute_dispatch_succeeded" ||
					(name.size() == 8 && name.compare(0, 7, L"ps_hash") == 0 && name.back() >= L'0' && name.back() <= L'3');
			}
			if (type == ParamOverrideType::RES_WIDTH || type == ParamOverrideType::RES_HEIGHT ||
				type == ParamOverrideType::EFFECTIVE_DPI || type == ParamOverrideType::CURSOR_VISIBLE) {
				usesWindowSnapshot = true;
				if (type == ParamOverrideType::RES_WIDTH || type == ParamOverrideType::RES_HEIGHT)
					frameVarMask |= kFrameVarWindow;
				else if (type == ParamOverrideType::CURSOR_VISIBLE)
					frameVarMask |= kFrameVarCursor;
				else
					frameVarMask |= kFrameVarOther;
			}
			if (context.iniEvaluation == IniEvaluation::KeyCondition && type == ParamOverrideType::CURSOR_VISIBLE)
				return true;
			return migoto::AllowedOutsideCommandList(type);
		}

		float LookupIdentifier(const std::wstring &name)
		{
			if (context.iniEvaluation == IniEvaluation::Setting || context.iniEvaluation == IniEvaluation::FileCondition) {
				const std::wstring lower = ToLowerFast(name);
				if (lower == L"sli" || lower == L"stereo_active" || lower == L"stereo_available")
					return 0;
				// DX11 accepts hunting here; frame_analysis requires command-list scope.
				if (lower == L"hunting") {
					if (LookupVariable(context, L"hunting") == 0)
						return 0;
				}
				const bool snapshot = context.iniEvaluation == IniEvaluation::Setting &&
					(lower.front() == L'$' || lower == L"time" || lower == L"frame_number");
				if (!snapshot && lower != L"inf" && lower != L"infinity" && lower != L"nan") {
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
		GlobalVariables *declarations = nullptr, int *frameVarMaskOut = nullptr)
	{
		ExpressionContext context;
		context.initializing = declarations;
		context.iniNamespace = iniNamespace;
		context.iniEvaluation = IniEvaluation::KeyCondition;
		ExpressionParser syntax(text, context, ExpressionParser::Mode::Validate);
		syntax.Parse();
		if (syntax.ok && syntax.usesWindowSnapshot) {
			usesWindowSnapshot = true;
			if (declarations)
				declarations->referencedFrameVariableMask |= syntax.frameVarMask;
			if (frameVarMaskOut)
				*frameVarMaskOut |= syntax.frameVarMask;
		}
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
		BranchFrame() = default;
		BranchFrame(bool parent, bool current, bool taken, size_t depth = 0)
			: parentActive(parent), active(current), branchTaken(taken), scopeDepth(depth) {}

		bool parentActive = true;
		bool active = true;
		bool branchTaken = false;
		bool section = false;
		std::uint32_t localLayers = 0;
		size_t scopeDepth = 0;
	};

	// The first affected post owns the branch's final pre values. All posts
	// through end (exclusive) must see each other's updates to this same map.
	class PostLocalScope
	{
	public:
		size_t end;
		std::unordered_map<std::wstring, double> values;
	};

	// Defer expression evaluation in the originating INI namespace.
	class PostAssignment
	{
	public:
		std::wstring name;
		std::wstring expression;
		std::wstring iniNamespace;
		size_t localDepth = 0;
		std::vector<PostLocalScope> locals;
		// The registry owns only weak references to file pools.
		PoolBinding pools;
	};

	class State
	{
	public:
		std::vector<std::unordered_map<std::wstring, double>> localScopes;
		std::vector<LocalScopeBloom> localScopeBlooms;
		DrawCallParameters call;
		std::optional<DrawDispatchNumbers> callNumbers;
		std::optional<unsigned> huntingMode;
		GlobalVariables *initializing = nullptr;
		const void *resourceContext = nullptr;

		ResourcePropertyReader resourceProperty = nullptr;
		BoundPropertyReader boundProperty = nullptr;
		TextureFilterReader textureFilter = nullptr;
		TargetTextureFilterReader targetTextureFilter = nullptr;
		TargetPoolIndexReader targetPoolIndex = nullptr;
		RtDimensionReader rtDimension = nullptr;
		IaPropertyReader iaProperty = nullptr;
		ScissorReader scissor = nullptr;
		ShaderReflectionReader shaderReflection = nullptr;
		LayoutElementReader layoutElement = nullptr;
		TargetIdentityReader targetIdentity = nullptr;
		RegionHashReader regionHash = nullptr;
		OutputPropertyReader outputProperty = nullptr;
		HammingDistanceReader hammingDistance = nullptr;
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
			localScopeBlooms.push_back({});
		}

		void PopLocalScope()
		{
			if (!localScopes.empty())
				localScopes.pop_back();
			if (localScopeBlooms.size() > localScopes.size())
				localScopeBlooms.resize(localScopes.size());
		}

		void ClearLocalScopes()
		{
			localScopes.clear();
			localScopeBlooms.clear();
		}

		void InvalidateLocalScopeBloom(size_t index)
		{
			if (index < localScopeBlooms.size())
				localScopeBlooms[index] = { 0, SIZE_MAX };
		}

		void SeedTopLocalScope(const std::unordered_map<std::wstring, double> &seed)
		{
			if (localScopes.empty())
				return;
			if (localScopeBlooms.size() != localScopes.size())
				localScopeBlooms.resize(localScopes.size(), { 0, SIZE_MAX });
			auto &locals = localScopes.back();
			auto &bloom = localScopeBlooms.back();
			const bool wasSynced = (bloom.knownSize == locals.size());
			for (const auto &[k, v] : seed) {
				locals[k] = v;
				if (wasSynced)
					bloom.mask |= LocalNameBloomMask(k);
			}
			bloom.knownSize = wasSynced ? locals.size() : SIZE_MAX;
		}

		void LeaveBranchScope()
		{
			if (branches.empty())
				return;
			auto &frame = branches.back();
			if (localScopes.size() <= frame.scopeDepth)
				return;
			// Only the queue suffix can see this arm. Fold its depths back to
			// the parent so a sibling cannot pick up any of the same posts.
			size_t first = postAssignments.size();
			for (size_t depth = localScopes.size(); first && depth > frame.scopeDepth; --depth) {
				const auto previous = first;
				while (first && postAssignments[first - 1].localDepth >= depth)
					postAssignments[--first].localDepth = frame.scopeDepth;
				if (first != previous)
					postAssignments[first].locals.push_back({postAssignments.size(), std::move(localScopes[depth - 1])});
			}
			frame.localLayers = 0;
			localScopes.resize(frame.scopeDepth);
			if (localScopeBlooms.size() > frame.scopeDepth)
				localScopeBlooms.resize(frame.scopeDepth);
		}

		void UnwindBranches(size_t depth = 0)
		{
			while (branches.size() > depth) {
				LeaveBranchScope();
				branches.pop_back();
			}
		}

		bool HasControlBranch() const
		{
			return !branches.empty() && !branches.back().section;
		}

		bool Active() const
		{
			return branches.empty() ? true : branches.back().active;
		}

		ExpressionContext Context(std::wstring_view iniNamespace = {})
		{
			ExpressionContext context;
			context.localScopes = &localScopes;
			context.localScopeBlooms = &localScopeBlooms;
			context.call = &call;
			context.callNumbers = callNumbers ? &*callNumbers : nullptr;
			context.iniNamespace = iniNamespace;
			context.initializing = initializing;
			context.huntingMode = huntingMode;
			context.resourceContext = resourceContext;
			context.resourceProperty = resourceProperty;
			context.boundProperty = boundProperty;
			context.textureFilter = textureFilter;
			context.targetTextureFilter = targetTextureFilter;
			context.targetPoolIndex = targetPoolIndex;
			context.rtDimension = rtDimension;
			context.iaProperty = iaProperty;
			context.scissor = scissor;
			context.shaderReflection = shaderReflection;
			context.layoutElement = layoutElement;
			context.targetIdentity = targetIdentity;
			context.regionHash = regionHash;
			context.outputProperty = outputProperty;
			context.hammingDistance = hammingDistance;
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
			const auto name = ExtractVariableName(key);
			if (migoto::ValidVariableName(name)) {
				// Only materialize a branch scope when it actually declares a local.
				if (!branches.empty()) {
					auto &frame = branches.back();
					const auto depth = localScopes.size();
					// Split only this branch's own scope after a post. A nested command
					// owns its own section scope even if its caller is inside an if.
					if (depth == frame.scopeDepth || (depth == frame.scopeDepth + frame.localLayers &&
						!postAssignments.empty() && postAssignments.back().localDepth == depth)) {
						PushLocalScope();
						++frame.localLayers;
					}
				} else if (localScopes.empty()) {
					PushLocalScope();
				}
				const std::wstring &keyRef = iniNamespace.empty() ? name : NamespacedVariableTls(name, iniNamespace);
				// Self-reference reads the new local, including when it masks a global.
				// Bare `local $x` without `= expr` preserves its retained static value across calls (DX11 parity).
				const size_t prevScopeSize = localScopes.back().size();
				auto [it, inserted] = localScopes.back().try_emplace(keyRef, 0.0);
				if (localScopeBlooms.size() == localScopes.size()) {
					auto &sb = localScopeBlooms.back();
					if (sb.knownSize == prevScopeSize) {
						sb.mask |= LocalNameBloomMask(name);
						sb.knownSize = localScopes.back().size();
					} else {
						sb.knownSize = SIZE_MAX;
					}
				}
				if (!value.empty())
					it->second = Evaluate(value, iniNamespace);
			}
		}

		void Assign(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			std::wstring trimmed = MigotoIniCommandListUtils::Trim(key);
			if (trimmed.size() > 4 && !_wcsnicmp(trimmed.c_str(), L"pre ", 4))
				trimmed = MigotoIniCommandListUtils::Trim(trimmed.substr(4));
			std::wstring poolName, poolIndexExpr;
			if (ParsePoolVariableSyntax(trimmed, poolName, poolIndexExpr)) {
				AssignExpression(trimmed, value, iniNamespace);
				return;
			}
			const auto name = ExtractVariableName(key);
			if (!name.empty())
				AssignExpression(name, value, iniNamespace);
		}

		void AssignSymbol(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {})
		{
			AssignExpression(NormalizeVariableName(key), value, iniNamespace);
		}

		void AssignExpression(const std::wstring &name, const std::wstring &expression, std::wstring_view iniNamespace,
			const PoolBinding *queuedPools = nullptr)
		{
			if (name.empty())
				return;
			if (queuedPools) {
				std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
				if (*queuedPools != VariableStore::current.poolRegistry)
					return;
			}
			const auto context = Context(iniNamespace);
			std::wstring poolName, poolIndexExpr;
			if (ParsePoolVariableSyntax(name, poolName, poolIndexExpr)) {
				const std::wstring trimmedVal = MigotoIniCommandListUtils::Trim(expression);
				const bool isNullVal = !_wcsicmp(trimmedVal.c_str(), L"null");
				if (poolIndexExpr == L"*") {
					if (isNullVal) {
						ClearPoolVariables(context, poolName, std::nullopt, queuedPools);
						return;
					}
					ExpressionParser valParser(expression, context);
					const float val = expression.empty() ? 0.f : valParser.Parse(queuedPools);
					if (!valParser.ok || valParser.RejectedPoolOperand())
						return;
					const PoolBinding *pools = queuedPools ? queuedPools : valParser.BoundPools();
					WriteAllPoolVariables(context, poolName, val, pools);
					return;
				}
				ExpressionParser idxParser(poolIndexExpr, context);
				const float idxVal = idxParser.Parse(queuedPools);
				if (!idxParser.ok || idxParser.RejectedPoolOperand())
					return;
				if (isNullVal) {
					const PoolBinding *pools = queuedPools ? queuedPools : idxParser.BoundPools();
					ClearPoolVariables(context, poolName, idxVal, pools);
					return;
				}
				ExpressionParser valParser(expression, context);
				const float val = expression.empty() ? 0.f : valParser.Parse(queuedPools);
				if (!valParser.ok || valParser.RejectedPoolOperand())
					return;
				const PoolBinding *pools = queuedPools ? queuedPools :
					(valParser.BoundPools() ? valParser.BoundPools() : idxParser.BoundPools());
				WritePoolVariable(context, poolName, idxVal, val, pools);
				return;
			}
			float *iniTarget = nullptr;
			migoto::IniParameterName parameter{};
			if (localIniParams && migoto::ParseIniParameterName(name.c_str(), parameter)) {
				if (static_cast<unsigned>(parameter.index) >= localIniParamSlots)
					return;
				iniTarget = localIniParams + IniParamComponentOffset(parameter);
			}
			auto *local = iniTarget ? nullptr : FindLocal(context, name);
			if (!iniTarget && !local && IsLockedGlobal(context, name))
				return;
			// Keep the bound registry alive until the write is committed.
			ExpressionParser parser(expression, context);
			const float value = expression.empty() ? 0.f : parser.Parse(queuedPools);
			if (!parser.ok)
				return;
			// A callback may reload after reading a local or a literal. Check the
			// queue's owner at commit even if this expression contains no getter.
			if (!iniTarget && !local) {
				SetScopedGlobal(context, name, value, false, queuedPools ? queuedPools : parser.BoundPools());
				return;
			}
			std::unique_lock lock(VariableStore::globalsMutex, std::defer_lock);
			if (queuedPools) {
				lock.lock();
				if (*queuedPools != VariableStore::current.poolRegistry)
					return;
			}
			if (iniTarget)
				*iniTarget = value;
			else
				*local = value;
		}

		void QueuePostAssign(const std::wstring &key, const std::wstring &value, std::wstring_view iniNamespace = {},
			std::optional<std::uint64_t> generation = {})
		{
			std::wstring_view trimmed = MigotoIniCommandListUtils::TrimView(key);
			if (StartsWithAsciiI(trimmed, L"post "))
				trimmed = MigotoIniCommandListUtils::TrimView(trimmed.substr(5));
			const std::wstring name = ToLowerFast(trimmed);
			if ((!name.empty() && name.front() == L'$') || MigotoIniCommandListUtils::IsShaderConstantKey(name)) {
				PoolBinding pools;
				if (!initializing) {
					std::lock_guard lock(VariableStore::globalsMutex);
					// Constants can publish the next registry while an older command is still running.
					const auto &globals = VariableStore::current;
					if (generation && *generation != globals.poolGeneration)
						return;
					pools = globals.poolRegistry;
				}
				postAssignments.push_back({name, value, std::wstring(iniNamespace), localScopes.size(), {}, std::move(pools)});
			}
		}

		void FlushPostAssignments(size_t first = 0, bool includeEarlierScopes = true)
		{
			if (first >= postAssignments.size())
				return;
			std::vector<PostLocalScope *> visible;
			for (size_t i = includeEarlierScopes ? 0 : first; i < postAssignments.size(); ++i) {
				auto &assignment = postAssignments[i];
				// Inner branches close first. Reopen outer scopes first, including
				// those crossing a partial flush's starting position.
				for (auto it = assignment.locals.rbegin(); it != assignment.locals.rend(); ++it) {
					if (it->end <= first)
						continue;
					visible.push_back(&*it);
					std::uint64_t bloom = 0;
					for (const auto &[k, v] : it->values)
						bloom |= LocalNameBloomMask(k);
					localScopes.push_back(std::move(it->values));
					localScopeBlooms.push_back({ bloom, localScopes.back().size() });
				}
				if (i < first)
					continue;
				AssignExpression(assignment.name, assignment.expression, assignment.iniNamespace,
					initializing ? nullptr : &assignment.pools);
				while (!visible.empty() && visible.back()->end == i + 1) {
					auto &scope = *visible.back();
					scope.values.swap(localScopes.back());
					scope.end = first;
					localScopes.pop_back();
					if (localScopeBlooms.size() > localScopes.size())
						localScopeBlooms.resize(localScopes.size());
					visible.pop_back();
				}
			}
			postAssignments.resize(first);
		}

		void ApplyControlFlow(const std::wstring &rawLine, std::wstring_view iniNamespace = {})
		{
			const std::wstring_view line = MigotoIniCommandListUtils::TrimView(rawLine);
			if (StartsWithAsciiI(line, L"if ")) {
				bool parent = Active();
				bool condition = parent && EvaluateBool(std::wstring(line.substr(3)), iniNamespace);
				branches.push_back({parent, condition, condition, localScopes.size()});
				return;
			}
			if (!HasControlBranch())
				return;
			if (StartsWithAsciiI(line, L"elif ") || StartsWithAsciiI(line, L"else if ")) {
				LeaveBranchScope();
				BranchFrame &frame = branches.back();
				size_t prefix = StartsWithAsciiI(line, L"elif ") ? 5 : 8;
				bool condition = frame.parentActive && !frame.branchTaken && EvaluateBool(std::wstring(line.substr(prefix)), iniNamespace);
				frame.active = condition;
				frame.branchTaken = frame.branchTaken || condition;
				return;
			}
			if (EqualsAsciiI(line, L"else")) {
				LeaveBranchScope();
				BranchFrame &frame = branches.back();
				frame.active = frame.parentActive && !frame.branchTaken;
				frame.branchTaken = true;
				return;
			}
			if (EqualsAsciiI(line, L"endif"))
				UnwindBranches(branches.size() - 1);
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
		const std::wstring_view trimmed = MigotoIniCommandListUtils::TrimView(value);
		auto name = ToLowerFast(trimmed);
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

	static int FrameVariableBit(const std::wstring &normalized)
	{
		if (normalized == L"window_width" || normalized == L"window_height" ||
			normalized == L"res_width" || normalized == L"res_height" ||
			normalized == L"rt_width" || normalized == L"rt_height")
			return kFrameVarWindow;
		if (normalized == L"cursor_screen_x" || normalized == L"cursor_screen_y" ||
			normalized == L"cursor_window_x" || normalized == L"cursor_window_y" ||
			normalized == L"cursor_x" || normalized == L"cursor_y" ||
			normalized == L"cursor_showing" || normalized == L"cursor_visible" ||
			normalized == L"cursor_hotspot_x" || normalized == L"cursor_hotspot_y")
			return kFrameVarCursor;
		if (normalized == L"effective_dpi" || normalized == L"sli" ||
			normalized == L"stereo_active" || normalized == L"stereo_available")
			return kFrameVarOther;
		return 0;
	}

	// Cold path: classifies per-frame variable references into window/cursor/other
	// bits so Present only polls the categories actually read by active expressions.
	static void MarkFrameVariableReferenced(const std::wstring &normalized, GlobalVariables *initializing)
	{
		const int current = initializing ? initializing->referencedFrameVariableMask :
			VariableStore::frameVariableReferenced.load(std::memory_order_relaxed);
		if ((current & kFrameVarAll) == kFrameVarAll)
			return;
		const int bit = FrameVariableBit(normalized);
		if (!bit || (current & bit) == bit)
			return;
		if (initializing) {
			initializing->referencedFrameVariable = true;
			initializing->referencedFrameVariableMask |= bit;
		} else {
			VariableStore::frameVariableReferenced.fetch_or(bit, std::memory_order_release);
		}
	}

	// Parse-time scan over INI expressions so mods reading window/resolution/cursor
	// globals outside [Constants] or native [Present] do not observe 0.0 on frame 0.
	static void ScanExpressionForFrameVariables(std::wstring_view expr, GlobalVariables *initializing)
	{
		if (expr.empty())
			return;
		auto allBitsSet = [initializing]() {
			const int mask = initializing ? initializing->referencedFrameVariableMask :
				VariableStore::frameVariableReferenced.load(std::memory_order_relaxed);
			return (mask & kFrameVarAll) == kFrameVarAll;
		};
		if (allBitsSet())
			return;
		auto isIdent = [](wchar_t ch) {
			return ch == L'_' || (ch >= L'a' && ch <= L'z') ||
				(ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9');
		};
		size_t i = 0;
		while (i < expr.size()) {
			const wchar_t ch = expr[i];
			if (ch == L'$') {
				++i;
				while (i < expr.size() && (isIdent(expr[i]) || expr[i] == L'\\'))
					++i;
				continue;
			}
			if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || ch == L'_') {
				const size_t start = i;
				while (i < expr.size() && isIdent(expr[i]))
					++i;
				const size_t len = i - start;
				if (len >= 3 && len <= 16) {
					std::wstring lower;
					lower.reserve(len);
					for (size_t k = start; k < i; ++k)
						lower.push_back(static_cast<wchar_t>(towlower(expr[k])));
					MarkFrameVariableReferenced(lower, initializing);
					if (allBitsSet())
						return;
				}
				continue;
			}
			++i;
		}
	}

	static std::wstring ExtractVariableName(const std::wstring &key)
	{
		std::wstring_view text = MigotoIniCommandListUtils::TrimView(key);
		static constexpr std::wstring_view kPrefixes[] = { L"post ", L"local ", L"global persist ", L"global ", L"persist " };
		for (const std::wstring_view prefix : kPrefixes) {
			if (StartsWithAsciiI(text, prefix)) {
				text = MigotoIniCommandListUtils::TrimView(text.substr(prefix.size()));
				break;
			}
		}
		return (text.empty() || text[0] != L'$') ? std::wstring() : ToLowerFast(text);
	}

	static const std::wstring &NamespacedVariableTls(std::wstring_view name, std::wstring_view iniNamespace)
	{
		static thread_local bool tlsNsInit = false;
		static thread_local std::wstring tlsNsRaw;
		static thread_local std::wstring tlsNsPrefix;
		static thread_local std::wstring tlsQualified;
		if (name.empty()) {
			tlsQualified.clear();
			return tlsQualified;
		}
		if (iniNamespace.empty()) {
			tlsQualified = ToLowerFast(name);
			return tlsQualified;
		}
		if (!tlsNsInit || tlsNsRaw != iniNamespace) {
			tlsNsInit = true;
			tlsNsRaw.assign(iniNamespace.data(), iniNamespace.size());
			tlsNsPrefix.clear();
			tlsNsPrefix.reserve(3 + iniNamespace.size());
			tlsNsPrefix.append(L"$\\", 2);
			for (wchar_t c : iniNamespace) {
				if (c < 128)
					tlsNsPrefix += (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
				else
					tlsNsPrefix += static_cast<wchar_t>(std::towlower(c));
			}
			tlsNsPrefix += L'\\';
		}
		tlsQualified.assign(tlsNsPrefix);
		for (wchar_t c : name.substr(1)) {
			if (c <= 127)
				tlsQualified += (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
			else
				tlsQualified += static_cast<wchar_t>(std::towlower(c));
		}
		return tlsQualified;
	}

	static std::uint64_t LocalNameBloomMask(std::wstring_view key) noexcept
	{
		if (key.empty())
			return 0;
		const size_t slash = key.rfind(L'\\');
		const std::wstring_view tail = (slash != std::wstring_view::npos)
			? key.substr(slash + 1)
			: (key[0] == L'$' ? key.substr(1) : key);
		std::uint64_t h = 14695981039346656037ull;
		for (wchar_t c : tail) {
			const std::uint32_t lc = (c < 128)
				? static_cast<std::uint32_t>((c >= L'A' && c <= L'Z') ? (c + (L'a' - L'A')) : c)
				: static_cast<std::uint32_t>(std::towlower(c));
			h ^= lc;
			h *= 1099511628211ull;
		}
		return (std::uint64_t{1} << (h & 63u)) | (std::uint64_t{1} << ((h >> 6) & 63u));
	}

	static double *FindLocal(ExpressionContext context, const std::wstring &name,
		const std::wstring *preparedQualified = nullptr)
	{
		if (!context.localScopes || context.localScopes->empty() || name.size() < 2 || name[0] != L'$' || name[1] == L'\\')
			return nullptr;
		const bool hasBlooms = context.localScopeBlooms && context.localScopeBlooms->size() == context.localScopes->size();
		const std::uint64_t nameMask = hasBlooms ? LocalNameBloomMask(name) : 0;
		const std::wstring *key = preparedQualified;
		for (size_t i = context.localScopes->size(); i-- > 0;) {
			auto &scope = (*context.localScopes)[i];
			if (scope.empty())
				continue;
			if (hasBlooms) {
				auto &sb = (*context.localScopeBlooms)[i];
				if (sb.knownSize != scope.size()) {
					std::uint64_t m = 0;
					for (const auto &[k, v] : scope)
						m |= LocalNameBloomMask(k);
					sb.mask = m;
					sb.knownSize = scope.size();
				}
				if ((sb.mask & nameMask) != nameMask)
					continue;
			}
			if (!key && !context.iniNamespace.empty())
				key = &NamespacedVariableTls(name, context.iniNamespace);
			auto found = scope.find(key && !key->empty() ? *key : name);
			if (found != scope.end())
				return &found->second;
		}
		return nullptr;
	}

	static FastIniParamsTable *GetThreadFastIniParamsTable()
	{
		const auto rev = VariableStore::fastIniParamsRevision.load(std::memory_order_acquire);
		thread_local std::uint64_t tlRev = 0;
		thread_local std::shared_ptr<FastIniParamsTable> tlTable;
		if (tlRev != rev || !tlTable) {
			std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
			tlTable = VariableStore::fastIniParams;
			tlRev = VariableStore::fastIniParamsRevision.load(std::memory_order_relaxed);
		}
		return tlTable.get();
	}

	static void SetIniParamFastUncheckedInTable(FastIniParamsTable &tbl, unsigned offset, float value) noexcept
	{
		tbl.values[offset].store(value, std::memory_order_relaxed);
		const size_t wIdx = offset >> 6;
		const std::uint64_t bit = std::uint64_t{1} << (offset & 63u);
		if ((tbl.present[wIdx].load(std::memory_order_relaxed) & bit) == 0) {
			tbl.present[wIdx].fetch_or(bit, std::memory_order_release);
			if (tbl.hasAnyPresent.load(std::memory_order_relaxed) == 0)
				tbl.hasAnyPresent.store(1, std::memory_order_release);
		}
	}

	static void SetIniParamFastUncheckedLocked(unsigned offset, float value) noexcept
	{
		if (auto *tbl = VariableStore::fastIniParams.get())
			SetIniParamFastUncheckedInTable(*tbl, offset, value);
	}

	static bool SetIniParamFast(unsigned offset, float value)
	{
		if (offset >= kFastIniParamComponents)
			return false;
		auto *tbl = GetThreadFastIniParamsTable();
		if (!tbl)
			return false;
		const size_t wIdx = offset >> 6;
		const std::uint64_t bit = std::uint64_t{1} << (offset & 63u);
		if (tbl->locked[wIdx].load(std::memory_order_relaxed) & bit)
			return true;
		if (tbl->persistent[wIdx].load(std::memory_order_relaxed) & bit)
			return false;
		SetIniParamFastUncheckedInTable(*tbl, offset, value);
		return true;
	}

	static void CopyFastIniParams(float *out, size_t count)
	{
		if (!out || count == 0)
			return;
		const auto *tbl = GetThreadFastIniParamsTable();
		if (!tbl || !tbl->hasAnyPresent.load(std::memory_order_acquire))
			return;
		const size_t limit = (std::min)(count, kFastIniParamComponents);
		for (size_t w = 0; w < kFastIniParamWords; ++w) {
			std::uint64_t mask = tbl->present[w].load(std::memory_order_acquire);
			if (!mask)
				continue;
			const size_t base = w << 6;
			if (base >= limit)
				break;
			while (mask) {
				const unsigned bit = CountTrailingZeros64(mask);
				const size_t idx = base + bit;
				if (idx < limit)
					out[idx] = tbl->values[idx].load(std::memory_order_relaxed);
				mask &= mask - 1;
			}
		}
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

		const bool isUserVar = !normalized.empty() && normalized.front() == L'$';
		if (isUserVar) {
			if (!context.initializing && !missing) {
				if (const auto *ft = GetThreadFastTable()) {
					size_t idx = CachedGlobalSlot::kUnresolved;
					if (!context.iniNamespace.empty() && normalized.size() > 1 && normalized[1] != L'\\') {
						const auto it = ft->indexByName.find(NamespacedVariableTls(normalized, context.iniNamespace));
						if (it != ft->indexByName.end())
							idx = it->second;
					}
					if (idx == CachedGlobalSlot::kUnresolved) {
						const auto it = ft->indexByName.find(normalized);
						if (it != ft->indexByName.end())
							idx = it->second;
					}
					if (idx < ft->count)
						return ft->values[idx].load(std::memory_order_relaxed);
				}
			}
		} else {
			migoto::IniParameterName parameter{};
			if (context.localIniParams && migoto::ParseIniParameterName(normalized.c_str(), parameter))
				return static_cast<unsigned>(parameter.index) < context.localIniParamSlots ?
					context.localIniParams[IniParamComponentOffset(parameter)] : 0.0;

			unsigned fastIniOff = 0;
			if (!context.initializing && TryParseCanonicalFastIniParamOffset(normalized, &fastIniOff)) {
				if (const auto *tbl = GetThreadFastIniParamsTable()) {
					const size_t wIdx = fastIniOff >> 6;
					const std::uint64_t bit = std::uint64_t{1} << (fastIniOff & 63u);
					if (tbl->present[wIdx].load(std::memory_order_acquire) & bit)
						return static_cast<double>(tbl->values[fastIniOff].load(std::memory_order_relaxed));
					if (missing)
						*missing = true;
					return 0.0;
				}
			}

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
			if ((normalized == L"cursor_showing" || normalized == L"cursor_visible") && !context.initializing) {
				MarkFrameVariableReferenced(normalized, context.initializing);
				const auto *read = runtimeDiagnostics.load(std::memory_order_acquire);
				if (read && read->cursorShowing)
					return read->cursorShowing() ? 1.0 : 0.0;
			}
			if (normalized == L"rt_width" || normalized == L"rt_height") {
				return context.rtDimension ?
					context.rtDimension(context.resourceContext, normalized == L"rt_height") : -1.0f;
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
			if (!normalized.empty()) {
				if (normalized.compare(0, 7, L"scissor") == 0) {
					unsigned slot = 0;
					const auto edge = normalized.compare(0, 8, L"scissor_") == 0 ? migoto::ScissorEdge(normalized.c_str() + 8) :
						migoto::ParseIndexedScissor(normalized, slot);
					if (edge != ParamOverrideType::INVALID)
						return context.scissor ? context.scissor(context.resourceContext, slot, edge) : 0.0f;
				}
				if (const auto stage = migoto::ShaderFilterStage(normalized); stage != std::wstring_view::npos)
					return context.shaderFilter ? context.shaderFilter(context.resourceContext, stage) : -0.0f;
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

			if (!normalized.empty())
				MarkFrameVariableReferenced(normalized, context.initializing);
		}

		auto read = [&](const GlobalVariables &globals, bool useFastTable) {
			const auto found = FindGlobal(globals, normalized, context.iniNamespace);
			if (found != globals.values.end()) {
				if (useFastTable && VariableStore::fastTable) {
					const auto it = VariableStore::fastTable->indexByName.find(found->first);
					if (it != VariableStore::fastTable->indexByName.end())
						return VariableStore::fastTable->values[it->second].load(std::memory_order_relaxed);
				}
				return found->second;
			}
			if (missing)
				*missing = true;
			return 0.0;
		};
		if (context.initializing)
			return read(*context.initializing, false);
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return read(VariableStore::current, true);
	}

	static auto FindGlobal(const GlobalVariables &globals, const std::wstring &name, std::wstring_view iniNamespace,
		const std::wstring *preparedQualified = nullptr)
		-> std::unordered_map<std::wstring, double>::const_iterator
	{
		if (!iniNamespace.empty() && name.size() > 1 && name[0] == L'$' && name[1] != L'\\') {
			const auto found = preparedQualified ? globals.values.find(*preparedQualified) :
				globals.values.find(NamespacedVariableTls(name, iniNamespace));
			if (found != globals.values.end())
				return found;
		}
		return globals.values.find(name);
	}

	static FastGlobalTable *GetThreadFastTable()
	{
		const auto rev = VariableStore::fastRevision.load(std::memory_order_acquire);
		if (rev == 0)
			return nullptr;
		thread_local std::uint64_t tlRev = 0;
		thread_local std::shared_ptr<FastGlobalTable> tlTable;
		if (tlRev != rev) {
			std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
			tlTable = VariableStore::fastTable;
			tlRev = VariableStore::fastRevision.load(std::memory_order_relaxed);
		}
		return tlTable.get();
	}

	static size_t ResolveFastSlot(const FastGlobalTable &ft, const std::wstring &name,
		std::wstring_view iniNamespace, const std::wstring *preparedQualified, const CachedGlobalSlot &cache)
	{
		if (cache.revision.load(std::memory_order_acquire) == ft.revision)
			return cache.index.load(std::memory_order_relaxed);
		size_t idx = CachedGlobalSlot::kUnresolved;
		if (!iniNamespace.empty() && name.size() > 1 && name[0] == L'$' && name[1] != L'\\') {
			const auto it = preparedQualified ? ft.indexByName.find(*preparedQualified) :
				ft.indexByName.find(NamespacedVariableTls(name, iniNamespace));
			if (it != ft.indexByName.end())
				idx = it->second;
		}
		if (idx == CachedGlobalSlot::kUnresolved) {
			const auto it = ft.indexByName.find(name);
			if (it != ft.indexByName.end())
				idx = it->second;
		}
		if (idx < ft.count) {
			cache.index.store(idx, std::memory_order_relaxed);
			cache.revision.store(ft.revision, std::memory_order_release);
		}
		return idx;
	}

	static void SyncFastSlotLocked(const std::wstring &key, double value)
	{
		if (const auto &ft = VariableStore::fastTable) {
			const auto it = ft->indexByName.find(key);
			if (it != ft->indexByName.end())
				ft->values[it->second].store(value, std::memory_order_relaxed);
		}
	}

	static double ReadPreparedUserVariable(ExpressionContext context, const std::wstring &name,
		const std::wstring *qualified)
	{
		if (context.localScopes && !context.localScopes->empty()) {
			if (const auto *local = FindLocal(context, name, qualified))
				return *local;
		}
		if (!context.initializing) {
			if (const auto *ft = GetThreadFastTable()) {
				size_t idx = CachedGlobalSlot::kUnresolved;
				if (!context.iniNamespace.empty() && name.size() > 1 && name[0] == L'$' && name[1] != L'\\') {
					const auto it = qualified ? ft->indexByName.find(*qualified) :
						ft->indexByName.find(NamespacedVariableTls(name, context.iniNamespace));
					if (it != ft->indexByName.end())
						idx = it->second;
				}
				if (idx == CachedGlobalSlot::kUnresolved) {
					const auto it = ft->indexByName.find(name);
					if (it != ft->indexByName.end())
						idx = it->second;
				}
				if (idx < ft->count)
					return ft->values[idx].load(std::memory_order_relaxed);
			}
		}
		const auto read = [&](const GlobalVariables &globals, bool useFastTable) {
			const auto it = FindGlobal(globals, name, context.iniNamespace, qualified);
			if (it == globals.values.end())
				return 0.0;
			if (useFastTable && VariableStore::fastTable) {
				const auto fit = VariableStore::fastTable->indexByName.find(it->first);
				if (fit != VariableStore::fastTable->indexByName.end())
					return VariableStore::fastTable->values[fit->second].load(std::memory_order_relaxed);
			}
			return it->second;
		};
		if (context.initializing)
			return read(*context.initializing, false);
		std::lock_guard lock(VariableStore::globalsMutex);
		return read(VariableStore::current, true);
	}

	static double ReadCachedUserVariable(ExpressionContext context, const std::wstring &name,
		const std::wstring *qualified, const CachedGlobalSlot &cache)
	{
		if (context.localScopes && !context.localScopes->empty()) {
			if (const auto *local = FindLocal(context, name, qualified))
				return *local;
		}
		if (!context.initializing) {
			if (const auto *ft = GetThreadFastTable()) {
				const size_t idx = ResolveFastSlot(*ft, name, context.iniNamespace, qualified, cache);
				if (idx < ft->count)
					return ft->values[idx].load(std::memory_order_relaxed);
			}
		}
		return ReadPreparedUserVariable(context, name, qualified);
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
		unsigned fastIniOff = 0;
		if (TryParseCanonicalFastIniParamOffset(name, &fastIniOff)) {
			if (const auto *tbl = GetThreadFastIniParamsTable()) {
				const size_t wIdx = fastIniOff >> 6;
				const std::uint64_t bit = std::uint64_t{1} << (fastIniOff & 63u);
				return (tbl->locked[wIdx].load(std::memory_order_acquire) & bit) != 0;
			}
		}
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return test(VariableStore::current);
	}

	static bool IsDeclaredGlobal(ExpressionContext context, const std::wstring &name)
	{
		auto test = [&](const GlobalVariables &globals) {
			return FindGlobal(globals, name, context.iniNamespace) != globals.values.end();
		};
		if (context.initializing)
			return test(*context.initializing);
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		return test(VariableStore::current);
	}

	static auto FindGlobalMutable(GlobalVariables &globals, const std::wstring &name, std::wstring_view iniNamespace,
		const std::wstring *preparedQualified = nullptr)
		-> std::unordered_map<std::wstring, double>::iterator
	{
		if (!iniNamespace.empty() && name.size() > 1 && name[0] == L'$' && name[1] != L'\\') {
			const auto found = preparedQualified ? globals.values.find(*preparedQualified) :
				globals.values.find(NamespacedVariableTls(name, iniNamespace));
			if (found != globals.values.end())
				return found;
		}
		return globals.values.find(name);
	}

	static void SetScopedGlobal(ExpressionContext context, const std::wstring &name, double value,
		bool requireDeclared = false, const PoolBinding *expectedPools = nullptr)
	{
		unsigned fastIniOff = 0;
		if (!context.initializing && !requireDeclared && !expectedPools &&
			TryParseCanonicalFastIniParamOffset(name, &fastIniOff)) {
			if (SetIniParamFast(fastIniOff, static_cast<float>(value)))
				return;
		}
		auto write = [&](GlobalVariables &globals) {
			const auto found = FindGlobalMutable(globals, name, context.iniNamespace);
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
			if (found != globals.values.end()) {
				found->second = value;
				if (!context.initializing)
					SyncFastSlotLocked(found->first, value);
			} else {
				globals.values.emplace(name, value);
			}
			if (!context.initializing) {
				unsigned off = 0;
				if (TryParseCanonicalFastIniParamOffset(key, &off))
					SetIniParamFastUncheckedLocked(off, static_cast<float>(value));
			}
		};
		if (context.initializing) {
			write(*context.initializing);
			return;
		}
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		// Globals are replaced before the public pool table. A getter may already
		// have completed when a later operand, or another thread, reloads the INI.
		if (!expectedPools || *expectedPools == VariableStore::current.poolRegistry)
			write(VariableStore::current);
	}

	template <typename Range>
	static void SetScopedGlobalsBatch(const Range &entries)
	{
		if (entries.empty())
			return;
		auto *fastTbl = GetThreadFastIniParamsTable();
		bool needSlowPath = (fastTbl == nullptr);
		if (fastTbl) {
			for (const auto &entry : entries) {
				unsigned off = static_cast<unsigned>(-1);
				if constexpr (HasIniParamOffset<std::decay_t<decltype(entry)>>::value) {
					if (entry.iniParamOffset < kFastIniParamComponents)
						off = entry.iniParamOffset;
				}
				if (off >= kFastIniParamComponents) {
					if (!TryParseCanonicalFastIniParamOffset(entry.name, &off)) {
						needSlowPath = true;
						continue;
					}
				}
				const size_t wIdx = off >> 6;
				const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
				if (fastTbl->locked[wIdx].load(std::memory_order_relaxed) & bit)
					continue;
				if (fastTbl->persistent[wIdx].load(std::memory_order_relaxed) & bit) {
					needSlowPath = true;
					continue;
				}
				SetIniParamFastUncheckedInTable(*fastTbl, off, static_cast<float>(entry.value));
			}
		}
		if (!needSlowPath)
			return;
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		auto &globals = VariableStore::current;
		auto *lockedTbl = VariableStore::fastIniParams.get();
		for (const auto &entry : entries) {
			unsigned off = static_cast<unsigned>(-1);
			if constexpr (HasIniParamOffset<std::decay_t<decltype(entry)>>::value) {
				if (entry.iniParamOffset < kFastIniParamComponents)
					off = entry.iniParamOffset;
			}
			if (off >= kFastIniParamComponents)
				TryParseCanonicalFastIniParamOffset(entry.name, &off);
			if (fastTbl && lockedTbl == fastTbl && off < kFastIniParamComponents) {
				const size_t wIdx = off >> 6;
				const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
				if ((fastTbl->locked[wIdx].load(std::memory_order_relaxed) & bit) ||
					(fastTbl->persistent[wIdx].load(std::memory_order_relaxed) & bit) == 0)
					continue;
			}
			if (!globals.locked.empty() && globals.locked.count(entry.name))
				continue;
			const auto found = globals.values.find(entry.name);
			if ((found == globals.values.end() || found->second != entry.value) &&
				globals.persistentKeys.count(entry.name)) {
				MarkPersistChangedLocked();
			}
			if (found != globals.values.end()) {
				found->second = entry.value;
				SyncFastSlotLocked(found->first, entry.value);
			} else {
				globals.values.emplace(entry.name, entry.value);
				SyncFastSlotLocked(entry.name, entry.value);
			}
			if (off < kFastIniParamComponents)
				SetIniParamFastUncheckedLocked(off, static_cast<float>(entry.value));
		}
	}

	static void SetPreparedGlobal(ExpressionContext context, const std::wstring &name,
		const std::wstring *qualified, double value)
	{
		auto write = [&](GlobalVariables &globals) {
			const auto found = FindGlobalMutable(globals, name, context.iniNamespace, qualified);
			const auto &key = found == globals.values.end() ? name : found->first;
			if (!globals.locked.empty() && globals.locked.count(key))
				return;
			if ((found == globals.values.end() || found->second != value) && globals.persistentKeys.count(key)) {
				if (context.initializing)
					globals.initializationPersistDirty = true;
				else
					MarkPersistChangedLocked();
			}
			if (found != globals.values.end()) {
				found->second = value;
				if (!context.initializing)
					SyncFastSlotLocked(found->first, value);
			} else {
				globals.values.emplace(name, value);
			}
			if (!context.initializing) {
				unsigned off = 0;
				if (TryParseCanonicalFastIniParamOffset(key, &off))
					SetIniParamFastUncheckedLocked(off, static_cast<float>(value));
			}
		};
		if (context.initializing) {
			write(*context.initializing);
			return;
		}
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		write(VariableStore::current);
	}

	static void SetCachedGlobal(ExpressionContext context, const std::wstring &name,
		const std::wstring *qualified, const CachedGlobalSlot &cache, double value)
	{
		if (!context.initializing) {
			if (auto *ft = GetThreadFastTable()) {
				const size_t idx = ResolveFastSlot(*ft, name, context.iniNamespace, qualified, cache);
				if (idx < ft->count) {
					const auto fl = ft->flags[idx];
					if (fl & FastGlobalTable::kLocked)
						return;
					if (!(fl & FastGlobalTable::kPersistent)) {
						ft->values[idx].store(value, std::memory_order_relaxed);
						return;
					}
					if (ft->values[idx].load(std::memory_order_relaxed) == value)
						return;
				}
			}
		}
		SetPreparedGlobal(context, name, qualified, value);
	}

	static bool WritePoolVariable(const ExpressionContext &context, const std::wstring &poolName,
		float indexValue, float value, const PoolBinding *boundPools = nullptr)
	{
		PoolBinding registry;
		if (context.initializing) {
			registry = context.initializing->poolRegistry;
		} else if (boundPools && *boundPools) {
			registry = *boundPools;
		} else {
			std::lock_guard<std::mutex> lock(poolRegistryMutex);
			registry = runtimePoolRegistry;
		}
		if (!registry || poolName.size() <= 4)
			return false;
		auto found = registry->end();
		if (!context.iniNamespace.empty() && poolName[4] != L'\\') {
			const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
				L"\\" + poolName.substr(4);
			found = registry->find(scoped);
		}
		if (found == registry->end())
			found = registry->find(poolName);
		if (found == registry->end() || !found->second.writeVariable)
			return false;
		return found->second.writeVariable(indexValue, value);
	}

	static bool WriteAllPoolVariables(const ExpressionContext &context, const std::wstring &poolName,
		float value, const PoolBinding *boundPools = nullptr)
	{
		PoolBinding registry;
		if (context.initializing) {
			registry = context.initializing->poolRegistry;
		} else if (boundPools && *boundPools) {
			registry = *boundPools;
		} else {
			std::lock_guard<std::mutex> lock(poolRegistryMutex);
			registry = runtimePoolRegistry;
		}
		if (!registry || poolName.size() <= 4)
			return false;
		auto found = registry->end();
		if (!context.iniNamespace.empty() && poolName[4] != L'\\') {
			const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
				L"\\" + poolName.substr(4);
			found = registry->find(scoped);
		}
		if (found == registry->end())
			found = registry->find(poolName);
		if (found == registry->end() || !found->second.writeAllVariables)
			return false;
		return found->second.writeAllVariables(value);
	}

	static bool ClearPoolVariables(const ExpressionContext &context, const std::wstring &poolName,
		std::optional<float> indexValue, const PoolBinding *boundPools = nullptr)
	{
		PoolBinding registry;
		if (context.initializing) {
			registry = context.initializing->poolRegistry;
		} else if (boundPools && *boundPools) {
			registry = *boundPools;
		} else {
			std::lock_guard<std::mutex> lock(poolRegistryMutex);
			registry = runtimePoolRegistry;
		}
		if (!registry || poolName.size() <= 4)
			return false;
		auto found = registry->end();
		if (!context.iniNamespace.empty() && poolName[4] != L'\\') {
			const auto scoped = L"pool\\" + MigotoIniCommandListUtils::ToLower(std::wstring(context.iniNamespace)) +
				L"\\" + poolName.substr(4);
			found = registry->find(scoped);
		}
		if (found == registry->end())
			found = registry->find(poolName);
		if (found == registry->end() || !found->second.clearVariables)
			return false;
		return found->second.clearVariables(indexValue);
	}

	static void SyncPersistentPoolVariable(const std::wstring &fullKey, double value, GlobalVariables *initializing = nullptr)
	{
		if (initializing) {
			if (initializing->persistentKeys.count(fullKey)) {
				const auto it = initializing->values.find(fullKey);
				if (it == initializing->values.end() || it->second != value)
					initializing->initializationPersistDirty = true;
				initializing->values[fullKey] = value;
			}
			return;
		}
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		auto &globals = VariableStore::current;
		if (!globals.persistentKeys.count(fullKey))
			return;
		const auto it = globals.values.find(fullKey);
		if (it == globals.values.end() || it->second != value)
			MarkPersistChangedLocked();
		globals.values[fullKey] = value;
		SyncFastSlotLocked(fullKey, value);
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
			if (const auto &ft = VariableStore::fastTable) {
				for (const auto &[k, idx] : ft->indexByName)
					(*out)[k] = ft->values[idx].load(std::memory_order_relaxed);
			}
			if (const auto &fastIni = VariableStore::fastIniParams)
				fastIni->MergeIntoMap(*out);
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
			const auto resetBackend = persistResetBackend.load(std::memory_order_acquire);
			result.fileError = resetBackend
				? resetBackend(live.savePath)
				: migoto::RemoveSavedSettingsFile(live.savePath);
			if (result.fileError != ERROR_SUCCESS) {
				result.status = SettingsPublishStatus::WipeFailed;
				return result;
			}
		} else if (policy != UnknownSettingsPolicy::Observe) {
			auto &snapshot = globals.confirmedUnknowns;
			result.unknown = snapshot.size();
			const auto action = migoto::CompareUnknownSettings(policy == UnknownSettingsPolicy::ClearUnchanged,
				snapshot, globals.saveOwner == live.saveOwner ? &live.confirmedUnknowns : nullptr);
			std::unordered_set<std::wstring> removedUnknowns;
			if (action == migoto::UnknownSettingsAction::Remove) {
				for (const auto &[name, bits] : snapshot) {
					removedUnknowns.insert(name);
					globals.savedUnknowns.erase(name);
				}
				result.removed = snapshot.size();
				snapshot.clear();
			}
			result.cleanupArmed = policy == UnknownSettingsPolicy::ClearUnchanged && !snapshot.empty();
			if (action != migoto::UnknownSettingsAction::Keep &&
				!WriteSettingsFile(globals, globals.savePath, true, removedUnknowns.empty() ? nullptr : &removedUnknowns)) {
				result.status = SettingsPublishStatus::SaveFailed;
				result.removed = 0;
				return result;
			}
		}
		std::swap(live, globals);
		auto nextFastIni = std::make_shared<FastIniParamsTable>();
		nextFastIni->PopulateFromGlobals(live);
		VariableStore::fastIniParams = std::move(nextFastIni);
		VariableStore::fastIniParamsRevision.fetch_add(1, std::memory_order_release);
		VariableStore::poolGenerationAtomic.store(live.poolGeneration, std::memory_order_release);
		++VariableStore::settingsRevision;
		auto nextFast = std::make_shared<FastGlobalTable>();
		nextFast->revision = VariableStore::fastRevision.load(std::memory_order_relaxed) + 1;
		nextFast->count = live.values.size();
		if (nextFast->count > 0) {
			nextFast->values = std::make_unique<std::atomic<double>[]>(nextFast->count);
			nextFast->flags.resize(nextFast->count, 0);
			nextFast->indexByName.reserve(nextFast->count);
			size_t idx = 0;
			for (const auto &[k, v] : live.values) {
				nextFast->values[idx].store(v, std::memory_order_relaxed);
				std::uint8_t fl = 0;
				if (!live.locked.empty() && live.locked.count(k))
					fl |= FastGlobalTable::kLocked;
				if (!live.persistentKeys.empty() && live.persistentKeys.count(k))
					fl |= FastGlobalTable::kPersistent;
				nextFast->flags[idx] = fl;
				nextFast->indexByName.emplace(k, idx);
				++idx;
			}
		}
		VariableStore::fastTable = std::move(nextFast);
		VariableStore::fastRevision.store(VariableStore::fastTable->revision, std::memory_order_release);
		int frameVarMask = live.referencedFrameVariableMask;
		if (live.referencedFrameVariable && frameVarMask == 0)
			frameVarMask = kFrameVarAll;
		VariableStore::frameVariableReferenced.store(frameVarMask, std::memory_order_release);
		runtimeShortcuts.store(live.shortcuts, std::memory_order_release);
		hasLockedGlobals.store(!live.locked.empty(), std::memory_order_release);
		VariableStore::persistDirty.store(live.initializationPersistDirty, std::memory_order_release);
		return result;
	}

	inline static std::atomic<bool> hasLockedGlobals{false};
	inline static std::mutex poolRegistryMutex;
	inline static std::shared_ptr<const PoolRegistry> runtimePoolRegistry;
	inline static std::shared_ptr<const FilterRegistry> runtimeFilterRegistry;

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
	using PersistSaveBackend = bool (*)(
		const std::wstring &path,
		const std::vector<std::pair<std::wstring, float>> &values,
		const std::unordered_set<std::wstring> *excluded,
		bool pruneUnlistedConstants,
		DWORD *outError);
	using PersistResetBackend = DWORD (*)(const std::wstring &path);
	inline static std::atomic<PersistFailureSink> persistFailureSink{nullptr};
	inline static std::atomic<PersistSaveBackend> persistSaveBackend{nullptr};
	inline static std::atomic<PersistResetBackend> persistResetBackend{nullptr};

	static void SetPersistFailureSink(PersistFailureSink sink)
	{
		persistFailureSink = sink;
	}

	static void SetPersistBackends(PersistSaveBackend saveBackend, PersistResetBackend resetBackend)
	{
		persistSaveBackend.store(saveBackend, std::memory_order_release);
		persistResetBackend.store(resetBackend, std::memory_order_release);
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

	static bool WriteSettingsFile(
		const GlobalVariables &globals,
		const std::wstring &path,
		bool includeUnknowns,
		const std::unordered_set<std::wstring> *excluded = nullptr)
	{
		if (const auto saveBackend = persistSaveBackend.load(std::memory_order_acquire)) {
			std::vector<std::pair<std::wstring, float>> values;
			values.reserve(globals.persistentNames.size() + (includeUnknowns ? globals.savedUnknowns.size() : 0));
			for (const auto &name : globals.persistentNames)
				values.emplace_back(name, static_cast<float>(globals.values.at(name)));
			if (includeUnknowns) {
				for (const auto &[name, value] : globals.savedUnknowns)
					values.emplace_back(name, static_cast<float>(value));
			}
			std::unordered_set<std::wstring> combinedExcluded;
			if (excluded)
				combinedExcluded = *excluded;
			for (const auto &lockedName : globals.locked)
				combinedExcluded.insert(lockedName);
			const bool ownsPath = !globals.saveOwner.empty() &&
				globals.saveOwner == migoto::NormalizePersistentConfigPath(path);
			const bool pruneUnlistedConstants = ownsPath && (includeUnknowns || globals.savedUnknowns.empty());
			DWORD error = ERROR_SUCCESS;
			if (!saveBackend(path, values, combinedExcluded.empty() ? nullptr : &combinedExcluded,
				pruneUnlistedConstants, &error)) {
				ReportPersistFailure("ssmt_save", path, static_cast<int>(error));
				return false;
			}
			return true;
		}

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

	static void SetGlobalsBatchIfChanged(const std::pair<const std::wstring *, double> *entries, size_t count)
	{
		if (!entries || !count)
			return;
		std::lock_guard<std::mutex> lock(VariableStore::globalsMutex);
		auto &values = VariableStore::current.values;
		for (size_t i = 0; i < count; ++i) {
			const auto &key = *entries[i].first;
			const double value = entries[i].second;
			auto found = values.find(key);
			if (found != values.end() && found->second == value)
				continue;
			WriteGlobalLocked(key, value);
		}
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
		SyncFastSlotLocked(name, value);
		if (unsigned off = 0; TryParseCanonicalFastIniParamOffset(name, &off))
			SetIniParamFastUncheckedLocked(off, static_cast<float>(value));
		if (changed && globals.persistentKeys.count(name))
			MarkPersistChangedLocked();
	}
};
