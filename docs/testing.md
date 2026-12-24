# How the patch was tested

The question behind all tests: does the changed code do exactly the same as the original?

An old processor cannot run the original for comparison. Intel's free [Software Development Emulator](https://www.intel.com/content/www/us/en/developer/articles/tool/software-development-emulator.html) (SDE) can: `sde -hsw -- program.exe` behaves like a processor with AVX2.

[build.bat](../build.bat) puts the test programs into `build\bin`. They only read the game's program, `SwordOfTheSea-Win64-Shipping.exe`, called `<game>` below.

| Program | Question | Result |
|---|---|---|
| `instruction_tests` | Is every single replacement correct? | 72,216 comparisons, 0 differences |
| `region_tests` | Is every changed piece of the game's code correct? | 78,641 of 78,672 pieces run, 0 differences apart from rounding |
| `game_check --decoder` | Is every instruction of the game read correctly? | 29,157,157 instructions, 0 differences |
| `game_check --stack` | Does Windows find the right caller from the moved code? | 237,102 instructions, 0 differences |
| `sample_program` | Do exceptions, crashes, threads and stack traces work? | same output as on a new processor |

## instruction_tests

Runs every AVX2, FMA3, BMI, LZCNT, MOVBE and F16C instruction and its replacement with random operands, registers and memory, and compares the results.

```
sde -hsw -- build\bin\instruction_tests.exe --record results.bin
build\bin\instruction_tests.exe --replay results.bin
```

The first line runs both versions in the emulator. The second one repeats the replacements on the old processor itself.

## region_tests

Runs the changed pieces of the game's code with random registers and memory, in two steps:

```
build\bin\region_tests.exe <game> --exact --record runs.bin
sde -hsw -- build\bin\region_tests.exe <game> --replay runs.bin
```

1. On the old processor, the changed code is compared with a more careful version that treats every register as needed. This checks the analysis of free registers: 619,096 runs, all identical. This step also finds starting values that do not lead to memory errors, because the emulator cannot handle these.
2. In the emulator, it is compared with the original code. FMA instructions round differently ([why](how-it-works.md#the-one-difference)), so a version that keeps them and changes everything else has to be identical to the last bit: 312,926 runs, all identical. With the FMA instructions replaced as well, 6,834 of the 124,252 runs that contain them give a slightly different result. In 216 of these, later steps of the calculation magnify the difference, for example when two almost equal numbers are subtracted.

For 31 of the 78,672 pieces, no suitable starting values were found. Seven of them are in functions that older processors never use. The others only contain replacements that were tested in other pieces.

These numbers are for Ivy Bridge. Other processors lack different instructions, so the tests were repeated for them:

| Option | Processors | Pieces run | Runs in step 2 | Differences |
|---|---|---|---|---|
| `--cpu sandybridge` | Intel Core, 2nd generation | 78,682 of 78,713 | 313,090 | 0 apart from rounding |
| `--cpu piledriver` | AMD FX and A-series from 2012 on | 38,901 of 38,919 | 155,074 | 0 |

The first AMD FX generation of 2011 needs almost the same changes as Sandy Bridge.

Both steps take a while. `--shard 0/12` to `--shard 11/12` divide the work between 12 processes.

## game_check

`game_check <game>` prints statistics, for example how many instructions have no replacement. This is the quickest way to look at a new version of the game.

## sample_program

A small program that is compiled for AVX2 like the game. Copy it to an empty folder together with `version.dll` and start it on an old processor. The output has to be the same as on a new one.

## Second disassembler

The complete changed code was also examined with [iced-x86](https://github.com/icedland/iced), which is independent of Zydis. All of its 2.27 million instructions exist on the old processors, or are in functions that are never used there. No jump in the game leads into overwritten bytes, and neither does any of the 1,104 places where the game continues after an exception.

## Your own build

Your own `version.dll` will not be bit-identical to the one in the release, because the compiler's version and the path of the folder influence the result.
