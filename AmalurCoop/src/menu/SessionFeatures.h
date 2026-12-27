#pragma once
#include <cstdint>
#include <string>

// Player-facing session features: PvP, travelling to a friend, respawning in
// place, on-screen notices and the data behind Pause > Multiplayer.
namespace SessionFeatures
{
    bool Initialize();
    void Shutdown();
    void Pump(); // render/game thread, after RemotePlayerManager
    // The game's record of who dealt the last blow to this character; 0 if none.
    void OnLocalStrike(std::uint32_t attacker, bool lethal);
    bool IsProtected();

    std::string MenuState();
    bool SetOption(const std::string& name, bool value);
    std::string TakeNotice();
    void ReportPlace(const char* text);
    // Wait: this area is still loading in the background, ask again soon.
    enum class Travel { Unavailable, Wait, Near, Go };
    Travel BeginTravel(std::uint32_t playerId, std::uint32_t& place);
    bool ShouldRespawn();
    void Respawned();
    std::string ClipboardAddress();
    // Address friends can use: a VPN adapter (Radmin, Hamachi) before the home network.
    std::string OwnAddress();
}
