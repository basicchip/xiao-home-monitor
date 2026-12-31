//////////////////////////////////////////////////////////////////////////
//
//  web_template.c -- <?web ?> page templating for the W variant.  DRAFT.
//
//  A served page may embed three verbs, all resolved against the on-chip symbol
//  table (sym_table.c) -- NO on-chip compiler, NO loops, NO operator precedence:
//
//     <?web EXPR ?>                substitute EXPR's value into the page
//     <?web name = EXPR ?>         assign (write a global / array element)
//     <?web if EXPR ?> ... <?web elseif EXPR ?> ... <?web else ?> ... <?web endif ?>
//
//  EXPR is a FLAT left-to-right, equal-precedence, no-paren-grouping expression
//  (see eval_expr): operands are number literals, symbol values, array elements
//  name[i]/name(i), and function calls; operators + - * / and > < >= <= = <>.
//  GOTCHA (document for page authors): no precedence -> `a + b * c` is `(a+b)*c`.
//  Push anything hairy into a BASIC/C function and call it.
//
//  Two ways a routine produces page output:
//    - a FUNCTION returns a value -> substituted (%d/%f/%s).
//    - a SUB emits with WPRINTF -> WPRINTF (basic_web.c) points f_sprintf straight
//      at page_buf + web_out and lets it fill in place, so a routine renders a
//      whole block (e.g. a table).  PRINTF stays hardwired to USB; web output is
//      explicit via WPRINTF (no channel redirect).
//
//  --------------------------------------------------------------------------
//  WIRING CHECKLIST (the firmware plumbing left to do):
//    1. DONE: sym_t + the SYM_* masks + the sym_lookup_at()/call_basic() backend
//       contract live in web_template.h, shared by the engine and EVERY symbol
//       backend (sym_table.c for BASIC, webdemo.c for C) -- so this one engine
//       renders both BASIC and C pages; the backend just maps names to addresses.
//    2. WPRINTF built-in (basic_web.c, f_table[66]): formats like SPRINTF but
//       points f_sprintf at page_buf + web_out (fills in place, advances the
//       cursor).  Web-emitting SUBs use WPRINTF; PRINTF stays hardwired to USB.
//    3. fat_serve.c fs_open_custom(): after locating the flash page (fdata,size),
//          if ((int)size < PAGE_BUF_SZ && web_has_tag(fdata, size)) {
//              file->len = file->index = web_render_page(fdata, size);
//              file->data = page_buf;
//          } else { ...existing zero-copy... }
//       (keep the requested .html name so content-type stays text/html.)
//    4. Build: add web_template.c to the RP2350W firmware build (alongside
//       sym_table.c / fat_serve.c).
//    5. cgi_var (sym_table.c) can later call eval into cgi_buf to share this
//       evaluator for /?EXPR -- not required for pages.
//
//  LIMITS / TODO: single static page_buf (one render at a time, like cgi_buf);
//  string operands only as a SOLE operand (no string concat in arithmetic yet);
//  function args inside an expression are themselves operands (no nested exprs).
//
//////////////////////////////////////////////////////////////////////////
#include <stdint.h>
#include "web_template.h"           // our own public decls (match the defs below)

// PAGE_BUF_SZ / PAGE_BUF_SLACK: web_template.h
#define MAX_IF_DEPTH  8

// sym_t, the SYM_* masks, and the sym_lookup_at()/call_basic() backend contract
// now live in web_template.h (shared with each build's symbol table).
extern int32_t sprintf(char *out, const char *fmt, ...);                          // printf.c
extern uint32_t cpu_micros(void);
extern uint32_t g_last_latency_ms;   // basic_runtime.c -- read by LASTLATENCY()

static inline int sym_base(uint16_t t)     { return t & SYM_BASE; }
static inline int sym_is_call(uint16_t t)  { return (t & SYM_FSUB) != 0; }
static inline int sym_is_arr(uint16_t t)   { return (t & SYM_ARRAY) && !(t & SYM_FSUB) && (t & SYM_BASE) != SYM_STRING; }

static inline uint16_t rd16(const uint8_t *p){ return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p){ return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }

// ===========================================================================
// page_buf + the shared output cursor.  web_putc() is the bounded sink for the
// scanner's literal-text copy and tag substitutions.  WPRINTF (basic_web.c)
// writes directly into page_buf+web_out via f_sprintf instead -- it shares the
// same cursor, so its output interleaves correctly with the scan.
// ===========================================================================
char page_buf[PAGE_BUF_SZ + PAGE_BUF_SLACK];
int  web_out;                                   // current write index into page_buf

static void web_putc(char c) { if (web_out < PAGE_BUF_SZ - 1) page_buf[web_out++] = c; }
static void emit_str(const char *s)   { while (*s) web_putc(*s++); }
static void emit_int(int32_t v)       { char b[16]; sprintf(b, "%d", v); emit_str(b); }
static void emit_flt(float v)         { char b[24]; sprintf(b, "%f", v); emit_str(b); }

// web_printf -- C "web sub" page emitter (the C analog of BASIC's WPRINTF).  Same
// idiom as printf.c's sprintf (varg = the stack args after `format`), but the sink
// is page_buf at the current cursor: f_sprintf advances `out` in place, so the
// output interleaves with the scan and one call can emit a whole block.  Bounded
// like WPRINTF: starts only below PAGE_BUF_SZ - 1, cut back after (PAGE_BUF_SLACK).
// Reading varargs off &format relies on the ARM AAPCS stack layout; a hosted
// port whose ABI passes varargs in registers (ESP32 Xtensa) defines
// WEB_PRINTF_EXTERNAL and supplies a vsnprintf-based web_printf instead.
#ifndef WEB_PRINTF_EXTERNAL
extern int32_t f_sprintf(char **out, int32_t *varg);    // printf.c core
int32_t web_printf(const char *format, ...) {
    int32_t *varg = (int32_t *)(&format);
    if (web_out >= PAGE_BUF_SZ - 1) return 0;            // page full: drop
    char *out = page_buf + web_out;
    int32_t n = f_sprintf(&out, varg);
    web_out = (int)(out - page_buf);                     // advance past what was written (NUL not counted)
    if (web_out > PAGE_BUF_SZ - 1) {                     // ran into the slack: cut back
        web_out = PAGE_BUF_SZ - 1;
        page_buf[web_out] = 0;
    }
    return n;
}
#endif

// ---- a runtime value: integer or float (BASIC's two numeric kinds) ----------
typedef struct { int isf; int32_t i; float f; } val;
static val   vint(int32_t x){ val v; v.isf=0; v.i=x; v.f=0; return v; }
static val   vflt(float x)  { val v; v.isf=1; v.i=0; v.f=x; return v; }
static float as_f(val v)    { return v.isf ? v.f : (float)v.i; }

// ---- sized + sign-correct int access (SYM_W*/SYM_UNSIGNED) -------------------
// BASIC always uses signed 4-byte (width bits 0), so these reduce to int32 there.
// Shared with a C backend's CGI via web_template.h.
int web_elem_size(uint16_t type) {
    if ((type & SYM_BASE) == SYM_FLOAT) return 4;
    switch (type & SYM_WIDTH) { case SYM_W1: return 1; case SYM_W2: return 2; default: return 4; }
}
int32_t web_iload(uint32_t addr, uint16_t type) {
    int uns = type & SYM_UNSIGNED;
    switch (type & SYM_WIDTH) {
        case SYM_W1: return uns ? (int32_t)*(uint8_t *)(uintptr_t)addr  : (int32_t)*(int8_t  *)(uintptr_t)addr;
        case SYM_W2: return uns ? (int32_t)*(uint16_t *)(uintptr_t)addr : (int32_t)*(int16_t *)(uintptr_t)addr;
        default:     return *(int32_t *)(uintptr_t)addr;
    }
}
void web_istore(uint32_t addr, uint16_t type, int32_t v) {
    switch (type & SYM_WIDTH) {
        case SYM_W1: *(uint8_t  *)(uintptr_t)addr = (uint8_t)v;  break;
        case SYM_W2: *(uint16_t *)(uintptr_t)addr = (uint16_t)v; break;
        default:     *(int32_t  *)(uintptr_t)addr = v;           break;
    }
}

// ---- operator codes ---------------------------------------------------------
enum { OP_ADD='+', OP_SUB='-', OP_MUL='*', OP_DIV='/', OP_MOD='%',
       OP_GT=256, OP_LT, OP_GE, OP_LE, OP_EQ, OP_NE, OP_NONE };

// ===========================================================================
// Small parse cursor over the expression text.
// ===========================================================================
static void skip_ws(const char **p){ while (**p==' '||**p=='\t') (*p)++; }

// Read a bare identifier into id[]; returns its length.
static int read_ident(const char **p, char *id, int cap){
    int n=0; const char *q=*p;
    while ((*q>='a'&&*q<='z')||(*q>='A'&&*q<='Z')||(*q>='0'&&*q<='9')||*q=='_'||*q=='$'){
        if (n<cap-1) id[n++]=*q;
        q++;
    }
    id[n]=0; *p=q; return n;
}

// Read the next operator (1-2 chars) or OP_NONE; advances past it.
static int read_op(const char **p){
    skip_ws(p); char c=**p; const char *q=*p;
    switch (c){
        case '+': case '-': case '*': case '/': case '%': *p=q+1; return c;
        case '>': if (q[1]=='='){ *p=q+2; return OP_GE; } *p=q+1; return OP_GT;
        case '<': if (q[1]=='='){ *p=q+2; return OP_LE; }
                  if (q[1]=='>'){ *p=q+2; return OP_NE; } *p=q+1; return OP_LT;
        case '=': if (q[1]=='='){ *p=q+2; } else { *p=q+1; } return OP_EQ;
        default:  return OP_NONE;
    }
}

static val eval_expr(const char **p);   // fwd

// Call a BASIC routine.  Emit-style SUBs write their output with WPRINTF, which
// formats straight into page_buf (basic_web.c) -- so there's no channel redirect.
static int32_t web_call(uint32_t entry){ return call_basic(entry); }

// Bind a function's comma args (each an operand expression) into its param slots,
// which follow the callable record at `pp` (mirrors sym_table.c bind_args, but the
// values come from the evaluator instead of raw strings).
static void bind_arg_exprs(const uint8_t *pp, int nargs, const char **p){
    for (int k=0; k<nargs; k++){
        int len=0; while (pp[len]) len++;
        const uint8_t *r = pp + len + 1;
        uint16_t pt = rd16(r); r+=2;
        uint32_t pa = rd32(r); r+=4; r+=2;      // skip count
        pp = r;
        skip_ws(p);
        if (**p==')' || **p==0) break;
        val v = eval_expr(p);
        if (sym_base(pt)==SYM_FLOAT) *(float*)pa = as_f(v);
        else                         *(int32_t*)pa = v.isf ? (int32_t)v.f : v.i;
        skip_ws(p);
        if (**p==',') (*p)++;
    }
}

// Evaluate up to `count` (<=4) comma-separated arg expressions at *p into argv[]
// as int32, returning the count collected.  The C path uses this (its params are
// register-passed, not memory slots) instead of bind_arg_exprs.
static int collect_args(const char **p, int32_t *argv, int count){
    int n = 0;
    if (count > 4) count = 4;
    while (n < count){
        skip_ws(p);
        if (**p==')' || **p==0) break;
        val v = eval_expr(p);
        argv[n++] = v.isf ? (int32_t)v.f : v.i;
        skip_ws(p);
        if (**p==',') (*p)++;
    }
    return n;
}

// ---- operand: number | symbol | name[i]/name(i) | func / func(args) ---------
static val eval_operand(const char **p){
    skip_ws(p);
    char c = **p;

    // number literal (int or float; no exponent)
    if ((c>='0'&&c<='9') || (c=='.' && (*p)[1]>='0' && (*p)[1]<='9')){
        const char *q=*p; int32_t iv=0; while (*q>='0'&&*q<='9'){ iv=iv*10+(*q-'0'); q++; }
        if (*q=='.'){ float f=(float)iv, sc=0.1f; q++;
            while (*q>='0'&&*q<='9'){ f+=(*q-'0')*sc; sc*=0.1f; q++; } *p=q; return vflt(f); }
        *p=q; return vint(iv);
    }

    // identifier -> symbol / array element / call
    char id[40]; if (!read_ident(p, id, sizeof id)) { (*p)++; return vint(0); }
    char open=0; int32_t idx=0;
    if (**p=='[' || **p=='('){ open=**p; (*p)++; }   // subscript or arg-list opens

    sym_t s; const uint8_t *pcur=0;
    if (!sym_lookup_at(id, &s, &pcur)){
        if (open){ int d=1; while (**p && d){ if(**p=='['||**p=='(')d++; else if(**p==']'||**p==')')d--; (*p)++; } }
        return vint(0);                              // undefined -> 0
    }

    if (sym_is_call(s.type)){                        // function/sub call
        int32_t r;
        if (pcur){                                   // BASIC: args -> param memory slots
            if (open=='(' ){ if (s.count) bind_arg_exprs(pcur, s.count, p);
                             skip_ws(p); if (**p==')') (*p)++; }
            r = web_call(s.addr);
        } else {                                     // C: args -> register call
            int32_t av[4]; int ac = 0;
            if (open=='(' ){ if (s.count) ac = collect_args(p, av, s.count);
                             skip_ws(p); if (**p==')') (*p)++; }
            r = call_basic_argv(s.addr, av, ac);
        }
        return (sym_base(s.type)==SYM_FLOAT) ? vflt(*(float*)&r) : vint(r);
    }
    if (sym_is_arr(s.type)){                          // array element name[i]/name(i)
        if (open){ const char *q=*p; while (*q>='0'&&*q<='9'){ idx=idx*10+(*q-'0'); q++; }
                   *p=q; if (**p==']'||**p==')') (*p)++; }
        uint32_t e = s.addr + (uint32_t)idx * web_elem_size(s.type);   // sized stride (1/2/4)
        return (sym_base(s.type)==SYM_FLOAT) ? vflt(*(float*)(uintptr_t)e) : vint(web_iload(e, s.type));
    }
    // scalar
    if (sym_base(s.type)==SYM_FLOAT) return vflt(*(float*)(uintptr_t)s.addr);
    return vint(web_iload(s.addr, s.type));          // sized+signed; string-as-operand handled by caller
}

// ---- apply one operator (BASIC-ish promotion: float if either is float) -----
static val apply(val a, int op, val b){
    if (op>=OP_GT){                                  // comparison -> 0/1
        float x=as_f(a), y=as_f(b); int r=0;
        switch(op){ case OP_GT:r=x>y; break; case OP_LT:r=x<y; break;
                    case OP_GE:r=x>=y;break; case OP_LE:r=x<=y;break;
                    case OP_EQ:r=x==y;break; case OP_NE:r=x!=y;break; }
        return vint(r);
    }
    if (a.isf || b.isf){                             // float arithmetic
        float x=as_f(a), y=as_f(b), r=0;
        switch(op){ case OP_ADD:r=x+y;break; case OP_SUB:r=x-y;break;
                    case OP_MUL:r=x*y;break; case OP_DIV:r=(y!=0)?x/y:0; break; }
        return vflt(r);
    }
    int32_t x=a.i, y=b.i, r=0;                        // integer arithmetic
    switch(op){ case OP_ADD:r=x+y;break; case OP_SUB:r=x-y;break;
                case OP_MUL:r=x*y;break; case OP_DIV:r=y?x/y:0;break; case OP_MOD:r=y?x%y:0;break; }
    return vint(r);
}

// ---- flat, left-to-right, no precedence ------------------------------------
static val eval_expr(const char **p){
    val acc = eval_operand(p);
    for (;;){
        const char *save=*p;
        int op = read_op(p);
        if (op==OP_NONE){ *p=save; break; }
        acc = apply(acc, op, eval_operand(p));
    }
    return acc;
}

// ===========================================================================
// sym_eval -- evaluate ONE <?web ...?> body, appending the result to page_buf.
//   - bare string symbol/func (sole operand)  -> emit the string
//   - SUB call (void)                         -> redirect-call; output via PRINT
//   - name = EXPR                             -> assign; emit nothing
//   - otherwise                               -> numeric expr -> format
// ===========================================================================
static void store_to(sym_t *s, uint32_t addr, val v){
    if (sym_base(s->type)==SYM_FLOAT) *(float*)(uintptr_t)addr = as_f(v);
    else web_istore(addr, s->type, v.isf ? (int32_t)v.f : v.i);   // sized (1/2/4)
}

void sym_eval(const char *expr){
    const char *p = expr; skip_ws(&p);

    // Peek the leading reference: identifier + optional [i]/(i) subscript.  A '('
    // followed by a pure number then ')' is an array subscript; otherwise it's a
    // call arg-list (left for the SUB/operand path).
    char id[40]; const char *q = p; int n = read_ident(&q, id, sizeof id);
    int have_idx = 0, is_paren = 0; int32_t aidx = 0;
    if (n && (*q=='[' || *q=='(')){
        is_paren = (*q=='(');
        const char *r = q + 1; int any = 0;
        while (*r>='0' && *r<='9'){ aidx = aidx*10 + (*r-'0'); r++; any = 1; }
        if (any && (*r==']' || *r==')')){ have_idx = 1; q = r + 1; }   // numeric subscript
    }
    if (n){
        skip_ws(&q);
        sym_t s; const uint8_t *pc = 0; int known = sym_lookup_at(id, &s, &pc);

        // assignment:  name[=]EXPR  (reject '==', which is a comparison)
        if (known && !sym_is_call(s.type) && *q=='=' && q[1]!='='){
            const char *rhs = q + 1;
            val v = eval_expr(&rhs);
            store_to(&s, s.addr + (have_idx ? (uint32_t)aidx*web_elem_size(s.type) : 0), v);
            return;                                  // assignment emits nothing
        }
        // bare string (sole reference): scalar string or string-returning function
        if (known && *q==0 && !sym_is_arr(s.type) && sym_base(s.type)==SYM_STRING){
            char *r = sym_is_call(s.type) ? call_basic_str(s.addr) : (char *)(uintptr_t)s.addr;
            emit_str(r); return;
        }
        // void SUB called for its PRINT/WPRINTF output (sole reference)
        if (known && sym_is_call(s.type) && sym_base(s.type)==0){
            const char *cp = q;
            if (pc){                                 // BASIC: args -> param slots
                if (is_paren && *cp=='('){ cp++; if (s.count) bind_arg_exprs(pc, s.count, &cp); }
                web_call(s.addr);
            } else {                                 // C: args -> register call
                int32_t av[4]; int ac = 0;
                if (is_paren && *cp=='('){ cp++; if (s.count) ac = collect_args(&cp, av, s.count); }
                call_basic_argv(s.addr, av, ac);
            }
            return;                                  // SUB emits via WPRINTF -> page_buf
        }
    }

    // general case: flat numeric expression
    val v = eval_expr(&p);
    if (v.isf) emit_flt(v.f); else emit_int(v.i);
}

// truth of an expression for <?web if ?> -- nonzero / non-empty
int sym_truth(const char *expr){
    const char *p=expr; skip_ws(&p);
    char id[40]; const char *q=p; read_ident(&q, id, sizeof id); skip_ws(&q);
    if (*q==0){                                      // bare ref: handle string non-empty
        sym_t s; const uint8_t *pc=0;
        if (sym_lookup_at(id, &s, &pc) && !sym_is_call(s.type) && !sym_is_arr(s.type)
            && sym_base(s.type)==SYM_STRING)
            return *(char*)s.addr != 0;
    }
    val v = eval_expr(&p);
    return v.isf ? (v.f != 0.0f) : (v.i != 0);
}

// ===========================================================================
// Page scanner: copy literal text, evaluate <?web ?> tags, honor if/else.
// ===========================================================================
static int is_webtag(const char *p, int len){
    return len>=5 && p[0]=='<' && p[1]=='?' && p[2]=='w' && p[3]=='e' && p[4]=='b';
}
static int kw(const char *t, const char *w){ while(*w){ if(*t!=*w) return 0; t++; w++; } return 1; }
static int eqs(const char *t, const char *w){ while(*w){ if(*t!=*w) return 0; t++; w++; } return *t==0; }

// Public: does this page contain a <?web tag?  (size-gated by the caller.)
int web_has_tag(const char *s, int len){
    for (int i=0; i+5<=len; i++) if (is_webtag(s+i, len-i)) return 1;
    return 0;
}

// Public: render src -> page_buf, return length.  Call only when web_has_tag().
int web_render_page(const char *src, int srclen){
    web_out = 0;
    int i = 0;
    struct { unsigned char parent_emit, taken; } st[MAX_IF_DEPTH];
    int depth = 0, emit = 1;

    while (i < srclen && web_out < PAGE_BUF_SZ - 1){
        if (is_webtag(src+i, srclen-i)){
            i += 5;
            char expr[80]; int e=0;
            while (i < srclen && !(src[i]=='?' && i+1<srclen && src[i+1]=='>')){
                if (e < (int)sizeof(expr)-1) expr[e++]=src[i];
                i++;
            }
            expr[e]=0; if (i+1<srclen) i+=2;          // skip "?>"
            while (e>0 && (expr[e-1]==' '||expr[e-1]=='\t')) expr[--e]=0;   // trim trailing
            char *t=expr; while (*t==' '||*t=='\t') t++;                    // trim leading

            if (kw(t,"if ")){
                int c = emit ? sym_truth(t+3) : 0;    // don't evaluate if already hidden
                if (depth < MAX_IF_DEPTH){ st[depth].parent_emit=emit; st[depth].taken=c; emit=emit&&c; depth++; }
            } else if (kw(t,"elseif ")){
                if (depth){ int pe=st[depth-1].parent_emit;
                    int c = (pe && !st[depth-1].taken) ? sym_truth(t+7) : 0;
                    st[depth-1].taken |= c; emit = pe && c; }
            } else if (eqs(t,"else")){
                if (depth) emit = st[depth-1].parent_emit && !st[depth-1].taken;
            } else if (eqs(t,"endif")){
                if (depth) emit = st[--depth].parent_emit;
            } else if (emit){
                sym_eval(t);                          // substitution / call (appends to page_buf)
            }
        } else {
            if (emit) web_putc(src[i]);               // copy literal text (or skip if hidden)
            i++;
        }
    }
    page_buf[web_out] = 0;
    return web_out;
}

// Access-layer hook impl (web_hooks.h): render src IFF it carries a <?web tag and
// fits the page buffer; else return NULL so the backend serves it raw/zero-copy.
// Times the render itself (symbol-table walk + any called BASIC subs, e.g.
// poll()/showgraph()) as a rough server-side "page build" latency -- NOT
// round-trip network time, which the board has no way to observe.
const char *web_render_impl(const char *src, int len, int *out_len) {
    if (len >= PAGE_BUF_SZ || !web_has_tag(src, len)) return 0;
    uint32_t t0 = cpu_micros();
    *out_len = web_render_page(src, len);
    uint32_t dt_us = cpu_micros() - t0;
    // A page render is microseconds-to-low-milliseconds of work. If cpu_micros()
    // got reset/reprogrammed mid-request (e.g. clock/WiFi reinit right after
    // power-up) t0 can end up ahead of the post-render read, and the unsigned
    // subtraction wraps to ~UINT32_MAX us -- discard such bogus samples instead
    // of letting them poison max/avg latency stats for the rest of the boot.
    if (dt_us <= 10000000UL) g_last_latency_ms = dt_us / 1000;
    return page_buf;
}
