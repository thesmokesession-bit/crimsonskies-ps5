![Crimson Skies: High Road to Revenge on PS5](docs/hero.jpg)

# Crimson Skies: High Road to Revenge for PS5

A native PS5 port of the original Xbox game, built with static recompilation. The game's code is translated to native code ahead of time and runs on the console directly, with a Vulkan renderer in place of the Xbox GPU. There is no emulator.

**No game files are included.** You need your own copy of the game (the USA release).

## Features

- Native 4K at 60 fps on PS5 and PS5 Pro
- Optional HD texture pack (download link: HD_TEXTURES_LINK)
- Crisp HUD and text at 4K
- Full-screen widescreen, intros skipped for a fast start
- In-game settings menu (touchpad)
- Saves kept in `/data/crimsonskies-ps5/save`, safe across updates
- Many rendering, audio, controller and stability fixes over a straight port

## Screenshots

Coming soon.

## Requirements

- A jailbroken PS5 or PS5 Pro with a homebrew loader that runs homebrew titles from `/data/homebrew` (for example ShadowMountPlus)
- Your own copy of Crimson Skies: High Road to Revenge (USA) for the original Xbox, as a disc image (`.iso`) or an extracted disc folder

## Install

1. Download the release and copy the `PPSA53021` folder to `/data/homebrew/` on your PS5.
2. Put your game in `PPSA53021/ROM/`: the `.iso`, or the extracted disc folder (the one with `default.xbe`).
3. Optional: drag the `HD Textures` folder from the HD textures download into `PPSA53021/`, replacing the empty one.
4. Launch Crimson Skies from your homebrew loader.

The first launch builds the game from your ROM. This takes a few minutes and a notification tells you when it starts and when it is done. Later launches start right away. After the first launch you can delete the file in `ROM/` to free space.

If the game is missing or is not the USA release, a notification says so and the app closes. Details are in `PPSA53021/rom-import.log`.

## Building from source

The repository holds the source only. The recompiled game code is generated from your own `default.xbe` and is not included.

1. Put `default.xbe` from your disc in `crimsonskies-recomp/game/`.
2. Generate the code: `cd crimsonskies-recomp && ./regen.sh --disasm`
3. Build the toolchain image: `docker build -t rush2-ps5-build phase4-ps5/toolchain`
4. Build the title: run `ps5/build-ps5.sh` inside that image (see `crimsonskies-recomp/ps5/README.md`). The title folder lands in `crimsonskies-recomp/dist/PPSA53021/`.

Layout:

| Folder | What it is |
|---|---|
| `crimsonskies-recomp/` | the game project: entry point, game fixes, PS5 layer (`ps5/`) |
| `xboxrecomp/` | the recompilation toolkit and Xbox runtime, with this port's changes |
| `renderer-vk/` | the Vulkan renderer, settings overlay, HD texture loader |
| `phase5-online/` | the System Link network layer the game links |
| `phase4-ps5/toolchain/` | Dockerfile for the PS5 build image |

## Legal

This project contains no game assets, disc files or copyrighted game data. You must own the game to play it. The compiled release contains code translated from the game's executable, as with other recompilation projects; it does nothing without your own copy of the game. Crimson Skies is a trademark of Microsoft. This project is not affiliated with or endorsed by Microsoft.

## Credits

- Original game: FASA Studio, published by Microsoft Game Studios
- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) and [crimsonskies-recomp](https://github.com/sp00nznet/crimsonskies-recomp) by sp00nznet (MIT)
- PS5 build recipe adapted from [jsrf-ps5](https://github.com/Marice/jsrf-ps5) by Marice Lamain (MIT)
- PS5 port, renderer and fixes: Perfect Eye

Third-party licenses are listed in `THIRD_PARTY_NOTICES.md`.
