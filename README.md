# Amalur Together

<p align="center">
  <img src="AmalurCoop-Thumbnail.jpg" alt="AmalurCoop" width="100%">
</p>

<p align="center">
  <a href="https://discord.gg/zHnb6mGmYc">
    <img src="https://img.shields.io/badge/Join%20our%20Discord-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join our Discord" height="40">
  </a>
</p>

Amalur Together is an open-source co-op mod for *Kingdoms of Amalur: Re-Reckoning*. It supports up to four players.

> **Early release.** Exploration, combat and quests are playable in co-op. Most later quests are untested, and bugs should be expected.

## Features

- Co-op for up to four players
- Shared quest progress
- Synchronized movement, animations, armour and weapons
- Shared enemies and bosses, with synchronized health and damage
- Shared combat experience, with individual loot
- Synchronized villagers, doors and time of day
- Player names, health bars and map markers
- Optional PvP
- Host controls: Go To, Bring Here, Kick and session settings

## Requirements

- Windows
- A legitimate copy of *Kingdoms of Amalur: Re-Reckoning* for each player
- The same version of AmalurCoop for each player

## Installation

1. Back up your save files.
2. Close the game. If you used an older version, delete its `DINPUT8.dll` from the game folder.
3. Drag the `KoaMultiplayer` folder from `KoaMultiplayer.zip` into the game folder, next to `koa.exe`.
4. Start `KoaMultiplayer.exe` in that folder and select **Multiplayer** from the main menu.

To uninstall, delete the `KoaMultiplayer` folder from the game folder.

## How to Play

**Host:** Select **Multiplayer > Host**, press **Start Hosting** and choose a character. Session controls are under **Multiplayer** in the pause menu.

**Join:** Select **Multiplayer > Join**, double-click the host's lobby and choose a character. If the lobby is not listed, press **Direct Connect** and enter the host's invite code or IP address. The host can find the code under **Multiplayer > Invite a Friend** in the pause menu.

**Online play:** Use a VPN such as Radmin VPN, or forward UDP port `7777` on the host's router. Allow the game through Windows Firewall if prompted.

## Known Limitations

- Joining a game replaces your quest progress with the host's. Your saves are backed up first.
- Inventory and gold are not shared.
- Players must be in the same area to see each other. The host can use **Bring Here** to regroup.

For the best experience, start with new characters.

## Support

When reporting a bug, describe what happened and include the latest `AmalurCoop-<number>.log` from `KoaMultiplayer\logs`. Logs may contain network addresses, so review them before sharing.

## Disclaimer

AmalurCoop is an unofficial fan project. It is not affiliated with or endorsed by THQ Nordic or the original developers. No game files are included.

**AI Disclosure:** partial ai was used in research for this project. 

Released under the MIT License.
