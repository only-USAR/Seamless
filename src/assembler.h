// A very small x86-64 encoder. It only knows the instruction shapes that the
// translations in lowering.cpp are made of (all of them exist on any AVX1 CPU).
#pragma once

#include <cstdint>
#include <cstring>

namespace patch {

enum Gpr : int { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

// Condition codes as used by Jcc / CMOVcc.
enum Cond : int { CondAE = 3, CondZ = 4, CondNZ = 5 };

// Memory operand: [base + index*scale + disp], or an absolute address that is
// encoded RIP-relative.
struct Mem {
    int8_t base = -1;
    int8_t index = -1;
    uint8_t scale = 1;
    int32_t disp = 0;
    const uint8_t* rip = nullptr;

    Mem offset(int32_t bytes) const {
        Mem m = *this;
        if (m.rip) m.rip += bytes; else m.disp += bytes;
        return m;
    }
    bool uses(int gpr) const { return base == gpr || index == gpr; }
    static Mem at(int base, int32_t disp) { Mem m; m.base = int8_t(base); m.disp = disp; return m; }
    static Mem absolute(const void* p) { Mem m; m.rip = static_cast<const uint8_t*>(p); return m; }
};

// The "r/m" operand of an instruction: a register or a memory location.
struct RM {
    int reg = -1;
    Mem mem;

    RM() = default;
    RM(int r) : reg(r) {}
    RM(const Mem& m) : mem(m) {}
    bool isMem() const { return reg < 0; }
    bool isReg(int r) const { return reg == r; }
    RM offset(int32_t bytes) const { return isMem() ? RM(mem.offset(bytes)) : *this; }
};

class Assembler {
public:
    // Code is written to `out`, but encoded as if it was located at `address`
    // (the two differ only when a sequence is prepared for in-place patching).
    Assembler(uint8_t* out, uint8_t* end, const uint8_t* address)
        : out_(out), begin_(out), end_(end), address_(address) {}

    uint8_t* cursor() const { return out_; }
    size_t size() const { return size_t(out_ - begin_); }
    const uint8_t* address() const { return address_ + (out_ - begin_); }
    bool failed() const { return failed_; }

    // Added to every RSP-based displacement while the lowering keeps spilled
    // registers on the stack.
    int32_t stackBias = 0;

    void u8(int v) {
        if (out_ < end_) *out_++ = uint8_t(v); else failed_ = true;
    }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) u8(v >> (8 * i) & 0xFF);
    }
    void bytes(const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) u8(p[i]);
    }
    // Distance to `target`, counted from the end of an instruction that has
    // `trailing` more bytes after this field.
    void rel32(const uint8_t* target, int trailing = 0) {
        const int64_t d = target - (address() + 4 + trailing);
        if (d != int32_t(d)) failed_ = true;
        u32(uint32_t(int32_t(d)));
    }

    // ---- control flow ------------------------------------------------------
    void jmp(const uint8_t* target) { u8(0xE9); rel32(target); }
    void jcc(int cond, const uint8_t* target) { u8(0x0F); u8(0x80 | cond); rel32(target); }
    // Short forward branch inside a translation; returns a handle for land().
    uint8_t* jccShort(int cond) { u8(0x70 | cond); u8(0); return out_; }
    uint8_t* jmpShort() { u8(0xEB); u8(0); return out_; }
    void land(uint8_t* from) {
        const ptrdiff_t d = out_ - from;
        if (d > 127) failed_ = true; else if (!failed_) from[-1] = uint8_t(d);
    }

    // ---- VEX encoded instructions -------------------------------------------
    // pp: 0 none, 1 = 66, 2 = F3, 3 = F2.  map: 1 = 0F, 2 = 0F38, 3 = 0F3A.
    void vex(int l, int pp, int map, int w, int opcode, int reg, int vvvv, const RM& rm, int trailing = 0) {
        const int r = reg >> 3 & 1, x = extIndex(rm), b = extBase(rm);
        const int tail = (~vvvv & 15) << 3 | l << 2 | pp;
        if (map == 1 && !w && !x && !b) {
            u8(0xC5);
            u8((r ^ 1) << 7 | tail);
        } else {
            u8(0xC4);
            u8((r ^ 1) << 7 | (x ^ 1) << 6 | (b ^ 1) << 5 | map);
            u8(w << 7 | tail);
        }
        u8(opcode);
        modrm(reg, rm, trailing);
    }
    void vexImm(int l, int pp, int map, int w, int opcode, int reg, int vvvv, const RM& rm, int imm) {
        vex(l, pp, map, w, opcode, reg, vvvv, rm, 1);
        u8(imm);
    }

    void vmovupsLoad(int l, int d, const Mem& m) { vex(l, 0, 1, 0, 0x10, d, 0, m); }
    void vmovupsStore(int l, const Mem& m, int s) { vex(l, 0, 1, 0, 0x11, s, 0, m); }
    void vextractf128(int d, int s, int lane) { vexImm(1, 1, 3, 0, 0x19, s, 0, d, lane); }
    void vinsertf128(int d, int a, const RM& b, int lane) { vexImm(1, 1, 3, 0, 0x18, d, a, b, lane); }
    void vperm2f128(int d, int a, const RM& b, int imm) { vexImm(1, 1, 3, 0, 0x06, d, a, b, imm); }
    void vshufpd(int l, int d, int a, const RM& b, int imm) { vexImm(l, 1, 1, 0, 0xC6, d, a, b, imm); }
    void vmovddup(int d, const RM& b) { vex(0, 3, 1, 0, 0x12, d, 0, b); }
    void vxorps(int l, int d, int a, const RM& b) { vex(l, 0, 1, 0, 0x57, d, a, b); }
    void vandps(int l, int d, int a, const RM& b) { vex(l, 0, 1, 0, 0x54, d, a, b); }
    void vcmpps(int l, int d, int a, const RM& b, int pred) { vexImm(l, 0, 1, 0, 0xC2, d, a, b, pred); }
    void vblendvps(int l, int d, int a, const RM& b, int mask) { vexImm(l, 1, 3, 0, 0x4A, d, a, b, mask << 4); }
    void vpblendw(int d, int a, const RM& b, int imm) { vexImm(0, 1, 3, 0, 0x0E, d, a, b, imm); }
    void vpshufd(int d, const RM& b, int imm) { vexImm(0, 1, 1, 0, 0x70, d, 0, b, imm); }
    void vpshuflw(int d, const RM& b, int imm) { vexImm(0, 3, 1, 0, 0x70, d, 0, b, imm); }
    void vpunpcklqdq(int d, int a, const RM& b) { vex(0, 1, 1, 0, 0x6C, d, a, b); }
    void vpunpcklbw(int d, int a, const RM& b) { vex(0, 1, 1, 0, 0x60, d, a, b); }
    void vpxor(int d, int a, const RM& b) { vex(0, 1, 1, 0, 0xEF, d, a, b); }
    void vpmovzxdq(int d, const RM& b) { vex(0, 1, 2, 0, 0x35, d, 0, b); }
    void vpsrldqImm(int d, int s, int n) { vexImm(0, 1, 1, 0, 0x73, 3, d, s, n); }
    void vpsrlqImm(int d, int s, int n) { vexImm(0, 1, 1, 0, 0x73, 2, d, s, n); }

    // ---- general purpose instructions -----------------------------------------
    // size is 4 or 8; opcodes above 0xFF are 0F-prefixed.
    void gpr(int size, int opcode, int reg, const RM& rm, int trailing = 0) {
        const int rex = (size == 8 ? 8 : 0) | (reg >> 3 & 1) << 2 | extIndex(rm) << 1 | extBase(rm);
        if (rex) u8(0x40 | rex);
        if (opcode > 0xFF) u8(0x0F);
        u8(opcode & 0xFF);
        modrm(reg, rm, trailing);
    }
    void mov(int size, int d, const RM& s) { if (!s.isReg(d)) gpr(size, 0x8B, d, s); }
    void movStore(int size, const Mem& m, int s) { gpr(size, 0x89, s, m); }
    void movImm(int d, uint32_t v) { if (d >> 3) u8(0x41); u8(0xB8 | (d & 7)); u32(v); }
    void lea(int size, int d, const Mem& m) { gpr(size, 0x8D, d, m); }
    void and_(int size, int d, const RM& s) { gpr(size, 0x23, d, s); }
    void or_(int size, int d, const RM& s) { gpr(size, 0x0B, d, s); }
    void xor_(int size, int d, const RM& s) { gpr(size, 0x33, d, s); }
    void test(int size, int a, int b) { gpr(size, 0x85, b, a); }
    void not_(int size, int d) { gpr(size, 0xF7, 2, d); }
    void neg(int size, int d) { gpr(size, 0xF7, 3, d); }
    void shiftCl(int size, int ext, int d) { gpr(size, 0xD3, ext, d); }              // ext: 4 shl, 5 shr, 7 sar
    void shiftImm(int size, int ext, int d, int n) { gpr(size, 0xC1, ext, d, 1); u8(n); }  // ext: 1 ror
    void xorImm8(int size, int d, int v) { gpr(size, 0x83, 6, d, 1); u8(v); }
    void cmpImm8(int size, int d, int v) { gpr(size, 0x83, 7, d, 1); u8(v); }
    void xchg(int a, int b) { gpr(8, 0x87, a, b); }
    void cmov(int size, int cond, int d, const RM& s) { gpr(size, 0x140 | cond, d, s); }
    void bsf(int size, int d, const RM& s) { gpr(size, 0x1BC, d, s); }
    void bsr(int size, int d, const RM& s) { gpr(size, 0x1BD, d, s); }
    void bswap(int size, int d) {
        const int rex = (size == 8 ? 8 : 0) | (d >> 3 & 1);
        if (rex) u8(0x40 | rex);
        u8(0x0F);
        u8(0xC8 | (d & 7));
    }
    void pushfq() { u8(0x9C); }
    void popfq() { u8(0x9D); }
    void stc() { u8(0xF9); }

private:
    static int extIndex(const RM& rm) { return rm.isMem() && !rm.mem.rip && rm.mem.index >= 0 ? rm.mem.index >> 3 & 1 : 0; }
    static int extBase(const RM& rm) {
        if (!rm.isMem()) return rm.reg >> 3 & 1;
        return !rm.mem.rip && rm.mem.base >= 0 ? rm.mem.base >> 3 & 1 : 0;
    }
    // `trailing` = bytes of immediate that follow the operand (matters for RIP).
    void modrm(int reg, const RM& rm, int trailing) {
        const int r = (reg & 7) << 3;
        if (!rm.isMem()) { u8(0xC0 | r | (rm.reg & 7)); return; }
        const Mem& m = rm.mem;
        if (m.rip) {
            u8(0x05 | r);
            rel32(m.rip, trailing);
            return;
        }
        const int scale = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
        const int index = (m.index < 0 ? 4 : m.index & 7) << 3;
        if (m.base < 0) {
            u8(0x04 | r);
            u8(scale << 6 | index | 5);
            u32(uint32_t(m.disp));
            return;
        }
        const int32_t disp = m.disp + (m.base == RSP ? stackBias : 0);
        const bool sib = m.index >= 0 || (m.base & 7) == RSP;
        const int mod = disp == 0 && (m.base & 7) != RBP ? 0 : disp == int8_t(disp) ? 1 : 2;
        u8(mod << 6 | r | (sib ? 4 : m.base & 7));
        if (sib) u8(scale << 6 | index | (m.base & 7));
        if (mod == 1) u8(disp & 0xFF);
        if (mod == 2) u32(uint32_t(disp));
    }

    uint8_t* out_;
    uint8_t* begin_;
    uint8_t* end_;
    const uint8_t* address_;
    bool failed_ = false;
};

}  // namespace patch
