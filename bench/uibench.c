// uibench - measure any framebuffer touchscreen UI from the outside, the same way for every UI.
//
//   uibench latency X1 Y1 X2 Y2 N   tap (X1,Y1), wait for the screen to change, tap (X2,Y2),
//                                   wait again; N rounds. Prints each latency in ms.
//   uibench usage PID SECONDS       resident memory and CPU use of PID over SECONDS.
//   uibench startup SECONDS CMD     blank the screen, run CMD (which starts the UI), report
//                                   the time until the first frame appears.
//
// Coordinates are screen pixels. Latency is measured from the touch release (UIs act on
// release) to the first changed frame in /dev/fb0.

#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int fb = -1, fb_line, fb_h;
static uint32_t *row;

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int fb_open(void) {
    fb = open("/dev/fb0", O_RDWR);
    if (fb < 0) return -1;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(fb, FBIOGET_VSCREENINFO, &v) || ioctl(fb, FBIOGET_FSCREENINFO, &f)) return -1;
    fb_line = (int)f.line_length;
    fb_h = (int)v.yres;
    row = malloc((size_t)fb_line);
    return row ? 0 : -1;
}

// FNV-1a over every 2nd row: cheap enough to poll every few ms, catches any real redraw.
static uint32_t fb_hash(int *nonblack) {
    uint32_t h = 2166136261u;
    int nb = 0;
    for (int y = 0; y < fb_h; y += 2) {
        if (pread(fb, row, (size_t)fb_line, (off_t)y * fb_line) != fb_line) break;
        for (int x = 0; x < fb_line / 4; x++) {
            uint32_t p = row[x] & 0x00FFFFFF;
            h = (h ^ p) * 16777619u;
            if (p) nb = 1;
        }
    }
    if (nonblack) *nonblack = nb;
    return h;
}

static void emit(int fd, int type, int code, int value) {
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = (unsigned short)type;
    e.code = (unsigned short)code;
    e.value = value;
    if (write(fd, &e, sizeof e) != (ssize_t)sizeof e) perror("write");
}

static double tap(int x, int y) {  // returns the time of the release
    int fd = open("/dev/input/event0", O_WRONLY);
    if (fd < 0) { perror("touch"); exit(1); }
    static int id = 500;
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, id++);
    emit(fd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(fd, EV_ABS, ABS_MT_POSITION_Y, y);
    emit(fd, EV_KEY, BTN_TOUCH, 1);
    emit(fd, EV_ABS, ABS_X, x);
    emit(fd, EV_ABS, ABS_Y, y);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    usleep(70000);
    emit(fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    emit(fd, EV_KEY, BTN_TOUCH, 0);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    double t = now_ms();
    close(fd);
    return t;
}

// Wait for the screen to differ from `before`; returns elapsed ms or -1 after timeout_ms.
static double wait_change(uint32_t before, double t0, double timeout_ms) {
    while (now_ms() - t0 < timeout_ms) {
        if (fb_hash(NULL) != before) return now_ms() - t0;
        usleep(1000);
    }
    return -1;
}

static void settle(double quiet_ms) {  // wait until the screen stops changing
    uint32_t h = fb_hash(NULL);
    double last = now_ms();
    while (now_ms() - last < quiet_ms) {
        usleep(20000);
        uint32_t h2 = fb_hash(NULL);
        if (h2 != h) { h = h2; last = now_ms(); }
    }
}

static int latency(int x1, int y1, int x2, int y2, int n) {
    printf("[");
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < 2; k++) {
            settle(300);
            uint32_t before = fb_hash(NULL);
            double t0 = tap(k ? x2 : x1, k ? y2 : y1);
            double ms = wait_change(before, t0, 3000);
            printf("%s%.1f", (i || k) ? ", " : "", ms);
            fflush(stdout);
        }
    }
    printf("]\n");
    return 0;
}

static long status_kb(int pid, const char *key) {
    char p[64], ln[256];
    snprintf(p, sizeof p, "/proc/%d/status", pid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    long v = -1;
    size_t kl = strlen(key);
    while (fgets(ln, sizeof ln, f))
        if (!strncmp(ln, key, kl)) { v = atol(ln + kl + 1); break; }
    fclose(f);
    return v;
}

static long cpu_ticks(int pid) {
    char p[64], buf[1024];
    snprintf(p, sizeof p, "/proc/%d/stat", pid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *s = strrchr(buf, ')');  // fields after the command name
    if (!s) return -1;
    long ut = 0, st = 0;
    int field = 2;
    for (char *t = strtok(s + 2, " "); t; t = strtok(NULL, " ")) {
        field++;
        if (field == 14) ut = atol(t);
        if (field == 15) { st = atol(t); break; }
    }
    return ut + st;
}

static int usage(int pid, int secs) {
    long t0 = cpu_ticks(pid);
    double w0 = now_ms();
    long rss_max = 0, anon_max = 0, file_max = 0, shm_max = 0;
    for (int i = 0; i < secs; i++) {
        long r = status_kb(pid, "VmRSS"), a = status_kb(pid, "RssAnon"), f = status_kb(pid, "RssFile"), s = status_kb(pid, "RssShmem");
        if (r > rss_max) rss_max = r;
        if (a > anon_max) anon_max = a;
        if (f > file_max) file_max = f;
        if (s > shm_max) shm_max = s;
        sleep(1);
    }
    long t1 = cpu_ticks(pid);
    double secs_real = (now_ms() - w0) / 1e3;
    double cpu = 100.0 * (double)(t1 - t0) / sysconf(_SC_CLK_TCK) / secs_real;
    printf("{\"rss_kb\": %ld, \"anon_kb\": %ld, \"file_kb\": %ld, \"fb_shmem_kb\": %ld, \"cpu_pct\": %.2f}\n",
           rss_max, anon_max, file_max, shm_max, cpu);
    return 0;
}

static int startup(int secs, const char *cmd) {
    // black screen, then start the UI and time the first non-black frame
    memset(row, 0, (size_t)fb_line);
    for (int y = 0; y < fb_h; y++) if (pwrite(fb, row, (size_t)fb_line, (off_t)y * fb_line) != fb_line) break;
    double t0 = now_ms();
    if (system(cmd) != 0) fprintf(stderr, "warning: command returned non-zero\n");
    int nb = 0;
    while (now_ms() - t0 < secs * 1e3) {
        fb_hash(&nb);
        if (nb) { printf("%.0f\n", now_ms() - t0); return 0; }
        usleep(5000);
    }
    printf("-1\n");
    return 1;
}

int main(int argc, char **argv) {
    if (fb_open() < 0) { perror("fb"); return 1; }
    if (argc == 7 && !strcmp(argv[1], "latency")) return latency(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), atoi(argv[6]));
    if (argc == 4 && !strcmp(argv[1], "usage")) return usage(atoi(argv[2]), atoi(argv[3]));
    if (argc == 4 && !strcmp(argv[1], "startup")) return startup(atoi(argv[2]), argv[3]);
    fprintf(stderr, "usage: uibench latency X1 Y1 X2 Y2 N | usage PID SECONDS | startup SECONDS CMD\n");
    return 2;
}
