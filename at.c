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

void game_start(Game *g, unsigned long seed, int start_level)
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

int game_move(Game *g, int dx)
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
int game_rotate(Game *g, int dir)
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

int game_soft_drop(Game *g)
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

int game_hard_drop(Game *g)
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

int game_hold(Game *g)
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

int game_update(Game *g, int delta_ms)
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

int game_ghost_y(const Game *g)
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

/* Temporary entry point; replaced by the terminal front end. */
int main(int argc, char **argv)
{
    pieces_init();
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        return run_self_tests();
    }
    fprintf(stderr, "at: terminal UI is not implemented yet\n");
    return 1;
}
