// lowtide - a featherweight touchscreen UI for Klipper on small framebuffer displays.
// Black screen, Claude-orange pixel text, list menus, tap to navigate.
// Renders a 240x136 virtual canvas at 2x onto /dev/fb0 (480x272, 32bpp),
// reads the Goodix touchscreen from /dev/input/event0 and talks plain HTTP
// to Moonraker on 127.0.0.1:80. Static binary, no other dependencies.

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "assets.h"

unsigned char *stbi_load_from_memory(const unsigned char *buf, int len, int *x, int *y, int *comp, int req);
void stbi_image_free(void *p);

#define VW 240
#define VH 136
#define SCALE 2
#define HDR_H 18
#define LIST_Y 19
#define ROW_H 22
#define TILE_H 29
#define ROWS_VISIBLE ((VH - LIST_Y) / ROW_H)
#define VERSION "0.1.0"
#define MSG_FILE "/run/lowtide.msg"
#define SAVER_AFTER 600   // idle seconds before the wandering screensaver
#define OFF_AFTER 1800    // idle seconds before the backlight goes off
#define SOUND_FILE "/etc/klipper/config/.lowtide-sound"
#define NCOLORS 13

enum { C_BG = 0, C_FG, C_DIM, C_RED, C_FAINT, C_L0, C_L1, C_L2, C_L3, C_SW0, C_NCOL = C_SW0 + NCOLORS };
// mono theme: black, soft white, grey; "alert" is pure white
static uint32_t PAL[C_NCOL] = {0xFF000000, 0xFFE4E4E4, 0xFF8A8A8A, 0xFFFFFFFF, 0xFF2E2E2E,
                               0xFF000000, 0xFF000000, 0xFF000000, 0xFF000000};

static const struct { const char *name; uint32_t rgb; } COLORS[NCOLORS] = {
    {"Black", 0x111111}, {"White", 0xF2F2F2}, {"Grey", 0x8C8C8C}, {"Red", 0xD62828}, {"Orange", 0xF98116},
    {"Yellow", 0xF4D03F}, {"Green", 0x3FAE49}, {"Blue", 0x2F6FDE}, {"Purple", 0x7D3CC8}, {"Pink", 0xF48FB1},
    {"Tan", 0xD2B48C}, {"Brown", 0x7B4A2D}, {"Clear", 0xCFE8F0},
};
static const char *MATERIALS[] = {"PLA", "PLA+", "PETG", "PETG-GF", "PETG-CF", "PLA-CF", "ABS", "ASA", "TPU", "PC", "PA"};
#define NMAT ((int)(sizeof MATERIALS / sizeof MATERIALS[0]))

#define NW (VW * SCALE)
#define NH (VH * SCALE)
#define CW (FONT_M_W / SCALE)  // body text advance in layout units
static uint8_t cv[NH][NW];
static int fb_fd = -1, fb_line;  // fd of /dev/fb0 and its line length in bytes
static int fb_stride_px, fb_w, fb_h;

static void scpy(char *d, size_t n, const char *s) {
    size_t l = strlen(s);
    if (l >= n) l = n - 1;
    memcpy(d, s, l);
    d[l] = 0;
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void freep(void *p) { free(*(void **)p); }
#define AUTOFREE __attribute__((cleanup(freep)))

/* ---------- drawing ---------- */
static void pxn(int x, int y, int c) {  // one native pixel
    if (x >= 0 && y >= 0 && x < NW && y < NH) cv[y][x] = (uint8_t)c;
}
static void px(int x, int y, int c) {  // one layout unit (2x2 native)
    for (int j = 0; j < SCALE; j++)
        for (int i = 0; i < SCALE; i++) pxn(x * SCALE + i, y * SCALE + j, c);
}
static void fill(int x, int y, int w, int h, int c) {
    for (int j = y * SCALE; j < (y + h) * SCALE; j++)
        for (int i = x * SCALE; i < (x + w) * SCALE; i++) pxn(i, j, c);
}
static void hline_dotted(int x0, int x1, int y, int c) {
    for (int x = x0; x <= x1; x += 2) px(x, y, c);
}
static void frame(int x, int y, int w, int h, int c) {
    for (int i = x + 1; i < x + w - 1; i++) { px(i, y, c); px(i, y + h - 1, c); }
    for (int j = y + 1; j < y + h - 1; j++) { px(x, j, c); px(x + w - 1, j, c); }
}
static void pill(int x, int y, int w, int h, int c) {  // filled rect, corners cut
    fill(x, y, w, h, c);
    px(x, y, C_BG); px(x + w - 1, y, C_BG); px(x, y + h - 1, C_BG); px(x + w - 1, y + h - 1, C_BG);
}
// Spleen bitmap fonts drawn at native resolution: 8x16 body, 16x32 headings.
static int text(int x, int y, const char *s, int c, int sc) {
    int nx = x * SCALE, ny = y * SCALE;
    for (; *s; s++) {
        int gi = font_index((unsigned char)*s);
        if (sc >= 2) {
            for (int r = 0; r < FONT_L_H; r++)
                for (int b = 0; b < FONT_L_W; b++)
                    if ((font_l[gi][r] >> (FONT_L_PAD - 1 - b)) & 1) pxn(nx + b, ny + r, c);
            nx += FONT_L_W;
        } else if (sc == 1) {
            for (int r = 0; r < FONT_M_H; r++)
                for (int b = 0; b < FONT_M_W; b++)
                    if ((font_m[gi][r] >> (FONT_M_PAD - 1 - b)) & 1) pxn(nx + b, ny + r, c);
            nx += FONT_M_W;
        } else {
            for (int r = 0; r < FONT_S_H; r++)
                for (int b = 0; b < FONT_S_W; b++)
                    if ((font_s[gi][r] >> (FONT_S_PAD - 1 - b)) & 1) pxn(nx + b, ny + r, c);
            nx += FONT_S_W;
        }
    }
    return (nx + SCALE - 1) / SCALE;
}
static int tw(const char *s, int sc) { return (int)strlen(s) * (sc >= 2 ? FONT_L_W : sc == 1 ? FONT_M_W : FONT_S_W) / SCALE; }
static void text_c(int y, const char *s, int c, int sc) { text((VW - tw(s, sc)) / 2, y, s, c, sc); }
static void trunc_to(char *s, int maxch) {
    if ((int)strlen(s) > maxch && maxch > 2) { s[maxch - 2] = '.'; s[maxch - 1] = '.'; s[maxch] = 0; }
}

// Only rows whose content changed are converted and written; a per-row FNV-1a
// checksum replaces a second copy of the canvas.
static uint32_t row_sum[NH];
static int force_blit = 1;
static void blit(void) {
    static uint32_t line[NW];
    for (int y = 0; y < NH; y++) {
        uint32_t h = 2166136261u, w;
        for (int x = 0; x < NW; x += 4) { memcpy(&w, &cv[y][x], 4); h = (h ^ w) * 16777619u; }
        if (!force_blit && h == row_sum[y]) continue;
        row_sum[y] = h;
        for (int x = 0; x < NW; x++) line[x] = PAL[cv[y][x]];
        if (pwrite(fb_fd, line, sizeof line, (off_t)y * fb_line) != (ssize_t)sizeof line) break;
    }
    force_blit = 0;
}


static int fb_open(void) {
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) return -1;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f)) return -1;
    if (v.bits_per_pixel != 32) { fprintf(stderr, "need 32bpp, got %u\n", v.bits_per_pixel); return -1; }
    fb_w = (int)v.xres; fb_h = (int)v.yres;
    fb_stride_px = (int)(f.line_length / 4);
    if (fb_w < NW || fb_h < NH) { fprintf(stderr, "framebuffer is %dx%d, need %dx%d\n", fb_w, fb_h, NW, NH); return -1; }
    fb_line = (int)f.line_length;
    fb_fd = fd;
    return 0;
}

/* ---------- icons ---------- */
static void draw_icon(int x, int y, const uint32_t *ic, int c) {
    for (int r = 0; r < 24; r++)
        for (int b = 0; b < 24; b++)
            if ((ic[r] >> (23 - b)) & 1) pxn(x * SCALE + b, y * SCALE + r, c);
}

/* ---------- http / json ---------- */
static int http(const char *method, const char *path, char *out, int cap, int timeout_s) {
    out[0] = 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    if (timeout_s > 0) {
        struct timeval tv = {timeout_s, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { close(s); return -1; }
    char req[2048];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.0\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", method, path);
    if (write(s, req, (size_t)n) != n) { close(s); return -1; }
    int len = 0, r;
    while (len < cap - 1 && (r = (int)read(s, out + len, (size_t)(cap - 1 - len))) > 0) len += r;
    close(s);
    out[len] = 0;
    char *body = strstr(out, "\r\n\r\n");
    if (!body) return -1;
    body += 4;
    len = (int)strlen(body);
    memmove(out, body, (size_t)len + 1);
    return len;
}

static int http_bin(const char *path, unsigned char *out, int cap, unsigned char **body) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv = {4, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(80);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { close(s); return -1; }
    char req[1024];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: localhost\r\n\r\n", path);
    if (write(s, req, (size_t)n) != n) { close(s); return -1; }
    int len = 0, r;
    while (len < cap && (r = (int)read(s, out + len, (size_t)(cap - len))) > 0) len += r;
    close(s);
    if (len >= cap) return -1;  // too large
    for (int i = 0; i + 3 < len; i++)
        if (out[i] == '\r' && out[i + 1] == '\n' && out[i + 2] == '\r' && out[i + 3] == '\n') {
            if (strncmp((char *)out + 9, "200", 3)) return -1;
            *body = out + i + 4;
            return len - (i + 4);
        }
    return -1;
}

static void urlenc(const char *in, char *out, size_t cap) {
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~/", c))
            out[o++] = (char)c;
        else { out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15]; }
    }
    out[o] = 0;
}

// Skip one JSON value starting at p; returns pointer after it.
static const char *jskip(const char *p) {
    while (*p == ' ') p++;
    if (*p == '"') {
        for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
        return *p ? p + 1 : p;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') { p = jskip(p) - 1; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}
// In the object starting at obj ('{'), find key and return pointer to its value.
static const char *jget(const char *obj, const char *key) {
    if (!obj || *obj != '{') return NULL;
    const char *p = obj + 1;
    size_t kl = strlen(key);
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == '\n') p++;
        if (*p != '"') return NULL;
        const char *k = p + 1;
        const char *ke = jskip(p);
        int match = (size_t)(ke - 1 - k) == kl && strncmp(k, key, kl) == 0;
        p = ke;
        while (*p == ' ' || *p == ':') p++;
        if (match) return p;
        p = jskip(p);
    }
    return NULL;
}
static const char *jpath(const char *root, const char *a, const char *b, const char *c) {
    const char *p = jget(root, a);
    if (p && b) p = jget(p, b);
    if (p && c) p = jget(p, c);
    return p;
}
static double jnum(const char *p, double def) { return (p && (*p == '-' || (*p >= '0' && *p <= '9'))) ? strtod(p, NULL) : def; }
static int jbool(const char *p) { return p && *p == 't'; }
static void jstr(const char *p, char *out, size_t cap) {
    size_t o = 0;
    out[0] = 0;
    if (!p || *p != '"') return;
    for (p++; *p && *p != '"' && o + 1 < cap; p++) {
        if (*p == '\\' && p[1]) { p++; out[o++] = (*p == 'n') ? ' ' : *p; }
        else out[o++] = *p;
    }
    out[o] = 0;
}

/* ---------- what this printer has (discovered from Moonraker) ---------- */
#define MAXLANES 4
#define MAXLEDS 3
#define MAXMAC 32
static char lane_obj[MAXLANES][48];  // e.g. "AFC_stepper CANVAS_1"
static int nlanes;
static char led_name[MAXLEDS][32];   // e.g. "case" for [led case]
static int nleds, has_chamber;
static char cmds[12288];             // "|NAME|NAME|..." of every registered G-code command
static char poll_q[2048];
static char mac_name[MAXMAC][40], mac_label[MAXMAC][40];
static int nmac;
static const char *title_text = "KLIPPER";

static int has_cmd(const char *name) {
    char k[64];
    snprintf(k, sizeof k, "|%.60s|", name);
    return strstr(cmds, k) != NULL;
}
static const char *lane_name(int i) {  // the part after the space
    const char *sp = strchr(lane_obj[i], ' ');
    return sp ? sp + 1 : lane_obj[i];
}

/* ---------- printer state ---------- */
typedef struct {
    int online;
    char kstate[24], kmsg[200];
    char pstate[24], file[128], pmsg[128];
    double progress, duration;
    double et, ett, bt, btt, ct;
    char homed[8];
    double speed;
    int layer, layers;
    double z;
    int led_on[MAXLEDS];
    char afc_state[32], afc_load[24], afc_msg[128];
    int afc_err;
    struct { char mat[16], status[24], hex[10]; int loaded, prep, load; } lane[MAXLANES];
} State;
static State st;

static void poll_state(void) {
    static char buf[24576];
    const char *q = poll_q[0] ? poll_q
        : "/printer/objects/query?webhooks=state,state_message&print_stats=state,filename,print_duration,message,info"
          "&display_status=progress&extruder=temperature,target&heater_bed=temperature,target";
    if (http("GET", q, buf, sizeof buf, 2) <= 0) { st.online = 0; return; }
    const char *s = jpath(buf, "result", "status", NULL);
    if (!s) {  // Klippy down: Moonraker answers with an error
        st.online = 1;
        snprintf(st.kstate, sizeof st.kstate, "offline");
        char info[2048];
        if (http("GET", "/printer/info", info, sizeof info, 3) > 0) {
            jstr(jpath(info, "result", "state", NULL), st.kstate, sizeof st.kstate);
            jstr(jpath(info, "result", "state_message", NULL), st.kmsg, sizeof st.kmsg);
        } else {
            snprintf(st.kmsg, sizeof st.kmsg, "Klipper is not connected");
        }
        return;
    }
    st.online = 1;
    jstr(jpath(s, "webhooks", "state", NULL), st.kstate, sizeof st.kstate);
    jstr(jpath(s, "webhooks", "state_message", NULL), st.kmsg, sizeof st.kmsg);
    jstr(jpath(s, "print_stats", "state", NULL), st.pstate, sizeof st.pstate);
    jstr(jpath(s, "print_stats", "filename", NULL), st.file, sizeof st.file);
    jstr(jpath(s, "print_stats", "message", NULL), st.pmsg, sizeof st.pmsg);
    st.duration = jnum(jpath(s, "print_stats", "print_duration", NULL), 0);
    st.progress = jnum(jpath(s, "display_status", "progress", NULL), 0);
    st.et = jnum(jpath(s, "extruder", "temperature", NULL), 0);
    st.ett = jnum(jpath(s, "extruder", "target", NULL), 0);
    st.bt = jnum(jpath(s, "heater_bed", "temperature", NULL), 0);
    st.btt = jnum(jpath(s, "heater_bed", "target", NULL), 0);
    st.ct = jnum(jpath(s, "temperature_sensor chamber", "temperature", NULL), 0);
    jstr(jpath(s, "toolhead", "homed_axes", NULL), st.homed, sizeof st.homed);
    st.speed = jnum(jpath(s, "gcode_move", "speed_factor", NULL), 1);
    st.layer = (int)jnum(jpath(s, "print_stats", "info", "current_layer"), -1);
    st.layers = (int)jnum(jpath(s, "print_stats", "info", "total_layer"), -1);
    st.z = -1;
    {
        const char *gp = jpath(s, "gcode_move", "gcode_position", NULL);
        if (gp && *gp == '[') {
            gp++;
            for (int k = 0; k < 2 && gp; k++) { gp = strchr(gp, ','); if (gp) gp++; }
            if (gp) st.z = strtod(gp, NULL);
        }
    }
    const char *demo = getenv("LOWTIDE_DEMO");  // dev only: fake a running print for screenshots
    if (demo) {
        scpy(st.pstate, sizeof st.pstate, "printing");
        scpy(st.file, sizeof st.file, demo);
        st.progress = fmod(now_s() / 90.0, 1.0);
        st.duration = 1500 * st.progress + 60;
        st.layers = 100;
        st.layer = (int)(st.progress * 100);
    }
    jstr(jpath(s, "AFC", "current_state", NULL), st.afc_state, sizeof st.afc_state);
    jstr(jpath(s, "AFC", "current_load", NULL), st.afc_load, sizeof st.afc_load);
    jstr(jpath(s, "AFC", "message", "message"), st.afc_msg, sizeof st.afc_msg);
    st.afc_err = jbool(jpath(s, "AFC", "error_state", NULL));
    for (int i = 0; i < nlanes; i++) {
        const char *l = jget(s, lane_obj[i]);
        jstr(jget(l, "material"), st.lane[i].mat, sizeof st.lane[i].mat);
        jstr(jget(l, "filament_status"), st.lane[i].status, sizeof st.lane[i].status);
        st.lane[i].loaded = jbool(jget(l, "tool_loaded"));
        st.lane[i].prep = jbool(jget(l, "prep"));
        st.lane[i].load = jbool(jget(l, "load"));
        jstr(jget(l, "color"), st.lane[i].hex, sizeof st.lane[i].hex);
        if (st.lane[i].hex[0] == '#' && strlen(st.lane[i].hex) >= 7)
        {
            uint32_t c = 0xFF000000u | (uint32_t)strtoul(st.lane[i].hex + 1, NULL, 16);
            if (PAL[C_L0 + i] != c) { PAL[C_L0 + i] = c; force_blit = 1; }
        }
    }
    // color_data is [[r,g,b,w]]: on if any channel > 0
    for (int i = 0; i < nleds; i++) {
        char k[48];
        snprintf(k, sizeof k, "led %.40s", led_name[i]);
        const char *p = jpath(s, k, "color_data", NULL);
        int *on = &st.led_on[i];
        *on = 0;
        if (p) {
            const char *e = jskip(p);
            for (; p < e; p++)
                if (*p >= '0' && *p <= '9' && strtod(p, NULL) > 0.001) { *on = 1; break; }
                else if (*p >= '0' && *p <= '9') while (p < e && ((*p >= '0' && *p <= '9') || *p == '.')) p++;
        }
    }
}

// Read macro buttons from GrumpyScreen-style config: [macro "NAME"] + display_name.
static void load_macro_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char ln[256], nm[40];
    int cur = -1;
    while (fgets(ln, sizeof ln, f)) {
        if (sscanf(ln, "[macro \"%39[^\"]\"]", nm) == 1) {
            cur = -1;
            for (int k = 0; k < nmac; k++) if (!strcmp(mac_name[k], nm)) cur = k;
            if (cur < 0 && nmac < MAXMAC) { cur = nmac++; scpy(mac_name[cur], sizeof mac_name[0], nm); scpy(mac_label[cur], sizeof mac_label[0], nm); }
        } else if (ln[0] == '[') cur = -1;
        else if (cur >= 0 && !strncmp(ln, "display_name:", 13)) {
            char *v = ln + 13;
            while (*v == ' ') v++;
            v[strcspn(v, "\r\n")] = 0;
            scpy(mac_label[cur], sizeof mac_label[0], v);
        }
    }
    fclose(f);
}
static int internal_macro(const char *n) {
    static const char *skip[] = {"PRINT_START", "PRINT_END", "START_PRINT", "END_PRINT", "CANCEL_PRINT", "PAUSE", "RESUME",
                                 "SAVE_CONFIG", "SET_PAUSE_AT_LAYER", "SET_PAUSE_NEXT_LAYER", "SET_PRINT_STATS_INFO", NULL};
    if (n[0] == '_' || !strncmp(n, "AFC_", 4) || !strncmp(n, "BT_", 3)) return 1;
    if ((n[0] == 'G' || n[0] == 'M' || n[0] == 'T') && n[1] >= '0' && n[1] <= '9') return 1;
    for (int i = 0; skip[i]; i++) if (!strcmp(n, skip[i])) return 1;
    return 0;
}
// Find out what this printer has: commands, AFC lanes, LEDs, chamber sensor, macros.
static void discover(void) {
    enum { CAP = 49152 };
    char *buf AUTOFREE = malloc(CAP);
    if (!buf) return;
    cmds[0] = 0;
    if (http("GET", "/printer/gcode/help", buf, CAP, 3) > 0) {
        const char *o = jget(buf, "result");
        if (o && *o == '{') {
            size_t n = 1;
            cmds[0] = '|'; cmds[1] = 0;
            for (const char *q = o + 1; *q;) {
                while (*q == ' ' || *q == ',' || *q == '\n') q++;
                if (*q != '"') break;
                char k[64];
                jstr(q, k, sizeof k);
                if (n + strlen(k) + 2 < sizeof cmds) { strcat(cmds, k); strcat(cmds, "|"); n += strlen(k) + 1; }
                q = jskip(q);
                while (*q == ' ' || *q == ':') q++;
                q = jskip(q);
            }
        }
    }
    nlanes = nleds = has_chamber = 0;
    static char auto_mac[64][40];
    int nauto = 0;
    if (http("GET", "/printer/objects/list", buf, CAP, 3) > 0) {
        const char *a = jpath(buf, "result", "objects", NULL);
        if (a && *a == '[') {
            for (const char *q = a + 1; *q && *q != ']';) {
                while (*q == ' ' || *q == ',') q++;
                if (*q != '"') break;
                char o[64];
                jstr(q, o, sizeof o);
                q = jskip(q);
                if (!strncmp(o, "AFC_stepper ", 12) || !strncmp(o, "AFC_lane ", 9)) {
                    // AFC registers a lane under several names: keep one per lane, prefer AFC_stepper
                    const char *nm = strchr(o, ' ') + 1;
                    int k = 0;
                    while (k < nlanes && strcmp(lane_name(k), nm)) k++;
                    if (k < nlanes) { if (!strncmp(o, "AFC_stepper ", 12)) scpy(lane_obj[k], sizeof lane_obj[0], o); }
                    else if (nlanes < MAXLANES) scpy(lane_obj[nlanes++], sizeof lane_obj[0], o);
                }
                else if (!strncmp(o, "led ", 4) && nleds < MAXLEDS)
                    scpy(led_name[nleds++], sizeof led_name[0], o + 4);
                else if (!strcmp(o, "temperature_sensor chamber")) has_chamber = 1;
                else if (!strncmp(o, "gcode_macro ", 12) && !internal_macro(o + 12) && nauto < 64)
                    scpy(auto_mac[nauto++], sizeof auto_mac[0], o + 12);
            }
        }
    }
    // macro buttons: the GrumpyScreen config if there is one (COSMOS), else every non-internal macro
    nmac = 0;
    load_macro_file("/etc/klipper/config/grumpyscreen-readonly/grumpyscreen.cfg");
    load_macro_file("/etc/klipper/config/grumpyscreen.cfg");
    int w = 0;
    for (int k = 0; k < nmac; k++)  // keep only macros this printer really has
        if (has_cmd(mac_name[k])) {
            if (w != k) { memcpy(mac_name[w], mac_name[k], sizeof mac_name[0]); memcpy(mac_label[w], mac_label[k], sizeof mac_label[0]); }
            w++;
        }
    nmac = w;
    if (!nmac)
        for (int k = 0; k < nauto && nmac < MAXMAC; k++) {
            scpy(mac_name[nmac], sizeof mac_name[0], auto_mac[k]);
            scpy(mac_label[nmac++], sizeof mac_label[0], auto_mac[k]);
        }
    // the status query, built for what exists
    snprintf(poll_q, sizeof poll_q, "%s",
             "/printer/objects/query?webhooks=state,state_message&print_stats=state,filename,print_duration,message,info"
             "&display_status=progress&extruder=temperature,target&heater_bed=temperature,target"
             "&toolhead=homed_axes&gcode_move=speed_factor,gcode_position");
    size_t L = strlen(poll_q);
    if (has_chamber) L += (size_t)snprintf(poll_q + L, sizeof poll_q - L, "&temperature_sensor%%20chamber=temperature");
    if (nlanes) L += (size_t)snprintf(poll_q + L, sizeof poll_q - L, "&AFC=current_load,current_state,error_state,message");
    for (int i = 0; i < nlanes && L < sizeof poll_q; i++) {
        char enc[96];
        urlenc(lane_obj[i], enc, sizeof enc);
        L += (size_t)snprintf(poll_q + L, sizeof poll_q - L, "&%s=material,tool_loaded,prep,load,filament_status,color", enc);
    }
    for (int i = 0; i < nleds && L < sizeof poll_q; i++) {
        char enc[64];
        urlenc(led_name[i], enc, sizeof enc);
        L += (size_t)snprintf(poll_q + L, sizeof poll_q - L, "&led%%20%s=color_data", enc);
    }
}

/* ---------- commands (run in a child so the UI never blocks) ---------- */
static char toast_txt[64];
static double toast_until;
static void toast(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(toast_txt, sizeof toast_txt, fmt, ap);
    va_end(ap);
    toast_until = now_s() + 2.5;
}

static void fire(const char *method, const char *path) {
    pid_t p = fork();
    if (p != 0) return;
    static char buf[8192];
    http(method, path, buf, sizeof buf, 0);
    const char *err = jget(buf, "error");
    if (err) {
        char m[160];
        jstr(jget(err, "message"), m, sizeof m);
        FILE *f = fopen(MSG_FILE, "w");
        if (f) { fputs(m, f); fclose(f); }
    }
    _exit(0);
}
static void gcode(const char *g) {
    char enc[1024], path[1200];
    urlenc(g, enc, sizeof enc);
    snprintf(path, sizeof path, "/printer/gcode/script?script=%s", enc);
    fire("POST", path);
    toast("> %s", g);
}
static void gcode_quiet(const char *g) {
    char enc[1024], path[1200];
    urlenc(g, enc, sizeof enc);
    snprintf(path, sizeof path, "/printer/gcode/script?script=%s", enc);
    fire("POST", path);
}
static void shell_detached(const char *cmd) {
    pid_t p = fork();
    if (p == 0) { setsid(); execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(1); }
}

/* ---------- screens ---------- */
enum { S_HOME, S_MENU, S_PRINT, S_FILES, S_FIL, S_TEMP, S_MOTION, S_LIGHTS, S_MACROS, S_SYS, S_CONSOLE, S_LANE, S_MAT, S_COLOR };
enum { A_NONE, A_SCREEN, A_GCODE, A_PRINTFILE, A_SHELL, A_FWRESTART, A_LANE, A_SOUND };
typedef struct {
    char label[64], value[24];
    int action, arg;
    char cmd[160];
    char confirm[80];  // non-empty: ask first
    const uint32_t *icon;
    int swatch;  // palette index of a colour square, or -1
    int plain;   // non-zero: draw an info row in this colour
    int after;   // screen to open after the action runs (0 = stay)
} Item;
static int sel_lane, sound_on = 1;

static int screen = S_HOME, scroll = 0;
static Item items[64];
static int nitems;
static char title[32];

#define MAXFILES 40
static char files[MAXFILES][128];
static int nfiles;

static Item *add(const char *label, const char *value, int action) {
    if (nitems >= 64) return &items[63];
    Item *it = &items[nitems++];
    memset(it, 0, sizeof *it);
    scpy(it->label, sizeof it->label, label);
    if (value) scpy(it->value, sizeof it->value, value);
    it->action = action;
    it->swatch = -1;
    return it;
}
static Item *add_screen(const char *label, int scr) { Item *i = add(label, ">", A_SCREEN); i->arg = scr; return i; }
static Item *add_gcode(const char *label, const char *value, const char *g, const char *confirm) {
    Item *i = add(label, value, A_GCODE);
    scpy(i->cmd, sizeof i->cmd, g);
    if (confirm) scpy(i->confirm, sizeof i->confirm, confirm);
    return i;
}

static int is_printing(void) { return !strcmp(st.pstate, "printing") || !strcmp(st.pstate, "paused"); }

static void fmt_dur(double s, char *o, size_t n) {
    int m = (int)(s / 60);
    if (m >= 60) snprintf(o, n, "%dh%02dm", m / 60, m % 60);
    else snprintf(o, n, "%dm", m);
}

static void load_files(void) {
    enum { FILES_CAP = 131072 };
    char *buf AUTOFREE = malloc(FILES_CAP);
    nfiles = 0;
    if (!buf || http("GET", "/server/files/list?root=gcodes", buf, FILES_CAP, 5) <= 0) return;
    const char *arr = jget(buf, "result");
    if (!arr || *arr != '[') return;
    double mod[MAXFILES * 4];
    char (*tmp)[128] AUTOFREE = malloc(sizeof(char[MAXFILES * 4][128]));
    if (!tmp) return;
    int n = 0;
    const char *p = arr + 1;
    while (*p && *p != ']' && n < MAXFILES * 4) {
        while (*p == ',' || *p == ' ') p++;
        if (*p != '{') break;
        char path[128];
        jstr(jget(p, "path"), path, sizeof path);
        double m = jnum(jget(p, "modified"), 0);
        size_t L = strlen(path);
        if (L > 6 && !strcmp(path + L - 6, ".gcode") && !strchr(path, '/')) {
            scpy(tmp[n], sizeof tmp[n], path);
            mod[n++] = m;
        }
        p = jskip(p);
    }
    for (int k = 0; k < MAXFILES && k < n; k++) {  // newest first
        int best = -1;
        for (int i = 0; i < n; i++) if (mod[i] >= 0 && (best < 0 || mod[i] > mod[best])) best = i;
        if (best < 0) break;
        scpy(files[nfiles++], sizeof files[0], tmp[best]);
        mod[best] = -1;
    }
}

#define MAXCON 80
static char con[MAXCON][60];
static int con_col[MAXCON], ncon;

static void con_push(const char *line, int col) {
    if (ncon == MAXCON) {
        memmove(con, con + 1, sizeof con[0] * (MAXCON - 1));
        memmove(con_col, con_col + 1, sizeof con_col[0] * (MAXCON - 1));
        ncon--;
    }
    scpy(con[ncon], sizeof con[0], line);
    con_col[ncon++] = col;
}

static void load_console(void) {
    enum { CON_CAP = 32768 };
    char *buf AUTOFREE = malloc(CON_CAP);
    if (!buf || http("GET", "/server/gcode_store?count=30", buf, CON_CAP, 2) <= 0) return;
    const char *arr = jpath(buf, "result", "gcode_store", NULL);
    if (!arr || *arr != '[') return;
    ncon = 0;
    const char *p = arr + 1;
    while (*p && *p != ']') {
        while (*p == ',' || *p == ' ') p++;
        if (*p != '{') break;
        char msg[400], type[16];
        jstr(jget(p, "message"), msg, sizeof msg);
        jstr(jget(p, "type"), type, sizeof type);
        int cmd = !strcmp(type, "command");
        int col = cmd ? C_DIM : (!strncmp(msg, "!!", 2) || strstr(msg, "rror")) ? C_RED : C_FG;
        {  // Klipper sometimes styles messages with HTML spans: strip the tags
            char *w = msg;
            int in_tag = 0;
            for (char *r = msg; *r; r++) {
                if (*r == '<') in_tag = 1;
                else if (*r == '>' && in_tag) in_tag = 0;
                else if (!in_tag) *w++ = *r;
            }
            *w = 0;
        }
        const char *m = msg;
        if (!strncmp(m, "// ", 3)) m += 3;
        char line[60];
        int first = 1;
        while (*m) {  // wrap at 28 columns
            int w = first && cmd ? 35 : 37;
            int n = (int)strlen(m);
            if (n > w) {  // break at the last space that fits
                n = w;
                for (int k = w; k > w / 2; k--) if (m[k] == ' ') { n = k; break; }
            }
            snprintf(line, sizeof line, "%s%.*s", first && cmd ? "> " : "", n, m);
            con_push(line, col);
            m += n;
            while (*m == ' ') m++;
            first = 0;
        }
        p = jskip(p);
    }
}

static const char *lane_status(int i) {
    return st.lane[i].loaded ? "IN TOOL" : (st.lane[i].prep && st.lane[i].load) ? "READY" : st.lane[i].prep ? "PREP" : "EMPTY";
}

static void build(void) {
    nitems = 0;
    char v[32];
    switch (screen) {
    case S_MENU:
        snprintf(title, sizeof title, "Menu");
        add_screen(is_printing() ? "Print job" : "Print a file", is_printing() ? S_PRINT : S_FILES)->icon = IC_PRINTER;
        if (nlanes) add_screen("Filament", S_FIL)->icon = IC_ALBUM;
        add_screen("Temperature", S_TEMP)->icon = IC_THERMOMETER;
        add_screen("Motion", S_MOTION)->icon = IC_MOVE;
        if (nleds) add_screen("Lights", S_LIGHTS)->icon = IC_LIGHTBULB;
        add_screen("Macros", S_MACROS)->icon = IC_ZAP;
        add_screen("Console", S_CONSOLE)->icon = IC_TERMINAL;
        add_screen("System", S_SYS)->icon = IC_SETTINGS_COG;
        break;
    case S_PRINT:
        snprintf(title, sizeof title, "Print job");
        if (!is_printing()) {
            add("No print running", NULL, A_NONE);
            add_screen("Print a file", S_FILES);
            break;
        }
        snprintf(v, sizeof v, "%.0f%%", st.progress * 100);
        add("Progress", v, A_NONE);
        fmt_dur(st.duration, v, sizeof v);
        add("Elapsed", v, A_NONE);
        if (st.progress > 0.01) fmt_dur(st.duration / st.progress - st.duration, v, sizeof v);
        else scpy(v, sizeof v, "--");
        add("Remaining", v, A_NONE);
        if (!strcmp(st.pstate, "paused")) add_gcode("Resume", NULL, "RESUME", NULL);
        else add_gcode("Pause", NULL, "PAUSE", "Pause the print?");
        add_gcode("Cancel print", NULL, "CANCEL_PRINT", "Cancel this print?");
        snprintf(v, sizeof v, "%.0f%%", st.speed * 100);
        add("Speed", v, A_NONE);
        { char g[48]; snprintf(g, sizeof g, "M220 S%d", (int)(st.speed * 100 + 10.5)); add_gcode("Speed +10%", NULL, g, NULL); }
        { char g[48]; int s2 = (int)(st.speed * 100 - 9.5); if (s2 < 10) s2 = 10; snprintf(g, sizeof g, "M220 S%d", s2); add_gcode("Speed -10%", NULL, g, NULL); }
        add_gcode("Z offset +0.02", NULL, "SET_GCODE_OFFSET Z_ADJUST=0.02 MOVE=1", NULL);
        add_gcode("Z offset -0.02", NULL, "SET_GCODE_OFFSET Z_ADJUST=-0.02 MOVE=1", NULL);
        break;
    case S_FILES:
        snprintf(title, sizeof title, "Files");
        if (!nfiles) add("No .gcode files", NULL, A_NONE);
        for (int i = 0; i < nfiles; i++) {
            Item *it = add(files[i], NULL, A_PRINTFILE);
            it->arg = i;
            char nm[48];
            scpy(nm, sizeof nm, files[i]);
            trunc_to(nm, 24);
            snprintf(it->confirm, sizeof it->confirm, "Print %s?", nm);
        }
        break;
    case S_FIL:
        snprintf(title, sizeof title, "Filament");
        for (int i = 0; i < nlanes; i++) {
            char lb[40];
            snprintf(lb, sizeof lb, "T%d %s", i, st.lane[i].prep ? st.lane[i].mat : "-");
            Item *it = add(lb, lane_status(i), A_LANE);
            it->arg = i;
            if (st.lane[i].prep) it->swatch = C_L0 + i;
        }
        if (has_cmd("TOOL_UNLOAD")) add_gcode("Unload tool", NULL, "TOOL_UNLOAD", "Unload the toolhead?");
        if (has_cmd("LANE_STATUS")) add_gcode("Lane status", NULL, "LANE_STATUS", NULL);
        if (has_cmd("RESET_FAILURE")) add_gcode("Clear AFC error", NULL, "RESET_FAILURE", NULL);
        snprintf(v, sizeof v, "%s", st.afc_state[0] ? st.afc_state : "?");
        add("AFC", v, A_NONE);
        break;
    case S_TEMP:
        snprintf(title, sizeof title, "Temperature");
        snprintf(v, sizeof v, "%.0f/%.0f", st.et, st.ett); add("Nozzle", v, A_NONE);
        snprintf(v, sizeof v, "%.0f/%.0f", st.bt, st.btt); add("Bed", v, A_NONE);
        if (has_chamber) { snprintf(v, sizeof v, "%.0f", st.ct); add("Chamber", v, A_NONE); }
        add_gcode("Preheat PLA", "220/60", "M104 S220\nM140 S60", NULL);
        add_gcode("Preheat PETG", "250/80", "M104 S250\nM140 S80", NULL);
        { char g[32]; int t = (int)st.ett + 10; if (t < 180) t = 180; if (t > 250) t = 250; snprintf(g, sizeof g, "M104 S%d", t); add_gcode("Nozzle +10", NULL, g, NULL); }
        { char g[32]; int t = (int)st.ett - 10; if (t < 180) t = 0; snprintf(g, sizeof g, "M104 S%d", t); add_gcode("Nozzle -10", NULL, g, NULL); }
        { char g[32]; int t = (int)st.btt + 5; if (t < 40) t = 40; if (t > 100) t = 100; snprintf(g, sizeof g, "M140 S%d", t); add_gcode("Bed +5", NULL, g, NULL); }
        { char g[32]; int t = (int)st.btt - 5; if (t < 40) t = 0; snprintf(g, sizeof g, "M140 S%d", t); add_gcode("Bed -5", NULL, g, NULL); }
        add_gcode("Cool down", NULL, "TURN_OFF_HEATERS", NULL);
        break;
    case S_MOTION:
        snprintf(title, sizeof title, "Motion");
        add("Homed", st.homed[0] ? st.homed : "none", A_NONE);
        add_gcode("Home all", NULL, "G28", NULL);
        if (has_cmd("PARK_FRONT")) add_gcode("Park front", NULL, "PARK_FRONT", NULL);
        if (has_cmd("CLEAN_NOZZLE")) add_gcode("Clean nozzle", NULL, "CLEAN_NOZZLE", "Heat and clean the nozzle?");
        add_gcode("Motors off", NULL, "M84", "Turn the motors off?");
        break;
    case S_LIGHTS:
        snprintf(title, sizeof title, "Lights");
        for (int i = 0; i < nleds; i++) {
            char lb[48], g[128];
            snprintf(lb, sizeof lb, "%c%s light", toupper((unsigned char)led_name[i][0]), led_name[i] + 1);
            int v2 = !st.led_on[i];
            snprintf(g, sizeof g, "SET_LED LED=%s RED=%d GREEN=%d BLUE=%d WHITE=%d", led_name[i], v2, v2, v2, v2);
            add_gcode(lb, st.led_on[i] ? "ON" : "OFF", g, NULL);
        }
        break;
    case S_MACROS:
        snprintf(title, sizeof title, "Macros");
        if (!nmac) add("No macros found", NULL, A_NONE);
        for (int k = 0; k < nmac; k++) {
            char cf[80];
            snprintf(cf, sizeof cf, "Run %.60s?", mac_label[k]);
            add_gcode(mac_label[k], NULL, mac_name[k], cf);
        }
        break;
    case S_LANE: {
        int i = sel_lane;
        snprintf(title, sizeof title, "Lane T%d", i);
        add("Status", lane_status(i), A_NONE);
        if (st.lane[i].prep && !st.lane[i].loaded) {
            char g[48], cf[80];
            if (has_cmd("SWAP_LANE")) snprintf(g, sizeof g, "SWAP_LANE T=%d", i);
            else snprintf(g, sizeof g, "CHANGE_TOOL LANE=%.20s", lane_name(i));
            snprintf(cf, sizeof cf, "Load T%d (%s)?", i, st.lane[i].mat);
            add_gcode("Load into toolhead", NULL, g, cf);
        }
        if (st.lane[i].loaded && has_cmd("TOOL_UNLOAD")) add_gcode("Unload toolhead", NULL, "TOOL_UNLOAD", "Unload the toolhead?");
        Item *m = add_screen("Material", S_MAT);
        scpy(m->value, sizeof m->value, st.lane[i].mat[0] ? st.lane[i].mat : "-");
        Item *c = add_screen("Colour", S_COLOR);
        c->swatch = C_L0 + i;
        scpy(c->value, sizeof c->value, st.lane[i].hex[0] ? st.lane[i].hex : "-");
        break;
    }
    case S_MAT:
        snprintf(title, sizeof title, "T%d material", sel_lane);
        for (int k = 0; k < NMAT; k++) {
            char g[80];
            snprintf(g, sizeof g, "SET_MATERIAL LANE=%.30s MATERIAL=%s", lane_name(sel_lane), MATERIALS[k]);
            Item *it = add_gcode(MATERIALS[k], strcmp(MATERIALS[k], st.lane[sel_lane].mat) ? NULL : "*", g, NULL);
            it->after = S_LANE;
        }
        break;
    case S_COLOR:
        snprintf(title, sizeof title, "T%d colour", sel_lane);
        for (int k = 0; k < NCOLORS; k++) {
            char g[80];
            snprintf(g, sizeof g, "SET_COLOR LANE=%.30s COLOR=%06X", lane_name(sel_lane), (unsigned)COLORS[k].rgb);
            Item *it = add_gcode(COLORS[k].name, NULL, g, NULL);
            it->swatch = C_SW0 + k;
            it->after = S_LANE;
        }
        break;
    case S_CONSOLE: {
        snprintf(title, sizeof title, "Console");
        static int last_n;
        int follow = scroll >= last_n - ROWS_VISIBLE - 1;
        if (!ncon) add("(no messages yet)", NULL, A_NONE);
        for (int i = 0; i < ncon; i++) {
            Item *it = add(con[i], NULL, A_NONE);
            it->plain = con_col[i];
        }
        if (follow) scroll = 9999;
        last_n = nitems;
        break;
    }
    case S_SYS: {
        snprintf(title, sizeof title, "System");
        add("Klipper", st.kstate[0] ? st.kstate : "?", A_NONE);
        char ip[24] = "-";
        struct ifaddrs *ifa, *i;
        if (getifaddrs(&ifa) == 0) {
            for (i = ifa; i; i = i->ifa_next)
                if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strcmp(i->ifa_name, "lo"))
                    inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
            freeifaddrs(ifa);
        }
        add("IP", ip, A_NONE);
        long memavail = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) { char ln[128]; while (fgets(ln, sizeof ln, f)) if (sscanf(ln, "MemAvailable: %ld", &memavail) == 1) break; fclose(f); }
        snprintf(v, sizeof v, "%ld MB", memavail / 1024); add("Free RAM", v, A_NONE);
        double up = 0;
        f = fopen("/proc/uptime", "r");
        if (f) { if (fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
        fmt_dur(up, v, sizeof v); add("Uptime", v, A_NONE);
        Item *it = add("Restart firmware", NULL, A_FWRESTART);
        snprintf(it->confirm, sizeof it->confirm, "Restart Klipper firmware?");
        if (has_cmd("REBOOT_MACHINE")) add_gcode("Reboot printer", NULL, "REBOOT_MACHINE", "Reboot the whole printer?");
        if (access("/etc/init.d/gui-switcher", X_OK) == 0 && access("/usr/bin/grumpyscreen", X_OK) == 0) {
            it = add("Use GrumpyScreen", NULL, A_SHELL);
            snprintf(it->cmd, sizeof it->cmd, "echo grumpy > /etc/klipper/config/.screen-choice; sleep 1; /etc/init.d/gui-switcher restart");
            snprintf(it->confirm, sizeof it->confirm, "Switch to GrumpyScreen?");
        }
        add("Sound", sound_on ? "ON" : "OFF", A_SOUND);
        add("lowtide", VERSION, A_NONE);
        break;
    }
    }
}

/* ---------- Seaside IT mark: drawn procedurally, with a dithered "liquid" shimmer ---------- */
// Geometry from the logo SVG (viewBox 11 12 42 49): a half sun over three rounded bars.
enum { LOGO_SOLID, LOGO_LIQUID, LOGO_FAINT };
#define LOGO_W(s) ((int)(40 * (s) + 0.5))
#define LOGO_H(s) ((int)(47 * (s) + 0.5))
// nx, ny: native top-left; s: native pixels per logo unit; speed scales the flow
// Fast path: each row of the mark is one span (a semicircle chord or a rounded bar), found
// analytically; inside a span the two light waves advance by a constant step per pixel, so
// the shimmer is a pair of table lookups per pixel in 16.16 fixed point.
// val = 0.55 + 0.32*w1 + 0.13*w2 against a 4x4 Bayer threshold, all scaled by 131072.
static void draw_logo(int nx, int ny, double s, double t, int mode, double speed) {
    static const int B4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    static int8_t lut[1024];
    static int lut_ready;
    if (!lut_ready) { for (int i = 0; i < 1024; i++) lut[i] = (int8_t)lrint(127 * sin(i * 2 * M_PI / 1024)); lut_ready = 1; }
    static const double bars[3][3] = {{12, 38, 40}, {18, 46.5, 28}, {25, 55, 14}};
    const double K = 1024.0 / (2 * M_PI) * 65536.0;  // radians -> 16.16 table index
    int H = LOGO_H(s);
    double tt = t * speed;
    int c_hi = mode == LOGO_FAINT ? C_DIM : C_FG, c_lo = mode == LOGO_FAINT ? C_FAINT : C_DIM;
    for (int y = 0; y < H; y++) {
        double v = 13 + (y + 0.5) / s, ua = 0, ub = -1;
        if (v >= 13 && v <= 33) { double dy = v - 33, h2 = 400 - dy * dy; if (h2 > 0) { ua = 32 - sqrt(h2); ub = 32 + sqrt(h2); } }
        for (int i = 0; i < 3 && ub < ua; i++) {
            double dy = v - (bars[i][1] + 2.5);
            if (fabs(dy) <= 2.5) { double half = sqrt(6.25 - dy * dy); ua = bars[i][0] + 2.5 - half; ub = bars[i][0] + bars[i][2] - 2.5 + half; }
        }
        if (ub < ua) continue;
        int x0 = (int)ceil((ua - 12) * s - 0.5), x1 = (int)floor((ub - 12) * s - 0.5);
        if (mode == LOGO_SOLID) { for (int x = x0; x <= x1; x++) pxn(nx + x, ny + y, c_hi); continue; }
        double u0 = 12 + (x0 + 0.5) / s;
        double ph1 = u0 * 0.32 + v * 0.10 + tt * 1.7 + 1.6 * sin(v * 0.21 - tt * 0.6);
        double ph2 = u0 * 0.85 - v * 0.30 - tt * 2.4;
        uint32_t p1 = (uint32_t)(int64_t)(fmod(ph1, 2 * M_PI) * K), p2 = (uint32_t)(int64_t)(fmod(ph2, 2 * M_PI) * K);
        uint32_t d1 = (uint32_t)(int64_t)(0.32 / s * K), d2 = (uint32_t)(int64_t)(0.85 / s * K);
        const int *brow = B4[y & 3];
        for (int x = x0; x <= x1; x++, p1 += d1, p2 += d2) {
            int val = 72090 + 330 * lut[(p1 >> 16) & 1023] + 134 * lut[(p2 >> 16) & 1023];
            pxn(nx + x, ny + y, val > (2 * brow[x & 3] + 1) * 4096 ? c_hi : c_lo);
        }
    }
}

/* ---------- rendering ---------- */
static double last_touch;
static int ever_online;
static int confirm_idx = -1;  // -1 none, 0 = confirm_item pending, -2 = e-stop
static Item confirm_item, pressed_item;
static int pressed_row = -1, pressed_hdr = 0;
static int flash_row = -1;
static double flash_until;

static void draw_header(const char *t) {
    char clk[8];
    time_t tt = time(NULL);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    strftime(clk, sizeof clk, "%H:%M", &tmv);
    int x = 3;
    if (screen != S_HOME) {
        if (pressed_hdr == 1) pill(0, 0, tw(t, 1) + 22, HDR_H - 1, C_FG);
        draw_icon(1, 3, IC_CHEVRON_LEFT, pressed_hdr == 1 ? C_BG : C_FG);
        x = 15;
    }
    text(x, 3, t, pressed_hdr == 1 ? C_BG : C_FG, 1);
    // STOP pill on the right (16 x 7 mm), clock left of it
    pill(VW - 40, 0, 40, HDR_H - 1, pressed_hdr == 2 ? C_DIM : C_RED);
    text(VW - 40 + (40 - tw("STOP", 1)) / 2, 3, "STOP", C_BG, 1);
    text(VW - 40 - 6 - tw(clk, 1), 3, clk, C_DIM, 1);
    hline_dotted(0, VW - 1, HDR_H, C_DIM);
}

#define HIST 116
static float hist_e[HIST], hist_b[HIST];
static int hist_n, hist_i;
static void hist_push(void) {
    hist_e[hist_i] = (float)st.et;
    hist_b[hist_i] = (float)st.bt;
    hist_i = (hist_i + 1) % HIST;
    if (hist_n < HIST) hist_n++;
}
static void draw_graph(int x, int y, int w, int h) {
    float hi = 60;
    for (int i = 0; i < hist_n; i++) { if (hist_e[i] > hi) hi = hist_e[i]; if (hist_b[i] > hi) hi = hist_b[i]; }
    hi = (float)(((int)hi / 50 + 1) * 50);
    for (int k = x; k < x + w; k += 4) px(k, y + h, C_DIM);  // baseline
    char lab[8];
    snprintf(lab, sizeof lab, "%d", (int)hi);
    text(x + w - tw(lab, 0), y - 9, lab, C_DIM, 0);
    int step = w / HIST; if (step < 1) step = 1;
    for (int n = 0; n < hist_n; n++) {
        int idx = (hist_i - hist_n + n + HIST) % HIST;
        int gx = x + n * step;
        int ye = y + h - (int)(hist_e[idx] / hi * h);
        int yb = y + h - (int)(hist_b[idx] / hi * h);
        px(gx, yb, C_DIM); px(gx + 1, yb, C_DIM);
        px(gx, ye, C_FG); px(gx + 1, ye, C_FG); px(gx, ye + 1, C_FG); px(gx + 1, ye + 1, C_FG);
    }
    text(x, y - 9, "nozzle / bed, 2 min", C_DIM, 0);
}

static void draw_splash(double t) {
    draw_logo((NW - LOGO_W(1.7)) / 2, 30, 1.7, t, LOGO_LIQUID, 1.0);
    char dots[8] = "";
    for (int i = 0; i < (int)(t * 2) % 4; i++) strcat(dots, ".");
    char m[32];
    snprintf(m, sizeof m, "waking up%-3s", dots);
    text_c(90, m, C_FG, 1);
    text_c(108, "waiting for Moonraker", C_DIM, 1);
}

#define TH 48
static char meta_file[128];
static uint8_t thumb[TH][TH];
static int thumb_ok, meta_layers;
static double obj_h;

static void load_meta(const char *fname) {
    scpy(meta_file, sizeof meta_file, fname);
    thumb_ok = 0; obj_h = 0; meta_layers = 0;
    if (!fname[0]) return;
    enum { META_CAP = 16384, PNG_CAP = 262144 };
    char *buf AUTOFREE = malloc(META_CAP);
    char enc[400], path[600];
    if (!buf) return;
    urlenc(fname, enc, sizeof enc);
    snprintf(path, sizeof path, "/server/files/metadata?filename=%s", enc);
    if (http("GET", path, buf, META_CAP, 3) <= 0) return;
    const char *r = jget(buf, "result");
    if (!r) return;
    obj_h = jnum(jget(r, "object_height"), 0);
    meta_layers = (int)jnum(jget(r, "layer_count"), 0);
    const char *th = jget(r, "thumbnails");
    if (!th || *th != '[') return;
    char best[256] = "";
    int bw = 0;
    for (const char *q = th + 1; *q && *q != ']';) {  // smallest thumbnail >= 48px, else the largest
        while (*q == ',' || *q == ' ') q++;
        if (*q != '{') break;
        int w = (int)jnum(jget(q, "width"), 0);
        char rp[256];
        jstr(jget(q, "relative_path"), rp, sizeof rp);
        if (rp[0] && ((w >= TH && (bw < TH || w < bw)) || (bw < TH && w > bw))) { bw = w; scpy(best, sizeof best, rp); }
        q = jskip(q);
    }
    if (!best[0]) return;
    char full[400] = "";
    const char *sl = strrchr(fname, '/');
    if (sl) snprintf(full, sizeof full, "%.*s/%s", (int)(sl - fname), fname, best);
    else scpy(full, sizeof full, best);
    urlenc(full, enc, sizeof enc);
    snprintf(path, sizeof path, "/server/files/gcodes/%s", enc);
    unsigned char *png AUTOFREE = malloc(PNG_CAP);
    unsigned char *body = NULL;
    if (!png) return;
    int n = http_bin(path, png, PNG_CAP, &body);
    if (n <= 0) return;
    int w, h, comp;
    unsigned char *img = stbi_load_from_memory(body, n, &w, &h, &comp, 4);
    if (!img) return;
    static const int B4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    int side = w > h ? w : h;
    for (int y = 0; y < TH; y++)
        for (int x = 0; x < TH; x++) {
            int sx = x * side / TH - (side - w) / 2, sy = y * side / TH - (side - h) / 2;
            thumb[y][x] = C_BG;
            if (sx < 0 || sy < 0 || sx >= w || sy >= h) continue;
            const unsigned char *q = img + 4 * (sy * w + sx);
            if (q[3] < 100) continue;
            double lum = (0.3 * q[0] + 0.59 * q[1] + 0.11 * q[2]) / 255.0;
            double v = 0.25 + 0.75 * lum, thr = (B4[y & 3][x & 3] + 0.5) / 16.0;
            thumb[y][x] = v > thr ? C_FG : C_DIM;
        }
    stbi_image_free(img);
    thumb_ok = 1;
}

static void draw_home_printing(double t) {
    int paused = !strcmp(st.pstate, "paused");
    frame(4, 21, TH + 4, TH + 4, C_DIM);
    if (thumb_ok) {
        for (int y = 0; y < TH; y++)
            for (int x = 0; x < TH; x++)
                if (thumb[y][x]) px(6 + x, 23 + y, thumb[y][x]);
    } else {
        draw_icon(6 + TH / 2 - 6, 23 + TH / 2 - 12, IC_PRINTER, C_DIM);
        text(6 + (TH - tw("no image", 0)) / 2, 23 + TH / 2 + 4, "no image", C_DIM, 0);
    }
    text(60, 21, paused ? "PAUSED" : "PRINTING", C_FG, 2);
    char ln[48];
    snprintf(ln, sizeof ln, "E%3.0f/%-3.0f B%3.0f/%-3.0f", st.et, st.ett, st.bt, st.btt);
    text(60, 40, ln, C_FG, 1);
    if (st.layer >= 0 && st.layers > 0) snprintf(ln, sizeof ln, "Layer %d/%d", st.layer, st.layers);
    else if (meta_layers > 0 && obj_h > 0 && st.z >= 0) {
        int est = (int)(st.z / obj_h * meta_layers + 0.5);
        if (est > meta_layers) est = meta_layers;
        snprintf(ln, sizeof ln, "Layer ~%d/%d", est, meta_layers);
    } else if (st.z >= 0) snprintf(ln, sizeof ln, "Z %.2f mm", st.z);
    else ln[0] = 0;
    text(60, 54, ln, C_FG, 1);
    snprintf(ln, sizeof ln, "Speed %.0f%%", st.speed * 100);
    text(60, 69, ln, C_DIM, 0);
    char f[64];
    scpy(f, sizeof f, st.file);
    trunc_to(f, 58);
    text(4, 78, f, C_DIM, 0);
    // a small mark rides along the progress bar
    int cx = (4 + (int)((VW - 8 - 10) * st.progress)) * SCALE;
    draw_logo(cx, 88 * SCALE + (!paused && ((int)(t * 3) % 2) ? -2 : 0), 0.42, t, LOGO_SOLID, 0);
    frame(4, 100, VW - 8, 12, C_FG);
    int w = (int)((VW - 12) * st.progress);
    if (w > 0) fill(6, 102, w, 8, C_FG);
    char pc[8];
    snprintf(pc, sizeof pc, "%.0f%%", st.progress * 100);
    int px0 = (VW - tw(pc, 0)) / 2;
    fill(px0 - 2, 102, tw(pc, 0) + 4, 8, C_BG);
    text(px0, 102, pc, C_FG, 0);
    char a[16], b[16];
    fmt_dur(st.duration, a, sizeof a);
    if (st.progress > 0.01) fmt_dur(st.duration / st.progress - st.duration, b, sizeof b); else scpy(b, sizeof b, "--");
    snprintf(ln, sizeof ln, "%s in  ~%s left", a, b);
    text(4, 115, ln, C_FG, 1);
    text(VW - 4 - tw("tap for menu", 0), 119, "tap for menu", C_DIM, 0);
}

static void draw_saver(double t) {
    double ls = 1.9;
    int W = NW - LOGO_W(ls), H = NH - LOGO_H(ls) - 44;
    double fx = fmod(t * 14.0, 2.0 * W), fy = fmod(t * 9.0, 2.0 * H);
    int nx = (int)(fx < W ? fx : 2 * W - fx), ny = 8 + (int)(fy < H ? fy : 2 * H - fy);
    draw_logo(nx, ny, ls, t, LOGO_FAINT, 0.6);
    int x = nx / SCALE;
    W /= SCALE;
    char clk[8];
    time_t tt = time(NULL);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    strftime(clk, sizeof clk, "%H:%M", &tmv);
    int cxp = (W - x) * (VW - tw(clk, 2)) / (W > 0 ? W : 1);
    text(cxp, VH - 18, clk, C_DIM, 2);
}

static void draw_home(double t) {
    draw_header(title_text);
    int printing = is_printing();
    if (printing && st.online && !strcmp(st.kstate, "ready")) { draw_home_printing(t); return; }

    const char *big;
    if (!st.online) big = "NO LINK";
    else if (!strcmp(st.kstate, "shutdown") || !strcmp(st.kstate, "error")) big = "ERROR";
    else if (strcmp(st.kstate, "ready")) big = "STARTING";
    else if (!strcmp(st.pstate, "printing")) big = "PRINTING";
    else if (!strcmp(st.pstate, "paused")) big = "PAUSED";
    else if (!strcmp(st.pstate, "complete")) big = "DONE";
    else big = "READY";
    int bad = !strcmp(big, "ERROR") || !strcmp(big, "NO LINK");
    text(80, 21, big, bad ? C_RED : C_FG, 2);

    // the mark reacts to the printer: the liquid flows faster when heating or done,
    // goes faint when idle for a while, and blinks on errors
    int mode = LOGO_LIQUID;
    double speed = 0.7;
    if (bad) mode = ((int)(t * 2) % 2) ? LOGO_SOLID : LOGO_FAINT;
    else if (!strcmp(big, "STARTING")) mode = LOGO_FAINT;
    else if (!strcmp(st.pstate, "complete")) speed = 2.2;
    else if (st.ett > 0 || st.btt > 0) speed = 1.6;
    else if (t - last_touch > 120) { mode = LOGO_FAINT; speed = 0.4; }
    draw_logo(16, 44, 2.05, t, mode, speed);
    char ln[48];
    snprintf(ln, sizeof ln, "Nozzle  %3.0f/%-3.0f", st.et, st.ett); text(80, 41, ln, C_FG, 1);
    snprintf(ln, sizeof ln, "Bed     %3.0f/%-3.0f", st.bt, st.btt); text(80, 54, ln, C_FG, 1);
    if (has_chamber) { snprintf(ln, sizeof ln, "Chamber %3.0f", st.ct); text(80, 67, ln, C_DIM, 1); }

    if (bad || !strcmp(big, "STARTING")) {
        char m[200];
        scpy(m, sizeof m, !st.online ? "Moonraker not responding" : st.kmsg[0] ? st.kmsg : "Klipper is starting up...");
        for (int line = 0, off = 0; line < 3 && m[off]; line++) {  // wrap at 38 chars
            char part[60];
            snprintf(part, sizeof part, "%.38s", m + off);
            char *nl = strchr(part, '\n');
            if (nl) *nl = 0;
            text(4, 84 + line * 13, part, C_DIM, 1);
            off += (int)strlen(part) + (nl ? 1 : 0);
        }
    } else if (printing) {
        char f[64];
        scpy(f, sizeof f, st.file);
        trunc_to(f, 38);
        text(4, 84, f, C_FG, 1);
        frame(4, 99, VW - 8, 11, C_FG);
        int w = (int)((VW - 12) * st.progress);
        if (w > 0) fill(6, 101, w, 7, C_FG);
        char pc[8];
        snprintf(pc, sizeof pc, "%.0f%%", st.progress * 100);
        int px0 = (VW - tw(pc, 0)) / 2;
        fill(px0 - 2, 101, tw(pc, 0) + 4, 7, C_BG);
        text(px0, 100, pc, C_FG, 0);
        char a[16], b[16];
        fmt_dur(st.duration, a, sizeof a);
        if (st.progress > 0.01) fmt_dur(st.duration / st.progress - st.duration, b, sizeof b); else snprintf(b, sizeof b, "--");
        snprintf(ln, sizeof ln, "%s in  ~%s left", a, b);
        text(4, 114, ln, C_DIM, 1);
    } else {
        int x = 4;
        for (int i = 0; i < nlanes; i++) {
            if (!st.lane[i].prep) continue;
            char l[24];
            snprintf(l, sizeof l, "T%d %s", i, st.lane[i].mat);
            frame(x, 85, 10, 10, C_DIM);
            fill(x + 1, 86, 8, 8, C_L0 + i);
            x += 14;
            if (st.lane[i].loaded) { pill(x - 3, 83, tw(l, 1) + 6, 15, C_FG); text(x, 84, l, C_BG, 1); }
            else text(x, 84, l, C_FG, 1);
            x += tw(l, 1) + 12;
        }
        if (st.afc_err) text(4, 104, "AFC error - see Filament", C_RED, 1);
        else draw_graph(4, 112, VW - 8, 18);
    }
    text(4 + tw(title_text, 1) + 8, 5, "tap anywhere for menu", C_DIM, 0);
}

static void draw_tiles(void) {  // main menu: 2 x 4 tiles, 47 x 11.5 mm each
    draw_header(title);
    for (int i = 0; i < nitems && i < 8; i++) {
        Item *it = &items[i];
        int x = 2 + (i % 2) * (VW / 2), y = LIST_Y + (i / 2) * TILE_H, w = VW / 2 - 4, h = TILE_H - 3;
        int inv = i == pressed_row || (i == flash_row && now_s() < flash_until);
        if (inv) pill(x, y, w, h, C_FG);
        else frame(x, y, w, h, C_FAINT);
        int fg = inv ? C_BG : C_FG;
        if (it->icon) draw_icon(x + 6, y + (h - 12) / 2, it->icon, fg);
        char lb[64];
        scpy(lb, sizeof lb, it->label);
        trunc_to(lb, (w - 26) / CW);
        text(x + 24, y + (h - 12) / 2, lb, fg, 1);
    }
}

static void draw_list(void) {
    if (screen == S_MENU) { draw_tiles(); return; }
    draw_header(title);
    int maxs = nitems - ROWS_VISIBLE;
    if (scroll > maxs) scroll = maxs;
    if (scroll < 0) scroll = 0;
    for (int r = 0; r < ROWS_VISIBLE && r + scroll < nitems; r++) {
        Item *it = &items[r + scroll];
        int y = LIST_Y + r * ROW_H;
        int inv = ((r + scroll) == pressed_row || ((r + scroll) == flash_row && now_s() < flash_until)) && it->action != A_NONE;
        int fg = inv ? C_BG : it->plain ? it->plain : (it->action == A_NONE ? C_DIM : C_FG);
        if (inv) pill(1, y + 1, VW - 8, ROW_H - 2, C_FG);
        else if (r > 0) for (int k = 6; k < VW - 8; k += 3) px(k, y, C_FAINT);  // hairline divider
        int lx = 6;
        if (it->icon) { draw_icon(5, y + 5, it->icon, fg); lx = 22; }
        if (it->swatch >= 0) {
            frame(lx, y + 6, 10, 10, inv ? C_BG : C_DIM);
            fill(lx + 1, y + 7, 8, 8, it->swatch);
            lx += 14;
        }
        char lb[64];
        scpy(lb, sizeof lb, it->label);
        int room = (VW - 10 - lx) / CW;
        int maxch = it->value[0] ? room - (int)strlen(it->value) - 1 : room;
        trunc_to(lb, maxch);
        text(lx, y + 5, lb, fg, 1);
        if (it->value[0]) {
            int vfg = inv ? C_BG : (it->action == A_NONE ? C_FG : C_DIM);
            if (!strcmp(it->value, ">")) draw_icon(VW - 20, y + 5, IC_CHEVRON_RIGHT, vfg);
            else text(VW - 10 - tw(it->value, 1), y + 5, it->value, vfg, 1);
        }
    }
    if (nitems > ROWS_VISIBLE) {  // scrollbar: dotted track + solid thumb
        int top = LIST_Y, h = VH - LIST_Y - 1;
        for (int y = top; y < top + h; y += 2) px(VW - 3, y, C_DIM);
        int th = h * ROWS_VISIBLE / nitems; if (th < 6) th = 6;
        int ty = top + (h - th) * scroll / (maxs > 0 ? maxs : 1);
        fill(VW - 4, ty, 3, th, C_FG);
    }
}

static void draw_confirm(void) {
    const char *msg = confirm_idx == -2 ? "EMERGENCY STOP?" : confirm_item.confirm;
    int bx = 14, by = 28, bw = VW - 28, bh = 84;
    fill(bx, by, bw, bh, C_BG);
    frame(bx, by, bw, bh, C_FG);
    frame(bx + 2, by + 2, bw - 4, bh - 4, C_DIM);
    char line1[52], line2[52] = "";
    snprintf(line1, sizeof line1, "%.32s", msg);
    if (strlen(msg) > 32) {  // break at last space
        char *sp = strrchr(line1, ' ');
        if (sp) { *sp = 0; snprintf(line2, sizeof line2, "%.32s", msg + (sp - line1) + 1); }
        else snprintf(line2, sizeof line2, "%.32s", msg + 32);
    }
    text_c(by + 10, line1, confirm_idx == -2 ? C_RED : C_FG, 1);
    if (line2[0]) text_c(by + 25, line2, C_FG, 1);
    pill(bx + 8, by + bh - 28, 88, 20, C_DIM);
    text(bx + 8 + (88 - tw("Cancel", 1)) / 2, by + bh - 24, "Cancel", C_BG, 1);
    pill(bx + bw - 96, by + bh - 28, 88, 20, confirm_idx == -2 ? C_RED : C_FG);
    text(bx + bw - 96 + (88 - tw("OK", 1)) / 2, by + bh - 24, "OK", C_BG, 1);
}

static void draw_toast(void) {
    if (now_s() > toast_until) return;
    char t[60];
    scpy(t, sizeof t, toast_txt);
    trunc_to(t, 36);
    int w = tw(t, 1) + 10;
    int x = (VW - w) / 2;
    pill(x, VH - 18, w, 17, C_FG);
    text(x + 5, VH - 15, t, C_BG, 1);
}

/* ---------- actions ---------- */
static void go(int scr) {
    screen = scr; scroll = 0; pressed_row = -1; flash_row = -1;
    if (scr == S_FILES) load_files();
    if (scr == S_CONSOLE) { load_console(); scroll = 9999; }
}
static void back(void) {
    if (screen == S_MENU) go(S_HOME);
    else if (screen == S_LANE) go(S_FIL);
    else if (screen == S_MAT || screen == S_COLOR) go(S_LANE);
    else if (screen == S_FILES && is_printing()) go(S_MENU);
    else if (screen != S_HOME) go(S_MENU);
}
static void run_item(Item *it) {
    switch (it->action) {
    case A_SCREEN: go(it->arg); break;
    case A_GCODE: gcode(it->cmd); break;
    case A_PRINTFILE: {
        char enc[400], path[512];
        urlenc(files[it->arg], enc, sizeof enc);
        snprintf(path, sizeof path, "/printer/print/start?filename=%s", enc);
        fire("POST", path);
        toast("Starting print");
        go(S_HOME);
        break;
    }
    case A_SHELL: shell_detached(it->cmd); toast("Switching..."); break;
    case A_FWRESTART: fire("POST", "/printer/firmware_restart"); toast("Restarting firmware"); break;
    case A_LANE: sel_lane = it->arg; go(S_LANE); break;
    case A_SOUND: {
        sound_on = !sound_on;
        FILE *f = fopen(SOUND_FILE, "w");
        if (f) { fputs(sound_on ? "on\n" : "off\n", f); fclose(f); }
        if (sound_on) gcode_quiet(has_cmd("BEEP_SUCCESS") ? "BEEP_SUCCESS" : "M300 S2000 P120");
        toast(sound_on ? "Sound on" : "Sound off");
        break;
    }
    }
    if (it->after) go(it->after);
}

/* ---------- touch ---------- */
static int tfd = -1, tx_max = 0, ty_max = 0;
static int cur_x, cur_y, down_x, down_y, touching, dragging, scroll0;

static int map_x(int x) { return tx_max > 0 ? x * fb_w / (tx_max + 1) : x; }
static int map_y(int y) { return ty_max > 0 ? y * fb_h / (ty_max + 1) : y; }

static void touch_open(void) {
    const char *dev = getenv("LOWTIDE_TOUCH");
    tfd = open(dev ? dev : "/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (tfd < 0) return;
    struct input_absinfo ai;
    if (ioctl(tfd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0 && ai.maximum > 0) tx_max = ai.maximum;
    else if (ioctl(tfd, EVIOCGABS(ABS_X), &ai) == 0) tx_max = ai.maximum;
    if (ioctl(tfd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0 && ai.maximum > 0) ty_max = ai.maximum;
    else if (ioctl(tfd, EVIOCGABS(ABS_Y), &ai) == 0) ty_max = ai.maximum;
    // Only rescale when the panel reports a range different from the screen.
    if (tx_max == fb_w - 1 || tx_max == fb_w) tx_max = 0;
    if (ty_max == fb_h - 1 || ty_max == fb_h) ty_max = 0;
    fprintf(stderr, "touch range %d x %d\n", tx_max, ty_max);
}

static int asleep, saver, brightness = 100;
static double saver_after = SAVER_AFTER, off_after = OFF_AFTER;

static void set_brightness(int b) {
    char cmd[64];
    snprintf(cmd, sizeof cmd, "brightness %d >/dev/null 2>&1", b);
    shell_detached(cmd);
}

static int hit_header(int vx, int vy) {
    if (vy > HDR_H + 2) return 0;
    if (vx >= VW - 46) return 2;
    if (screen != S_HOME && vx < 120) return 1;
    return 0;
}

static void on_down(int x, int y) {
    last_touch = now_s();
    if (asleep || saver) return;
    down_x = x; down_y = y; dragging = 0; scroll0 = scroll;
    int vx = x / SCALE, vy = y / SCALE;
    pressed_row = -1; pressed_hdr = 0;
    if (confirm_idx != -1) return;
    pressed_hdr = hit_header(vx, vy);
    if (!pressed_hdr && screen == S_MENU && vy >= LIST_Y) {
        int r = ((vy - LIST_Y) / TILE_H) * 2 + (vx >= VW / 2);
        if (r < nitems) { pressed_row = r; pressed_item = items[r]; }
    } else if (!pressed_hdr && screen != S_HOME && vy >= LIST_Y) {
        int r = (vy - LIST_Y) / ROW_H + scroll;
        if (r < nitems) { pressed_row = r; pressed_item = items[r]; }
    }
}
static void on_move(int x, int y) {
    (void)x;
    if (asleep || confirm_idx != -1 || screen == S_HOME || screen == S_MENU) return;
    int dy = y - down_y;
    if (!dragging && abs(dy) > 14) { dragging = 1; pressed_row = -1; pressed_hdr = 0; }
    if (dragging) scroll = scroll0 - dy / (ROW_H * SCALE);
}
static void on_up(int x, int y) {
    (void)x; (void)y;
    if (asleep) { asleep = 0; force_blit = 1; set_brightness(brightness); return; }
    if (saver) { saver = 0; force_blit = 1; return; }
    int vx = down_x / SCALE, vy = down_y / SCALE;
    int hdr = pressed_hdr, row = pressed_row;
    pressed_row = -1; pressed_hdr = 0;
    if (dragging) return;
    if (confirm_idx != -1) {  // dialog buttons
        int bx = 14, by = 28, bw = VW - 28, bh = 84;
        if (vy >= by + bh - 32 && vy <= by + bh + 6) {
            if (vx >= bx + bw - 100 && vx <= bx + bw + 6) {
                if (confirm_idx == -2) { fire("POST", "/printer/emergency_stop"); toast("EMERGENCY STOP"); }
                else run_item(&confirm_item);
                confirm_idx = -1;
            } else if (vx >= bx - 6 && vx <= bx + 100) confirm_idx = -1;
        }
        return;
    }
    if (hdr == 2) { confirm_idx = -2; return; }
    if (hdr == 1) { back(); return; }
    if (screen == S_HOME) { go(S_MENU); return; }
    if (row >= 0 && pressed_item.action != A_NONE) {
        if (pressed_item.confirm[0]) { confirm_item = pressed_item; confirm_idx = 0; }
        else { flash_row = row; flash_until = now_s() + 0.2; run_item(&pressed_item); }
    }
}

static void read_touch(void) {
    struct input_event ev[32];
    ssize_t n;
    static int pend_down, pend_up;
    while ((n = read(tfd, ev, sizeof ev)) > 0) {
        for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
            struct input_event *e = &ev[i];
            if (e->type == EV_ABS) {
                if (e->code == ABS_MT_POSITION_X || e->code == ABS_X) cur_x = map_x(e->value);
                else if (e->code == ABS_MT_POSITION_Y || e->code == ABS_Y) cur_y = map_y(e->value);
                else if (e->code == ABS_MT_TRACKING_ID) { if (e->value < 0) pend_up = 1; else pend_down = 1; }
            } else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
                if (e->value) pend_down = 1; else pend_up = 1;
            } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
                if (pend_down && !touching) { touching = 1; on_down(cur_x, cur_y); }
                else if (touching && !pend_up) on_move(cur_x, cur_y);
                if (pend_up && touching) { touching = 0; on_up(cur_x, cur_y); }
                pend_down = pend_up = 0;
            }
        }
    }
}

static void read_brightness(void) {
    FILE *f = fopen("/etc/klipper/config/cosmos.conf", "r");
    if (!f) return;
    char ln[256];
    while (fgets(ln, sizeof ln, f)) {
        int b;
        if (sscanf(ln, " screen_brightness = %d", &b) == 1 && b > 0 && b <= 100) brightness = b;
    }
    fclose(f);
}

static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

static int inject_tap(int argc, char **argv);

// --bench: time the render path on the real framebuffer (run with the UI stopped).
static int bench(void) {
    if (fb_open() < 0) { fprintf(stderr, "framebuffer open failed\n"); return 1; }
    for (int k = 0; k < NCOLORS; k++) PAL[C_SW0 + k] = 0xFF000000u | COLORS[k].rgb;
    poll_state();
    if (!strcmp(st.kstate, "ready")) { discover(); poll_state(); }
    ever_online = 1;
    last_touch = now_s();
    const int N = 150;
    double t0 = now_s();
    for (int i = 0; i < N; i++) { memset(cv, 0, sizeof cv); draw_home(t0 + i * 0.2); }
    double render = (now_s() - t0) / N;
    t0 = now_s();
    for (int i = 0; i < N; i++) { memset(cv, 0, sizeof cv); draw_home(t0 + i * 0.2); force_blit = 1; blit(); }
    double full = (now_s() - t0) / N;
    t0 = now_s();
    for (int i = 0; i < N; i++) { memset(cv, 0, sizeof cv); draw_home(t0 + i * 0.2); blit(); }
    double diff = (now_s() - t0) / N;
    screen = S_MENU;
    t0 = now_s();
    for (int i = 0; i < N; i++) { memset(cv, 0, sizeof cv); build(); draw_list(); force_blit = 1; blit(); }
    double menu = (now_s() - t0) / N;
    printf("{\"render_ms\": %.2f, \"full_frame_ms\": %.2f, \"anim_frame_ms\": %.2f, \"menu_frame_ms\": %.2f, "
           "\"fps_full\": %.1f, \"fps_anim\": %.1f}\n", render * 1e3, full * 1e3, diff * 1e3, menu * 1e3, 1 / full, 1 / diff);
    memset(cv, 0, sizeof cv);
    force_blit = 1;
    blit();
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--version")) { printf("lowtide %s\n", VERSION); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "--bench")) return bench();
    if (argc >= 2) return inject_tap(argc, argv);
    if (getenv("LOWTIDE_TITLE") && *getenv("LOWTIDE_TITLE")) title_text = getenv("LOWTIDE_TITLE");
    if (!getenv("TZ")) setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0", 1);
    tzset();
    signal(SIGCHLD, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);
    if (fb_open() < 0) { fprintf(stderr, "framebuffer open failed\n"); return 1; }
    touch_open();
    read_brightness();
    memset(cv, 0, sizeof cv);  // first frame right away, before any network round-trip
    draw_splash(now_s());
    blit();
    discover();
    if (getenv("LOWTIDE_SAVER")) saver_after = atof(getenv("LOWTIDE_SAVER"));  // dev overrides
    if (getenv("LOWTIDE_OFF")) off_after = atof(getenv("LOWTIDE_OFF"));
    for (int k = 0; k < NCOLORS; k++) PAL[C_SW0 + k] = 0xFF000000u | COLORS[k].rgb;
    {
        FILE *f = fopen(SOUND_FILE, "r");
        if (f) { char v[8] = ""; if (fgets(v, sizeof v, f) && !strncmp(v, "off", 3)) sound_on = 0; fclose(f); }
    }
    last_touch = now_s();
    double next_poll = 0, next_draw = 0;
    struct stat msg_st;
    time_t msg_mtime = 0;
    while (!quit) {
        double t = now_s();
        if (t >= next_poll) {
            char prev_p[24], prev_k[24];
            scpy(prev_p, sizeof prev_p, st.pstate);
            scpy(prev_k, sizeof prev_k, st.kstate);
            poll_state();
            if (!strcmp(st.kstate, "ready") && strcmp(prev_k, "ready")) { discover(); poll_state(); }
            if (st.online && st.kstate[0]) ever_online = 1;
            hist_push();
            if (screen == S_CONSOLE) load_console();
            if (strcmp(st.file, meta_file)) load_meta(st.file);
            if (sound_on && !strcmp(prev_p, "printing")) {
                if (!strcmp(st.pstate, "complete")) gcode_quiet(has_cmd("BEEP_SUCCESS") ? "BEEP_SUCCESS" : "M300 S2000 P120");
                else if (!strcmp(st.pstate, "error")) gcode_quiet("M300 S600 P250\nG4 P120\nM300 S400 P400");
            }
            if ((asleep || saver) && strcmp(prev_p, st.pstate) &&
                (!strcmp(st.pstate, "complete") || !strcmp(st.pstate, "error") || !strcmp(st.pstate, "paused"))) {
                if (asleep) set_brightness(brightness);
                asleep = 0; saver = 0; last_touch = t; force_blit = 1;
            }
            next_poll = t + 1.0;
            if (stat(MSG_FILE, &msg_st) == 0 && msg_st.st_mtime != msg_mtime) {
                msg_mtime = msg_st.st_mtime;
                FILE *f = fopen(MSG_FILE, "r");
                if (f) { char m[160] = ""; if (fgets(m, sizeof m, f)) toast("! %s", m); fclose(f); unlink(MSG_FILE); }
            }
        }
        if (saver && is_printing()) { saver = 0; force_blit = 1; }
        if (!asleep && !saver && t - last_touch > saver_after && !is_printing() && confirm_idx == -1) {
            saver = 1;
            go(S_HOME);
        }
        if (saver && t - last_touch > off_after) {
            saver = 0;
            asleep = 1;
            memset(cv, 0, sizeof cv);
            force_blit = 1;
            blit();
            set_brightness(0);
            go(S_HOME);
        }
        if (!asleep && t >= next_draw) {
            memset(cv, 0, sizeof cv);
            if (!ever_online) draw_splash(t);
            else if (saver) draw_saver(t);
            else if (screen == S_HOME) draw_home(t);
            else { build(); draw_list(); }
            if (confirm_idx != -1) draw_confirm();
            draw_toast();
            blit();
            next_draw = t + ((screen == S_HOME || saver || now_s() < flash_until) ? 0.2 : 0.5);
        }
        struct pollfd pfd = {tfd, POLLIN, 0};
        int r = poll(&pfd, tfd >= 0 ? 1 : 0, 50);
        if (r > 0 && (pfd.revents & POLLIN)) { read_touch(); next_draw = 0; }
    }
    memset(cv, 0, sizeof cv);  // leave a black screen behind
    force_blit = 1;
    blit();
    return 0;
}

/* ---------- test helper: inject touches into the panel's evdev node ---------- */
static void emit(int fd, int type, int code, int value) {
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = (unsigned short)type;
    e.code = (unsigned short)code;
    e.value = value;
    if (write(fd, &e, sizeof e) != (ssize_t)sizeof e) perror("write");
}
static void press(int fd, int x, int y, int id) {
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, id);
    emit(fd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(fd, EV_ABS, ABS_MT_POSITION_Y, y);
    emit(fd, EV_KEY, BTN_TOUCH, 1);
    emit(fd, EV_ABS, ABS_X, x);
    emit(fd, EV_ABS, ABS_Y, y);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}
static void release(int fd) {
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    emit(fd, EV_KEY, BTN_TOUCH, 0);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}
static int inject_tap(int argc, char **argv) {
    const char *dev = getenv("LOWTIDE_TOUCH");
    int fd = open(dev ? dev : "/dev/input/event0", O_WRONLY);
    if (fd < 0) { perror("open touch"); return 1; }
    int id = 100 + getpid() % 1000;
    if (!strcmp(argv[1], "tap") && argc == 4) {
        press(fd, atoi(argv[2]), atoi(argv[3]), id);
        usleep(80000);
        release(fd);
    } else if (!strcmp(argv[1], "swipe") && argc == 5) {
        int x = atoi(argv[2]), y1 = atoi(argv[3]), y2 = atoi(argv[4]);
        press(fd, x, y1, id);
        for (int i = 1; i <= 10; i++) {
            int y = y1 + (y2 - y1) * i / 10;
            usleep(20000);
            emit(fd, EV_ABS, ABS_MT_POSITION_Y, y);
            emit(fd, EV_ABS, ABS_Y, y);
            emit(fd, EV_SYN, SYN_REPORT, 0);
        }
        usleep(40000);
        release(fd);
    } else {
        fprintf(stderr, "usage: lowtide tap X Y | lowtide swipe X Y1 Y2   (screen pixels, 480x272)\n");
        close(fd);
        return 2;
    }
    close(fd);
    return 0;
}
