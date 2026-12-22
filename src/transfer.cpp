#include "transfer.h"

#include <Arduino.h>
#include <esp_rom_crc.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "dev"
#endif
#include <CaptiveDns.h>
#include <ESPmDNS.h>
#include <SD_MMC.h>
#include <WebServer.h>
#include <WiFi.h>

#include "audio.h"
#include "board_power.h"
#include "clock.h"
#include "config.h"
#include "library.h"
#include "storage.h"
#include "networks.h"
#include "ui.h"

static const uint32_t IDLE_TIMEOUT_MS = 10 * 60 * 1000;
static const size_t SEND_CHUNK = 4096;
static const int KEY_LEN = 6;

static WebServer server(80);
static CaptiveDns dns; // on the hotspot every name leads here, so phones open the page by themselves
static TransferInfo info = {};
static volatile bool stopRequested = false;
static TaskHandle_t task = nullptr;
static uint32_t lastRequestAt = 0;

static volatile bool hotspotOnly = false;

// The category icons as SVG, drawn like on zvukopis (ui.cpp, iconCategory),
// in the order of CategoryIcon; they take the text colour
static const char *const ICON_SVG[ICON_COUNT] = {
    "<circle cy=-4 r=4 /><rect x=-8 y=1 width=16 height=9 rx=4 />",
    "<path d='M0-10L-8 4H8Z'/><rect x=-1.7 y=4 width=3.4 height=6 />",
    "<circle r=9 fill=none stroke=currentColor stroke-width=2 /><circle cx=-3.5 cy=-3 r=1.4 /><circle cx=3.5 cy=-3 r=1.4 />"
    "<path d='M5 2.3A5.5 5.5 0 0 1-5 2.3' fill=none stroke=currentColor stroke-width=1.7 />",
    "<path fill-rule=evenodd d='M-10 0a10 10 0 1 0 20 0a10 10 0 1 0-20 0ZM1.5 4a2.5 2.5 0 1 0 5 0a2.5 2.5 0 1 0-5 0Z"
    "M-6.2-1.5a1.7 1.7 0 1 0 3.4 0a1.7 1.7 0 1 0-3.4 0ZM-2.7-5a1.7 1.7 0 1 0 3.4 0a1.7 1.7 0 1 0-3.4 0Z"
    "M1.8-3.5a1.7 1.7 0 1 0 3.4 0a1.7 1.7 0 1 0-3.4 0Z'/>",
    "<path d='M0-10L3.3-3.3L10 0L3.3 3.3L0 10L-3.3 3.3L-10 0L-3.3-3.3Z'/>",
    "<path d='M-10 0Q-7.5-9-5 0T0 0T5 0T10 0' fill=none stroke=currentColor stroke-width=2.6 />",
    "<circle cx=-3 cy=5.5 r=3.8 /><rect x=-0.2 y=-10 width=2 height=15.5 /><path d='M1.8-10V-4L7-3Z'/>",
    "<circle cx=-4.5 cy=-2.5 r=4.8 /><circle cx=4.5 cy=-2.5 r=4.8 /><path d='M-9.2-1H9.2L0 10Z'/>",
    "<circle cy=3 r=6 /><path d='M0-10L-5.7 1.5H5.7Z'/>",
    "<circle r=4.5 /><path d='M6.5 0H10M-6.5 0H-10M0 6.5V10M0-6.5V-10M4.6 4.6L7.1 7.1M-4.6-4.6L-7.1-7.1M4.6-4.6L7.1-7.1"
    "M-4.6 4.6L-7.1 7.1' stroke=currentColor stroke-width=1.6 />",
};

static String iconSvg(int icon, int size = 20) {
    return String("<svg class=icon width=") + size + " height=" + size + " viewBox='-11 -11 22 22' fill=currentColor>" +
           ICON_SVG[icon < ICON_COUNT ? icon : ICON_STAR] + "</svg>";
}

// Common time zones as POSIX rules, with the IANA names browsers report
struct Zone {
    const char *label;
    const char *posix;
    const char *iana; // space separated
};
static const Zone ZONES[] = {
    {"UTC", "UTC0", "UTC Etc/UTC"},
    {"London, Dublin, Lisbon", "GMT0BST,M3.5.0/1,M10.5.0", "Europe/London Europe/Dublin Europe/Lisbon Atlantic/Canary"},
    {"Central Europe (Berlin, Prague)", "CET-1CEST,M3.5.0,M10.5.0/3",
     "Europe/Berlin Europe/Paris Europe/Prague Europe/Bratislava Europe/Vienna Europe/Rome Europe/Madrid "
     "Europe/Warsaw Europe/Amsterdam Europe/Brussels Europe/Budapest Europe/Copenhagen Europe/Oslo "
     "Europe/Stockholm Europe/Zurich Europe/Belgrade Europe/Zagreb Europe/Ljubljana"},
    {"Eastern Europe (Athens, Kyiv)", "EET-2EEST,M3.5.0/3,M10.5.0/4",
     "Europe/Athens Europe/Helsinki Europe/Kiev Europe/Kyiv Europe/Bucharest Europe/Sofia Europe/Riga "
     "Europe/Tallinn Europe/Vilnius"},
    {"Istanbul", "<+03>-3", "Europe/Istanbul"},
    {"Moscow", "MSK-3", "Europe/Moscow"},
    {"Lagos", "WAT-1", "Africa/Lagos"},
    {"Cairo", "EET-2EEST,M4.5.5/0,M10.5.4/24", "Africa/Cairo"},
    {"Johannesburg", "SAST-2", "Africa/Johannesburg"},
    {"Nairobi", "EAT-3", "Africa/Nairobi"},
    {"Tehran", "<+0330>-3:30", "Asia/Tehran"},
    {"Dubai", "<+04>-4", "Asia/Dubai"},
    {"Karachi", "PKT-5", "Asia/Karachi"},
    {"India", "IST-5:30", "Asia/Kolkata Asia/Calcutta"},
    {"Kathmandu", "<+0545>-5:45", "Asia/Kathmandu"},
    {"Dhaka", "<+06>-6", "Asia/Dhaka"},
    {"Bangkok, Jakarta, Hanoi", "<+07>-7", "Asia/Bangkok Asia/Jakarta Asia/Ho_Chi_Minh"},
    {"China, Singapore, Perth", "CST-8",
     "Asia/Shanghai Asia/Hong_Kong Asia/Singapore Asia/Taipei Asia/Kuala_Lumpur Asia/Manila Australia/Perth"},
    {"Tokyo, Seoul", "JST-9", "Asia/Tokyo Asia/Seoul"},
    {"Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", "Australia/Adelaide"},
    {"Brisbane", "AEST-10", "Australia/Brisbane"},
    {"Sydney, Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3", "Australia/Sydney Australia/Melbourne Australia/Hobart"},
    {"Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3", "Pacific/Auckland"},
    {"Honolulu", "HST10", "Pacific/Honolulu"},
    {"Anchorage", "AKST9AKDT,M3.2.0,M11.1.0", "America/Anchorage"},
    {"Los Angeles, Vancouver", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles America/Vancouver America/Tijuana"},
    {"Denver", "MST7MDT,M3.2.0,M11.1.0", "America/Denver America/Edmonton"},
    {"Phoenix", "MST7", "America/Phoenix"},
    {"Chicago", "CST6CDT,M3.2.0,M11.1.0", "America/Chicago America/Winnipeg"},
    {"Mexico City", "CST6", "America/Mexico_City"},
    {"New York, Toronto", "EST5EDT,M3.2.0,M11.1.0", "America/New_York America/Toronto America/Detroit"},
    {"Bogot\u00e1, Lima", "<-05>5", "America/Bogota America/Lima"},
    {"Halifax", "AST4ADT,M3.2.0,M11.1.0", "America/Halifax"},
    {"S\u00e3o Paulo, Buenos Aires", "<-03>3", "America/Sao_Paulo America/Argentina/Buenos_Aires America/Montevideo"},
};

// For text people typed (category names, network names) going into the page
static void htmlEscape(const char *in, char *out, size_t len) {
    size_t n = 0;
    for (; *in && n + 7 < len; in++) {
        switch (*in) {
        case '<': n += snprintf(out + n, len - n, "&lt;"); break;
        case '>': n += snprintf(out + n, len - n, "&gt;"); break;
        case '&': n += snprintf(out + n, len - n, "&amp;"); break;
        case '"': n += snprintf(out + n, len - n, "&quot;"); break;
        default: out[n++] = *in; break;
        }
    }
    out[n] = 0;
}

// For network names in the scan results
static String jsonString(const String &in) {
    String out = "\"";
    for (unsigned i = 0; i < in.length(); i++) {
        char c = in[i];
        if (c == '"' || c == '\\') out += '\\';
        if ((uint8_t)c < 0x20) continue;
        out += c;
    }
    return out + "\"";
}

static bool findMoment(int number, int &index, Moment &moment) {
    for (int i = 0; i < momentCount(); i++) {
        if (momentGet(i, moment) && moment.number == number) {
            index = i;
            return true;
        }
    }
    return false;
}

// Name for downloads: the card's file name, or the same pattern for moments in memory
static void downloadName(const Moment &moment, char *buf, size_t len) {
    if (moment.fileName[0]) strlcpy(buf, moment.fileName, len);
    else storageMomentFileName(moment, buf, len); // held in memory: the name it would have on the card
}

static void noteRequest() {
    lastRequestAt = millis();
    info.requests++;
}

// --- The access key ---
// Six characters made when the web interface starts and shown on the screen,
// in the page's address: http://address/key. Opening that address puts the key
// in a cookie, and every route asks for the cookie. Someone on the same Wi-Fi
// who can't see the screen gets nothing, and neither does a web page open in
// the owner's browser: the cookie is marked SameSite=Strict, so the browser
// leaves it out of whatever another site makes it ask for.

static const char NEEDS_KEY[] = "Open the address shown on Zvukopis's screen, or scan its code.";

static const char NEEDS_KEY_PAGE[] PROGMEM = R"(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Zvukopis</title>
<style>body{margin:16px;background:#ececec;font-family:"Helvetica Neue",Helvetica,Arial,sans-serif;font-size:16px;line-height:1.5}</style>
</head><body><p>Open the address shown on Zvukopis's screen, or scan its code.</p></body></html>)";

// What the address with the key answers: the browser has the cookie from this
// response's header, and goes on to the page by itself
static const char KEY_PAGE[] PROGMEM = R"(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><meta http-equiv="refresh" content="0;url=/"><title>Zvukopis</title>
<style>body{margin:16px;background:#ececec;font-family:"Helvetica Neue",Helvetica,Arial,sans-serif;font-size:16px;line-height:1.5}</style>
</head><body><p><a href="/">Open the Zvukopis page</a></p></body></html>)";

// No 0/o and no 1/l/i, which look alike on the screen. Wi-Fi is on by the
// time this runs, and with the radio on esp_random() is truly random.
static void makeKey() {
    static const char ALPHABET[] = "abcdefghjkmnpqrstuvwxyz23456789";
    do {
        for (int i = 0; i < KEY_LEN; i++) info.key[i] = ALPHABET[esp_random() % (sizeof(ALPHABET) - 1)];
        info.key[KEY_LEN] = 0;
    } while (strcmp(info.key, "status") == 0 || strcmp(info.key, "backup") == 0); // two of the page's own addresses
}

// Compared to the end whatever differs, so that the time an answer takes
// tells nothing about how much of a guess was right
static bool sameText(const char *a, const char *b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

// The request carries the key, in the cookie "k" ("a=1; k=x7m2pq; b=2")
static bool hasKey() {
    size_t keyLen = strlen(info.key);
    if (keyLen == 0) return false;
    String cookies = server.header("Cookie");
    for (const char *p = cookies.c_str(); *p;) {
        while (*p == ' ' || *p == ';') p++;
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == keyLen + 2 && p[0] == 'k' && p[1] == '=' && sameText(p + 2, info.key, keyLen)) return true;
        p += len;
    }
    return false;
}

// The address or the name of this very device: "192.168.1.23",
// "zvukopis-ab12", or that name with a domain after it (".local", or the one
// a home router adds)
static bool namesThisDevice(const char *host) {
    if (strcmp(host, info.address) == 0) return true;
    size_t n = strlen(info.host);
    return n > 0 && strncmp(host, info.host, n) == 0 && (host[n] == 0 || host[n] == '.');
}

static bool toOwnName();

// A second lock on everything that changes something. Browsers say in the
// Origin header which site's page sends a POST. The cookie alone does not
// stop a browser too old to know SameSite, nor a page served under a name
// that ends in this device's own (the "site" is the same then); this does.
// The page that sends must be the one the request is addressed to, letter
// for letter, and that address this device's own: a pattern for the name
// would let through a site that merely begins with it. A request without
// the header is not from another site's page.
static bool fromOwnPage() {
    String origin = server.header("Origin");
    if (origin.length() == 0) return true;
    String own = String("http://") + server.hostHeader();
    origin.toLowerCase();
    own.toLowerCase();
    return origin == own && toOwnName();
}

// Phones and laptops check for a captive portal by fetching a known page;
// sending them here makes them open the zvukopis page by themselves. Only
// done on the hotspot, whose password they have read off the screen to get
// this far, so the address they are sent to has the key in it.
static void redirectToPage() {
    server.sendHeader("Location", String("http://") + info.address + "/" + info.key);
    server.send(302, "text/plain", "");
}

// The request was sent to this device under its own address or name, not
// under some other name that leads here (on the hotspot every name does)
static bool toOwnName() {
    String host = server.hostHeader();
    host.toLowerCase();
    int port = host.indexOf(':');
    if (port >= 0) host.remove(port);
    return namesThisDevice(host.c_str());
}

// The answer to a request without the key
static void refuse() {
    bool page = server.method() == HTTP_GET && server.uri() == "/";
    // Some sign-in checks on the hotspot ask for the front page of a name of
    // their own: those are sent on like the rest
    if (page && info.hotspot && !toOwnName()) redirectToPage();
    else if (page) server.send_P(403, PSTR("text/html; charset=utf-8"), NEEDS_KEY_PAGE);
    else server.send(403, "text/plain", NEEDS_KEY);
}

// Every route starts with this. False when the request has been refused:
// it came without the key, or it is a POST from another site's page.
// Only requests with the key count as use (`counts`: all but the page's own
// polling), so nobody else can keep the web interface from switching off.
static bool allowed(bool counts = true) {
    if (!hasKey() || (server.method() == HTTP_POST && !fromOwnPage())) {
        refuse();
        return false;
    }
    if (counts) noteRequest();
    return true;
}

// The address on the screen was opened: the key goes into the cookie. The
// answer is a small page that leads to the real one, not a redirect to it:
// a browser may leave a SameSite=Strict cookie out of a request it came to
// through redirects that began at another site (Firefox does), and that is
// how a phone or laptop arrives from its sign-in check on the hotspot.
static void sendKeyCookie() {
    noteRequest();
    server.sendHeader("Set-Cookie", String("k=") + info.key + "; Path=/; HttpOnly; SameSite=Strict");
    server.send_P(200, PSTR("text/html; charset=utf-8"), KEY_PAGE);
}

static const char PAGE_HEAD[] PROGMEM = R"(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Zvukopis</title>
<style>
:root{--bg:#ececec;--text:#000;--muted:#595959;--accent:#ffc72c;--warn:#f15656;--edge:16px;--line:1px;--unit:3rem}
*{box-sizing:border-box}html,body{margin:0}
body{background:var(--bg);color:var(--text);font-family:"Helvetica Neue",Helvetica,Arial,sans-serif;font-size:16px;line-height:1.5;-webkit-font-smoothing:antialiased;padding-bottom:40px}
a{color:inherit;text-underline-offset:.15em;text-decoration-thickness:1px}
small{font-size:13px;color:var(--muted)}
button,input,select{font:inherit;color:var(--text)}
button:focus-visible,a:focus-visible,input:focus-visible,select:focus-visible,.pick input:focus-visible+svg{outline:2px solid var(--accent);outline-offset:-2px}
h1{margin:0;padding:16px var(--edge) 12px;font-size:46px;font-weight:700;line-height:.95;letter-spacing:.01em;color:transparent;-webkit-text-stroke:1.5px var(--text)}@supports not (-webkit-text-stroke:1px #000){h1{color:var(--text)}}
.head{border-bottom:var(--line) solid var(--text)}
.stats{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));border-bottom:var(--line) solid var(--text)}
.stat{display:flex;flex-wrap:wrap;align-items:baseline;gap:2px .6rem;min-height:var(--unit);padding:6px 12px;font-size:14px;line-height:1.3}.stat+.stat{border-left:var(--line) solid var(--text)}
.stat small{font-size:13px}.stat b{font-weight:400;overflow-wrap:anywhere}
.tabs{display:grid;grid-template-columns:1fr 1fr;border-bottom:var(--line) solid var(--text)}
.tabs button{min-height:var(--unit);border:0;border-left:var(--line) solid var(--text);border-radius:0;padding:0 4px;background:transparent;cursor:pointer}
.tabs button:first-child{border-left:0}.tabs button:hover{background:var(--accent);color:#000}.tabs button.on{background:var(--text);color:#fff}
.tab{display:none}.tab.on{display:block}
.band{border-bottom:var(--line) solid var(--text)}.cell{min-width:0;padding:0}.cell+.cell{border-top:var(--line) solid var(--text)}
.cell>*{margin:0}.cell>*+*{border-top:var(--line) solid var(--text)}
h2{margin:0;padding:18px var(--edge) 8px;font-size:22px;font-weight:400;line-height:1.2;overflow-wrap:break-word}
.note{margin:0;padding:0 var(--edge) 22px;font-size:15px;line-height:1.4;color:var(--muted)}.cell>h2+.note,.cell>.note+.note{border-top:0}.cell>.note:first-child{padding-top:18px}
.cell>.row:last-child,.cell>table:last-child,.cell>#cats:last-child,.cell>.cal:last-child{border-bottom:var(--line) solid var(--text);margin-bottom:-1px}
.big{display:flex;justify-content:center;align-items:center;gap:.6rem;width:100%;min-height:5rem;border:0;border-radius:0;background:#fff;color:var(--text);font-size:22px;cursor:pointer}
.big:hover{background:var(--accent);color:#000}.big.rec{background:var(--text);color:#fff}.big:disabled{color:var(--muted);cursor:default}
.big .dot{width:.75em;height:.75em;border-radius:50%;background:var(--warn)}
#rectime:empty{display:none}.mono{font-variant-numeric:tabular-nums}
.row{display:flex;flex-wrap:wrap;gap:var(--line);background:var(--text)}
.row>*{flex:1 1 9rem;margin:0;min-width:0;min-height:var(--unit);background:#fff;border:0;border-radius:0;padding:6px var(--edge);display:flex;align-items:center;gap:.5rem;color:var(--text);text-decoration:none}
.row>label{flex-basis:12rem;flex-wrap:wrap}
.row>button,.row>a{justify-content:center;cursor:pointer}.row>button:hover,.row>a:hover{background:var(--accent);color:#000}
.row>button:disabled{color:var(--muted);background:#fff;cursor:default}
.row>.black{background:var(--text);color:#fff}
.row>input,.row>select{width:100%;max-width:none}
.row>label>input:not([type=checkbox]),.row>label>select{flex:1;min-width:0;border:0;padding:4px 0;background:none}
.row>span:not(.pick){flex-direction:column;align-items:flex-start;justify-content:center;gap:2px;line-height:1.3}.row>span b{font-weight:400}
.row>.ic{flex:0 0 var(--unit);padding:0}.row>select#ssid{flex:4 1 12rem}
input[type=checkbox]{appearance:none;width:1em;height:1em;margin:0;border:var(--line) solid var(--text);border-radius:0;background:#fff;cursor:pointer}input[type=checkbox]:checked{background:var(--text)}
.row>input[type=file]{flex:3 1 14rem;padding:0;overflow:hidden}
input[type=file]::file-selector-button{font:inherit;color:var(--text);background:#fff;border:0;border-right:var(--line) solid var(--text);border-radius:0;padding:12px var(--edge);margin:0 .5rem 0 0;cursor:pointer}
input[type=file]::file-selector-button:hover{background:var(--accent)}
.ic{border:0;background:#fff;color:var(--text);border-radius:0;display:inline-flex;align-items:center;justify-content:center;padding:0;cursor:pointer}
.ic:hover{background:var(--accent);color:#000}.ic:disabled{background:#fff;color:var(--muted);cursor:default}.ic svg{width:18px;height:18px;fill:currentColor}
table{width:100%;border-collapse:collapse;background:#fff}
td{padding:6px var(--edge);height:var(--unit);border-top:var(--line) solid var(--text);vertical-align:middle;line-height:1.3}
tr:first-child td,tr.first td{border-top:0}
td.r{text-align:right;white-space:nowrap;padding-left:.5rem;padding-right:.5rem}
td.c{width:var(--unit);min-width:var(--unit);padding:0;position:relative;border-left:var(--line) solid var(--text)}td.c:first-child{border-left:0}td.c+td{border-left:var(--line) solid var(--text)}
td.c .ic{position:absolute;inset:0;width:100%;height:100%}
.tag{margin-left:.4rem;padding:1px 7px 2px;border:var(--line) solid var(--text);font-size:13px;line-height:1.35;white-space:nowrap}
#cats{display:flex;flex-direction:column;gap:var(--line);background:var(--text)}
.row.cat>input{flex:0 0 9.25rem;padding:6px 10px}
.row.cat>.pick{flex:1 1 13.75rem;padding:0 2px;gap:0;justify-content:space-between}
.pick label{flex:0 0 22px;align-self:stretch;display:flex;align-items:center;justify-content:center;cursor:pointer;color:var(--text)}
.pick label:hover{background:var(--accent);color:#000}.pick label:has(input:checked){background:var(--text);color:#fff}
.pick input{position:absolute;opacity:0;width:0;height:0}.pick svg{width:18px;height:18px;display:block}
.cal{background:#fff}.cal .head{display:flex;align-items:stretch;min-height:var(--unit);border-bottom:var(--line) solid var(--text)}
.cal .head b{flex:1;display:flex;align-items:center;justify-content:center;font-weight:400}
.cal .head .ic{flex:0 0 var(--unit)}.cal .head .ic:first-child{border-right:var(--line) solid var(--text)}.cal .head .ic:last-child{border-left:var(--line) solid var(--text)}
.cal .grid{display:grid;grid-template-columns:repeat(7,1fr)}.cal .grid>*{border-top:var(--line) solid #c4c4c4;border-right:var(--line) solid #c4c4c4}.cal .grid>*:nth-child(7n){border-right:0}
.cal .wd{border-top:0;text-align:center;font-size:13px;color:var(--muted);padding:6px 0}
.cal .day{aspect-ratio:1;border-radius:0;background:none;color:inherit;padding:0;display:flex;flex-direction:column;align-items:center;justify-content:center;line-height:1.1;cursor:default;font:inherit}
.cal .day.has{font-weight:700;cursor:pointer}.cal .day.has:hover{background:var(--accent)}.cal .day small{font-weight:400}
.cal .day.on{background:var(--text);color:#fff}.cal .day.on small{color:#ccc}.cal .day.off{color:var(--muted)}
@media (min-width:720px){:root{--edge:20px}h1{font-size:72px;padding:22px var(--edge) 16px}h2{font-size:clamp(22px,2vw,28px)}.stat{font-size:15px;padding:6px var(--edge)}}
@media (max-width:719px){.row>input[type=file]{flex:1 1 100%}}
@media (max-width:899px){.tab>.band{border-bottom-width:3px}.tabs{border-bottom-width:3px}h2::before{content:"";display:inline-block;width:.5em;height:.5em;margin-right:.45em;background:var(--accent);vertical-align:.08em}}
@media (min-width:900px){.band{display:grid;grid-template-columns:repeat(12,minmax(0,1fr))}.cell+.cell{border-top:0;border-left:var(--line) solid var(--text)}.cell.last{border-left-width:3px}.c2{grid-column:span 2}.c3{grid-column:span 3}.c4{grid-column:span 4}.c5{grid-column:span 5}.c9{grid-column:span 9}.cell.last{order:1}h2{padding-top:22px}.note{padding-bottom:30px}.cell>.note:first-child{padding-top:22px}.stat{padding:22px var(--edge) 24px}}
</style></head><body>
)";

static const char PAGE_TAIL[] PROGMEM = R"(
<script>
const $=id=>document.getElementById(id);
const t=s=>Math.floor(s/60)+':'+String(Math.floor(s%60)).padStart(2,'0');
const PLAY='<svg viewBox="0 0 16 16"><path d="M3 1.5v13l11-6.5z"/></svg>',STOP='<svg viewBox="0 0 16 16"><rect x="2.5" y="2.5" width="11" height="11" rx="1.5"/></svg>';
async function post(u,body){const r=await fetch(u,{method:'POST',body:body});if(!r.ok)alert(await r.text());location.reload()}
function setClock(){post('/time?ms='+Date.now())}
function showTab(t){for(const n of ['live','settings']){$(n).classList.toggle('on',n===t);$('tab-'+n).classList.toggle('on',n===t)}
 const h=t==='live'?'#recording':'#settings';if(location.hash!==h)history.replaceState(null,'',h)}
showTab(location.hash==='#settings'?'settings':location.hash==='#live'||location.hash==='#recording'?'live':firstTab);
function del(n){if(confirm('Delete '+document.getElementById('pb-'+n).closest('tr').querySelector('b').textContent+'? This can\'t be undone.'))post('/delete?n='+n)}
// Calendar of the days with moments; a day filters the list and can be downloaded on its own
const DAYS={};for(const r of document.querySelectorAll('#moments tr[data-day]')){const d=r.dataset.day;if(/^\d{4}-\d\d-\d\d$/.test(d))DAYS[d]=(DAYS[d]||0)+1}
let calMonth=null,calDay=null;
const MONTHS=['January','February','March','April','May','June','July','August','September','October','November','December'];
function calInit(){const c=$('cal');if(!c)return;const ds=Object.keys(DAYS).sort();if(!ds.length){c.style.display='none';return}
 let keep=null;try{keep=sessionStorage.getItem('calDay')}catch(e){}
 calMonth=ds[ds.length-1].slice(0,7);if(keep&&DAYS[keep]){calPick(keep)}else calDraw()}
function calMove(n){const [y,m]=calMonth.split('-').map(Number);const d=new Date(y,m-1+n,1);
 calMonth=d.getFullYear()+'-'+String(d.getMonth()+1).padStart(2,'0');calDraw()}
function calDraw(){const [y,m]=calMonth.split('-').map(Number);const first=new Date(y,m-1,1),days=new Date(y,m,0).getDate();
 let h='<div class=head><button class=ic onclick=calMove(-1) title="Previous month"><svg viewBox="0 0 16 16"><path d="M10.5 2 4.5 8l6 6 1.4-1.4L7.3 8l4.6-4.6z"/></svg></button><b>'+MONTHS[m-1]+' '+y+'</b><button class=ic onclick=calMove(1) title="Next month"><svg viewBox="0 0 16 16"><path d="M5.5 2 11.5 8l-6 6-1.4-1.4L8.7 8 4.1 3.4z"/></svg></button></div><div class=grid>';
 for(const w of ['Mo','Tu','We','Th','Fr','Sa','Su'])h+='<div class=wd>'+w+'</div>';
 for(let i=0;i<(first.getDay()+6)%7;i++)h+='<div></div>';
 for(let d=1;d<=days;d++){const k=calMonth+'-'+String(d).padStart(2,'0'),n=DAYS[k];
  h+=n?'<button class="day has'+(k===calDay?' on':'')+'" data-k='+k+'>'+d+'<small>'+n+'</small></button>':'<div class="day off">'+d+'</div>'}
 for(let i=(first.getDay()+6)%7+days;i%7;i++)h+='<div></div>';
 $('cal').innerHTML=h+'</div>';$('cal').onclick=e=>{const b=e.target.closest('.has');if(b)calPick(b.dataset.k)}}
function calPick(k){calDay=calDay===k?null:k;try{if(calDay)sessionStorage.setItem('calDay',calDay);else sessionStorage.removeItem('calDay')}catch(e){}
 calMonth=calDay?calDay.slice(0,7):calMonth;calDraw();
 let first=true;for(const r of document.querySelectorAll('#moments tr[data-day]')){const on=!calDay||r.dataset.day===calDay;r.style.display=on?'':'none';r.classList.toggle('first',on&&first);if(on)first=false}
 const row=$('dayrow');if(!calDay){row.style.display='none';return}
 const [y,m,d]=calDay.split('-');const n=DAYS[calDay];
 row.style.display='';row.innerHTML='<span><b>'+Number(d)+' '+MONTHS[m-1]+' '+y+'</b><small>'+n+' moment'+(n==1?'':'s')+'</small></span>'+
  '<a href="/backup?day='+calDay+'" download>Download this day</a><button onclick=calPick(calDay)>Show all days</button>'}
calInit();
let playing=null;
function stopped(){if(playing===null)return;$('pb-'+playing).innerHTML=PLAY;$('pb-'+playing).title='Play';
 const d=$('dur-'+playing);d.textContent=d.dataset.len;playing=null}
function togglePlay(n){const p=$('player');
 if(playing===n){p.pause();p.currentTime=0;stopped();return}
 if(playing!==null)stopped();
 playing=n;p.src='/moment?n='+n+'&play=1';p.play();$('pb-'+n).innerHTML=STOP;$('pb-'+n).title='Stop';
 p.ontimeupdate=()=>{if(playing===n)$('dur-'+n).textContent=t(p.currentTime)+' / '+t(p.duration||0)};
 p.onended=stopped}
async function saveVarispeed(which){const v=$('v'+which).value;
 const r=await fetch('/varispeed?'+which+'='+v,{method:'POST'});if(!r.ok)alert(await r.text())}
async function setGain(){const r=await fetch('/gain?db='+$('gain').value,{method:'POST'});if(!r.ok)alert(await r.text());poll()}
function addSchedule(){
 const d=$('date').value,tm=$('time').value.trim();
 if(!d){alert('Choose a date');return}
 if(!/^([01]?[0-9]|2[0-3]):[0-5][0-9](:[0-5][0-9])?$/.test(tm)){alert('Write the time as 24-hour HH:MM, for example 06:30');return}
 const r=$('rep').value;
 post('/schedule/add?date='+d+'&time='+tm+'&seconds='+$('len').value+'&daily='+(r=='day'?1:0)+(r>0?'&every='+r+'&span='+$('span').value+'&merge='+($('merge').checked?1:0):''))}
function repChanged(){$('spanl').hidden=$('mergel').hidden=!($('rep').value>0);planText()}
function words(s){s=+s;const h=Math.floor(s/3600),m=Math.floor(s%3600/60),x=s%60,w=(n,u)=>n?n+' '+u+(n>1?'s':''):'';
 return[w(h,'hour'),w(m,'minute'),w(x,'second')].filter(Boolean).join(' ')}
function planText(){const o=$('plan');if(!o)return;
 const d=$('date').value,tm=$('time').value.trim(),r=$('rep').value,len=+$('len').value;
 if(!d||!/^([01]?[0-9]|2[0-3]):[0-5][0-9](:[0-5][0-9])?$/.test(tm)){o.textContent='';return}
 const p=tm.split(':'),t0=new Date(d+'T'+('0'+p[0]).slice(-2)+':'+p[1]+':'+(p[2]||'00'));
 const day=x=>x.toLocaleDateString('en-GB',{weekday:'short',day:'numeric',month:'short'}),hm=x=>x.toTimeString().slice(0,p[2]?8:5);
 let s='Records for '+words(len);
 if(r=='day')s+=' every day at '+hm(t0)+', first on '+day(t0)+'.';
 else if(r>0){const n=Math.max(1,Math.floor($('span').value/r)),last=new Date(t0.getTime()+(n-1)*r*60000);
  s+=' every '+(r==60?'hour':r>60?r/60+' hours':r+' minutes')+', from '+day(t0)+' '+hm(t0)+' until '+day(last)+' '+hm(last)+'. That is '+n+' recording'+(n>1?'s':'')+'.';
  if($('merge').checked)s+=' After the last one they are merged into one moment, a timelapse of '+words(n*len)+', and the single recordings are removed.';
  if(len>=r*60)s='The length has to be shorter than the interval.';else if(n>MOST)s+=' Zvukopis takes '+MOST+' at most.'}
 else s+=' on '+day(t0)+' at '+hm(t0)+'.';
 o.textContent=s}
function unschedule(s){post('/schedule/remove?start='+s)}
function catRows(){return document.querySelectorAll('#cats .row[data-slot]')}
function catButtons(){const n=catRows().length;$('addcat').style.display=n<CATEGORY_MAX?'':'none';$('removecat').style.display=n>1?'':'none'}
function saveCategories(){
 const q=new URLSearchParams(),rows=catRows();q.set('count',rows.length);
 rows.forEach((r,j)=>{const i=j+1;q.set('name'+i,r.querySelector('input[id^=name]').value);q.set('icon'+i,r.querySelector('input[type=radio]:checked').value)});
 post('/categories?'+q)}
function addCategory(){
 const n=catRows().length+1;if(n>CATEGORY_MAX)return;
 const r=$('catrow').content.firstElementChild.cloneNode(true);r.dataset.slot=n;
 r.querySelector('input[id^=name]').id='name'+n;for(const i of r.querySelectorAll('input[type=radio]'))i.name='icon'+n;
 $('cats').appendChild(r);r.querySelector('input[id^=name]').focus();$('catnote').textContent='New tags are kept when you press Save.';catButtons()}
function removeCategory(){
 const rows=catRows();if(rows.length<=1)return;rows[rows.length-1].remove();
 $('catnote').textContent='Removed when you press Save; moments tagged with it lose the tag.';catButtons()}
catButtons();
function zoneChanged(){$('customtz').style.display=$('tz').value==='custom'?'':'none';$('savetz').disabled=false}
function useBrowserZone(){
 const z=Intl.DateTimeFormat().resolvedOptions().timeZone;
 for(const o of $('tz').options)if((o.dataset.iana||'').split(' ').includes(z)){$('tz').value=o.value;zoneChanged();return}
 alert('Zvukopis has no rule for '+z+'. Choose the nearest zone, or enter a POSIX rule under Custom.')}
function saveZone(){const v=$('tz').value==='custom'?$('customtz').value.trim():$('tz').value;
 if(!v){alert('Enter a POSIX time zone rule');return} post('/timezone',new URLSearchParams({tz:v}))}
async function scan(){
 $('ssid').innerHTML='<option>Looking for networks...</option>';
 try{const nets=await(await fetch('/wifi/scan')).json();
  $('ssid').innerHTML=nets.map(n=>'<option>'+n.ssid.replace(/&/g,'&amp;').replace(/</g,'&lt;')+'</option>').join('')+'<option value="">Other...</option>';
 }catch(e){$('ssid').innerHTML='<option value="">Other...</option>'}
 ssidChanged()}
function ssidChanged(){$('otherssid').style.display=$('ssid').value===''?'':'none'}
function saveWifi(){const s=$('ssid').value||$('otherssid').value.trim();
 if(!s){alert('Choose or enter a network');return}
 post('/wifi/save',new URLSearchParams({ssid:s,password:$('pass').value}))}
function forget(i,n){if(confirm('Forget '+n+'?'))post('/wifi/forget?i='+i)}
async function upload(){const f=$('docfile').files[0];if(!f){alert('Choose a .md or .txt file first');return}
 const fd=new FormData();fd.append('doc',f,f.name);$('upbtn').disabled=true;
 const r=await fetch('/library/upload',{method:'POST',body:fd});if(!r.ok)alert(await r.text());location.reload()}
function deldoc(f,t){if(confirm('Delete '+t+' from the device?'))post('/library/delete?f='+encodeURIComponent(f))}
let recState='idle';
async function toggleRecord(){
 try{const r=await fetch(recState=='recording'?'/record/stop':'/record/start?seconds='+$('reclen').value,{method:'POST'});
  if(!r.ok)alert(await r.text())}catch(e){alert('Zvukopis is not answering. Is its web interface still on?')}
 poll()}
// 403: the page is from an earlier start of the web interface; loaded again, it says where to go.
// LIST and NOTICE are what the page was made from: it loads again when the moments change or something went wrong
async function poll(){
 try{const r=await fetch('/status');if(r.status==403){location.reload();return}
  const st=await r.json(),busy=st.state=='recording'||st.state=='saving';
  recState=st.state;const b=$('recbtn');b.disabled=st.state=='saving';b.classList.toggle('rec',st.state=='recording');
  $('reclabel').textContent=st.state=='recording'?'Stop':st.state=='saving'?'Saving...':'Record';
  $('rectime').textContent=st.state=='recording'?t(st.seconds)+(st.limit<86400?' / '+t(st.limit):''):'';
  $('gain').options[0].textContent='Auto'+(st.gainSetting<0?' (now '+st.gain+' dB)':'');
  for(const d of document.querySelectorAll('.del'))d.disabled=busy;
  if(st.list!==LIST||(st.notice&&st.notice!==NOTICE))location.reload();
 }catch(e){}}
setInterval(poll,1000);poll();planText();
if($('ssid')&&firstTab==='settings')scan();else if($('ssid'))ssidChanged();
</script></body></html>)";

static const int GAIN_STEPS[] = {GAIN_AUTO, 18, 24, 30, 36, 42, 48, 54};
static const int LENGTHS[] = {10, 30, 60, 120, 300, 600, 1800, 3600, 7200, 14400, 28800, 43200};

// What the page is put together in. These were arrays on the stack of the
// task, over 4 KB of its 8; now they are in PSRAM for as long as one page
// takes (the server handles one request at a time).
struct PageScratch {
    char piece[2048];  // one piece of the page at a time; a moment's row carries its category icon as SVG
    char tag[1024];    // a moment's category: the icon and the name
    char text[4][400]; // names and titles, escaped for the page
};
static PageScratch *page = nullptr;

// "12 h", "1 h 30 min", "5 min", "45 s"
static void lengthText(char *buf, size_t len, int seconds) {
    if (seconds >= 3600 && seconds % 3600 >= 60) snprintf(buf, len, "%d h %d min", seconds / 3600, seconds % 3600 / 60);
    else if (seconds >= 3600) snprintf(buf, len, "%d h", seconds / 3600);
    else if (seconds >= 60 && seconds % 60) snprintf(buf, len, "%d min %d s", seconds / 60, seconds % 60);
    else if (seconds >= 60) snprintf(buf, len, "%d min", seconds / 60);
    else snprintf(buf, len, "%d s", seconds);
}

// The length presets up to `longest`, as <option>s
static void sendLengthOptions(char *buf, size_t len, int longest, int selected) {
    bool any = false;
    for (int seconds : LENGTHS) {
        if (seconds > longest) break;
        char text[24];
        lengthText(text, sizeof(text), seconds);
        snprintf(buf, len, "<option value=%d%s>%s</option>", seconds, seconds == selected ? " selected" : "", text);
        server.sendContent(buf);
        any = true;
    }
    if (!any) {
        snprintf(buf, len, "<option value=%d>%d s</option>", max(1, longest), max(1, longest));
        server.sendContent(buf);
    }
}

static void sendRecord(char *buf, size_t len) {
    // One button that records and stops, showing the time as it goes
    int longest = (int)audioLongestRecording();
    char longestText[24];
    lengthText(longestText, sizeof(longestText), longest);
    // What went wrong with the last recording, if anything: the screen says it too
    const char *notice = "";
    uint32_t since;
    switch (audioNotice(since)) {
    case AUDIO_NOTICE_CARD_FAILED:
        notice = "<p class=note><b>The last recording ended early.</b> The SD card stopped taking data; what was written before is kept.</p>";
        break;
    case AUDIO_NOTICE_NOT_SAVED:
        notice = "<p class=note><b>The last recording could not be saved.</b></p>";
        break;
    case AUDIO_NOTICE_NO_CARD:
        notice = "<p class=note><b>The SD card is no longer there.</b> Put it back: the next recording goes onto it.</p>";
        break;
    default:
        break;
    }
    snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Record</h2>%s"
                       "<p class=note>Up to %s at a time%s. Wi-Fi stays on while recording, which may add a little noise.</p></div>"
                       "<div class=\"cell c9\"><button id=recbtn class=big onclick=toggleRecord()>"
                       "<span class=dot></span><span id=reclabel>Record</span><span id=rectime class=mono></span></button>"
                       "<div class=row><label>Stop after <select id=reclen><option value=0>when I say</option>",
             notice, longestText, audioUsingSdCard() ? " (the card's room)" : " (no SD card: held in memory)");
    server.sendContent(buf);
    sendLengthOptions(buf, len, longest, 0);
    int setting = audioMicGainSetting();
    server.sendContent("</select></label><label>Mic gain <select id=gain onchange=setGain()>");
    for (int db : GAIN_STEPS) {
        if (db == GAIN_AUTO) snprintf(buf, len, "<option value=%d%s>Auto</option>", db, setting == db ? " selected" : "");
        else snprintf(buf, len, "<option value=%d%s>%d dB</option>", db, setting == db ? " selected" : "", db);
        server.sendContent(buf);
    }
    server.sendContent("</select></label></div></div></section>");
}

// The day a moment belongs to, as in its folder on the card: "2026-10-28",
// or "undated" without a clock
static void momentDay(const Moment &moment, char *buf, size_t len) {
    if (moment.folder[0]) strlcpy(buf, moment.folder, len);
    else if (moment.recordedAt) {
        tm local;
        localtime_r(&moment.recordedAt, &local);
        strftime(buf, len, "%Y-%m-%d", &local);
    } else strlcpy(buf, "undated", len);
}

static void sendMoments(char *buf, size_t len) {
    int count = momentCount();
    uint64_t bytes = 0;
    for (int i = 0; i < count; i++) {
        Moment moment;
        if (momentGet(i, moment)) bytes += storageHeaderBytes(moment) + moment.length * sizeof(int16_t);
    }
    if (count) snprintf(buf, len, "<audio id=player></audio><section class=band><div class=\"cell c3\"><h2>Moments (%d)</h2>", count);
    else snprintf(buf, len, "<audio id=player></audio><section class=band><div class=\"cell c3\"><h2>Moments</h2>");
    server.sendContent(buf);
    if (!clockValid()) server.sendContent("<p class=note><b>The device clock isn't set.</b> New moments get no date, so the calendar "
                                          "can't place them. Set it under Settings, Time.</p>");
    // The title cell's note, the calendar with the backup in the last cell,
    // the list in between (on a phone the calendar comes first)
    char size[16];
    if (bytes >= 1000000000ull) snprintf(size, sizeof(size), "%.1f GB", bytes / 1e9);
    else snprintf(size, sizeof(size), "%lu MB", (unsigned long)((bytes + 500000) / 1000000));
    bool fits = bytes + (uint64_t)count * 300 < 0xFFFF0000ull; // the ZIP's own headers; ZIP64 isn't done
    if (count && fits) snprintf(buf, len, "<p class=note>Pick a day in the calendar to see and download that day. Download all saves every moment "
                                          "as WAV files in one ZIP, about %s, in day folders: the way to back Zvukopis up.</p></div>", size);
    else if (count) snprintf(buf, len, "<p class=note>About %s of moments: more than one ZIP can hold, so download a day at a time from the calendar.</p></div>", size);
    else snprintf(buf, len, "<p class=note>Press Record to capture one.</p></div>");
    server.sendContent(buf);
    if (count) {
        server.sendContent("<div class=\"cell c4 last\"><div id=cal class=cal></div><div id=dayrow class=row style=\"display:none\"></div>");
        if (fits) server.sendContent("<div class=row><a href=\"/backup\" download>Download all</a></div>");
        server.sendContent("</div>");
    }
    server.sendContent("<div class=\"cell c5\"><table id=moments>");
    for (int i = 0; i < count; i++) {
        Moment moment;
        if (!momentGet(i, moment)) break;
        // The folder and the file name are whatever the card holds: escaped like
        // everything else that comes from outside
        char when[32] = "", name[64], title[32], day[12];
        char *tag = page->tag, *dayText = page->text[0], *nameText = page->text[1];
        tag[0] = 0;
        momentDay(moment, day, sizeof(day));
        htmlEscape(day, dayText, sizeof(page->text[0]));
        if (moment.recordedAt) {
            tm local;
            localtime_r(&moment.recordedAt, &local);
            strftime(when, sizeof(when), "%e %b %Y %H:%M:%S", &local);
        }
        momentName(moment, title, sizeof(title));
        downloadName(moment, name, sizeof(name));
        htmlEscape(name, nameText, sizeof(page->text[1]));
        uint32_t rate = moment.sampleRate ? moment.sampleRate : SAMPLE_RATE;
        int seconds = (int)((moment.length + rate / 2) / rate);
        if (moment.tag != TAG_NONE && moment.tag <= configCategoryCount()) {
            Category c = configCategory(moment.tag);
            char escaped[CATEGORY_NAME_LEN * 6];
            htmlEscape(c.name, escaped, sizeof(escaped));
            snprintf(tag, sizeof(page->tag), " <span class=tag>%s %s</span>", iconSvg(c.icon, 14).c_str(), escaped);
        }
        // In two pieces, each of which fits the buffer whatever the names are
        snprintf(buf, len,
                 "<tr data-day=\"%s\"><td class=c><button class=ic id=pb-%d title=Play onclick=togglePlay(%d)>"
                 "<svg viewBox=\"0 0 16 16\"><path d=\"M3 1.5v13l11-6.5z\"/></svg></button></td>"
                 "<td><b>%s</b>%s<br><small>%s</small></td>",
                 dayText, moment.number, moment.number, title, tag, when);
        server.sendContent(buf);
        // The delete buttons are marked: the page switches them off while a recording runs
        snprintf(buf, len,
                 "<td class=\"r mono\" id=dur-%d data-len=\"%d:%02d\">%d:%02d</td>"
                 "<td class=c><a class=ic href=\"/moment?n=%d\" download=\"%s\" title=Download>"
                 "<svg viewBox=\"0 0 16 16\"><path d=\"M7 1h2v7.2l2.6-2.6 1.4 1.4L8 12 3 7l1.4-1.4L7 8.2zM2 12h12v2H2z\"/></svg></a></td>"
                 "<td class=c><button class=\"ic del\" title=Delete onclick=del(%d)>"
                 "<svg viewBox=\"0 0 16 16\"><path d=\"M6 1h4l.5 1H14v2H2V2h3.5zM3 5h10l-.8 10H3.8z\"/></svg></button></td></tr>",
                 moment.number, seconds / 60, seconds % 60, seconds / 60, seconds % 60, moment.number, nameText, moment.number);
        server.sendContent(buf);
    }
    if (count == 0) server.sendContent("<tr><td>No moments yet.</td></tr>");
    server.sendContent("</table></div></section>");
}

static const char TRASH_SVG[] = "<svg viewBox=\"0 0 16 16\"><path d=\"M6 1h4l.5 1H14v2H2V2h3.5zM3 5h10l-.8 10H3.8z\"/></svg>";

static void sendSchedule(char *buf, size_t len) {
    int n = scheduleCount();
    int longest = (int)audioLongestRecording();
    char longestText[24];
    lengthText(longestText, sizeof(longestText), longest);
    if (n) snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Scheduled recordings (%d)</h2>", n);
    else snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Scheduled recordings</h2>");
    server.sendContent(buf);
    if (!clockValid()) server.sendContent("<p class=note><b>The device clock isn't set</b>, so these can't run on time. Set it under Time first.</p>");
    snprintf(buf, len, "<p class=note>Zvukopis wakes up and records at the time, even from sleep. 24-hour time, in its own time zone; up to %s per recording.</p></div>"
                       "<div class=\"cell c5\"><table>", longestText);
    server.sendContent(buf);
    Schedule s;
    for (int i = 0; scheduleGet(i, s); i++) {
        time_t start = (time_t)s.start;
        tm local;
        localtime_r(&start, &local);
        char when[40], length[16];
        strftime(when, sizeof(when), "%a %e %b, %H:%M", &local);
        if (s.seconds % 60 == 0) snprintf(length, sizeof(length), "%lu min", (unsigned long)(s.seconds / 60));
        else snprintf(length, sizeof(length), "%lu:%02lu", (unsigned long)(s.seconds / 60), (unsigned long)(s.seconds % 60));
        char title[40], rest[112] = "";
        strlcpy(title, when, sizeof(title));
        if (s.repeat == REPEAT_DAILY) {
            strlcpy(title, "Every day", sizeof(title));
            strftime(rest, sizeof(rest), ", at %H:%M, next %a %e %b", &local);
        } else if (scheduleAtIntervals(s)) {
            // "Every 15 min" and under it "1 min, next 12:15, 96 left, until Sat 19 Dec, 12:00"
            if (s.everyMinutes == 60) strlcpy(title, "Every hour", sizeof(title));
            else if (s.everyMinutes > 60 && s.everyMinutes % 60 == 0) snprintf(title, sizeof(title), "Every %d hours", s.everyMinutes / 60);
            else snprintf(title, sizeof(title), "Every %d min", s.everyMinutes);
            time_t last = (time_t)scheduleLastStart(s);
            tm lastLocal;
            localtime_r(&last, &lastLocal);
            char next[8], until[40];
            strftime(next, sizeof(next), "%H:%M", &local);
            strftime(until, sizeof(until), "%a %e %b, %H:%M", &lastLocal);
            snprintf(rest, sizeof(rest), ", next %s, %d left, until %s%s", next, s.left, until, s.repeat == REPEAT_TIMELAPSE ? ", then merged" : "");
        }
        snprintf(buf, len, "<tr><td><b>%s</b><br><small>%s%s</small></td>"
                           "<td class=c><button class=ic title=Remove onclick=unschedule(%lld)>%s</button></td></tr>",
                 title, length, rest, (long long)s.start, TRASH_SVG);
        server.sendContent(buf);
    }
    if (n == 0) server.sendContent("<tr><td>None yet.</td></tr>");
    // The form starts at the next whole minute, in zvukopis's local time
    char today[12] = "", nextMinute[8] = "";
    if (clockValid()) {
        time_t t = time(nullptr) + 60;
        tm local;
        localtime_r(&t, &local);
        strftime(today, sizeof(today), "%Y-%m-%d", &local);
        strftime(nextMinute, sizeof(nextMinute), "%H:%M", &local);
    }
    snprintf(buf, len, "</table>" "</div><div class=\"cell c4\">" "<div class=row><input type=date id=date value=\"%s\" oninput=planText()>"
                       "<input id=time size=5 placeholder=HH:MM value=\"%s\" inputmode=numeric oninput=planText()><label>for <select id=len onchange=planText()>",
             today, nextMinute);
    server.sendContent(buf);
    sendLengthOptions(buf, len, longest, 60);
    // Once, every day, or at intervals: a short recording again and again, for
    // as long as the second list says (the choices of the editor on the device)
    server.sendContent("</select></label><label><select id=rep onchange=repChanged()><option value=0>once<option value=day>every day"
                       "<option value=5>every 5 min<option value=10>every 10 min<option value=15>every 15 min<option value=30>every 30 min<option value=60>every hour<option value=120>every 2 hours</select></label>"
                       "<label id=spanl hidden>for <select id=span onchange=planText()><option value=60>1 h<option value=180>3 h<option value=360>6 h<option value=720>12 h"
                       "<option value=1440 selected>24 h<option value=2880>2 days<option value=4320>3 days<option value=10080>7 days</select></label>"
                       "<label id=mergel hidden><input type=checkbox id=merge onchange=planText()> merge after the last recording</label>"
                       "<button onclick=addSchedule()>Add</button></div>"
                       "<p id=plan style=\"margin:0;padding:14px 20px 12px\"></p>"
                       "<p class=note>At intervals, Zvukopis makes a short recording again and again, for example one minute every 15 minutes for 24 hours. "
                       "The date and the time are those of the first one.</p>"
                       "</div></section>");
}

// One category's row: the name and the icon radios. Slot 0 is the template
// the page clones for an added category.
static void sendCategoryRow(char *buf, size_t len, int slot, const Category &c) {
    char escaped[CATEGORY_NAME_LEN * 6];
    htmlEscape(c.name, escaped, sizeof(escaped));
    snprintf(buf, len, "<div class=\"row cat\" data-slot=%d><input id=name%d maxlength=%d value=\"%s\" placeholder=\"Name\"><span class=pick>",
             slot, slot, CATEGORY_NAME_LEN - 1, escaped);
    server.sendContent(buf);
    for (int icon = 0; icon < ICON_COUNT; icon++) {
        snprintf(buf, len, "<label title=%s><input type=radio name=icon%d value=%d%s>", ICON_NAMES[icon], slot, icon,
                 icon == c.icon ? " checked" : "");
        server.sendContent(buf);
        server.sendContent(iconSvg(icon, 18) + "</label>");
    }
    server.sendContent("</span></div>");
}

static void sendCategories(char *buf, size_t len) {
    int count = configCategoryCount();
    snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Tags (%d)</h2>"
                       "<p class=note id=catnote>What a moment can be tagged as, with a long press on Zvukopis. "
                       "Renaming one renames it on the moments already tagged; up to %d.</p></div>"
                       "<div class=\"cell c5\"><div id=cats>", count, CATEGORY_MAX);
    server.sendContent(buf);
    for (int slot = 1; slot <= count; slot++) sendCategoryRow(buf, len, slot, configCategory(slot));
    server.sendContent("</div></div><div class=\"cell c4\">"
                       "<div class=row><button class=black onclick=saveCategories()>Save</button></div>"
                       "<div class=row><button id=addcat onclick=addCategory()>Add a tag</button>"
                       "<button id=removecat onclick=removeCategory()>Remove the last</button></div>"
                       "</div></section><template id=catrow>");
    Category blank = {"", ICON_STAR};
    sendCategoryRow(buf, len, 0, blank);
    snprintf(buf, len, "</template><script>const CATEGORY_MAX=%d</script>", CATEGORY_MAX);
    server.sendContent(buf);
}

static void sendVarispeed(char *buf, size_t len) {
    server.sendContent("<section class=band><div class=\"cell c3\"><h2>Varispeed</h2>"
                       "<p class=note>Holding the switch up or down while a moment plays changes the speed like a tape reel, "
                       "through standstill into reverse. With a top speed of 1x the sound never runs faster than normal: "
                       "the switch only slows it down and turns it backwards. "
                       "The ramp is how quickly the speed changes. Letting go brings the speed back, "
                       "or keeps it, with a tap bringing it back.</p></div>"
                       "<div class=\"cell c9\"><div class=row><label>Top speed <select id=vmax onchange=\"saveVarispeed('max')\">");
    for (int top : VARISPEED_MAX_CHOICES) {
        snprintf(buf, len, "<option value=%d%s>%dx</option>", top, top == audioVarispeedMax() ? " selected" : "", top);
        server.sendContent(buf);
    }
    server.sendContent("</select></label><label>Ramp <select id=vramp onchange=\"saveVarispeed('ramp')\">");
    for (int ramp = 0; ramp < RAMP_COUNT; ramp++) {
        const char *name = varispeedRampName(ramp);
        snprintf(buf, len, "<option value=%d%s>%c%s</option>", ramp, ramp == audioVarispeedRamp() ? " selected" : "", toupper((uint8_t)name[0]), name + 1);
        server.sendContent(buf);
    }
    snprintf(buf, len, "</select></label><label>Let go <select id=vhold onchange=\"saveVarispeed('hold')\">"
                       "<option value=0%s>back to normal</option><option value=1%s>speed stays</option></select></label></div>"
                       "</div></section>",
             audioVarispeedHold() ? "" : " selected", audioVarispeedHold() ? " selected" : "");
    server.sendContent(buf);
}

static void sendTimeZone(char *buf, size_t len) {
    const char *current = clockTimeZone();
    bool known = false;
    server.sendContent("<section class=band><div class=\"cell c3\"><h2>Time</h2>"
                       "<p class=note>The clock is in the header. Syncing it over the internet is in Zvukopis's own Settings; "
                       "daylight saving follows the zone by itself.</p></div>"
                       "<div class=\"cell c9\"><div class=row><label>Time zone <select id=tz onchange=zoneChanged()>");
    for (const Zone &z : ZONES) {
        bool chosen = strcmp(z.posix, current) == 0 && !known;
        known |= chosen;
        snprintf(buf, len, "<option value=\"%s\" data-iana=\"%s\"%s>%s</option>", z.posix, z.iana,
                 chosen ? " selected" : "", z.label);
        server.sendContent(buf);
    }
    char escaped[160];
    htmlEscape(current, escaped, sizeof(escaped));
    snprintf(buf, len, "<option value=custom%s>Custom POSIX rule</option></select></label>"
                       "<input id=customtz size=24 value=\"%s\" placeholder=\"POSIX rule\" style=\"%s\"></div>"
                       "<div class=row><button onclick=useBrowserZone()>Use this browser's zone</button>"
                       "<button id=savetz onclick=saveZone() disabled>Save the zone</button>"
                       "<button onclick=setClock()>Set the clock from this browser</button></div>"
                       "</div></section>",
             known ? "" : " selected", escaped, known ? "display:none" : "");
    server.sendContent(buf);
}

static void sendLibrary(char *buf, size_t len) {
    int n = libraryCount();
    if (n) snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Library (%d)</h2>", n);
    else snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Library</h2>");
    server.sendContent(buf);
    if (!audioUsingSdCard()) {
        server.sendContent("<p class=note>Documents live on the SD card; there is none in Zvukopis right now.</p></div><div class=\"cell c9\"></div></section>");
        return;
    }
    server.sendContent("<p class=note>Markdown or plain text, up to 512 KB each. Headings, paragraphs, <i>italics</i>, "
                       "<b>bold</b>, quotations and lists are shown; they go in the <code>doc</code> folder on the card, "
                       "and Zvukopis remembers the page you left each one at.</p></div><div class=\"cell c5\"><table>");
    Document doc;
    for (int i = 0; libraryGet(i, doc); i++) {
        char *title = page->text[0], *name = page->text[1], *jsName = page->text[2], *jsTitle = page->text[3];
        const size_t textLen = sizeof(page->text[0]);
        htmlEscape(doc.title, title, textLen);
        htmlEscape(doc.fileName, name, textLen);
        // Into a JS string inside an HTML attribute: JSON-escape, then HTML-escape the lot
        htmlEscape(jsonString(doc.fileName).c_str(), jsName, textLen);
        htmlEscape(jsonString(doc.title).c_str(), jsTitle, textLen);
        if (libraryIsGuide(doc.fileName)) {
            // The firmware's own guide: it would be back at the next start, so no bin
            snprintf(buf, len, "<tr><td><b>%s</b><br><small>%s, %lu KB, comes with the firmware</small></td><td></td></tr>",
                     title, name, (unsigned long)((doc.bytes + 1023) / 1024));
        } else {
            snprintf(buf, len, "<tr><td><b>%s</b><br><small>%s, %lu KB</small></td>"
                               "<td class=c><button class=ic title=Delete onclick=\"deldoc(%s,%s)\">%s</button></td></tr>",
                     title, name, (unsigned long)((doc.bytes + 1023) / 1024), jsName, jsTitle, TRASH_SVG);
        }
        server.sendContent(buf);
    }
    if (n == 0) server.sendContent("<tr><td>Nothing to read yet.</td></tr>");
    server.sendContent("</table></div><div class=\"cell c4\"><div class=row><input type=file id=docfile accept=\".md,.txt,text/markdown,text/plain\">"
                       "<button id=upbtn onclick=upload()>Upload</button></div></div></section>");
}

static void sendWifi(char *buf, size_t len) {
    bool firstTime = info.hotspot && wifiNetworkCount() == 0;
    int n = wifiNetworkCount();
    if (firstTime) snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Connect Zvukopis to your Wi-Fi</h2>");
    else if (n) snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Wi-Fi networks (%d)</h2>", n);
    else snprintf(buf, len, "<section class=band><div class=\"cell c3\"><h2>Wi-Fi networks</h2>");
    server.sendContent(buf);
    snprintf(buf, len, "<p class=note>Zvukopis joins the strongest saved network (up to %d) when you open the web interface "
                       "or sync the clock. With none in reach it opens its own hotspot, <b>%s</b>; the password is on its screen.</p></div>"
                       "<div class=\"cell c5\"><table>", MAX_NETWORKS, wifiHotspotName());
    server.sendContent(buf);
    WifiNetwork net;
    for (int i = 0; wifiNetworkGet(i, net); i++) {
        // The name is anyone's to choose. For the script it is escaped like the
        // library's names: as a JS string, and then that whole string for HTML
        // (32 quotation marks come to 236 characters this way)
        char *escaped = page->text[0], *js = page->text[1];
        htmlEscape(net.ssid, escaped, sizeof(page->text[0]));
        htmlEscape(jsonString(net.ssid).c_str(), js, sizeof(page->text[1]));
        snprintf(buf, len, "<tr><td>%s</td><td class=c><button class=ic title=Forget onclick=\"forget(%d,%s)\">%s</button></td></tr>",
                 escaped, i, js, TRASH_SVG);
        server.sendContent(buf);
    }
    if (n == 0) server.sendContent("<tr><td>None saved yet.</td></tr>");
    // No scan on load: it blocks the server for seconds. The button runs one.
    server.sendContent("</table></div><div class=\"cell c4\"><div class=row><select id=ssid onchange=ssidChanged()><option value=\"\">Choose a network, or name it</option></select>"
                       "<button class=ic title=\"Look for networks again\" onclick=scan()>"
                       "<svg viewBox=\"0 0 16 16\"><path d=\"M8 2a6 6 0 0 1 5.2 3H11v2h5V2h-2v1.7A8 8 0 0 0 8 0zM8 14a6 6 0 0 1-5.2-3H5V9H0v5h2v-1.7A8 8 0 0 0 8 16z\"/></svg></button>"
                       "<input id=otherssid placeholder=\"Network name\" style=display:none></div>"
                       "<div class=row><input id=pass type=password placeholder=Password autocomplete=off>"
                       "<button onclick=saveWifi()>Save network</button></div></div></section>");
}

static void handleIndex() {
    if (!allowed()) return;
    page = (PageScratch *)ps_malloc(sizeof(PageScratch));
    if (!page) {
        server.send(500, "text/plain", "Out of memory");
        return;
    }
    char *buf = page->piece;
    const size_t len = sizeof(page->piece);
    // Taken before the list is read: the page's polling compares them with
    // /status, and loads the page again when Zvukopis has moved on
    uint32_t list = momentListVersion(), since;
    int notice = audioNotice(since);
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/html; charset=utf-8", "");
    server.sendContent_P(PAGE_HEAD);

    time_t now = time(nullptr);
    char clock[32] = "not set";
    if (clockValid()) {
        tm local;
        localtime_r(&now, &local);
        strftime(clock, sizeof(clock), "%e %b %Y, %H:%M", &local);
    }
    int battery = batteryPercent();
    char batteryText[24] = "on USB";
    if (battery >= 0) snprintf(batteryText, sizeof(batteryText), "%d%%", battery);
    bool firstTime = info.hotspot && wifiNetworkCount() == 0;
    snprintf(buf, len, "<header class=head><h1>zvukopis</h1></header><div class=stats>"
                       "<div class=stat><small>Device clock</small><b>%s</b></div>"
                       "<div class=stat><small>Battery</small><b>%s</b></div>"
                       "<div class=stat><small>Firmware</small><b>" FIRMWARE_VERSION "</b></div></div>"
                       "<div class=tabs><button id=tab-live onclick=\"showTab('live')\">Recording</button>"
                       "<button id=tab-settings onclick=\"showTab('settings')\">Settings</button></div>"
                       "<script>const firstTab='%s',LIST=%lu,NOTICE=%d,MOST=%d</script><div id=live class=tab>",
             clock, batteryText, firstTime ? "settings" : "live", (unsigned long)list, notice, MAX_MOMENTS);
    server.sendContent(buf);
    // Live: recording and the moments
    sendRecord(buf, len);
    sendMoments(buf, len);
    server.sendContent("</div><div id=settings class=tab>");
    // Settings, most used first; Wi-Fi first only for someone setting the device up
    if (firstTime) sendWifi(buf, len);
    sendSchedule(buf, len);
    sendCategories(buf, len);
    sendVarispeed(buf, len);
    sendTimeZone(buf, len);
    sendLibrary(buf, len);
    if (!firstTime) sendWifi(buf, len);
    server.sendContent("</div>");
    server.sendContent_P(PAGE_TAIL);
    server.sendContent("");
    free(page);
    page = nullptr;
}

static void handleScheduleAdd() {
    if (!allowed()) return;
    Schedule s = {};
    tm local = {};
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    // Every number is checked before the calendar sees it: mktime() takes an
    // absurd day apart one month at a time, in tens of millions of steps, and
    // past 2038 it wraps without a word (the years are the ones the clock takes)
    if (sscanf(server.arg("date").c_str(), "%d-%d-%d", &year, &month, &day) != 3 ||
        sscanf(server.arg("time").c_str(), "%d:%d:%d", &hour, &minute, &second) < 2 ||
        year < 2023 || year > 2037 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        server.send(400, "text/plain", "Choose a date, and a time as HH:MM or HH:MM:SS");
        return;
    }
    local.tm_year = year - 1900;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1; // the zone's rule decides
    s.start = mktime(&local);
    s.seconds = server.arg("seconds").toInt();
    s.repeat = server.arg("daily") == "1" ? REPEAT_DAILY : REPEAT_ONCE;
    if (s.seconds < 1 || s.seconds > 24 * 3600 || s.start < 1700000000) {
        server.send(400, "text/plain", "Choose a time and a length between 1 s and 24 h");
        return;
    }
    int every = server.arg("every").toInt(), span = server.arg("span").toInt(); // minutes, both
    if (every > 0) {
        if (every > 240 || span < 1 || span > 31 * 24 * 60) {
            server.send(400, "text/plain", "Choose an interval of up to 4 hours, for up to 31 days");
            return;
        }
        if (s.seconds >= (uint32_t)every * 60) {
            server.send(400, "text/plain", "The length has to be shorter than the interval");
            return;
        }
        int times = max(1, span / every);
        if (times > MAX_MOMENTS) {
            char text[64];
            snprintf(text, sizeof(text), "That would be more than %d recordings", MAX_MOMENTS);
            server.send(400, "text/plain", text);
            return;
        }
        s.repeat = server.arg("merge") == "1" ? REPEAT_TIMELAPSE : REPEAT_INTERVAL;
        s.everyMinutes = every;
        s.left = times;
    }
    if (s.repeat != REPEAT_DAILY && s.start + s.seconds <= time(nullptr)) {
        server.send(400, "text/plain", "That time has already passed (by the device clock)");
        return;
    }
    if (!scheduleAdd(s)) {
        server.send(400, "text/plain", "The schedule is full");
        return;
    }
    server.send(200, "text/plain", "ok");
}

static void handleScheduleRemove() {
    if (!allowed()) return;
    int64_t start = atoll(server.arg("start").c_str());
    Schedule s;
    for (int i = 0; scheduleGet(i, s); i++) {
        if (s.start == start) {
            scheduleRemove(i);
            break;
        }
    }
    server.send(200, "text/plain", "ok");
}

static void handleCategories() {
    if (!allowed()) return;
    int count = server.arg("count").toInt();
    if (count < 1 || count > CATEGORY_MAX) {
        server.send(400, "text/plain", "Between 1 and " + String(CATEGORY_MAX) + " tags");
        return;
    }
    Category list[CATEGORY_MAX];
    int before = configCategoryCount();
    if (count < before && audioState() == AUDIO_RECORDING) {
        // Untagging the removed category's moments rewrites files, which waits on the audio task
        server.send(400, "text/plain", "Stop the recording first, then remove tags");
        return;
    }
    for (int slot = 1; slot <= count; slot++) {
        Category c = {};
        String name = server.arg("name" + String(slot));
        name.trim();
        // The screen's fonts have only ASCII
        int n = 0;
        for (unsigned i = 0; i < name.length() && n < CATEGORY_NAME_LEN - 1; i++) {
            if (name[i] >= 0x20 && name[i] < 0x7F) c.name[n++] = name[i];
        }
        if (n == 0) {
            if (slot > before) {
                server.send(400, "text/plain", "Give the new tag a name in plain letters: the screen's fonts have only ASCII");
                return;
            }
            c = configCategory(slot); // left empty: keep the name
        }
        c.icon = server.arg("icon" + String(slot)).toInt();
        list[slot - 1] = c;
    }
    configSetCategories(list, count);
    if (count < before) audioClearTagsAbove(count); // as the page promises: those moments lose the tag
    server.send(200, "text/plain", "ok");
}

static void handleRecordStart() {
    if (!allowed()) return;
    AudioState a = audioState();
    if (a == AUDIO_RECORDING || a == AUDIO_SAVING) {
        server.send(409, "text/plain", "Already recording");
        return;
    }
    // Said as what they are, not as a full card: without the first the request
    // would be taken and never carried out
    if (!audioReady()) {
        server.send(409, "text/plain", "The microphone did not start. Restart Zvukopis and try again.");
        return;
    }
    if (audioListFull()) {
        server.send(409, "text/plain", "The list is full: " + String(MAX_MOMENTS) + " moments. Delete some, or move them off the card.");
        return;
    }
    // No room in memory, and no card as far as is known: a card put in since
    // would take the recording, and only the audio task can ask the slot.
    // It is asked now, and the room judged after its answer.
    if (uiCanRecord() && !audioUsingSdCard() && audioLongestRecording() < 1 && a == AUDIO_IDLE) {
        audioRecheckCard();
        for (int i = 0; i < 100 && !audioAsleep(); i++) delay(20);
    }
    if (!uiCanRecord() || audioLongestRecording() < 1) {
        server.send(409, "text/plain", "No room to record (memory or card full)");
        return;
    }
    if (a == AUDIO_PLAYING) audioStopPlayback();
    uint32_t seconds = server.arg("seconds").toInt();
    audioStartRecording(seconds > 0 ? seconds : 24 * 3600); // otherwise until stopped or memory runs out
    server.send(200, "text/plain", "ok");
}

// One field at a time, so a page that was loaded a while ago can't put the
// other one back
static void handleVarispeed() {
    if (!allowed()) return;
    int top = -1, ramp = -1, hold = -1;
    if (server.hasArg("max")) {
        top = server.arg("max").toInt();
        bool known = false;
        for (int choice : VARISPEED_MAX_CHOICES) known |= choice == top;
        if (!known) {
            server.send(400, "text/plain", "Bad top speed");
            return;
        }
    }
    if (server.hasArg("ramp")) {
        const String &arg = server.arg("ramp");
        ramp = arg.toInt();
        if (arg.length() != 1 || !isdigit((uint8_t)arg[0]) || ramp >= RAMP_COUNT) {
            server.send(400, "text/plain", "Bad ramp");
            return;
        }
    }
    if (server.hasArg("hold")) {
        const String &arg = server.arg("hold");
        if (arg != "0" && arg != "1") {
            server.send(400, "text/plain", "Bad hold");
            return;
        }
        hold = arg.toInt();
    }
    if (top < 0 && ramp < 0 && hold < 0) {
        server.send(400, "text/plain", "Nothing to set");
        return;
    }
    audioSetVarispeed(top, ramp, hold);
    server.send(200, "text/plain", "ok");
}

static void handleGain() {
    if (!allowed()) return;
    int db = server.arg("db").toInt();
    bool known = false;
    for (int step : GAIN_STEPS) known |= step == db;
    if (!known) {
        server.send(400, "text/plain", "Bad gain");
        return;
    }
    audioSetMicGain(db);
    server.send(200, "text/plain", "ok");
}

static void handleRecordStop() {
    if (!allowed()) return;
    if (audioState() == AUDIO_RECORDING) audioStopRecording();
    server.send(200, "text/plain", "ok");
}

// Polled every second by the page; not counted as use, so an open tab doesn't keep Wi-Fi on forever.
// "list" and "notice" let the page see that it shows an older state of things than Zvukopis has.
static void handleStatus() {
    if (!allowed(false)) return;
    const char *state = "idle";
    switch (audioState()) {
    case AUDIO_RECORDING: state = "recording"; break;
    case AUDIO_SAVING: state = "saving"; break;
    case AUDIO_PLAYING: state = "playing"; break;
    default: break;
    }
    uint32_t since;
    int notice = audioNotice(since);
    char json[192];
    snprintf(json, sizeof(json), "{\"state\":\"%s\",\"seconds\":%.1f,\"limit\":%.0f,\"moments\":%d,\"gain\":%d,\"gainSetting\":%d,\"list\":%lu,\"notice\":%d}",
             state, audioRecordingSeconds(), audioRecordingLimitSeconds(), momentCount(), audioMicGain(), audioMicGainSetting(),
             (unsigned long)momentListVersion(), notice);
    server.send(200, "application/json", json);
}

// Documents arrive in pieces; the file is written as they come. It is
// written beside the documents, under a name the library does not list, and
// takes the document's name only when it is whole.
static File uploadFile;
static String uploadError;

static String uploadPath; // the document it becomes
static size_t uploadBytes = 0;
static bool uploadSeen = false;    // a file came with the request
static bool uploadAllowed = false; // ... and the request had the key

static String uploadPartPath() { return String(libraryDir()) + "/upload.part"; }

// A failed upload leaves nothing behind, and a document that had the same
// name before stays as it was
static void dropUpload(const char *why) {
    uploadError = why;
    if (uploadFile) uploadFile.close();
    if (uploadPath.length()) SD_MMC.remove(uploadPartPath());
    uploadPath = "";
}

// The finished file takes the document's name. FAT can't rename onto a file
// that exists, so a document of that name is set aside first, and put back
// if the new one can't take its place.
static bool keepUpload() {
    String part = uploadPartPath(), old = String(libraryDir()) + "/upload.old";
    bool replaces = SD_MMC.exists(uploadPath);
    if (replaces) {
        if (SD_MMC.exists(old)) SD_MMC.remove(old); // from an upload that lost power right here
        if (!SD_MMC.rename(uploadPath, old)) return false;
    }
    if (!SD_MMC.rename(part, uploadPath)) {
        if (replaces) SD_MMC.rename(old, uploadPath);
        return false;
    }
    if (replaces) SD_MMC.remove(old);
    return true;
}

static void handleLibraryUploadPiece() {
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        uploadError = "";
        uploadPath = "";
        uploadBytes = 0;
        uploadSeen = true;
        // The pieces come before the request's own handler runs, so the key is
        // looked at here as well: without it nothing is written
        uploadAllowed = hasKey() && fromOwnPage();
    }
    if (up.status == UPLOAD_FILE_ABORTED) uploadSeen = false; // no handler runs after this to take note of it
    if (!uploadAllowed) return; // handleLibraryUpload answers
    if (up.status == UPLOAD_FILE_START) {
        if (!audioUsingSdCard()) {
            uploadError = "No SD card in Zvukopis";
            return;
        }
        // A plain file name: letters, digits, dots, dashes, spaces; .md or .txt
        String name = up.filename;
        int slash = max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0) name = name.substring(slash + 1);
        String clean;
        for (unsigned i = 0; i < name.length() && clean.length() < 40; i++) {
            char c = name[i];
            if (isalnum((uint8_t)c) || c == '.' || c == '-' || c == '_' || c == ' ') clean += c;
        }
        clean.trim();
        if (!clean.endsWith(".md") && !clean.endsWith(".txt") && !clean.endsWith(".MD") && !clean.endsWith(".TXT")) clean += ".md";
        if (clean.length() < 4 || clean[0] == '.') {
            uploadError = "Give the file a plain name ending in .md or .txt";
            return;
        }
        if (libraryIsGuide(clean.c_str())) {
            uploadError = "That is the name of the user guide, which comes with the firmware. Give the file another name";
            return;
        }
        if (!SD_MMC.exists(libraryDir())) SD_MMC.mkdir(libraryDir());
        uploadPath = String(libraryDir()) + "/" + clean;
        uploadFile = SD_MMC.open(uploadPartPath(), FILE_WRITE);
        if (!uploadFile) dropUpload("Can't create the file on the SD card");
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!uploadFile) return; // already failed
        // Counted here: the file's own size() reads the directory entry, which
        // FatFs only updates on close
        if (uploadBytes + up.currentSize > MAX_DOCUMENT_BYTES) dropUpload("Documents can be 512 KB at most");
        else if (uploadFile.write(up.buf, up.currentSize) != up.currentSize) dropUpload("Writing to the SD card failed");
        else uploadBytes += up.currentSize;
    } else if (up.status == UPLOAD_FILE_END) {
        if (uploadFile) {
            uploadFile.close();
            if (uploadBytes == 0) dropUpload("The file is empty");
            else if (!keepUpload()) dropUpload("Writing to the SD card failed");
        }
        uploadPath = "";
        libraryScan();
    } else if (up.status == UPLOAD_FILE_ABORTED) {
        if (uploadFile || uploadPath.length()) dropUpload("The upload was cut off");
        libraryScan();
    }
    lastRequestAt = millis();
}

static void handleLibraryUpload() {
    // Without a file in it the request never came by handleLibraryUploadPiece,
    // and what that left from an earlier upload says nothing about this one
    bool seen = uploadSeen;
    uploadSeen = false;
    if (!allowed()) return;
    if (!seen) server.send(400, "text/plain", "Choose a .md or .txt file first");
    else if (uploadError.length()) server.send(400, "text/plain", uploadError);
    else server.send(200, "text/plain", "ok");
}

static void handleLibraryDelete() {
    if (!allowed()) return;
    if (libraryIsGuide(server.arg("f").c_str())) {
        server.send(400, "text/plain", "The user guide comes with the firmware and stays");
        return;
    }
    if (!libraryDelete(server.arg("f").c_str())) {
        server.send(404, "text/plain", "No such document");
        return;
    }
    server.send(200, "text/plain", "ok");
}

static void handleTimeZone() {
    if (!allowed()) return;
    String tz = server.arg("tz");
    tz.trim();
    if (tz.length() == 0 || tz.length() > 60) {
        server.send(400, "text/plain", "That doesn't look like a time zone rule");
        return;
    }
    // The clock takes only what is a rule ("Europe/Prague" is a name, not a
    // rule); a text it can't use changed nothing
    if (!clockSetTimeZone(tz.c_str())) {
        server.send(400, "text/plain", "That doesn't look like a time zone rule");
        return;
    }
    server.send(200, "text/plain", "ok");
}

static void handleWifiScan() {
    if (!allowed()) return;
    // In hotspot mode this scans from its second (station) interface
    int found = WiFi.scanNetworks();
    String json = "[";
    for (int i = 0; i < found; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.length() == 0 || json.indexOf(jsonString(ssid)) >= 0) continue; // hidden, or seen on another channel
        if (json.length() > 1) json += ",";
        json += "{\"ssid\":" + jsonString(ssid) + ",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
    }
    WiFi.scanDelete();
    server.send(200, "application/json", json + "]");
}

static void handleWifiSave() {
    if (!allowed()) return;
    WifiNetwork n = {};
    String ssid = server.arg("ssid"), password = server.arg("password");
    if (ssid.length() == 0 || ssid.length() >= sizeof(n.ssid) || password.length() >= sizeof(n.password) ||
        (password.length() > 0 && password.length() < 8)) {
        server.send(400, "text/plain", "Enter the network's name, and its password (8 characters or more; empty for an open network)");
        return;
    }
    strlcpy(n.ssid, ssid.c_str(), sizeof(n.ssid));
    strlcpy(n.password, password.c_str(), sizeof(n.password));
    if (!wifiNetworkSave(n)) {
        server.send(400, "text/plain", "Already 4 networks saved; forget one first");
        return;
    }
    server.send(200, "text/plain", "ok");
}

static void handleWifiForget() {
    if (!allowed()) return;
    wifiNetworkForget(server.arg("i").toInt());
    server.send(200, "text/plain", "ok");
}

static void handleMoment();
static void handleTime();
static void handleDelete();
static void handleBackup();

static void addRoutes() {
    server.on("/", HTTP_GET, handleIndex);
    server.on("/moment", HTTP_GET, handleMoment);
    server.on("/backup", HTTP_GET, handleBackup);
    server.on("/time", HTTP_POST, handleTime);
    server.on("/delete", HTTP_POST, handleDelete);
    server.on("/schedule/add", HTTP_POST, handleScheduleAdd);
    server.on("/schedule/remove", HTTP_POST, handleScheduleRemove);
    server.on("/categories", HTTP_POST, handleCategories);
    server.on("/timezone", HTTP_POST, handleTimeZone);
    server.on("/record/start", HTTP_POST, handleRecordStart);
    server.on("/record/stop", HTTP_POST, handleRecordStop);
    server.on("/gain", HTTP_POST, handleGain);
    server.on("/varispeed", HTTP_POST, handleVarispeed);
    server.on("/library/upload", HTTP_POST, handleLibraryUpload, handleLibraryUploadPiece);
    server.on("/library/delete", HTTP_POST, handleLibraryDelete);
    server.on("/status", HTTP_GET, handleStatus);
    server.on("/wifi/scan", HTTP_GET, handleWifiScan);
    server.on("/wifi/save", HTTP_POST, handleWifiSave);
    server.on("/wifi/forget", HTTP_POST, handleWifiForget);
    // Everything else: the address with the key, which lets a browser in. On
    // the hotspot the sign-in checks of phones and laptops as well
    // (/generate_204, /hotspot-detect.html, /connecttest.txt and the like),
    // which are sent to that address. On a home network the key is on the
    // screen and nowhere else, and they get the plain 404.
    // The key is taken only under the device's own address or name, so the
    // cookie never belongs to another name that was made to lead here.
    server.onNotFound([] {
        String uri = server.uri();
        if (server.method() == HTTP_GET && info.key[0] && uri.length() == (unsigned)KEY_LEN + 1 && uri[0] == '/' &&
            sameText(uri.c_str() + 1, info.key, KEY_LEN) && toOwnName()) {
            sendKeyCookie();
        } else if (info.hotspot) redirectToPage();
        else server.send(404, "text/plain", "Not found");
    });
}

// A byte range from a request's Range header: 1 with from and to set, 0 for
// none (or one not understood: the whole file goes), -1 for one that can't be met.
// from and to are touched only when the answer is 1: a header that was
// half understood used to leave its numbers in them, and the sender then
// read from wherever it pointed.
static int parseRange(const String &range, size_t total, size_t &from, size_t &to) {
    if (!range.startsWith("bytes=")) return 0;
    const char *s = range.c_str() + 6;
    char *end;
    size_t first, last;
    if (*s == '-') { // the last n bytes
        size_t n = strtoul(s + 1, &end, 10);
        if (*end || n == 0) return 0;
        first = n < total ? total - n : 0;
        last = total - 1;
    } else {
        first = strtoul(s, &end, 10);
        if (*end != '-') return 0;
        if (end[1] == 0) last = total - 1;
        else {
            last = strtoul(end + 1, &end, 10);
            if (*end) return 0;
        }
    }
    if (first >= total) return -1;
    if (last >= total) last = total - 1;
    if (first > last) return -1;
    from = first;
    to = last;
    return 1;
}

static void handleMoment() {
    if (!allowed()) return;
    int index;
    Moment moment;
    if (!findMoment(server.arg("n").toInt(), index, moment)) {
        server.send(404, "text/plain", "No such moment");
        return;
    }
    // In memory the header is made here and the samples follow it; on the card
    // the file holds both
    uint8_t header[WAV_HEADER_BYTES];
    size_t headerSize = 0, total;
    File f;
    if (moment.samples) {
        headerSize = storageWavHeader(moment, header);
        total = headerSize + moment.length * sizeof(int16_t);
    } else {
        f = storageOpenMoment(moment);
        if (!f) {
            server.send(500, "text/plain", "Can't open the file on the SD card");
            return;
        }
        total = f.size();
    }
    // Phones' players ask for byte ranges, and play nothing from a server that ignores them
    size_t from = 0, to = total - 1;
    char line[96];
    int ranged = parseRange(server.header("Range"), total, from, to);
    if (ranged < 0) {
        snprintf(line, sizeof(line), "bytes */%u", (unsigned)total);
        server.sendHeader("Content-Range", line);
        server.send(416, "text/plain", "Range not satisfiable");
        return;
    }
    char name[64];
    downloadName(moment, name, sizeof(name));
    snprintf(line, sizeof(line), "%s; filename=\"%s\"", server.hasArg("play") ? "inline" : "attachment", name);
    server.sendHeader("Content-Disposition", line);
    server.sendHeader("Accept-Ranges", "bytes");
    if (ranged) {
        snprintf(line, sizeof(line), "bytes %u-%u/%u", (unsigned)from, (unsigned)to, (unsigned)total);
        server.sendHeader("Content-Range", line);
    }
    size_t length = to - from + 1;
    server.setContentLength(length);
    server.send(ranged ? 206 : 200, "audio/wav", "");
    WiFiClient client = server.client();
    client.setNoDelay(true);
    uint8_t *chunk = (uint8_t *)malloc(SEND_CHUNK * 2);
    if (!f || f.seek(from)) {
        // Stopping the web interface ends a download too: a long one would otherwise keep Wi-Fi on until it is through
        for (size_t sent = 0; sent < length && client.connected() && !stopRequested;) {
            size_t pos = from + sent, n = min(SEND_CHUNK * 2, length - sent), written;
            if (moment.samples) {
                // Its samples stay put unless the moment is deleted, which only this server
                // can do while the transfer screen is up (from another browser tab, say)
                if (pos < headerSize) {
                    n = min(n, headerSize - pos);
                    written = client.write(header + pos, n);
                } else {
                    written = client.write((const uint8_t *)moment.samples + (pos - headerSize), n);
                }
            } else {
                if (!chunk) break;
                n = f.read(chunk, n);
                if (n == 0) break;
                written = client.write(chunk, n);
            }
            if (written == 0) break;
            sent += written;
            lastRequestAt = millis();
        }
    }
    free(chunk);
    if (f) f.close();
}

// --- Backup: every moment (or one day's) as WAV files in one ZIP ---
// Stored, not compressed (WAV doesn't shrink), streamed straight from the
// card. Each entry's CRC is known only after its data, so the local headers
// carry a data descriptor (flag bit 3) and the central directory at the end
// has the real numbers. ZIP64 isn't done: over 4 GB the page says to go by day.

struct ZipEntry {
    int number; // the moment's; the list may shift while the ZIP streams
    uint32_t size, crc, offset;
    uint16_t nameLen, dosTime, dosDate;
};

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

// "moments/2026-10-28/2026-10-28T14-01-47_nature.wav", padded with '_' to
// `fixedLen` when given: the name's length was counted into Content-Length
// and a re-tag meanwhile could have changed it
static void zipEntryName(const Moment &moment, char *buf, size_t len, size_t fixedLen = 0) {
    char day[12], name[64];
    momentDay(moment, day, sizeof(day));
    downloadName(moment, name, sizeof(name));
    snprintf(buf, len, "moments/%s/%s", day, name);
    if (fixedLen) {
        size_t have = strlen(buf);
        if (have < fixedLen && fixedLen < len) memset(buf + have, '_', fixedLen - have);
        if (fixedLen < len) buf[fixedLen] = 0;
    }
}

static bool sendAll(WiFiClient &client, const uint8_t *data, size_t len) {
    for (size_t sent = 0; sent < len;) {
        if (stopRequested || !client.connected()) return false; // stopping the web interface cuts a backup short as well
        size_t n = client.write(data + sent, len - sent);
        if (n == 0) return false;
        sent += n;
        lastRequestAt = millis();
    }
    return true;
}

static void handleBackup() {
    if (!allowed()) return;
    String day = server.arg("day");
    int count = momentCount();
    ZipEntry *entries = (ZipEntry *)ps_calloc(max(count, 1), sizeof(ZipEntry));
    if (!entries) {
        server.send(500, "text/plain", "Out of memory");
        return;
    }
    uint64_t total = 22; // end of central directory
    int n = 0;
    for (int i = 0; i < count; i++) {
        Moment moment;
        if (!momentGet(i, moment)) continue;
        char entryDay[12], name[80];
        momentDay(moment, entryDay, sizeof(entryDay));
        if (day.length() && day != entryDay) continue;
        zipEntryName(moment, name, sizeof(name));
        ZipEntry &e = entries[n++];
        e.number = moment.number;
        e.nameLen = strlen(name);
        if (moment.samples) {
            e.size = storageHeaderBytes(moment) + moment.length * sizeof(int16_t);
        } else {
            File f = storageOpenMoment(moment);
            e.size = f ? f.size() : 0;
            f.close();
        }
        tm local = {};
        if (moment.recordedAt) localtime_r(&moment.recordedAt, &local);
        else local.tm_year = 80; // 1980, the earliest ZIP date
        e.dosDate = ((max(local.tm_year - 80, 0)) << 9) | ((local.tm_mon + 1) << 5) | max(local.tm_mday, 1);
        e.dosTime = (local.tm_hour << 11) | (local.tm_min << 5) | (local.tm_sec / 2);
        total += 30 + e.nameLen + e.size + 16 + 46 + e.nameLen;
    }
    if (n == 0) {
        free(entries);
        server.send(404, "text/plain", "Nothing to download");
        return;
    }
    if (total >= 0xFFFF0000ull) { // ZIP64 isn't done, and the server's length sentinels sit just below 2^32
        free(entries);
        server.send(413, "text/plain", "Over 4 GB, too much for one ZIP: download the days one at a time");
        return;
    }

    char fileName[64], disposition[100];
    if (day.length()) snprintf(fileName, sizeof(fileName), "zvukopis-%s.zip", day.c_str());
    else {
        time_t now = time(nullptr);
        tm local;
        localtime_r(&now, &local);
        strftime(fileName, sizeof(fileName), "zvukopis-backup-%Y-%m-%d.zip", &local);
    }
    snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", fileName);
    server.sendHeader("Content-Disposition", disposition);
    server.setContentLength(total);
    server.send(200, "application/zip", "");
    WiFiClient client = server.client();
    Serial.printf("[transfer] backup of %d moment%s, %llu bytes%s\n", n, n == 1 ? "" : "s", total, day.length() ? " (one day)" : "");

    uint8_t *chunk = (uint8_t *)ps_malloc(SEND_CHUNK);
    uint8_t head[46 + 80], wav[WAV_HEADER_BYTES];
    uint32_t offset = 0;
    bool ok = chunk != nullptr;
    for (int k = 0; ok && k < n; k++) {
        ZipEntry &e = entries[k];
        Moment moment;
        int index;
        if (!findMoment(e.number, index, moment)) { ok = false; break; } // deleted meanwhile
        char name[80];
        zipEntryName(moment, name, sizeof(name), e.nameLen);
        e.offset = offset;
        // Local file header
        put32(head, 0x04034b50);
        put16(head + 4, 20);     // version needed
        put16(head + 6, 0x0008); // data descriptor follows
        put16(head + 8, 0);      // stored
        put16(head + 10, e.dosTime);
        put16(head + 12, e.dosDate);
        put32(head + 14, 0);     // crc, sizes: in the descriptor
        put32(head + 18, 0);
        put32(head + 22, 0);
        put16(head + 26, e.nameLen);
        put16(head + 28, 0);
        memcpy(head + 30, name, e.nameLen);
        ok = sendAll(client, head, 30 + e.nameLen);
        // The WAV itself, exactly e.size bytes (short reads are padded so the ZIP stays well-formed)
        uint32_t crc = 0, sent = 0;
        if (ok && moment.samples) {
            size_t headerSize = min(storageWavHeader(moment, wav), (size_t)e.size);
            crc = esp_rom_crc32_le(crc, wav, headerSize);
            ok = sendAll(client, wav, headerSize);
            sent = headerSize;
            const uint8_t *data = (const uint8_t *)moment.samples;
            size_t dataSize = moment.length * sizeof(int16_t);
            for (size_t at = 0; ok && at < dataSize && sent < e.size; at += SEND_CHUNK) {
                size_t len = min(min(SEND_CHUNK, dataSize - at), (size_t)(e.size - sent));
                crc = esp_rom_crc32_le(crc, data + at, len);
                ok = sendAll(client, data + at, len);
                sent += len;
            }
        } else if (ok) {
            File f = storageOpenMoment(moment);
            if (f) f.seek(0);
            while (ok && f && sent < e.size) {
                size_t len = f.read(chunk, min(SEND_CHUNK, (size_t)(e.size - sent)));
                if (len == 0) break;
                crc = esp_rom_crc32_le(crc, chunk, len);
                ok = sendAll(client, chunk, len);
                sent += len;
            }
            if (f) f.close();
        }
        if (ok && sent < e.size) {
            memset(chunk, 0, SEND_CHUNK);
            Serial.printf("[transfer] %s came up %lu bytes short\n", name, (unsigned long)(e.size - sent));
            while (ok && sent < e.size) {
                size_t len = min(SEND_CHUNK, (size_t)(e.size - sent));
                crc = esp_rom_crc32_le(crc, chunk, len);
                ok = sendAll(client, chunk, len);
                sent += len;
            }
        }
        e.crc = crc;
        // Data descriptor
        put32(head, 0x08074b50);
        put32(head + 4, crc);
        put32(head + 8, e.size);
        put32(head + 12, e.size);
        if (ok) ok = sendAll(client, head, 16);
        offset += 30 + e.nameLen + e.size + 16;
    }
    // Central directory
    uint32_t centralStart = offset, centralSize = 0;
    for (int k = 0; ok && k < n; k++) {
        ZipEntry &e = entries[k];
        Moment moment;
        int index;
        char name[80];
        memset(name, '_', sizeof(name));
        if (findMoment(e.number, index, moment)) zipEntryName(moment, name, sizeof(name), e.nameLen);
        put32(head, 0x02014b50);
        put16(head + 4, 20);
        put16(head + 6, 20);
        put16(head + 8, 0x0008);
        put16(head + 10, 0);
        put16(head + 12, e.dosTime);
        put16(head + 14, e.dosDate);
        put32(head + 16, e.crc);
        put32(head + 20, e.size);
        put32(head + 24, e.size);
        put16(head + 28, e.nameLen);
        put16(head + 30, 0); // extra
        put16(head + 32, 0); // comment
        put16(head + 34, 0); // disk
        put16(head + 36, 0); // internal attributes
        put32(head + 38, 0); // external attributes
        put32(head + 42, e.offset);
        memcpy(head + 46, name, e.nameLen);
        ok = sendAll(client, head, 46 + e.nameLen);
        centralSize += 46 + e.nameLen;
    }
    if (ok) {
        put32(head, 0x06054b50);
        put16(head + 4, 0);
        put16(head + 6, 0);
        put16(head + 8, n);
        put16(head + 10, n);
        put32(head + 12, centralSize);
        put32(head + 16, centralStart);
        put16(head + 20, 0);
        ok = sendAll(client, head, 22);
    }
    if (!ok) Serial.println("[transfer] backup cut off");
    free(chunk);
    free(entries);
}

static void handleTime() {
    if (!allowed()) return;
    // The clock itself says what it takes (clockSet()). A number too large
    // for time_t is turned away before the narrowing could make it look sane.
    int64_t seconds = atoll(server.arg("ms").c_str()) / 1000;
    if (seconds != (int64_t)(time_t)seconds || !clockSet((time_t)seconds)) {
        server.send(400, "text/plain", "Bad time");
        return;
    }
    server.send(200, "text/plain", "ok");
}

static void handleDelete() {
    if (!allowed()) return;
    // The audio task deletes between two readings of the microphone, and a
    // long file takes the card far longer than that: a recording would lose
    // the stretch. The page switches its delete buttons off meanwhile.
    AudioState a = audioState();
    if (a == AUDIO_RECORDING || a == AUDIO_SAVING) {
        server.send(409, "text/plain", "Stop the recording first, then delete the moment");
        return;
    }
    int number = server.arg("n").toInt(), index;
    Moment moment;
    if (!findMoment(number, index, moment)) {
        server.send(404, "text/plain", "No such moment");
        return;
    }
    audioDeleteNumber(number); // by number: its place in the list may have changed by the time it is carried out
    delay(300); // let the audio task carry it out before the page reloads
    server.send(200, "text/plain", "ok");
}

static bool stopping() { return stopRequested; }

static bool joinNetwork() {
    char ssid[33];
    if (wifiJoin(ssid, sizeof(ssid), stopping) != WIFI_JOINED) return false;
    strlcpy(info.network, ssid, sizeof(info.network));
    info.password[0] = 0;
    strlcpy(info.address, WiFi.localIP().toString().c_str(), sizeof(info.address));
    strlcpy(info.host, wifiHostName(), sizeof(info.host));
    makeKey();
    info.hotspot = false;
    return true;
}

static void openHotspot() {
    WiFi.mode(WIFI_AP_STA); // the station side scans for networks to set up
    WiFi.softAP(wifiHotspotName(), wifiHotspotPassword());
    strlcpy(info.network, wifiHotspotName(), sizeof(info.network));
    strlcpy(info.password, wifiHotspotPassword(), sizeof(info.password));
    strlcpy(info.address, WiFi.softAPIP().toString().c_str(), sizeof(info.address));
    strlcpy(info.host, wifiHostName(), sizeof(info.host));
    makeKey();
    info.hotspot = true;
    dns.start(WiFi.softAPIP());
}

static void transferTask(void *) {
    static bool routesAdded = false;
    bool joined = !hotspotOnly && joinNetwork();
    if (!stopRequested) {
        if (joined) clockNtp(stopping); // already online, so the clock gets corrected too; stopping ends the wait for an answer
        else openHotspot();
        Serial.printf("[transfer] serving http://%s/%s on %s, %u KB RAM free\n", info.address, info.key, info.network, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

        MDNS.begin(info.host); // http://zvukopis-ab12.local, each unit under its own name
        MDNS.addService("http", "tcp", 80);
        if (!routesAdded) addRoutes();
        routesAdded = true;
        // The request headers that are read: byte ranges for playback, the
        // cookie with the access key, and where a POST comes from
        static const char *HEADERS[] = {"Range", "Cookie", "Origin"};
        server.collectHeaders(HEADERS, 3);
        server.begin();
        lastRequestAt = millis();
        info.state = TRANSFER_READY;

        while (!stopRequested && millis() - lastRequestAt < IDLE_TIMEOUT_MS) {
            // The ten minutes count from the end of a recording, not through
            // it: the page promises that Wi-Fi stays on while recording, and
            // its Stop button has to reach the device
            AudioState a = audioState();
            if (a == AUDIO_RECORDING || a == AUDIO_SAVING) lastRequestAt = millis();
            if (info.hotspot) dns.processNextRequest();
            server.handleClient();
            delay(2);
        }
        server.stop();
        if (info.hotspot) dns.stop();
        MDNS.end();
    }
    WiFi.softAPdisconnect(true);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("[transfer] stopped, Wi-Fi off");
    info.state = TRANSFER_OFF;
    task = nullptr;
    vTaskDelete(nullptr);
}

void transferStart(bool hotspot) {
    if (task) return;
    hotspotOnly = hotspot;
    stopRequested = false;
    info = {};
    info.state = TRANSFER_CONNECTING;
    xTaskCreatePinnedToCore(transferTask, "transfer", 8192, NULL, 1, &task, 1); // core 1, away from the radio's own tasks
}

void transferStop() {
    if (!task) return;
    stopRequested = true;
    uint32_t start = millis();
    while (task && millis() - start < 5000) delay(20);
}

TransferInfo transferInfo() { return info; }
