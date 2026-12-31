# Champions of Norrath for PC

<a href="https://buymeacoffee.com/boruno"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" alt="Buy me a coffee" height="50"></a>

**Support the project:** the port is free. If you enjoy it, you can [buy me a coffee](https://buymeacoffee.com/boruno). Donations are voluntary and for the work on the port; they buy no game files.

A native PC version of the PS2 game *Champions of Norrath* (2004) for Windows, Linux and macOS, made by translating the game's PS2 program into C and giving it a
new renderer, sound, input and online play. It is not an emulator: the game's own code runs as a program of your system.

![A fight in 21:9](docs/images/hero.png)

> **You need your own copy of the game: the USA version, SLUS-20565.** This repository has no disc image, no executable, no translated game code and no
> ready-made program; of the game itself it shows only the screenshots below and the names and addresses of its functions. European and Japanese versions do
> not work, because the port relies on the exact addresses of the USA program.

## What it does

| | |
|---|---|
| **Screens** | 4:3, 16:10, 16:9, 21:9, 32:9 and three screens side by side. Wider means you see more, nothing is stretched. [More](docs/FEATURES.md#the-picture) |
| **Resolution** | Any, up to 11520 x 2160 in the menu, with an internal resolution of up to four times that, and sharp text |
| **Window** | Window, borderless window, borderless full screen, full screen |
| **Frame rate** | Limit from 30 to 360 or none, V-Sync. The game never runs faster, only smoother. [More](docs/FEATURES.md#frame-rate) |
| **Controls** | Keyboard and mouse with every key changeable in the Options, and controllers with vibration. Up to four players on one PC on Windows (experimental). [More](docs/CONTROLS.md) |
| **Online** | Up to 4 players over the internet or the same network, with passwords, a session list, ping, text and voice chat. PC and PS Vita can play together. [More](docs/ONLINE.md) |
| **Game** | All levels of both disc layers, films, music and speech, saves, shops |

## Start here

- **I want to play:** [Set it up on your PC](docs/SETUP.md), from the disc to the first start.
- **I want to build it:** [Building](docs/BUILDING.md) on Windows, Linux or macOS. One script makes the game code from your own disc, another the program.
- **I want to know how it works:** [Decisions](docs/DECISIONS.md).
- **I want to see what is new:** [Changelog](CHANGELOG.md).

## Pictures

| | |
|---|---|
| ![A level](docs/images/level1.png) | ![A level](docs/images/level2.png) |
| ![A level](docs/images/level3.png) | ![A level](docs/images/level4.png) |
| ![PC settings](docs/images/settings.png) | ![Keys](docs/images/keys.png) |
| ![Online session](docs/images/online.png) | ![Character](docs/images/character.png) |

All pictures are the program's own output.

## State (30 December 2026)

| System | |
|---|---|
| **Windows** | Built and played on Windows 11: the list below |
| **Linux** | Built on Ubuntu 24.04 and run there with a software renderer: menus, levels, and online in one session with Windows, in step. Not yet played on a Linux desktop with a graphics card |
| **macOS** | The code and the build script are there and compile for Apple's 64-bit ARM processors with Clang, but nobody has built or run it on a Mac yet. Reports are welcome |

Tested on one Windows 11 PC:

- Start menu, films, the inventory and levels from different parts of the game, in 4:3, 16:9 and 21:9
- Every window mode, internal resolution from 1x to 4x, limits of 30 and 60 and no limit, with the game's speed the same in all of them
- Keyboard and mouse, and changing the keys
- Online: up to four copies of the program in one session, each with another resolution and frame rate limit, through several level changes with chat and voice. The copies compared their
  game state all the time and never differed. Also with a password, through the list server, and in one session with the PS Vita version (in an emulator).

**Not tested yet:**

- Online play between two PCs, and over the internet: all copies ran on the same PC
- Graphics cards other than the one in that PC
- A whole playthrough from beginning to end

## Folders

| Folder | What |
|---|---|
| `runtime/` | The hand-written part: PS2 kernel, disc, sound, vector units, graphics, native versions of hot game functions, settings pages, window and input (Windows: `win_*.c`, Linux and macOS: `sdl_main.c`) |
| `runtime/net/` | Online play: sessions, encryption, UPnP, voice |
| `tools/` | The translators (PS2 code to C, vector unit microcode to C) and test tools |
| `data/` | Addresses of the game's functions and jump tables |
| `server/` | The optional list server for internet sessions |
| `tests/` | Tests of the network code |

The PS Vita version is in a [repository of its own](https://github.com/boruno-dev/champions-of-norrath-psvita).

## Thanks

- [@jbawgs](https://github.com/jbawgs): on Windows, DualShock 4 support ([#1](https://github.com/boruno-dev/champions-of-norrath-pc/pull/1)), even frame pacing ([#3](https://github.com/boruno-dev/champions-of-norrath-pc/pull/3)) and local co-op ([#5](https://github.com/boruno-dev/champions-of-norrath-pc/pull/5)); HD Sprites ([#2](https://github.com/boruno-dev/champions-of-norrath-pc/pull/2)) and the performance overlay ([#4](https://github.com/boruno-dev/champions-of-norrath-pc/pull/4))

## Legal

This is a fan project without any connection to the makers or owners of the game. *Champions of Norrath* and its names belong to their owners. The picture and the logo on the icon come from the game's cover and title screen and belong to its owners. Do not
ask for or share disc images, the game's executable, the generated sources or programs made from them: they contain the game's code.

Third-party code: [Monocypher](runtime/net/LICENCE.md) (BSD-2-Clause or CC0).

AI tools were used in making this project, for code, tests and documentation.
