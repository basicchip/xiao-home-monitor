#ifndef WEB_HOOKS_H
#define WEB_HOOKS_H
//////////////////////////////////////////////////////////////////////////
//
//  web_hooks.h -- access-layer hooks the symbol-table side registers INTO the
//  wifi/web backend, so the backend (fat_serve.c / web_serve.c) stays free of
//  BASIC (f_table) and of any C symbol-table specifics.
//
//  The BASIC firmware (basic_web.c, under USE_WEB) installs these via STRONG
//  definitions that override the weak NULL defaults in web_hooks.c; a future
//  Csample symbol table installs the same three.  This is the access contract --
//  the BUILD of the symbol table differs per language, the ACCESS is shared.
//
//  All NULL (no symbol-table side) => the backend serves RAW static pages, with
//  no /?name CGI and no <?web ?> template rendering.
//
//    web_cgi_register : install the /?name lwIP CGI handler (called once, after httpd_start)
//    web_cgi_buf      : return the current /?name result buffer (served for the "/_v" virtual file)
//    web_render       : render a <?web ?> page (src,len) -> buffer + *out_len;
//                       returns NULL = "not a template / not rendered, serve raw static"
//
//////////////////////////////////////////////////////////////////////////
extern void        (*web_cgi_register)(void);
extern const char *(*web_cgi_buf)(int *len);
extern const char *(*web_render)(const char *src, int len, int *out_len);
#endif // WEB_HOOKS_H
