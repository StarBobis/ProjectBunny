#include "FrameTiming.h"
#include "FrameClock.h"
#include "IniSpatialPool.h"
#include "globals.h"

uint64_t GetSystemTicks() noexcept
{
    return migoto::GetSystemTicks();
}

void UpdateFrameTiming(uint64_t system_tick_count) noexcept
{
    G->gFrameTime = migoto::SecondsBetween(G->gSystemTickCount, system_tick_count);
    G->gTime = migoto::SecondsBetween(G->ticks_at_launch, system_tick_count);
    G->gSystemTickCount = system_tick_count;
    G->gFPSCounter.Update(system_tick_count);
}

uint32_t GetSpatialReuseRadius(uint32_t radius, float frame_time) noexcept
{
    return migoto::GetSpatialReuseRadius(radius, frame_time);
}
