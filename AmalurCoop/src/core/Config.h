#pragma once

namespace Config
{
    struct Settings
    {
        int MaxPlayers = 4;
        bool AutoConnect = false; // legacy INI field; sessions require Host/Join
        char ServerAddress[64] = "auto";
        int ServerPort = 7777;

        bool DebugConsoleOnStartup = false;
        bool SpawnMissingEnemies = true;

        // Pause menu > Multiplayer. PvP is the host's choice for the session.
        bool PvP = false;
        bool ShowNames = true;
        bool ShowMessages = true;
        int ForegroundFPS = 60;
        int BackgroundFPS = 30;
    };

    void Load();
    void Save();

    Settings Get();
    void Set(const Settings& settings);
}
