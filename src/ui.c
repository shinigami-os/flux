#define _XOPEN_SOURCE 700

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/ui.h"

#define LOG_DIR "/var/log/flux"
#define LOGS_KEPT 20
#define FRAME_MS 100
#define SAMPLES 24 // of the download speed, one every 250 ms

static struct {
    int open;    // between begin and end
    int live;    // drawing; stdout and stderr are the log then, when there is one
    int keep_log;
    int term;    // the terminal, whatever stdout is meanwhile
    int old_out, old_err, log;
    char log_path[128];
    long log_start; // after its header
    struct termios tty;
    int have_tty;
    struct sigaction old_int, old_term, old_hup;

    char what[64];
    int total, at;
    char name[FLUX_MAX_NAME_LEN], version[72];
    unsigned char failed[FLUX_MAX_INSTALL_QUEUE];
    double phase_start;
    char last_ok[256], last_error[256];

    int transfer; // a download is on: shown instead of the item
    int done, count, row_count;
    double got, size;
    flux_ui_row_t rows[FLUX_UI_ROWS];
    double sample_time[SAMPLES], sample_got[SAMPLES];
    int sample_count;
} ui = {.term = -1, .old_out = -1, .old_err = -1, .log = -1};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;

// --- text ---------------------------------------------------------------------------------------------------------

void flux_format_bytes(double bytes, char *out, size_t outlen) {
    static const char *units[] = {"B", "KB", "MB", "GB"};
    int u = 0;
    while (bytes >= 1024.0 && u < 3) { bytes /= 1024.0; u++; }
    snprintf(out, outlen, u == 0 ? "%.0f %s" : "%.1f %s", bytes, units[u]);
}

void flux_format_seconds(double seconds, char *out, size_t outlen) {
    long s = seconds > 0 ? (long)(seconds + 0.5) : 0;
    if (s < 60) snprintf(out, outlen, "%ld s", s);
    else if (s < 3600) snprintf(out, outlen, "%ld min %02ld s", s / 60, s % 60);
    else snprintf(out, outlen, "%ld h %02ld min", s / 3600, s / 60 % 60);
}

// one frame: text appended with the column it reaches, cut at the width of the terminal
typedef struct {
    char text[16384];
    size_t len;
    int col, width;
} frame_t;

static void put_raw(frame_t *f, const char *s) {
    size_t n = strlen(s);
    if (f->len + n >= sizeof(f->text)) return;
    memcpy(f->text + f->len, s, n);
    f->len += n;
}

static int columns(const char *s) {
    int n = 0;
    for (; *s; s++)
        if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

static void put(frame_t *f, const char *color, const char *s, int max) {
    int room = f->width - f->col;
    if (max > 0 && max < room) room = max;
    if (room <= 0) return;
    put_raw(f, color);
    int n = 0;
    for (; *s && f->len + 8 < sizeof(f->text); s++) {
        if (((unsigned char)*s & 0xC0) != 0x80 && ++n > room) { n--; break; }
        f->text[f->len++] = *s;
    }
    f->col += n;
    if (color[0]) put_raw(f, FLUX_RESET);
}

static void put_spaces(frame_t *f, int n) {
    while (n-- > 0 && f->col < f->width && f->len + 8 < sizeof(f->text)) { f->text[f->len++] = ' '; f->col++; }
}

static void next_line(frame_t *f) {
    put_raw(f, "\033[K\r\n");
    f->col = 0;
}

static int use_color(void) {
    static int color = -1;
    if (color < 0) color = getenv("NO_COLOR") == NULL;
    return color;
}
#define C(c) (use_color() ? (c) : "")

// --- the line -----------------------------------------------------------------------------------------------------

// The console's own font has no heavy line: there the color alone tells the two parts apart (and '=' without colors)
static void line_glyphs(const char **thin, const char **thick, const char **half) {
    static int console = -1;
    if (console < 0) {
        const char *term = getenv("TERM");
        console = term && strcmp(term, "linux") == 0;
    }
    *thin = "\xe2\x94\x80";                                           // ─
    *thick = !console ? "\xe2\x94\x81" : use_color() ? *thin : "=";   // ━
    *half = !console ? "\xe2\x95\xbe" : *thin;                        // ╾
}

// `done` 0..1 of the width in the accent, or below 0 a short part that runs along
static void put_line(frame_t *f, double done, int width) {
    const char *thin, *thick, *half;
    line_glyphs(&thin, &thick, &half);
    int from = 0, to = (int)(done * width * 2), run = width / 6 + 4;
    if (done < 0) {
        double t = flux_now_seconds() - ui.phase_start;
        from = (int)(t * width / 2.5) % (width + run) - run;
        to = (from + run) * 2;
        if (from < 0) from = 0;
    }
    if (to > width * 2) to = width * 2;

    const char *color = "";
    for (int i = 0; i < width; i++) {
        int lit = i >= from && i * 2 + 1 < to, halfway = i >= from && i * 2 + 1 == to;
        int red = 0;
        if (lit && !ui.transfer && ui.total > 0)
            for (int k = i * ui.total / width; k <= ((i + 1) * ui.total - 1) / width && k < FLUX_MAX_INSTALL_QUEUE; k++)
                red |= ui.failed[k];
        const char *want = red ? C(flux_line_red()) : lit || halfway ? C(FLUX_ACCENT) : C(FLUX_GREY);
        if (want != color) { put_raw(f, want); color = want; }
        put_raw(f, lit ? thick : halfway ? half : thin);
    }
    put_raw(f, C(FLUX_RESET));
    f->col += width;
}

// --- the log ------------------------------------------------------------------------------------------------------

static int newest_first(const struct dirent **a, const struct dirent **b) {
    return strcmp((*b)->d_name, (*a)->d_name);
}

static int is_log(const struct dirent *e) {
    size_t n = strlen(e->d_name);
    return n > 4 && strcmp(e->d_name + n - 4, ".log") == 0;
}

static int open_log(const char *command) {
    mkdir("/var/log", 0755);
    mkdir(LOG_DIR, 0755);
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", localtime(&now));
    snprintf(ui.log_path, sizeof(ui.log_path), LOG_DIR "/%s-%s.log", stamp, command);
    int fd = open(ui.log_path, O_RDWR | O_CREAT | O_EXCL | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) { ui.log_path[0] = '\0'; return -1; }
    ui.log_start = dprintf(fd, "flux %s %s, %s\n", FLUX_VERSION, command, stamp);

    struct dirent **names;
    int n = scandir(LOG_DIR, &names, is_log, newest_first);
    for (int i = 0; i < n; i++) {
        char path[300];
        snprintf(path, sizeof(path), LOG_DIR "/%s", names[i]->d_name);
        if (i >= LOGS_KEPT) unlink(path);
        free(names[i]);
    }
    if (n >= 0) free(names);
    return fd;
}

// what a terminal would show of a line of output: the part after the last \r, without color codes and control characters
static void clean_line(const char *s, size_t len, char *out, size_t outlen) {
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < outlen; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r') { if (i + 1 < len) n = 0; }
        else if (c == 0x1b) {
            if (i + 1 < len && s[i + 1] == '[')
                for (i += 2; i < len && !(s[i] >= '@' && s[i] <= '~'); i++) {}
            else i++;
        }
        else if (c == '\t') out[n++] = ' ';
        else if (c >= ' ' && c != 0x7f) out[n++] = (char)c;
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = '\0';
}

static void last_log_line(char *out, size_t outlen) {
    out[0] = '\0';
    struct stat st;
    char buf[1024];
    if (ui.log < 0 || fstat(ui.log, &st) != 0) return;
    off_t from = st.st_size > (off_t)sizeof(buf) ? st.st_size - (off_t)sizeof(buf) : 0;
    ssize_t n = pread(ui.log, buf, sizeof(buf), from);
    while (n > 0 && !out[0]) {
        ssize_t end = n;
        while (n > 0 && buf[n - 1] != '\n') n--;
        clean_line(buf + n, (size_t)(end - n), out, outlen);
        n--;
    }
}

// how far a build says it is: ninja's "[12/340] ", cmake's "[ 57%] "
static double build_progress(const char *line) {
    int a, b;
    char close;
    if (sscanf(line, "[%d/%d%c", &a, &b, &close) == 3 && close == ']' && b > 0 && a <= b) return (double)a / b;
    if (sscanf(line, "[%d%%%c", &a, &close) == 2 && close == ']' && a <= 100) return a / 100.0;
    return -1;
}

const char *flux_ui_log_path(void) { return ui.log_path; }

long flux_ui_log_position(void) {
    struct stat st;
    fflush(stdout);
    return ui.log >= 0 && fstat(ui.log, &st) == 0 ? (long)st.st_size : 0;
}

void flux_ui_print_excerpt(long from, long to, int lines) {
    char buf[8192];
    int fd = ui.log_path[0] ? open(ui.log_path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return;
    if (from < ui.log_start) from = ui.log_start;
    if (to - from > (long)sizeof(buf)) from = to - (long)sizeof(buf);
    ssize_t n = to > from ? pread(fd, buf, (size_t)(to - from), from) : 0;
    close(fd);

    char kept[8][256];
    int count = 0;
    if (lines > 8) lines = 8;
    while (n > 0 && count < lines) {
        ssize_t end = n;
        while (n > 0 && buf[n - 1] != '\n') n--;
        char *line = kept[count];
        clean_line(buf + n, (size_t)(end - n), line, sizeof(kept[0]));
        n--;
        // flux's own words: the reason is given already
        if (line[0] && strncmp(line, "  * ", 4) != 0 && strncmp(line, "==> ", 4) != 0 &&
            strncmp(line, "\xe2\x9c\x97 ", 4) != 0 && strncmp(line, "\xe2\x9c\x93 ", 4) != 0) count++;
    }
    while (count-- > 0) printf("    %s%s%s\n", C(FLUX_MUTED), kept[count], C(FLUX_RESET));
}

// --- drawing ------------------------------------------------------------------------------------------------------

static void write_term(const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(ui.term, s, n);
        if (w < 0 && errno != EINTR) return;
        if (w > 0) { s += w; n -= (size_t)w; }
    }
}

static void term_size(int *width, int *height) {
    struct winsize w;
    int ok = ioctl(ui.term, TIOCGWINSZ, &w) == 0;
    *width = ok && w.ws_col > 0 ? w.ws_col : 80;
    *height = ok && w.ws_row > 0 ? w.ws_row : 24;
}

// "left part ... right part" on one line
static void put_right(frame_t *f, const char *right) {
    int gap = f->width - 2 - f->col - columns(right);
    if (gap < 2) return;
    put_spaces(f, gap);
    put(f, C(FLUX_MUTED), right, 0);
}

static void put_transfer(frame_t *f, int height) {
    char a[32], b[32], text[96], right[160] = "";
    double first = ui.sample_time[0], speed = 0;
    if (ui.sample_count > 1) {
        double span = ui.sample_time[ui.sample_count - 1] - first;
        if (span > 0.2) speed = (ui.sample_got[ui.sample_count - 1] - ui.sample_got[0]) / span;
    }
    double done = ui.size > 0 ? ui.got / ui.size : ui.count > 1 ? (double)ui.done / ui.count : -1;
    put_line(f, done > 1 ? 1 : done, f->width);
    next_line(f);

    put_spaces(f, 2);
    put(f, C(FLUX_MUTED), "downloading  ", 0);
    if (ui.count > 1) {
        snprintf(text, sizeof(text), "%d of %d", ui.done, ui.count);
        put(f, C(FLUX_TEXT), text, 0);
        put_spaces(f, 3);
    } else if (ui.row_count > 0) {
        put(f, C(FLUX_TEXT), ui.rows[0].name, f->width / 2);
        put_spaces(f, 3);
    }
    flux_format_bytes(ui.got, a, sizeof(a));
    flux_format_bytes(ui.size, b, sizeof(b));
    if (ui.size > 0) snprintf(text, sizeof(text), "%s of %s", a, b);
    else snprintf(text, sizeof(text), "%s", a);
    put(f, C(FLUX_MUTED), text, 0);
    if (speed > 0) {
        flux_format_bytes(speed, a, sizeof(a));
        snprintf(right, sizeof(right), "%s/s", a);
        if (ui.size > ui.got) {
            flux_format_seconds((ui.size - ui.got) / speed, b, sizeof(b));
            snprintf(right, sizeof(right), "%s/s   %s left", a, b);
        }
    }
    put_right(f, right);

    if (ui.count <= 1) return;
    int rows = ui.row_count < height - 5 ? ui.row_count : height - 5;
    int name_width = f->width > 90 ? 40 : f->width / 2 - 6, bar = f->width > 70 ? 24 : 12;
    if (rows > 0) next_line(f);
    for (int i = 0; i < rows; i++) {
        next_line(f);
        put_spaces(f, 2);
        put(f, C(FLUX_TEXT), ui.rows[i].name, name_width);
        put_spaces(f, name_width + 4 - f->col);
        if (ui.rows[i].size > 0) {
            double part = ui.rows[i].got / ui.rows[i].size;
            put_line(f, part > 1 ? 1 : part, bar);
        } else {
            put_spaces(f, bar);
        }
        put_spaces(f, 2);
        flux_format_bytes(ui.rows[i].size > 0 ? ui.rows[i].size : ui.rows[i].got, a, sizeof(a));
        put(f, C(FLUX_MUTED), a, 0);
    }
}

static void put_work(frame_t *f) {
    char last[512], text[96];
    last_log_line(last, sizeof(last));
    double inner = build_progress(last), done = -1;
    if (ui.total > 1) done = (ui.at > 0 ? ui.at - 1 + (inner > 0 ? inner : 0) : 0) / ui.total;
    else if (inner >= 0) done = inner;
    put_line(f, done, f->width);
    next_line(f);

    put_spaces(f, 2);
    put(f, C(FLUX_MUTED), flux_stopped() ? "stopping" : ui.what, 0);
    if (ui.total > 1) {
        snprintf(text, sizeof(text), "  %d of %d", ui.at, ui.total);
        put(f, C(FLUX_TEXT), text, 0);
    }
    if (ui.name[0]) {
        put_spaces(f, ui.total > 1 ? 3 : 2);
        put(f, C(FLUX_BRIGHT), ui.name, 0);
        put_spaces(f, 1);
        put(f, C(FLUX_MUTED), ui.version, 0);
    }
    flux_format_seconds(flux_now_seconds() - ui.phase_start, text, sizeof(text));
    put_right(f, text);
    next_line(f);

    // the last thing the work itself said
    put_spaces(f, 2);
    const char *said = last;
    while (*said == ' ' || *said == '*') said++;
    if (ui.at > 0 && strncmp(said, "==> ", 4) != 0) put(f, C(FLUX_FAINT), said, f->width - 4);
}

// Drawn from the cursor down, which then goes back up to the first line: clearing is always "from here to the end"
static void draw(void) {
    static frame_t f;
    int height;
    f.len = 0;
    f.col = 0;
    term_size(&f.width, &height);
    if (f.width < 20) return;
    put_raw(&f, "\033[?2026h\r");
    size_t start = f.len;
    if (ui.transfer) put_transfer(&f, height);
    else put_work(&f);
    put_raw(&f, "\033[J");

    int up = 0;
    for (size_t i = start; i < f.len; i++) up += f.text[i] == '\n';
    char back[32];
    snprintf(back, sizeof(back), "\033[%dA\r\033[?2026l", up);
    put_raw(&f, back);
    write_term(f.text, f.len);
}

static void *draw_forever(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        int open = ui.open;
        if (ui.live) draw();
        pthread_mutex_unlock(&g_lock);
        if (!open) return NULL;
        struct timespec ts = {0, FRAME_MS * 1000000L};
        nanosleep(&ts, NULL);
    }
}

// --- taking and giving back the terminal --------------------------------------------------------------------------

// signals are for the main thread: a batch counts on its waits being interrupted by them
static int start_drawing(void) {
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int err = pthread_create(&g_thread, NULL, draw_forever, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return err;
}

static const char CLEAR[] = "\r\033[J\033[?25h";

static void on_signal(int sig) {
    if (ui.live) {
        ui.live = 0;
        ssize_t ignored = write(ui.term, CLEAR, sizeof(CLEAR) - 1);
        (void)ignored;
        if (ui.have_tty) tcsetattr(ui.term, TCSANOW, &ui.tty);
    }
    _exit(128 + sig);
}

static void take_terminal(void) {
    fflush(stdout);
    if (ui.log >= 0) {
        dup2(ui.log, STDOUT_FILENO);
        dup2(ui.log, STDERR_FILENO);
        setvbuf(stdout, NULL, _IOLBF, 0); // in step with what the children write to the same log
    }
    // a key pressed meanwhile (Enter above all) would move the live area
    if (ui.have_tty) {
        struct termios quiet = ui.tty;
        quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
        tcsetattr(ui.term, TCSANOW, &quiet);
    }
    write_term("\033[?25l", 6);
    ui.live = 1;
}

static void give_terminal_back(void) {
    fflush(stdout);
    ui.live = 0;
    write_term(CLEAR, sizeof(CLEAR) - 1);
    if (ui.have_tty) tcsetattr(ui.term, TCSAFLUSH, &ui.tty);
    if (ui.log >= 0) {
        dup2(ui.old_out, STDOUT_FILENO);
        dup2(ui.old_err, STDERR_FILENO);
    }
}

int flux_ui_on(void) { return ui.live; }

int flux_ui_begin(const char *command) {
    if (ui.open) return 0;
    const char *term = getenv("TERM");
    if (!isatty(STDOUT_FILENO) || !term || !term[0] || strcmp(term, "dumb") == 0) return 0;

    int log = -1;
    ui.log_path[0] = '\0';
    if (command && (log = open_log(command)) < 0) return 0;
    ui.log = log;
    ui.term = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
    ui.old_out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
    ui.old_err = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 10);
    ui.have_tty = tcgetattr(ui.term, &ui.tty) == 0;
    ui.keep_log = 0;
    ui.transfer = 0;
    ui.last_ok[0] = ui.last_error[0] = '\0';
    flux_ui_phase("", 0);
    flux_accent(); // read now, not by the drawing thread

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, &ui.old_int);
    sigaction(SIGTERM, &sa, &ui.old_term);
    sigaction(SIGHUP, &sa, &ui.old_hup);
    static int registered = 0;
    if (!registered) { atexit(flux_ui_end); registered = 1; }

    ui.open = 1;
    take_terminal();
    if (start_drawing() != 0) {
        ui.open = 0;
        give_terminal_back();
        return 0;
    }
    return 1;
}

int flux_ui_pause(void) {
    if (!ui.live) return 0;
    pthread_mutex_lock(&g_lock);
    give_terminal_back();
    pthread_mutex_unlock(&g_lock);
    return 1;
}

void flux_ui_resume(void) {
    if (!ui.open || ui.live) return;
    pthread_mutex_lock(&g_lock);
    take_terminal();
    pthread_mutex_unlock(&g_lock);
}

void flux_ui_end(void) {
    if (!ui.open) return;
    pthread_mutex_lock(&g_lock);
    if (ui.live) give_terminal_back();
    ui.open = 0;
    pthread_mutex_unlock(&g_lock);
    pthread_join(g_thread, NULL);
    sigaction(SIGINT, &ui.old_int, NULL);
    sigaction(SIGTERM, &ui.old_term, NULL);
    sigaction(SIGHUP, &ui.old_hup, NULL);
    if (ui.log >= 0) close(ui.log);
    close(ui.term);
    close(ui.old_out);
    close(ui.old_err);
    ui.log = ui.term = ui.old_out = ui.old_err = -1;
    if (!ui.keep_log && ui.log_path[0]) {
        unlink(ui.log_path);
        ui.log_path[0] = '\0';
    }
}

void flux_ui_keep_log(void) { ui.keep_log = 1; }

void flux_ui_end_failed(long from) {
    if (!ui.open) return;
    long to = flux_ui_log_position();
    ui.keep_log = 1;
    flux_ui_end();
    flux_ui_print_excerpt(from, to, 5);
    if (ui.log_path[0]) printf("\n  %slog%s    %s\n", flux_color(FLUX_MUTED), flux_color(FLUX_RESET), ui.log_path);
}

// --- what is shown ------------------------------------------------------------------------------------------------

void flux_ui_phase(const char *what, int total) {
    pthread_mutex_lock(&g_lock);
    snprintf(ui.what, sizeof(ui.what), "%s", what);
    ui.total = total;
    ui.at = 0;
    ui.name[0] = ui.version[0] = '\0';
    memset(ui.failed, 0, sizeof(ui.failed));
    ui.phase_start = flux_now_seconds();
    pthread_mutex_unlock(&g_lock);
}

void flux_ui_item(const char *name, const char *version) {
    if (!ui.open) return;
    printf("\n==> %s %s\n", name, version);
    pthread_mutex_lock(&g_lock);
    ui.at++;
    snprintf(ui.name, sizeof(ui.name), "%s", name);
    snprintf(ui.version, sizeof(ui.version), "%s", version);
    ui.last_ok[0] = ui.last_error[0] = '\0';
    pthread_mutex_unlock(&g_lock);
}

void flux_ui_item_failed(void) {
    if (ui.at > 0 && ui.at <= FLUX_MAX_INSTALL_QUEUE) ui.failed[ui.at - 1] = 1;
}

void flux_ui_say(const char *color, const char *glyph, const char *text) {
    if (!ui.live) return;
    static frame_t f;
    pthread_mutex_lock(&g_lock);
    f.len = 0;
    put_raw(&f, "\r\033[J");
    put_raw(&f, C(color));
    put_raw(&f, glyph);
    put_raw(&f, " ");
    put_raw(&f, C(FLUX_RESET));
    put_raw(&f, text);
    put_raw(&f, "\r\n");
    write_term(f.text, f.len);
    draw();
    pthread_mutex_unlock(&g_lock);
}

int flux_ui_in_item(void) { return ui.live && ui.at > 0; }
void flux_ui_note_ok(const char *text) { snprintf(ui.last_ok, sizeof(ui.last_ok), "%s", text); }
void flux_ui_note_error(const char *text) { snprintf(ui.last_error, sizeof(ui.last_error), "%s", text); }
const char *flux_ui_last_ok(void) { return ui.last_ok; }
const char *flux_ui_last_error(void) { return ui.last_error; }

void flux_ui_transfer(int done, int count, double got, double total, const flux_ui_row_t *rows, int row_count) {
    pthread_mutex_lock(&g_lock);
    double now = flux_now_seconds();
    if (!ui.transfer) ui.sample_count = 0;
    ui.transfer = 1;
    ui.done = done;
    ui.count = count;
    ui.got = got;
    ui.size = total;
    ui.row_count = row_count < FLUX_UI_ROWS ? row_count : FLUX_UI_ROWS;
    memcpy(ui.rows, rows, (size_t)ui.row_count * sizeof(*rows));
    if (ui.sample_count == 0 || now - ui.sample_time[ui.sample_count - 1] > 0.25) {
        if (ui.sample_count == SAMPLES) {
            memmove(ui.sample_time, ui.sample_time + 1, (SAMPLES - 1) * sizeof(double));
            memmove(ui.sample_got, ui.sample_got + 1, (SAMPLES - 1) * sizeof(double));
            ui.sample_count--;
        }
        ui.sample_time[ui.sample_count] = now;
        ui.sample_got[ui.sample_count++] = got;
    }
    pthread_mutex_unlock(&g_lock);
}

void flux_ui_transfer_end(void) {
    pthread_mutex_lock(&g_lock);
    ui.transfer = 0;
    pthread_mutex_unlock(&g_lock);
}

void flux_ui_keep_line(double done) {
    if (!ui.live) return;
    static frame_t f;
    int height;
    pthread_mutex_lock(&g_lock);
    f.len = 0;
    f.col = 0;
    term_size(&f.width, &height);
    put_raw(&f, "\r\033[J");
    put_line(&f, done, f.width);
    put_raw(&f, "\r\n");
    write_term(f.text, f.len);
    pthread_mutex_unlock(&g_lock);
}
