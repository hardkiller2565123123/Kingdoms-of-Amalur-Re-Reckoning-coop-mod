# Amalur Together

<p align="center">
  <img src="AmalurCoop-Thumbnail.jpg" alt="AmalurCoop" width="100%">
</p>

Amalur Together is an open-source co-op mod for *Kingdoms of Amalur: Re-Reckoning*. It supports up to four players.

> **Early release.** Exploration and combat are playable in co-op. Quest support is partial, and bugs should be expected. Testing so far has been on a single PC with four copies of the game.

## Features

- Co-op for up to four players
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
2. Close the game.
3. Copy `DINPUT8.dll` into the game folder, next to `koa.exe`.
4. Start the game and select **Multiplayer** from the main menu.

To uninstall, delete `DINPUT8.dll` from the game folder.

## How to Play

**Host:** Select **Multiplayer > Host** and choose a character. Session controls are under **Multiplayer** in the pause menu.

**Join:** Select **Multiplayer > Join** and choose a character. If the host is not found automatically, enter their address under **Friend's Address**. The host can find it under **Your Address** in the pause menu.

**Online play:** Use a VPN such as Radmin VPN, or forward UDP port `7777` on the host's router. Allow the game through Windows Firewall if prompted.

## Known Limitations

- Quests follow the host, and only when both saves are at the same point.
- Quest progress made by other players does not carry over to the host.
- Quest counters, inventory, gold and conversations are not shared.
- Players must be in the same area to see each other. The host can use **Bring Here** to regroup.
- Leaving an area within about 25 seconds of arriving may crash the game.

For the best experience, start with new characters and let the host lead quests.

## Support

When reporting a bug, describe what happened and include the latest `AmalurCoop-<number>.log` from the game folder. Logs may contain network addresses, so review them before sharing.

## Disclaimer

AmalurCoop is an unofficial fan project. It is not affiliated with or endorsed by THQ Nordic or the original developers. No game files are included.

**AI Disclosure:** No AI was used to write, generate, or develop the mod's source code. All programming and development were done manually.

Released under the MIT License.
