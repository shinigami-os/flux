#ifndef UI_H
#define UI_H

#include <stddef.h>

// The live area at the bottom of the terminal: one line across it whose accent part is how far the work is, and below it
// what is going on. While it is up, all that flux and its children print goes to a log in /var/log/flux instead.
// Without a terminal (a pipe, the installer, Settings) it never starts, and every command prints plain lines.

// `command` names the log; NULL draws without one and leaves stdout alone, for a lone download. 0 when it did not start
int flux_ui_begin(const char *command);
void flux_ui_end(void);
// ends after a failure said with flux_err: the last lines of the log since `from`, and where it is
void flux_ui_end_failed(long from);
int flux_ui_on(void);
// gives the terminal back for a table or a question, until flux_ui_resume(). 0 when it was not up: nothing to resume
int flux_ui_pause(void);
void flux_ui_resume(void);

// a phase of `total` items, 0 when nobody knows: the accent then runs along the line
void flux_ui_phase(const char *what, int total);
void flux_ui_item(const char *name, const char *version);
// the current item failed: its part of the line turns red
void flux_ui_item_failed(void);
// a line that stays above the live area; glyph and its color as flux_ok/flux_warn/flux_err print them
void flux_ui_say(const char *color, const char *glyph, const char *text);

// what flux_ok and flux_err last said about the current item ("" when nothing)
void flux_ui_note_ok(const char *text);
void flux_ui_note_error(const char *text);
int flux_ui_in_item(void);
const char *flux_ui_last_ok(void);
const char *flux_ui_last_error(void);

typedef struct {
    char name[64];
    double got, size; // size 0: unknown
} flux_ui_row_t;
void flux_ui_transfer(int done, int count, double got, double total, const flux_ui_row_t *rows, int row_count);
void flux_ui_transfer_end(void);
#define FLUX_UI_ROWS 6

// the log of this command, kept once a package was installed or something failed; "" without one
void flux_ui_keep_log(void);
const char *flux_ui_log_path(void);
long flux_ui_log_position(void);
// the last lines of the log between two positions that are not flux's own steps
void flux_ui_print_excerpt(long from, long to, int lines);
// leaves the line on the screen, `done` (0..1) of it in the accent, with its red parts
void flux_ui_keep_line(double done);

void flux_format_bytes(double bytes, char *out, size_t outlen);
void flux_format_seconds(double seconds, char *out, size_t outlen);

#endif
