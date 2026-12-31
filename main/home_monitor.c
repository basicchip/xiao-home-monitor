//////////////////////////////////////////////////////////////////////////
//
//  home_monitor.c -- home temperature + light-scheduling web dashboard.
//
//  C equivalent of bin/Examples/home_monitor.bas.  Drop home_monitor.html
//  (renamed index.html), home_schedule.html, home_trends.html and the Diag tabs
//  (home_diag/nodes/sensors/tools.html) onto the USB drive; the same HTML pages work unchanged --
//  they use <?web var ?> tags that resolve against this file's globals via the
//  auto-generated DWARF symbol table.
//
//  Build: MakeItC, target RP2350W (or RP2040W), with -DUSE_WIFI.
//
//  Wiring:
//    board_f  : RP2350/RP2040 internal ADC ch 4 (no external sensor needed)
//    room_f   : posted by BLE sensor board via Pi gateway /?room_f=xx
//    lanai_f  : posted by BLE sensor board via Pi gateway /?lanai_f=xx
//    lanai_h/lanai_p: BME680 on the lanai unit -> /?lanai_h=xx /?lanai_p=xx
//    Lights   : Shelly smart plugs on the same LAN; Kauf bulb via ESPHome REST
//
//  Deliberately NOT ported from the .bas (no C-side API exists for these --
//  see the .bas's own comments for what they'd need):
//    - request-rate/latency stat cards (RUNTIME()/IDLETIME()/LASTLATENCY()
//      have no exposed C equivalent in wifi.h/csample_runtime.h)
//    - the Core 1 OLED status mailbox (HUB_IPC.bas's SCRATCH_X convention is
//      RP2350-dual-core-specific; this file targets RP2040W too, and RP2040's
//      SCRATCH_X is already used for WriteFlash diagnostics -- see
//      system_RP2040.c -- so blindly reusing the same address would collide)
//
//////////////////////////////////////////////////////////////////////////
#include "csample_runtime.h"
#include "web_runtime.h"
#include "wifi.h"
#include "localtime.h"   // lt_localtime() -- libc-free local time (CMSIS/wifi)
#include "string.h"
#include "mem.h"

// Same home_creds file the .bas side uses (bin/Examples/home_monitor.bas) --
// only WIFI_SSID/WIFI_PASS/MY_IP/TUNNEL_HOST live there; LR_IP/LANAI_IP/
// KAUF_IP are hardcoded below, matching the .bas's own main: convention
// (they're per-device LAN IPs, not "site credentials").
#if __has_include("home_creds.h")
#include "home_creds.h"
#else
// C:\GIT\home_creds.c not found -- using placeholders.  Create that file
// with your real values:
//
//   #define WIFI_SSID   "your-network"
//   #define WIFI_PASS   "your-password"
//   #define MY_IP       "192.168.1.x"   // this hub's own static/DHCP-reserved
//                                        // IP -- lets discover_nodes() tell a
//                                        // genuine OTHER hub's "MONITOR" query
//                                        // apart from this hub's own broadcast
//                                        // looping back. Leave unset (see the
//                                        // "0.0.0.0" placeholder below) to keep
//                                        // the old behavior of always discarding
//                                        // "MONITOR" text.
//   #define TUNNEL_HOST "192.168.1.x"   // LAN IP of the box running cloudflared
//                                        // (or any other reverse-proxy/tunnel
//                                        // forwarder) -- see via_tunnel()'s own
//                                        // doc. Blocks lr_on/off, lanai_on/off,
//                                        // kauf_on/off, and save_settings when
//                                        // the request arrived via the tunnel.
//                                        // Leave unset (0.0.0.0 placeholder) to
//                                        // allow tunnel writes same as local ones.
#define WIFI_SSID   "YOUR_SSID"
#define WIFI_PASS   "YOUR_PASSWORD"
#define MY_IP       "0.0.0.0"
#define TUNNEL_HOST "0.0.0.0"
#endif

// Shelly/Kauf device IPs -- edit to match your network (same convention as
// the .bas's main: block: hardcoded here, not sourced from home_creds).
#define LR_IP    0xC0A801F5   // 192.168.1.245
#define LANAI_IP 0xC0A801E1   // 192.168.1.225
#define KAUF_IP  0xC0A801DF   // 192.168.1.223

// ---- dotted-quad string -> IP_ADDR-format uint32, same convention as the
// .bas's STR2IP(). Set once in web_user_setup(); 0 means "unset". ----
static uint32_t str2ip(const char *s) {
    uint32_t ip = 0, digits = 0;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9') digits = digits * 10 + (*s - '0');
        else if (*s == '.') { ip = (ip << 8) + digits; digits = 0; }
        else break;
    }
    return (ip << 8) + digits;
}
static uint32_t MY_IP_NUM = 0, TUNNEL_HOST_NUM = 0;   // resolved in web_user_setup()

// Run watchdog, as the .bas's WATCHDOG = HUB_WD_SEC: fed every web_user_loop()
// pass; a hang there records the pc in LASTFAULT (exc 254) and resets.
// RP2350 only (system_RP2350.c) -- weak, so a port without one just skips it.
#define HUB_WD_SEC 120
extern void run_wd_set(int32_t sec) __attribute__((weak));
static void hub_wd_feed(void) { if (run_wd_set) run_wd_set(HUB_WD_SEC); }

// Local wall clock via localtime.c (libc-free, unsigned 32-bit, good to 2106).
// Timezone is set once in web_user_setup(): lt_tz_offset_min = STANDARD-time
// offset (EST = -300), lt_dst_rule = LT_DST_US. Returns 0 until NTP syncs.
#define TZ_OFFSET_MIN (-5 * 60)   // EST
#define DST_RULE      LT_DST_US

static uint32_t local_time(void) {
    uint32_t u = wifi_get_time();
    return u ? lt_local_seconds(u) : 0;
}

// Board Clock card on home_diag.html -- e.g. "2026-11-04 10:42:07 Wed"
char *local_clock_str(void) {
    static const char wd[7][4] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static char buf[32];
    uint32_t u = wifi_get_time();
    lt_tm_t t;
    if (!u) return "not synced";
    lt_localtime(u, &t);
    sprintf(buf, "%d-%02d-%02d %02d:%02d:%02d %s", t.year, t.mon, t.mday,
            t.hour, t.min, t.sec, wd[t.wday % 7]);
    return buf;
}

// ---- sunset-based "on" time -- when a zone's on_sunset flag is set, its
// on_hr/on_mn fields are ignored and check_sched() uses sunset (by month) +
// SUNSET_OFFSET_MIN instead, so the on-time naturally tracks the seasons
// rather than being a fixed clock time that's too early in summer / too late
// in winter. SUNSET_MIN is minutes-after-midnight, one entry per calendar
// month, already reflecting each month's usual DST state (Mar/Nov can be
// up to an hour off near the actual switch -- fine for a month bucket).
// EDIT THESE for your location (source: local sunset tables). ----
static const int SUNSET_MIN[12] = { 1065,1095,1175,1195,1215,1230,1230,1210,1180,1145,1055,1055 };
#define SUNSET_OFFSET_MIN 0
// Current local month index (0-11).
static int sunset_month_idx(void) {
    lt_tm_t t;
    lt_localtime(wifi_get_time(), &t);
    return t.mon - 1;
}

// ---- web-exposed temperature readings (written by sensor nodes via CGI) ----
int board_f  = 0;
int room_f   = 0;
int lanai_f  = 0;
int garage_f = 0;
int lanai_h  = 0;   // lanai humidity (%RH) + pressure (inHg) from the BME680 unit
int lanai_p  = 0;



// ---- format pressure (hundredths of inHg, e.g. 2992) as "29.92". Deliberately
// NOT %f: this project's own printf.c reads a float %f argument as ONE raw
// 32-bit slot (*(float*)varg++) -- correct for BASIC's own SPRINTF, which
// passes hand-built 32-bit-per-arg parameter arrays (BASIC has no `double`),
// but WRONG for a real C variadic call like this one, where the compiler
// unconditionally promotes any float argument to an 8-byte double before the
// call (mandatory C behavior, not project-specific). printf.c then reads only
// the first 4 bytes of that double as a float bit-pattern -- garbage that
// happened to read as "0.00" here. Confirmed on real hardware: this exact
// %f version rendered 0.00 for a real ~29.92 reading. Integer math sidesteps
// the mismatch entirely rather than trying to "fix" printf.c (which would
// break BASIC's own float SPRINTF/PRINTF, since that path genuinely does
// pass raw 32-bit floats and must keep reading them that way).
static char *fmt_pressure(int t, char *buf) {
    sprintf(buf, "%d.%02d", t / 100, t % 100);
    return buf;
}
char *lanai_p_str(void) {
    static char buf[20];
    return fmt_pressure(lanai_p, buf);
}

// ---- soil2: XIAO ESP32-C6 soil node (esp32/soil_node). It wakes hourly,
// pushes /?soil2_pct= /?soil2_raw= /?soil2_vbat= /?soil2_rssi=, then calls
// /?soil2_checkin and goes back to deep sleep -- same contract as soil1 in
// home_monitor.bas. raw is in RP2040 12-bit counts; vbat is battery mV.
// SOIL_UNKNOWN until the first push, shown as "?" by the *_str tiles. ----
#define SOIL_UNKNOWN (-999)
// soil1: LPC812/WKT-powered RP2040W node (soil_moisture.bas) -- pushes
// /?soil1_pct= /?soil1_raw= /?soil1_vbat= (VBUS-VSYS mV) /?soil1_rssi=, then
// /?soil1_checkin, then powers off. Same contract as soil2.
int soil1_pct  = SOIL_UNKNOWN;
int soil1_raw  = SOIL_UNKNOWN;
int soil1_vbat = SOIL_UNKNOWN;
int soil1_rssi = -999;          // NODE_RSSI_UNKNOWN -- it's powered off when polled
int soil2_pct  = SOIL_UNKNOWN;
int soil2_raw  = SOIL_UNKNOWN;
int soil2_vbat = SOIL_UNKNOWN;
int soil2_rssi = -999;          // NODE_RSSI_UNKNOWN -- pushed, the node is asleep when polled
int soil2_f     = SOIL_UNKNOWN; // MCP9800 air temp on the node, deg F
int soil2_boots = SOIL_UNKNOWN; // node's reset count (its NVS)
int soil2_rst   = SOIL_UNKNOWN; // node's last esp_reset_reason_t
int soil2_wakes = SOIL_UNKNOWN; // deep-sleep wakes since that reset
static char *soil_str(int v, char *buf) {
    if (v == SOIL_UNKNOWN) return "?";
    sprintf(buf, "%d", v);
    return buf;
}
char *soil1_pct_str(void)  { static char buf[12]; return soil_str(soil1_pct, buf); }
char *soil1_raw_str(void)  { static char buf[12]; return soil_str(soil1_raw, buf); }
char *soil1_vbat_str(void) { static char buf[12]; return soil_str(soil1_vbat, buf); }
char *soil2_pct_str(void)  { static char buf[12]; return soil_str(soil2_pct, buf); }
char *soil2_raw_str(void)  { static char buf[12]; return soil_str(soil2_raw, buf); }
char *soil2_vbat_str(void) { static char buf[12]; return soil_str(soil2_vbat, buf); }
char *soil2_f_str(void)     { static char buf[12]; return soil_str(soil2_f, buf); }
char *soil2_boots_str(void) { static char buf[12]; return soil_str(soil2_boots, buf); }
char *soil2_wakes_str(void) { static char buf[12]; return soil_str(soil2_wakes, buf); }
char *soil2_rst_str(void) {
    static char buf[12];
    switch (soil2_rst) {
    case SOIL_UNKNOWN: return "?";
    case 1: return "power-on";
    case 2: return "ext pin";
    case 3: return "OTA / sw";
    case 4: return "panic";
    case 5: case 6: case 7: return "watchdog";
    case 9: return "BROWNOUT";
    }
    return soil_str(soil2_rst, buf);   // other esp_reset_reason_t code
}

// ---- web-exposed light/bulb states (read by page; written by on/off CGI) ----
int lr_state    = 0;
int lanai_state = 0;
int kauf_state  = 0;
// shelly_cmd/kauf_cmd defer the actual HTTP call out of the web-exposed
// on/off subs (below) into web_user_loop() -- those subs run synchronously
// while lwIP's httpd is mid-request, and a blocking wifi_http_get/post()
// call from there would re-enter the network stack's poll loop mid-unwind
// (the exact hazard the .bas side hit and fixed this session).
static int shelly_cmd = 0;
static int kauf_cmd   = 0;
// garage_state/garage_cmd: unlike lr/kauf above, sensor_motion.bas has no
// fixed IP (found dynamically -- find_node_ip(), below), AND garage_state
// gets a real push from it on every motion-triggered change -- garage_on/
// garage_off (below) just set it immediately too, as a manual override.
int garage_state    = 0;
static int garage_cmd = 0;

// ---- scheduling (written by home_schedule.html via /?varname=value) ----
int lr_sched       = 1;
int lr_on_hr       = 18, lr_on_mn  = 0, lr_off_hr = 23, lr_off_mn = 0, lr_on_sunset = 0;
int lanai_sched    = 1;
int lanai_on_hr    = 19, lanai_on_mn = 30, lanai_off_hr = 22, lanai_off_mn = 0, lanai_on_sunset = 0;
int kauf_sched     = 0;   // off by default -- enable + set times on the Schedule page
int kauf_on_hr     = 18, kauf_on_mn = 0, kauf_off_hr = 23, kauf_off_mn = 0, kauf_on_sunset = 0;
// check_sched()'s per-zone edge-detector state -- -1 so the very first check
// after boot always evaluates (no real minute-of-day is negative).
static int lr_last_min = -1, lanai_last_min = -1, kauf_last_min = -1;
// NTP retry -- see web_user_loop()'s own comment for why this matters.
#define NTP_RETRY_US 30000000u   // 30 sec
static uint32_t last_ntp_try_us = 0;

// Periodic NTP resync -- wifi_get_time() is otherwise only ever synced ONCE,
// right after boot; whatever free-running tick source maintains it between
// syncs then drifts forever with nothing to correct it (observed on the .bas
// side: ~2 hr off after ~7 weeks uptime -- see web_user_loop()'s own
// comment). Resync on a wall-clock cadence (weekly), independent of whether
// wifi_get_time() looks "synced" already. ----
#define NTP_RESYNC_SEC (7u * 86400u)   // 1 week
static uint32_t last_ntp_sync_sec = 0;

// ---- "dark during daytime" override -- forces a zone on if a light-sensor
// node (sensor_light.bas) reports amb_lite below
// dark_thresh while inside that zone's own 9am-to-on-time window (see
// check_dark_override()). One shared threshold: there's one physical light
// sensor feeding the hub, not one per zone. -1 = no reading has ever arrived
// (via /?amb_lite=NNN), so the override never fires on stale/absent data. ----
int amb_lite  = -1;
int dark_thresh    = 1000;   // ADC counts (0-4095) -- tune from the live
                              // amb_lite readout on the Schedule page
int lr_dark_ovr = 0, lanai_dark_ovr = 0, kauf_dark_ovr = 0;
// *_dark_active: NOT persisted -- just "did the override itself turn this
// zone on" bookkeeping so it only fires cmd_on/cmd_off once per dark spell
// (edge-triggered on the hysteresis band around dark_thresh), not every pass.
static int lr_dark_active = 0, lanai_dark_active = 0, kauf_dark_active = 0;
#define DARK_WINDOW_START_MIN (9 * 60)   // 9:00 AM local
#define DARK_HYST 200                    // hysteresis band around dark_thresh, ADC counts

// ---- lanai temperature history (48 samples = 24 h at 30-min intervals) ----
#define HISTORY      48
#define SAMPLE_MS    1800000   // 30 min in ms

int lanai_hist[HISTORY];
int hist_idx   = 0;
int hist_count = 0;
static uint32_t last_sample_ms = 0;

// ---- humidity/pressure 7-day trend (coarse resolution -- weather rolls
// through slowly). 3.5 hr per slot x 48 slots = exactly 7 days. Uses
// wifi_get_time() (whole seconds), not TIMER (us) -- 3.5 hr in us overflows
// a 32-bit int; in seconds it's trivially small. ----
#define TREND_HIST       48
#define TREND_SAMPLE_SEC 12600   // 3.5 hours

int lanai_f_hist[TREND_HIST];
int lanai_h_hist[TREND_HIST];
int lanai_p_hist[TREND_HIST];
static int trend_idx = 0, trend_count = 0;
static uint32_t last_trend_sec = 0;

static char http_buf[2048];

// ---- Kauf bulb (ESPHome web_server -- POST only) ----
// KAUF_PATH is the bulb's /light/<entity_name> path -- the entity name comes
// straight from the bulb's own web page and is already URL-encoded (%20 for
// the space); edit it here if your bulb's name differs.
#define KAUF_PATH "/light/Kauf%20Bulb%20595e7a"
#define FLASH_HOLD_MS 750   // seasonal-flash per-color hold time, ms

// ---- seasonal flash -- cycles the Kauf bulb through 4 user-set colors, then
// settles on plain white, every flash_interval_sec. The 4 colors are just
// whatever the Schedule page's Flash card was last saved with, so this same
// code serves Christmas, July 4th, or anything else without a rebuild.
// Gated by kauf_state, not just flash_enabled -- the bulb only flashes while
// it's actually on, so an off schedule window also silences the flash. ----
int flash_enabled      = 0;
int flash_interval_sec = 120;
int flash1_r = 255, flash1_g = 0,   flash1_b = 0;     // red
int flash2_r = 255, flash2_g = 255, flash2_b = 255;   // white
int flash3_r = 0,   flash3_g = 0,   flash3_b = 255;   // blue
int flash4_r = 0,   flash4_g = 255, flash4_b = 0;     // green
static uint32_t last_flash_us = 0;

// ---- flash-backed settings persistence -- schedule/flash values only ever
// change when a Save button fires, so this costs nothing in flash wear
// despite rewriting the whole sector each time. Uses FLASH_END (per-CPU,
// system_<CPU>.h) rather than a hardcoded address so the same source keeps
// working across firmware variants. settings[0] is a magic marker: erased
// flash reads as all-1s, so a mismatch there means "never saved yet, keep
// the hardcoded defaults" -- see load_settings(). ----
extern int32_t WriteFlash(uint32_t flash_addr, uint32_t data_addr, uint32_t blksize);
#define SETTINGS_MAGIC      0x53434831u   // "SCH1"
#define SETTINGS_FLASH_ADDR (FLASH_END - WRFLASH_BLOCK_SIZE - WRFLASH_BLOCK_SIZE)
static uint32_t settings[64];

// ---- UDP node discovery ----
#define DISCOVERY_PORT       0xCB00
#define DISCOVERY_MS         500000     // collection window after broadcast, in us (TIMER units)
#define DISCOVERY_EVERY      60000000   // steady-state re-broadcast interval once >=1 node known, in us (60 sec)
#define DISCOVERY_EVERY_FAST 5000000    // re-broadcast interval while NO node has responded yet, in us (5 sec)
#define MAX_NODES            16   // 8 filled up (7 sensors + a stray MONITOR) and push nodes were dropped
// NODE_MISS_LIMIT -- consecutive discovery rounds a node can go unanswered
// before shownodes() would consider it down. The node list itself is sticky
// (a node is NEVER dropped just for missing one round -- UDP drops packets
// easily). NOT consulted by poll_node_rssi() -- see that function's own doc.
#define NODE_MISS_LIMIT 3

// PUSH_MISS_LIMIT -- same, for a node that registers by checking in on its
// own push (node_push[i] = 1: the deep-sleeping soil node) rather than by
// answering MONITOR. It sleeps through every broadcast; 150 rounds x
// DISCOVERY_EVERY (60 s) = 2.5 h, i.e. down only after two missed hourly
// check-ins. Matches home_monitor.bas.
#define PUSH_MISS_LIMIT 150

static char     node_role[MAX_NODES][16];
static uint32_t node_ip[MAX_NODES];
static int      node_miss[MAX_NODES];
static int      node_push[MAX_NODES];   // 1 = registered by a *_checkin push, not by MONITOR
static volatile uint32_t soil1_checkin_ip;  // set by soil1_checkin() (CGI), consumed by web_user_loop()
static volatile uint32_t soil2_checkin_ip;  // same, for soil2_checkin()
static int      node_count = 0;
static uint32_t last_discover_us = 0;

// ---- RSSI: node_rssi is THIS board's own WiFi signal, same name/convention
// every sensor node uses -- so /?node_rssi reads consistently whichever
// board you browse to. node_rssi_val[i] is the hub's cached copy of each
// discovered node's node_rssi -- refresh_rssi() (the CGI callback) just sets
// rssi_refresh_requested; poll_node_rssi() (web_user_loop() only) does the
// actual blocking HTTP interrogation of every node. See poll_node_rssi's own
// comment for why that split is required, not optional. ----
int node_rssi = 0;
// Sentinel for node_rssi_val[] -- a fetch that never succeeded (or hasn't run
// yet) must not read as a real "0 dBm"; -999 can't occur as an actual RSSI
// reading.
#define NODE_RSSI_UNKNOWN (-999)
static int node_rssi_val[MAX_NODES];
static int rssi_refresh_requested = 0;

// ---- run/idle time -- mirrors BASIC's RUNTIME()/IDLETIME() (total_run/
// total_idle in basic_runtime.c) exactly, not just approximately: g_total_run_ms/
// g_total_idle_ms (web_runtime.c) are accumulated the same way BASIC's own
// r_wait()/f_wait() do it, around the ONE actual WAIT(1000) call site in
// main_embedded()'s loop -- "idle" specifically means time spent inside a
// real WAIT(), not "time this pass's code took to run" (an earlier version
// of this file measured web_user_loop()'s own execution time instead, which
// is a few us out of every 1000ms pass -- reporting ~100% idle always,
// which is a report of the wrong quantity, not a bug in the report).
// Named to match the .bas's own run_time/idle_time/idle_percent exactly so
// the SAME home_trends.html works against either backend without edits. ----
extern uint32_t g_total_idle_ms, g_total_run_ms;
int run_time     = 0;
int idle_time     = 0;
int idle_percent  = 0;

// ---- format a seconds count as at most 2 time units -- d h / h m / m s --
// so it stays short enough to fit the trends-page tiles even after running
// for days (a bare seconds count gets unreadable fast, and 3+ units risks
// overflowing the tile). C equivalent of the .bas's fmt_uptime(); exposed as
// two zero-arg string-returning callables (run_time_str/idle_time_str)
// rather than one function taking a param, matching how the scanner/engine
// actually calls a web-referenced function (zero-arg only for a bare
// <?web name ?> reference -- see websym_scan.py's own doc comment). ----
static char *fmt_uptime(int t, char *buf) {
    int d = t / 86400;
    int h = (t / 3600) % 24;
    int m = (t / 60) % 60;
    int s = t % 60;
    if (d > 0)      sprintf(buf, "%dd %dh", d, h);
    else if (h > 0) sprintf(buf, "%dh %dm", h, m);
    else            sprintf(buf, "%dm %ds", m, s);
    return buf;
}
char *run_time_str(void) {
    static char buf[20];
    return fmt_uptime(run_time, buf);
}
char *idle_time_str(void) {
    static char buf[20];
    return fmt_uptime(idle_time, buf);
}

// ---- Last Fault tile (home_diag.html): the crash record the fault handler
// saves across a fault-reset -- LASTFAULT(n), same as the .bas side
// (breakpoint.h; 0 = "none" on RP2040W, which keeps no record). ----
char *last_fault_str(void) {
    static char buf[16];
    if (!LASTFAULT(0)) return "none";
    sprintf(buf, "&H%x", LASTFAULT(1));
    return buf;
}
char *last_fault_detail_str(void) {
    static char buf[40];
    if (!LASTFAULT(0)) return "since power-up";
    if (LASTFAULT(2) == 254) sprintf(buf, "watchdog, %d since power-up", LASTFAULT(0));
    else if (LASTFAULT(2) == 255) sprintf(buf, "watchdog, SysTick stuck in stage %d", LASTFAULT(1));
    else sprintf(buf, "exc %d, %d since power-up", LASTFAULT(2), LASTFAULT(0));
    return buf;
}

// ---- request-rate tracking: request_count = pages served since boot;
// last_interval_ms = ms since the previous poll() (rough page-to-page
// cadence, not server-side processing time). ----
int request_count    = 0;
int last_interval_ms = 0;
static uint32_t last_poll_us = 0;

// ---- true server-side latency: g_last_latency_ms (web_runtime.c, set by
// web_render_impl after the whole render completes) is ms the *previous*
// page took to build, so this poll() call -- itself mid-render -- always
// reads one request behind; fine for rough max/avg tracking. Running
// average avoids keeping a growing sum that could overflow over a long
// uptime. ----
extern uint32_t g_last_latency_ms;
int last_latency_ms = 0;
int max_latency_ms  = 0;
int avg_latency_ms  = 0;
static int latency_count = 0;

// ---- dual-hub state read-back: reads real on/off state from the Shelly RPC
// and Kauf/ESPHome REST APIs, replacing whatever lr_state/lanai_state/
// kauf_state last assumed. Matters with 2 hubs in play: each hub's state is
// otherwise only as good as whichever hub sent the last command, and the
// OTHER hub has no way to know that happened -- so a fresh read on every
// page load is worth it even though it's still just a snapshot.
// STATES_POLL_MIN_GAP_US throttles the ACTUAL poll (not the flag) to once
// per gap -- every button click's go() reloads the same page (which also
// requests a refresh), and the page auto-refreshes on its own <meta refresh>
// too; without this gap every auto-refresh tick would trigger a real poll. ----
#define STATES_POLL_MIN_GAP_US 30000000   // 30 sec
static int      states_refresh_requested = 0;
static uint32_t last_states_poll_us = 0;

// ---- true if the current request arrived via the tunnel forwarder rather
// than genuine local LAN traffic. Always false if TUNNEL_HOST_NUM isn't
// configured. ----
static int via_tunnel(void) {
    return TUNNEL_HOST_NUM != 0 && wifi_http_remote_ip() == (uint32_t)TUNNEL_HOST_NUM;
}

// ---- tiny VAL()-equivalent: parses a leading optional '-' + digits, no
// libc atoi (this build has no libc -- see printf.h's own note). ----
static int parse_int(const char *s) {
    int neg = 0, v = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

// ---- board temperature from internal ADC ch 4 ----
static void update_board_temp(void) {
    int raw  = cpu_adin(4);
    int vbe  = raw * 3300 / 4096;
    int c    = (270 - (vbe - 706) * 10000 / 1721) / 10;
    board_f  = c * 9 / 5 + 32;
}

// ---- helper: send an HTTP GET to a Shelly and ignore the response ----
static void shelly(uint32_t ip, const char *path) {
    wifi_http_get(ip, 80, path, "", http_buf, sizeof(http_buf));
}

// ---- web SUB: called by <?web poll ?> on every page load -- updates all
// readings. room_f and lanai_f come from BLE sensor boards via the Pi
// gateway CGI writes; do not overwrite them here from local ADC. ----
void poll(void) {
    uint32_t now_us = TIMER;
    if (last_poll_us > 0) last_interval_ms = (int)((now_us - last_poll_us) / 1000);
    last_poll_us = now_us;
    request_count++;

    last_latency_ms = (int)g_last_latency_ms;
    latency_count++;
    if (last_latency_ms > max_latency_ms) max_latency_ms = last_latency_ms;
    avg_latency_ms += (last_latency_ms - avg_latency_ms) / latency_count;

    update_board_temp();
    // node_rssi is NOT read here: poll() runs inside the page render, and the
    // RP2350 rssi read takes/drops wifi_lock -- the 12-27 pbuf_free HardFault on
    // the .bas hub. web_user_loop() refreshes it instead.

    uint32_t now_ms = TIMER / 1000;
    if (hist_count == 0 || (uint32_t)(now_ms - last_sample_ms) >= (uint32_t)SAMPLE_MS) {
        if (lanai_f > 30 && lanai_f < 150) {   // ignore floating ADC (no sensor wired)
            lanai_hist[hist_idx] = lanai_f;
            hist_idx = (hist_idx + 1) % HISTORY;
            if (hist_count < HISTORY) hist_count++;
        }
        last_sample_ms = now_ms;
    }

    uint32_t now_sec = wifi_get_time();
    if ((uint32_t)(now_sec - last_trend_sec) >= TREND_SAMPLE_SEC) {
        if (lanai_h > 0 && lanai_h <= 100) {   // ignore until the BME680 unit has reported
            lanai_f_hist[trend_idx] = lanai_f;
            lanai_h_hist[trend_idx] = lanai_h;
            lanai_p_hist[trend_idx] = lanai_p;
            trend_idx = (trend_idx + 1) % TREND_HIST;
            if (trend_count < TREND_HIST) trend_count++;
        }
        last_trend_sec = now_sec;
    }
}

// ---- shared SVG-polyline emitter for the 3 trend graphs + showgraph() ----
static void show_series(const int *hist, int count, int idx, int span,
                         int min_range, const char *unit, const char *color) {
    if (count == 0) {
        web_printf("<p style='color:#bbb;font-size:.85em'>No history yet</p>");
        return;
    }
    int tmin = hist[0], tmax = hist[0];
    for (int i = 0; i < count; i++) {
        int j = (idx - count + i + span) % span;
        if (hist[j] < tmin) tmin = hist[j];
        if (hist[j] > tmax) tmax = hist[j];
    }
    int trange = tmax - tmin;
    if (trange < min_range) trange = min_range;
    web_printf("<div style='font-size:.75em;color:#aaa;margin-bottom:.3em'>"
               "%d%s &mdash; %d%s</div>", tmin, unit, tmax, unit);
    web_printf("<svg viewBox='0 0 480 80' width='480' height='80' "
               "style='display:block;max-width:100%%;overflow:visible'>");
    web_printf("<polyline fill='none' stroke='%s' stroke-width='3' points='", color);
    for (int i = 0; i < count; i++) {
        int j = (idx - count + i + span) % span;
        int x = i * 460 / count + 10;
        int y = 70 - (hist[j] - tmin) * 60 / trange;
        web_printf("%d,%d ", x, y);
    }
    web_printf("'/></svg>");
}

// ---- web SUB: called by <?web showgraph ?> -- lanai temp, last 24h ----
void showgraph(void) {
    show_series(lanai_hist, hist_count, hist_idx, HISTORY, 10, "&deg;F", "#e67e22");
}
// ---- web SUB: called by <?web showtrend_f ?> -- lanai temp, 7-day ----
void showtrend_f(void) {
    show_series(lanai_f_hist, trend_count, trend_idx, TREND_HIST, 5, "&deg;F", "#3498db");
}
// ---- web SUB: called by <?web showtrend_h ?> -- lanai humidity, 7-day ----
void showtrend_h(void) {
    show_series(lanai_h_hist, trend_count, trend_idx, TREND_HIST, 5, "%", "#3498db");
}
// ---- web SUB: called by <?web showtrend_p ?> -- lanai pressure, 7-day ----
void showtrend_p(void) {
    show_series(lanai_p_hist, trend_count, trend_idx, TREND_HIST, 5, " hPa", "#9b59b6");
}

// ---- broadcast "MONITOR" and collect role->IP replies from sensor nodes.
// Sticky: the list is never wiped/reset here -- a node that doesn't answer
// this particular round just has its miss count bumped, it isn't dropped.
// Only a brand-new role gets appended. A stray reply whose payload was
// literally an IP address text (source unconfirmed) is rejected outright --
// no real role string (room_f, garage_f, lanai_f, ...) ever contains a '.'.
// If MY_IP_NUM is configured, a "MONITOR" reply is only discarded when it
// came from THIS hub's own broadcast looping back -- a genuine other hub's
// query on the same schedule falls through and gets registered as a
// "MONITOR" role node, same as any sensor reply. ----
static void discover_nodes(void) {
    for (int i = 0; i < node_count; i++) node_miss[i]++;   // cleared below if this round answers

    wifi_udp_out(0xFFFFFFFF, DISCOVERY_PORT, "MONITOR");
    uint32_t start = TIMER;
    while ((uint32_t)(TIMER - start) <= DISCOVERY_MS) {
        const char *msg = wifi_udp_in(DISCOVERY_PORT);
        if (!msg) continue;
        uint32_t ip = wifi_udp_last_ip();
        if (!strcmp((char *)msg, "MONITOR")) {
            if (MY_IP_NUM == 0 || ip == (uint32_t)MY_IP_NUM) continue;
        }
        if (strchr((char *)msg, '.')) continue;
        // No real role string has a space either -- see home_monitor.bas's
        // discover_nodes() for why this specific filter exists (a STR_ACCUM
        // race there, between UDPIN() and the WiFi/SysTick CGI-render
        // context, can hand back run_time_str()'s "Xd Yh" text instead of
        // the real reply). This C path doesn't share that buffer, but the
        // filter's cheap and keeps both implementations consistent.
        if (strchr((char *)msg, ' ')) continue;
        int found = 0;
        for (int i = 0; i < node_count; i++) {
            if (!strcmp(node_role[i], (char *)msg)) {
                node_ip[i] = ip; node_miss[i] = 0; found = 1; break;
            }
        }
        if (!found && node_count < MAX_NODES) {
            strncpy(node_role[node_count], (char *)msg, sizeof(node_role[0]) - 1);
            node_role[node_count][sizeof(node_role[0]) - 1] = 0;
            node_ip[node_count]   = ip;
            node_miss[node_count] = 0;
            node_count++;
        }
    }
}

// ---- register (or refresh) a node that checked in on its own push.
// web_user_loop() only, never from the CGI callback itself. ----
static void register_push_node(const char *role, uint32_t ip) {
    for (int i = 0; i < node_count; i++) {
        if (!strcmp(node_role[i], (char *)role)) {
            node_ip[i] = ip; node_miss[i] = 0; node_push[i] = 1;
            return;
        }
    }
    if (node_count < MAX_NODES) {
        strncpy(node_role[node_count], (char *)role, sizeof(node_role[0]) - 1);
        node_role[node_count][sizeof(node_role[0]) - 1] = 0;
        node_ip[node_count]   = ip;
        node_miss[node_count] = 0;
        node_push[node_count] = 1;
        node_count++;
    }
}

// ---- web SUB: /?soil2_checkin -- the soil node calls this right after its
// pushes so it shows in shownodes() without staying awake to hear MONITOR.
// CGI context: only note who called; web_user_loop() does the rest. ----
void soil1_checkin(void) {
    soil1_checkin_ip = wifi_http_remote_ip();
}
void soil2_checkin(void) {
    soil2_checkin_ip = wifi_http_remote_ip();
}

// ---- leak sensors (battery nodes that wake on water) -- same protocol as
// home_monitor.bas's LEAK_MAX block. A node reports with four GETs:
//   /?leak_id=N  /?leak_wet=1 (or 0)  /?leak_mv=<battery mV>  /?leak_report
// repeating about once a minute while wet, once when dry again, weekly while
// dry. leak_service() turns that into UDP datagrams for an alert relay on the
// LAN (e.g. a small script that forwards to Pushover + email), one text line
// each, starting with the level: ALERT while wet (re-sent every LEAK_REPEAT_US), INFO
// when dry, WARN for low battery or LEAK_SILENT_SEC with no report.
// leak_report refuses tunnel callers, so the three plain variables alone
// (which any caller can set) never raise an alarm. ----
#define LEAK_MAX        7               // ids 1..7 (4 sinks, 2 toilets, washer)
#ifndef ALERT_IP                        // override in home_creds.h
#define ALERT_IP        0xC0A801FC      // 192.168.1.252: the alert relay
#endif
#ifndef ALERT_PORT
#define ALERT_PORT      52010
#endif
#define LEAK_REPEAT_US  60000000u       // the relay may drop repeats
#define LEAK_SILENT_SEC (8u * 86400u)   // weekly check-in plus a day of slack
#define LEAK_LOW_MV     2700
int leak_id = 0, leak_wet = 0, leak_mv = 0;   // set by the node's GETs (CGI)
int leak_count = 0;                           // sensors wet -- home_monitor.html shows the card when > 0
static volatile int lk_pending, lk_id, lk_wet, lk_mv;   // leak_report's copy
static volatile int leak_clear_cmd;
static int      leak_state[LEAK_MAX + 1];     // 1 = wet; indexed by id, slot 0 unused
static uint32_t leak_seen[LEAK_MAX + 1];      // wifi_get_time() of the last report, 0 = never since boot
static int      leak_vbat[LEAK_MAX + 1];
static uint32_t leak_warned[LEAK_MAX + 1];    // last "not reporting" WARN
static uint32_t last_leak_us;

// edit to match where each sensor id is placed
static const char *leak_name(int id) {
    static const char *names[LEAK_MAX + 1] = { "?",
        "kitchen sink", "bath 1 sink", "bath 2 sink", "laundry sink",
        "toilet 1", "toilet 2", "washer" };
    return (id >= 1 && id <= LEAK_MAX) ? names[id] : "?";
}

// web SUB /?leak_report -- CGI: copy and flag only, web_user_loop() does the rest
void leak_report(void) {
    if (via_tunnel()) return;
    lk_id = leak_id; lk_wet = leak_wet; lk_mv = leak_mv;
    lk_pending = 1;
    leak_id = leak_wet = leak_mv = 0;
}

// web SUB /?leak_clear -- the Clear button: forget wet states (a node still
// wet sets its own back on its next report, within a minute)
void leak_clear(void) {
    if (via_tunnel()) return;
    leak_clear_cmd = 1;
}

// kind: 1 wet, 2 dry again, 3 not reporting, 4 low battery
static void leak_notify(int kind, int id) {
    char m[120];
    const char *n = leak_name(id);
    switch (kind) {
    case 1:  sprintf(m, "ALERT Water detected: %s", n); break;
    case 2:  sprintf(m, "INFO Leak sensor dry again: %s", n); break;
    case 3:  sprintf(m, "WARN Leak sensor not reporting: %s", n); break;
    default: sprintf(m, "WARN Leak sensor battery low: %s, %d mV", n, leak_vbat[id]); break;
    }
    wifi_udp_out(ALERT_IP, ALERT_PORT, m);
}

// web_user_loop() only (UDP out from a CGI callback would re-enter lwIP)
static void leak_service(void) {
    uint32_t now = wifi_get_time();
    if (lk_pending) {
        int id = lk_id, wet = lk_wet, mv = lk_mv;
        lk_pending = 0;
        if (id >= 1 && id <= LEAK_MAX) {
            leak_seen[id] = now;
            if (mv > 0) {
                leak_vbat[id] = mv;
                if (mv < LEAK_LOW_MV) leak_notify(4, id);
            }
            if (wet) {
                if (!leak_state[id]) { leak_state[id] = 1; leak_notify(1, id); }  // now, not at the next tick
            } else {
                if (leak_state[id]) leak_notify(2, id);
                leak_state[id] = 0;
            }
        }
    }
    if (leak_clear_cmd) {
        leak_clear_cmd = 0;
        for (int i = 1; i <= LEAK_MAX; i++) leak_state[i] = 0;
    }
    leak_count = 0;
    for (int i = 1; i <= LEAK_MAX; i++) leak_count += leak_state[i];
    if ((uint32_t)(TIMER - last_leak_us) > LEAK_REPEAT_US) {
        last_leak_us = TIMER;
        for (int i = 1; i <= LEAK_MAX; i++) {
            if (leak_state[i]) leak_notify(1, i);
            // needs a real clock; only covers sensors heard from since boot
            if (now && leak_seen[i] && now - leak_seen[i] > LEAK_SILENT_SEC
                    && now - leak_warned[i] > 86400u) {
                leak_warned[i] = now;
                leak_notify(3, i);
            }
        }
    }
}

// web SUB <?web showleaks ?> -- wet sensors, for the alarm card on home_monitor.html
void showleaks(void) {
    for (int i = 1; i <= LEAK_MAX; i++)
        if (leak_state[i])
            web_printf("<p style='color:#e74c3c;font-weight:700;font-size:1.2em'>%s</p>", leak_name(i));
}

// web SUB <?web showleak_sensors ?> -- every sensor heard from, for home_sensors.html
void showleak_sensors(void) {
    int shown = 0;
    uint32_t now = wifi_get_time();
    for (int i = 1; i <= LEAK_MAX; i++) {
        if (!leak_seen[i] && !leak_state[i]) continue;
        if (!shown) web_printf("<table style='font-size:.85em'>");
        shown = 1;
        web_printf("<tr><td>%d</td><td>%s</td>%s<td>%d mV</td>", i, leak_name(i),
                   leak_state[i] ? "<td style='color:#e74c3c'><b>WET</b></td>"
                                 : "<td style='color:#27ae60'>dry</td>",
                   leak_vbat[i]);
        if (now && leak_seen[i]) web_printf("<td>%d h ago</td></tr>", (int)((now - leak_seen[i]) / 3600));
        else                     web_printf("<td></td></tr>");
    }
    if (shown) web_printf("</table>");
    else web_printf("<p style='color:#bbb;font-size:.85em'>No leak sensor has reported since the hub started</p>");
}

// ---- look up a discovered node's IP by its role string (see discover_nodes()
// above) -- 0 if that role hasn't answered a MONITOR broadcast yet. Used for
// sensor_motion.bas, which has no fixed IP configured like the Shelly/Kauf
// devices do -- it's found the same dynamic way the sensor nodes are. ----
static uint32_t find_node_ip(const char *role) {
    for (int i = 0; i < node_count; i++)
        if (!strcmp(node_role[i], role)) return node_ip[i];
    return 0;
}

// ---- web SUB: called by <?web shownodes ?> -- table of discovered nodes ----
void shownodes(void) {
    if (node_count == 0) {
        web_printf("<p style='color:#bbb;font-size:.85em'>No nodes discovered yet</p>");
        return;
    }
    web_printf("<table style='font-size:.85em'>");
    for (int i = 0; i < node_count; i++) {
        web_printf("<tr><td>%s</td><td>%d.%d.%d.%d</td></tr>",
                   node_role[i],
                   (node_ip[i] >> 24) & 0xff, (node_ip[i] >> 16) & 0xff,
                   (node_ip[i] >> 8)  & 0xff,  node_ip[i]        & 0xff);
    }
    web_printf("</table>");
}

// ---- web SUB: called by <?web shownodes_rssi ?> -- this hub's + every
// sensor node's RSSI (dBm) ----
void shownodes_rssi(void) {
    web_printf("<table style='font-size:.85em'>");
    web_printf("<tr><td>hub (this board)</td><td>&nbsp;</td><td>%d dBm</td></tr>", node_rssi);
    for (int i = 0; i < node_count; i++) {
        if (node_rssi_val[i] == NODE_RSSI_UNKNOWN) {
            web_printf("<tr><td>%s</td><td>%d.%d.%d.%d</td><td>? (no reply)</td></tr>",
                       node_role[i],
                       (node_ip[i] >> 24) & 0xff, (node_ip[i] >> 16) & 0xff,
                       (node_ip[i] >> 8)  & 0xff,  node_ip[i]        & 0xff);
        } else {
            web_printf("<tr><td>%s</td><td>%d.%d.%d.%d</td><td>%d dBm</td></tr>",
                       node_role[i],
                       (node_ip[i] >> 24) & 0xff, (node_ip[i] >> 16) & 0xff,
                       (node_ip[i] >> 8)  & 0xff,  node_ip[i]        & 0xff,
                       node_rssi_val[i]);
        }
    }
    web_printf("</table>");
    if (node_count == 0) {
        web_printf("<p style='color:#bbb;font-size:.85em'>No sensor nodes discovered yet</p>");
    }
}

// ---- web SUB: called via <?web refresh_rssi ?> on home_nodes.html's load
// -- just sets a flag (non-blocking, safe from a CGI sub -- see
// poll_node_rssi's own comment for why calling http() directly from here
// would be a problem); web_user_loop() does the actual blocking interrogation. ----
void refresh_rssi(void) {
    rssi_refresh_requested = 1;
}

// ---- interrogate every discovered node's /?node_rssi CGI. Called from
// web_user_loop() ONLY (never from refresh_rssi() or any other web-exposed
// sub): each HTTP GET blocks, and refresh_rssi() is invoked as a CGI
// callback from inside lwIP's own httpd request handling for the page
// that's rendering -- calling a blocking wifi_http_get() (which re-enters
// the network stack's poll loop) from there would mean re-entering lwIP's
// own call stack mid-unwind, not just "slow". web_user_loop() is clean
// top-level context, so it's the only safe place for this. Interrogates ALL
// discovered nodes regardless of node_miss -- that counter tracks UDP
// discovery replies, a different channel from this HTTP check -- and
// deliberately doesn't skip nodes that are probably down: this page exists
// to answer "is this node actually reachable, or do I need another mesh
// router?", and a node that times out is answering that question, not just
// making you wait. ----
static void poll_node_rssi(void) {
    for (int i = 0; i < node_count; i++) {
        int ok = wifi_http_get(node_ip[i], 80, "/?node_rssi", "", http_buf, sizeof(http_buf)) == 0;
        char *eq = ok ? strchr(http_buf, '=') : NULL;
        node_rssi_val[i] = eq ? parse_int(eq + 2) : NODE_RSSI_UNKNOWN;
        // The soil node is asleep here -- fall back to the RSSI it pushed on
        // its last wake (still unknown until the first push lands).
        if (!eq && !strcmp(node_role[i], "soil1_pct")) node_rssi_val[i] = soil1_rssi;
        if (!eq && !strcmp(node_role[i], "soil2_pct")) node_rssi_val[i] = soil2_rssi;
    }
}

// ---- web SUB: called via <?web refresh_states ?> on home_monitor.html's
// load -- same on-demand pattern as refresh_rssi(): just sets a flag
// (non-blocking, safe from a CGI sub); web_user_loop() does the actual
// blocking HTTP reads. ----
void refresh_states(void) {
    states_refresh_requested = 1;
}

// ---- reads back real on/off state from the Shelly RPC and Kauf/ESPHome
// REST APIs. Called from web_user_loop() only, same reentrancy reason as
// poll_node_rssi(). Both JSON fields we're hunting for land within the
// first ~100 bytes of a compact response, well inside http_buf's cap. ----
static void poll_device_states(void) {
    static char NEEDLE_ON[]      = "\"output\":true";
    static char NEEDLE_KAUF_ON[] = "\"state\":\"ON\"";

    wifi_http_get(LR_IP, 80, "/rpc/Switch.GetStatus?id=0", "", http_buf, sizeof(http_buf));
    lr_state = strstr(http_buf, NEEDLE_ON) != NULL;

    wifi_http_get(LANAI_IP, 80, "/rpc/Switch.GetStatus?id=0", "", http_buf, sizeof(http_buf));
    lanai_state = strstr(http_buf, NEEDLE_ON) != NULL;

    // Kauf/ESPHome state reads are GET (only turn_on/turn_off/toggle need POST).
    wifi_http_get(KAUF_IP, 80, KAUF_PATH, "", http_buf, sizeof(http_buf));
    kauf_state = strstr(http_buf, NEEDLE_KAUF_ON) != NULL;
}

// ---- web SUBs: light/bulb control, called via /?lr_on etc. from the page.
// Only set the deferred cmd flag + an optimistic state -- see shelly_cmd's
// own comment for why these must never block. via_tunnel() gates these
// (manual button clicks) but NOT check_sched()'s own direct writes to the
// same cmd flags below -- a scheduled action must fire regardless of
// whether the LAST http request happened to arrive via the tunnel. ----
void lr_on(void)     { if (via_tunnel()) return; shelly_cmd = 1; lr_state    = 1; }
void lr_off(void)    { if (via_tunnel()) return; shelly_cmd = 2; lr_state    = 0; }
void lanai_on(void)  { if (via_tunnel()) return; shelly_cmd = 3; lanai_state = 1; }
void lanai_off(void) { if (via_tunnel()) return; shelly_cmd = 4; lanai_state = 0; }
void kauf_on(void)   { if (via_tunnel()) return; kauf_cmd   = 1; kauf_state  = 1; }
void kauf_off(void)  { if (via_tunnel()) return; kauf_cmd   = 2; kauf_state  = 0; }

// sensor_motion.bas has no fixed IP (unlike the Shelly/Kauf devices) -- it's
// found dynamically via find_node_ip(), same as the sensor nodes are. These
// just set the deferred flag; web_user_loop() does the actual HTTP push.
void garage_on(void)  { if (via_tunnel()) return; garage_cmd = 1; garage_state = 1; }
void garage_off(void) { if (via_tunnel()) return; garage_cmd = 2; garage_state = 0; }

// ---- check schedule for one zone; fires *cmd_var if it is on/off time.
// cmd_var lets Shelly zones (shelly_cmd, GET-based) and the Kauf bulb
// (kauf_cmd, POST-based) share this same routine with their own flag.
// on_sunset overrides on_hr/on_mn with this month's sunset+offset if set.
// *last_min is an edge detector: without it, this fires on EVERY
// web_user_loop() pass for the whole 60-sec window the clock matches --
// which can steamroll a manual off click made during that same minute,
// since the very next pass just re-fires "on" again. Only re-evaluate once
// per minute change. ----
static void check_sched(int *cmd_var, int *last_min, int sched,
                         int on_hr, int on_mn, int off_hr, int off_mn, int on_sunset,
                         int cmd_on, int cmd_off) {
    if (!sched) return;
    uint32_t t  = local_time();
    if (t == 0) return;                     // NTP not synced yet -- no wall clock to act on
    int hr = (int)((t / 3600) % 24);
    int mn = (int)((t / 60)   % 60);
    int cur_min = hr * 60 + mn;
    if (cur_min == *last_min) return;   // already handled this minute
    *last_min = cur_min;

    int eff_on_hr, eff_on_mn;
    if (on_sunset) {
        int on_min_val = SUNSET_MIN[sunset_month_idx()] + SUNSET_OFFSET_MIN;
        eff_on_hr = (on_min_val / 60) % 24;
        eff_on_mn = on_min_val % 60;
    } else {
        eff_on_hr = on_hr;
        eff_on_mn = on_mn;
    }
    if (hr == eff_on_hr && mn == eff_on_mn) *cmd_var = cmd_on;
    if (hr == off_hr    && mn == off_mn)    *cmd_var = cmd_off;
}

// ---- "dark during daytime" override for one zone (living room / lanai /
// storm-darkened afternoon, solar eclipse -- see this file's own header
// comment on amb_lite). Runs every web_user_loop() pass (unlike
// check_sched's once-a-minute edge detector) since it's driven by crossing
// a hysteresis band, not by matching a wall-clock minute -- there's no
// "already handled this" case to dedupe. *dark_active is the edge detector
// instead: cmd_on fires once when amb_lite first drops below the low
// edge, cmd_off fires once when it climbs back above the high edge. A
// manual click in between is left alone, same as check_sched's own manual-
// click tolerance -- but like check_sched, a real day/night transition is
// still allowed to steamroll stale manual state (deliberate, matches this
// file's overall philosophy: automatic actions always take priority). ----
static void check_dark_override(int *cmd_var, int *dark_active, int enabled,
                                 int on_hr, int on_mn, int cmd_on, int cmd_off) {
    if (!enabled || amb_lite < 0) return;   // feature off, or no sensor data yet
    uint32_t t = local_time();
    if (t == 0) return;                     // NTP not synced yet -- no wall clock to act on
    int cur_min = (int)((t / 60) % (24 * 60));
    int window_end = on_hr * 60 + on_mn;
    int in_window = (window_end > DARK_WINDOW_START_MIN)
                  && (cur_min >= DARK_WINDOW_START_MIN) && (cur_min < window_end);
    if (!in_window) {
        *dark_active = 0;   // window closed -- release the latch so tomorrow's dark spell can re-trigger
        return;
    }
    if (!*dark_active && amb_lite < dark_thresh - DARK_HYST / 2) {
        *dark_active = 1;
        *cmd_var = cmd_on;
    } else if (*dark_active && amb_lite > dark_thresh + DARK_HYST / 2) {
        *dark_active = 0;
        *cmd_var = cmd_off;
    }
}

// ---- seasonal flash: step the Kauf bulb through the 4 saved colors, then
// settle on plain white. Called from web_user_loop() (never a CGI sub) --
// same blocking-call rule as poll_device_states()/poll_node_rssi(). ----
static void kauf_flash_step(int r, int g, int b) {
    char path[160];
    sprintf(path, KAUF_PATH "/turn_on?color_mode=rgb&brightness=255&r=%d&g=%d&b=%d", r, g, b);
    wifi_http_post(KAUF_IP, 80, path, "", http_buf, sizeof(http_buf));
}
static void do_kauf_flash(void) {
    kauf_flash_step(flash1_r, flash1_g, flash1_b); delay_ms(FLASH_HOLD_MS);
    kauf_flash_step(flash2_r, flash2_g, flash2_b); delay_ms(FLASH_HOLD_MS);
    kauf_flash_step(flash3_r, flash3_g, flash3_b); delay_ms(FLASH_HOLD_MS);
    kauf_flash_step(flash4_r, flash4_g, flash4_b); delay_ms(FLASH_HOLD_MS);
    kauf_flash_step(255, 255, 255);   // settle on white, not off
}

// ---- web SUB: called via /?save_settings from the Schedule page's JS,
// after the individual field writes land -- one flash write per Save
// click, not one per field. ----
void save_settings(void) {
    if (via_tunnel()) return;
    settings[0]  = SETTINGS_MAGIC;
    settings[1]  = lr_sched;     settings[2]  = lr_on_hr;     settings[3]  = lr_on_mn;
    settings[4]  = lr_off_hr;    settings[5]  = lr_off_mn;
    settings[6]  = lanai_sched;  settings[7]  = lanai_on_hr;  settings[8]  = lanai_on_mn;
    settings[9]  = lanai_off_hr; settings[10] = lanai_off_mn;
    settings[11] = kauf_sched;   settings[12] = kauf_on_hr;   settings[13] = kauf_on_mn;
    settings[14] = kauf_off_hr;  settings[15] = kauf_off_mn;
    settings[16] = flash_enabled;
    settings[17] = flash_interval_sec;
    settings[18] = flash1_r; settings[19] = flash1_g; settings[20] = flash1_b;
    settings[21] = flash2_r; settings[22] = flash2_g; settings[23] = flash2_b;
    settings[24] = flash3_r; settings[25] = flash3_g; settings[26] = flash3_b;
    settings[27] = flash4_r; settings[28] = flash4_g; settings[29] = flash4_b;
    settings[30] = lr_on_sunset;
    settings[31] = lanai_on_sunset;
    settings[32] = kauf_on_sunset;
    settings[33] = lr_dark_ovr;
    settings[34] = lanai_dark_ovr;
    settings[35] = kauf_dark_ovr;
    settings[36] = dark_thresh;
    // WriteFlash only erases a sector the first time it's targeted after
    // boot; every save after that would only be able to clear bits, never
    // set them, since this always targets the same address -- OR in bit 1
    // to force a fresh erase on every single save.
    WriteFlash(SETTINGS_FLASH_ADDR | 2, (uint32_t)(uintptr_t)settings, sizeof(settings));
}

// ---- read settings[] back from flash at boot. If settings[0] doesn't
// match SETTINGS_MAGIC, the sector's never been written (erased flash reads
// as all-1s) -- leave whatever defaults web_user_setup() already set alone.
// Flash is memory-mapped, so this is a plain read, no ROM API needed. ----
static void load_settings(void) {
    memcpy(settings, (void *)(uintptr_t)SETTINGS_FLASH_ADDR, sizeof(settings));
    if (settings[0] != SETTINGS_MAGIC) return;

    lr_sched     = settings[1];  lr_on_hr     = settings[2];  lr_on_mn     = settings[3];
    lr_off_hr    = settings[4];  lr_off_mn    = settings[5];
    lanai_sched  = settings[6];  lanai_on_hr  = settings[7];  lanai_on_mn  = settings[8];
    lanai_off_hr = settings[9];  lanai_off_mn = settings[10];
    kauf_sched   = settings[11]; kauf_on_hr   = settings[12]; kauf_on_mn   = settings[13];
    kauf_off_hr  = settings[14]; kauf_off_mn  = settings[15];
    flash_enabled      = settings[16];
    flash_interval_sec = settings[17];
    flash1_r = settings[18]; flash1_g = settings[19]; flash1_b = settings[20];
    flash2_r = settings[21]; flash2_g = settings[22]; flash2_b = settings[23];
    flash3_r = settings[24]; flash3_g = settings[25]; flash3_b = settings[26];
    flash4_r = settings[27]; flash4_g = settings[28]; flash4_b = settings[29];
    lr_on_sunset    = settings[30];
    lanai_on_sunset = settings[31];
    kauf_on_sunset  = settings[32];
    lr_dark_ovr     = settings[33];
    lanai_dark_ovr  = settings[34];
    kauf_dark_ovr   = settings[35];
    dark_thresh     = settings[36];
    // settings[33..36] didn't exist before this feature -- a flash blob saved
    // by older firmware reads those slots as 0 (zero-init RAM at the time it
    // was written), which would silently clobber dark_thresh's real default.
    // The *_dark_ovr flags reading 0 is fine (feature starts disabled either
    // way); only dark_thresh needs an explicit guard.
    if (dark_thresh <= 0) dark_thresh = 1000;
}

#if HAS_SECOND_CPU && defined(CORE0)
// ---- Core 1 (OLED display) status mailbox -- see bin/BASIClib/HUB_IPC.bas
// for the layout; kept identical here so the SAME Core 1 BASIC image (e.g.
// oled_display.bas) works whether Core 0 runs the .bas or this .c. Plain
// SCRATCH_X SRAM writes, no I/O -- cheap enough to call every
// web_user_loop() pass rather than throttled like the HTTP-based refreshes.
// Only compiled for the dual-core RP2350WIFI target: RP2040 has no Core 1,
// and reusing this address there would collide with system_RP2040.c's own
// SCRATCH_X use for WriteFlash diagnostics (see this file's header comment).
#ifndef IPC_ADDR                // a port can relocate the mailbox (ESP32: a RAM buffer)
#define IPC_ADDR       0x20080000u
#endif
#define IPC_MAX_NODES  16   // = MAX_NODES, matches HUB_IPC.bas
#define IPC_NODE_SZ    13
#define IPC_NODES_OFF  8
#define IPC_NO_TEMP    255
static uint8_t ipc_seq = 0;

static void wr_byte(uint32_t addr, uint8_t v) { *(volatile uint8_t *)(uintptr_t)addr = v; }

// seq is written LAST so Core 1 never sees a half-updated record: as long as
// it only trusts a change in seq to mean "go re-read everything", the
// payload bytes underneath it are always fully current by the time seq
// says so.
static void write_shared_status(void) {
    wr_byte(IPC_ADDR + 1, (uint8_t)node_count);
    wr_byte(IPC_ADDR + 2, (uint8_t)lr_state);
    wr_byte(IPC_ADDR + 3, (uint8_t)lanai_state);
    wr_byte(IPC_ADDR + 4, (uint8_t)kauf_state);

    for (int i = 0; i < IPC_MAX_NODES; i++) {
        uint32_t addr = IPC_ADDR + IPC_NODES_OFF + (uint32_t)i * IPC_NODE_SZ;
        if (i >= node_count) {
            wr_byte(addr, 0);
            wr_byte(addr + IPC_NODE_SZ - 2, 0);
            wr_byte(addr + IPC_NODE_SZ - 1, IPC_NO_TEMP);
            continue;
        }

        // sensor-node roles carry a real temperature -- everything else
        // (e.g. "MONITOR", another hub) shows the up/down flag instead
        char disp[16];
        strncpy(disp, node_role[i], sizeof(disp) - 1);
        disp[sizeof(disp) - 1] = 0;

        int tb = IPC_NO_TEMP;
        if (!strcmp(disp, "room_f"))   tb = room_f;
        if (!strcmp(disp, "lanai_f"))  tb = lanai_f;
        if (!strcmp(disp, "garage_f")) tb = garage_f;
        if (tb < 0 || tb > 254) tb = IPC_NO_TEMP;

        // strip a trailing "_f" for display -- "room_f" -> "room" etc.
        int len = (int)strlen(disp);
        if (len > 2 && !strcmp(disp + len - 2, "_f")) { disp[len - 2] = 0; len -= 2; }

        int rlen = len;
        if (rlen > IPC_NODE_SZ - 3) rlen = IPC_NODE_SZ - 3;
        for (int j = 0; j < rlen; j++) wr_byte(addr + j, (uint8_t)disp[j]);
        wr_byte(addr + rlen, 0);
        wr_byte(addr + IPC_NODE_SZ - 2, node_miss[i] < (node_push[i] ? PUSH_MISS_LIMIT : NODE_MISS_LIMIT) ? 1 : 0);
        wr_byte(addr + IPC_NODE_SZ - 1, (uint8_t)tb);
    }

    ipc_seq = (uint8_t)((ipc_seq % 255) + 1);   // never lands on 0 -- 0 means "no data yet"
    wr_byte(IPC_ADDR, ipc_seq);
}
#endif

// ---- one-time setup ----
void web_user_setup(void) {
    lt_tz_offset_min = TZ_OFFSET_MIN;
    lt_dst_rule      = DST_RULE;
#if HAS_SECOND_CPU && defined(CORE0)
    // Starts whatever's flashed at Core 1's own vector table (CORE1_CODE_ADDR)
    // -- e.g. an OLED-display BASIC program, entirely independent of this C
    // program on Core 0. Safe to call unconditionally: core1_launch() checks
    // Core 1's vector table for a valid SP/entry point itself and just
    // returns if there's none (matches BASIC2.c's own call site). Needs the
    // RP2350WIFI CPU target (-DUSE_WIFI -DCORE0 -DHAS_SECOND_CPU) -- plain
    // RP2350WIFI_1CORE has no dual-core support, so this whole block compiles out.
    core1_launch();
#endif

    MY_IP_NUM       = str2ip(MY_IP);
    TUNNEL_HOST_NUM = str2ip(TUNNEL_HOST);

    // default schedule: lr 6pm-11pm, lanai 7:30pm-10pm, both enabled -- may
    // be overwritten by load_settings() below if a save has ever happened.
    load_settings();

    web_wifi_join(WIFI_SSID, WIFI_PASS);
    if (wifi_ip_int()) MY_IP_NUM = wifi_ip_int();   // as the .bas's ENET_GETIP -- MY_IP is only the fallback
    wifi_ntp_sync("pool.ntp.org");
    last_trend_sec    = wifi_get_time();   // needs NTP synced first
    last_ntp_sync_sec = last_trend_sec;

    // pre-fill history with a fake day cycle so graph renders immediately
    for (int i = 0; i < HISTORY; i++) {
        lanai_hist[i] = (i < HISTORY / 2)
            ? 78 + 17 * i / (HISTORY / 2)
            : 95 - 17 * (i - HISTORY / 2) / (HISTORY / 2);
    }
    hist_count = HISTORY;
    hist_idx   = 0;
    last_sample_ms = TIMER / 1000;

    for (int i = 0; i < MAX_NODES; i++) node_rssi_val[i] = NODE_RSSI_UNKNOWN;

    discover_nodes();
    last_discover_us = TIMER;
    hub_wd_feed();
}

// ---- periodic work: called ~once a second while serving ----
void web_user_loop(void) {
    hub_wd_feed();
    node_rssi = wifi_rssi();   // here, never from poll() (a web-called sub)

    // wifi_ntp_sync() in web_user_setup() is a single attempt right after
    // web_wifi_join() -- if it loses that race (or the query just drops),
    // wifi_get_time() returns a flat 0 forever, nothing ever retries, and
    // check_sched()'s cur_min freezes on its first (bogus) value -- which
    // makes it think every later minute is "already handled", so schedules
    // silently stop firing forever while Save/reload still works fine
    // (flash-backed, unrelated to NTP). Keep retrying until it takes.
    uint32_t now_sec_ntp = wifi_get_time();
    if (now_sec_ntp == 0 && (uint32_t)(TIMER - last_ntp_try_us) > NTP_RETRY_US) {
        wifi_ntp_sync("pool.ntp.org");
        last_ntp_try_us = TIMER;
        if (wifi_get_time() != 0) last_ntp_sync_sec = wifi_get_time();
    } else if (now_sec_ntp != 0 && (uint32_t)(now_sec_ntp - last_ntp_sync_sec) >= NTP_RESYNC_SEC) {
        // weekly resync -- see NTP_RESYNC_SEC's own comment for why this is
        // needed even though wifi_get_time() already looks "synced"
        wifi_ntp_sync("pool.ntp.org");
        last_ntp_try_us    = TIMER;
        last_ntp_sync_sec  = wifi_get_time();
    }

    // rebroadcast quickly while no node has responded yet (freshly booted
    // hub, or all nodes currently offline); back off to the steady-state
    // interval once at least one node is known, to keep the network quiet
    // in production.
    uint32_t discovery_gap = (node_count == 0) ? DISCOVERY_EVERY_FAST : DISCOVERY_EVERY;
    if ((uint32_t)(TIMER - last_discover_us) > discovery_gap) {
        discover_nodes();
        last_discover_us = TIMER;
    }

    if (rssi_refresh_requested) {
        poll_node_rssi();
        rssi_refresh_requested = 0;
    }

    if (soil1_checkin_ip) {
        uint32_t ip = soil1_checkin_ip;
        soil1_checkin_ip = 0;
        register_push_node("soil1_pct", ip);
    }
    if (soil2_checkin_ip) {
        uint32_t ip = soil2_checkin_ip;
        soil2_checkin_ip = 0;
        register_push_node("soil2_pct", ip);
    }
    leak_service();

    check_sched(&shelly_cmd, &lr_last_min,    lr_sched,    lr_on_hr,    lr_on_mn,    lr_off_hr,    lr_off_mn,    lr_on_sunset,    1, 2);
    check_sched(&shelly_cmd, &lanai_last_min, lanai_sched, lanai_on_hr, lanai_on_mn, lanai_off_hr, lanai_off_mn, lanai_on_sunset, 3, 4);
    check_sched(&kauf_cmd,   &kauf_last_min,  kauf_sched,  kauf_on_hr,  kauf_on_mn,  kauf_off_hr,  kauf_off_mn,  kauf_on_sunset,  1, 2);

    check_dark_override(&shelly_cmd, &lr_dark_active,    lr_dark_ovr,    lr_on_hr,    lr_on_mn,    1, 2);
    check_dark_override(&shelly_cmd, &lanai_dark_active, lanai_dark_ovr, lanai_on_hr, lanai_on_mn, 3, 4);
    check_dark_override(&kauf_cmd,   &kauf_dark_active,  kauf_dark_ovr,  kauf_on_hr,  kauf_on_mn,  1, 2);

    // Pending on/off commands (button click or schedule) always go BEFORE
    // the states_refresh_requested poll below -- poll_device_states() is 3
    // sequential blocking HTTP round-trips, and a command sitting behind
    // that would make every button push feel sluggish.
    if (shelly_cmd == 1) { shelly_cmd = 0; lr_state    = 1; shelly(LR_IP,    "/rpc/Switch.Set?id=0&on=true");  }
    if (shelly_cmd == 2) { shelly_cmd = 0; lr_state    = 0; shelly(LR_IP,    "/rpc/Switch.Set?id=0&on=false"); }
    if (shelly_cmd == 3) { shelly_cmd = 0; lanai_state = 1; shelly(LANAI_IP, "/rpc/Switch.Set?id=0&on=true");  }
    if (shelly_cmd == 4) { shelly_cmd = 0; lanai_state = 0; shelly(LANAI_IP, "/rpc/Switch.Set?id=0&on=false"); }
    if (kauf_cmd == 1)   { kauf_cmd = 0;   kauf_state  = 1; wifi_http_post(KAUF_IP, 80, KAUF_PATH "/turn_on",  "", http_buf, sizeof(http_buf)); }
    if (kauf_cmd == 2)   { kauf_cmd = 0;   kauf_state  = 0; wifi_http_post(KAUF_IP, 80, KAUF_PATH "/turn_off", "", http_buf, sizeof(http_buf)); }
    if (garage_cmd == 1) { garage_cmd = 0; uint32_t ip = find_node_ip("garage_state"); if (ip) wifi_http_get(ip, 80, "/?garage_on",  "", http_buf, sizeof(http_buf)); }
    if (garage_cmd == 2) { garage_cmd = 0; uint32_t ip = find_node_ip("garage_state"); if (ip) wifi_http_get(ip, 80, "/?garage_off", "", http_buf, sizeof(http_buf)); }

    if (states_refresh_requested) {
        states_refresh_requested = 0;
        if ((uint32_t)(TIMER - last_states_poll_us) > STATES_POLL_MIN_GAP_US) {
            poll_device_states();
            last_states_poll_us = TIMER;
        }
    }

    if (flash_enabled && kauf_state) {
        if ((uint32_t)(TIMER - last_flash_us) > (uint32_t)(flash_interval_sec * 1000000)) {
            do_kauf_flash();
            last_flash_us = TIMER;
        }
    }

#if HAS_SECOND_CPU && defined(CORE0)
    write_shared_status();
#endif

    run_time  = (int)((g_total_run_ms  + 500) / 1000);
    idle_time = (int)((g_total_idle_ms + 500) / 1000);
    idle_percent = (run_time > 0) ? 100 * idle_time / run_time : 0;
}
