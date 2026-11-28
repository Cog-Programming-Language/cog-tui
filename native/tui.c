#include "cog_plugin.h"

#include <curses.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

enum {
    MAX_TEXT_BYTES = 4096,
    MAX_WINDOWS = 32,
    COLOR_COUNT = 8,
    COLOR_SLOTS = COLOR_COUNT + 1,
    DEFAULT_COLOR = -1,
    KEY_BASE = 0x110001,
    KEY_FUNCTION_BASE = 0x110020,
    KEY_UNKNOWN_BASE = 0x120000,
    KEY_BACKTAB = KEY_BASE + 12,
    STYLE_BOLD = 1,
    STYLE_DIM = 2,
    STYLE_UNDERLINE = 4,
    STYLE_REVERSE = 8,
    STYLE_BLINK = 16,
    STYLE_MASK = 31,
    EVENT_IDLE = 0,
    EVENT_KEY = 1,
    EVENT_RESIZE = 2,
    EVENT_MOUSE = 3,
    MODIFIER_SHIFT = 1,
    MODIFIER_CONTROL = 2,
    MODIFIER_ALT = 4,
    MOUSE_NONE = 0,
    MOUSE_LEFT_PRESS = 1,
    MOUSE_LEFT_CLICK = 2,
    MOUSE_LEFT_RELEASE = 3,
    MOUSE_LEFT_DOUBLE = 4,
    MOUSE_LEFT_TRIPLE = 5,
    MOUSE_MIDDLE_PRESS = 6,
    MOUSE_MIDDLE_CLICK = 7,
    MOUSE_MIDDLE_RELEASE = 8,
    MOUSE_MIDDLE_DOUBLE = 9,
    MOUSE_MIDDLE_TRIPLE = 10,
    MOUSE_RIGHT_PRESS = 11,
    MOUSE_RIGHT_CLICK = 12,
    MOUSE_RIGHT_RELEASE = 13,
    MOUSE_RIGHT_DOUBLE = 14,
    MOUSE_RIGHT_TRIPLE = 15,
    MOUSE_WHEEL_UP = 16,
    MOUSE_WHEEL_DOWN = 17,
    MOUSE_WHEEL_LEFT = 18,
    MOUSE_WHEEL_RIGHT = 19,
    MOUSE_MOVE = 20,
    ESCAPE_DELAY_MS = 25,
};

typedef struct {
    int id;
    WINDOW *window;
} TuiWindow;

typedef struct {
    int opened;
    int has_default_colors;
    int next_color_pair;
    short color_pairs[COLOR_SLOTS][COLOR_SLOTS];
    int next_window_id;
    size_t window_count;
    TuiWindow windows[MAX_WINDOWS];
    mmask_t mouse_mask;
    int event_kind;
    int event_code;
    int event_x;
    int event_y;
    int event_button;
    int event_modifiers;
    char *saved_locale;
} TuiState;

static TuiState *active_state;
static pthread_mutex_t terminal_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Terminal settings from before the open session, shared with the signal and
 * exit handlers. They are valid while terminal_saved is nonzero. */
static struct termios original_termios;
static volatile sig_atomic_t terminal_saved;

/* Signals that end the process unless something handles them. ncurses handles
 * SIGINT and SIGTERM itself and restores the terminal there. */
static const int restore_signals[] = {
    SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGABRT, SIGALRM, SIGUSR1, SIGUSR2,
    SIGILL, SIGFPE, SIGBUS, SIGSEGV,
};
enum { RESTORE_SIGNAL_COUNT =
           sizeof(restore_signals) / sizeof(restore_signals[0]) };
static struct sigaction previous_actions[RESTORE_SIGNAL_COUNT];
static int handler_installed[RESTORE_SIGNAL_COUNT];

static void restore_termios(void) {
    if (terminal_saved) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &original_termios);
    }
}

static int is_fault_signal(int number) {
    return number == SIGILL || number == SIGFPE || number == SIGBUS ||
           number == SIGSEGV;
}

/* Restore the terminal, put the previous action back, and deliver the signal
 * to it. Only async-signal-safe functions are used. */
static void restore_on_signal(int number, siginfo_t *info, void *context) {
    (void)context;
    const int saved_errno = errno;
    restore_termios();
    for (size_t index = 0; index < RESTORE_SIGNAL_COUNT; ++index) {
        if (restore_signals[index] == number) {
            (void)sigaction(number, &previous_actions[index], NULL);
        }
    }
    errno = saved_errno;
    /* A hardware fault repeats on return and reaches the previous action with
     * its original details. */
    if (!is_fault_signal(number) || info == NULL || info->si_code <= 0) {
        (void)raise(number);
    }
}

static void install_signal_handlers(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = restore_on_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    (void)sigemptyset(&action.sa_mask);
    /* Do not stop on tcsetattr if the process is in the background. */
    (void)sigaddset(&action.sa_mask, SIGTTOU);
    for (size_t index = 0; index < RESTORE_SIGNAL_COUNT; ++index) {
        const int number = restore_signals[index];
        struct sigaction *previous = &previous_actions[index];
        handler_installed[index] = 0;
        if (sigaction(number, NULL, previous) != 0) continue;
        const int plain = (previous->sa_flags & SA_SIGINFO) == 0;
        if (plain && previous->sa_handler == SIG_IGN) continue;
        /* Leave other handlers alone: they may let the program continue. Fault
         * handlers (such as a stack overflow guard) are chained. */
        if (!is_fault_signal(number) &&
            !(plain && previous->sa_handler == SIG_DFL)) {
            continue;
        }
        handler_installed[index] = sigaction(number, &action, NULL) == 0;
    }
}

static void remove_signal_handlers(void) {
    for (size_t index = 0; index < RESTORE_SIGNAL_COUNT; ++index) {
        if (!handler_installed[index]) continue;
        struct sigaction current;
        if (sigaction(restore_signals[index], NULL, &current) == 0 &&
            (current.sa_flags & SA_SIGINFO) != 0 &&
            current.sa_sigaction == restore_on_signal) {
            (void)sigaction(restore_signals[index], &previous_actions[index],
                            NULL);
        }
        handler_installed[index] = 0;
    }
}

/* Covers exit() while the session is open. */
static void restore_at_exit(void) {
    if (terminal_saved) {
        if (!isendwin()) (void)endwin();
        restore_termios();
        terminal_saved = 0;
    }
}

/* Let Ctrl-S and Ctrl-Q reach the program. def_prog_mode records the change so
 * that ncurses keeps it after a suspend and resume. */
static int disable_flow_control(void) {
    struct termios mode;
    if (tcgetattr(STDIN_FILENO, &mode) != 0) return 0;
    mode.c_iflag &= ~(tcflag_t)IXON;
    return tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0 &&
           def_prog_mode() != ERR;
}

static CogStatus fail(const CogHostV3 *host, void *context,
                      const char *message) {
    if (host != NULL && host->set_error != NULL) {
        const CogBytes bytes = {(const uint8_t *)message, strlen(message)};
        (void)host->set_error(context, bytes);
    }
    return COG_FAILURE;
}

static CogStatus validate_call(const CogHostV3 *host,
                               const CogHandle *arguments, size_t count,
                               size_t expected, CogHandle *output) {
    if (host == NULL || host->size != sizeof(CogHostV3) ||
        host->version != COG_ABI_VERSION || host->inspect == NULL ||
        host->make == NULL || output == NULL || count != expected ||
        (expected != 0 && arguments == NULL)) {
        return COG_INVALID;
    }
    return COG_OK;
}

static CogStatus begin_call(TuiState *state, const CogHostV3 *host,
                            void *context, const CogHandle *arguments,
                            size_t count, size_t expected,
                            CogHandle *output) {
    CogStatus status = validate_call(host, arguments, count, expected, output);
    if (status != COG_OK || state == NULL) {
        return status != COG_OK ? status : COG_INVALID;
    }
    if (pthread_mutex_lock(&terminal_mutex) != 0) {
        return fail(host, context, "tui could not lock terminal state");
    }
    return COG_OK;
}

static CogStatus end_call(CogStatus status) {
    (void)pthread_mutex_unlock(&terminal_mutex);
    return status;
}

static CogStatus require_open(TuiState *state, const CogHostV3 *host,
                              void *context) {
    if (state == NULL || !state->opened || active_state != state ||
        stdscr == NULL) {
        return fail(host, context, "tui terminal is not open");
    }
    return COG_OK;
}

static int read_int(const CogHostV3 *host, void *context, CogHandle handle,
                    int *output) {
    CogValueView value = {0};
    if (host->inspect(context, handle, &value) != COG_OK ||
        value.kind != COG_INT) {
        return 0;
    }
    const int64_t integer = (int64_t)value.integer;
    if (integer < INT32_MIN || integer > INT32_MAX) {
        return 0;
    }
    *output = (int)integer;
    return 1;
}

static CogStatus read_ints(const CogHostV3 *host, void *context,
                           const CogHandle *arguments, size_t count,
                           int *values, const char *operation) {
    for (size_t index = 0; index < count; ++index) {
        if (!read_int(host, context, arguments[index], &values[index])) {
            return fail(host, context, operation);
        }
    }
    return COG_OK;
}

static CogStatus make_nil(const CogHostV3 *host, void *context,
                          CogHandle *output) {
    CogValueView value = {0};
    value.kind = COG_NIL;
    return host->make(context, &value, output);
}

static CogStatus make_int(const CogHostV3 *host, void *context, int integer,
                          CogHandle *output) {
    CogValueView value = {0};
    value.kind = COG_INT;
    value.integer = (uint64_t)(int64_t)integer;
    return host->make(context, &value, output);
}

static void restore_locale(TuiState *state) {
    if (state->saved_locale != NULL) {
        (void)setlocale(LC_CTYPE, state->saved_locale);
        free(state->saved_locale);
        state->saved_locale = NULL;
    }
}

static int close_terminal(TuiState *state) {
    if (state == NULL || !state->opened) {
        return 1;
    }
    int result = OK;
    if (active_state == state) {
        (void)mousemask(0, NULL);
        state->mouse_mask = 0;
        for (size_t index = 0; index < state->window_count; ++index) {
            if (state->windows[index].window != NULL &&
                delwin(state->windows[index].window) == ERR) {
                result = ERR;
            }
        }
        memset(state->windows, 0, sizeof(state->windows));
        state->window_count = 0;
        (void)curs_set(1);
        keypad(stdscr, FALSE);
        nodelay(stdscr, FALSE);
        if (endwin() == ERR) result = ERR;
        if (terminal_saved &&
            tcsetattr(STDIN_FILENO, TCSANOW, &original_termios) != 0) {
            result = ERR;
        }
        remove_signal_handlers();
        terminal_saved = 0;
        active_state = NULL;
    }
    state->opened = 0;
    state->has_default_colors = 0;
    state->next_color_pair = 1;
    state->event_kind = EVENT_IDLE;
    state->event_code = 0;
    state->event_x = 0;
    state->event_y = 0;
    state->event_button = 0;
    state->event_modifiers = 0;
    memset(state->color_pairs, 0, sizeof(state->color_pairs));
    restore_locale(state);
    return result != ERR;
}

static int initialize_colors(TuiState *state) {
    state->next_color_pair = 1;
    if (start_color() == ERR || COLORS < COLOR_COUNT || COLOR_PAIRS <= 1) return 0;
    state->has_default_colors = use_default_colors() == OK;
    return 1;
}

static short resolve_color(const TuiState *state, int color) {
    static const short colors[COLOR_COUNT] = {
        COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
        COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE,
    };
    if (color == DEFAULT_COLOR) {
        return state->has_default_colors ? -1 : COLOR_BLACK;
    }
    return colors[color];
}

static int color_pair(TuiState *state, int foreground, int background,
                      short *pair) {
    if (foreground < DEFAULT_COLOR || foreground >= COLOR_COUNT ||
        background < DEFAULT_COLOR || background >= COLOR_COUNT || pair == NULL) {
        return 0;
    }
    if (foreground == DEFAULT_COLOR && background == DEFAULT_COLOR) {
        *pair = 0;
        return 1;
    }
    if (COLORS < COLOR_COUNT || COLOR_PAIRS <= 1) {
        *pair = 0;
        return 1;
    }
    const size_t foreground_slot = (size_t)(foreground + 1);
    const size_t background_slot = (size_t)(background + 1);
    short cached = state->color_pairs[foreground_slot][background_slot];
    if (cached != 0) {
        *pair = cached;
        return 1;
    }
    if (state->next_color_pair <= 0 || state->next_color_pair >= COLOR_PAIRS ||
        state->next_color_pair > SHRT_MAX) {
        *pair = 0;
        return 1;
    }
    cached = (short)state->next_color_pair++;
    if (init_pair(cached, resolve_color(state, foreground),
                  resolve_color(state, background)) == ERR) {
        *pair = 0;
        return 1;
    }
    state->color_pairs[foreground_slot][background_slot] = cached;
    *pair = cached;
    return 1;
}

static int set_style(TuiState *state, WINDOW *window, int foreground,
                     int background, int flags) {
    if (flags < 0 || (flags & ~STYLE_MASK) != 0) return 0;
    short pair = 0;
    if (!color_pair(state, foreground, background, &pair)) return 0;
    attr_t attributes = A_NORMAL;
    if ((flags & STYLE_BOLD) != 0) attributes |= A_BOLD;
    if ((flags & STYLE_DIM) != 0) attributes |= A_DIM;
    if ((flags & STYLE_UNDERLINE) != 0) attributes |= A_UNDERLINE;
    if ((flags & STYLE_REVERSE) != 0) attributes |= A_REVERSE;
    if ((flags & STYLE_BLINK) != 0) attributes |= A_BLINK;
    return wattr_set(window, attributes, pair, NULL) != ERR;
}

static TuiWindow *find_window(TuiState *state, int id) {
    for (size_t index = 0; index < state->window_count; ++index) {
        if (state->windows[index].id == id) return &state->windows[index];
    }
    return NULL;
}

static void remove_window_slot(TuiState *state, size_t index) {
    if (index >= state->window_count) return;
    for (size_t current = index + 1; current < state->window_count; ++current) {
        state->windows[current - 1] = state->windows[current];
    }
    --state->window_count;
    memset(&state->windows[state->window_count], 0, sizeof(state->windows[0]));
}

static CogStatus open_terminal(TuiState *state, const CogHostV3 *host,
                               void *context) {
    if (state->opened) {
        return fail(host, context, "tui terminal is already open");
    }
    if (active_state != NULL) {
        return fail(host, context, "another tui session is already open");
    }
    const char *term = getenv("TERM");
    if (isatty(STDIN_FILENO) == 0 || isatty(STDOUT_FILENO) == 0 ||
        term == NULL || term[0] == '\0') {
        return fail(host, context, "tui requires a terminal on stdin and stdout");
    }
    const char *current_locale = setlocale(LC_CTYPE, NULL);
    if (current_locale == NULL) {
        return fail(host, context, "tui could not read the current locale");
    }
    const size_t locale_length = strlen(current_locale);
    state->saved_locale = malloc(locale_length + 1);
    if (state->saved_locale == NULL) {
        return fail(host, context, "tui could not save the current locale");
    }
    memcpy(state->saved_locale, current_locale, locale_length + 1);
    if (setlocale(LC_CTYPE, "") == NULL) {
        restore_locale(state);
        return fail(host, context, "tui could not activate the terminal locale");
    }

    static int exit_handler_registered;
    if (!exit_handler_registered) {
        if (atexit(restore_at_exit) != 0) {
            restore_locale(state);
            return fail(host, context, "tui could not register terminal cleanup");
        }
        exit_handler_registered = 1;
    }
    struct termios termios_before;
    if (tcgetattr(STDIN_FILENO, &termios_before) != 0) {
        restore_locale(state);
        return fail(host, context, "tui could not read the terminal settings");
    }

    if (initscr() == NULL) {
        restore_locale(state);
        return fail(host, context, "tui could not initialize curses");
    }
    state->opened = 1;
    active_state = state;
    original_termios = termios_before;
    terminal_saved = 1;
    /* After initscr, so that the handlers installed by ncurses are visible. */
    install_signal_handlers();

    if (cbreak() == ERR || noecho() == ERR || keypad(stdscr, TRUE) == ERR ||
        nodelay(stdscr, TRUE) == ERR) {
        (void)close_terminal(state);
        return fail(host, context, "tui could not configure terminal input");
    }
    (void)set_escdelay(ESCAPE_DELAY_MS);
    (void)intrflush(stdscr, FALSE);
    if (!disable_flow_control()) {
        (void)close_terminal(state);
        return fail(host, context, "tui could not disable terminal flow control");
    }
    (void)curs_set(0);
    state->mouse_mask = mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
    (void)initialize_colors(state);
    if (werase(stdscr) == ERR || refresh() == ERR) {
        (void)close_terminal(state);
        return fail(host, context, "tui could not clear the terminal");
    }
    return COG_OK;
}

static CogStatus read_wide_text(const CogHostV3 *host, void *context,
                                CogHandle handle, wchar_t **output,
                                size_t *wide_length) {
    CogValueView value = {0};
    if (host->inspect(context, handle, &value) != COG_OK ||
        value.kind != COG_STR || (value.bytes.len > 0 && value.bytes.data == NULL)) {
        return fail(host, context, "tui::text expects a string");
    }
    if (value.bytes.len > MAX_TEXT_BYTES) {
        return fail(host, context, "tui::text string exceeds 4096 UTF-8 bytes");
    }
    if (value.bytes.len > 0 && memchr(value.bytes.data, 0, value.bytes.len) != NULL) {
        return fail(host, context, "tui::text does not accept embedded NUL bytes");
    }
    wchar_t *wide = calloc(value.bytes.len + 1, sizeof(*wide));
    if (wide == NULL) {
        return fail(host, context, "tui::text could not allocate its UTF-8 buffer");
    }
    mbstate_t conversion = {0};
    size_t byte_offset = 0;
    size_t count = 0;
    while (byte_offset < value.bytes.len) {
        wchar_t character = 0;
        const size_t consumed = mbrtowc(&character,
                                        (const char *)value.bytes.data + byte_offset,
                                        value.bytes.len - byte_offset,
                                        &conversion);
        if (consumed == (size_t)-1 || consumed == (size_t)-2 || consumed == 0 ||
            iswcntrl(character) || wcwidth(character) < 0) {
            free(wide);
            return fail(host, context, "tui::text requires printable valid UTF-8");
        }
        wide[count++] = character;
        byte_offset += consumed;
    }
    wide[count] = L'\0';
    *output = wide;
    *wide_length = count;
    return COG_OK;
}

static CogStatus draw_text_on(TuiState *state, const CogHostV3 *host,
                              void *context, WINDOW *window, int x, int y,
                              CogHandle text_handle, int foreground,
                              int background, int flags, CogHandle *output) {
    wchar_t *wide = NULL;
    size_t wide_length = 0;
    int rows = 0;
    int columns = 0;
    CogStatus status = require_open(state, host, context);
    if (status == COG_OK && window == NULL) {
        status = fail(host, context, "tui window handle is invalid");
    }
    if (status == COG_OK) {
        status = read_wide_text(host, context, text_handle, &wide, &wide_length);
    }
    if (status == COG_OK) {
        getmaxyx(window, rows, columns);
    }
    if (status == COG_OK &&
        (x < 0 || y < 0 || x >= columns || y >= rows)) {
        status = fail(host, context, "tui text coordinates are outside the window");
    }
    if (status == COG_OK &&
        !set_style(state, window, foreground, background, flags)) {
        status = fail(host, context, "tui text color or attribute mask is invalid");
    }
    size_t visible_count = 0;
    int visible_cells = 0;
    if (status == COG_OK) {
        for (; visible_count < wide_length; ++visible_count) {
            const int cells = wcwidth(wide[visible_count]);
            if (cells > 0 && visible_cells + cells > columns - x) {
                break;
            }
            visible_cells += cells > 0 ? cells : 0;
        }
        if (visible_count > 0 &&
            mvwaddnwstr(window, y, x, wide,
                        (int)visible_count) == ERR &&
            !(y == rows - 1 && x + visible_cells >= columns)) {
            status = fail(host, context, "tui text could not draw the string");
        }
    }
    if (wide != NULL) {
        free(wide);
    }
    if (window != NULL && state->opened && active_state == state &&
        !set_style(state, window, DEFAULT_COLOR, DEFAULT_COLOR, 0) &&
        status == COG_OK) {
        status = fail(host, context, "tui could not restore default text style");
    }
    if (status == COG_OK) {
        status = make_nil(host, context, output);
    }
    return status;
}

static CogStatus draw_text(TuiState *state, const CogHostV3 *host,
                           void *context, const CogHandle *arguments,
                           CogHandle *output, int styled) {
    int values[5] = {0};
    CogStatus status = read_ints(host, context, arguments, 2, values,
                                 "tui::text expects integer x and y coordinates");
    const size_t style_count = styled ? 3 : 1;
    if (status == COG_OK) {
        status = read_ints(host, context, arguments + 3, style_count,
                           values + 2, "tui::text style values must be integers");
    }
    const int background = styled ? values[3] : DEFAULT_COLOR;
    const int flags = styled ? values[4] : 0;
    if (status != COG_OK) return status;
    return draw_text_on(state, host, context, stdscr, values[0], values[1],
                        arguments[2], values[2], background, flags, output);
}

static int put_cell(WINDOW *window, int y, int x, chtype character,
                    int rows, int columns) {
    const int result = mvwaddch(window, y, x, character);
    return result != ERR || (y == rows - 1 && x == columns - 1);
}

static CogStatus draw_border_on(TuiState *state, const CogHostV3 *host,
                                void *context, WINDOW *window, int x, int y,
                                int width, int height, int foreground,
                                int background, int flags, CogHandle *output) {
    int rows = 0;
    int columns = 0;
    CogStatus status = require_open(state, host, context);
    if (status == COG_OK && window == NULL) {
        status = fail(host, context, "tui window handle is invalid");
    }
    if (status == COG_OK) {
        getmaxyx(window, rows, columns);
    }
    if (status == COG_OK &&
        (x < 0 || y < 0 || width < 2 || height < 2 || x >= columns || y >= rows ||
         width > columns - x || height > rows - y)) {
        status = fail(host, context, "tui::border rectangle is outside the window");
    }
    if (status == COG_OK &&
        !set_style(state, window, foreground, background, flags)) {
        status = fail(host, context, "tui::border color or attribute mask is invalid");
    }
    if (status == COG_OK) {
        const int left = x;
        const int top = y;
        const int right = left + width - 1;
        const int bottom = top + height - 1;
        int ok = put_cell(window, top, left, ACS_ULCORNER, rows, columns) &&
                 put_cell(window, top, right, ACS_URCORNER, rows, columns) &&
                 put_cell(window, bottom, left, ACS_LLCORNER, rows, columns) &&
                 put_cell(window, bottom, right, ACS_LRCORNER, rows, columns);
        for (int x = left + 1; ok && x < right; ++x) {
            ok = put_cell(window, top, x, ACS_HLINE, rows, columns) &&
                 put_cell(window, bottom, x, ACS_HLINE, rows, columns);
        }
        for (int y = top + 1; ok && y < bottom; ++y) {
            ok = put_cell(window, y, left, ACS_VLINE, rows, columns) &&
                 put_cell(window, y, right, ACS_VLINE, rows, columns);
        }
        if (!ok) {
            status = fail(host, context, "tui::border could not draw the rectangle");
        }
    }
    if (window != NULL && state->opened && active_state == state &&
        !set_style(state, window, DEFAULT_COLOR, DEFAULT_COLOR, 0) &&
        status == COG_OK) {
        status = fail(host, context, "tui could not restore default text style");
    }
    if (status == COG_OK) {
        status = make_nil(host, context, output);
    }
    return status;
}

static CogStatus draw_border(TuiState *state, const CogHostV3 *host,
                             void *context, const CogHandle *arguments,
                             CogHandle *output, int styled) {
    int values[7] = {0};
    CogStatus status = read_ints(host, context, arguments, 4, values,
                                 "tui::border expects integer coordinates and size");
    const size_t style_count = styled ? 3 : 1;
    if (status == COG_OK) {
        status = read_ints(host, context, arguments + 4, style_count,
                           values + 4, "tui::border style values must be integers");
    }
    const int background = styled ? values[5] : DEFAULT_COLOR;
    const int flags = styled ? values[6] : 0;
    if (status != COG_OK) return status;
    return draw_border_on(state, host, context, stdscr, values[0], values[1],
                          values[2], values[3], values[4], background, flags,
                          output);
}

static int map_key(wint_t key) {
    switch (key) {
        case KEY_UP: return KEY_BASE;
        case KEY_DOWN: return KEY_BASE + 1;
        case KEY_LEFT: return KEY_BASE + 2;
        case KEY_RIGHT: return KEY_BASE + 3;
        case KEY_HOME: return KEY_BASE + 4;
        case KEY_END: return KEY_BASE + 5;
        case KEY_PPAGE: return KEY_BASE + 6;
        case KEY_NPAGE: return KEY_BASE + 7;
        case KEY_DC: return KEY_BASE + 8;
        case KEY_BACKSPACE: return KEY_BASE + 9;
        case KEY_IC: return KEY_BASE + 10;
        case KEY_RESIZE: return KEY_BASE + 11;
#ifdef KEY_BTAB
        case KEY_BTAB: return KEY_BACKTAB;
#endif
        case KEY_ENTER: return '\n';
        default: break;
    }
    for (int index = 1; index <= 12; ++index) {
        if (key == (wint_t)KEY_F(index)) {
            return KEY_FUNCTION_BASE + index - 1;
        }
    }
    if (key > (wint_t)(INT_MAX - KEY_UNKNOWN_BASE)) return KEY_UNKNOWN_BASE;
    return KEY_UNKNOWN_BASE + (int)key;
}

static int map_mouse_button(mmask_t state) {
    if ((state & BUTTON1_TRIPLE_CLICKED) != 0) return MOUSE_LEFT_TRIPLE;
    if ((state & BUTTON1_DOUBLE_CLICKED) != 0) return MOUSE_LEFT_DOUBLE;
    if ((state & BUTTON1_CLICKED) != 0) return MOUSE_LEFT_CLICK;
    if ((state & BUTTON1_PRESSED) != 0) return MOUSE_LEFT_PRESS;
    if ((state & BUTTON1_RELEASED) != 0) return MOUSE_LEFT_RELEASE;
    if ((state & BUTTON2_TRIPLE_CLICKED) != 0) return MOUSE_MIDDLE_TRIPLE;
    if ((state & BUTTON2_DOUBLE_CLICKED) != 0) return MOUSE_MIDDLE_DOUBLE;
    if ((state & BUTTON2_CLICKED) != 0) return MOUSE_MIDDLE_CLICK;
    if ((state & BUTTON2_PRESSED) != 0) return MOUSE_MIDDLE_PRESS;
    if ((state & BUTTON2_RELEASED) != 0) return MOUSE_MIDDLE_RELEASE;
    if ((state & BUTTON3_TRIPLE_CLICKED) != 0) return MOUSE_RIGHT_TRIPLE;
    if ((state & BUTTON3_DOUBLE_CLICKED) != 0) return MOUSE_RIGHT_DOUBLE;
    if ((state & BUTTON3_CLICKED) != 0) return MOUSE_RIGHT_CLICK;
    if ((state & BUTTON3_PRESSED) != 0) return MOUSE_RIGHT_PRESS;
    if ((state & BUTTON3_RELEASED) != 0) return MOUSE_RIGHT_RELEASE;
    if ((state & BUTTON4_PRESSED) != 0 || (state & BUTTON4_CLICKED) != 0) {
        return MOUSE_WHEEL_UP;
    }
#ifdef BUTTON5_PRESSED
    if ((state & BUTTON5_PRESSED) != 0 || (state & BUTTON5_CLICKED) != 0) {
        return MOUSE_WHEEL_DOWN;
    }
#endif
#ifdef BUTTON6_PRESSED
    if ((state & BUTTON6_PRESSED) != 0 || (state & BUTTON6_CLICKED) != 0) {
        return MOUSE_WHEEL_LEFT;
    }
#endif
#ifdef BUTTON7_PRESSED
    if ((state & BUTTON7_PRESSED) != 0 || (state & BUTTON7_CLICKED) != 0) {
        return MOUSE_WHEEL_RIGHT;
    }
#endif
    if ((state & REPORT_MOUSE_POSITION) != 0) return MOUSE_MOVE;
    return MOUSE_NONE;
}

static int map_mouse_modifiers(mmask_t state) {
    int modifiers = 0;
#ifdef BUTTON_SHIFT
    if ((state & BUTTON_SHIFT) != 0) modifiers |= MODIFIER_SHIFT;
#endif
#ifdef BUTTON_CTRL
    if ((state & BUTTON_CTRL) != 0) modifiers |= MODIFIER_CONTROL;
#endif
#ifdef BUTTON_ALT
    if ((state & BUTTON_ALT) != 0) modifiers |= MODIFIER_ALT;
#endif
    return modifiers;
}

static void clear_event(TuiState *state) {
    state->event_kind = EVENT_IDLE;
    state->event_code = 0;
    state->event_x = 0;
    state->event_y = 0;
    state->event_button = MOUSE_NONE;
    state->event_modifiers = 0;
}

static CogStatus open_callback(void *pointer, const CogHostV3 *host,
                               void *context, const CogHandle *arguments,
                               size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = open_terminal(state, host, context);
    if (status == COG_OK) status = make_nil(host, context, output);
    if (status != COG_OK && state->opened) (void)close_terminal(state);
    return end_call(status);
}

static CogStatus close_callback(void *pointer, const CogHostV3 *host,
                                void *context, const CogHandle *arguments,
                                size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    if (!close_terminal(state)) {
        status = fail(host, context, "tui could not restore the terminal");
    } else {
        status = make_nil(host, context, output);
    }
    return end_call(status);
}

static CogStatus dimension_callback(void *pointer, const CogHostV3 *host,
                                    void *context, const CogHandle *arguments,
                                    size_t count, CogHandle *output, int width) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK) {
        int rows = 0;
        int columns = 0;
        getmaxyx(stdscr, rows, columns);
        status = make_int(host, context, width ? columns : rows, output);
    }
    return end_call(status);
}

static CogStatus width_callback(void *pointer, const CogHostV3 *host,
                                void *context, const CogHandle *arguments,
                                size_t count, CogHandle *output) {
    return dimension_callback(pointer, host, context, arguments, count,
                              output, 1);
}

static CogStatus height_callback(void *pointer, const CogHostV3 *host,
                                 void *context, const CogHandle *arguments,
                                 size_t count, CogHandle *output) {
    return dimension_callback(pointer, host, context, arguments, count,
                              output, 0);
}

static CogStatus clear_callback(void *pointer, const CogHostV3 *host,
                                void *context, const CogHandle *arguments,
                                size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK &&
        (werase(stdscr) == ERR ||
         !set_style(state, stdscr, DEFAULT_COLOR, DEFAULT_COLOR, 0))) {
        status = fail(host, context, "tui::clear could not clear the screen");
    }
    if (status == COG_OK) status = make_nil(host, context, output);
    return end_call(status);
}

static CogStatus text_callback(void *pointer, const CogHostV3 *host,
                               void *context, const CogHandle *arguments,
                               size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 4, output);
    if (status != COG_OK) return status;
    status = draw_text(state, host, context, arguments, output, 0);
    return end_call(status);
}

static CogStatus border_callback(void *pointer, const CogHostV3 *host,
                                 void *context, const CogHandle *arguments,
                                 size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 5, output);
    if (status != COG_OK) return status;
    status = draw_border(state, host, context, arguments, output, 0);
    return end_call(status);
}

static CogStatus styled_text_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 6, output);
    if (status != COG_OK) return status;
    status = draw_text(state, host, context, arguments, output, 1);
    return end_call(status);
}

static CogStatus styled_border_callback(void *pointer, const CogHostV3 *host,
                                        void *context, const CogHandle *arguments,
                                        size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 7, output);
    if (status != COG_OK) return status;
    status = draw_border(state, host, context, arguments, output, 1);
    return end_call(status);
}

static CogStatus window_create_callback(void *pointer, const CogHostV3 *host,
                                       void *context, const CogHandle *arguments,
                                       size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 4, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int values[4] = {0};
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 4, values,
                           "tui_ffi::window_create expects integer x, y, width, height");
    }
    int rows = 0;
    int columns = 0;
    if (status == COG_OK) getmaxyx(stdscr, rows, columns);
    if (status == COG_OK &&
        (values[0] < 0 || values[1] < 0 || values[2] < 2 || values[3] < 2 ||
         values[0] >= columns || values[1] >= rows ||
         values[2] > columns - values[0] || values[3] > rows - values[1])) {
        status = fail(host, context, "tui_ffi::window_create rectangle is outside the terminal");
    }
    if (status == COG_OK && state->window_count >= MAX_WINDOWS) {
        status = fail(host, context, "tui_ffi::window_create reached the 32-window limit");
    }
    if (status == COG_OK && state->next_window_id <= 0) {
        status = fail(host, context, "tui_ffi::window_create exhausted window identifiers");
    }
    if (status == COG_OK) {
        WINDOW *window = newwin(values[3], values[2], values[1], values[0]);
        if (window == NULL) {
            status = fail(host, context, "tui_ffi::window_create could not allocate a window");
        } else {
            const int id = state->next_window_id;
            state->next_window_id = id == INT_MAX ? 0 : id + 1;
            (void)keypad(window, TRUE);
            state->windows[state->window_count++] = (TuiWindow){id, window};
            status = make_int(host, context, id, output);
        }
    }
    return end_call(status);
}

static CogStatus window_destroy_callback(void *pointer, const CogHostV3 *host,
                                         void *context, const CogHandle *arguments,
                                         size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 1, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int id = 0;
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 1, &id,
                           "tui_ffi::window_destroy expects an integer handle");
    }
    size_t index = 0;
    TuiWindow *entry = NULL;
    if (status == COG_OK) {
        for (; index < state->window_count; ++index) {
            if (state->windows[index].id == id) {
                entry = &state->windows[index];
                break;
            }
        }
        if (entry == NULL) {
            status = fail(host, context, "tui_ffi::window_destroy received a stale handle");
        }
    }
    if (status == COG_OK && delwin(entry->window) == ERR) {
        status = fail(host, context, "tui_ffi::window_destroy could not release the window");
    }
    if (status == COG_OK) {
        remove_window_slot(state, index);
        status = make_nil(host, context, output);
    }
    return end_call(status);
}

static CogStatus window_move_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 3, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int values[3] = {0};
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 3, values,
                           "tui_ffi::window_move expects handle, x, and y integers");
    }
    TuiWindow *entry = status == COG_OK ? find_window(state, values[0]) : NULL;
    if (status == COG_OK && entry == NULL) {
        status = fail(host, context, "tui_ffi::window_move received a stale handle");
    }
    if (status == COG_OK) {
        int rows = 0;
        int columns = 0;
        int height = 0;
        int width = 0;
        getmaxyx(stdscr, rows, columns);
        getmaxyx(entry->window, height, width);
        if (values[1] < 0 || values[2] < 0 || values[1] >= columns ||
            values[2] >= rows || width > columns - values[1] ||
            height > rows - values[2]) {
            status = fail(host, context, "tui_ffi::window_move rectangle is outside the terminal");
        } else if (mvwin(entry->window, values[2], values[1]) == ERR) {
            status = fail(host, context, "tui_ffi::window_move could not move the window");
        }
    }
    if (status == COG_OK) status = make_nil(host, context, output);
    return end_call(status);
}

static CogStatus window_resize_callback(void *pointer, const CogHostV3 *host,
                                        void *context, const CogHandle *arguments,
                                        size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 3, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int values[3] = {0};
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 3, values,
                           "tui_ffi::window_resize expects handle, width, and height integers");
    }
    TuiWindow *entry = status == COG_OK ? find_window(state, values[0]) : NULL;
    if (status == COG_OK && entry == NULL) {
        status = fail(host, context, "tui_ffi::window_resize received a stale handle");
    }
    if (status == COG_OK) {
        int rows = 0;
        int columns = 0;
        int y = 0;
        int x = 0;
        getmaxyx(stdscr, rows, columns);
        getbegyx(entry->window, y, x);
        if (values[1] < 2 || values[2] < 2 || x >= columns || y >= rows ||
            values[1] > columns - x || values[2] > rows - y) {
            status = fail(host, context, "tui_ffi::window_resize rectangle is outside the terminal");
        } else if (wresize(entry->window, values[2], values[1]) == ERR) {
            status = fail(host, context, "tui_ffi::window_resize could not resize the window");
        }
    }
    if (status == COG_OK) status = make_nil(host, context, output);
    return end_call(status);
}

static CogStatus window_clear_callback(void *pointer, const CogHostV3 *host,
                                       void *context, const CogHandle *arguments,
                                       size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 1, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int id = 0;
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 1, &id,
                           "tui_ffi::window_clear expects an integer handle");
    }
    TuiWindow *entry = status == COG_OK ? find_window(state, id) : NULL;
    if (status == COG_OK && entry == NULL) {
        status = fail(host, context, "tui_ffi::window_clear received a stale handle");
    }
    if (status == COG_OK &&
        (werase(entry->window) == ERR ||
         !set_style(state, entry->window, DEFAULT_COLOR, DEFAULT_COLOR, 0))) {
        status = fail(host, context, "tui_ffi::window_clear could not clear the window");
    }
    if (status == COG_OK) status = make_nil(host, context, output);
    return end_call(status);
}

static CogStatus window_raise_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 1, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int id = 0;
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 1, &id,
                           "tui_ffi::window_raise expects an integer handle");
    }
    size_t index = 0;
    if (status == COG_OK) {
        for (; index < state->window_count; ++index) {
            if (state->windows[index].id == id) break;
        }
        if (index == state->window_count) {
            status = fail(host, context, "tui_ffi::window_raise received a stale handle");
        }
    }
    if (status == COG_OK) {
        const TuiWindow entry = state->windows[index];
        for (size_t current = index + 1; current < state->window_count; ++current) {
            state->windows[current - 1] = state->windows[current];
        }
        state->windows[state->window_count - 1] = entry;
        status = make_nil(host, context, output);
    }
    return end_call(status);
}

static CogStatus window_text_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 7, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int values[6] = {0};
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 3, values,
                           "tui_ffi::window_text expects integer handle, x, and y");
    }
    if (status == COG_OK) {
        status = read_ints(host, context, arguments + 4, 3, values + 3,
                           "tui_ffi::window_text style values must be integers");
    }
    TuiWindow *entry = status == COG_OK ? find_window(state, values[0]) : NULL;
    if (status == COG_OK && entry == NULL) {
        status = fail(host, context, "tui_ffi::window_text received a stale handle");
    }
    if (status == COG_OK) {
        status = draw_text_on(state, host, context, entry->window, values[1],
                              values[2], arguments[3], values[3], values[4],
                              values[5], output);
    }
    return end_call(status);
}

static CogStatus window_border_callback(void *pointer, const CogHostV3 *host,
                                        void *context, const CogHandle *arguments,
                                        size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 4, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    int values[4] = {0};
    if (status == COG_OK) {
        status = read_ints(host, context, arguments, 4, values,
                           "tui_ffi::window_border expects handle and style integers");
    }
    TuiWindow *entry = status == COG_OK ? find_window(state, values[0]) : NULL;
    if (status == COG_OK && entry == NULL) {
        status = fail(host, context, "tui_ffi::window_border received a stale handle");
    }
    if (status == COG_OK) {
        int height = 0;
        int width = 0;
        getmaxyx(entry->window, height, width);
        status = draw_border_on(state, host, context, entry->window, 0, 0,
                                width, height, values[1], values[2], values[3],
                                output);
    }
    return end_call(status);
}

static CogStatus present_callback(void *pointer, const CogHostV3 *host,
                                  void *context, const CogHandle *arguments,
                                  size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK && touchwin(stdscr) == ERR) {
        status = fail(host, context, "tui::present could not prepare the base screen");
    }
    if (status == COG_OK && wnoutrefresh(stdscr) == ERR) {
        status = fail(host, context, "tui::present could not stage the base screen");
    }
    for (size_t index = 0; status == COG_OK && index < state->window_count; ++index) {
        WINDOW *window = state->windows[index].window;
        if (touchwin(window) == ERR || wnoutrefresh(window) == ERR) {
            status = fail(host, context, "tui::present could not stage a window");
        }
    }
    if (status == COG_OK && doupdate() == ERR) {
        status = fail(host, context, "tui::present could not update the terminal");
    }
    if (status == COG_OK) status = make_nil(host, context, output);
    return end_call(status);
}

static CogStatus poll_key_callback(void *pointer, const CogHostV3 *host,
                                   void *context, const CogHandle *arguments,
                                   size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK) {
        clear_event(state);
        wint_t key = 0;
        const int read_status = wget_wch(stdscr, &key);
        int value = -1;
        if (read_status == KEY_CODE_YES) {
            if (key == KEY_MOUSE && state->mouse_mask != 0) {
                MEVENT event = {0};
                if (getmouse(&event) == ERR) {
                    status = fail(host, context, "tui::poll_key could not consume a mouse event");
                } else {
                    value = -1;
                }
            } else {
                value = map_key(key);
            }
        } else if (read_status == OK) {
            if (key > 0x10ffff || (key >= 0xd800 && key <= 0xdfff)) {
                status = fail(host, context, "tui::poll_key received an invalid Unicode value");
            } else {
                value = (int)key;
            }
        } else if (read_status != ERR) {
            status = fail(host, context, "tui::poll_key could not read terminal input");
        }
        if (status == COG_OK) status = make_int(host, context, value, output);
    }
    return end_call(status);
}

static CogStatus poll_event_callback(void *pointer, const CogHostV3 *host,
                                     void *context, const CogHandle *arguments,
                                     size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK) {
        clear_event(state);
        wint_t key = 0;
        const int read_status = wget_wch(stdscr, &key);
        if (read_status == KEY_CODE_YES && key == KEY_MOUSE && state->mouse_mask != 0) {
            MEVENT event = {0};
            if (getmouse(&event) == ERR) {
                status = fail(host, context, "tui_ffi::poll_event could not read mouse data");
            } else {
                state->event_kind = EVENT_MOUSE;
                state->event_x = event.x;
                state->event_y = event.y;
                state->event_button = map_mouse_button(event.bstate);
                state->event_modifiers = map_mouse_modifiers(event.bstate);
            }
        } else if (read_status == KEY_CODE_YES) {
            state->event_code = map_key(key);
            state->event_kind = state->event_code == KEY_BASE + 11
                                    ? EVENT_RESIZE
                                    : EVENT_KEY;
        } else if (read_status == OK) {
            if (key > 0x10ffff || (key >= 0xd800 && key <= 0xdfff)) {
                status = fail(host, context, "tui_ffi::poll_event received an invalid Unicode value");
            } else {
                state->event_kind = EVENT_KEY;
                state->event_code = (int)key;
            }
        } else if (read_status != ERR) {
            status = fail(host, context, "tui_ffi::poll_event could not read terminal input");
        }
        if (status == COG_OK) {
            status = make_int(host, context, state->event_kind, output);
        }
    }
    return end_call(status);
}

enum { EVENT_FIELD_CODE, EVENT_FIELD_X, EVENT_FIELD_Y,
       EVENT_FIELD_BUTTON, EVENT_FIELD_MODIFIERS };

/* Scalar getters share the last poll snapshot; the next key/event poll replaces it. */
static CogStatus event_field_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output, int field) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK) {
        int value = 0;
        switch (field) {
            case EVENT_FIELD_CODE: value = state->event_code; break;
            case EVENT_FIELD_X: value = state->event_x; break;
            case EVENT_FIELD_Y: value = state->event_y; break;
            case EVENT_FIELD_BUTTON: value = state->event_button; break;
            case EVENT_FIELD_MODIFIERS: value = state->event_modifiers; break;
            default: status = COG_INVALID; break;
        }
        if (status == COG_OK) status = make_int(host, context, value, output);
    }
    return end_call(status);
}

static CogStatus event_code_callback(void *pointer, const CogHostV3 *host,
                                     void *context, const CogHandle *arguments,
                                     size_t count, CogHandle *output) {
    return event_field_callback(pointer, host, context, arguments, count,
                                output, EVENT_FIELD_CODE);
}

static CogStatus event_x_callback(void *pointer, const CogHostV3 *host,
                                  void *context, const CogHandle *arguments,
                                  size_t count, CogHandle *output) {
    return event_field_callback(pointer, host, context, arguments, count,
                                output, EVENT_FIELD_X);
}

static CogStatus event_y_callback(void *pointer, const CogHostV3 *host,
                                  void *context, const CogHandle *arguments,
                                  size_t count, CogHandle *output) {
    return event_field_callback(pointer, host, context, arguments, count,
                                output, EVENT_FIELD_Y);
}

static CogStatus event_button_callback(void *pointer, const CogHostV3 *host,
                                      void *context, const CogHandle *arguments,
                                      size_t count, CogHandle *output) {
    return event_field_callback(pointer, host, context, arguments, count,
                                output, EVENT_FIELD_BUTTON);
}

static CogStatus event_modifiers_callback(void *pointer, const CogHostV3 *host,
                                          void *context, const CogHandle *arguments,
                                          size_t count, CogHandle *output) {
    return event_field_callback(pointer, host, context, arguments, count,
                                output, EVENT_FIELD_MODIFIERS);
}

static CogStatus mouse_available_callback(void *pointer, const CogHostV3 *host,
                                          void *context, const CogHandle *arguments,
                                          size_t count, CogHandle *output) {
    TuiState *state = pointer;
    CogStatus status = begin_call(state, host, context, arguments, count, 0, output);
    if (status != COG_OK) return status;
    status = require_open(state, host, context);
    if (status == COG_OK) {
        status = make_int(host, context, state->mouse_mask != 0, output);
    }
    return end_call(status);
}

static CogStatus create(void **output) {
    if (output == NULL) return COG_INVALID;
    TuiState *state = calloc(1, sizeof(*state));
    if (state == NULL) return COG_FAILURE;
    state->next_color_pair = 1;
    state->next_window_id = 1;
    *output = state;
    return COG_OK;
}

static void destroy(void *pointer) {
    TuiState *state = pointer;
    if (state == NULL) return;
    if (pthread_mutex_lock(&terminal_mutex) == 0) {
        (void)close_terminal(state);
        (void)pthread_mutex_unlock(&terminal_mutex);
    }
    free(state->saved_locale);
    free(state);
}

static const uint8_t text_parameters[] = {COG_INT, COG_INT, COG_STR, COG_INT};
static const uint8_t styled_text_parameters[] = {
    COG_INT, COG_INT, COG_STR, COG_INT, COG_INT, COG_INT,
};
static const uint8_t border_parameters[] = {
    COG_INT, COG_INT, COG_INT, COG_INT, COG_INT,
};
static const uint8_t styled_border_parameters[] = {
    COG_INT, COG_INT, COG_INT, COG_INT, COG_INT, COG_INT, COG_INT,
};
static const uint8_t one_int_parameter[] = {COG_INT};
static const uint8_t three_int_parameters[] = {COG_INT, COG_INT, COG_INT};
static const uint8_t four_int_parameters[] = {
    COG_INT, COG_INT, COG_INT, COG_INT,
};
static const uint8_t window_text_parameters[] = {
    COG_INT, COG_INT, COG_INT, COG_STR, COG_INT, COG_INT, COG_INT,
};

#define FUNCTION(name_text, parameter_types, parameter_count, result_type, effect_flags, callback) \
    { \
        .size = sizeof(CogFunctionV3), \
        .name = {(const uint8_t *)(name_text), sizeof(name_text) - 1}, \
        .parameters = {(parameter_types), (parameter_count)}, \
        .result = (result_type), \
        .asynchronous = 0, \
        .effects = (effect_flags), \
        .mutations = 0, \
        .invoke = (callback), \
    }

static const CogFunctionV3 functions[] = {
    FUNCTION("tui_ffi::open", NULL, 0, COG_NIL, COG_INPUT | COG_OUTPUT, open_callback),
    FUNCTION("tui_ffi::close", NULL, 0, COG_NIL, COG_OUTPUT, close_callback),
    FUNCTION("tui_ffi::width", NULL, 0, COG_INT, COG_INPUT, width_callback),
    FUNCTION("tui_ffi::height", NULL, 0, COG_INT, COG_INPUT, height_callback),
    FUNCTION("tui_ffi::clear", NULL, 0, COG_NIL, COG_OUTPUT, clear_callback),
    FUNCTION("tui_ffi::text", text_parameters, sizeof(text_parameters), COG_NIL,
             COG_OUTPUT, text_callback),
    FUNCTION("tui_ffi::styled_text", styled_text_parameters,
             sizeof(styled_text_parameters), COG_NIL, COG_OUTPUT,
             styled_text_callback),
    FUNCTION("tui_ffi::border", border_parameters, sizeof(border_parameters), COG_NIL,
             COG_OUTPUT, border_callback),
    FUNCTION("tui_ffi::styled_border", styled_border_parameters,
             sizeof(styled_border_parameters), COG_NIL, COG_OUTPUT,
             styled_border_callback),
    FUNCTION("tui_ffi::window_create", four_int_parameters,
             sizeof(four_int_parameters), COG_INT, COG_INPUT | COG_OUTPUT,
             window_create_callback),
    FUNCTION("tui_ffi::window_destroy", one_int_parameter,
             sizeof(one_int_parameter), COG_NIL, COG_OUTPUT,
             window_destroy_callback),
    FUNCTION("tui_ffi::window_move", three_int_parameters,
             sizeof(three_int_parameters), COG_NIL, COG_INPUT | COG_OUTPUT,
             window_move_callback),
    FUNCTION("tui_ffi::window_resize", three_int_parameters,
             sizeof(three_int_parameters), COG_NIL, COG_INPUT | COG_OUTPUT,
             window_resize_callback),
    FUNCTION("tui_ffi::window_clear", one_int_parameter,
             sizeof(one_int_parameter), COG_NIL, COG_OUTPUT,
             window_clear_callback),
    FUNCTION("tui_ffi::window_raise", one_int_parameter,
             sizeof(one_int_parameter), COG_NIL, COG_OUTPUT,
             window_raise_callback),
    FUNCTION("tui_ffi::window_text", window_text_parameters,
             sizeof(window_text_parameters), COG_NIL, COG_OUTPUT,
             window_text_callback),
    FUNCTION("tui_ffi::window_border", four_int_parameters,
             sizeof(four_int_parameters), COG_NIL, COG_OUTPUT,
             window_border_callback),
    FUNCTION("tui_ffi::present", NULL, 0, COG_NIL, COG_OUTPUT, present_callback),
    FUNCTION("tui_ffi::poll_key", NULL, 0, COG_INT, COG_INPUT, poll_key_callback),
    FUNCTION("tui_ffi::poll_event", NULL, 0, COG_INT, COG_INPUT,
             poll_event_callback),
    FUNCTION("tui_ffi::event_code", NULL, 0, COG_INT, COG_INPUT,
             event_code_callback),
    FUNCTION("tui_ffi::event_x", NULL, 0, COG_INT, COG_INPUT,
             event_x_callback),
    FUNCTION("tui_ffi::event_y", NULL, 0, COG_INT, COG_INPUT,
             event_y_callback),
    FUNCTION("tui_ffi::event_button", NULL, 0, COG_INT, COG_INPUT,
             event_button_callback),
    FUNCTION("tui_ffi::event_modifiers", NULL, 0, COG_INT, COG_INPUT,
             event_modifiers_callback),
    FUNCTION("tui_ffi::mouse_available", NULL, 0, COG_INT, COG_INPUT,
             mouse_available_callback),
};

static const CogPluginV3 plugin = {
    sizeof(CogPluginV3), COG_ABI_VERSION,
    sizeof(functions) / sizeof(functions[0]), functions, create, destroy,
};

COG_EXPORT const CogPluginV3 *cog_plugin_v3(void) {
    return &plugin;
}
