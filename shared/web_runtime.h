//////////////////////////////////////////////////////////////////////////
//
//  web_runtime.h -- boilerplate runtime for a pure-C W-variant web server.
//
//  A C web program (e.g. webdemo.c) #includes this, declares its web-exposed
//  globals/functions, and implements the two USER hooks below.  This runtime
//  (web_runtime.c) supplies everything else: main_embedded, the drag-drop MSC
//  load phase, the /?name + <?web ?> symbol backend (over the MiC-generated
//  web_csym[] table), and the serve loop.  It's the web analog of the
//  Csample / csample_runtime split -- the user file stays a thin skeleton.
//
//  The runtime calls:   web_user_setup()  once after the load phase (join WiFi
//  + seed state), then web_user_loop() ~once a second while serving.
//  Both hooks are name-excluded from the symbol scan (bin/websym_scan.py), so
//  they are NOT exposed as /?web_user_*.
//
//////////////////////////////////////////////////////////////////////////
#ifndef WEB_RUNTIME_H
#define WEB_RUNTIME_H

#include "web_template.h"   // sym types + web_printf() for the user's web-callable subs

#ifdef __cplusplus
extern "C" {
#endif

// ---- hooks the USER program implements (in its <name>.c) -------------------
void web_user_setup(void);   // once, after the load phase: join WiFi + seed state
void web_user_loop(void);    // ~once a second while serving: periodic work (may be empty)

// ---- runtime helper the user calls from web_user_setup() -------------------
// Bring the radio up, join the network, start the httpd; prints status.
// Returns 0 on success.  No-op stub (prints a hint) when built without -DUSE_WIFI.
int web_wifi_join(const char *ssid, const char *pass);

#ifdef __cplusplus
}
#endif
#endif // WEB_RUNTIME_H
