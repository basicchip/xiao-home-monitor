#!/usr/bin/env python3
# ============================================================================
#  websym_scan.py -- generate the C web-symbol table for the W-variant <?web ?>
#  engine, by reading DWARF from the user program's -g objects.
#
#  MiC launches this (it is NOT part of MiC): MiC filters its ProjectFiles down
#  to the user .c files (dropping .h and anything under defaultINCpaths) and
#  passes the matching -g OBJECTS here.  We read each object's DWARF and emit a
#  STANDALONE web_symtab.c -- extern decls of the exposed symbols + a
#  `const csym_t web_csym[]` (and web_csym_n) the firmware backend walks.  MiC
#  compiles + links it; webdemo.c carries a weak empty web_csym[] that this
#  strong definition overrides (so a scan-skipped build still links).
#  Skipped for BASIC builds (those use the PC-compiler symbol dump instead).
#
#  WHAT IS EXPOSED (the "user surface"):
#    - EXTERNAL-linkage (non-static) globals and functions only.  Make anything
#      internal `static` to hide it.  The program entry (main_embedded / main)
#      is always excluded; add more with --exclude.
#    - globals: integer scalars (char/int16/int32, signed/unsigned), float,
#      char[] strings, and int/float arrays.  POINTERS, structs/unions are
#      SKIPPED (a pointer over HTTP would be a deref-a-bogus-address crash).
#    - functions: zero-arg, returning void / int / float / string (char*).
#      Functions WITH parameters are skipped for now (arg binding + the per-arg
#      records come in a later pass; calling them arg-less would feed garbage).
#
#  TYPE ENCODING (16-bit `type`, mirrors web_template.h; BASIC leaves the int
#  width/sign bits 0 == signed 4-byte, so this is back-compatible):
#    base (low 2 bits): 1=int 2=string 3=float ; 0x10 array ; 0x8000 callable
#    int width  : 0x00=4  0x20=1  0x40=2   (SYM_W4/W1/W2)
#    int sign   : 0x80 set => unsigned      (SYM_UNSIGNED)
#  csym_t.count: string -> byte capacity ; array -> element count ; else 0.
#
#  Usage:  websym_scan.py OBJ [OBJ ...] [-o web_symtab.inc] [--exclude a,b]
#  Needs: pyelftools  (pip install pyelftools).
# ============================================================================
import sys, argparse
from elftools.elf.elffile import ELFFile
from elftools.common.exceptions import ELFError
from elftools.elf.relocation import RelocationHandler

# ---- Xtensa (ESP32 / ESP32-S3) relocation support ---------------------------
# pyelftools (0.33) has no Xtensa relocation recipes, so get_dwarf_info() on a
# -g Xtensa .o dies with "Unsupported relocation type: 1". DWARF sections only
# use a few: R_XTENSA_32 (S + A), NONE, and the label-difference families
# DIFF8/16/32 and (newer binutils) PDIFF/NDIFF 8/16/32 -- those are already
# correct in the object; the reloc exists only so the linker can fix them up
# after relaxation. Handle those here; ARM objects never reach this branch.
_XT_SIZES = {0: 0, 1: 4,                            # NONE, 32
             17: 1, 18: 2, 19: 4,                   # DIFF8/16/32
             57: 1, 58: 2, 59: 4,                   # PDIFF8/16/32
             60: 1, 61: 2, 62: 4}                   # NDIFF8/16/32
_orig_do_apply = RelocationHandler._do_apply_relocation

# ---- RISC-V (ESP32-C6 / -C3 / -H2) relocation support ------------------------
# pyelftools (0.33) has no RISC-V recipes either. In DWARF sections gcc emits
# R_RISCV_32/64 (S + A) for section offsets, and ADD/SUB/SET pairs for label
# differences (lengths, high_pc) -- the assembler can't fold those because
# linker relaxation may move the labels. RELA: the value is in r_addend and the
# field starts at 0, so each recipe works on what is in place.
#   rtype: (size, op)   op: '=' S+A, '+' in-place + S+A, '-' in-place - (S+A)
_RV_RELOCS = {0: (0, None), 1: (4, '='), 2: (8, '='),
              33: (1, '+'), 34: (2, '+'), 35: (4, '+'), 36: (8, '+'),   # ADD8..64
              37: (1, '-'), 38: (2, '-'), 39: (4, '-'), 40: (8, '-'),   # SUB8..64
              43: (0, None), 51: (0, None),                             # ALIGN, RELAX
              52: (1, '-6'), 53: (1, '=6'),                             # SUB6, SET6
              54: (1, '='), 55: (2, '='), 56: (4, '=')}                 # SET8/16/32

def _riscv_apply(self, stream, reloc, symtab):
    rtype = reloc['r_info_type']
    size, op = _RV_RELOCS.get(rtype, (None, None))
    if size is None:
        raise ELFError('websym_scan: unsupported RISC-V relocation type %d' % rtype)
    if not op:
        return
    sa = symtab.get_symbol(reloc['r_info_sym'])['st_value'] + reloc['r_addend']
    stream.seek(reloc['r_offset'])
    inplace = int.from_bytes(stream.read(size), 'little')
    bits = 8 * size
    if op == '=':
        val = sa
    elif op == '+':
        val = inplace + sa
    elif op == '-':
        val = inplace - sa
    else:                                            # 6-bit fields: keep the top 2 bits
        low = (sa if op == '=6' else (inplace & 0x3F) - sa) & 0x3F
        val = (inplace & 0xC0) | low
    stream.seek(reloc['r_offset'])
    stream.write((val & ((1 << bits) - 1)).to_bytes(size, 'little'))

def _xtensa_aware_apply(self, stream, reloc, symtab):
    if self.elffile['e_machine'] == 'EM_RISCV':
        return _riscv_apply(self, stream, reloc, symtab)
    if self.elffile['e_machine'] != 'EM_XTENSA':
        return _orig_do_apply(self, stream, reloc, symtab)
    rtype = reloc['r_info_type']
    size = _XT_SIZES.get(rtype)
    if size is None:
        raise ELFError('websym_scan: unsupported Xtensa relocation type %d' % rtype)
    if rtype != 1:
        return                                       # NONE / DIFFn: leave as-is
    # Xtensa gas keeps the offset IN PLACE and emits r_addend = 0 (verified on
    # IDF 6.1 gcc output), so R_XTENSA_32 = in-place + S + A -- overwriting with
    # S + A alone zeroes every .debug_str offset.
    sym_value = symtab.get_symbol(reloc['r_info_sym'])['st_value']
    st = self.elffile.structs.Elf_word('')
    stream.seek(reloc['r_offset'])
    inplace = st.parse(stream.read(4))
    val = (inplace + sym_value + reloc['r_addend']) & 0xFFFFFFFF
    stream.seek(reloc['r_offset'])
    stream.write(st.build(val))

RelocationHandler._do_apply_relocation = _xtensa_aware_apply

# ---- SYM_* bits (keep in lockstep with web_template.h) ----------------------
SYM_FSUB, SYM_ARRAY, SYM_BASE = 0x8000, 0x0010, 0x0003
SYM_INT, SYM_STRING, SYM_FLOAT = 1, 2, 3
SYM_W4, SYM_W1, SYM_W2, SYM_UNSIGNED = 0x0000, 0x0020, 0x0040, 0x0080

# DWARF base-type encodings (DW_ATE_*)
ATE_BOOL, ATE_FLOAT, ATE_SIGNED, ATE_SIGNED_CHAR, ATE_UNSIGNED, ATE_UNSIGNED_CHAR = \
    0x02, 0x04, 0x05, 0x06, 0x07, 0x08


def attr(die, name, default=None):
    a = die.attributes.get(name)
    return a.value if a is not None else default


def strip(die):
    """Follow typedef / const / volatile / restrict to the real type DIE."""
    skip = {'DW_TAG_typedef', 'DW_TAG_const_type', 'DW_TAG_volatile_type',
            'DW_TAG_restrict_type'}
    while die is not None and die.tag in skip:
        if 'DW_AT_type' not in die.attributes:
            return None                      # e.g. `const void`
        die = die.get_DIE_from_attribute('DW_AT_type')
    return die


def type_of(die):
    return strip(die.get_DIE_from_attribute('DW_AT_type')) \
        if 'DW_AT_type' in die.attributes else None


def scalar_bits(t):
    """A base type DIE -> (type_bits, kind) for a scalar, or None to skip."""
    if t is None or t.tag != 'DW_TAG_base_type':
        return None
    enc = attr(t, 'DW_AT_encoding')
    size = attr(t, 'DW_AT_byte_size', 0)
    if enc == ATE_FLOAT:
        return (SYM_FLOAT, 'float') if size == 4 else None   # single only (skip double)
    if enc in (ATE_SIGNED, ATE_SIGNED_CHAR, ATE_UNSIGNED, ATE_UNSIGNED_CHAR, ATE_BOOL):
        bits = SYM_INT
        bits |= {1: SYM_W1, 2: SYM_W2, 4: SYM_W4}.get(size, SYM_W4)
        if enc in (ATE_UNSIGNED, ATE_UNSIGNED_CHAR, ATE_BOOL):
            bits |= SYM_UNSIGNED
        return (bits, 'int')
    return None


def is_char(t):
    return (t is not None and t.tag == 'DW_TAG_base_type'
            and attr(t, 'DW_AT_encoding') in (ATE_SIGNED_CHAR, ATE_UNSIGNED_CHAR)
            and attr(t, 'DW_AT_byte_size', 0) == 1)


def array_len(t):
    """element count of a 1-D array DIE (product of subranges), or None."""
    n = 1
    seen = False
    for c in t.iter_children():
        if c.tag != 'DW_TAG_subrange_type':
            continue
        if 'DW_AT_count' in c.attributes:
            n *= attr(c, 'DW_AT_count'); seen = True
        elif 'DW_AT_upper_bound' in c.attributes:
            ub = attr(c, 'DW_AT_upper_bound')
            if not isinstance(ub, int):
                return None                  # variable-length array
            n *= ub + 1; seen = True
        else:
            return None                      # unsized [] -> no capacity known
    return n if seen else None


def classify_var(die):
    """A DW_TAG_variable -> (type_bits, count) to expose, or None to skip."""
    t = type_of(die)
    if t is None:
        return None
    if t.tag == 'DW_TAG_array_type':
        el = strip(t.get_DIE_from_attribute('DW_AT_type')) if 'DW_AT_type' in t.attributes else None
        n = array_len(t)
        if n is None:
            return None
        if is_char(el):                      # char[]  -> string (count = capacity bytes)
            return (SYM_STRING, n)
        sb = scalar_bits(el)                 # int[]/float[] -> array (count = elements)
        if sb is not None:
            return (SYM_ARRAY | (sb[0] & SYM_BASE) | (sb[0] & ~SYM_BASE if sb[1] == 'int' else 0), n)
        return None                          # array of ptr/struct -> skip
    sb = scalar_bits(t)                      # plain scalar int/float
    return (sb[0], 0) if sb is not None else None   # ptr/struct/etc -> skip


def return_bits(die):
    """callable return type -> base bits (0=void, or SYM_INT/FLOAT/STRING)."""
    if 'DW_AT_type' not in die.attributes:
        return 0                             # void
    t = strip(die.get_DIE_from_attribute('DW_AT_type'))
    if t is None:
        return 0
    if t.tag == 'DW_TAG_pointer_type':       # char* return -> string
        pt = strip(t.get_DIE_from_attribute('DW_AT_type')) if 'DW_AT_type' in t.attributes else None
        return SYM_STRING if is_char(pt) else None   # other pointer returns -> skip
    sb = scalar_bits(t)
    return (sb[0] & SYM_BASE) if sb is not None else None


def macros(bits):
    """Render a type bitmask as readable SYM_* | ... tokens."""
    out = []
    if bits & SYM_FSUB:
        out.append('SYM_FSUB')
    if bits & SYM_ARRAY:
        out.append('SYM_ARRAY')
    base = bits & SYM_BASE
    if base:                                          # void callable has base 0 -> no token
        out.append({SYM_INT: 'SYM_INT', SYM_STRING: 'SYM_STRING', SYM_FLOAT: 'SYM_FLOAT'}[base])
    if base == SYM_INT and not (bits & SYM_FSUB):          # width/sign only on int scalars/arrays
        w = bits & 0x60
        if w == SYM_W1: out.append('SYM_W1')
        elif w == SYM_W2: out.append('SYM_W2')
        if bits & SYM_UNSIGNED: out.append('SYM_UNSIGNED')
    return ' | '.join(out)


def scan(objs, exclude):
    rows, seen = [], set()
    for path in objs:
        with open(path, 'rb') as f:
            try:
                elf = ELFFile(f)
            except ELFError:
                print(f"websym_scan: {path}: not an ELF object", file=sys.stderr); continue
            if not elf.has_dwarf_info():
                print(f"websym_scan: {path}: no DWARF (compile with -g)", file=sys.stderr); continue
            dw = elf.get_dwarf_info()
            for cu in dw.iter_CUs():
                for die in cu.get_top_DIE().iter_children():
                    name = attr(die, 'DW_AT_name')
                    if not name:
                        continue
                    name = name.decode() if isinstance(name, bytes) else name
                    if name in exclude or name in seen:
                        continue
                    if not attr(die, 'DW_AT_external'):                 # statics hidden
                        continue
                    if attr(die, 'DW_AT_declaration'):                  # decl, not def
                        continue
                    if die.tag == 'DW_TAG_variable':
                        c = classify_var(die)
                        if c is None:
                            continue
                        bits, count = c
                        rows.append((name, bits, count, False)); seen.add(name)
                    elif die.tag == 'DW_TAG_subprogram':
                        if 'DW_AT_low_pc' not in die.attributes:        # no body (decl/inline)
                            continue
                        if any(ch.tag == 'DW_TAG_unspecified_parameters'
                               for ch in die.iter_children()):
                            continue                                   # varargs -> skip
                        # args are register-passed as int32: only all-int params, <= 4
                        params = [ch for ch in die.iter_children()
                                  if ch.tag == 'DW_TAG_formal_parameter']
                        if len(params) > 4:
                            continue
                        ok = True
                        for pdie in params:
                            sb = scalar_bits(type_of(pdie))
                            if sb is None or sb[1] != 'int':           # float/string/ptr/struct param -> skip fn
                                ok = False; break
                        if not ok:
                            continue
                        rb = return_bits(die)
                        if rb is None:
                            continue                                   # ptr/struct return -> skip
                        rows.append((name, SYM_FSUB | rb, len(params), True)); seen.add(name)  # count = arg count
    return rows


def ctype(bits):
    """C type string for a scalar / array-element (for the extern decl)."""
    base = bits & SYM_BASE
    if base == SYM_FLOAT:  return 'float'
    if base == SYM_STRING: return 'char'
    w = bits & 0x60                                       # int width
    if w == SYM_W1: return 'unsigned char'  if (bits & SYM_UNSIGNED) else 'signed char'
    t = 'short' if w == SYM_W2 else 'int'
    return ('unsigned ' + t) if (bits & SYM_UNSIGNED) else t


def extern_decl(name, bits, count, is_fn):
    """An `extern` declaration so &name / name resolves in the generated TU."""
    if is_fn:
        ret = {0: 'void', SYM_INT: 'int', SYM_FLOAT: 'float', SYM_STRING: 'char *'}[bits & SYM_BASE]
        params = 'void' if count == 0 else ', '.join(['int'] * count)   # args are all int (scanner-enforced)
        return f'extern {ret} {name}({params});'
    if (bits & SYM_BASE) == SYM_STRING:
        return f'extern char {name}[{count}];'
    if bits & SYM_ARRAY:
        return f'extern {ctype(bits)} {name}[{count}];'
    return f'extern {ctype(bits)} {name};'


def emit(rows, out):
    # STANDALONE translation unit: extern decls of the exposed user symbols + the
    # web symbol table.  MiC compiles + links this; webdemo.c carries a weak empty
    # web_csym[]/web_csym_n that this strong definition overrides.
    w = out.write
    w("// generated by bin/websym_scan.py -- DO NOT EDIT.\n")
    w('#include "web_template.h"   // csym_t + the SYM_* macros\n\n')
    if not rows:
        w("\nconst csym_t web_csym[] = { { 0, 0, 0, 0 } };  // (no exposed symbols)\n")
        w("const int web_csym_n = 0;\n")
        return
    for name, bits, count, is_fn in rows:
        w(extern_decl(name, bits, count, is_fn) + "\n")
    w("\nconst csym_t web_csym[] = {\n")
    width = max([len(n) for n, *_ in rows] + [0])
    for name, bits, count, is_fn in rows:
        ref = name if is_fn else '&' + name
        w(f'    {{ "{name}",{" " * (width - len(name))} {macros(bits)},'
          f' (uint32_t)(uintptr_t){ref}, {count} }},\n')
    w("};\n")
    w("const int web_csym_n = (int)(sizeof(web_csym) / sizeof(web_csym[0]));\n")


def main():
    ap = argparse.ArgumentParser(description="emit web_symtab.c from -g user objects")
    ap.add_argument('objects', nargs='+', help="the user .c files' -g object files")
    ap.add_argument('-o', '--output', help="output .c (default: stdout)")
    # defaults: the entry point + the reserved C web-backend contract names (those
    # are framework functions a C backend implements, never user web symbols;
    # call_basic in particular has an int param and would otherwise be exposed).
    ap.add_argument('--exclude', default='main,main_embedded,call_basic,call_basic_argv,sym_lookup_at,web_user_setup,web_user_loop',
                    help="comma-separated symbol names to never expose")
    a = ap.parse_args()
    rows = scan(a.objects, set(x for x in a.exclude.split(',') if x))
    out = open(a.output, 'w') if a.output else sys.stdout
    try:
        emit(rows, out)
    finally:
        if a.output:
            out.close()
    print(f"websym_scan: {len(rows)} symbol(s) -> {a.output or 'stdout'}", file=sys.stderr)


if __name__ == '__main__':
    main()
