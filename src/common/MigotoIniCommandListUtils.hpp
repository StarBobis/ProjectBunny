#pragma once

#include "IniParameterName.h"

#include "IniVariableNames.h"
#include <stdint.h>
#include <cwctype>
#include <string>
#include <string_view>

class MigotoIniCommandListUtils
{
public:
	static wchar_t ToLowerChar(wchar_t ch)
	{
		return (ch >= L'A' && ch <= L'Z')
			? static_cast<wchar_t>(ch + (L'a' - L'A'))
			: ((ch < 128) ? ch : static_cast<wchar_t>(std::towlower(ch)));
	}

	static std::wstring_view TrimView(std::wstring_view value)
	{
		const wchar_t *spaces = L" \t\r\n";
		size_t first = value.find_first_not_of(spaces);
		if (first == std::wstring_view::npos)
			return {};
		size_t last = value.find_last_not_of(spaces);
		return value.substr(first, last - first + 1);
	}

	static std::wstring Trim(const std::wstring &value)
	{
		const wchar_t *spaces = L" \t\r\n";
		size_t first = value.find_first_not_of(spaces);
		if (first == std::wstring::npos)
			return L"";
		size_t last = value.find_last_not_of(spaces);
		return value.substr(first, last - first + 1);
	}

	static std::wstring ToLower(std::wstring value)
	{
		for (wchar_t &ch : value)
			ch = ToLowerChar(ch);
		return value;
	}

	static bool StartsWithI(std::wstring_view value, const wchar_t *prefix)
	{
		if (!prefix)
			return true;
		std::wstring_view pref(prefix);
		if (value.size() < pref.size())
			return false;
		for (size_t i = 0; i < pref.size(); ++i) {
			if (ToLowerChar(value[i]) != ToLowerChar(pref[i]))
				return false;
		}
		return true;
	}

	static bool StartsWithTokenI(std::wstring_view value, const wchar_t *prefix)
	{
		return StartsWithI(TrimView(value), prefix);
	}

	static bool EqualsI(std::wstring_view value, const wchar_t *text)
	{
		std::wstring_view rhs = text ? std::wstring_view(text) : std::wstring_view{};
		if (value.size() != rhs.size())
			return false;
		for (size_t i = 0; i < value.size(); ++i) {
			if (ToLowerChar(value[i]) != ToLowerChar(rhs[i]))
				return false;
		}
		return true;
	}

	static bool IsExplicitCommandListSection(const std::wstring &section)
	{
		return StartsWithI(section, L"CommandList") ||
			StartsWithI(section, L"BuiltInCommandList") ||
			StartsWithI(section, L"CustomShader") ||
			StartsWithI(section, L"BuiltInCustomShader") ||
			EqualsI(section, L"Present") ||
			EqualsI(section, L"Constants");
	}

	static bool ParseUnsignedSuffix(const std::wstring &text, size_t start, uint32_t *value)
	{
		if (!value || start >= text.size())
			return false;

		uint32_t parsed = 0;
		for (size_t i = start; i < text.size(); ++i) {
			if (text[i] < L'0' || text[i] > L'9')
				return false;
			const auto digit = static_cast<uint32_t>(text[i] - L'0');
			if (parsed > (UINT32_MAX - digit) / 10)
				return false;
			parsed = parsed * 10 + digit;
		}

		*value = parsed;
		return true;
	}

	static bool ParseVertexBufferTarget(const std::wstring &text, uint32_t *slot)
	{
		std::wstring lower = ToLower(Trim(text));
		if (lower.size() < 3 || lower[0] != L'v' || lower[1] != L'b')
			return false;
		return ParseUnsignedSuffix(lower, 2, slot);
	}

	static bool ParseShaderStagePrefix(const std::wstring &text, size_t *prefixLength, wchar_t *stagePrefix)
	{
		if (!prefixLength || !stagePrefix)
			return false;

		std::wstring lower = ToLower(Trim(text));
		if (lower.size() < 3 || lower[2] != L'-')
			return false;

		if (lower[1] == L's' &&
			(lower[0] == L'v' || lower[0] == L'h' || lower[0] == L'd' ||
			 lower[0] == L'g' || lower[0] == L'p' || lower[0] == L'c')) {
			*prefixLength = 3;
			*stagePrefix = lower[0];
			return true;
		}
		return false;
	}

	static bool IsControlFlowRawLine(const std::wstring &rawLine)
	{
		const std::wstring_view trimmed = TrimView(rawLine);
		return EqualsI(trimmed, L"else") || EqualsI(trimmed, L"endif") ||
			StartsWithI(trimmed, L"if ") ||
			StartsWithI(trimmed, L"elif ") ||
			StartsWithI(trimmed, L"else if ");
	}

	static bool IsVariableAssignmentKey(const std::wstring &value)
	{
		const std::wstring_view trimmed = TrimView(value);
		return !trimmed.empty() && trimmed[0] == L'$';
	}

	static bool IsVariableDeclarationKey(const std::wstring &value)
	{
		return migoto::VariableDeclaration::Parse(value).IsDx12Declaration();
	}

	// A deferred "post" assignment defers any supported assignment target to
	// the post stage of the enclosing command-list invocation (DX11 routes
	// every "post <line>" into the section's post command list). The DX12 VM
	// supports two deferred targets: $variables and the custom shader
	// constants (x87/y87/...) written through AssignSymbol-style keys, e.g.
	// "post x87 = $bak_x87".
	static bool IsPostVariableAssignmentKey(const std::wstring &value)
	{
		std::wstring lower = ToLower(Trim(value));
		if (lower.rfind(L"post ", 0) != 0)
			return false;
		std::wstring target = Trim(lower.substr(5));
		if (target.empty())
			return false;
		return target[0] == L'$' || IsShaderConstantKey(target);
	}

	static bool IsLocalVariableAssignmentKey(const std::wstring &value)
	{
		return StartsWithTokenI(value, L"local $");
	}

	static bool IsResourceAssignmentKey(const std::wstring &value)
	{
		return StartsWithI(TrimView(value), L"Resource");
	}

	static bool IsShaderConstantKey(const std::wstring &value)
	{
		migoto::IniParameterName parameter;
		return migoto::ParseIniParameterName(Trim(value).c_str(), parameter);
	}

	static bool IsRenderStateKey(const std::wstring &value)
	{
		const std::wstring_view trimmed = TrimView(value);
		return EqualsI(trimmed, L"blend") || EqualsI(trimmed, L"cull") || EqualsI(trimmed, L"topology") ||
			EqualsI(trimmed, L"depth") || EqualsI(trimmed, L"stencil") ||
			(trimmed.size() >= 2 && ToLowerChar(trimmed[0]) == L'o' && trimmed[1] >= L'0' && trimmed[1] <= L'9');
	}
};
