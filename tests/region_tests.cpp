// Runs every piece of code that the translator moves, taken from the real game,
// and compares it with the original code.
//
// Each region is executed several times from random register and memory contents.
// Afterwards all registers and flags that are still needed, all memory and the
// place where the region continues have to be the same.
//
//     region_tests.exe <game.exe> --exact --record runs.bin
//         Works without AVX2: compares with a translation that treats every register
//         as needed. Results have to be identical.
//     sde -hsw -- region_tests.exe <game.exe> --replay runs.bin
//         Compares with the original code. Random values lead to memory faults, which
//         the emulator does not support; the record of the first step tells which runs
//         are free of them and which additional memory they need.
// Options: --cpu name      translate for another processor than Ivy Bridge (see common.h)
//          --shard i/n     only part of the functions (to use several processes)
//          --runs n        executions per region (default 8)
//          --from/--to     range of addresses (hexadecimal RVA)
//          --verbose n     print the code of the first n differences
//
// The original multiply-adds round once, the translated ones twice, and following
// calculations can amplify that. Regions with multiply-adds are therefore tested in
// two ways: a version that keeps the multiply-adds and translates everything else
// has to give identical results. The complete translation is compared, too, but its
// differences are only counted.

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "common.h"
#include "fragment.h"
#include "translator.h"

using namespace patch;

namespace {

constexpr size_t kArenaSize = 4u << 20;
constexpr size_t kBlockSize = 64u << 10;
constexpr size_t kPage = 4096;
constexpr int kArenas = 4;
constexpr size_t kMaxBlocks = 32;    // additional blocks of memory per run
constexpr uint32_t kAttempts = 400;  // to find a run without a memory fault
constexpr size_t kCodeSize = 256u << 20;

std::mt19937_64 rng;
uint64_t rnd() { return rng(); }
int rnd(int n) { return int(rng() % uint64_t(n)); }

double niceNumber() { return rnd(16) ? double(rnd(129) - 64) * 0.125 : 0.0; }

// ---------------------------------------------------------------------------
// Memory that the tested code may use. Written pages are found with the write
// watch feature of Windows, so that restoring it is cheap.
// ---------------------------------------------------------------------------

class Arena {
public:
    // Pointers lead to the middle of the arena. Their lower halves are small
    // numbers, so they also work as an index.
    uint64_t pointer() const { return uint64_t(begin()) + 0x10000 + uint64_t(rnd(0x800)) * 32; }
    uint8_t* begin() const { return blocks_.front().begin; }

    // Contents: 0 pointers, 1 doubles, 2 floats, 3 a mixture that also has small whole numbers.
    void init(int kind, uint64_t address) {
        if (!add(address, kArenaSize)) { std::puts("cannot allocate test memory"); std::exit(2); }
        Block& block = blocks_.front();
        for (size_t i = 0; i < kArenaSize; i += 8) {
            uint64_t v = 0;
            const int what = kind == 3 ? std::max(0, rnd(8) - 4) : kind;  // most of the mixture are pointers
            if (what == 0) {
                v = pointer();
            } else if (what == 3) {
                v = uint64_t(rnd(40));
            } else if (what == 1) {
                const double d = niceNumber();
                std::memcpy(&v, &d, 8);
            } else {
                const float f[2] = {float(niceNumber()), float(niceNumber())};
                std::memcpy(&v, f, 8);
            }
            std::memcpy(&block.pristine[i], &v, 8);
        }
        std::memcpy(block.begin, block.pristine.data(), kArenaSize);
        ResetWriteWatch(block.begin, kArenaSize);
    }

    // Random values often lead to addresses without memory, for example the sum of
    // two pointers. This creates some there, with contents like the rest.
    bool grow(uint64_t address) {
        if (address < 0x030000000000 || address >= 0x7F0000000000 || blocks_.size() > kMaxBlocks) return false;
        address &= ~uint64_t(kBlockSize - 1);
        if (!add(address, kBlockSize)) return false;
        Block& block = blocks_.back();
        std::memcpy(block.pristine.data(), &blocks_.front().pristine[address % kArenaSize], kBlockSize);
        std::memcpy(block.begin, block.pristine.data(), kBlockSize);
        ResetWriteWatch(block.begin, kBlockSize);
        return true;
    }

    std::vector<uint64_t> additions() const {
        std::vector<uint64_t> all;
        for (size_t i = 1; i < blocks_.size(); ++i) all.push_back(uint64_t(blocks_[i].begin));
        return all;
    }

    void shrink() {
        for (; blocks_.size() > 1; blocks_.pop_back()) VirtualFree(blocks_.back().begin, 0, MEM_RELEASE);
    }

    std::vector<uint8_t*> takeWrittenPages() const {
        void* pages[256];
        std::vector<uint8_t*> all;
        for (const Block& block : blocks_) {
            ULONG_PTR count = 256;
            while (count == 256) {
                DWORD granularity;
                GetWriteWatch(WRITE_WATCH_FLAG_RESET, block.begin, block.pristine.size(), pages, &count, &granularity);
                for (ULONG_PTR i = 0; i < count; ++i) all.push_back(static_cast<uint8_t*>(pages[i]));
            }
        }
        return all;
    }

    // Contents of a page before the run.
    const uint8_t* pristine(const uint8_t* page) const {
        for (const Block& block : blocks_)
            if (page >= block.begin && page < block.begin + block.pristine.size()) return &block.pristine[size_t(page - block.begin)];
        return nullptr;
    }

    void restore(const std::vector<uint8_t*>& pages) const {
        for (uint8_t* p : pages) std::memcpy(p, pristine(p), kPage);
        for (const Block& block : blocks_) ResetWriteWatch(block.begin, block.pristine.size());
    }

private:
    struct Block {
        uint8_t* begin;
        std::vector<uint8_t> pristine;
    };

    bool add(uint64_t address, size_t size) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(address), size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (p) blocks_.push_back({static_cast<uint8_t*>(p), std::vector<uint8_t>(size)});
        return p != nullptr;
    }

    std::vector<Block> blocks_;  // the first one is permanent
};

Arena arenas[kArenas];

// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------

volatile bool running;
volatile DWORD faultCode;
volatile uint32_t currentRegion;
Arena* growing;      // gets more memory when the code needs it
uint8_t* codeMemory;
uint8_t* codeCursor;
int32_t* exitTaken;  // written by the exit stubs

LONG WINAPI onFault(EXCEPTION_POINTERS* info) {
    if (!running) {
        std::printf("the test program failed with %08lx at %p after region %x\n", info->ExceptionRecord->ExceptionCode,
                    info->ExceptionRecord->ExceptionAddress, currentRegion);
        std::fflush(stdout);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (growing && info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        growing->grow(info->ExceptionRecord->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    faultCode = info->ExceptionRecord->ExceptionCode;
    info->ContextRecord->Rip = reinterpret_cast<DWORD64>(&fragmentExit);
    info->ContextRecord->EFlags &= ~0x500u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

struct Outcome {
    CpuState state;
    int32_t exit = -1;
    DWORD fault = 0;
    std::map<uint8_t*, std::vector<uint8_t>> pages;  // written memory
    std::vector<uint8_t> globals;
};

struct Global { uint8_t* address; size_t size; std::vector<uint8_t> before; };

Outcome execute(const uint8_t* code, const CpuState& start, const Arena& arena, const std::vector<Global>& globals) {
    Outcome o;
    o.state = start;
    *exitTaken = -1;
    faultCode = 0;
    // Thread-local variables of the game live in the arena, too.
    constexpr unsigned long kThreadLocalStorage = 0x58;  // offset in the TEB
    static uint64_t blocks[1088];
    for (uint64_t& block : blocks) block = uint64_t(arena.begin()) + 0x40000;
    const uint64_t saved = __readgsqword(kThreadLocalStorage);
    __writegsqword(kThreadLocalStorage, uint64_t(blocks));
    running = true;
    runFragment(&o.state, code);
    running = false;
    __writegsqword(kThreadLocalStorage, saved);
    o.fault = faultCode;
    o.exit = *exitTaken;
    const std::vector<uint8_t*> pages = arena.takeWrittenPages();
    for (uint8_t* p : pages) o.pages[p].assign(p, p + kPage);
    arena.restore(pages);
    for (const Global& g : globals) {
        o.globals.insert(o.globals.end(), g.address, g.address + g.size);
        std::memcpy(g.address, g.before.data(), g.size);
    }
    return o;
}

// Emits a region followed by one stub per exit. Returns its address.
const uint8_t* build(const Translator& translator, const CodeUnit& unit, const Region& region, bool translate, size_t* size) {
    if (size_t(codeMemory + kCodeSize - codeCursor) < (1u << 20)) { std::puts("out of code memory"); std::exit(2); }
    uint8_t* const begin = codeCursor;
    Assembler as(begin, begin + (1u << 20), begin);
    std::vector<Translator::Exit> exits;
    if (!translator.emitRegion(as, unit, region, translate, 0, exits)) return nullptr;
    codeCursor = as.cursor();
    *size = as.size();
    std::vector<uint32_t> targets;
    for (const auto& e : exits) targets.push_back(e.target);
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    for (size_t t = 0; t < targets.size(); ++t) {
        uint8_t* stub = codeCursor;
        const int32_t toSlot = int32_t(reinterpret_cast<uint8_t*>(exitTaken) - (stub + 10)), index = int32_t(t);
        stub[0] = 0xC7;  // mov dword ptr [exitTaken], index
        stub[1] = 0x05;
        std::memcpy(stub + 2, &toSlot, 4);
        std::memcpy(stub + 6, &index, 4);
        codeCursor += 10;
        codeCursor += emitExit(codeCursor);
        for (const auto& e : exits) {
            if (e.target != targets[t]) continue;
            const int32_t d = int32_t(stub - (e.field + 4));
            std::memcpy(e.field, &d, 4);
        }
    }
    codeCursor = reinterpret_cast<uint8_t*>((uint64_t(codeCursor) + 15) & ~15ull);
    return begin;
}

// ---------------------------------------------------------------------------
// Comparison
// ---------------------------------------------------------------------------

enum class Match { Equal, Rounding, Different };

template <class T> bool closeEnough(const uint8_t* a, const uint8_t* b, double tolerance) {
    for (int i = 0; i < 8; i += int(sizeof(T))) {
        T x, y;
        std::memcpy(&x, a + i, sizeof(T));
        std::memcpy(&y, b + i, sizeof(T));
        if (std::memcmp(&x, &y, sizeof(T)) == 0 || (std::isnan(x) && std::isnan(y))) continue;
        const double scale = std::max(std::max(std::fabs(double(x)), std::fabs(double(y))), 1e-30);
        if (!(std::fabs(double(x) - double(y)) <= tolerance * std::max(scale, 1.0))) return false;
    }
    return true;
}

Match compareBytes(const uint8_t* a, const uint8_t* b, size_t n) {
    if (std::memcmp(a, b, n) == 0) return Match::Equal;
    for (size_t i = 0; i + 8 <= n; i += 8)
        if (std::memcmp(a + i, b + i, 8) != 0 && !closeEnough<double>(a + i, b + i, 1e-9) && !closeEnough<float>(a + i, b + i, 1e-3))
            return Match::Different;
    return Match::Rounding;
}

Match compare(const Outcome& a, const Outcome& b, const Arena& arena, RegMask live, uint64_t startRsp, std::string* why) {
    Match result = Match::Equal;
    const auto note = [&](Match m, const std::string& what) {
        if (m != Match::Equal && why) *why += what + (m == Match::Rounding ? "(rounding) " : " ");
        result = std::max(result, m);
    };
    if (a.exit != b.exit) note(Match::Different, "exit");
    for (int i = 0; i < 16; ++i) {
        if ((live & gprBit(i)) && a.state.gpr[i] != b.state.gpr[i]) note(Match::Different, "gpr" + std::to_string(i));
        if (live & xmmBit(i)) note(compareBytes(a.state.ymm[i], b.state.ymm[i], 16), "xmm" + std::to_string(i));
        if (live & ymmHighBit(i)) note(compareBytes(a.state.ymm[i] + 16, b.state.ymm[i] + 16, 16), "ymm" + std::to_string(i));
    }
    uint64_t flags = 0;
    const RegMask names[] = {FlagC, FlagP, FlagA, FlagZ, FlagS, FlagO};
    const uint64_t bits[] = {1, 4, 0x10, 0x40, 0x80, 0x800};
    for (int i = 0; i < 6; ++i) if (live & names[i]) flags |= bits[i];
    if ((a.state.flags ^ b.state.flags) & flags) note(Match::Different, "flags");
    if (!a.globals.empty()) note(compareBytes(a.globals.data(), b.globals.data(), a.globals.size()), "globals");

    // Below the stack pointer there may be leftovers of saved registers.
    const uint64_t deadBegin = std::min(startRsp, a.state.gpr[RSP]) - 1024, deadEnd = std::max(startRsp, a.state.gpr[RSP]);
    std::map<uint8_t*, int> pages;
    for (const auto& p : a.pages) pages[p.first] |= 1;
    for (const auto& p : b.pages) pages[p.first] |= 2;
    for (const auto& [page, who] : pages) {
        const uint8_t* before = arena.pristine(page);
        const uint8_t* pa = who & 1 ? a.pages.at(page).data() : before;
        const uint8_t* pb = who & 2 ? b.pages.at(page).data() : before;
        for (size_t i = 0; i < kPage; i += 8) {
            const uint64_t address = uint64_t(page) + i;
            if (address + 8 > deadBegin && address < deadEnd) continue;
            if (std::memcmp(pa + i, pb + i, 8) != 0) {
                char where[32];
                std::snprintf(where, sizeof where, "memory+%zx", size_t(address - uint64_t(arena.begin())));
                note(compareBytes(pa + i, pb + i, 8), where);
            }
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Preparing a run
// ---------------------------------------------------------------------------

struct Roles {
    RegMask pointers = 0, indexes = 0, stack = 0;
    uint64_t offsets[16] = {};    // added to pointers, so that memory accesses are aligned
    bool unusable = false;
    std::vector<Global> globals;        // written through RIP-relative addresses
    std::vector<uint64_t*> variables;   // read, but empty in the file
};

// These cause a memory fault if the address is not a multiple of the operand size.
bool needsAlignment(ZydisMnemonic m) {
    switch (m) {
        case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_VMOVAPS: case ZYDIS_MNEMONIC_VMOVAPD: case ZYDIS_MNEMONIC_VMOVDQA:
        case ZYDIS_MNEMONIC_VMOVNTPS: case ZYDIS_MNEMONIC_VMOVNTPD: case ZYDIS_MNEMONIC_VMOVNTDQ: return true;
        default: return false;
    }
}

// Derives from the code what the registers have to contain at the beginning, so that
// most memory accesses find memory.
Roles findRoles(const PeImage& image, const CodeUnit& unit, const Region& region) {
    static InstructionDecoder decoder;
    static Instruction ins;
    struct Value { int from; int64_t distance; };  // an initial register with something added, or -1
    Value values[16];
    for (int i = 0; i < 16; ++i) values[i] = {i, 0};
    const auto valueOf = [&](ZydisRegister r) { return ZydisRegisterGetClass(r) == ZYDIS_REGCLASS_GPR64 ? values[registerId(r)] : Value{-1, 0}; };

    Roles roles;
    RegMask offsetKnown = 0;
    for (uint32_t i = region.first; i <= region.last; ++i) {
        const CodeInsn& insn = unit.insns[i];
        const uint8_t* p = image.base + insn.rva;
        decoder.decode(p, p + insn.length, ins);
        const ZydisDecodedOperand& target = ins.operands[0];
        const ZydisDecodedOperand& source = ins.operands[1];
        for (int k = 0; k < ins.info.operand_count; ++k) {
            const ZydisDecodedOperand& o = ins.operands[k];
            if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.type == ZYDIS_MEMOP_TYPE_AGEN) continue;  // LEA only calculates
            if (o.mem.base == ZYDIS_REGISTER_RIP) {
                auto* address = const_cast<uint8_t*>(ripTarget(ins));
                const size_t size = o.size / 8;
                MEMORY_BASIC_INFORMATION memory;
                if (address < image.base || address + size > image.base + image.size) continue;
                if (!VirtualQuery(address, &memory, sizeof memory) || memory.Protect != PAGE_READWRITE) continue;
                if (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) roles.globals.push_back({address, size, {}});
                auto* variable = reinterpret_cast<uint64_t*>(address);
                if ((o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) && size == 8 && *variable == 0) roles.variables.push_back(variable);
                continue;
            }
            const Value base = valueOf(o.mem.base), index = valueOf(o.mem.index);
            if (index.from >= 0) roles.indexes |= gprBit(index.from);
            if (base.from < 0) continue;
            roles.pointers |= gprBit(base.from);
            // Frame pointers often have an odd distance to the data, as in [rbp-57h].
            if (o.size >= 64 && (needsAlignment(ins.info.mnemonic) || !(offsetKnown & gprBit(base.from)))) {
                roles.offsets[base.from] = uint64_t(-(o.mem.disp.value + base.distance)) & (std::min<uint64_t>(o.size / 8, 32) - 1);
                offsetKnown |= gprBit(base.from);
            }
        }

        Value result = {-1, 0};
        const int64_t number = source.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? source.imm.value.s : 0;
        switch (ins.info.mnemonic) {
            case ZYDIS_MNEMONIC_MOV: if (source.type == ZYDIS_OPERAND_TYPE_REGISTER) result = valueOf(source.reg.value); break;
            case ZYDIS_MNEMONIC_LEA:
                if (source.mem.index == ZYDIS_REGISTER_NONE) result = valueOf(source.mem.base);
                result.distance += source.mem.disp.value;
                break;
            case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC:
                if (target.type == ZYDIS_OPERAND_TYPE_REGISTER) result = valueOf(target.reg.value);
                result.distance += ins.info.mnemonic == ZYDIS_MNEMONIC_ADD ? number : ins.info.mnemonic == ZYDIS_MNEMONIC_SUB ? -number
                                   : ins.info.mnemonic == ZYDIS_MNEMONIC_INC ? 1 : -1;
                break;
            default: break;
        }
        if ((insn.def & gprBit(RSP)) && (ins.info.mnemonic == ZYDIS_MNEMONIC_MOV || ins.info.mnemonic == ZYDIS_MNEMONIC_LEA)) {
            if (result.from >= 0) roles.stack |= gprBit(result.from);
            else if (source.type == ZYDIS_OPERAND_TYPE_MEMORY && ins.info.mnemonic == ZYDIS_MNEMONIC_MOV) roles.unusable = true;
        }
        for (int r = 0; r < 16; ++r)
            if (insn.def & gprBit(r)) values[r] = {-1, 0};
        if (target.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(target.reg.value) == ZYDIS_REGCLASS_GPR64 &&
            (target.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE))
            values[registerId(target.reg.value)] = result;
    }
    roles.indexes &= ~roles.pointers;
    return roles;
}

// Vector registers contain pointers (kind 0), doubles (odd numbers) or floats.
CpuState randomState(const Roles& roles, const Arena& arena, int kind) {
    CpuState s;
    std::memset(&s, 0, sizeof s);
    for (int i = 0; i < 16; ++i) {
        if (roles.pointers & gprBit(i)) s.gpr[i] = arena.pointer() + roles.offsets[i];
        else if (roles.indexes & gprBit(i)) s.gpr[i] = rnd(4) ? uint64_t(rnd(40)) : arena.pointer();
        else if (rnd(3) == 0) s.gpr[i] = arena.pointer();
        else s.gpr[i] = rnd(3) ? uint64_t(rnd(100)) : rnd() >> rnd(64);
        for (int k = 0; k < 32; k += 8) {
            const double d = niceNumber();
            const float f[2] = {float(niceNumber()), float(niceNumber())};
            const uint64_t p = arena.pointer();
            std::memcpy(s.ymm[i] + k, kind == 0 ? static_cast<const void*>(&p) : kind & 1 ? static_cast<const void*>(&d) : f, 8);
        }
    }
    // Out of reach of the other pointers. A register that RSP is restored from
    // points to the other end of the stack frame.
    s.gpr[RSP] = uint64_t(arena.begin()) + 0x3C0000 + uint64_t(rnd(8)) * 32 + (rnd(4) ? 0 : 8);
    for (int i = 0; i < 16; ++i)
        if (i != RSP && (roles.stack & gprBit(i))) s.gpr[i] = s.gpr[RSP] + 0x2000 + uint64_t(rnd(8)) * 32;
    s.flags = 0x202 | (rnd() & 0x8D5);
    return s;
}

// Numbers of the runs without a memory fault, with the additional memory they need.
struct Run {
    uint64_t number;
    std::vector<uint64_t> blocks;
};

void writeRuns(FILE* f, uint64_t rva, const std::vector<Run>& runs) {
    std::vector<uint64_t> data = {rva, runs.size()};
    for (const Run& run : runs) {
        data.push_back(run.number);
        data.push_back(run.blocks.size());
        data.insert(data.end(), run.blocks.begin(), run.blocks.end());
    }
    std::fwrite(data.data(), 8, data.size(), f);
}

std::vector<Run> readRuns(FILE* f, uint64_t rva) {
    const auto next = [f] {
        uint64_t v;
        if (std::fread(&v, 8, 1, f) == 1) return v;
        std::puts("the record is incomplete");
        std::exit(2);
    };
    if (next() != rva) {
        std::puts("the record belongs to other options or another version");
        std::exit(2);
    }
    const uint64_t count = next();
    std::vector<Run> runs(count);
    for (Run& run : runs) {
        run.number = next();
        run.blocks.resize(next());
        for (uint64_t& block : run.blocks) block = next();
    }
    return runs;
}

struct Totals {
    uint64_t regions = 0, untestable = 0, completed = 0, runs = 0, faults = 0, differences = 0;
    uint64_t multiplyAdds = 0, rounding = 0, amplified = 0;  // runs with multiply-adds, by result
    std::vector<uint32_t> suspicious, neverCompleted;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::puts("usage: region_tests <game.exe> [--exact] [--record|--replay file] [--cpu name] [--shard i/n] [--runs n] "
                  "[--from rva] [--to rva] [--verbose n]");
        return 2;
    }
    int shard = 0, shards = 1, runs = 8, verbose = 3;
    bool exact = false;
    FILE* record = nullptr;
    FILE* replay = nullptr;
    uint32_t from = 0, to = ~0u;
    CpuFeatures cpu = cpuNamed(L"ivybridge");
    for (int i = 2; i < argc; ++i) {
        const std::wstring a = argv[i];
        const wchar_t* value = i + 1 < argc ? argv[i + 1] : L"";
        if (a == L"--exact") { exact = true; continue; }
        ++i;
        if (a == L"--cpu") cpu = cpuNamed(value);
        else if (a == L"--shard") std::swscanf(value, L"%d/%d", &shard, &shards);
        else if (a == L"--runs") runs = _wtoi(value);
        else if (a == L"--from") from = uint32_t(std::wcstoul(value, nullptr, 16));
        else if (a == L"--to") to = uint32_t(std::wcstoul(value, nullptr, 16));
        else if (a == L"--verbose") verbose = _wtoi(value);
        else if (a == L"--record") record = _wfopen(value, L"wb");
        else if (a == L"--replay") replay = _wfopen(value, L"rb");
        else { std::puts("unknown option"); return 2; }
    }
    if (!exact && !CpuFeatures::detect().complete()) {
        std::puts("This CPU cannot run the original code. Use 'sde -hsw --' or --exact.");
        return 2;
    }

    PeImage image;
    uint8_t* base = loadImage(argv[1]);
    if (!base || !PeImage::open(base, image)) { std::puts("cannot load the executable"); return 2; }
    CodePool pool;
    if (!pool.reserve(image.base, image.size, 256u << 20)) { std::puts("cannot reserve memory"); return 2; }
    codeMemory = image.base + ((image.size + 0xFFFFull) & ~0xFFFFull);
    codeMemory = static_cast<uint8_t*>(VirtualAlloc(codeMemory, kCodeSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!codeMemory) { std::printf("cannot allocate code memory (error %lu)\n", GetLastError()); return 2; }
    exitTaken = reinterpret_cast<int32_t*>(codeMemory);
    codeCursor = codeMemory + kPage;
    // The code computes with these addresses. Irregular numbers make sure that a
    // result does not point into another arena by coincidence.
    const uint64_t addresses[kArenas] = {0x040000000000, 0x044F00000000, 0x04A700000000, 0x051500000000};
    for (int i = 0; i < kArenas; ++i) arenas[i].init(i, addresses[i]);
    AddVectoredExceptionHandler(1, onFault);

    Translator translator(image, cpu, pool);
    Totals totals;
    size_t functionIndex = 0;
    // Has the other processor instructions that this computer lacks?
    const CpuFeatures own = CpuFeatures::detect();
    const bool lacksMore = (cpu.fma && !own.fma) || (cpu.bmi1 && !own.bmi1) || (cpu.lzcnt && !own.lzcnt) || (cpu.f16c && !own.f16c);

    const auto testRegion = [&](const CodeUnit& unit, const CodeUnit& reference, const CodeUnit& fused, Region region) {
        // The end of a function leads to an unknown place; leave it out.
        const Flow lastFlow = unit.insns[region.last].flow;
        if (lastFlow == Flow::Return || lastFlow == Flow::IndirectJump || lastFlow == Flow::Stop) {
            if (region.last == region.first) { ++totals.untestable; return; }
            --region.last;
        }
        bool multiplyAdds = false;
        for (uint32_t i = region.first; i <= region.last; ++i) multiplyAdds |= !exact && unit.insns[i].missing != fused.insns[i].missing;
        size_t originalSize = 0, translatedSize = 0, completeSize = 0;
        const uint8_t* original = build(translator, reference, region, exact, &originalSize);
        const uint8_t* translated = build(translator, fused, region, true, &translatedSize);
        const uint8_t* complete = multiplyAdds ? build(translator, unit, region, true, &completeSize) : translated;
        const uint32_t rva = unit.insns[region.first].rva;
        if (!original || !translated || !complete) {
            if (!lacksMore) { std::puts("cannot build a region"); std::exit(1); }
            // The other processor has an instruction for which there is no replacement.
            ++totals.untestable;
            if (record) writeRuns(record, rva, {});
            return;
        }
        Roles roles = findRoles(image, unit, region);
        if (roles.unusable) { ++totals.untestable; return; }
        const RegMask live = unit.insns[region.last].liveOut;

        ++totals.regions;
        currentRegion = rva;
        int good = 0, bad = 0;
        std::string why;
        const auto tryRun = [&](Run& run) {  // returns false after a memory fault
            rng.seed(uint64_t(rva) << 10 | run.number);
            Arena& arena = arenas[run.number % kArenas];
            for (uint64_t block : run.blocks)
                if (!arena.grow(block)) { std::puts("cannot allocate the recorded memory"); std::exit(2); }
            const CpuState start = randomState(roles, arena, int(run.number % 8));
            for (uint64_t* variable : roles.variables) *variable = rnd(4) ? arena.pointer() : 1ull << rnd(6);
            for (Global& g : roles.globals) g.before.assign(g.address, g.address + g.size);
            if (!replay) {
                // Finds out which memory is needed. The results of this run are of no use,
                // because Windows leaves traces on the stack when it reports a fault.
                growing = &arena;
                execute(original, start, arena, roles.globals);
                growing = nullptr;
            }
            const Outcome a = execute(original, start, arena, roles.globals);
            const Outcome b = execute(translated, start, arena, roles.globals);
            ++totals.runs;
            totals.faults += a.fault && b.fault;
            if (!a.fault || !b.fault) {
                std::string reason;
                const Match m = a.fault || b.fault ? Match::Different : compare(a, b, arena, live, start.gpr[RSP], &reason);
                if (a.fault || b.fault) reason = a.fault ? "only the original faults" : "only the translation faults";
                totals.differences += m != Match::Equal;
                if (m != Match::Equal) { ++bad; if (why.empty()) why = reason; } else { ++good; }
            }
            if (multiplyAdds && !a.fault) {
                const Outcome c = execute(complete, start, arena, roles.globals);
                const Match rounded = c.fault ? Match::Different : compare(a, c, arena, live, start.gpr[RSP], nullptr);
                ++totals.multiplyAdds;
                totals.rounding += rounded == Match::Rounding;
                totals.amplified += rounded == Match::Different;
            }
            for (uint64_t* variable : roles.variables) *variable = 0;
            run.blocks = arena.additions();
            arena.shrink();
            return !a.fault && !b.fault;
        };
        if (replay) {
            for (Run& run : readRuns(replay, rva))
                if (good + bad < runs) tryRun(run);
        } else {
            std::vector<Run> usable;
            for (uint32_t i = 0; good + bad < runs && i < (good + bad ? 32 : kAttempts); ++i) {
                Run run = {i, {}};
                if (tryRun(run)) usable.push_back(run);
            }
            if (record) writeRuns(record, rva, usable);
        }
        if (good + bad == 0) totals.neverCompleted.push_back(rva); else ++totals.completed;
        if (bad > 0) {
            if (int(totals.suspicious.size()) < verbose) {
                std::printf("DIFFERENT at %x: %d of %d runs (%s)\n%s   =>\n%s", rva, bad, good + bad, why.c_str(),
                            disassemble(original, originalSize, 60).c_str(), disassemble(translated, translatedSize, 90).c_str());
            }
            totals.suspicious.push_back(rva);
        }
    };

    CodeUnit reference, fused;
    static Instruction ins;
    const InstructionDecoder decoder;
    translator.observer = [&](const CodeUnit& unit) {
        if (int(functionIndex++ % size_t(shards)) != shard) return;
        if (unit.insns.front().rva < from || unit.insns.front().rva >= to) return;
        reference.insns = unit.insns;
        fused.insns = unit.insns;
        for (size_t i = 0; i < unit.insns.size(); ++i) {
            const uint8_t* p = image.base + unit.insns[i].rva;
            if (exact) {
                reference.insns[i].liveOut = AllRegs;
                // Both versions run on this computer, which may have less than the other processor.
                if (!lacksMore || unit.insns[i].missing || !decoder.decode(p, p + unit.insns[i].length, ins) || !isMissing(ins.info, own)) continue;
                reference.insns[i].missing = fused.insns[i].missing = true;
            } else if (unit.insns[i].missing && decoder.decode(p, p + unit.insns[i].length, ins) && ins.info.meta.isa_ext == ZYDIS_ISA_EXT_FMA) {
                fused.insns[i].missing = false;
            }
        }
        size_t next = 0;
        for (uint32_t i = 0; i < unit.insns.size(); ++i) {
            while (next < unit.regions.size() && unit.regions[next].last < i) ++next;
            const bool inRegion = next < unit.regions.size() && unit.regions[next].first <= i;
            if (inRegion && unit.regions[next].first == i) testRegion(unit, reference, fused, unit.regions[next]);
            else if (!inRegion && unit.insns[i].inPlace) testRegion(unit, reference, fused, {i, i, Entry::Jump, nullptr});
        }
    };
    if (!translator.run()) { std::puts("translation failed"); return 1; }
    if (record) std::fclose(record);

    std::printf("regions %llu (and %llu that cannot be tested), executed completely %llu, runs %llu (%llu with a memory fault in both versions), "
                "differences %llu, suspicious regions %zu, runs with multiply-adds %llu (%llu rounded differently, %llu amplified)\n",
                static_cast<unsigned long long>(totals.regions), static_cast<unsigned long long>(totals.untestable),
                static_cast<unsigned long long>(totals.completed),
                static_cast<unsigned long long>(totals.runs), static_cast<unsigned long long>(totals.faults),
                static_cast<unsigned long long>(totals.differences), totals.suspicious.size(),
                static_cast<unsigned long long>(totals.multiplyAdds), static_cast<unsigned long long>(totals.rounding),
                static_cast<unsigned long long>(totals.amplified));
    const auto list = [](const char* title, const std::vector<uint32_t>& all) {
        if (all.empty()) return;
        std::printf("%s:", title);
        for (size_t i = 0; i < all.size() && i < 40; ++i) std::printf(" %x", all[i]);
        std::puts(all.size() > 40 ? " ..." : "");
    };
    list("suspicious", totals.suspicious);
    list("never completed", totals.neverCompleted);
    return totals.suspicious.empty() ? 0 : 1;
}
