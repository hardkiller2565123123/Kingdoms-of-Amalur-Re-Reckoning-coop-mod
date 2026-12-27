#pragma once
#include <cstdint>
namespace WorldActorSync
{
    // Frame-thread, bounded host capture and matched client transform replication.
    void Pump();
    uintptr_t PrepareRenderMatrix(uintptr_t rendering);
    // Experience for one enemy another player finished off; zero when none waits.
    std::uint32_t TakeSharedExperience();
}
