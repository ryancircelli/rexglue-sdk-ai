/**
 * @file        codegen/ppc/ppc_dis_access.c
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "ppc-dis.c"  // NOLINT(bugprone-suspicious-include): struct powerpc_operand and its extractors exist only inside the vendored file

#include <string.h>

static int s_primary_opcode_start[65];

void InitPPCDisasmIndex(void) {
  int entry = 0;
  for (unsigned primary = 0; primary <= 64; ++primary) {
    while (entry < powerpc_num_opcodes && PPC_OP(powerpc_opcodes[entry].opcode) < primary) {
      ++entry;
    }
    s_primary_opcode_start[primary] = entry;
  }
}

static char* AppendStr(char* dst, const char* src) {
  while (*src) {
    *dst++ = *src++;
  }
  return dst;
}

static char* AppendDecLong(char* dst, long value) {
  unsigned long mag;
  char buf[32];
  int len = 0;
  if (value < 0) {
    *dst++ = '-';
    mag = (unsigned long)(-(value + 1)) + 1ul;
  } else {
    mag = (unsigned long)value;
  }
  do {
    buf[len++] = (char)('0' + (mag % 10ul));
    mag /= 10ul;
  } while (mag != 0);
  while (len > 0) {
    *dst++ = buf[--len];
  }
  return dst;
}

static char* AppendHexU64(char* dst, unsigned long long value) {
  static const char kHex[] = "0123456789abcdef";
  char buf[20];
  int len = 0;
  do {
    buf[len++] = kHex[value & 0xFu];
    value >>= 4;
  } while (value != 0);
  while (len > 0) {
    *dst++ = buf[--len];
  }
  return dst;
}

int FastDecodeInsnPPC(const void* code, int bigendian, bfd_vma memaddr, int dialect,
                      ppc_insn* oinsn, int format_op_str) {
  const bfd_byte* buffer = (const bfd_byte*)code;
  unsigned long insn = bigendian ? bfd_getb32(buffer) : bfd_getl32(buffer);
  unsigned long op = PPC_OP(insn);
  const struct powerpc_opcode* opcode_begin = powerpc_opcodes + s_primary_opcode_start[op];
  const struct powerpc_opcode* opcode_end = powerpc_opcodes + s_primary_opcode_start[op + 1];
  const struct powerpc_opcode* opcode;
  char* stream = oinsn->op_str;

  oinsn->op_str[0] = '\0';
  oinsn->instruction = insn;
  memset(oinsn->operands, 0, sizeof(oinsn->operands));

again:
  for (opcode = opcode_begin; opcode < opcode_end; ++opcode) {
    const unsigned char* opindex;
    const struct powerpc_operand* operand;
    int invalid = 0;
    int need_comma = 0;
    int need_paren = 0;
    int skip_optional = -1;
    unsigned long i_op = 0;

    if ((insn & opcode->mask) != opcode->opcode || (opcode->flags & dialect) == 0) {
      continue;
    }

    for (opindex = opcode->operands; *opindex != 0; ++opindex) {
      operand = powerpc_operands + *opindex;
      if (operand->extract) {
        (*operand->extract)(insn, dialect, &invalid);
      }
    }
    if (invalid) {
      continue;
    }

    oinsn->opcode = opcode;

    for (opindex = opcode->operands; *opindex != 0; ++opindex, ++i_op) {
      long value;

      operand = powerpc_operands + *opindex;

      if ((operand->flags & PPC_OPERAND_FAKE) != 0) {
        continue;
      }

      if ((operand->flags & PPC_OPERAND_OPTIONAL) != 0) {
        if (skip_optional < 0) {
          skip_optional = skip_optional_operands(opindex, insn, dialect);
        }
        if (skip_optional) {
          continue;
        }
      }

      value = operand_value_powerpc(operand, insn, dialect);
      oinsn->operands[i_op] = value;

      if (operand->flags & PPC_OPERAND_RELATIVE) {
        oinsn->operands[i_op] += memaddr;
      } else if (operand->flags & PPC_OPERAND_ABSOLUTE) {
        oinsn->operands[i_op] &= 0xffffffff;
      }

      if (!format_op_str) {
        continue;
      }

      if (need_comma) {
        *stream++ = ',';
        need_comma = 0;
      }

      if ((operand->flags & PPC_OPERAND_GPR) != 0 ||
          ((operand->flags & PPC_OPERAND_GPR_0) != 0 && value != 0)) {
        *stream++ = 'r';
        stream = AppendDecLong(stream, value);
      } else if ((operand->flags & PPC_OPERAND_FPR) != 0) {
        *stream++ = 'f';
        stream = AppendDecLong(stream, value);
      } else if ((operand->flags & PPC_OPERAND_VR) != 0) {
        *stream++ = 'v';
        stream = AppendDecLong(stream, value);
      } else if ((operand->flags & PPC_OPERAND_RELATIVE) != 0) {
        *stream++ = '0';
        *stream++ = 'x';
        stream = AppendHexU64(stream, (unsigned long long)(memaddr + value));
      } else if ((operand->flags & PPC_OPERAND_ABSOLUTE) != 0) {
        *stream++ = '0';
        *stream++ = 'x';
        stream = AppendHexU64(stream, (unsigned long long)((bfd_vma)value & 0xffffffff));
      } else if ((operand->flags & PPC_OPERAND_CR) == 0 || (dialect & PPC_OPCODE_PPC) == 0) {
        stream = AppendDecLong(stream, value);
      } else if (operand->bitm == 7) {
        *stream++ = 'c';
        *stream++ = 'r';
        stream = AppendDecLong(stream, value);
      } else {
        static const char* const kCRBitNames[4] = {"lt", "gt", "eq", "so"};
        int cr = (int)(value >> 2);
        int cc = (int)(value & 3);
        if (cr != 0) {
          stream = AppendStr(stream, "4*cr");
          stream = AppendDecLong(stream, cr);
          *stream++ = '+';
        }
        stream = AppendStr(stream, kCRBitNames[cc]);
      }

      if (need_paren) {
        *stream++ = ')';
        need_paren = 0;
      }

      if ((operand->flags & PPC_OPERAND_PARENS) == 0) {
        need_comma = 1;
      } else {
        *stream++ = '(';
        need_paren = 1;
      }
    }

    if (format_op_str) {
      *stream = '\0';
    }
    return 4;
  }

  if ((dialect & PPC_OPCODE_ANY) != 0) {
    dialect = ~PPC_OPCODE_ANY;
    goto again;
  }

  oinsn->opcode = 0;
  if (format_op_str) {
    stream = AppendStr(stream, ".long 0x");
    stream = AppendHexU64(stream, (unsigned long long)insn);
    *stream = '\0';
  }
  return 4;
}

/**
 * Reports whether every operand extractor of a table entry accepts an instruction word.
 *
 * @param dialect The PPC_OPCODE_* bits being decoded for.
 * @return 1 when no extractor flags the word invalid, otherwise 0.
 */
int AreOperandsValid(const struct powerpc_opcode* entry, unsigned long code, int dialect) {
  int invalid = 0;
  const unsigned char* opindex;
  for (opindex = entry->operands; *opindex != 0; opindex++) {
    const struct powerpc_operand* operand = powerpc_operands + *opindex;
    if (operand->extract)
      (*operand->extract)(code, dialect, &invalid);
  }
  return invalid == 0;
}

int OperandRegisterClass(const struct powerpc_opcode* entry, unsigned position) {
  unsigned index;
  unsigned long flags;
  if (position >= sizeof(entry->operands))
    return 0;
  for (index = 0; index <= position; index++) {
    if (entry->operands[index] == 0)
      return 0;
  }
  flags = powerpc_operands[entry->operands[position]].flags;
  if ((flags & PPC_OPERAND_FAKE) != 0)
    return 0;
  if ((flags & PPC_OPERAND_GPR) != 0)
    return 1;
  if ((flags & PPC_OPERAND_GPR_0) != 0)
    return 2;
  if ((flags & PPC_OPERAND_FPR) != 0)
    return 3;
  if ((flags & PPC_OPERAND_VR) != 0)
    return 4;
  return 0;
}
