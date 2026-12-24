# How the patch works

The game was compiled with Unreal Engine's "AVX2" setting. This allows the compiler to use AVX2, FMA3, BMI1, BMI2, LZCNT and MOVBE. Intel Core processors only have all of these instructions since 2013, AMD processors since 2015. On older ones, the game crashes at the first unknown instruction.

None of these instructions is essential. A few older ones can do the same, and that is what the compiler uses with a different setting. The patch makes this change afterwards, in memory.

The numbers below are for Steam build 25719588 on Ivy Bridge.

## 1. Getting into the game

The game asks Windows for `version.dll`, a small system library that reads the version numbers of files. Windows looks in the folder of the program first and finds the patch. The patch loads the original library and passes every call on to it ([version_proxy.cpp](../src/runtime/version_proxy.cpp)).

All the work is done in `DllMain`, before the first instruction of the game runs ([main.cpp](../src/runtime/main.cpp)). It takes about two seconds. If the processor has all the instructions, the patch changes nothing.

## 2. Finding the instructions

The patch searches the 131 MB of machine code for bytes that look like a missing instruction, and for every address that something might jump to ([translator.cpp](../src/translator.cpp)).

Constants and jump tables can contain the same bytes by chance. Therefore the patch disassembles the complete function around each hit with the [Zydis](https://github.com/zyantific/zydis) library. Windows programs contain a table of their functions, so it is known where each one begins. Small functions without an entry are found through the calls that lead to them.

The result: 256,454 instructions in 22,559 functions. Functions written for AVX-512 are left out, because the game checks the processor before it uses them.

## 3. Replacing them

[lowering.cpp](../src/lowering.cpp) contains the replacements. Two examples:

```asm
vfmadd231sd  xmm12, xmm3, xmm10    ; xmm12 = xmm3 * xmm10 + xmm12
; becomes
vmulsd       xmm2, xmm3, xmm10     ; xmm2 was free
vaddsd       xmm12, xmm12, xmm2
```

```asm
vpaddd       ymm7, ymm1, ymm3      ; 8 additions
; becomes
vextractf128 xmm0, ymm1, 1         ; AVX can only add
vextractf128 xmm7, ymm3, 1         ; 4 whole numbers at once
vpaddd       xmm0, xmm0, xmm7
vpaddd       xmm7, xmm1, xmm3
vinsertf128  ymm7, ymm7, xmm0, 1
```

Most replacements need a register for an intermediate result. For every place, the patch calculates which registers and flags are still needed afterwards ([liveness analysis](https://en.wikipedia.org/wiki/Live-variable_analysis)). Where it cannot know, it assumes that all of them are. If no register is free, one is saved on the stack and restored.

About 12 % of the replacements fit in the place of the original. For the others, the patch moves the surrounding straight-line code to new memory close to the game, and puts a jump at the old place:

```
original code                       moved code
  ...                                 instruction 1
  jmp ------------------------------> replacement for 2
  (rest of the old bytes)             instruction 3
  next instruction <----------------- jmp
```

There are 65,773 such blocks with 11 MB of code. These rules keep them safe:

- A jump needs 5 bytes. It is only written where nothing else can jump into the middle of these bytes. Functions with exception handlers can be entered at places that are hard to find. There, the jump replaces a single instruction only.
- Function calls are never moved. Return addresses always point to the original code, as Windows and the game expect.
- Windows takes a jump directly behind a call for the end of the function. Another instruction is put in between.

## 4. Safety net

For 325 instructions there is no room for a jump, for 350 there is no replacement, and others could have been missed. All of the known ones are in functions for newer processors, which the game does not use on older ones.

If the processor reaches such an instruction anyway, Windows reports it to the patch, and the game continues at the replacement if there is one ([fault_handler.cpp](../src/runtime/fault_handler.cpp)). This is slow, but it should never be needed. The log shows when it happens.

Windows needs information about every function to find exception handlers. The moved code gets a copy of it ([stack_walk.cpp](../src/stack_walk.cpp)), so the game's own error handling and crash reports still work.

## 5. The launcher

`SwordOfTheSea.exe` in the main folder checks the processor, shows its warnings and starts the actual game, `Surfer\Binaries\Win64\SwordOfTheSea-Win64-Shipping.exe`. Windows looks for `version.dll` next to each of these two programs, so there are two copies of the patch. The one next to the launcher skips messages that start with `8002:` or `8003:` and mention AVX2 ([message_filter.cpp](../src/runtime/message_filter.cpp)). All others are shown as usual.

## The one difference

An FMA instruction calculates `a * b + c` and rounds once. A separate multiplication and addition round twice, so the last digit can differ. Unreal Engine games compiled without the AVX2 setting calculate in exactly this way. An exact emulation would be many times slower.

AMD processors from 2012 onwards have FMA3, so there is no difference on them.

## Why not simply ...

- **... change the program file?** It is protected by Steam's copy protection, every update would undo the change, and nobody may distribute the result.
- **... emulate each instruction when it fails, or run the game in Intel's emulator?** Both are far too slow.
