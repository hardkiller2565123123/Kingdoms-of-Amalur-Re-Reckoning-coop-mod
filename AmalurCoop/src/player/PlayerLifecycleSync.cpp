#include "player/PlayerLifecycleSync.h"
#include "visual/CharacterVisualRuntime.h"
#include "engine/EngineRuntime.h"
#include "core/Logger.h"
#include "visual/MotionReplication.h"
#include "network/NetworkManager.h"
#include "player/RemotePlayerManager.h"
#include <Windows.h>
#include <atomic>
#include <map>
#include <mutex>

namespace
{
    struct State
    {
        std::uint32_t Applied = 0;
        std::uint32_t Attempted = 0;
        std::uint32_t Handle = 0;
        unsigned Retries = 0;
        ULONGLONG LastAttempt = 0;
        ULONGLONG Seen = 0;
        bool Hidden = false;
    };
    // A new body is bare and untextured until its gear has loaded. Keep it out
    // of sight until then, but never for longer than this.
    constexpr ULONGLONG kDressingMs = 12000;
    std::atomic<bool> g_ready{ false };
    std::mutex g_mutex;
    std::map<std::uint32_t, State> g_states;
    std::string g_status = "Peer visual synchronization stopped";
}
namespace PlayerLifecycleSync
{
    bool Initialize()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_states.clear(); g_ready = true;
        g_status = "Waiting for peer rendering archives";
        return true;
    }
    void Shutdown()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ready = false; g_states.clear(); g_status = "Peer visual synchronization stopped";
    }
    void PumpGameThread()
    {
        if (!g_ready) return;
        for (const auto id : RemotePlayerManager::GetActiveProxyPlayerIds())
        {
            const auto diagnostics = RemotePlayerManager::GetProxyDiagnostics(id);
            if (!diagnostics.Connected || !diagnostics.RuntimeObject || diagnostics.Manual) continue;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto& state = g_states[id];
                const auto now = GetTickCount64();
                if (state.Handle != diagnostics.ObjectHandle)
                {
                    state = {}; state.Handle = diagnostics.ObjectHandle; state.Seen = now;
                }
                const bool hide = !state.Applied && now - state.Seen < kDressingMs;
                if (hide != state.Hidden && EngineRuntime::SetActorHidden(diagnostics.RuntimeObject, hide)) state.Hidden = hide;
            }
            std::uint32_t revision = 0;
            std::vector<std::uint8_t> bytes;
            std::uint32_t appliedRevision = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto& state = g_states[id];
                if (state.Handle == diagnostics.ObjectHandle) appliedRevision = state.Applied;
            }
            if (!NetworkManager::GetVisualState(id, revision, bytes, appliedRevision)) continue;
            const auto now = GetTickCount64();
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto& state = g_states[id];
                if (state.Handle != diagnostics.ObjectHandle)
                {
                    state = {}; state.Handle = diagnostics.ObjectHandle;
                }
                if (state.Applied == revision) continue;
                if (state.Attempted != revision)
                {
                    state.Attempted = revision; state.Retries = 0;
                }
                // Gear a peer just put on can need many seconds to load here, so
                // keep trying (more slowly) until this revision is applied.
                if (now - state.LastAttempt < (state.Retries < 5 ? 1000u : 3000u)) continue;
                state.LastAttempt = now; ++state.Retries;
            }
            Logger::WriteFormat(Logger::Level::Debug,
                "Peer visuals apply begin player=%u revision=%u bytes=%u", id, revision,
                static_cast<unsigned>(bytes.size()));
            bool rebuilt = false;
            const bool applied = CharacterVisualRuntime::Apply(diagnostics.ObjectHandle,
                diagnostics.RuntimeObject, bytes, rebuilt);
            if (rebuilt)
            {
                RemotePlayerManager::RefreshProxyRuntimeState(id);
                MotionReplication::InvalidateRemoteController(id);
            }
            RemotePlayerManager::SetVisualSyncResult(id, revision, applied);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (applied)
                {
                    auto& state = g_states[id]; state.Applied = revision;
                    if (state.Hidden && EngineRuntime::SetActorHidden(diagnostics.RuntimeObject, false)) state.Hidden = false;
                }
                g_status = "Peer " + std::to_string(id) + (applied ? " rendering archive applied" :
                    " rendering archive pending (asset resolution or native apply failed)");
            }
            Logger::WriteFormat(applied ? Logger::Level::Success : Logger::Level::Warning,
                "Peer visuals player=%u revision=%u bytes=%u applied=%s %s", id, revision,
                static_cast<unsigned>(bytes.size()), applied ? (rebuilt ? "yes" : "moved") : "no", CharacterVisualRuntime::WaitingFor());
            break;
        }
    }
    void NotifyProxySpawn(std::uint32_t id)
    {
        std::lock_guard<std::mutex> lock(g_mutex); g_states.erase(id);
    }
    void NotifyProxyRemoved(std::uint32_t id)
    {
        std::lock_guard<std::mutex> lock(g_mutex); g_states.erase(id);
    }
    bool IsReady() { return g_ready; }
    std::string GetStatusText()
    {
        std::lock_guard<std::mutex> lock(g_mutex); return g_status;
    }
}
