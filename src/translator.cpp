#include "translator.h"

#include <emmintrin.h>
#include <intrin.h>

#include <algorithm>
#include <cstring>

namespace patch {
namespace {

constexpr uint32_t kJumpSize = 5;  // jmp rel32
constexpr size_t kMaxTranslation = 512;

uint32_t read32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// Fills a gap with as few instructions as possible.
void writeNops(uint8_t* p, size_t n) {
    static const uint8_t nops[9][9] = {
        {0x90},
        {0x66, 0x90},
        {0x0F, 0x1F, 0x00},
        {0x0F, 0x1F, 0x40, 0x00},
        {0x0F, 0x1F, 0x44, 0x00, 0x00},
        {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00},
        {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00},
        {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
        {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
    while (n) {
        const size_t k = std::min<size_t>(n, 9);
        std::memcpy(p, nops[k - 1], k);
        p += k;
        n -= k;
    }
}

// Old CPUs do not reject TZCNT and LZCNT. They run them as BSF and BSR, which
// give different results.
bool executesSilently(const Instruction& ins) {
    return ins.info.mnemonic == ZYDIS_MNEMONIC_TZCNT || ins.info.mnemonic == ZYDIS_MNEMONIC_LZCNT;
}

// Moves an instruction; only the distance to RIP-relative data has to change.
void copyInstruction(Assembler& as, const CodeInsn& insn, const uint8_t* address) {
    if (!insn.ripField) {
        as.bytes(address, insn.length);
        return;
    }
    const uint8_t* field = address + insn.ripField;
    const int rest = insn.length - insn.ripField - 4;
    as.bytes(address, insn.ripField);
    as.rel32(address + insn.length + int32_t(read32(field)), rest);
    as.bytes(field + 4, size_t(rest));
}

}  // namespace

void CodeUnit::clear() {
    insns.clear();
    blocks.clear();
    regions.clear();
    tables.clear();
    tableTargets.clear();
    written = 0;
    avx512 = 0;
    leaf = resumable = strict = false;
}

int CodeUnit::find(uint32_t rva) const {
    const auto it = std::lower_bound(insns.begin(), insns.end(), rva, [](const CodeInsn& i, uint32_t v) { return i.rva < v; });
    return it != insns.end() && it->rva == rva ? int(it - insns.begin()) : -1;
}

Translator::Translator(const PeImage& image, const CpuFeatures& cpu, CodePool& pool) : image_(image), cpu_(cpu), pool_(pool), summaries_(cpu) {}

bool Translator::run() {
    if (!pool_.ensure(sizeof(Constants))) return false;
    constants_ = reinterpret_cast<Constants*>(pool_.cursor());
    constants_->init();
    pool_.advance(pool_.cursor() + sizeof(Constants));

    findMissingEncodings();
    scan();

    for (size_t c = 0; c < candidates_.size();) {
        const int index = image_.findFunction(candidates_[c]);
        uint32_t end;
        if (index >= 0) {
            int first = index, last = index;
            while (image_.isContinuation(first)) --first;
            while (uint32_t(last + 1) < image_.functionCount && image_.isContinuation(last + 1)) ++last;
            end = image_.functions[last].EndAddress;
            if (!translateFunction(first, last)) return false;
        } else {
            // Leaf functions have no function table entry; they are in between.
            const RUNTIME_FUNCTION* all = image_.functions;
            const RUNTIME_FUNCTION* next = std::upper_bound(all, all + image_.functionCount, candidates_[c],
                                                            [](uint32_t v, const RUNTIME_FUNCTION& f) { return v < f.BeginAddress; });
            const uint32_t begin = next == all ? image_.textBegin : next[-1].EndAddress;
            end = next == all + image_.functionCount ? image_.textEnd : next->BeginAddress;
            if (!translateGap(begin, end)) return false;
        }
        while (c < candidates_.size() && candidates_[c] < end) ++c;
    }

    std::sort(patches_.begin(), patches_.end(), [](const Patch& a, const Patch& b) { return a.rva < b.rva; });
    std::sort(translations_.begin(), translations_.end(), [](const Location& a, const Location& b) { return a.rva < b.rva; });
    return true;
}

// ---------------------------------------------------------------------------
// Scan
// ---------------------------------------------------------------------------

// Asks the disassembler which VEX opcodes are missing, so that the raw scan and
// isMissing() always agree.
void Translator::findMissingEncodings() {
    Instruction& ins = scratch_;
    for (int map = 1; map <= 3; ++map)
        for (int bits = 0; bits < 16; ++bits)
            for (int opcode = 0; opcode < 256; ++opcode) {
                const int pp = bits & 3, l = bits >> 2 & 1, w = bits >> 3;
                bool& missing = missingVex_[map - 1][pp][l][w][opcode];
                const bool group = (map == 1 && opcode >= 0x71 && opcode <= 0x73) || (map == 2 && opcode == 0xF3);
                for (int variant = 0; variant < 4 * (group ? 8 : 1) && !missing; ++variant) {
                    const int extension = variant >> 2;
                    const bool memory = variant & 1;
                    const int vvvv = variant & 2 ? 15 : 5;
                    const bool gather = map == 2 && opcode >= 0x90 && opcode <= 0x93;
                    const uint8_t code[16] = {0xC4, uint8_t(0xE0 | map), uint8_t(w << 7 | vvvv << 3 | l << 2 | pp), uint8_t(opcode),
                                              uint8_t((memory ? 0 : 0xC0) | extension << 3 | (gather ? 0x14 : 0x01)), 0x08};
                    missing = decoder_.decode(code, code + sizeof code, ins) && isMissing(ins.info, cpu_);
                }
            }
}

void Translator::scan() {
    branchTargets_.init(image_.textBegin, image_.textEnd);
    addressTaken_.init(image_.textBegin, image_.textEnd);
    candidates_.reserve(1 << 19);

    const uint8_t* text = image_.base + image_.textBegin;
    const uint32_t size = image_.textEnd - image_.textBegin;
    if (size < 64) return;
    const auto relative = [&](uint32_t i) { return image_.textBegin + i + 4 + read32(text + i); };  // of a rel32 at offset i
    const auto candidate = [&](uint32_t i) {
        const uint32_t rva = image_.textBegin + i;
        if (candidates_.empty() || candidates_.back() < rva) candidates_.push_back(rva);
    };

    const auto examine = [&](uint32_t i) {
        const uint8_t* p = text + i;
        switch (p[0]) {
            case 0xE8:  // call rel32
            case 0xE9:  // jmp rel32
                branchTargets_.add(relative(i + 1));
                break;
            case 0x0F:
                if ((p[1] & 0xF0) == 0x80) branchTargets_.add(relative(i + 2));  // jcc rel32
                if (p[1] == 0x38 && (p[2] == 0xF0 || p[2] == 0xF1)) candidate(i);  // movbe
                if (p[1] == 0xBC || p[1] == 0xBD) {                                // tzcnt, lzcnt
                    if (p[-1] == 0xF3 || ((p[-1] & 0xF0) == 0x40 && p[-2] == 0xF3)) candidate(i);
                }
                break;
            case 0x8D:  // lea reg, [rip+disp32]
                if ((p[1] & 0xC7) == 0x05) addressTaken_.add(relative(i + 2));
                break;
            case 0xC5:
                if (missingVex_[0][p[1] & 3][p[1] >> 2 & 1][0][p[2]]) candidate(i);
                break;
            case 0xC4: {
                const int map = p[1] & 31;
                if (map >= 1 && map <= 3 && missingVex_[map - 1][p[2] & 3][p[2] >> 2 & 1][p[2] >> 7][p[3]]) candidate(i);
                break;
            }
            default: break;
        }
    };

    const auto all = [](int value) { return _mm_set1_epi8(static_cast<char>(value)); };
    const __m128i even = all(0xFE), call = all(0xE8), vex = all(0xC4), twoByte = all(0x0F), lea = all(0x8D);
    const uint32_t limit = size - 32;
    for (uint32_t i = 16; i < limit; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(text + i));
        const __m128i pairs = _mm_and_si128(v, even);
        const __m128i hits = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(pairs, call), _mm_cmpeq_epi8(pairs, vex)),
                                          _mm_or_si128(_mm_cmpeq_epi8(v, twoByte), _mm_cmpeq_epi8(v, lea)));
        unsigned long mask = unsigned(_mm_movemask_epi8(hits)), bit;
        while (_BitScanForward(&bit, mask)) {
            mask &= mask - 1;
            examine(i + bit);
        }
    }

    // Function pointers in tables, for example virtual functions.
    image_.forEachPointer([&](uint32_t rva) {
        if (rva + 8 > image_.size) return;
        const uint64_t offset = image_.at<uint64_t>(rva) - uint64_t(image_.base);
        if (offset < image_.size) branchTargets_.add(uint32_t(offset));
    });
}

// ---------------------------------------------------------------------------
// Decode
// ---------------------------------------------------------------------------

// Returns nullptr if there is no valid instruction.
const Summary* Translator::decodeInstruction(uint32_t rva, uint32_t end, CodeInsn& out) {
    const uint8_t* p = image_.base + rva;
    const Summary* s = summaries_.find(p, image_.base + end);
    if (!s) return nullptr;
    out = CodeInsn();
    out.use = s->use;
    out.def = s->def;
    out.rva = rva;
    out.length = s->length;
    out.ripField = s->ripField;
    out.condition = s->condition;
    out.flow = s->flow;
    out.missing = s->missing;
    out.barrier = s->barrier;
    out.switchJump = s->switchJump;
    unit_.avx512 += s->avx512;
    if (s->branchField) {
        const uint8_t* field = p + s->branchField;
        const int64_t distance = s->length - s->branchField == 1 ? int8_t(*field) : int32_t(read32(field));
        const int64_t target = int64_t(rva) + s->length + distance;
        if (target < image_.textBegin || target >= int64_t(image_.size)) return nullptr;
        out.target = uint32_t(target);
    }
    return s;
}

// The compiler places the jump tables of a function behind its code:
//     mov ecx, [rdx + rax*4 + table]   ; rdx = image base, entries are RVAs
//     add rcx, rdx
//     jmp rcx
// Returns the address of the table if the bytes are such a MOV, or 0.
uint32_t Translator::jumpTableUsedBy(const uint8_t* opcode, uint32_t begin, uint32_t end) const {
    if ((opcode[0] != 0x8B && opcode[0] != 0x63) || (opcode[1] & 0xC7) != 0x84) return 0;
    const uint32_t table = read32(opcode + 3);
    if (table % 4 || table < begin || table + 4 > end) return 0;
    const uint32_t entry = read32(image_.base + table);
    return entry >= begin && entry < end ? table : 0;
}

void Translator::findJumpTables(uint32_t begin, uint32_t end) {
    std::vector<uint32_t>& tables = unit_.tables;
    const uint8_t* base = image_.base;
    const auto inside = [&](uint32_t rva) { return rva >= begin && rva < end; };
    for (uint32_t i = begin; i + 7 <= end; ++i)
        if (const uint32_t table = jumpTableUsedBy(base + i, begin, end)) tables.push_back(table);
    std::sort(tables.begin(), tables.end());
    tables.erase(std::unique(tables.begin(), tables.end()), tables.end());
    for (size_t t = 0; t < tables.size(); ++t) {
        const uint32_t tableEnd = t + 1 < tables.size() ? tables[t + 1] : end;
        for (uint32_t entry = tables[t]; entry + 4 <= tableEnd && inside(read32(base + entry)); entry += 4)
            unit_.tableTargets.push_back(read32(base + entry));
    }
    std::vector<uint32_t>& targets = unit_.tableTargets;
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
}

bool Translator::decodeFunction(int first, int last) {
    unit_.clear();
    findJumpTables(image_.functions[first].BeginAddress, image_.functions[last].EndAddress);
    // After an exception, execution goes on at addresses that only the tables of the
    // exception handler know.
    unit_.resumable = unit_.strict = image_.hasExceptionHandler(first);
    for (int part = first; part <= last; ++part) {
        const uint32_t begin = image_.functions[part].BeginAddress, prologEnd = begin + image_.prologSize(part);
        uint32_t rva = begin, end = image_.functions[part].EndAddress;
        const auto table = std::lower_bound(unit_.tables.begin(), unit_.tables.end(), rva);
        if (table != unit_.tables.end()) end = std::min(end, *table);
        while (rva < end) {
            CodeInsn insn;
            if (!decodeInstruction(rva, end, insn)) return false;
            insn.prolog = rva <= prologEnd;
            unit_.insns.push_back(insn);
            rva += insn.length;
        }
    }
    return !unit_.insns.empty();
}

// Leaf functions: start at addresses that something else refers to and follow the
// control flow. Hand-written assembly mixes code with constants here, so nothing
// is treated as code unless it is reached.
void Translator::decodeGap(uint32_t begin, uint32_t end) {
    unit_.clear();
    unit_.leaf = true;
    visited_.assign(end - begin, 0);
    for (uint32_t rva = begin; rva < end; ++rva) {
        if (visited_[rva - begin]) continue;
        // An address in a register can also be that of a constant. Functions are
        // aligned, and padding or the end of another function precedes them.
        const uint8_t* p = image_.base + rva;
        const bool aligned = rva % 16 == 0 && (p[-1] == 0xCC || p[-1] == 0xC3 || p[-5] == 0xE9);
        if (!branchTargets_.has(rva) && !(addressTaken_.has(rva) && aligned)) continue;
        pending_.clear();
        const uint32_t avx512 = unit_.avx512;
        const size_t tables = unit_.tables.size(), tableTargets = unit_.tableTargets.size();
        if (followCode(rva, begin, end)) {
            unit_.insns.insert(unit_.insns.end(), pending_.begin(), pending_.end());
        } else {
            unit_.avx512 = avx512;
            unit_.tables.resize(tables);
            unit_.tableTargets.resize(tableTargets);
            for (const CodeInsn& insn : pending_) std::memset(&visited_[insn.rva - begin], 0, insn.length);
        }
    }
    std::sort(unit_.insns.begin(), unit_.insns.end(), [](const CodeInsn& a, const CodeInsn& b) { return a.rva < b.rva; });
}

// Adds everything reachable from `entry` to pending_. Returns false if any of it
// does not look like code.
bool Translator::followCode(uint32_t entry, uint32_t begin, uint32_t end) {
    enum : uint8_t { Unknown, Start, Inside };
    std::vector<uint32_t> work{entry};
    while (!work.empty()) {
        uint32_t rva = work.back();
        work.pop_back();
        for (;;) {
            if (rva < begin || rva >= end) return false;
            if (visited_[rva - begin] == Start) break;
            CodeInsn insn;
            const Summary* summary = decodeInstruction(rva, end, insn);
            if (!summary || summary->privileged) return false;
            for (uint32_t i = 0; i < insn.length; ++i)
                if (visited_[rva - begin + i]) return false;
            visited_[rva - begin] = Start;
            std::memset(&visited_[rva - begin] + 1, Inside, insn.length - 1u);
            pending_.push_back(insn);

            if (insn.target && insn.flow != Flow::Call) {
                if (insn.target >= begin && insn.target < end) work.push_back(insn.target);
                else if (!image_.inText(insn.target)) return false;
            }
            const uint8_t* opcode = image_.base + rva + ((image_.base[rva] & 0xF0) == 0x40);  // behind a REX prefix
            if (const uint32_t table = jumpTableUsedBy(opcode, begin, end)) {
                unit_.tables.push_back(table);
                for (uint32_t at = table; at + 4 <= end; at += 4) {
                    const uint32_t target = read32(image_.base + at);
                    if (target < begin || target >= end) break;
                    work.push_back(target);
                    unit_.tableTargets.push_back(target);
                }
            }
            if (insn.flow != Flow::Next && insn.flow != Flow::Call && insn.flow != Flow::CondJump) break;
            rva += insn.length;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Analyse
// ---------------------------------------------------------------------------

bool Translator::buildBlocks() {
    std::vector<CodeInsn>& insns = unit_.insns;
    const uint32_t count = uint32_t(insns.size());
    uint32_t switches = 0;
    for (uint32_t i = 0; i < count; ++i) {
        CodeInsn& insn = insns[i];
        if (i == 0 || insns[i - 1].end() != insn.rva || (insns[i - 1].flow != Flow::Next && insns[i - 1].flow != Flow::Call) ||
            branchTargets_.has(insn.rva) || addressTaken_.has(insn.rva))
            insn.leader = true;
        if (insn.target && insn.flow != Flow::Call && insn.target >= insns.front().rva && insn.target < insns.back().end()) {
            const int target = unit_.find(insn.target);
            if (target >= 0) insns[target].leader = true;
            else if (!unit_.leaf) return false;  // jumps into the middle of an instruction
        }
        switches += insn.switchJump;
        unit_.written |= insn.def & ~(insn.flow == Flow::Call ? AllFlags : 0);
    }
    if (switches > unit_.tables.size()) unit_.strict = true;
    for (uint32_t rva : unit_.tableTargets) {
        const int target = unit_.find(rva);
        if (target >= 0) insns[target].leader = true;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (insns[i].leader) unit_.blocks.push_back({i, i});
        unit_.blocks.back().last = i;
        insns[i].block = uint32_t(unit_.blocks.size() - 1);
    }
    return true;
}

bool Translator::isFunctionStart(uint32_t rva) const {
    const int index = image_.findFunction(rva);
    return index < 0 || (image_.functions[index].BeginAddress == rva && !image_.isContinuation(index));
}

void Translator::computeLiveness() {
    std::vector<CodeInsn>& insns = unit_.insns;
    const std::vector<CodeBlock>& blocks = unit_.blocks;
    if (unit_.resumable) {
        // Any instruction may continue at a handler that reads any register.
        for (CodeInsn& insn : insns) insn.use |= AllRegs & ~AllFlags;
    }

    struct Summary { RegMask gen, kill, liveIn; int target; };
    std::vector<Summary> summaries(blocks.size());
    for (size_t b = 0; b < blocks.size(); ++b) {
        Summary& s = summaries[b];
        s = {0, 0, 0, -1};
        for (uint32_t i = blocks[b].last + 1; i-- > blocks[b].first;) {
            s.gen = insns[i].use | (s.gen & ~insns[i].def);
            s.kill |= insns[i].def;
        }
        const CodeInsn& last = insns[blocks[b].last];
        if (last.target && last.flow != Flow::Call) {
            const int target = unit_.find(last.target);
            if (target >= 0) s.target = int(insns[target].block);
        }
    }

    const RegMask atReturn = liveAtReturn(unit_.written);
    const RegMask atTailCall = atReturn | liveAtCall();
    RegMask atSwitch = 0;
    const auto afterBlock = [&](size_t b) -> RegMask {
        const CodeInsn& last = insns[blocks[b].last];
        const auto fallThrough = [&]() -> RegMask {
            const bool next = b + 1 < blocks.size() && insns[blocks[b + 1].first].rva == last.end();
            return next ? summaries[b + 1].liveIn : AllRegs;
        };
        const auto atTarget = [&]() -> RegMask {
            if (summaries[b].target >= 0) return summaries[size_t(summaries[b].target)].liveIn;
            return isFunctionStart(last.target) ? atTailCall : AllRegs;
        };
        switch (last.flow) {
            case Flow::CondJump: return fallThrough() | atTarget();
            case Flow::Jump: return atTarget();
            case Flow::IndirectJump: return last.switchJump ? atSwitch : atTailCall;
            case Flow::Return: return atReturn;
            case Flow::Stop: return 0;
            default: return fallThrough();
        }
    };

    for (bool changed = true; changed;) {
        changed = false;
        if (unit_.strict) {
            atSwitch = AllRegs;
        } else {
            for (uint32_t rva : unit_.tableTargets) {
                const int target = unit_.find(rva);
                if (target >= 0) atSwitch |= summaries[insns[target].block].liveIn;
            }
        }
        for (size_t b = blocks.size(); b-- > 0;) {
            Summary& s = summaries[b];
            const RegMask in = s.gen | (afterBlock(b) & ~s.kill);
            if (in != s.liveIn) {
                s.liveIn = in;
                changed = true;
            }
        }
    }
    for (size_t b = 0; b < blocks.size(); ++b) {
        RegMask live = afterBlock(b);
        for (uint32_t i = blocks[b].last + 1; i-- > blocks[b].first;) {
            insns[i].liveOut = live | (unit_.resumable ? AllRegs & ~AllFlags : 0);
            live = insns[i].use | (live & ~insns[i].def);
        }
    }
}

bool Translator::analyse() {
    if (!buildBlocks()) return false;
    computeLiveness();
    return true;
}

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

void Translator::planInPlace() {
    uint8_t buffer[kMaxTranslation];
    for (CodeInsn& insn : unit_.insns) {
        if (!insn.missing) continue;
        ++stats_.sites;
        const uint8_t* address = image_.base + insn.rva;
        decoder_.decode(address, address + insn.length, scratch_);
        Assembler as(buffer, buffer + sizeof buffer, address);
        if (!lower(as, scratch_, insn.liveOut, *constants_)) {
            insn.barrier = true;
            ++stats_.unsupported;
        } else if (as.size() <= insn.length) {
            insn.inPlace = true;
            ++stats_.inPlace;
        }
    }
}

void Translator::planRegions() {
    for (const CodeBlock& block : unit_.blocks) {
        for (uint32_t i = block.first; i <= block.last;) {
            if (unit_.insns[i].barrier) { ++i; continue; }
            uint32_t j = i;
            while (j < block.last && !unit_.insns[j + 1].barrier) ++j;
            planRun(i, j, block);
            i = j + 1;
        }
    }
}

// Decides which part of a run of movable instructions is moved. The first bytes
// of that part are overwritten by the jump, so they must belong to one basic
// block: nothing else may jump there.
void Translator::planRun(uint32_t first, uint32_t last, const CodeBlock& block) {
    const std::vector<CodeInsn>& insns = unit_.insns;
    const auto mustMove = [&](uint32_t i) { return insns[i].missing && !insns[i].inPlace; };
    uint32_t firstSite = first;
    while (firstSite <= last && !mustMove(firstSite)) ++firstSite;
    if (firstSite > last) return;
    uint32_t lastSite = last;
    while (!mustMove(lastSite)) --lastSite;

    // Moving the end of the block along saves the jump back. Starting where the
    // block starts lets other moved code jump here directly.
    uint32_t end = last == block.last ? last : lastSite;
    uint32_t start = first == block.first ? first : firstSite;
    uint32_t room = 0;
    if (!unit_.strict) {
        const auto available = [&] { return insns[end].end() - insns[start].rva; };
        while (start > first && available() < kJumpSize) --start;
        while (end < last && available() < kJumpSize) ++end;
        room = available();
    } else {
        // Overwrite a single instruction only: no jump can lead into the middle of it.
        // If nothing in front of the first site is long enough, take something behind.
        start = firstSite;
        while (start > first && insns[start].length < kJumpSize) --start;
        if (insns[start].length < kJumpSize) start = firstSite;
        while (start < lastSite && insns[start].length < kJumpSize) ++start;
        room = insns[start].length;
    }
    // No room for a jump: these have to be handled when they are reached.
    const uint32_t reached = room < kJumpSize ? lastSite + 1 : start;
    for (uint32_t i = firstSite; i < reached; ++i)
        if (mustMove(i)) unit_.regions.push_back({i, i, Entry::Fault, nullptr});
    if (room < kJumpSize) return;
    // When Windows walks the stack, it takes a jump directly behind a call for the
    // end of the function. Something else has to be there.
    const bool followsCall = start > 0 && insns[start - 1].flow == Flow::Call && insns[start - 1].end() == insns[start].rva;
    const Entry entry = !followsCall ? Entry::Jump : room > kJumpSize ? Entry::NopJump : Entry::Call;
    unit_.regions.push_back({start, end, entry, nullptr});
}

// ---------------------------------------------------------------------------
// Emit
// ---------------------------------------------------------------------------

bool Translator::emitRegion(Assembler& as, const CodeUnit& unit, const Region& region, bool translate, uint32_t followedBy,
                            std::vector<Exit>& exits, std::vector<Location>* translations, std::vector<Location>* code) const {
    const auto leave = [&](uint32_t target) { exits.push_back({as.cursor() - 4, target}); };
    static thread_local Instruction ins;
    for (uint32_t i = region.first; i <= region.last; ++i) {
        const CodeInsn& insn = unit.insns[i];
        const uint8_t* address = image_.base + insn.rva;
        const Location here = {insn.rva, uint32_t(as.address() - pool_.begin())};
        if (code && (i == region.first || insn.prolog)) code->push_back(here);
        if (insn.flow == Flow::CondJump) {
            as.jcc(insn.condition, as.address());
            leave(insn.target);
        } else if (insn.flow == Flow::Jump) {
            as.jmp(as.address());
            leave(insn.target);
            return !as.failed();
        } else {
            if (insn.missing && translate) {
                if (translations) translations->push_back(here);
                if (!decoder_.decode(address, address + insn.length, ins) || !lower(as, ins, insn.liveOut, *constants_)) return false;
            } else {
                copyInstruction(as, insn, address);
            }
            if (insn.flow != Flow::Next) return !as.failed();
        }
    }
    const uint32_t next = unit.insns[region.last].end();
    if (next != followedBy) {
        as.jmp(as.address());
        leave(next);
    }
    return !as.failed();
}

bool Translator::emit() {
    const std::vector<CodeInsn>& insns = unit_.insns;
    std::vector<Region>& regions = unit_.regions;
    exits_.clear();
    bool continued = false;  // the previous region runs into this one
    for (size_t r = 0; r < regions.size(); ++r) {
        Region& region = regions[r];
        size_t bytes = 64;
        for (uint32_t i = region.first; i <= region.last; ++i) bytes += insns[i].missing ? kMaxTranslation : 16;
        if (!pool_.ensure(bytes)) return false;
        if (!continued) pool_.align(16);
        region.stub = pool_.cursor();

        const bool hasNext = r + 1 < regions.size() && region.entry != Entry::Fault &&
                             (regions[r + 1].entry == Entry::Jump || regions[r + 1].entry == Entry::NopJump);
        const uint32_t followedBy = hasNext ? insns[regions[r + 1].first].rva : 0;
        Assembler as(region.stub, region.stub + bytes, region.stub);
        if (region.entry == Entry::Call) as.lea(8, RSP, Mem::at(RSP, 8));
        if (!emitRegion(as, unit_, region, true, followedBy, exits_, &translations_, &movedCode_)) return false;
        const CodeInsn& last = insns[region.last];
        continued = followedBy == last.end() && (last.flow == Flow::Next || last.flow == Flow::CondJump);
        pool_.advance(as.cursor());
    }

    // Connect the exits, directly to other moved code where possible.
    for (const Exit& exit : exits_) {
        const uint8_t* destination = image_.base + exit.target;
        const auto it = std::lower_bound(regions.begin(), regions.end(), exit.target,
                                         [&](const Region& r, uint32_t v) { return insns[r.first].rva < v; });
        if (it != regions.end() && insns[it->first].rva == exit.target && (it->entry == Entry::Jump || it->entry == Entry::NopJump))
            destination = it->stub;
        const int32_t displacement = int32_t(destination - (exit.field + 4));
        std::memcpy(exit.field, &displacement, 4);
    }

    // Patches for the original code.
    size_t next = 0;
    uint32_t overwrittenUntil = 0;
    for (uint32_t i = 0; i < insns.size(); ++i) {
        const CodeInsn& insn = insns[i];
        const Region* region = next < regions.size() && regions[next].first == i ? &regions[next++] : nullptr;
        const bool faults = region && region->entry == Entry::Fault;
        if (region && !faults) {
            const bool nop = region->entry == Entry::NopJump;
            Patch jump = {insn.rva, uint8_t(kJumpSize + nop), {}};
            uint8_t* p = jump.bytes;
            if (nop) *p++ = 0x90;
            *p++ = region->entry == Entry::Call ? 0xE8 : 0xE9;
            const int32_t displacement = int32_t(region->stub - (image_.base + insn.rva + jump.size));
            std::memcpy(p, &displacement, 4);
            patches_.push_back(jump);
            overwrittenUntil = insn.rva + jump.size;
            ++stats_.regions;
        }
        if (!insn.missing || insn.barrier) continue;
        if (!insn.inPlace) ++(faults ? stats_.leftToHandler : stats_.moved);
        if (insn.rva < overwrittenUntil) continue;

        const uint8_t* address = image_.base + insn.rva;
        decoder_.decode(address, address + insn.length, scratch_);
        Patch patch = {insn.rva, 0, {}};
        if (insn.inPlace) {
            Assembler as(patch.bytes, patch.bytes + sizeof patch.bytes, address);
            lower(as, scratch_, insn.liveOut, *constants_);
            writeNops(as.cursor(), insn.length - as.size());
            patch.size = insn.length;
        } else if (executesSilently(scratch_)) {
            patch.bytes[0] = 0x0F;  // UD2, so that reaching this address is noticed
            patch.bytes[1] = 0x0B;
            patch.size = 2;
        }
        if (patch.size) patches_.push_back(patch);
    }
    return true;
}

bool Translator::translateFunction(int first, int last) {
    if (!decodeFunction(first, last) || !analyse()) {
        ++stats_.skipped;
        return true;
    }
    const auto missing = std::count_if(unit_.insns.begin(), unit_.insns.end(), [](const CodeInsn& i) { return i.missing; });
    // Functions written for AVX-512 are chosen by a CPU check and never run here.
    // (A few such instructions can be part of any function: the compiler adds
    // alternative loops with a CPU check of their own.)
    if (!missing || unit_.avx512 > unit_.insns.size() / 4) return true;
    ++stats_.functions;
    planInPlace();
    planRegions();
    if (!emit()) return false;
    if (observer) observer(unit_);
    return true;
}

bool Translator::translateGap(uint32_t begin, uint32_t end) {
    decodeGap(begin, end);
    const auto missing = std::count_if(unit_.insns.begin(), unit_.insns.end(), [](const CodeInsn& i) { return i.missing; });
    if (!missing || !analyse()) return true;
    ++stats_.functions;
    planInPlace();
    planRegions();
    if (!emit()) return false;
    if (observer) observer(unit_);
    return true;
}

}  // namespace patch
