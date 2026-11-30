#pragma once

namespace migoto {

// A plain run inherits the caller's phase. An explicitly qualified run visits
// both child lists and then restores the caller's phase.
template<class Run>
inline void RunExplicitCommandListPhases(bool both, bool &post, Run run)
{
    if (!both) {
        run();
        return;
    }
    const bool callerPost = post;
    post = false;
    run();
    post = true;
    run();
    post = callerPost;
}

} // namespace migoto
