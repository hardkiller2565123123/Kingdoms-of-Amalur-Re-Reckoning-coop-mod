#include "core/Config.h"
#include "core/Paths.h"
#include "core/Logger.h"

#include <Windows.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <cstring>

namespace
{
    Config::Settings g_settings;
    std::mutex g_mutex;

    int ReadInt(const char* section, const char* key, int fallback)
    {
        return GetPrivateProfileIntA(section, key, fallback, Paths::GetConfigPath().c_str());
    }

    int ToIniBool(bool value)
    {
        return value ? 1 : 0;
    }

    Config::Settings Sanitize(Config::Settings value)
    {
        value.MaxPlayers = std::clamp(value.MaxPlayers, 1, 16);
        value.ServerPort = std::clamp(value.ServerPort, 1, 65535);
        if (value.ServerAddress[0] == '\0') strcpy_s(value.ServerAddress, "auto");
        value.ForegroundFPS = std::clamp(value.ForegroundFPS, 0, 240);
        value.BackgroundFPS = std::clamp(value.BackgroundFPS, 0, 240);
        return value;
    }

    void WriteInt(const char* section, const char* key, int value)
    {
        WritePrivateProfileStringA(section, key, std::to_string(value).c_str(), Paths::GetConfigPath().c_str());
    }
}

namespace Config
{
    void Load()
    {
        CreateDirectoryA(Paths::GetModFolder().c_str(), nullptr);

        Settings loaded{};
        loaded.MaxPlayers = ReadInt("Multiplayer", "MaxPlayers", loaded.MaxPlayers);
        loaded.AutoConnect = false; // do not restore legacy auto-join behavior
        char serverAddress[64]{};
        GetPrivateProfileStringA("Multiplayer", "ServerAddress", loaded.ServerAddress, serverAddress, sizeof(serverAddress), Paths::GetConfigPath().c_str());
        strcpy_s(loaded.ServerAddress, serverAddress);
        loaded.ServerPort = ReadInt("Multiplayer", "ServerPort", loaded.ServerPort);

        loaded.SpawnMissingEnemies = ReadInt("World", "SpawnMissingEnemies", ToIniBool(loaded.SpawnMissingEnemies)) != 0;
        loaded.PvP = ReadInt("Session", "PvP", ToIniBool(loaded.PvP)) != 0;
        loaded.ShowNames = ReadInt("Session", "ShowNames", ToIniBool(loaded.ShowNames)) != 0;
        loaded.ShowMessages = ReadInt("Session", "ShowMessages", ToIniBool(loaded.ShowMessages)) != 0;
        loaded.ForegroundFPS = ReadInt("Performance", "ForegroundFPS", loaded.ForegroundFPS);
        loaded.BackgroundFPS = ReadInt("Performance", "BackgroundFPS", loaded.BackgroundFPS);

        loaded.DebugConsoleOnStartup = ReadInt("Debug", "ConsoleOnStartup", ToIniBool(loaded.DebugConsoleOnStartup)) != 0;

        const bool missing = GetFileAttributesA(Paths::GetConfigPath().c_str()) == INVALID_FILE_ATTRIBUTES;
        Set(loaded);

        if (missing)
        {
            Save();
            Logger::Write("Default config.ini created");
        }

        Logger::Write("Config loaded");
    }

    void Save()
    {
        CreateDirectoryA(Paths::GetModFolder().c_str(), nullptr);
        const Settings value = Get();

        WriteInt("Multiplayer", "MaxPlayers", value.MaxPlayers);
        WriteInt("Multiplayer", "AutoConnect", ToIniBool(value.AutoConnect));
        WritePrivateProfileStringA("Multiplayer", "ServerAddress", value.ServerAddress, Paths::GetConfigPath().c_str());
        WriteInt("Multiplayer", "ServerPort", value.ServerPort);

        WriteInt("World", "SpawnMissingEnemies", ToIniBool(value.SpawnMissingEnemies));
        WriteInt("Session", "PvP", ToIniBool(value.PvP));
        WriteInt("Session", "ShowNames", ToIniBool(value.ShowNames));
        WriteInt("Session", "ShowMessages", ToIniBool(value.ShowMessages));
        WriteInt("Performance", "ForegroundFPS", value.ForegroundFPS);
        WriteInt("Performance", "BackgroundFPS", value.BackgroundFPS);

        WriteInt("Debug", "ConsoleOnStartup", ToIniBool(value.DebugConsoleOnStartup));

        Logger::Write("Config saved");
    }

    Settings Get()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_settings;
    }

    void Set(const Settings& settings)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_settings = Sanitize(settings);
    }
}
