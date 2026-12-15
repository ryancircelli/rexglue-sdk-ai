/**
 * @file        tests/unit/ppc/vm/ppc_asm.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Minimal PowerPC assembler for VM tests: emits big-endian instruction words with label fixups.
// Operand order follows the assembler mnemonics (destination first).

#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace ppcasm {

class Asm {
 public:
  explicit Asm(uint32_t origin) : origin_(origin) {}

  uint32_t pc() const { return origin_ + static_cast<uint32_t>(4 * words_.size()); }
  uint32_t origin() const { return origin_; }
  const std::vector<uint32_t>& words() const { return words_; }
  void Label(const std::string& name) { labels_[name] = pc(); }
  uint32_t Address(const std::string& name) const { return labels_.at(name); }
  void Emit(uint32_t w) { words_.push_back(w); }
  void Patch(size_t index, uint32_t bits) { words_[index] |= bits; }

  /** Resolves labels and copies the code to guest memory at origin. */
  void Place(uint8_t* base) {
    for (const auto& f : fixes_) {
      const auto it = labels_.find(f.label);
      if (it == labels_.end())
        throw std::runtime_error("undefined label " + f.label);
      const int32_t disp = static_cast<int32_t>(it->second - (origin_ + 4 * f.index));
      uint32_t& w = words_[f.index];
      w |= f.wide ? (static_cast<uint32_t>(disp) & 0x03FFFFFC)
                  : (static_cast<uint32_t>(disp) & 0xFFFC);
    }
    fixes_.clear();
    for (size_t i = 0; i < words_.size(); ++i) {
      const uint32_t be = std::byteswap(words_[i]);
      std::memcpy(base + origin_ + 4 * i, &be, 4);
    }
  }

  // Forms.
  static uint32_t D(uint32_t op, uint32_t rt, uint32_t ra, uint32_t imm) {
    return op << 26 | rt << 21 | ra << 16 | (imm & 0xFFFF);
  }
  static uint32_t X(uint32_t op, uint32_t rt, uint32_t ra, uint32_t rb, uint32_t xo,
                    uint32_t rc = 0) {
    return op << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1 | rc;
  }
  static uint32_t A(uint32_t op, uint32_t t, uint32_t a, uint32_t b, uint32_t c, uint32_t xo) {
    return op << 26 | t << 21 | a << 16 | b << 11 | c << 6 | xo << 1;
  }
  static uint32_t VX128(uint32_t xo, uint32_t vd, uint32_t va, uint32_t vb) {
    return 5u << 26 | (vd & 31) << 21 | (va & 31) << 16 | (vb & 31) << 11 | ((va >> 6) & 1) << 10 |
           ((va >> 5) & 1) << 5 | ((vd >> 5) & 3) << 2 | ((vb >> 5) & 3) | xo;
  }

  // Integer.
  void addi(uint32_t d, uint32_t a, int32_t s) { Emit(D(14, d, a, s)); }
  void addis(uint32_t d, uint32_t a, int32_t s) { Emit(D(15, d, a, s)); }
  void li(uint32_t d, int32_t s) { addi(d, 0, s); }
  void lis(uint32_t d, int32_t s) { addis(d, 0, s); }
  void addic(uint32_t d, uint32_t a, int32_t s) { Emit(D(12, d, a, s)); }
  void addic_(uint32_t d, uint32_t a, int32_t s) { Emit(D(13, d, a, s)); }
  void mulli(uint32_t d, uint32_t a, int32_t s) { Emit(D(7, d, a, s)); }
  void ori(uint32_t a, uint32_t s, uint32_t u) { Emit(D(24, s, a, u)); }
  void oris(uint32_t a, uint32_t s, uint32_t u) { Emit(D(25, s, a, u)); }
  void xori(uint32_t a, uint32_t s, uint32_t u) { Emit(D(26, s, a, u)); }
  void andi_(uint32_t a, uint32_t s, uint32_t u) { Emit(D(28, s, a, u)); }
  void andis_(uint32_t a, uint32_t s, uint32_t u) { Emit(D(29, s, a, u)); }
  void cmpwi(uint32_t crf, uint32_t a, int32_t s) { Emit(D(11, crf << 2, a, s)); }
  void cmplwi(uint32_t crf, uint32_t a, uint32_t u) { Emit(D(10, crf << 2, a, u)); }
  void cmpdi(uint32_t crf, uint32_t a, int32_t s) { Emit(D(11, crf << 2 | 1, a, s)); }
  void cmpw(uint32_t crf, uint32_t a, uint32_t b) { Emit(X(31, crf << 2, a, b, 0)); }
  void cmplw(uint32_t crf, uint32_t a, uint32_t b) { Emit(X(31, crf << 2, a, b, 32)); }
  void add(uint32_t d, uint32_t a, uint32_t b, uint32_t rc = 0) { Emit(X(31, d, a, b, 266, rc)); }
  void subf(uint32_t d, uint32_t a, uint32_t b, uint32_t rc = 0) { Emit(X(31, d, a, b, 40, rc)); }
  void neg(uint32_t d, uint32_t a) { Emit(X(31, d, a, 0, 104)); }
  void mullw(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 235)); }
  void mulhw(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 75)); }
  void mulhwu(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 11)); }
  void divw(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 491)); }
  void divwu(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 459)); }
  void and_(uint32_t a, uint32_t s, uint32_t b, uint32_t rc = 0) { Emit(X(31, s, a, b, 28, rc)); }
  void andc(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 60)); }
  void or_(uint32_t a, uint32_t s, uint32_t b, uint32_t rc = 0) { Emit(X(31, s, a, b, 444, rc)); }
  void mr(uint32_t a, uint32_t s) { or_(a, s, s); }
  void nor(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 124)); }
  void xor_(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 316)); }
  void slw(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 24)); }
  void srw(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 536)); }
  void sraw(uint32_t a, uint32_t s, uint32_t b) { Emit(X(31, s, a, b, 792)); }
  void srawi(uint32_t a, uint32_t s, uint32_t sh, uint32_t rc = 0) {
    Emit(X(31, s, a, sh, 824, rc));
  }
  void extsh(uint32_t a, uint32_t s) { Emit(X(31, s, a, 0, 922)); }
  void extsb(uint32_t a, uint32_t s, uint32_t rc = 0) { Emit(X(31, s, a, 0, 954, rc)); }
  void extsw(uint32_t a, uint32_t s) { Emit(X(31, s, a, 0, 986)); }
  void cntlzw(uint32_t a, uint32_t s) { Emit(X(31, s, a, 0, 26)); }
  void rlwinm(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb, uint32_t me, uint32_t rc = 0) {
    Emit(21u << 26 | s << 21 | a << 16 | sh << 11 | mb << 6 | me << 1 | rc);
  }
  void rlwimi(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb, uint32_t me) {
    Emit(20u << 26 | s << 21 | a << 16 | sh << 11 | mb << 6 | me << 1);
  }
  void rldicl(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb) {
    Emit(30u << 26 | s << 21 | a << 16 | (sh & 31) << 11 | (mb & 31) << 6 | (mb >> 5) << 5 |
         0 << 2 | (sh >> 5) << 1);
  }
  void rldicr(uint32_t a, uint32_t s, uint32_t sh, uint32_t me) {
    Emit(30u << 26 | s << 21 | a << 16 | (sh & 31) << 11 | (me & 31) << 6 | (me >> 5) << 5 |
         1 << 2 | (sh >> 5) << 1);
  }
  void mfcr(uint32_t d) { Emit(X(31, d, 0, 0, 19)); }
  void mtcrf(uint32_t fxm, uint32_t s) { Emit(31u << 26 | s << 21 | fxm << 12 | 144 << 1); }
  void crop(uint32_t xo, uint32_t bt, uint32_t ba, uint32_t bb) { Emit(X(19, bt, ba, bb, xo)); }
  void cror(uint32_t bt, uint32_t ba, uint32_t bb) { crop(449, bt, ba, bb); }
  void crxor(uint32_t bt, uint32_t ba, uint32_t bb) { crop(193, bt, ba, bb); }
  void crand(uint32_t bt, uint32_t ba, uint32_t bb) { crop(257, bt, ba, bb); }
  void crnor(uint32_t bt, uint32_t ba, uint32_t bb) { crop(33, bt, ba, bb); }
  void mcrf(uint32_t bf, uint32_t bfa) { Emit(X(19, bf << 2, bfa << 2, 0, 0)); }
  void mflr(uint32_t d) { Emit(X(31, d, 8, 0, 339)); }
  void mtlr(uint32_t s) { Emit(X(31, s, 8, 0, 467)); }
  void mfctr(uint32_t d) { Emit(X(31, d, 9, 0, 339)); }
  void mtctr(uint32_t s) { Emit(X(31, s, 9, 0, 467)); }
  void nop() { ori(0, 0, 0); }

  // Memory.
  void lwz(uint32_t d, int32_t o, uint32_t a) { Emit(D(32, d, a, o)); }
  void lwzu(uint32_t d, int32_t o, uint32_t a) { Emit(D(33, d, a, o)); }
  void lbz(uint32_t d, int32_t o, uint32_t a) { Emit(D(34, d, a, o)); }
  void lbzu(uint32_t d, int32_t o, uint32_t a) { Emit(D(35, d, a, o)); }
  void stw(uint32_t s, int32_t o, uint32_t a) { Emit(D(36, s, a, o)); }
  void stwu(uint32_t s, int32_t o, uint32_t a) { Emit(D(37, s, a, o)); }
  void stb(uint32_t s, int32_t o, uint32_t a) { Emit(D(38, s, a, o)); }
  void lhz(uint32_t d, int32_t o, uint32_t a) { Emit(D(40, d, a, o)); }
  void lhzu(uint32_t d, int32_t o, uint32_t a) { Emit(D(41, d, a, o)); }
  void lha(uint32_t d, int32_t o, uint32_t a) { Emit(D(42, d, a, o)); }
  void sth(uint32_t s, int32_t o, uint32_t a) { Emit(D(44, s, a, o)); }
  void lfs(uint32_t d, int32_t o, uint32_t a) { Emit(D(48, d, a, o)); }
  void lfd(uint32_t d, int32_t o, uint32_t a) { Emit(D(50, d, a, o)); }
  void stfs(uint32_t s, int32_t o, uint32_t a) { Emit(D(52, s, a, o)); }
  void stfd(uint32_t s, int32_t o, uint32_t a) { Emit(D(54, s, a, o)); }
  void ld(uint32_t d, int32_t o, uint32_t a) { Emit(D(58, d, a, o & ~3)); }
  void std_(uint32_t s, int32_t o, uint32_t a) { Emit(D(62, s, a, o & ~3)); }
  void lwzx(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 23)); }
  void lbzx(uint32_t d, uint32_t a, uint32_t b) { Emit(X(31, d, a, b, 87)); }
  void stwx(uint32_t s, uint32_t a, uint32_t b) { Emit(X(31, s, a, b, 151)); }
  void stfsx(uint32_t s, uint32_t a, uint32_t b) { Emit(X(31, s, a, b, 663)); }
  void lvx(uint32_t v, uint32_t a, uint32_t b) { Emit(X(31, v, a, b, 103)); }
  void stvx(uint32_t v, uint32_t a, uint32_t b) { Emit(X(31, v, a, b, 231)); }
  void lvx128(uint32_t v, uint32_t a, uint32_t b) {
    Emit(4u << 26 | (v & 31) << 21 | a << 16 | b << 11 | ((v >> 5) & 3) << 2 | 0x0C3);
  }
  void stvx128(uint32_t v, uint32_t a, uint32_t b) {
    Emit(4u << 26 | (v & 31) << 21 | a << 16 | b << 11 | ((v >> 5) & 3) << 2 | 0x1C3);
  }

  // Floating point. Multiplies take frC as the second source, as the mnemonics do.
  void fadd(uint32_t d, uint32_t a, uint32_t b) { Emit(A(63, d, a, b, 0, 21)); }
  void fadds(uint32_t d, uint32_t a, uint32_t b) { Emit(A(59, d, a, b, 0, 21)); }
  void fsub(uint32_t d, uint32_t a, uint32_t b) { Emit(A(63, d, a, b, 0, 20)); }
  void fsubs(uint32_t d, uint32_t a, uint32_t b) { Emit(A(59, d, a, b, 0, 20)); }
  void fmul(uint32_t d, uint32_t a, uint32_t c) { Emit(A(63, d, a, 0, c, 25)); }
  void fmuls(uint32_t d, uint32_t a, uint32_t c) { Emit(A(59, d, a, 0, c, 25)); }
  void fdiv(uint32_t d, uint32_t a, uint32_t b) { Emit(A(63, d, a, b, 0, 18)); }
  void fdivs(uint32_t d, uint32_t a, uint32_t b) { Emit(A(59, d, a, b, 0, 18)); }
  void fmadd(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(63, d, a, b, c, 29)); }
  void fmadds(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(59, d, a, b, c, 29)); }
  void fmsub(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(63, d, a, b, c, 28)); }
  void fmsubs(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(59, d, a, b, c, 28)); }
  void fnmsubs(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(59, d, a, b, c, 30)); }
  void fsel(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Emit(A(63, d, a, b, c, 23)); }
  void fcmpu(uint32_t crf, uint32_t a, uint32_t b) { Emit(X(63, crf << 2, a, b, 0)); }
  void fmr(uint32_t d, uint32_t b) { Emit(X(63, d, 0, b, 72)); }
  void fneg(uint32_t d, uint32_t b) { Emit(X(63, d, 0, b, 40)); }
  void fabs_(uint32_t d, uint32_t b) { Emit(X(63, d, 0, b, 264)); }
  void frsp(uint32_t d, uint32_t b) { Emit(X(63, d, 0, b, 12)); }
  void fctiwz(uint32_t d, uint32_t b) { Emit(X(63, d, 0, b, 15)); }

  // AltiVec and VMX128.
  void vaddfp(uint32_t d, uint32_t a, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | 10);
  }
  void vsubfp(uint32_t d, uint32_t a, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | 74);
  }
  void vmaddfp(uint32_t d, uint32_t a, uint32_t c, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | 46);
  }
  void vnmsubfp(uint32_t d, uint32_t a, uint32_t c, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | 47);
  }
  void vperm(uint32_t d, uint32_t a, uint32_t b, uint32_t c) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | 43);
  }
  void vspltw(uint32_t d, uint32_t b, uint32_t u) {
    Emit(4u << 26 | d << 21 | u << 16 | b << 11 | 652);
  }
  void vand(uint32_t d, uint32_t a, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | 1028);
  }
  void vor(uint32_t d, uint32_t a, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | 1156);
  }
  void vxor(uint32_t d, uint32_t a, uint32_t b) {
    Emit(4u << 26 | d << 21 | a << 16 | b << 11 | 1220);
  }
  void vaddfp128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x010, d, a, b)); }
  void vmulfp128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x090, d, a, b)); }
  void vmaddfp128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x0D0, d, a, b)); }
  void vnmsubfp128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x150, d, a, b)); }
  void vmsum4fp128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x1D0, d, a, b)); }
  void vxor128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x310, d, a, b)); }
  void vor128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x2D0, d, a, b)); }
  void vnor128(uint32_t d, uint32_t a, uint32_t b) { Emit(VX128(0x290, d, a, b)); }

  // Branches.
  void b(const std::string& l) {
    Fix(l, true);
    Emit(18u << 26);
  }
  void bl(const std::string& l) {
    Fix(l, true);
    Emit(18u << 26 | 1);
  }
  void bl_abs(uint32_t target) { Emit(18u << 26 | (target & 0x03FFFFFC) | 3); }
  void bc(uint32_t bo, uint32_t bi, const std::string& l) {
    Fix(l, false);
    Emit(16u << 26 | bo << 21 | bi << 16);
  }
  void bdnz(const std::string& l) { bc(16, 0, l); }
  void bdz(const std::string& l) { bc(18, 0, l); }
  void blt(uint32_t crf, const std::string& l) { bc(12, crf * 4 + 0, l); }
  void bgt(uint32_t crf, const std::string& l) { bc(12, crf * 4 + 1, l); }
  void beq(uint32_t crf, const std::string& l) { bc(12, crf * 4 + 2, l); }
  void bge(uint32_t crf, const std::string& l) { bc(4, crf * 4 + 0, l); }
  void ble(uint32_t crf, const std::string& l) { bc(4, crf * 4 + 1, l); }
  void bne(uint32_t crf, const std::string& l) { bc(4, crf * 4 + 2, l); }
  void blr() { Emit(0x4E800020); }
  void beqlr(uint32_t crf) { Emit(19u << 26 | 12u << 21 | (crf * 4 + 2) << 16 | 16 << 1); }
  void bctr() { Emit(0x4E800420); }
  void bctrl() { Emit(0x4E800421); }

 private:
  struct Fixup {
    size_t index;
    std::string label;
    bool wide;
  };
  void Fix(const std::string& l, bool wide) { fixes_.push_back({words_.size(), l, wide}); }

  uint32_t origin_;
  std::vector<uint32_t> words_;
  std::map<std::string, uint32_t> labels_;
  std::vector<Fixup> fixes_;
};

}  // namespace ppcasm
