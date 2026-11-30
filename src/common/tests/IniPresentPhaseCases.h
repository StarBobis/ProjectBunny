#pragma once

#include <array>
#include <string>

namespace migoto::tests {

inline std::string PresentPhaseIni(bool explicitRun)
{
    return std::string("global $mode=0\nglobal $a=0\nglobal $b=0\nglobal $c=0\nglobal $d=0\n"
        "global $before=0\nglobal $after=0\n[Present]\n$before=frame_number\npost $after=frame_number\n") +
        (explicitRun ? "pre run=CommandListOuter\npost run=CommandListOuter\n" : "run=CommandListOuter\n") +
        "$c=$c+1\npost $d=$d+1\n[CommandListOuter]\nrun=CommandListInner\n"
        "[CommandListInner]\nlocal $step=2\n$a=$a+$step\npost $b=$b+$step\n"
        "if $mode==1\npre handling=abort\nendif\nif $mode==2\npost handling=abort\nendif\n";
}

struct PresentPhaseCase {
    bool explicitRun;
    unsigned mode;
    std::array<int, 4> values;
};
inline constexpr PresentPhaseCase presentPhaseCases[] = {
    {false, 0, {2,2,1,1}}, {false, 1, {2,2,0,1}}, {false, 2, {2,2,1,0}},
    {true, 0, {4,4,1,1}}, {true, 1, {4,0,0,0}}, {true, 2, {4,4,0,0}}
};
inline constexpr std::array<const wchar_t *, 4> presentPhaseNames = {L"$a", L"$b", L"$c", L"$d"};

} // namespace migoto::tests
