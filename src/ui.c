#define _XOPEN_SOURCE_EXTENDED 1

#include "workwatcher/ui.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#if defined(__has_include)
#if __has_include(<ncursesw/ncurses.h>)
#include <ncursesw/ncurses.h>
#else
#include <ncurses.h>
#endif
#else
#include <ncurses.h>
#endif

#include "workwatcher/config.h"
#include "workwatcher/frames.h"
#include "workwatcher/version.h"

#define LABEL_WORK "Работа"
#define LABEL_HOME "Дом"

#define HINT_LINE  "Клавиша/мышь — сменить режим"
#define EXIT_LABEL "[ Выход ]"

/* Строки полноэкранного окна:
 * 0 заголовок, 1 разделитель, 2..H-3 арт (таймеры поверх арта),
 * H-2 разделитель, H-1 статус. */
#define CHROME_TOP_ROWS 2
#define CHROME_BOT_ROWS 2

#define PAIR_BG           1
#define PAIR_WINDOW       2
#define PAIR_TITLE        3
#define PAIR_ACTIVE       4
#define PAIR_IDLE         5
#define PAIR_STATUS       6
#define PAIR_BUTTON       7
#define PAIR_BUTTON_HOVER 8

#define OSC_POINTER_ARROW "\033]22;default\007"
#define OSC_POINTER_HAND  "\033]22;pointer\007"

#define MOUSE_ENABLE  "\033[?1000h\033[?1003h\033[?1006h"
#define MOUSE_DISABLE "\033[?1006l\033[?1003l\033[?1000l"

static int g_ui_active = 0;
static int g_colors = 0;
static int g_exit_hit_valid = 0;
static int g_exit_hovered = 0;
static int g_pointer_is_hand = 0;
static ww_rect_t g_exit_hit;

static int g_bg_enabled = 1;
static int g_bg_animate = 1; /* анимация только в режиме «Работа» (и если не --no-bg) */
static int g_seq_pos = 0;
static int g_shown_frame = -1;
static int g_full_art = 1;
static int g_off_y = 0;
static int g_off_x = 0;
static int g_art_h = 0;
static int g_art_w = 0;
static struct timespec g_frame_deadline;

static WINDOW *g_ui_win = NULL;
static WINDOW *g_art_win = NULL; /* derwin внутри клиентской области */

static unsigned char g_inbuf[WW_INPUT_BUFFER_SIZE * 2U];
static size_t g_inlen = 0;

static size_t clamp_length(int written, size_t size)
{
    if (written < 0) {
        return 0;
    }
    if ((size_t)written >= size) {
        return size > 0 ? size - 1 : 0;
    }
    return (size_t)written;
}

size_t ww_ui_format_duration(double seconds, char *buf, size_t size)
{
    long total = seconds > 0.0 ? (long)seconds : 0L;
    long hours = total / WW_SECONDS_PER_HOUR;
    long minutes = (total % WW_SECONDS_PER_HOUR) / WW_SECONDS_PER_MINUTE;
    long secs = total % WW_SECONDS_PER_MINUTE;

    int written = snprintf(buf, size, "%02ld:%02ld:%02ld", hours, minutes, secs);
    return clamp_length(written, size);
}

size_t ww_ui_format_finish_line(double work_seconds, double now_realtime, char *buf, size_t size)
{
    double remaining = (double)WW_WORKDAY_SECONDS - work_seconds;
    if (remaining <= 0.0) {
        return clamp_length(snprintf(buf, size, "Работа закончена!"), size);
    }

    time_t finish_time = (time_t)(now_realtime + remaining);
    struct tm tm_finish;
    localtime_r(&finish_time, &tm_finish);

    int written = snprintf(buf, size, "Работа закончится: %02d:%02d:%02d", tm_finish.tm_hour,
                           tm_finish.tm_min, tm_finish.tm_sec);
    return clamp_length(written, size);
}

void ww_ui_set_background_enabled(int enabled)
{
    g_bg_enabled = enabled ? 1 : 0;
}

static size_t utf8_cols(const char *s)
{
    size_t cols = 0;
    mbstate_t st;
    memset(&st, 0, sizeof st);

    while (*s != '\0') {
        wchar_t wc;
        size_t n = mbrtowc(&wc, s, (size_t)MB_CUR_MAX, &st);
        if (n == (size_t)-1 || n == (size_t)-2) {
            ++cols;
            ++s;
            memset(&st, 0, sizeof st);
            continue;
        }
        if (n == 0) {
            break;
        }
        int w = wcwidth(wc);
        cols += (w > 0) ? (size_t)w : 1U;
        s += n;
    }
    return cols;
}

static void mono_now(struct timespec *ts)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static long long timespec_diff_ms(const struct timespec *later, const struct timespec *earlier)
{
    return (later->tv_sec - earlier->tv_sec) * 1000LL +
           (later->tv_nsec - earlier->tv_nsec) / 1000000LL;
}

static void timespec_add_ms(struct timespec *ts, long ms)
{
    ts->tv_sec += ms / 1000L;
    ts->tv_nsec += (ms % 1000L) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void setup_colors(void)
{
    g_colors = 0;
    if (!has_colors()) {
        return;
    }
    if (start_color() == ERR) {
        return;
    }
    g_colors = 1;

    /* Арт внутри окна: приглушённый на синем фоне DOS. */
    short bg_fg = (COLORS >= 256) ? (short)250 : (short)COLOR_CYAN;
    if (init_pair(PAIR_BG, bg_fg, COLOR_BLUE) == ERR) {
        init_pair(PAIR_BG, COLOR_CYAN, COLOR_BLUE);
    }

    init_pair(PAIR_WINDOW, COLOR_WHITE, COLOR_BLUE);
    init_pair(PAIR_TITLE, COLOR_BLACK, COLOR_CYAN);
    init_pair(PAIR_ACTIVE, COLOR_YELLOW, COLOR_BLUE);
    init_pair(PAIR_IDLE, COLOR_CYAN, COLOR_BLUE);
    init_pair(PAIR_STATUS, COLOR_BLACK, COLOR_CYAN);
    init_pair(PAIR_BUTTON, COLOR_BLACK, COLOR_WHITE);
    init_pair(PAIR_BUTTON_HOVER, COLOR_BLACK, COLOR_YELLOW);
}

static void write_sequence(const char *seq, size_t len)
{
    while (len > 0) {
        ssize_t written = write(STDOUT_FILENO, seq, len);
        if (written <= 0) {
            return;
        }
        seq += written;
        len -= (size_t)written;
    }
}

static void apply_pointer_shape(int hand)
{
    if (hand == g_pointer_is_hand) {
        return;
    }
    g_pointer_is_hand = hand;
    const char *seq = hand ? OSC_POINTER_HAND : OSC_POINTER_ARROW;
    write_sequence(seq, strlen(seq));
}

static void force_pointer_shape(int hand)
{
    g_pointer_is_hand = !hand;
    apply_pointer_shape(hand);
}

static int exit_button_contains(int col, int row)
{
    if (!g_exit_hit_valid || col <= 0 || row <= 0) {
        return 0;
    }
    return col >= g_exit_hit.col_min && col <= g_exit_hit.col_max && row >= g_exit_hit.row_min &&
           row <= g_exit_hit.row_max;
}

static void update_exit_hover(int col, int row)
{
    int hovered = exit_button_contains(col, row);
    if (hovered == g_exit_hovered) {
        return;
    }
    g_exit_hovered = hovered;
    apply_pointer_shape(hovered);
}

static void destroy_layers(void)
{
    if (g_art_win != NULL) {
        delwin(g_art_win);
        g_art_win = NULL;
    }
    if (g_ui_win != NULL) {
        delwin(g_ui_win);
        g_ui_win = NULL;
    }
}

static int create_layers(void)
{
    destroy_layers();

    if (LINES <= 0 || COLS <= 0) {
        return 0;
    }

    g_ui_win = newwin(LINES, COLS, 0, 0);
    if (g_ui_win == NULL) {
        return 0;
    }
    leaveok(g_ui_win, TRUE);
    if (g_colors) {
        wbkgd(g_ui_win, (chtype)COLOR_PAIR(PAIR_WINDOW) | (chtype)' ');
    }

    g_art_h = 0;
    g_art_w = 0;
    g_art_win = NULL;

    if (LINES > CHROME_TOP_ROWS + CHROME_BOT_ROWS && COLS > 2) {
        g_art_h = LINES - CHROME_TOP_ROWS - CHROME_BOT_ROWS;
        g_art_w = COLS - 2;
        g_art_win = derwin(g_ui_win, g_art_h, g_art_w, CHROME_TOP_ROWS, 1);
        if (g_art_win == NULL) {
            destroy_layers();
            return 0;
        }
        leaveok(g_art_win, TRUE);
        if (g_colors) {
            wbkgd(g_art_win, (chtype)COLOR_PAIR(PAIR_BG) | (chtype)' ');
        }
        g_off_y = (g_art_h - WW_BG_FRAME_HEIGHT) / 2;
        g_off_x = (g_art_w - WW_BG_FRAME_WIDTH) / 2;
    }

    g_full_art = 1;
    g_shown_frame = -1;
    return 1;
}

static void put_art_cell(int y, int x, wchar_t ch)
{
    cchar_t cc;
    wchar_t wbuf[2];

    wbuf[0] = ch;
    wbuf[1] = L'\0';
    if (g_colors) {
        setcchar(&cc, wbuf, (attr_t)A_DIM, PAIR_BG, NULL);
    } else {
        setcchar(&cc, wbuf, (attr_t)A_DIM, 0, NULL);
    }
    mvwadd_wch(g_art_win, y, x, &cc);
}

static int current_frame_index(void)
{
    if (!g_bg_animate) {
        return WW_BG_FRAME_IDLE;
    }
    return ww_bg_sequence[g_seq_pos];
}

static void draw_art(int full)
{
    if (g_art_win == NULL) {
        return;
    }

    const int frame = current_frame_index();
    const int prev = g_shown_frame;

    if (full) {
        werase(g_art_win);
        if (g_colors) {
            wbkgd(g_art_win, (chtype)COLOR_PAIR(PAIR_BG) | (chtype)' ');
        }
    }

    for (int row = 0; row < WW_BG_FRAME_HEIGHT; ++row) {
        const int y = g_off_y + row;
        if (y < 0 || y >= g_art_h) {
            continue;
        }
        const wchar_t *cur = ww_bg_frames[frame][row];
        const wchar_t *old = (prev >= 0) ? ww_bg_frames[prev][row] : NULL;

        for (int col = 0; col < WW_BG_FRAME_WIDTH; ++col) {
            const int x = g_off_x + col;
            if (x < 0 || x >= g_art_w) {
                continue;
            }
            if (!full && old != NULL && cur[col] == old[col]) {
                continue;
            }
            put_art_cell(y, x, cur[col]);
        }
    }

    g_shown_frame = frame;
    g_full_art = 0;
}

static void advance_art_if_due(void)
{
    if (!g_bg_animate) {
        return;
    }

    struct timespec now;
    mono_now(&now);
    if (timespec_diff_ms(&now, &g_frame_deadline) < 0) {
        return;
    }

    g_seq_pos = (g_seq_pos + 1) % WW_BG_SEQUENCE_LEN;
    do {
        timespec_add_ms(&g_frame_deadline, WW_BG_FRAME_MS);
    } while (timespec_diff_ms(&now, &g_frame_deadline) >= 0);
}

static void set_win_pair(WINDOW *win, int pair)
{
    if (g_colors) {
        wattrset(win, (int)COLOR_PAIR(pair));
    } else {
        wattrset(win, A_NORMAL);
    }
}

static void draw_box(WINDOW *win, int top, int left, int h, int w, int pair)
{
    set_win_pair(win, pair);

    mvwaddch(win, top, left, ACS_ULCORNER);
    mvwaddch(win, top, left + w - 1, ACS_URCORNER);
    mvwaddch(win, top + h - 1, left, ACS_LLCORNER);
    mvwaddch(win, top + h - 1, left + w - 1, ACS_LRCORNER);

    for (int col = 1; col < w - 1; ++col) {
        mvwaddch(win, top, left + col, ACS_HLINE);
        mvwaddch(win, top + h - 1, left + col, ACS_HLINE);
    }
    for (int row = 1; row < h - 1; ++row) {
        mvwaddch(win, top + row, left, ACS_VLINE);
        mvwaddch(win, top + row, left + w - 1, ACS_VLINE);
    }
}

static void draw_hline_tee(WINDOW *win, int y, int left, int w, int pair)
{
    set_win_pair(win, pair);
    mvwaddch(win, y, left, ACS_LTEE);
    mvwaddch(win, y, left + w - 1, ACS_RTEE);
    for (int col = 1; col < w - 1; ++col) {
        mvwaddch(win, y, left + col, ACS_HLINE);
    }
}

static void put_clipped(WINDOW *win, int y, int x, int width, int pair, const char *text)
{
    set_win_pair(win, pair);
    wmove(win, y, x);
    for (int i = 0; i < width; ++i) {
        waddch(win, ' ');
    }

    wmove(win, y, x);
    size_t cols = 0;
    mbstate_t st;
    memset(&st, 0, sizeof st);
    const char *s = text;

    while (*s != '\0' && cols < (size_t)width) {
        wchar_t wc;
        size_t n = mbrtowc(&wc, s, (size_t)MB_CUR_MAX, &st);
        if (n == (size_t)-1 || n == (size_t)-2 || n == 0) {
            break;
        }
        int w = wcwidth(wc);
        if (w < 0) {
            w = 1;
        }
        if (cols + (size_t)w > (size_t)width) {
            break;
        }
        waddnstr(win, s, (int)n);
        cols += (size_t)w;
        s += n;
    }
}

static void draw_title(WINDOW *win, int w, const char *title)
{
    int inner = w - 2;
    size_t title_cols = utf8_cols(title);
    if (title_cols > (size_t)inner) {
        title_cols = (size_t)inner;
    }
    int pad = (inner - (int)title_cols) / 2;

    set_win_pair(win, PAIR_TITLE);
    wmove(win, 0, 1);
    for (int i = 0; i < inner; ++i) {
        waddch(win, ' ');
    }
    put_clipped(win, 0, 1 + pad, inner - pad, PAIR_TITLE, title);
}

static void draw_mode_line(WINDOW *win, int y, int x, const char *label, const char *value,
                           int active)
{
    int pair = active ? PAIR_ACTIVE : PAIR_IDLE;
    const char *mark = active ? ">" : " ";

    set_win_pair(win, pair);
    mvwaddstr(win, y, x, mark);
    mvwaddstr(win, y, x + 2, label);
    mvwaddstr(win, y, x + 10, value);
}

static void draw_exit_button(WINDOW *win, int y, int x)
{
    const int width = (int)utf8_cols(EXIT_LABEL);
    const int pair = g_exit_hovered ? PAIR_BUTTON_HOVER : PAIR_BUTTON;

    if (g_colors) {
        attr_t attrs = (attr_t)COLOR_PAIR(pair);
        if (g_exit_hovered) {
            attrs |= (attr_t)A_BOLD;
        }
        wattrset(win, (int)attrs);
    } else if (g_exit_hovered) {
        wattrset(win, A_REVERSE | A_BOLD);
    }
    mvwaddstr(win, y, x, EXIT_LABEL);
    if (!g_colors && g_exit_hovered) {
        wattrset(win, A_NORMAL);
    }

    /* Полноэкранное окно в (0,0): локальные координаты = экранные. */
    g_exit_hit.col_min = x + 1;
    g_exit_hit.col_max = x + width;
    g_exit_hit.row_min = y + 1;
    g_exit_hit.row_max = y + 1;
    g_exit_hit_valid = 1;
}

static void commit_screen(void)
{
    wnoutrefresh(g_ui_win);
    doupdate();
    write_sequence(MOUSE_ENABLE, sizeof MOUSE_ENABLE - 1);
}

ww_status_t ww_ui_init(void)
{
    if (g_ui_active) {
        return WW_OK;
    }

    setlocale(LC_ALL, "");

    if (initscr() == NULL) {
        return WW_ERR_TERMINAL_IO;
    }

    raw();
    noecho();
    nonl();
    curs_set(0);
    keypad(stdscr, FALSE);
    leaveok(stdscr, TRUE);
    flushinp();

    mousemask((mmask_t)(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION), NULL);
    mouseinterval(0);
    write_sequence(MOUSE_ENABLE, sizeof MOUSE_ENABLE - 1);

    setup_colors();
    force_pointer_shape(0);

    g_bg_animate = g_bg_enabled;
    g_seq_pos = 0;
    g_shown_frame = -1;
    g_full_art = 1;
    mono_now(&g_frame_deadline);
    timespec_add_ms(&g_frame_deadline, WW_BG_FRAME_MS);

    if (!create_layers()) {
        endwin();
        return WW_ERR_TERMINAL_IO;
    }

    g_exit_hit_valid = 0;
    g_exit_hovered = 0;
    g_inlen = 0;
    g_ui_active = 1;
    return WW_OK;
}

void ww_ui_shutdown(void)
{
    if (!g_ui_active) {
        return;
    }
    force_pointer_shape(0);
    write_sequence(MOUSE_DISABLE, sizeof MOUSE_DISABLE - 1);
    mousemask((mmask_t)0, NULL);
    destroy_layers();
    endwin();
    g_ui_active = 0;
    g_colors = 0;
    g_exit_hit_valid = 0;
    g_exit_hovered = 0;
    g_inlen = 0;
    g_shown_frame = -1;
}

void ww_ui_render(const ww_tracker_t *projected, ww_mode_t active, double now_realtime)
{
    char work_buf[WW_UI_DURATION_BUFSIZE];
    char home_buf[WW_UI_DURATION_BUFSIZE];
    char finish_buf[WW_UI_FINISH_BUFSIZE];
    char title[64];

    if (!g_ui_active || projected == NULL || g_ui_win == NULL) {
        return;
    }

    {
        int by = 0;
        int bx = 0;
        getmaxyx(g_ui_win, by, bx);
        if (by != LINES || bx != COLS) {
            if (!create_layers()) {
                return;
            }
        }
    }

    /* Анимация только в «Работе»; в «Доме» — статичный idle. */
    g_bg_animate = g_bg_enabled && (active == WW_MODE_WORK);
    if (!g_bg_animate) {
        g_seq_pos = 0;
    }
    advance_art_if_due();
    {
        const int frame = current_frame_index();
        if (g_full_art || frame != g_shown_frame) {
            draw_art(g_full_art);
        }
    }

    g_exit_hit_valid = 0;

    double work = ww_tracker_elapsed(projected, WW_MODE_WORK);
    double home = ww_tracker_elapsed(projected, WW_MODE_HOME);

    ww_ui_format_duration(work, work_buf, sizeof work_buf);
    ww_ui_format_duration(home, home_buf, sizeof home_buf);
    ww_ui_format_finish_line(work, now_realtime, finish_buf, sizeof finish_buf);

    const char *mode_label = (active == WW_MODE_HOME) ? LABEL_HOME : LABEL_WORK;
    snprintf(title, sizeof title, " %s - %s ", WW_APP_NAME, mode_label);

    const int win_h = LINES;
    const int win_w = COLS;

    if (win_h < 4 || win_w < 10) {
        put_clipped(g_ui_win, 0, 0, win_w, PAIR_WINDOW, title);
        if (win_h > 1) {
            put_clipped(g_ui_win, 1, 0, win_w, PAIR_ACTIVE, work_buf);
        }
        if (win_h > 2) {
            put_clipped(g_ui_win, 2, 0, win_w, PAIR_WINDOW, finish_buf);
        }
        if (win_h > 3 && win_w >= (int)utf8_cols(EXIT_LABEL)) {
            draw_exit_button(g_ui_win, 3, 0);
        }
        commit_screen();
        return;
    }

    /* Рамка и шапка/подвал. */
    draw_box(g_ui_win, 0, 0, win_h, win_w, PAIR_WINDOW);
    draw_title(g_ui_win, win_w, title);
    draw_hline_tee(g_ui_win, 1, 0, win_w, PAIR_WINDOW);

    /* Таймеры и время окончания — поверх арта, без заливки всей строки. */
    int cx = 2;
    int info_w = win_w - 4;
    if (info_w < 1) {
        info_w = 1;
    }
    const int overlay_y0 = CHROME_TOP_ROWS;
    if (win_h > overlay_y0 + CHROME_BOT_ROWS) {
        draw_mode_line(g_ui_win, overlay_y0, cx, LABEL_WORK, work_buf, active == WW_MODE_WORK);
        if (win_h > overlay_y0 + 1 + CHROME_BOT_ROWS) {
            draw_mode_line(g_ui_win, overlay_y0 + 1, cx, LABEL_HOME, home_buf,
                           active == WW_MODE_HOME);
        }
        if (win_h > overlay_y0 + 2 + CHROME_BOT_ROWS) {
            /* Ширина по тексту (+запас под смену длинной/короткой фразы). */
            int finish_cols = (int)utf8_cols(finish_buf);
            if (finish_cols < 28) {
                finish_cols = 28;
            }
            if (finish_cols > info_w) {
                finish_cols = info_w;
            }
            put_clipped(g_ui_win, overlay_y0 + 2, cx, finish_cols, PAIR_WINDOW, finish_buf);
        }
    }

    const int status_sep_y = win_h - 2;
    const int status_y = win_h - 1;
    draw_hline_tee(g_ui_win, status_sep_y, 0, win_w, PAIR_WINDOW);

    const int btn_w = (int)utf8_cols(EXIT_LABEL);
    const int btn_x = win_w - 1 - btn_w;
    const int hint_w = btn_x - 1 - 1;
    if (hint_w > 0) {
        put_clipped(g_ui_win, status_y, 1, hint_w, PAIR_STATUS, HINT_LINE);
    } else {
        put_clipped(g_ui_win, status_y, 1, win_w - 2, PAIR_STATUS, "");
    }
    if (btn_x > 0 && btn_x + btn_w < win_w) {
        draw_exit_button(g_ui_win, status_y, btn_x);
    }

    set_win_pair(g_ui_win, PAIR_WINDOW);
    mvwaddch(g_ui_win, status_y, 0, ACS_LLCORNER);
    mvwaddch(g_ui_win, status_y, win_w - 1, ACS_LRCORNER);

    commit_screen();
}

long ww_ui_next_wait_us(void)
{
    if (!g_ui_active || !g_bg_animate) {
        return WW_REFRESH_INTERVAL_US;
    }

    struct timespec now;
    mono_now(&now);
    long long remain_ms = -timespec_diff_ms(&now, &g_frame_deadline);
    if (remain_ms < 0) {
        remain_ms = 0;
    }
    if (remain_ms > (WW_REFRESH_INTERVAL_US / 1000L)) {
        remain_ms = WW_REFRESH_INTERVAL_US / 1000L;
    }
    return (long)remain_ms * 1000L;
}

static int wait_stdin(long timeout_us)
{
    if (timeout_us < 0L) {
        timeout_us = 0L;
    }
    struct timeval tv = {
        .tv_sec = timeout_us / 1000000L,
        .tv_usec = (suseconds_t)(timeout_us % 1000000L),
    };
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(STDIN_FILENO, &read_fds);
    return select(STDIN_FILENO + 1, &read_fds, NULL, NULL, &tv);
}

ww_input_event_t ww_ui_poll_input(long timeout_us)
{
    if (!g_ui_active) {
        return WW_INPUT_NONE;
    }

    long wait_us = (g_inlen > 0) ? WW_KEY_TAIL_US : timeout_us;
    if (wait_stdin(wait_us) > 0) {
        do {
            ssize_t n = read(STDIN_FILENO, g_inbuf + g_inlen, sizeof g_inbuf - g_inlen);
            if (n <= 0) {
                break;
            }
            g_inlen += (size_t)n;
        } while (g_inlen < sizeof g_inbuf && wait_stdin(WW_KEY_TAIL_US) > 0);
    }

    if (g_inlen == 0) {
        return WW_INPUT_NONE;
    }

    ww_mouse_info_t mouse;
    size_t consumed = 0;
    ww_input_event_t event =
        ww_input_parse(g_inbuf, g_inlen, g_exit_hit_valid ? &g_exit_hit : NULL, &mouse, &consumed);
    if (mouse.present) {
        update_exit_hover(mouse.col, mouse.row);
    }

    if (consumed >= g_inlen) {
        g_inlen = 0;
    } else if (consumed > 0) {
        memmove(g_inbuf, g_inbuf + consumed, g_inlen - consumed);
        g_inlen -= consumed;
    }

    return event;
}

void ww_ui_print_summary(const ww_tracker_t *tracker)
{
    char work_buf[WW_UI_DURATION_BUFSIZE];
    char home_buf[WW_UI_DURATION_BUFSIZE];

    ww_ui_format_duration(ww_tracker_elapsed(tracker, WW_MODE_WORK), work_buf, sizeof work_buf);
    ww_ui_format_duration(ww_tracker_elapsed(tracker, WW_MODE_HOME), home_buf, sizeof home_buf);

    printf("\nИтого — " LABEL_WORK ": %s, " LABEL_HOME ": %s\n", work_buf, home_buf);
    fflush(stdout);
}
