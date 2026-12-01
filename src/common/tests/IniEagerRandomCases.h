#pragma once

#include "ExpressionFunctions.h"
#include "IniExpressionNumbers.h"
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace migoto::tests {

// Replace each @ with a draw, and compare against the same expression with
// its draws replaced by round-trippable float literals in DX11 visitation order.
template<class Evaluate, class Check>
void CheckEagerRandomOrder(Evaluate evaluate, Check check)
{
    const auto seed = [] { SeedExpressionRandom(73u - 0x9e3779b9u * GetExpressionRandomSampleCount(), 41); };
    for (const std::wstring pattern : {
        L"@ - @", L"@ - @ - @", L"@ + @ * @", L"@ / (@ + @)", L"(@ + 1) ** @ ** @",
        L"@ < @", L"(@ < @) === (@ < @)", L"floor(@ * 64) ^ floor(@ * 32)",
        L"floor(@ * 32) << floor(@ * 3)", L"floor(@ * 32) & floor(@ * 64) | floor(@ * 8)",
        L"(@ > @ && @ < @) + @", L"abs(-@) / (1 + @)", L"(@ + random(0)) - @",
        L"(@ * 13) // (1 + @)", L"(@ * 13) % (1 + @)", L"random(0) / (@ - @)",
        L"random(nan) + @ - @"
    }) {
        seed();
        std::vector<std::wstring> literals;
        for (wchar_t token : pattern) {
            if (token == L'@') {
                wchar_t literal[32];
                std::swprintf(literal, 32, L"%.9g", static_cast<double>(RandomExpressionValue(1)));
                literals.emplace_back(literal);
            }
        }
        std::wstring expression, reference;
        auto next = literals.rbegin();
        for (wchar_t token : pattern) {
            if (token == L'@') {
                expression += L"random(1)";
                reference += *next++;
            } else {
                expression += token;
                reference += token;
            }
        }
        const float expected = static_cast<float>(evaluate(reference));
        seed();
        const auto before = GetExpressionRandomSampleCount();
        const float actual = static_cast<float>(evaluate(expression));
        char message[256];
        std::snprintf(message, sizeof(message), "binary operand order: %ls", expression.c_str());
        check(migoto::EqualFloatBits(actual, expected) && GetExpressionRandomSampleCount() == before + literals.size(),
            message);
    }

    seed();
    const float right = RandomExpressionValue(1);
    const float bound = RandomExpressionValue(2);
    const float left = RandomExpressionValue(bound);
    seed();
    const auto before = GetExpressionRandomSampleCount();
    check(evaluate(L"random(random(2)) - random(1)") == left - right &&
        GetExpressionRandomSampleCount() == before + 3, "nested random uses its evaluated bound");
}

} // namespace migoto::tests
