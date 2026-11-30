#pragma once

#include <array>
#include <string>

namespace migoto::tests {

inline std::string ConstantsAbortIni(unsigned mode, bool explicitRun)
{
    return "global $mode=" + std::to_string(mode) + "\n"
        "global $pre=0\nglobal $post=0\nglobal $root_pre=0\nglobal $root_post=0\n"
        "global $changed=0\nglobal $wrong=0\nglobal persist $saved=4\nglobal persist $stamp=0\n$stamp=5\n$stamp=0\n"
        "pre global $late=93\npost global $late=94\nlocal $outer=3\nif $changed==0\n$changed=1\npost $wrong=1\nendif\n"
        "if $mode==4\npre handling=abort\nendif\nif $mode==5\npost handling=abort\nendif\n"
        "if $mode==6\nhandling=abort\nendif\n" +
        (explicitRun ? "pre run=CommandListInitChild\npost run=CommandListInitChild\n" :
                       "run=CommandListInitChild\n") +
        "$root_pre=$outer\npost $root_post=$outer+1\npost $stamp=1\npost $stamp=0\nglobal $late=17\n"
        "[CommandListInitChild]\nlocal $outer=2\n$pre=$pre+$outer\npost $post=$post+$outer\n"
        "if $mode==1\nhandling=abort\nendif\nif $mode==2\npre handling=abort\nendif\n"
        "if $mode==3\npost handling=abort\nendif\n";
}

inline constexpr char constantsAbortSettings[] = "[Constants]\n$saved=42\n$orphan=87\n";
inline constexpr std::array<const wchar_t *, 8> constantsAbortNames = {
    L"$pre", L"$post", L"$root_pre", L"$root_post", L"$changed", L"$wrong", L"$late", L"$saved"
};
struct ConstantsAbortCase {
    unsigned mode;
    bool explicitRun;
    std::array<int, 8> expected;
};
inline constexpr ConstantsAbortCase constantsAbortCases[] = {
    // mode / explicit run / pre, post, root pre, root post, changed, wrong, late, saved
    {0, false, {2, 2, 3, 4, 1, 0, 17, 42}},
    {1, false, {2, 2, 0, 0, 1, 0, 17,  4}},
    {2, false, {2, 2, 0, 4, 1, 0, 17,  4}},
    {3, false, {2, 2, 3, 0, 1, 0, 17, 42}},
    {4, false, {0, 0, 0, 4, 1, 0, 17,  4}},
    {5, false, {2, 0, 3, 0, 1, 0, 17, 42}},
    {6, false, {0, 0, 0, 0, 1, 0, 17,  4}},
    {0, true,  {4, 4, 3, 4, 1, 0, 17, 42}},
    {2, true,  {4, 0, 0, 0, 1, 0, 17,  4}},
    {3, true,  {4, 4, 0, 0, 1, 0, 17,  4}},
};

} // namespace migoto::tests
