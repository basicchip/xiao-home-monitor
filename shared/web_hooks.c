//////////////////////////////////////////////////////////////////////////
//
//  web_hooks.c -- weak NULL defaults for the access-layer hooks (see web_hooks.h).
//
//  A build with no symbol-table side (pure-static C serving) links these as-is,
//  so the backend just serves raw static pages.  The BASIC firmware (basic_web.c,
//  under USE_WEB) provides STRONG definitions that override these; a future
//  Csample symbol table does the same.  No runtime init -- the linker picks the
//  strong definition when one is present.
//
//////////////////////////////////////////////////////////////////////////
#include "web_hooks.h"

__attribute__((weak)) void        (*web_cgi_register)(void)                             = 0;
__attribute__((weak)) const char *(*web_cgi_buf)(int *len)                             = 0;
__attribute__((weak)) const char *(*web_render)(const char *src, int len, int *out_len) = 0;
