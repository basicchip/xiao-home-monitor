#ifndef WEB_TEMPLATE_H
#define WEB_TEMPLATE_H
// Pairs web_template.c (the <?web ?> page-templating engine).  Included by
// fat_serve.c (the render hook) and basic_web.c (the WPRINTF sink) -- and that
// include is also what makes the MakeItC dep-walker pull web_template.c into the
// build (a .c with no matching .h is otherwise skipped; the build_rp2350_wifi.bat
// lists it explicitly, but the GUI/CLI walker keys off the header).
#include <stdint.h>

// Rendered-page buffer. A <?web ?> page whose SOURCE is PAGE_BUF_SZ or more is
// served raw (tags unrendered); rendered output stops at PAGE_BUF_SZ - 1.
// 32 KB fits the RP2350W's core 0 RAM (384 KB, ~43 KB left for the stack);
// a build with RAM to spare overrides it (the ESP32 hub sets 64 KB in
// coridium_web/CMakeLists.txt).
#ifndef PAGE_BUF_SZ
#define PAGE_BUF_SZ   32768
#endif
// Unbounded writers (WPRINTF, the ARM web_printf: printf.c's f_sprintf has no
// length limit) only START below PAGE_BUF_SZ - 1; one call may run past it, into
// this slack, and is then cut back. One call's output must stay under this --
// easy, since a BASIC string is at most 256 bytes.
#define PAGE_BUF_SLACK 2048

// ---- symbol-backend contract -----------------------------------------------
// The <?web ?> engine is symbol-source-agnostic: it resolves names through the
// two functions below, which EACH BUILD supplies for its own table --
//   BASIC: sym_table.c   (the PC compiler's flash symbol table, f_table-based)
//   C:     e.g. webdemo.c (a plain named array; addresses known at link time)
// sym_t mirrors the BASIC compiler's 16-bit type bitfield; a C backend fills it
// with the subset it exposes (int scalars + callables -- see webdemo.c).
typedef struct { uint16_t type; uint32_t addr; uint16_t count; } sym_t;
#define SYM_FSUB   0x8000u   // callable (function/sub); low 2 bits = return type
#define SYM_ARRAY  0x0010u   // array
#define SYM_BASE   0x0003u   // base type: 1 int, 2 byte/string, 3 float
enum { SYM_INT = 1, SYM_STRING = 2, SYM_FLOAT = 3 };

// C scalar int refinements (BASIC leaves these 0 == signed 4-byte, back-compatible).
// The C symbol scanner (bin/websym_scan.py) sets them so a sized + sign-correct
// load/store is possible on char/int16/unsigned globals.  Only on SYM_INT scalars.
#define SYM_WIDTH    0x0060u   // int byte-width field:
#define SYM_W4       0x0000u   //   4 bytes (default / BASIC)
#define SYM_W1       0x0020u   //   1 byte  (char / int8)
#define SYM_W2       0x0040u   //   2 bytes (short / int16)
#define SYM_UNSIGNED 0x0080u   // set => unsigned int (clear => signed)

// csym_t -- one entry of a C program's web symbol table (the C analog of the BASIC
// flash table).  The MiC-generated web_symtab.c defines `web_csym[]`/`web_csym_n`;
// webdemo.c carries a weak empty fallback.  count = string byte-capacity / array
// element count / callable arg count (0 for plain scalars).
typedef struct { const char *name; uint16_t type; uint32_t addr; uint16_t count; } csym_t;
extern const csym_t web_csym[];
extern const int     web_csym_n;

// Look up `name`: fill *out, return 1 on a hit (0 = no match).  `next` (if not
// NULL) receives the cursor just past a callable's record -- where its packed
// parameter records begin (BASIC only; a C int table leaves it NULL).
int     sym_lookup_at(const char *name, sym_t *out, const uint8_t **next);
int32_t call_basic(uint32_t entry);                  // run a callable (no args); returns its value
// call_basic_argv -- run a callable passing argc int args via the register ABI.
// BASIC writes args to param memory slots (sym_lookup_at's `next`) and never uses
// this (its call_basic suffices); C params are register-passed, so the C backend
// implements this and the engine calls it for C callables.  argc <= 4.
int32_t call_basic_argv(uint32_t entry, int32_t *argv, int argc);
// call_basic_str -- run a no-arg STRING-returning callable and return a valid
// char*.  NOT the same as (char*)call_basic(entry): a BASIC FUNCTION AS STRING
// builds its result in STR_ACCUM and leaves reg_accum holding whatever it last
// touched, so the BASIC backend calls call_basic() then reads STR_ACCUM; the C
// backend's functions return a real pointer in r0, so it just casts call_basic()'s
// result. Always go through this for a SYM_STRING callable -- never cast
// call_basic()'s return directly.
char *call_basic_str(uint32_t entry);

// Sized + sign-correct scalar int access honoring the SYM_W*/SYM_UNSIGNED bits
// (BASIC always uses signed 4-byte, so these reduce to plain int32 there).
// Shared by the engine and a C backend's CGI.  Float is just *(float*)addr;
// a string is the char* at addr.
int     web_elem_size(uint16_t type);                // array element stride (1/2/4; float=4)
int32_t web_iload(uint32_t addr, uint16_t type);     // sized + signed int load
void    web_istore(uint32_t addr, uint16_t type, int32_t v);

// web_printf -- append formatted text into the page at the current cursor (the C
// analog of BASIC's WPRINTF built-in).  Same format specifiers as sprintf.
// Output past PAGE_BUF_SZ - 1 is dropped (see PAGE_BUF_SLACK).  A C "web sub"
// (a callable in the symbol table) calls this to emit a block into the page.
int32_t web_printf(const char *fmt, ...);

extern char page_buf[];                              // the rendered page (served by fat_serve), PAGE_BUF_SZ + PAGE_BUF_SLACK
extern int  web_out;                                 // shared write cursor into page_buf (WPRINTF appends here)

int  web_has_tag(const char *s, int len);            // does this page contain a <?web tag?
int  web_render_page(const char *src, int srclen);   // render src -> page_buf, return length
const char *web_render_impl(const char *src, int len, int *out_len);  // web_hooks.h render hook impl
#endif // WEB_TEMPLATE_H
