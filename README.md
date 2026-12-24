# Seamless

Makes [Sword of the Sea](https://store.steampowered.com/app/2453160/) run on CPUs without AVX2. Fixes this error:

> 8002: This game requires a CPU with AVX2 support, and may not run on this machine.

The game is compiled for AVX2, so it uses instructions that older CPUs don't have. Seamless replaces them with older ones in memory every time the game starts.

Your CPU still needs AVX. That means Intel Core 2nd or 3rd gen, i7-3930K, i7-4930K, Xeon E3/E5 v1 or v2, AMD FX or similar.

Tested with the Steam version on Ivy Bridge: 50–60 FPS, even from an HDD, but only the beginning of the game so far. Other CPUs were only tested in an emulator. Epic and GOG should work too, but are untested.

## Installation

1. Download the ZIP from the [releases page](../../releases).
2. In Steam, right-click the game and choose *Manage → Browse local files*.
3. Extract the ZIP into this folder, so that `version.dll` is next to `SwordOfTheSea.exe`.
4. Start the game as usual.

The ZIP has two copies of `version.dll`, one for the launcher and one for the game itself.

To uninstall, delete `version.dll` and the `seamless` files in this folder and in `Surfer\Binaries\Win64`.

If it doesn't work, open an [issue](../../issues) and attach `seamless.log` from `Surfer\Binaries\Win64`.

## Is it safe?

- It doesn't touch the game files or the DRM. You still need to own the game.
- No installer, no network access, no admin rights. It only writes a short log.
- The game logic stays the same. Only the last digit of some calculations can differ ([why](docs/how-it-works.md#the-one-difference)).
- Some antivirus programs don't like a `version.dll` in a game folder, because malware can be loaded the same way. If in doubt, build it yourself.

More details: [how it works](docs/how-it-works.md) and [how it was tested](docs/testing.md).

## Build

Install [Visual Studio](https://visualstudio.microsoft.com/downloads/) 2022 or newer with *Desktop development with C++* and run `build.bat`. The result is in `build\package`.

## Licence

[MIT](LICENSE). Contains [Zydis](https://github.com/zyantific/zydis) 4.1.0 by Florian Bernd and Joel Höner ([MIT](third_party/zydis/LICENSE)). Unofficial, not affiliated with Giant Squid.

Built with Claude Opus 5.6.
