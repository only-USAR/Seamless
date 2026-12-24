// Finds all instructions in the game's code section that this CPU does not have
// and prepares equivalent code for them.
//
//   scan      One pass over the raw bytes collects every address that might be a
//             branch target and every place that looks like a missing instruction.
//   decode    Functions with such places are disassembled completely.
//   analyse   Basic blocks and register liveness are computed, so that the
//             replacements know which registers they may use freely.
//   plan      Short replacements go where the original was. For the others, the
//             surrounding straight-line code (a "region") is moved elsewhere.
//   emit      Moved regions are written to the code pool. The original location
//             gets a jump to the new one.
//
// Nothing in the game's memory is changed here. The result is a list of patches.
#pragma once

#include <functional>
#include <vector>

#include "code_pool.h"
#include "decoder.h"
#include "lowering.h"
#include "pe_image.h"

namespace patch {

// New bytes for the game's code section.
struct Patch {
    uint32_t rva;
    uint8_t size;
    uint8_t bytes[15];
};

// Where the code for an original instruction is in the code pool.
struct Location {
    uint32_t rva;
    uint32_t offset;
};

struct Statistics {
    uint32_t functions = 0;      // functions with missing instructions
    uint32_t sites = 0;          // missing instructions in them
    uint32_t inPlace = 0;        // ... replaced where they are
    uint32_t moved = 0;          // ... moved to the code pool
    uint32_t regions = 0;        // jumps to the code pool
    uint32_t leftToHandler = 0;  // no room for a jump, handled when they fault
    uint32_t unsupported = 0;    // no translation exists
    uint32_t skipped = 0;        // functions that were not understood completely
};

// One instruction of a function that is being translated.
struct CodeInsn {
    RegMask use = 0, def = 0;
    RegMask liveOut = 0;       // registers whose value may be read afterwards
    uint32_t rva = 0;
    uint32_t target = 0;       // of a direct branch
    uint32_t block = 0;        // index of the basic block
    uint8_t length = 0;
    uint8_t ripField = 0;      // position of a displacement relative to RIP, or 0
    uint8_t condition = 0;     // of a conditional jump
    Flow flow = Flow::Next;
    bool missing = false;      // this CPU cannot execute it
    bool barrier = false;      // cannot be moved
    bool leader = false;       // may be reached by a jump
    bool switchJump = false;   // indirect jump inside the function
    bool inPlace = false;      // replaced where it is
    bool prolog = false;       // the layout of the stack frame may be different from here on

    uint32_t end() const { return rva + length; }
};

// Indexes of the first and last instruction (inclusive).
struct CodeBlock {
    uint32_t first, last;
};

// How the CPU gets from the original location to moved code.
enum class Entry : uint8_t {
    Jump,       // jmp
    NopJump,    // nop, jmp
    Call,       // call; the moved code drops the return address
    Fault       // no jump, only the fault handler leads there
};

struct Region {
    uint32_t first, last;
    Entry entry;
    uint8_t* stub;
};

struct CodeUnit {
    std::vector<CodeInsn> insns;
    std::vector<CodeBlock> blocks;
    std::vector<Region> regions;
    std::vector<uint32_t> tables;        // addresses of jump tables
    std::vector<uint32_t> tableTargets;
    RegMask written = 0;                 // registers this function overwrites itself
    uint32_t avx512 = 0;
    bool leaf = false;                   // found without a function table entry
    bool resumable = false;              // has a real exception handler
    bool strict = false;                 // may be entered at unknown places

    void clear();
    int find(uint32_t rva) const;        // instruction that starts at `rva`, or -1
};

class Translator {
public:
    Translator(const PeImage& image, const CpuFeatures& cpu, CodePool& pool);

    // Returns false when the code pool is too small.
    bool run();

    const std::vector<Patch>& patches() const { return patches_; }  // sorted by address
    // All moved instructions that this CPU does not have, sorted by address. The
    // fault handler needs this if one of them is reached on an unexpected path.
    const std::vector<Location>& translations() const { return translations_; }
    // Start of every moved block and of the parts of it that have a different stack
    // layout, sorted by offset. Each goes on until the next one starts.
    const std::vector<Location>& movedCode() const { return movedCode_; }
    const Statistics& statistics() const { return stats_; }
    const Constants& constants() const { return *constants_; }

    // A 32-bit branch displacement whose destination is not filled in yet.
    struct Exit {
        uint8_t* field;
        uint32_t target;
    };
    // Writes the code of a region. With `translate` off, the original instructions
    // are copied unchanged (the tests compare both versions).
    // The locations of the translations and of the code are added to the given lists.
    bool emitRegion(Assembler& as, const CodeUnit& unit, const Region& region, bool translate, uint32_t followedBy,
                    std::vector<Exit>& exits, std::vector<Location>* translations = nullptr, std::vector<Location>* code = nullptr) const;

    // Test hook, called for each translated function.
    std::function<void(const CodeUnit&)> observer;

private:
    // One bit for every byte of the code section.
    class AddressSet {
    public:
        void init(uint32_t begin, uint32_t end) { begin_ = begin; end_ = end; bits_.assign((end - begin + 63) / 64, 0); }
        void add(uint32_t rva) { if (rva >= begin_ && rva < end_) bits_[(rva - begin_) >> 6] |= 1ull << ((rva - begin_) & 63); }
        bool has(uint32_t rva) const { return rva >= begin_ && rva < end_ && (bits_[(rva - begin_) >> 6] >> ((rva - begin_) & 63) & 1); }
    private:
        uint32_t begin_ = 0, end_ = 0;
        std::vector<uint64_t> bits_;
    };

    void findMissingEncodings();
    void scan();
    bool translateFunction(int first, int last);
    bool translateGap(uint32_t begin, uint32_t end);
    bool decodeFunction(int first, int last);
    void decodeGap(uint32_t begin, uint32_t end);
    bool followCode(uint32_t entry, uint32_t begin, uint32_t end);
    void findJumpTables(uint32_t begin, uint32_t end);
    uint32_t jumpTableUsedBy(const uint8_t* opcode, uint32_t begin, uint32_t end) const;
    const Summary* decodeInstruction(uint32_t rva, uint32_t end, CodeInsn& out);

    bool analyse();
    bool buildBlocks();
    void computeLiveness();
    bool isFunctionStart(uint32_t rva) const;

    void planInPlace();
    void planRegions();
    void planRun(uint32_t first, uint32_t last, const CodeBlock& block);
    bool emit();

    const PeImage& image_;
    const CpuFeatures cpu_;
    CodePool& pool_;
    Constants* constants_ = nullptr;
    InstructionDecoder decoder_;
    SummaryCache summaries_;

    bool missingVex_[3][4][2][2][256] = {};  // [opcode map - 1][prefix][L][W][opcode]
    AddressSet branchTargets_;               // may be jumped to or called
    AddressSet addressTaken_;                // address is loaded by a LEA
    std::vector<uint32_t> candidates_;

    CodeUnit unit_;
    Instruction scratch_;
    std::vector<uint8_t> visited_;
    std::vector<CodeInsn> pending_;
    std::vector<Exit> exits_;

    std::vector<Patch> patches_;
    std::vector<Location> translations_;
    std::vector<Location> movedCode_;
    Statistics stats_;
};

}  // namespace patch
