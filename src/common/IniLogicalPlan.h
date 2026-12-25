#pragma once

#include "IniLogicalExpression.h"
#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace migoto::logical {

struct Chain {
	size_t key;
	std::vector<size_t> rightOperands;
	size_t safePrefix = 0;
	size_t end = 0;

	static size_t Key(size_t position, bool isAnd) { return position * 2 + isAnd; }
};

struct PrimarySpan {
	size_t start, end;
};

struct EagerGroup {
	size_t start;
	std::vector<PrimarySpan> operands;
};

struct PoolOperand {
	std::wstring name;
	bool requiresDynamicIndex;
};

struct Plan {
	std::vector<Chain> chains;
	std::vector<EagerGroup> eagerGroups;
	std::vector<std::wstring> variables, namedResources, namedFilters;
	std::vector<PoolOperand> namedPools;
	bool hasIndexedPool = false;
	bool hasPoolOperand = false;
	bool namedPropertiesAreMatchFormats = true;
	bool valid = false;

	const EagerGroup *FindEager(size_t start) const
	{
		const auto it = std::lower_bound(eagerGroups.begin(), eagerGroups.end(), start,
			[](const EagerGroup &group, size_t pos) { return group.start < pos; });
		return it != eagerGroups.end() && it->start == start ? &*it : nullptr;
	}

	const Chain *Find(size_t start, bool isAnd) const
	{
		const auto key = Chain::Key(start, isAnd);
		const auto it = std::lower_bound(chains.begin(), chains.end(), key,
			[](const Chain &chain, size_t offset) { return chain.key < offset; });
		return it != chains.end() && it->key == key ? &*it : nullptr;
	}
};

// Fed by the normal expression grammar during syntax validation. Parentheses
// preserve the shape of an operand, while a unary sign creates another node.
class PlanBuilder {
public:
	Plan &plan;
	bool collectEager;
	std::vector<PrimarySpan> *operands = nullptr;
	size_t nodes = 0;
	size_t unsafeNodes = 0;
	bool lastDrawType = false;
	bool lastFiniteNonzeroLiteral = false;

	PlanBuilder(Plan &plan, bool collectEager) : plan(plan), collectEager(collectEager) {}

	void Operator(std::wstring_view op)
	{
		if (op == L"(" || op == L")")
			return;
		++nodes;
		if (op != L"%" && !IsBooleanOperator(op))
			++unsafeNodes;
	}

	void Literal(float value)
	{
		++nodes;
		lastDrawType = false;
		lastFiniteNonzeroLiteral = SafeDrawTypeDivisor(value);
	}

	void Identifier(std::wstring_view name, bool fixedResource = false)
	{
		++nodes;
		if (collectEager && name.front() == L'$')
			plan.variables.emplace_back(name);
		lastDrawType = name == L"draw_type";
		lastFiniteNonzeroLiteral = false;
		const bool isBareShader = name.size() == 2 && name[1] == L's' &&
			(name[0] == L'v' || name[0] == L'h' || name[0] == L'd' ||
			 name[0] == L'g' || name[0] == L'p' || name[0] == L'c');
		bool isIniParam = false;
		if (!name.empty() && (name[0] == L'x' || name[0] == L'y' || name[0] == L'z' || name[0] == L'w')) {
			isIniParam = name.size() == 1;
			if (!isIniParam) {
				isIniParam = true;
				for (size_t i = 1; i < name.size(); ++i) {
					if (name[i] < L'0' || name[i] > L'9') {
						isIniParam = false;
						break;
					}
				}
			}
		}
		if (fixedResource || name.front() == L'$' || isIniParam || isBareShader ||
			lastDrawType || name == L"nan" || name == L"inf" || name == L"infinity" ||
			name == L"vertex_count" || name == L"index_count" || name == L"instance_count" ||
			name == L"first_vertex" || name == L"first_index" || name == L"first_instance" ||
			name == L"thread_group_count_x" || name == L"thread_group_count_y" || name == L"thread_group_count_z")
			return;
		++unsafeNodes;
	}
};

} // namespace migoto::logical
