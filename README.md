# Seamless

**Sword of the Sea on processors without AVX2**

> 8002: This game requires a CPU with AVX2 support, and may not run on this machine.

On older processors, [Sword of the Sea](https://store.steampowered.com/app/2453160/) shows this message and closes. With Seamless, the journey begins there, too: it replaces the missing processor instructions with older ones that do the same, in memory, each time the game starts.

It works on processors with AVX, but without AVX2: Intel Core 2nd and 3rd generation, i7-3930K, i7-4930K, Xeon E3/E5 v1 and v2, AMD FX and similar. So far, the beginning of the game has been played on Ivy Bridge, at 50 to 60 FPS from a hard disk. The others were only tested in an emulator.

Only the Steam version has been tested. Epic and GOG should work the same way.

## Installation

1. Download the ZIP file from the [releases page](../../releases).
2. In Steam, right-click the game and choose *Manage → Browse local files*.
3. Extract the ZIP file into this folder, so that `version.dll` is next to `SwordOfTheSea.exe`. The ZIP contains this DLL twice: for the launcher and for the game itself.
4. Start the game as usual.

To remove the patch, delete `version.dll` and the `seamless` files here and in `Surfer\Binaries\Win64`.

If something does not work, open an issue and attach `seamless.log` from `Surfer\Binaries\Win64`.

## Is it safe?

- The game's files and its copy protection stay untouched. You need your own copy of the game.
- No installer, no network access, no administrator rights. It only writes a short log.
- Only the last digit of some calculations can differ ([why](docs/how-it-works.md#the-one-difference)).
- Some virus scanners distrust any `version.dll` in a game folder. That is how Windows loads the patch.

Read [how it works](docs/how-it-works.md) and [how it was tested](docs/testing.md), or build it yourself.

## Build

Install [Visual Studio](https://visualstudio.microsoft.com/downloads/) 2022 or newer with *Desktop development with C++* and double-click `build.bat`. The result is in `build\package`.

## Licence

[MIT](LICENSE). Contains [Zydis](https://github.com/zyantific/zydis) 4.1.0 by Florian Bernd and Joel Höner ([MIT](third_party/zydis/LICENSE)). Unofficial, not connected with Giant Squid.

Built with Claude Opus 5.6.
