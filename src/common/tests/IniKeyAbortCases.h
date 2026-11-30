#pragma once

#include <array>
#include <cstddef>

namespace migoto::tests {

// Fixtures prepend [Constants]. Each root also has an independent listener.
inline constexpr char keyAbortIni[] =
    "global $abort_mode=0\nglobal $enter_pre=0\nglobal $enter_post=0\n"
    "global $tail_pre=0\nglobal $tail_post=0\nglobal $root_pre=0\nglobal $root_post=0\nglobal $observed=0\n"
    "[KeyAbortInherited]\nkey=F16\nkey=XB2_A\nrun=CommandListInherited\n"
    "[KeyAbortExplicit]\nkey=F17\nkey=XB2_B\nrun=CommandListExplicit\n"
    "[KeyZObserver]\nkey=F16\nkey=F17\nkey=XB2_A\nkey=XB2_B\nrun=CommandListObserve\n"
    "[CommandListInherited]\nrun=CommandListChild\n$root_pre=$root_pre+1\npost $root_post=$root_post+1\n"
    "[CommandListExplicit]\npre run=CommandListChild\npost run=CommandListChild\n"
    "$root_pre=$root_pre+1\npost $root_post=$root_post+1\n"
    "[CommandListChild]\n$enter_pre=$enter_pre+1\npost $enter_post=$enter_post+1\n"
    "if $abort_mode==1\nhandling=ABORT\nendif\n"
    "if $abort_mode==2\npre handling=abort\nendif\n"
    "if $abort_mode==3\npost handling=abort\nendif\n"
    "handling=aborted\n$tail_pre=$tail_pre+1\npost $tail_post=$tail_post+1\n"
    "[CommandListObserve]\n$observed=$observed+1\npost $observed=$observed+10\n";

inline constexpr std::array<const wchar_t *, 7> keyAbortCounters = {
    L"$enter_pre", L"$enter_post", L"$tail_pre", L"$tail_post", L"$root_pre", L"$root_post", L"$observed"
};

struct KeyAbortFrame {
    bool explicitRun;
    unsigned mode;
    std::array<int, 7> counts;
};

inline constexpr KeyAbortFrame keyAbortFrames[] = {
    {false, 0, {1,1,1,1,1,1,11}}, {false, 1, {1,1,0,0,0,0,11}},
    {false, 2, {1,1,0,1,0,1,11}}, {false, 3, {1,1,1,0,1,0,11}},
    {true,  0, {2,2,2,2,1,1,11}}, {true,  1, {2,0,0,0,0,0,11}},
    {true,  2, {2,0,0,0,0,0,11}}, {true,  3, {2,2,2,0,0,0,11}},
    {false, 0, {1,1,1,1,1,1,11}},
};

template<class Set, class Press, class Read, class Check>
void CheckKeyAborts(Set set, Press press, Read read, Check check)
{
    for (const auto &frame : keyAbortFrames) {
        for (const auto *name : keyAbortCounters)
            set(name, 0);
        set(L"$abort_mode", frame.mode);
        press(frame.explicitRun);
        for (std::size_t i = 0; i < keyAbortCounters.size(); ++i)
            check(read(keyAbortCounters[i]) == frame.counts[i], "Key abort follows the nested phase and leaves independent callbacks active");
    }
}

} // namespace migoto::tests
