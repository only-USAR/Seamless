// Differential test for lowering.cpp.
//
// Every AVX2 / FMA3 / BMI / LZCNT / MOVBE / F16C encoding is generated with random
// operands and executed twice from the same random register state: once as it is
// and once translated. All registers, flags and memory that matter must match.
//
// The original instructions need a CPU (or Intel's SDE emulator) that has them:
//     sde -hsw -- instruction_tests.exe --record results.bin
// The translations can then be checked on the old CPU itself against that record:
//     instruction_tests.exe --replay results.bin
// Options: --shard i/n   run only part of the tests (to use several processes)
//          --variants n  operand combinations per encoding (default 60)
//          --only name   test a single instruction, for example vpaddd
//          --list        print every instruction and its translation

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "common.h"
#include "fragment.h"
#include "lowering.h"

using namespace patch;

namespace {

constexpr size_t kCodeSize = 512u << 20;  // address space; committed as needed
constexpr size_t kArenaSize = 0x4000;
constexpr int kInputsPerVariant = 3;

struct Encoding {
    std::vector<uint8_t> prefix;  // everything up to and including the opcode
    bool vex = false;
    int w = 0, l = 0, pp = 0, map = 0, opcode = 0;
    int extension = -1;           // fixed ModRM.reg, or -1
    std::string name;
};

uint8_t* codeBase;
uint8_t* codeCursor;
uint8_t* codeCommitted;
uint8_t* arena;
Constants* constants;
InstructionDecoder decoder;
std::mt19937_64 rng;

uint64_t rnd() { return rng(); }
int rnd(int n) { return int(rng() % uint64_t(n)); }

void reserveCode(size_t bytes) {
    while (codeCursor + bytes > codeCommitted) {
        if (!VirtualAlloc(codeCommitted, 1 << 20, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
            std::puts("out of code memory");
            std::exit(2);
        }
        codeCommitted += 1 << 20;
    }
}

// --------------------------------------------------------------------------
// Finding all encodings
// --------------------------------------------------------------------------

std::vector<Encoding> findEncodings() {
    std::vector<Encoding> all;
    const CpuFeatures none;
    std::map<std::string, bool> seen;
    Instruction ins;
    const auto probe = [&](Encoding e, std::vector<uint8_t> bytes) {
        bytes.resize(16, 0);
        if (!decoder.decode(bytes.data(), bytes.data() + bytes.size(), ins)) return;
        if (!isMissing(ins.info, none)) return;
        e.name = ZydisMnemonicGetString(ins.info.mnemonic);
        char key[128];
        std::snprintf(key, sizeof key, "%s %d %d %d %d %02x %d", e.name.c_str(), e.map, e.pp, e.w, e.l, e.opcode, e.extension);
        if (seen.emplace(key, true).second) all.push_back(std::move(e));
    };

    for (int map = 1; map <= 3; ++map)
        for (int pp = 0; pp < 4; ++pp)
            for (int w = 0; w < 2; ++w)
                for (int l = 0; l < 2; ++l)
                    for (int op = 0; op < 256; ++op)
                        for (int ext = 0; ext < 8; ++ext) {
                            Encoding e;
                            e.vex = true;
                            e.map = map; e.pp = pp; e.w = w; e.l = l; e.opcode = op;
                            const bool group = (map == 1 && op >= 0x71 && op <= 0x73) || (map == 2 && op == 0xF3);
                            if (group) e.extension = ext; else if (ext) continue;
                            for (int mod : {0xC0, 0x00})
                                for (int vvvv : {15, 5}) {
                                    const uint8_t b1 = uint8_t(0xE0 | map), b2 = uint8_t(w << 7 | vvvv << 3 | l << 2 | pp);
                                    const int rm = map == 2 && op >= 0x90 && op <= 0x93 ? 4 : 1;  // VSIB needs a SIB byte
                                    probe(e, {0xC4, b1, b2, uint8_t(op), uint8_t(mod | ext << 3 | (rm == 4 ? 2 << 3 : 0) | rm), 0x08});
                                }
                        }
    for (int w = 0; w < 2; ++w)
        for (int op : {0xBC, 0xBD}) {
            Encoding e;
            e.w = w; e.opcode = op; e.map = 1;
            e.prefix = {0xF3};
            probe(e, {0xF3, uint8_t(0x40 | w << 3), 0x0F, uint8_t(op), 0xC1});
        }
    for (int w = 0; w < 2; ++w)
        for (int op : {0xF0, 0xF1}) {
            Encoding e;
            e.w = w; e.opcode = op; e.map = 2;
            probe(e, {uint8_t(0x40 | w << 3), 0x0F, 0x38, uint8_t(op), 0x01});
        }
    return all;
}

// --------------------------------------------------------------------------
// Generating one concrete instruction and input
// --------------------------------------------------------------------------

bool vsib(const Encoding& e) { return e.vex && e.map == 2 && e.opcode >= 0x90 && e.opcode <= 0x93; }

// Appends the instruction at `at`; returns its length or 0.
int assemble(const Encoding& e, uint8_t* at, bool preferMemory) {
    // Mostly draw from few registers, so that operands coincide often.
    const auto pick = [] { return rnd(4) ? rnd(6) + (rnd(3) == 0) * 8 : rnd(16); };
    int reg = e.extension >= 0 ? e.extension : pick();
    int vvvv = pick(), rm = pick(), index = pick();
    const bool mem = preferMemory || vsib(e);
    int base = pick();
    const int form = rnd(6);  // 0: RIP-relative, 1: base+index, others: base+disp
    uint8_t* p = at;
    int x = 0, b = 0;
    std::vector<uint8_t> tail;
    const bool useIndex = vsib(e) || form == 1;
    if (!mem) {
        tail.push_back(uint8_t(0xC0 | (reg & 7) << 3 | (rm & 7)));
        b = rm >> 3;
    } else if (!vsib(e) && form == 0) {
        tail.push_back(uint8_t((reg & 7) << 3 | 5));
        tail.insert(tail.end(), {0, 0, 0, 0});
    } else {
        if (useIndex && !vsib(e) && (index == RSP || index == base)) index = base == RBX ? RSI : RBX;
        const bool sib = useIndex || (base & 7) == RSP;
        const int mod = rnd(2) ? 1 : 2;
        tail.push_back(uint8_t(mod << 6 | (reg & 7) << 3 | (sib ? 4 : base & 7)));
        if (sib) tail.push_back(uint8_t(rnd(4) << 6 | (useIndex ? index & 7 : 4) << 3 | (base & 7)));
        const int32_t disp = mod == 1 ? int8_t(rnd(256)) & ~7 : (rnd(2048) - 1024) & ~7;
        for (int i = 0; i < (mod == 1 ? 1 : 4); ++i) tail.push_back(uint8_t(disp >> (8 * i)));
        b = base >> 3;
        x = useIndex ? index >> 3 : 0;
    }
    if (e.vex) {
        // Some instructions require an unused vvvv field; try both.
        for (int attempt = 0; attempt < 2; ++attempt) {
            const int field = attempt ? 0 : vvvv;
            p = at;
            const int r = e.extension >= 0 ? 0 : reg >> 3;
            if (e.map == 1 && !e.w && !x && !b && rnd(2)) {
                *p++ = 0xC5;
                *p++ = uint8_t((r ^ 1) << 7 | (~field & 15) << 3 | e.l << 2 | e.pp);
            } else {
                *p++ = 0xC4;
                *p++ = uint8_t((r ^ 1) << 7 | (x ^ 1) << 6 | (b ^ 1) << 5 | e.map);
                *p++ = uint8_t(e.w << 7 | (~field & 15) << 3 | e.l << 2 | e.pp);
            }
            *p++ = uint8_t(e.opcode);
            for (uint8_t t : tail) *p++ = t;
            *p = uint8_t(rnd(3) ? rnd(256) : rnd(16));  // immediate, if there is one
            p[1] = 0xCC;
            Instruction ins;
            if (decoder.decode(at, p + 1, ins)) return ins.info.length;
        }
        return 0;
    }
    for (uint8_t t : e.prefix) *p++ = t;
    *p++ = uint8_t(0x40 | e.w << 3 | (reg >> 3) << 2 | x << 1 | b);
    *p++ = 0x0F;
    if (e.map == 2) *p++ = 0x38;
    *p++ = uint8_t(e.opcode);
    for (uint8_t t : tail) *p++ = t;
    Instruction ins;
    return decoder.decode(at, p, ins) ? ins.info.length : 0;
}

float niceFloat() {
    switch (rnd(24)) {
        case 0: return 0.0f;
        case 1: return -0.0f;
        case 2: return HUGE_VALF;
        case 3: return -HUGE_VALF;
        case 4: { uint32_t n = 0x7FC00000; float f; std::memcpy(&f, &n, 4); return f; }
        default: return float(rnd(65) - 32) * 0.25f;
    }
}

uint64_t interestingInt() {
    switch (rnd(8)) {
        case 0: return 0;
        case 1: return ~0ull;
        case 2: return 1ull << rnd(64);
        case 3: return uint64_t(rnd(80));
        case 4: return 0x8000000000000000ull >> (rnd(2) * 32);
        default: return rnd() >> rnd(64);
    }
}

// Which kind of data makes sense for the vector operands?
enum class Data { Integer, Float, Double, HalfToFloat, FloatToHalf };

void fill(uint8_t* p, size_t n, Data kind) {
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t v;
        switch (kind) {
            case Data::Float: {
                const float f[2] = {niceFloat(), niceFloat()};
                std::memcpy(&v, f, 8);
                break;
            }
            case Data::Double: {
                const double d = niceFloat();
                std::memcpy(&v, &d, 8);
                break;
            }
            case Data::FloatToHalf: {
                uint32_t f[2];
                for (uint32_t& x : f) {
                    x = uint32_t(rnd());
                    if (rnd(8)) x = (x & 0x807FFFFF) | uint32_t(100 + rnd(46)) << 23;  // around the half range
                    if (rnd(4) == 0) x &= ~0x1FFFu;
                    if (rnd(8) == 0) x = (x & ~0x1FFFu) | 0x1000;                       // exact ties
                }
                std::memcpy(&v, f, 8);
                break;
            }
            default: v = rnd(3) ? rnd() : interestingInt(); break;
        }
        std::memcpy(p + i, &v, 8);
    }
}

struct Results {
    size_t run = 0, failed = 0, unsupported = 0;
};

uint64_t hashBytes(uint64_t h, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ h >> 29;
}

// NaNs may differ in sign and payload after a split multiply-add.
void canonicalizeNans(uint8_t* p, size_t n, bool isDouble) {
    if (isDouble) {
        for (size_t i = 0; i + 8 <= n; i += 8) {
            uint64_t v;
            std::memcpy(&v, p + i, 8);
            if ((v & 0x7FFFFFFFFFFFFFFFull) > 0x7FF0000000000000ull) { v = 0x7FF8000000000000ull; std::memcpy(p + i, &v, 8); }
        }
    } else {
        for (size_t i = 0; i + 4 <= n; i += 4) {
            uint32_t v;
            std::memcpy(&v, p + i, 4);
            if ((v & 0x7FFFFFFF) > 0x7F800000) { v = 0x7FC00000; std::memcpy(p + i, &v, 4); }
        }
    }
}

// The code being tested, reported if it crashes.
const uint8_t* currentOriginal;
size_t currentOriginalSize;
const uint8_t* currentTranslation;
size_t currentTranslationSize;

LONG WINAPI reportCrash(EXCEPTION_POINTERS* info) {
    const auto* at = static_cast<const uint8_t*>(info->ExceptionRecord->ExceptionAddress);
    const bool inTranslation = at >= currentTranslation && at < currentTranslation + currentTranslationSize;
    std::printf("CRASHED with %08lx in the %s:\n%s", info->ExceptionRecord->ExceptionCode,
                inTranslation ? "translation" : "original",
                disassemble(currentOriginal, currentOriginalSize).c_str());
    std::printf("   =>\n%s", disassemble(currentTranslation, currentTranslationSize).c_str());
    if (inTranslation) std::printf("   at\n%s", disassemble(at, 1).c_str());
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

int main(int argc, char** argv) {
    int shard = 0, shards = 1, variants = 60;
    std::string recordPath, replayPath, only;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--shard" && i + 1 < argc) std::sscanf(argv[++i], "%d/%d", &shard, &shards);
        else if (a == "--variants" && i + 1 < argc) variants = std::atoi(argv[++i]);
        else if (a == "--record" && i + 1 < argc) recordPath = argv[++i];
        else if (a == "--replay" && i + 1 < argc) replayPath = argv[++i];
        else if (a == "--only" && i + 1 < argc) only = argv[++i];
        else if (a == "--list") { list = true; std::setvbuf(stdout, nullptr, _IONBF, 0); }
        else { std::printf("unknown option %s\n", a.c_str()); return 2; }
    }
    const bool runOriginal = replayPath.empty();
    if (runOriginal && !CpuFeatures::detect().complete()) {
        std::puts("This CPU lacks the tested instructions. Run under 'sde -hsw --' or use --replay.");
        return 2;
    }

    // Data first, code behind it: everything is within reach of RIP addressing.
    // The address is fixed because registers holding addresses are part of the record.
    void* const kBlockAddress = reinterpret_cast<void*>(0x100000000000);
    uint8_t* block = static_cast<uint8_t*>(VirtualAlloc(kBlockAddress, kCodeSize, MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!block) { std::puts("cannot reserve the test memory"); return 2; }
    VirtualAlloc(block, 1 << 20, MEM_COMMIT, PAGE_READWRITE);
    constants = reinterpret_cast<Constants*>(block);
    constants->init();
    arena = block + 0x10000;
    codeBase = codeCursor = codeCommitted = block + (1 << 20);

    // A vectored handler, because the tested code runs with a stack pointer of its own.
    AddVectoredExceptionHandler(1, reportCrash);

    const std::vector<Encoding> encodings = findEncodings();
    std::vector<uint64_t> recorded;
    size_t recordIndex = 0;
    FILE* record = nullptr;
    if (!recordPath.empty()) record = std::fopen(recordPath.c_str(), "wb");
    if (!replayPath.empty()) {
        FILE* f = std::fopen(replayPath.c_str(), "rb");
        if (!f) { std::puts("cannot open the record"); return 2; }
        uint64_t v;
        while (std::fread(&v, 8, 1, f) == 1) recorded.push_back(v);
        std::fclose(f);
    }

    std::map<std::string, Results> summary;
    std::map<std::string, int> shown;
    size_t executions = 0, failures = 0;
    std::vector<uint8_t> memoryBefore(kArenaSize), memoryOriginal(kArenaSize);

    for (size_t n = 0; n < encodings.size(); ++n) {
        const Encoding& e = encodings[n];
        if (int(n % size_t(shards)) != shard) continue;
        if (!only.empty() && only != e.name) continue;
        Results& r = summary[e.name];
        for (int v = 0; v < variants; ++v) {
            rng.seed(n * 1000003 + size_t(v));
            uint8_t raw[24];
            const int length = assemble(e, raw, v & 1);
            if (!length) continue;

            // Place the original, then its translation.
            reserveCode(4096);
            uint8_t* original = codeCursor;
            std::memcpy(original, raw, size_t(length));
            Instruction ins;
            if (!decoder.decode(original, original + length, ins)) continue;
            int32_t ripDisp = 0;
            const uint32_t slot = uint32_t(0x1000 + rnd(64) * 32);
            if (ripTarget(ins)) {
                ripDisp = int32_t(arena + slot - (original + length));
                std::memcpy(original + ins.info.raw.disp.offset, &ripDisp, 4);
                decoder.decode(original, original + length, ins);
            }
            codeCursor += length;
            codeCursor += emitExit(codeCursor);

            RegMask use, def;
            registerUse(ins, use, def);
            // Everything live, or a random part of it. Results always count.
            RegMask live = AllRegs;
            if (v % 3 == 1) live &= rnd() | rnd();
            if (v % 3 == 2) live &= rnd();
            live |= def | gprBit(RSP);
            for (int i = 0; i < ins.info.operand_count_visible; ++i) {
                const ZydisDecodedOperand& o = ins.operands[i];
                if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                    const int id = registerId(o.reg.value);
                    live |= ZydisRegisterGetClass(o.reg.value) == ZYDIS_REGCLASS_GPR32 ||
                                    ZydisRegisterGetClass(o.reg.value) == ZYDIS_REGCLASS_GPR64
                                ? gprBit(id) : vecBits(id);
                }
            }
            if (v % 4 == 3) live &= ~AllFlags;

            uint8_t* translated = codeCursor;
            Assembler as(translated, translated + 2048, translated);
            if (!lower(as, ins, live, *constants)) {
                if (!r.unsupported++) std::printf("not translated: %s", disassemble(original, size_t(length)).c_str());
                continue;
            }
            codeCursor = as.cursor();
            const size_t translatedSize = as.size();
            codeCursor += emitExit(codeCursor);
            if (list) std::printf("%s   =>\n%s", disassemble(original, size_t(length)).c_str(), disassemble(translated, translatedSize).c_str());

            currentOriginal = original;
            currentOriginalSize = size_t(length);
            currentTranslation = translated;
            currentTranslationSize = translatedSize;

            const bool fma = ins.info.meta.isa_set == ZYDIS_ISA_SET_FMA;
            const Data kind = fma ? (e.w ? Data::Double : Data::Float)
                                  : e.name == "vcvtps2ph" ? Data::FloatToHalf : Data::Integer;
            for (int input = 0; input < kInputsPerVariant; ++input) {
                CpuState start;
                std::memset(&start, 0, sizeof start);
                for (int i = 0; i < 16; ++i) start.gpr[i] = interestingInt();
                fill(start.ymm[0], sizeof start.ymm, kind);
                fill(memoryBefore.data(), kArenaSize, kind);
                start.flags = 0x202 | (rnd() & 0x8D5);
                start.gpr[RSP] = uint64_t(arena + 0x2000 + rnd(16) * 16);

                // Let the memory operand point into the arena.
                bool invalidStackOperand = false;
                for (int i = 0; i < ins.info.operand_count_visible; ++i) {
                    const ZydisDecodedOperand& o = ins.operands[i];
                    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.base == ZYDIS_REGISTER_RIP) continue;
                    const bool vectorIndex = o.mem.type == ZYDIS_MEMOP_TYPE_VSIB;
                    if (vectorIndex) {
                        uint8_t* index = start.ymm[ZydisRegisterGetId(o.mem.index)];
                        const bool wide = e.opcode & 1;
                        for (int k = 0; k < 32; k += wide ? 8 : 4) {
                            const int64_t value = rnd(96) - 48;
                            std::memcpy(index + k, &value, wide ? 8 : 4);
                        }
                    } else if (o.mem.index != ZYDIS_REGISTER_NONE) {
                        start.gpr[ZydisRegisterGetId(o.mem.index)] = uint64_t(rnd(32));
                    }
                    if (o.mem.base == ZYDIS_REGISTER_NONE) continue;
                    if (o.mem.base == ZYDIS_REGISTER_RSP) {
                        // Windows code never uses memory below the stack pointer.
                        invalidStackOperand |= o.mem.disp.value < (vectorIndex ? 48 * o.mem.scale : 0);
                        invalidStackOperand |= ins.info.mnemonic == ZYDIS_MNEMONIC_VMOVNTDQA;  // may be unaligned
                        continue;
                    }
                    // Multiply-adds get aligned data: only "nice" floats have exact products,
                    // so that fused and separate rounding agree.
                    const int offset = rnd(3) || fma ? 0 : rnd(32);
                    uint64_t base = uint64_t(arena + 0x1000 + rnd(32) * 32 + offset);
                    if (ins.info.mnemonic == ZYDIS_MNEMONIC_VMOVNTDQA) {
                        const uint64_t index = o.mem.index == ZYDIS_REGISTER_NONE ? 0 : start.gpr[ZydisRegisterGetId(o.mem.index)];
                        const uint64_t rest = index * o.mem.scale + uint64_t(o.mem.disp.value);
                        base = ((base + rest) & ~31ull) - rest;
                    }
                    start.gpr[ZydisRegisterGetId(o.mem.base)] = base;
                }
                if (invalidStackOperand) continue;

                const auto digest = [&](CpuState& s) {
                    if (fma) {
                        canonicalizeNans(s.ymm[0], sizeof s.ymm, e.w != 0);
                        canonicalizeNans(arena, kArenaSize, e.w != 0);
                    }
                    uint64_t h = 0xCBF29CE484222325ull;
                    for (int i = 0; i < 16; ++i) {
                        if (live & gprBit(i)) h = hashBytes(h, &s.gpr[i], 8);
                        if (live & xmmBit(i)) h = hashBytes(h, s.ymm[i], 16);
                        if (live & ymmHighBit(i)) h = hashBytes(h, s.ymm[i] + 16, 16);
                    }
                    uint64_t f = 0;
                    if (live & FlagC) f |= 1;
                    if (live & FlagP) f |= 4;
                    if (live & FlagA) f |= 0x10;
                    if (live & FlagZ) f |= 0x40;
                    if (live & FlagS) f |= 0x80;
                    if (live & FlagO) f |= 0x800;
                    if (ins.info.cpu_flags) f &= ~uint64_t(ins.info.cpu_flags->undefined);
                    f &= s.flags;
                    h = hashBytes(h, &f, 8);
                    // Memory below the stack pointer may hold spilled registers.
                    const size_t stack = size_t(start.gpr[RSP] - uint64_t(arena));
                    h = hashBytes(h, arena, stack - 512);
                    return hashBytes(h, arena + stack, kArenaSize - stack);
                };

                uint64_t expected;
                CpuState originalState = start;
                if (runOriginal) {
                    std::memcpy(arena, memoryBefore.data(), kArenaSize);
                    runFragment(&originalState, original);
                    expected = digest(originalState);
                    std::memcpy(memoryOriginal.data(), arena, kArenaSize);
                    if (record) std::fwrite(&expected, 8, 1, record);
                } else {
                    if (recordIndex >= recorded.size()) { std::puts("the record does not match this program"); return 2; }
                    expected = recorded[recordIndex++];
                }
                CpuState translatedState = start;
                std::memcpy(arena, memoryBefore.data(), kArenaSize);
                runFragment(&translatedState, translated);
                const uint64_t actual = digest(translatedState);
                ++executions;
                ++r.run;
                if (actual != expected) {
                    ++r.failed;
                    ++failures;
                    if (shown[e.name]++ < 2) {
                        std::printf("FAILED (live %014llx)\n%s   =>\n%s", static_cast<unsigned long long>(live),
                                    disassemble(original, size_t(length)).c_str(), disassemble(translated, translatedSize).c_str());
                        if (runOriginal) {
                            for (int i = 0; i < 16; ++i)
                                if ((live & gprBit(i)) && originalState.gpr[i] != translatedState.gpr[i])
                                    std::printf("      gpr%d: in %016llx expected %016llx got %016llx\n", i,
                                                static_cast<unsigned long long>(start.gpr[i]),
                                                static_cast<unsigned long long>(originalState.gpr[i]),
                                                static_cast<unsigned long long>(translatedState.gpr[i]));
                            for (int i = 0; i < 16; ++i)
                                if (std::memcmp(originalState.ymm[i], translatedState.ymm[i], 32) != 0 && (live & vecBits(i))) {
                                    const auto print = [&](const char* label, const uint8_t* p) {
                                        std::printf("      ymm%d %-8s", i, label);
                                        for (int k = 31; k >= 0; --k) std::printf("%02x%s", p[k], k % 4 ? "" : " ");
                                        std::puts("");
                                    };
                                    print("in", start.ymm[i]);
                                    print("expected", originalState.ymm[i]);
                                    print("got", translatedState.ymm[i]);
                                }
                            std::printf("      flags: in %llx expected %llx got %llx\n", static_cast<unsigned long long>(start.flags),
                                        static_cast<unsigned long long>(originalState.flags),
                                        static_cast<unsigned long long>(translatedState.flags));
                            for (size_t k = 0; k < kArenaSize; ++k)
                                if (memoryOriginal[k] != arena[k]) { std::printf("      memory differs from offset %zx\n", k); break; }
                        }
                    }
                }
            }
        }
    }
    if (record) std::fclose(record);

    size_t mnemonics = 0;
    for (const auto& [name, r] : summary) {
        if (r.run) ++mnemonics;
        if (r.failed) std::printf("%-14s %zu of %zu failed\n", name.c_str(), r.failed, r.run);
    }
    std::printf("shard %d/%d: %zu executions, %zu instructions, %zu failures\n", shard, shards, executions, mnemonics, failures);
    return failures ? 1 : 0;
}
