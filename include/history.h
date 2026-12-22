#ifndef HISTORY_H
#define HISTORY_H

// flux history / flux undo: every package a command installs, updates or removes goes through these two

void flux_history_command(int argc, char **argv);
// right before pkg's files are touched: keeps the installed version and what the `coming` files replace, for 'flux undo'
void flux_history_before(const char *pkg, const char **coming, int coming_count);
// once they are: the version there now, "-" for none
void flux_history_after(const char *pkg, const char *version);

#endif
