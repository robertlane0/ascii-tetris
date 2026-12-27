/*
 * at.c - ASCII Tetris for the terminal, written in ANSI C.
 *
 * The game engine is deliberately free of terminal dependencies so it can
 * be exercised by the built-in self-tests.  The terminal front end lives
 * further down in this file.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/select.h>

#define AT_VERSION "1.0.0"

/* ------------------------------------------------------------------ */
/* Board and piece geometry                                           */
/* ------------------------------------------------------------------ */

#define BOARD_W 10
#define VIEW_H 20
#define HIDDEN_ROWS 2
#define TOTAL_H (VIEW_H + HIDDEN_ROWS)

#define TYPE_COUNT 7
#define PIECE_I 0
#define PIECE_O 1
#define PIECE_T 2
#define PIECE_S 3
#define PIECE_Z 4
#define PIECE_J 5
#define PIECE_L 6

#define QUEUE_LEN 5
#define BAG_SIZE 7

#define LOCK_DELAY_MS 500
#define MAX_LOCK_RESETS 15
#define LINES_PER_LEVEL 10
#define MAX_LEVEL 99
#define MAX_START_LEVEL 15

typedef enum {
    GAME_PLAYING = 0,
    GAME_OVER = 1
} GameState;

typedef struct {
    unsigned char board[TOTAL_H][BOARD_W]; /* 0 = empty, otherwise piece + 1 */
    int cur_type;
    int cur_rot;
    int cur_x;
    int cur_y;
    int hold_type;                         /* -1 when the hold slot is empty */
    int can_hold;
    int next[QUEUE_LEN];
    int bag[BAG_SIZE];
    int bag_pos;
    unsigned long rng_state;

    int score;
    int lines;
    int level;
    int start_level;
    int pieces;
    int combo;

    int fall_timer;
    int lock_timer;
    int lock_resets;
    int grounded;
    GameState state;
} Game;

/* Rotation 0 of each piece, padded to a 4x4 box. */
static const char *const PIECE_SEED[TYPE_COUNT][4] = {
    { "....", "XXXX", "....", "...." }, /* I */
    { "XX",   "XX",   NULL,   NULL   }, /* O */
    { ".X.",  "XXX",  "...",  NULL   }, /* T */
    { ".XX",  "XX.",  "...",  NULL   }, /* S */
    { "XX.",  ".XX",  "...",  NULL   }, /* Z */
    { "X..",  "XXX",  "...",  NULL   }, /* J */
    { "..X",  "XXX",  "...",  NULL   }  /* L */
};

/* shapes[type][rotation][row][col] */
static unsigned char shapes[TYPE_COUNT][4][4][4];

static const int GRAVITY_MS[MAX_START_LEVEL + 1] = {
    0, 1000, 850, 700, 570, 460, 370, 290, 220, 160, 120, 85, 60, 45, 30, 20
};

static const int LINE_SCORES[5] = { 0, 100, 300, 500, 800 };

static int piece_size(int type)
{
    if (type == PIECE_I) {
        return 4;
    }
    if (type == PIECE_O) {
        return 2;
    }
    return 3;
}

static void pieces_init(void)
{
    int t;
    int rot;
    int r;
    int c;
    int n;
    const char *row;

    memset(shapes, 0, sizeof shapes);
    for (t = 0; t < TYPE_COUNT; t++) {
        n = piece_size(t);
        for (r = 0; r < n; r++) {
            row = PIECE_SEED[t][r];
            for (c = 0; c < n; c++) {
                if (row != NULL && (size_t)c < strlen(row) && row[c] == 'X') {
                    shapes[t][0][r][c] = 1;
                }
            }
        }
        for (rot = 1; rot < 4; rot++) {
            for (r = 0; r < n; r++) {
                for (c = 0; c < n; c++) {
                    shapes[t][rot][c][n - 1 - r] = shapes[t][rot - 1][r][c];
                }
            }
        }
    }
}

static int shape_cell(int type, int rot, int row, int col)
{
    if (type < 0 || type >= TYPE_COUNT || rot < 0 || rot >= 4) {
        return 0;
    }
    if (row < 0 || row >= 4 || col < 0 || col >= 4) {
        return 0;
    }
    return shapes[type][rot][row][col] != 0;
}

/* ------------------------------------------------------------------ */
/* Randomizer and next queue                                          */
/* ------------------------------------------------------------------ */

static unsigned long rng_next(Game *g)
{
    unsigned long x;

    x = g->rng_state & 0xffffffffUL;
    x ^= (x << 13) & 0xffffffffUL;
    x ^= x >> 17;
    x ^= (x << 5) & 0xffffffffUL;
    x &= 0xffffffffUL;
    g->rng_state = x;
    return x;
}

static int rng_bounded(Game *g, int bound)
{
    return (int)(rng_next(g) % (unsigned long)bound);
}

static void bag_init(Game *g)
{
    int i;

    for (i = 0; i < BAG_SIZE; i++) {
        g->bag[i] = i;
    }
    g->bag_pos = BAG_SIZE;
}

static int bag_draw(Game *g)
{
    int i;
    int j;
    int tmp;

    if (g->bag_pos >= BAG_SIZE) {
        for (i = 0; i < BAG_SIZE; i++) {
            g->bag[i] = i;
        }
        for (i = BAG_SIZE - 1; i > 0; i--) {
            j = rng_bounded(g, i + 1);
            tmp = g->bag[i];
            g->bag[i] = g->bag[j];
            g->bag[j] = tmp;
        }
        g->bag_pos = 0;
    }
    return g->bag[g->bag_pos++];
}

static void queue_fill(Game *g)
{
    int i;

    for (i = 0; i < QUEUE_LEN; i++) {
        g->next[i] = bag_draw(g);
    }
}

static int queue_pop(Game *g)
{
    int i;
    int type;

    type = g->next[0];
    for (i = 0; i < QUEUE_LEN - 1; i++) {
        g->next[i] = g->next[i + 1];
    }
    g->next[QUEUE_LEN - 1] = bag_draw(g);
    return type;
}

/* ------------------------------------------------------------------ */
/* Collision and piece spawning                                       */
/* ------------------------------------------------------------------ */

static int collides(const Game *g, int type, int rot, int x, int y)
{
    int r;
    int c;
    int br;
    int bc;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            if (!shapes[type][rot][r][c]) {
                continue;
            }
            br = y + r;
            bc = x + c;
            if (bc < 0 || bc >= BOARD_W || br >= TOTAL_H) {
                return 1;
            }
            if (br >= 0 && g->board[br][bc] != 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int spawn_piece(Game *g, int type)
{
    g->cur_type = type;
    g->cur_rot = 0;
    g->cur_x = (type == PIECE_O) ? 4 : 3;
    g->cur_y = HIDDEN_ROWS;
    g->fall_timer = 0;
    g->lock_timer = 0;
    g->lock_resets = 0;
    g->grounded = 0;

    if (collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y)) {
        g->state = GAME_OVER;
        return 0;
    }
    return 1;
}

static int spawn_next(Game *g)
{
    return spawn_piece(g, queue_pop(g));
}

/* ------------------------------------------------------------------ */
/* Line clearing and locking                                          */
/* ------------------------------------------------------------------ */

static int clear_lines(Game *g)
{
    int r;
    int c;
    int w;
    int full;
    int cleared;

    cleared = 0;
    for (r = 0; r < TOTAL_H; r++) {
        full = 1;
        for (c = 0; c < BOARD_W; c++) {
            if (g->board[r][c] == 0) {
                full = 0;
                break;
            }
        }
        if (!full) {
            continue;
        }
        cleared++;
        for (w = r; w > 0; w--) {
            memcpy(g->board[w], g->board[w - 1], BOARD_W);
        }
        memset(g->board[0], 0, BOARD_W);
    }
    return cleared;
}

static void lock_piece(Game *g)
{
    int r;
    int c;
    int br;
    int bc;
    int visible;
    int cleared;
    int score_add;
    int lvl;

    visible = 0;
    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            if (!shapes[g->cur_type][g->cur_rot][r][c]) {
                continue;
            }
            br = g->cur_y + r;
            bc = g->cur_x + c;
            if (br >= HIDDEN_ROWS && br < TOTAL_H && bc >= 0 && bc < BOARD_W) {
                visible = 1;
            }
        }
    }
    if (!visible) {
        /* Lock out: the entire piece came to rest above the playfield. */
        g->state = GAME_OVER;
        return;
    }

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            if (!shapes[g->cur_type][g->cur_rot][r][c]) {
                continue;
            }
            br = g->cur_y + r;
            bc = g->cur_x + c;
            if (br >= 0 && br < TOTAL_H && bc >= 0 && bc < BOARD_W) {
                g->board[br][bc] = (unsigned char)(g->cur_type + 1);
            }
        }
    }

    cleared = clear_lines(g);
    if (cleared > 0) {
        lvl = g->level;
        score_add = LINE_SCORES[cleared] * lvl;
        score_add += 50 * g->combo * lvl;
        g->score += score_add;
        g->combo++;
        g->lines += cleared;
        g->level = g->start_level + g->lines / LINES_PER_LEVEL;
        if (g->level > MAX_LEVEL) {
            g->level = MAX_LEVEL;
        }
    } else {
        g->combo = 0;
    }

    g->pieces++;
    g->can_hold = 1;
    spawn_next(g);
}

/* ------------------------------------------------------------------ */
/* Game engine API                                                    */
/* ------------------------------------------------------------------ */

static int gravity_ms(int level)
{
    if (level < 1) {
        level = 1;
    }
    if (level > MAX_START_LEVEL) {
        level = MAX_START_LEVEL;
    }
    return GRAVITY_MS[level];
}

static void game_start(Game *g, unsigned long seed, int start_level)
{
    memset(g, 0, sizeof *g);
    g->state = GAME_PLAYING;

    if (start_level < 1) {
        start_level = 1;
    }
    if (start_level > MAX_START_LEVEL) {
        start_level = MAX_START_LEVEL;
    }
    g->start_level = start_level;
    g->level = start_level;

    g->rng_state = seed & 0xffffffffUL;
    if (g->rng_state == 0) {
        g->rng_state = 0x9e3779b9UL;
    }
    g->hold_type = -1;
    g->can_hold = 1;
    bag_init(g);
    queue_fill(g);
    spawn_next(g);
}

static void after_shift(Game *g)
{
    int resting;

    resting = collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y + 1);
    if (!resting) {
        g->grounded = 0;
        g->lock_timer = 0;
    } else if (!g->grounded) {
        g->grounded = 1;
        g->lock_timer = 0;
    } else if (g->lock_resets < MAX_LOCK_RESETS) {
        g->lock_resets++;
        g->lock_timer = 0;
    }
}

static int game_move(Game *g, int dx)
{
    if (g->state != GAME_PLAYING) {
        return 0;
    }
    if (collides(g, g->cur_type, g->cur_rot, g->cur_x + dx, g->cur_y)) {
        return 0;
    }
    g->cur_x += dx;
    after_shift(g);
    return 1;
}

/* dir > 0 rotates clockwise, dir < 0 rotates counter-clockwise. */
static int game_rotate(Game *g, int dir)
{
    static const int KICKS_JLSTZ[4][2][5][2] = {
        { /* 0 */
            { { 0, 0 }, { -1, 0 }, { -1, -1 }, { 0, 2 }, { -1, 2 } },
            { { 0, 0 }, { 1, 0 }, { 1, -1 }, { 0, 2 }, { 1, 2 } }
        },
        { /* R */
            { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, -2 }, { 1, -2 } },
            { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, -2 }, { 1, -2 } }
        },
        { /* 2 */
            { { 0, 0 }, { 1, 0 }, { 1, -1 }, { 0, 2 }, { 1, 2 } },
            { { 0, 0 }, { -1, 0 }, { -1, -1 }, { 0, 2 }, { -1, 2 } }
        },
        { /* L */
            { { 0, 0 }, { -1, 0 }, { -1, 1 }, { 0, -2 }, { -1, -2 } },
            { { 0, 0 }, { -1, 0 }, { -1, 1 }, { 0, -2 }, { -1, -2 } }
        }
    };
    static const int KICKS_I[4][2][5][2] = {
        { /* 0 */
            { { 0, 0 }, { -2, 0 }, { 1, 0 }, { -2, 1 }, { 1, -2 } },
            { { 0, 0 }, { -1, 0 }, { 2, 0 }, { -1, -2 }, { 2, 1 } }
        },
        { /* R */
            { { 0, 0 }, { -1, 0 }, { 2, 0 }, { -1, -2 }, { 2, 1 } },
            { { 0, 0 }, { 2, 0 }, { -1, 0 }, { 2, -1 }, { -1, 2 } }
        },
        { /* 2 */
            { { 0, 0 }, { 2, 0 }, { -1, 0 }, { 2, -1 }, { -1, 2 } },
            { { 0, 0 }, { 1, 0 }, { -2, 0 }, { 1, 2 }, { -2, -1 } }
        },
        { /* L */
            { { 0, 0 }, { 1, 0 }, { -2, 0 }, { 1, 2 }, { -2, -1 } },
            { { 0, 0 }, { -2, 0 }, { 1, 0 }, { -2, 1 }, { 1, -2 } }
        }
    };

    const int (*kicks)[2][5][2];
    int from;
    int to;
    int dir_idx;
    int i;
    int nx;
    int ny;

    if (g->state != GAME_PLAYING) {
        return 0;
    }
    from = g->cur_rot;
    dir_idx = (dir > 0) ? 0 : 1;
    to = (from + ((dir > 0) ? 1 : 3)) % 4;

    if (g->cur_type == PIECE_O) {
        g->cur_rot = to;
        after_shift(g);
        return 1;
    }
    kicks = (g->cur_type == PIECE_I) ? KICKS_I : KICKS_JLSTZ;
    for (i = 0; i < 5; i++) {
        nx = g->cur_x + kicks[from][dir_idx][i][0];
        ny = g->cur_y + kicks[from][dir_idx][i][1];
        if (!collides(g, g->cur_type, to, nx, ny)) {
            g->cur_x = nx;
            g->cur_y = ny;
            g->cur_rot = to;
            after_shift(g);
            return 1;
        }
    }
    return 0;
}

static int game_soft_drop(Game *g)
{
    if (g->state != GAME_PLAYING) {
        return 0;
    }
    if (collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y + 1)) {
        return 0;
    }
    g->cur_y++;
    g->score += 1;
    g->fall_timer = 0;
    g->lock_timer = 0;
    g->grounded = 0;
    return 1;
}

static int game_hard_drop(Game *g)
{
    int distance;

    distance = 0;
    if (g->state != GAME_PLAYING) {
        return 0;
    }
    while (!collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y + 1)) {
        g->cur_y++;
        distance++;
    }
    g->score += 2 * distance;
    g->fall_timer = 0;
    g->grounded = 1;
    lock_piece(g);
    return distance;
}

static int game_hold(Game *g)
{
    int incoming;
    int old;

    if (g->state != GAME_PLAYING || !g->can_hold) {
        return 0;
    }
    old = g->cur_type;
    if (g->hold_type < 0) {
        incoming = queue_pop(g);
    } else {
        incoming = g->hold_type;
    }
    g->hold_type = old;
    g->can_hold = 0;
    spawn_piece(g, incoming);
    return 1;
}

static int game_update(Game *g, int delta_ms)
{
    int interval;
    int changed;

    if (g->state != GAME_PLAYING || delta_ms <= 0) {
        return 0;
    }
    if (delta_ms > 1000) {
        delta_ms = 1000;
    }
    changed = 0;
    interval = gravity_ms(g->level);
    g->fall_timer += delta_ms;
    while (g->fall_timer >= interval) {
        g->fall_timer -= interval;
        if (!collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y + 1)) {
            g->cur_y++;
            changed = 1;
        } else {
            g->fall_timer = 0;
            break;
        }
    }

    if (!collides(g, g->cur_type, g->cur_rot, g->cur_x, g->cur_y + 1)) {
        g->grounded = 0;
        g->lock_timer = 0;
        return changed;
    }

    if (!g->grounded) {
        g->grounded = 1;
        g->lock_timer = 0;
    }
    g->lock_timer += delta_ms;
    if (g->lock_timer >= LOCK_DELAY_MS) {
        lock_piece(g);
        changed = 1;
    }
    return changed;
}

static int game_ghost_y(const Game *g)
{
    int y;

    y = g->cur_y;
    if (g->state != GAME_PLAYING) {
        return y;
    }
    while (!collides(g, g->cur_type, g->cur_rot, g->cur_x, y + 1)) {
        y++;
    }
    return y;
}

/* ------------------------------------------------------------------ */
/* Built-in engine tests                                              */
/* ------------------------------------------------------------------ */

static int test_checks;
static int test_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        test_checks++;                                                  \
        if (!(cond)) {                                                  \
            test_failures++;                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n",                         \
                    __FILE__, __LINE__, #cond);                         \
        }                                                               \
    } while (0)

static void test_clear_board(Game *g)
{
    memset(g->board, 0, sizeof g->board);
}

static void test_place(Game *g, int type, int rot, int x, int y)
{
    g->cur_type = type;
    g->cur_rot = rot;
    g->cur_x = x;
    g->cur_y = y;
    g->fall_timer = 0;
    g->lock_timer = 0;
    g->lock_resets = 0;
    g->grounded = 0;
}

static void test_shapes(void)
{
    int t;
    int rot;
    int r;
    int c;
    int count;

    for (t = 0; t < TYPE_COUNT; t++) {
        for (rot = 0; rot < 4; rot++) {
            count = 0;
            for (r = 0; r < 4; r++) {
                for (c = 0; c < 4; c++) {
                    if (shape_cell(t, rot, r, c)) {
                        count++;
                    }
                }
            }
            CHECK(count == 4);
        }
    }
    CHECK(shape_cell(PIECE_I, 0, 1, 0));
    CHECK(shape_cell(PIECE_I, 0, 1, 3));
    CHECK(shape_cell(PIECE_I, 1, 0, 2));
    CHECK(shape_cell(PIECE_I, 1, 3, 2));
    CHECK(shape_cell(PIECE_O, 0, 0, 0));
    CHECK(shape_cell(PIECE_O, 0, 1, 1));
    CHECK(!shape_cell(PIECE_O, 0, 0, 2));
    CHECK(shape_cell(PIECE_T, 0, 0, 1));
    CHECK(shape_cell(PIECE_T, 0, 1, 0));
    for (r = 0; r < 2; r++) {
        for (c = 0; c < 2; c++) {
            CHECK(shape_cell(PIECE_O, 0, r, c) == shape_cell(PIECE_O, 1, r, c));
            CHECK(shape_cell(PIECE_O, 0, r, c) == shape_cell(PIECE_O, 2, r, c));
            CHECK(shape_cell(PIECE_O, 0, r, c) == shape_cell(PIECE_O, 3, r, c));
        }
    }
}

static void test_bags(void)
{
    static const unsigned long seeds[3] = { 1UL, 12345UL, 0xdeadbeefUL };
    Game g;
    int s;
    int group;
    int i;
    int t;
    int seen[BAG_SIZE];

    for (s = 0; s < 3; s++) {
        memset(&g, 0, sizeof g);
        g.rng_state = seeds[s];
        bag_init(&g);
        for (group = 0; group < 4; group++) {
            memset(seen, 0, sizeof seen);
            for (i = 0; i < BAG_SIZE; i++) {
                t = bag_draw(&g);
                CHECK(t >= 0 && t < TYPE_COUNT);
                if (t >= 0 && t < TYPE_COUNT) {
                    CHECK(!seen[t]);
                    seen[t] = 1;
                }
            }
            for (i = 0; i < BAG_SIZE; i++) {
                CHECK(seen[i]);
            }
        }
    }
}

static void test_start_and_queue(void)
{
    Game a;
    Game b;
    Game c;
    int i;
    int same;
    int any_diff;

    game_start(&a, 42UL, 1);
    game_start(&b, 42UL, 1);
    game_start(&c, 43UL, 1);

    CHECK(a.state == GAME_PLAYING);
    CHECK(a.cur_x == ((a.cur_type == PIECE_O) ? 4 : 3));
    CHECK(a.cur_y == HIDDEN_ROWS);
    CHECK(a.hold_type == -1);
    CHECK(a.can_hold == 1);
    CHECK(a.level == 1);
    CHECK(a.score == 0);
    CHECK(a.lines == 0);
    CHECK(a.cur_type == b.cur_type);
    same = 1;
    for (i = 0; i < QUEUE_LEN; i++) {
        if (a.next[i] != b.next[i]) {
            same = 0;
        }
    }
    CHECK(same);

    any_diff = (a.cur_type != c.cur_type);
    for (i = 0; i < QUEUE_LEN; i++) {
        if (a.next[i] != c.next[i]) {
            any_diff = 1;
        }
    }
    CHECK(any_diff);

    game_start(&a, 1UL, 0);
    CHECK(a.level == 1);
    CHECK(a.start_level == 1);
    game_start(&a, 1UL, 500);
    CHECK(a.level == MAX_START_LEVEL);
    game_start(&a, 0UL, 5);
    CHECK(a.rng_state != 0);
    CHECK(a.level == 5);
}

static void test_movement_and_kicks(void)
{
    Game g;

    game_start(&g, 7UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, 4);
    while (game_move(&g, -1)) {
        /* walk to the left wall */
    }
    CHECK(g.cur_x == 0);
    CHECK(!game_move(&g, -1));
    while (game_move(&g, 1)) {
        /* walk to the right wall */
    }
    CHECK(g.cur_x == BOARD_W - 2);
    CHECK(!game_move(&g, 1));

    /* I piece R -> 2 needs the SRS +2 horizontal kick here. */
    test_clear_board(&g);
    test_place(&g, PIECE_I, 1, -1, 10);
    CHECK(game_rotate(&g, 1));
    CHECK(g.cur_rot == 2);
    CHECK(g.cur_x == 1);
    CHECK(g.cur_y == 10);
    CHECK(game_rotate(&g, -1));
    CHECK(g.cur_rot == 1);

    /* T piece R kicks left when a block occupies its natural rotation. */
    test_clear_board(&g);
    test_place(&g, PIECE_T, 0, 3, 10);
    g.board[12][4] = 1;
    CHECK(game_rotate(&g, 1));
    CHECK(g.cur_rot == 1);
    CHECK(g.cur_x == 2);
    CHECK(g.cur_y == 10);

    /* O rotation never moves the piece. */
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, 4);
    CHECK(game_rotate(&g, 1));
    CHECK(g.cur_x == 4);
    CHECK(g.cur_y == 4);
    CHECK(shape_cell(PIECE_O, g.cur_rot, 0, 0));
}

static void test_scoring(void)
{
    Game g;
    int r;
    int c;

    /* Single line, no drop bonus. */
    game_start(&g, 11UL, 1);
    test_clear_board(&g);
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    CHECK(game_hard_drop(&g) == 0);
    CHECK(g.state == GAME_PLAYING);
    CHECK(g.lines == 1);
    CHECK(g.score == 100);
    CHECK(g.combo == 1);
    CHECK(g.level == 1);
    CHECK(g.pieces == 1);
    for (c = 0; c < BOARD_W; c++) {
        CHECK(g.board[TOTAL_H - 1][c] == 0);
    }

    /* Tetris scores 800 at level 1. */
    game_start(&g, 11UL, 1);
    test_clear_board(&g);
    for (r = TOTAL_H - 4; r < TOTAL_H; r++) {
        for (c = 0; c < BOARD_W - 1; c++) {
            g.board[r][c] = 2;
        }
    }
    test_place(&g, PIECE_I, 1, BOARD_W - 3, TOTAL_H - 4);
    CHECK(game_hard_drop(&g) == 0);
    CHECK(g.lines == 4);
    CHECK(g.score == 800);
    CHECK(g.combo == 1);
    for (r = TOTAL_H - 4; r < TOTAL_H; r++) {
        for (c = 0; c < BOARD_W; c++) {
            CHECK(g.board[r][c] == 0);
        }
    }

    /* Consecutive clears build a combo; a dry lock resets it. */
    game_start(&g, 12UL, 1);
    test_clear_board(&g);
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.score == 100);
    CHECK(g.combo == 1);
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.lines == 2);
    CHECK(g.score == 250);
    CHECK(g.combo == 2);
    CHECK(g.level == 1);
    test_place(&g, PIECE_O, 0, 4, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.score == 250);
    CHECK(g.combo == 0);
    CHECK(g.lines == 2);
}

static void test_levels(void)
{
    Game g;
    int c;

    game_start(&g, 21UL, 1);
    test_clear_board(&g);
    g.lines = LINES_PER_LEVEL - 1;
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.lines == 10);
    CHECK(g.level == 2);
    CHECK(g.score == 100);

    g.combo = 0;
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.lines == 11);
    CHECK(g.score == 300);

    game_start(&g, 22UL, 5);
    test_clear_board(&g);
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.score == 500);

    g.start_level = MAX_LEVEL;
    g.lines = 1000000;
    g.level = MAX_LEVEL;
    for (c = 4; c < BOARD_W; c++) {
        g.board[TOTAL_H - 1][c] = 1;
    }
    test_place(&g, PIECE_I, 0, 0, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.level == MAX_LEVEL);
}

static void test_gravity_and_lock_delay(void)
{
    Game g;

    game_start(&g, 31UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, 2);
    CHECK(game_update(&g, 999) == 0);
    CHECK(g.cur_y == 2);
    CHECK(game_update(&g, 1) == 1);
    CHECK(g.cur_y == 3);
    CHECK(game_soft_drop(&g) == 1);
    CHECK(g.cur_y == 4);
    CHECK(g.score == 1);

    game_start(&g, 32UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, TOTAL_H - 2);
    CHECK(game_update(&g, 499) == 0);
    CHECK(g.pieces == 0);
    CHECK(g.state == GAME_PLAYING);
    CHECK(game_update(&g, 1) == 1);
    CHECK(g.pieces == 1);
    CHECK(g.cur_y == HIDDEN_ROWS);

    /* Hard drop awards two points per cell. */
    game_start(&g, 33UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, 2);
    CHECK(game_hard_drop(&g) == TOTAL_H - 2 - 2);
    CHECK(g.score == 2 * (TOTAL_H - 2 - 2));
    CHECK(g.pieces == 1);
}

static void test_hold_and_ghost(void)
{
    Game g;
    int old_cur;
    int old_next;
    int old_hold;
    int i;

    game_start(&g, 41UL, 1);
    old_cur = g.cur_type;
    old_next = g.next[0];
    CHECK(game_hold(&g) == 1);
    CHECK(g.hold_type == old_cur);
    CHECK(g.cur_type == old_next);
    CHECK(g.can_hold == 0);
    for (i = 0; i < 2; i++) {
        CHECK(game_hold(&g) == 0);
    }
    CHECK(g.cur_type == old_next);

    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, TOTAL_H - 2);
    game_hard_drop(&g);
    CHECK(g.can_hold == 1);
    CHECK(g.pieces == 1);
    old_hold = g.hold_type;
    old_cur = g.cur_type;
    CHECK(game_hold(&g) == 1);
    CHECK(g.cur_type == old_hold);
    CHECK(g.hold_type == old_cur);

    game_start(&g, 42UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, 2);
    CHECK(game_ghost_y(&g) == TOTAL_H - 2);
    g.board[TOTAL_H - 1][4] = 1;
    CHECK(game_ghost_y(&g) == TOTAL_H - 3);
    g.board[TOTAL_H - 1][5] = 1;
    CHECK(game_ghost_y(&g) == TOTAL_H - 3);
}

static void test_game_over(void)
{
    Game g;
    int r;
    int c;

    game_start(&g, 51UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_O, 0, 4, TOTAL_H - 2);
    /* A narrow tower in the spawn area; no row is complete, so nothing clears. */
    for (r = HIDDEN_ROWS; r < HIDDEN_ROWS + 5; r++) {
        for (c = 3; c <= 6; c++) {
            g.board[r][c] = 1;
        }
    }
    game_hard_drop(&g);
    CHECK(g.state == GAME_OVER);
    CHECK(g.pieces == 1);
    CHECK(game_move(&g, 1) == 0);
    CHECK(game_rotate(&g, 1) == 0);
    CHECK(game_soft_drop(&g) == 0);
    CHECK(game_hold(&g) == 0);
    CHECK(game_update(&g, 100) == 0);
    CHECK(game_ghost_y(&g) == g.cur_y);

    /* A piece that locks entirely in the hidden rows is a lock out. */
    game_start(&g, 52UL, 1);
    test_clear_board(&g);
    test_place(&g, PIECE_T, 0, 3, 0);
    lock_piece(&g);
    CHECK(g.state == GAME_OVER);
    CHECK(g.pieces == 0);
}

static int run_self_tests(void)
{
    pieces_init();
    test_checks = 0;
    test_failures = 0;

    test_shapes();
    test_bags();
    test_start_and_queue();
    test_movement_and_kicks();
    test_scoring();
    test_levels();
    test_gravity_and_lock_delay();
    test_hold_and_ghost();
    test_game_over();

    if (test_failures != 0) {
        fprintf(stderr, "at: %d of %d checks failed\n",
                test_failures, test_checks);
        return 1;
    }
    printf("at: all %d self-test checks passed\n", test_checks);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Terminal front end: buffers and ANSI helpers                       */
/* ------------------------------------------------------------------ */

#define MIN_COLS 60
#define MIN_ROWS 24
#define PANEL_COL 28
#define FRAME_CAP 32768
#define ROW_CAP 2048

#define SGR_RESET  "\x1b[0m"
#define SGR_TITLE  "\x1b[1;96m"
#define SGR_BORDER "\x1b[36m"
#define SGR_LABEL  "\x1b[1;97m"
#define SGR_TEXT   "\x1b[37m"
#define SGR_MUTED  "\x1b[90m"
#define SGR_GHOST  "\x1b[90m"
#define SGR_VALUE  "\x1b[1;93m"
#define SGR_GOOD   "\x1b[1;92m"
#define SGR_WARN   "\x1b[1;93m"
#define SGR_BAD    "\x1b[1;91m"

typedef enum {
    MODE_MENU = 0,
    MODE_PLAYING,
    MODE_PAUSED,
    MODE_GAMEOVER
} AppMode;

typedef struct {
    AppMode mode;
    Game game;
    long best;
    int start_level;
    int use_color;
    int has_seed;
    unsigned long seed;
    int cols;
    int rows;
    int running;
} App;

typedef struct {
    char *data;
    size_t cap;
    size_t len;
    int vis;
    int color;
} Buf;

static void buf_init(Buf *b, char *storage, size_t cap, int color)
{
    b->data = storage;
    b->cap = cap;
    b->len = 0;
    b->vis = 0;
    b->color = color;
    if (cap > 0) {
        storage[0] = '\0';
    }
}

/* Append raw bytes (control sequences or pre-rendered row data). */
static int buf_raw(Buf *b, const char *s, size_t n)
{
    if (n == 0) {
        return 1;
    }
    if (b->len + n >= b->cap) {
        return 0;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 1;
}

static void buf_textn(Buf *b, const char *s, size_t n)
{
    if (buf_raw(b, s, n)) {
        b->vis += (int)n;
    }
}

static void buf_text(Buf *b, const char *s)
{
    buf_textn(b, s, strlen(s));
}

static void buf_sgr(Buf *b, const char *code)
{
    if (b->color) {
        buf_raw(b, code, strlen(code));
    }
}

static void buf_pad(Buf *b, int col)
{
    while (b->vis < col && b->len + 1 < b->cap) {
        b->data[b->len++] = ' ';
        b->data[b->len] = '\0';
        b->vis++;
    }
}

static void buf_printf(Buf *b, const char *fmt, ...)
{
    char tmp[128];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof tmp) {
        n = (int)(sizeof tmp - 1);
    }
    buf_textn(b, tmp, (size_t)n);
}

static const char *piece_sgr(int type)
{
    switch (type) {
    case PIECE_I:
        return "\x1b[1;96m";
    case PIECE_O:
        return "\x1b[1;93m";
    case PIECE_T:
        return "\x1b[1;95m";
    case PIECE_S:
        return "\x1b[1;92m";
    case PIECE_Z:
        return "\x1b[1;91m";
    case PIECE_J:
        return "\x1b[1;94m";
    case PIECE_L:
        return "\x1b[1;97m";
    default:
        return SGR_RESET;
    }
}

/* ------------------------------------------------------------------ */
/* Terminal front end: game rendering                                 */
/* ------------------------------------------------------------------ */

static void render_preview_row(Buf *b, int type, int row)
{
    int min_r;
    int max_r;
    int min_c;
    int max_c;
    int r;
    int c;
    int rr;

    if (type < 0) {
        if (row == 0) {
            buf_text(b, "  ");
            buf_sgr(b, SGR_MUTED);
            buf_text(b, "--");
            buf_sgr(b, SGR_RESET);
        }
        return;
    }

    min_r = 4;
    max_r = -1;
    min_c = 4;
    max_c = -1;
    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            if (shape_cell(type, 0, r, c)) {
                if (r < min_r) {
                    min_r = r;
                }
                if (r > max_r) {
                    max_r = r;
                }
                if (c < min_c) {
                    min_c = c;
                }
                if (c > max_c) {
                    max_c = c;
                }
            }
        }
    }
    if (min_r > max_r) {
        return;
    }

    buf_text(b, "  ");
    rr = min_r + row;
    for (c = min_c; c <= max_c; c++) {
        if (rr <= max_r && shape_cell(type, 0, rr, c)) {
            buf_sgr(b, piece_sgr(type));
            buf_text(b, "[]");
            buf_sgr(b, SGR_RESET);
        } else {
            buf_text(b, "  ");
        }
    }
}

static void render_panel_line(Buf *b, const App *app, int pl)
{
    const Game *g;
    const char *status;
    const char *status_sgr;
    long best;
    int idx;

    g = &app->game;
    switch (pl) {
    case 0:
        if (app->mode == MODE_PAUSED) {
            status = "PAUSED";
            status_sgr = SGR_WARN;
        } else if (app->mode == MODE_GAMEOVER) {
            status = "GAME OVER";
            status_sgr = SGR_BAD;
        } else {
            status = "PLAYING";
            status_sgr = SGR_GOOD;
        }
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "STATUS  ");
        buf_sgr(b, status_sgr);
        buf_text(b, status);
        buf_sgr(b, SGR_RESET);
        break;
    case 1:
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "NEXT");
        buf_sgr(b, SGR_RESET);
        break;
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
        idx = (pl - 2) / 2;
        render_preview_row(b, g->next[idx], (pl - 2) % 2);
        break;
    case 9:
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "HOLD");
        buf_sgr(b, SGR_RESET);
        break;
    case 10:
    case 11:
        render_preview_row(b, g->hold_type, pl - 10);
        break;
    case 13:
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "SCORE");
        buf_sgr(b, SGR_RESET);
        break;
    case 14:
        buf_text(b, "  ");
        buf_sgr(b, SGR_VALUE);
        buf_printf(b, "%06ld", (long)g->score);
        buf_sgr(b, SGR_RESET);
        break;
    case 16:
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "LINES      LEVEL");
        buf_sgr(b, SGR_RESET);
        break;
    case 17:
        buf_text(b, "  ");
        buf_sgr(b, SGR_VALUE);
        buf_printf(b, "%-11d%d", g->lines, g->level);
        buf_sgr(b, SGR_RESET);
        break;
    case 19:
        buf_text(b, "  ");
        buf_sgr(b, SGR_LABEL);
        buf_text(b, "BEST");
        buf_sgr(b, SGR_RESET);
        break;
    case 20:
        best = (long)g->score;
        if (app->best > best) {
            best = app->best;
        }
        buf_text(b, "  ");
        buf_sgr(b, SGR_VALUE);
        buf_printf(b, "%06ld", best);
        buf_sgr(b, SGR_RESET);
        break;
    default:
        break;
    }
}

static void box_row(char *out, const char *text)
{
    int len;
    int pad;
    int left;
    int right;
    int i;
    int pos;

    len = (int)strlen(text);
    if (len > 18) {
        len = 18;
    }
    pad = 18 - len;
    left = pad / 2;
    right = pad - left;
    pos = 0;
    out[pos++] = '|';
    for (i = 0; i < left; i++) {
        out[pos++] = ' ';
    }
    memcpy(out + pos, text, (size_t)len);
    pos += len;
    for (i = 0; i < right; i++) {
        out[pos++] = ' ';
    }
    out[pos++] = '|';
    out[pos] = '\0';
}

/* Fills out with a 20-column overlay row, if vr is covered by one. */
static int overlay_line(const Game *g, AppMode mode, int vr, char *out)
{
    int start;
    int idx;
    char text[40];

    if (mode == MODE_PAUSED) {
        start = 7;
    } else if (mode == MODE_GAMEOVER) {
        start = 6;
    } else {
        return 0;
    }
    idx = vr - start;
    if (idx < 0 || idx > 5) {
        return 0;
    }
    if (idx == 0 || idx == 5) {
        strcpy(out, "+------------------+");
        return 1;
    }
    switch (idx) {
    case 1:
        box_row(out, (mode == MODE_PAUSED) ? "PAUSED" : "GAME OVER");
        break;
    case 2:
        if (mode == MODE_PAUSED) {
            box_row(out, "P/Esc: resume");
        } else {
            snprintf(text, sizeof text, "SCORE %06ld", (long)g->score);
            box_row(out, text);
        }
        break;
    case 3:
        box_row(out, (mode == MODE_PAUSED) ? "R: restart" : "Enter/R: restart");
        break;
    default:
        box_row(out, "Q: quit");
        break;
    }
    return 1;
}

static void render_board_row(Buf *b, const App *app, int vr)
{
    const Game *g;
    char ov[24];
    int overlay_on;
    int r;
    int c;
    int val;
    int active;
    int ghost;
    int ghost_y;
    int active_ok;

    g = &app->game;
    overlay_on = 0;
    if (app->mode == MODE_PAUSED || app->mode == MODE_GAMEOVER) {
        overlay_on = overlay_line(g, app->mode, vr, ov);
    }

    buf_text(b, "  ");
    buf_sgr(b, SGR_BORDER);
    buf_text(b, "|");
    buf_sgr(b, SGR_RESET);
    if (overlay_on) {
        buf_sgr(b, (app->mode == MODE_GAMEOVER) ? SGR_BAD : SGR_WARN);
        buf_text(b, ov);
        buf_sgr(b, SGR_RESET);
        buf_sgr(b, SGR_BORDER);
        buf_text(b, "|");
        buf_sgr(b, SGR_RESET);
        return;
    }

    r = vr + HIDDEN_ROWS;
    active_ok = (app->mode != MODE_GAMEOVER && g->state == GAME_PLAYING);
    ghost_y = game_ghost_y(g);
    for (c = 0; c < BOARD_W; c++) {
        val = g->board[r][c];
        active = active_ok &&
                 shape_cell(g->cur_type, g->cur_rot,
                            r - g->cur_y, c - g->cur_x);
        ghost = active_ok && val == 0 && !active &&
                shape_cell(g->cur_type, g->cur_rot,
                           r - ghost_y, c - g->cur_x);
        if (active) {
            val = g->cur_type + 1;
        }
        if (val != 0) {
            buf_sgr(b, piece_sgr(val - 1));
            buf_text(b, "[]");
            buf_sgr(b, SGR_RESET);
        } else if (ghost) {
            buf_sgr(b, SGR_GHOST);
            buf_text(b, "::");
            buf_sgr(b, SGR_RESET);
        } else {
            buf_text(b, "  ");
        }
    }
    buf_sgr(b, SGR_BORDER);
    buf_text(b, "|");
    buf_sgr(b, SGR_RESET);
}

static void render_game(Buf *frame, const App *app)
{
    static const char BORDER[] = "+--------------------+";
    static const char HELP_FULL[] =
        "  Arrows/WASD move  Up/X/Z rotate  Space drop  C hold  P pause  Q quit";
    static const char HELP_COMPACT[] =
        "  Arrows/WASD move  X/Z rotate  Space drop  P pause  Q quit";
    char row_storage[ROW_CAP];
    Buf row;
    int line;
    const char *help;

    buf_raw(frame, "\x1b[0m\x1b[H", 7);
    help = (app->cols >= (int)strlen(HELP_FULL)) ? HELP_FULL : HELP_COMPACT;

    for (line = 0; line < 24; line++) {
        buf_init(&row, row_storage, sizeof row_storage, app->use_color);
        if (line == 0) {
            buf_text(&row, "  ");
            buf_sgr(&row, SGR_TITLE);
            buf_text(&row, "ASCII TETRIS");
            buf_sgr(&row, SGR_RESET);
            buf_pad(&row, PANEL_COL);
            render_panel_line(&row, app, 0);
        } else if (line == 1) {
            buf_text(&row, "  ");
            buf_sgr(&row, SGR_BORDER);
            buf_text(&row, BORDER);
            buf_sgr(&row, SGR_RESET);
            buf_pad(&row, PANEL_COL);
            render_panel_line(&row, app, 1);
        } else if (line >= 2 && line <= 21) {
            render_board_row(&row, app, line - 2);
            buf_pad(&row, PANEL_COL);
            render_panel_line(&row, app, line);
        } else if (line == 22) {
            buf_text(&row, "  ");
            buf_sgr(&row, SGR_BORDER);
            buf_text(&row, BORDER);
            buf_sgr(&row, SGR_RESET);
            buf_pad(&row, PANEL_COL);
            render_panel_line(&row, app, 22);
        } else {
            buf_sgr(&row, SGR_MUTED);
            buf_text(&row, help);
            buf_sgr(&row, SGR_RESET);
        }
        buf_raw(frame, row.data, row.len);
        buf_raw(frame, SGR_RESET "\x1b[K", strlen(SGR_RESET "\x1b[K"));
        if (line < 23) {
            buf_raw(frame, "\r\n", 2);
        }
    }
    buf_raw(frame, "\x1b[J", 3);
}

/* ------------------------------------------------------------------ */
/* Terminal front end: title screen and screen sizing                 */
/* ------------------------------------------------------------------ */

static void put_abs(Buf *frame, int row, int col, const char *sgr,
                    const char *text)
{
    char seq[40];
    int n;

    n = snprintf(seq, sizeof seq, "\x1b[%d;%dH", row, col);
    if (n > 0 && (size_t)n < sizeof seq) {
        buf_raw(frame, seq, (size_t)n);
    }
    if (frame->color) {
        buf_raw(frame, sgr, strlen(sgr));
    }
    buf_raw(frame, text, strlen(text));
    if (frame->color) {
        buf_raw(frame, SGR_RESET, strlen(SGR_RESET));
    }
}

static void put_centered(Buf *frame, int row, int cols, const char *sgr,
                         const char *text)
{
    int len;
    int col;

    len = (int)strlen(text);
    col = (cols - len) / 2 + 1;
    if (col < 1) {
        col = 1;
    }
    put_abs(frame, row, col, sgr, text);
}

static void put_logo_row(Buf *frame, int row, int cols, int logo_row)
{
    static const char *const FONT[11][5] = {
        { " ## ", "#  #", "####", "#  #", "#  #" }, /* A */
        { " ###", "#   ", " ## ", "   #", "### " }, /* S */
        { " ###", "#   ", "#   ", "#   ", " ###" }, /* C */
        { "####", " ## ", " ## ", " ## ", "####" }, /* I */
        { "####", " ## ", " ## ", " ## ", "####" }, /* I */
        { "####", " ## ", " ## ", " ## ", " ## " }, /* T */
        { "####", "#   ", "### ", "#   ", "####" }, /* E */
        { "####", " ## ", " ## ", " ## ", " ## " }, /* T */
        { "### ", "#  #", "### ", "#  #", "#  #" }, /* R */
        { "####", " ## ", " ## ", " ## ", "####" }, /* I */
        { " ###", "#   ", " ## ", "   #", "### " }  /* S */
    };
    char line[64];
    int pos;
    int letter;
    int c;
    int col;

    pos = 0;
    for (letter = 0; letter < 11; letter++) {
        for (c = 0; c < 4; c++) {
            line[pos++] = FONT[letter][logo_row][c];
        }
        if (letter == 4) {
            line[pos++] = ' ';
            line[pos++] = ' ';
            line[pos++] = ' ';
        } else if (letter < 10) {
            line[pos++] = ' ';
        }
    }
    line[pos] = '\0';
    col = (cols - pos) / 2 + 1;
    if (col < 1) {
        col = 1;
    }
    put_abs(frame, row, col, SGR_TITLE, line);
}

static void render_title(Buf *frame, const App *app)
{
    static const char TAGLINE[] =
        "Classic falling-block puzzle in pure ASCII.";
    static const char LEVELS[] =
        "[ 1 - 9 ]  Start immediately at that level";
    static const char QUIT[] =
        "[ Q/Esc ]  Quit";
    static const char CONTROLS_1[] =
        "Move: Arrows/WASD   Rotate: Up/X/Z   Soft drop: Down/S";
    static const char CONTROLS_2[] =
        "Hard drop: Space   Hold: C   Pause: P/Esc   Quit: Q";
    static const char FEATURES[] =
        "7-bag | SRS kicks | hold | ghost | combos";
    char line[96];
    int content_h;
    int top;
    int r0;

    buf_raw(frame, "\x1b[0m\x1b[2J\x1b[H",
            strlen("\x1b[0m\x1b[2J\x1b[H"));
    content_h = (app->best > 0) ? 17 : 16;
    top = (app->rows - content_h) / 2;
    if (top < 0) {
        top = 0;
    }
    r0 = top + 1;

    put_logo_row(frame, r0, app->cols, 0);
    put_logo_row(frame, r0 + 1, app->cols, 1);
    put_logo_row(frame, r0 + 2, app->cols, 2);
    put_logo_row(frame, r0 + 3, app->cols, 3);
    put_logo_row(frame, r0 + 4, app->cols, 4);

    put_centered(frame, r0 + 6, app->cols, SGR_LABEL, TAGLINE);

    snprintf(line, sizeof line, "[ ENTER ]  Start game at level %d",
             app->start_level);
    put_centered(frame, r0 + 8, app->cols, SGR_GOOD, line);
    put_centered(frame, r0 + 9, app->cols, SGR_TEXT, LEVELS);
    put_centered(frame, r0 + 10, app->cols, SGR_MUTED, QUIT);

    put_centered(frame, r0 + 12, app->cols, SGR_TEXT, CONTROLS_1);
    put_centered(frame, r0 + 13, app->cols, SGR_TEXT, CONTROLS_2);
    put_centered(frame, r0 + 15, app->cols, SGR_MUTED, FEATURES);

    if (app->best > 0) {
        snprintf(line, sizeof line, "Best this session: %06ld", app->best);
        put_centered(frame, r0 + 16, app->cols, SGR_VALUE, line);
    }
}

static void render_too_small(Buf *frame, const App *app)
{
    char line[128];
    int row;

    buf_raw(frame, "\x1b[0m\x1b[2J\x1b[H",
            strlen("\x1b[0m\x1b[2J\x1b[H"));
    row = app->rows / 2;
    if (row < 1) {
        row = 1;
    }
    snprintf(line, sizeof line, "Terminal too small (need at least %dx%d)",
             MIN_COLS, MIN_ROWS);
    put_centered(frame, row, app->cols, SGR_WARN, line);
    row++;
    if (row <= app->rows) {
        snprintf(line, sizeof line, "Current size: %dx%d",
                 app->cols, app->rows);
        put_centered(frame, row, app->cols, SGR_TEXT, line);
    }
    row++;
    if (row <= app->rows) {
        put_centered(frame, row, app->cols, SGR_MUTED,
                     "Resize the window to continue, or press Q to quit.");
    }
}

static int write_all(int fd, const char *data, size_t len)
{
    size_t off;
    ssize_t n;

    off = 0;
    while (off < len) {
        n = write(fd, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Terminal setup, restoration, and signal handling                   */
/* ------------------------------------------------------------------ */

static struct termios g_saved_termios;
static int g_termios_saved;
static int g_ui_active;
static volatile sig_atomic_t g_stop_flag;
static volatile sig_atomic_t g_resize_flag = 1;
static volatile sig_atomic_t g_suspend_flag;

static void restore_terminal(void)
{
    static const char LEAVE[] = "\x1b[0m\x1b[?25h\x1b[?1049l";

    if (g_ui_active) {
        write_all(STDOUT_FILENO, LEAVE, strlen(LEAVE));
        g_ui_active = 0;
    }
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_termios);
        g_termios_saved = 0;
    }
}

static int enter_terminal(void)
{
    static const char ENTER[] = "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H";
    struct termios raw;

    if (tcgetattr(STDIN_FILENO, &g_saved_termios) != 0) {
        return 0;
    }
    raw = g_saved_termios;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(tcflag_t)OPOST;
    raw.c_cflag |= (tcflag_t)CS8;
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        return 0;
    }
    g_termios_saved = 1;
    g_ui_active = 1;
    return write_all(STDOUT_FILENO, ENTER, strlen(ENTER));
}

static void handle_signal(int sig)
{
    if (sig == SIGWINCH) {
        g_resize_flag = 1;
    } else if (sig == SIGTSTP) {
        g_suspend_flag = 1;
    } else {
        g_stop_flag = 1;
    }
}

static int install_signal_handlers(void)
{
    static const int SIGNALS[] = {
        SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP
    };
    struct sigaction sa;
    struct sigaction ign;
    int i;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < (int)(sizeof SIGNALS / sizeof SIGNALS[0]); i++) {
        if (sigaction(SIGNALS[i], &sa, NULL) != 0) {
            return 0;
        }
    }
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    (void)sigaction(SIGPIPE, &ign, NULL);
    return 1;
}

static void query_terminal_size(App *app)
{
    struct winsize ws;
    int ok;

    memset(&ws, 0, sizeof ws);
    ok = 0;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        ok = 1;
    } else if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) {
        ok = 1;
    }
    if (!ok || ws.ws_col == 0 || ws.ws_row == 0) {
        app->cols = 80;
        app->rows = 24;
    } else {
        app->cols = (int)ws.ws_col;
        app->rows = (int)ws.ws_row;
    }
}

static void render_current(App *app)
{
    char frame_storage[FRAME_CAP];
    Buf frame;

    buf_init(&frame, frame_storage, sizeof frame_storage, app->use_color);
    if (app->cols < MIN_COLS || app->rows < MIN_ROWS) {
        render_too_small(&frame, app);
    } else if (app->mode == MODE_MENU) {
        render_title(&frame, app);
    } else {
        render_game(&frame, app);
    }
    if (!write_all(STDOUT_FILENO, frame.data, frame.len)) {
        app->running = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Input handling and application state                               */
/* ------------------------------------------------------------------ */

#define KEY_NONE  0
#define KEY_UP    1001
#define KEY_DOWN  1002
#define KEY_LEFT  1003
#define KEY_RIGHT 1004
#define KEY_ESC   1005
#define KEY_ENTER 1006

static double now_seconds(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static unsigned long fresh_seed(void)
{
    struct timespec ts;
    unsigned long seed;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        seed = (unsigned long)ts.tv_sec * 2654435761UL;
        seed ^= (unsigned long)ts.tv_nsec;
    } else {
        seed = (unsigned long)time(NULL);
    }
    seed ^= (unsigned long)getpid() << 16;
    if (seed == 0) {
        seed = 0x12345678UL;
    }
    return seed;
}

/* Returns >0 for bytes read, 0 for timeout/no data, -1 for EOF/error. */
static int read_input(unsigned char *buf, int cap, int timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    int rc;
    ssize_t n;

    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
    if (rc < 0) {
        if (errno == EINTR) {
            return 0;
        }
        return -1;
    }
    if (rc == 0 || !FD_ISSET(STDIN_FILENO, &rfds)) {
        return 0;
    }
    n = read(STDIN_FILENO, buf, (size_t)cap);
    if (n > 0) {
        return (int)n;
    }
    if (n == 0) {
        return -1;
    }
    if (errno == EINTR || errno == EAGAIN) {
        return 0;
    }
    return -1;
}

static int csi_to_key(unsigned char final)
{
    switch (final) {
    case 'A':
        return KEY_UP;
    case 'B':
        return KEY_DOWN;
    case 'C':
        return KEY_RIGHT;
    case 'D':
        return KEY_LEFT;
    default:
        return KEY_NONE;
    }
}

static int sync_app(App *app)
{
    int changed;

    changed = 0;
    if ((long)app->game.score > app->best) {
        app->best = (long)app->game.score;
        changed = 1;
    }
    if (app->mode == MODE_PLAYING && app->game.state == GAME_OVER) {
        app->mode = MODE_GAMEOVER;
        changed = 1;
    }
    return changed;
}

static void app_start_game(App *app, int level)
{
    unsigned long seed;

    if (level < 1) {
        level = 1;
    }
    if (level > MAX_START_LEVEL) {
        level = MAX_START_LEVEL;
    }
    app->start_level = level;
    seed = app->has_seed ? app->seed : fresh_seed();
    game_start(&app->game, seed, level);
    app->mode = MODE_PLAYING;
}

static int handle_key(App *app, int key)
{
    Game *g;
    int changed;

    if (key == 3) { /* Ctrl+C, delivered as a byte because ISIG is off */
        app->running = 0;
        return 0;
    }
    if (key == KEY_NONE) {
        return 0;
    }

    g = &app->game;
    changed = 0;
    switch (app->mode) {
    case MODE_MENU:
        if (key == KEY_ENTER || key == ' ') {
            app_start_game(app, app->start_level);
            changed = 1;
        } else if (key >= '1' && key <= '9') {
            app_start_game(app, key - '0');
            changed = 1;
        } else if (key == 'q' || key == 'Q' || key == KEY_ESC) {
            app->running = 0;
        }
        break;

    case MODE_PLAYING:
        switch (key) {
        case KEY_LEFT:
        case 'a':
        case 'A':
            changed = game_move(g, -1);
            break;
        case KEY_RIGHT:
        case 'd':
        case 'D':
            changed = game_move(g, 1);
            break;
        case KEY_DOWN:
        case 's':
        case 'S':
            changed = game_soft_drop(g);
            break;
        case KEY_UP:
        case 'w':
        case 'W':
        case 'x':
        case 'X':
            changed = game_rotate(g, 1);
            break;
        case 'z':
        case 'Z':
        case 26: /* Ctrl+Z, counter-clockwise rotation */
            changed = game_rotate(g, -1);
            break;
        case ' ':
            (void)game_hard_drop(g);
            changed = 1;
            break;
        case 'c':
        case 'C':
            changed = game_hold(g);
            break;
        case 'p':
        case 'P':
        case KEY_ESC:
            app->mode = MODE_PAUSED;
            changed = 1;
            break;
        case 'r':
        case 'R':
            app_start_game(app, app->start_level);
            changed = 1;
            break;
        case 'q':
        case 'Q':
            app->running = 0;
            break;
        default:
            break;
        }
        if (app->mode == MODE_PLAYING) {
            (void)sync_app(app);
        }
        break;

    case MODE_PAUSED:
        if (key == 'p' || key == 'P' || key == KEY_ESC ||
            key == KEY_ENTER || key == ' ') {
            app->mode = MODE_PLAYING;
            changed = 1;
        } else if (key == 'r' || key == 'R') {
            app_start_game(app, app->start_level);
            changed = 1;
        } else if (key == 'q' || key == 'Q') {
            app->running = 0;
        }
        break;

    case MODE_GAMEOVER:
        if (key == KEY_ENTER || key == ' ' || key == 'r' || key == 'R') {
            app_start_game(app, app->start_level);
            changed = 1;
        } else if (key == 'q' || key == 'Q' || key == KEY_ESC) {
            app->running = 0;
        }
        break;
    }
    return changed;
}

static int process_input(App *app, int timeout_ms)
{
    unsigned char buf[128];
    unsigned char c;
    unsigned char intro;
    unsigned char final;
    int n;
    int m;
    int i;
    int dirty;
    int key;

    n = read_input(buf, (int)sizeof buf, timeout_ms);
    if (n < 0) {
        app->running = 0;
        return 0;
    }
    dirty = 0;
    i = 0;
    while (i < n && app->running) {
        c = buf[i++];
        if (c == 27) {
            /* Distinguish a bare Esc from a function/arrow key sequence. */
            if (i >= n && n < (int)sizeof buf) {
                m = read_input(buf + n, (int)sizeof buf - n, 35);
                if (m < 0) {
                    app->running = 0;
                    return dirty;
                }
                n += m;
            }
            if (i < n && (buf[i] == '[' || buf[i] == 'O')) {
                intro = buf[i++];
                if (intro == 'O') {
                    if (i < n) {
                        final = buf[i++];
                        key = csi_to_key(final);
                        if (key != KEY_NONE) {
                            dirty |= handle_key(app, key);
                        }
                    }
                } else {
                    while (i < n && !(buf[i] >= 0x40 && buf[i] <= 0x7e)) {
                        i++;
                    }
                    if (i < n) {
                        final = buf[i++];
                        key = csi_to_key(final);
                        if (key != KEY_NONE) {
                            dirty |= handle_key(app, key);
                        }
                    }
                }
            } else {
                dirty |= handle_key(app, KEY_ESC);
            }
        } else if (c == '\r' || c == '\n') {
            dirty |= handle_key(app, KEY_ENTER);
        } else {
            dirty |= handle_key(app, (int)c);
        }
    }
    return dirty;
}

/* ------------------------------------------------------------------ */
/* Command line and main loop                                         */
/* ------------------------------------------------------------------ */

static void print_usage(FILE *out)
{
    fputs(
        "Usage: at [OPTIONS]\n"
        "\n"
        "Play ASCII Tetris in your terminal.\n"
        "\n"
        "Options:\n"
        "  --level N       Start at level 1-15 (default: 1)\n"
        "  --seed N        Seed the randomizer for repeatable games\n"
        "  --no-color      Disable ANSI colors\n"
        "  --self-test     Run the engine self-tests and exit\n"
        "  -h, --help      Show this help and exit\n"
        "  -V, --version   Show the version and exit\n",
        out);
    fputs(
        "\n"
        "Controls:\n"
        "  Move          Left/Right or A/D\n"
        "  Soft drop     Down or S\n"
        "  Hard drop     Space\n"
        "  Rotate        Up/X clockwise, Z counter-clockwise\n"
        "  Hold          C\n"
        "  Pause         P or Esc\n"
        "  Restart       R\n"
        "  Quit          Q or Ctrl+C\n",
        out);
    fputs(
        "\n"
        "The game needs a terminal of at least 60x24 characters.\n",
        out);
}

static int parse_ulong_value(const char *s, unsigned long *value)
{
    char *end;
    unsigned long v;

    if (s == NULL || s[0] < '0' || s[0] > '9') {
        return 0;
    }
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno != 0 || *end != '\0') {
        return 0;
    }
    *value = v;
    return 1;
}

/* Returns 0 to run, 1 for a handled early exit, 2 for a usage error. */
static int parse_options(int argc, char **argv, App *app,
                         int *want_self_test)
{
    int i;
    const char *arg;
    const char *val;
    unsigned long n;

    app->use_color = 1;
    app->has_seed = 0;
    app->seed = 0;
    app->start_level = 1;
    *want_self_test = 0;

    for (i = 1; i < argc; i++) {
        arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 1;
        }
        if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            printf("at %s\n", AT_VERSION);
            return 1;
        }
        if (strcmp(arg, "--self-test") == 0) {
            *want_self_test = 1;
            return 1;
        }
        if (strcmp(arg, "--no-color") == 0) {
            app->use_color = 0;
            continue;
        }
        if (strcmp(arg, "--seed") == 0 || strncmp(arg, "--seed=", 7) == 0) {
            if (strcmp(arg, "--seed") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "at: --seed requires a value\n");
                    return 2;
                }
                val = argv[++i];
            } else {
                val = arg + 7;
            }
            if (!parse_ulong_value(val, &n)) {
                fprintf(stderr, "at: invalid seed '%s'\n", val);
                return 2;
            }
            app->has_seed = 1;
            app->seed = n;
            continue;
        }
        if (strcmp(arg, "--level") == 0 || strncmp(arg, "--level=", 8) == 0) {
            if (strcmp(arg, "--level") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "at: --level requires a value\n");
                    return 2;
                }
                val = argv[++i];
            } else {
                val = arg + 8;
            }
            if (!parse_ulong_value(val, &n) ||
                n < 1 || n > MAX_START_LEVEL) {
                fprintf(stderr, "at: level must be between 1 and %d\n",
                        MAX_START_LEVEL);
                return 2;
            }
            app->start_level = (int)n;
            continue;
        }
        fprintf(stderr, "at: unknown option '%s'\n", arg);
        fputs("Try 'at --help' for more information.\n", stderr);
        return 2;
    }
    return 0;
}

static void run_loop(App *app)
{
    double last;
    double now;
    int dirty;
    int delta;
    int input_dirty;

    dirty = 1;
    query_terminal_size(app);
    last = now_seconds();

    while (app->running && !g_stop_flag) {
        if (g_suspend_flag) {
            g_suspend_flag = 0;
            restore_terminal();
            signal(SIGTSTP, SIG_DFL);
            raise(SIGTSTP);
            if (!install_signal_handlers()) {
                app->running = 0;
                break;
            }
            if (!enter_terminal()) {
                app->running = 0;
                break;
            }
            g_resize_flag = 1;
            dirty = 1;
            last = now_seconds();
            continue;
        }

        if (g_resize_flag) {
            g_resize_flag = 0;
            query_terminal_size(app);
            dirty = 1;
        }

        if (dirty) {
            render_current(app);
            dirty = 0;
            if (!app->running) {
                break;
            }
        }

        input_dirty = process_input(app, 10);
        if (input_dirty) {
            dirty = 1;
        }
        if (!app->running) {
            break;
        }

        now = now_seconds();
        delta = (int)((now - last) * 1000.0 + 0.5);
        last = now;
        if (delta < 0) {
            delta = 0;
        }

        if (app->mode == MODE_PLAYING &&
            app->cols >= MIN_COLS && app->rows >= MIN_ROWS) {
            if (delta > 100) {
                delta = 100;
            }
            if (game_update(&app->game, delta)) {
                dirty = 1;
            }
            if (sync_app(app)) {
                dirty = 1;
            }
        }
    }
}

int main(int argc, char **argv)
{
    App app;
    int want_self_test;
    int rc;

    memset(&app, 0, sizeof app);
    pieces_init();
    rc = parse_options(argc, argv, &app, &want_self_test);
    if (rc == 2) {
        return 2;
    }
    if (rc == 1) {
        if (want_self_test) {
            return run_self_tests();
        }
        return 0;
    }

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "at: stdin and stdout must be a terminal\n");
        fputs("Try 'at --help' for more information.\n", stderr);
        return 2;
    }

    app.mode = MODE_MENU;
    app.best = 0;
    app.cols = 80;
    app.rows = 24;
    app.running = 1;

    if (atexit(restore_terminal) != 0) {
        fprintf(stderr, "at: could not register terminal cleanup\n");
        return 1;
    }
    if (!install_signal_handlers()) {
        fprintf(stderr, "at: could not install signal handlers: %s\n",
                strerror(errno));
        return 1;
    }
    if (!enter_terminal()) {
        fprintf(stderr, "at: could not initialize terminal: %s\n",
                strerror(errno));
        restore_terminal();
        return 1;
    }

    run_loop(&app);
    restore_terminal();
    return 0;
}
