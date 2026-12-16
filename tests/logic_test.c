// PC fuzz + unit tests for the Block Blast core rules (game.c).
// Build: gcc -O2 -Wall -o logic_test source/game.c test/logic_test.c -Isource
#include "game.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void assert_no_full_lines(const Game *g)
{
    for (int y = 0; y < BOARD_H; y++) {
        int full = 1;
        for (int x = 0; x < BOARD_W; x++) if (g->board[y][x] < 0) full = 0;
        CHECK(!full, "row %d left full after placement", y);
    }
    for (int x = 0; x < BOARD_W; x++) {
        int full = 1;
        for (int y = 0; y < BOARD_H; y++) if (g->board[y][x] < 0) full = 0;
        CHECK(!full, "col %d left full after placement", x);
    }
}

static void test_shapes(void)
{
    shapes_init();
    CHECK(g_numShapes > 30 && g_numShapes <= MAX_SHAPES, "shape count %d", g_numShapes);
    for (int i = 0; i < g_numShapes; i++) {
        const Shape *s = &g_shapes[i];
        int minx = 99, miny = 99, maxx = -1, maxy = -1;
        CHECK(s->n >= 1 && s->n <= SHAPE_MAX_CELLS, "shape %d cell count %d", i, s->n);
        CHECK(s->color < NUM_COLORS, "shape %d color", i);
        for (int c = 0; c < s->n; c++) {
            if (s->cx[c] < minx) minx = s->cx[c];
            if (s->cy[c] < miny) miny = s->cy[c];
            if (s->cx[c] > maxx) maxx = s->cx[c];
            if (s->cy[c] > maxy) maxy = s->cy[c];
            for (int d = 0; d < c; d++)
                CHECK(!(s->cx[c] == s->cx[d] && s->cy[c] == s->cy[d]), "shape %d dup cell", i);
        }
        CHECK(minx == 0 && miny == 0, "shape %d not normalized", i);
        CHECK(maxx + 1 == s->w && maxy + 1 == s->h, "shape %d bbox %dx%d vs %dx%d",
              i, maxx + 1, maxy + 1, s->w, s->h);
    }
    printf("shapes: %d variants OK\n", g_numShapes);
}

static int find_shape(int family, int w, int h)
{
    for (int i = 0; i < g_numShapes; i++)
        if (g_shapes[i].family == family && g_shapes[i].w == w && g_shapes[i].h == h) return i;
    return -1;
}

static void test_directed_clear(void)
{
    Game g;
    game_init(&g, 42);
    // hand-build: row 7 filled except col 0; then drop a vertical LINE2 won't finish it,
    // a SINGLE at (0,7) will.
    memset(g.board, -1, sizeof(g.board));
    for (int x = 1; x < BOARD_W; x++) g.board[7][x] = COL_RED;
    int single = find_shape(FAM_SINGLE, 1, 1);
    CHECK(single >= 0, "single shape missing");
    g.slots[0] = (int16_t)single;
    g.slots[1] = (int16_t)find_shape(FAM_SQ2, 2, 2);
    g.slots[2] = (int16_t)find_shape(FAM_LINE3, 3, 1);
    g.score = 0; g.combo = 0; g.comboGrace = 0; g.gameOver = false;

    CHECK(game_can_place(&g, single, 0, 7), "single should fit at 0,7");
    CHECK(!game_can_place(&g, single, 1, 7), "cell 1,7 is occupied");

    uint8_t rows[BOARD_H], cols[BOARD_W];
    int nl = game_preview_lines(&g, single, 0, 7, rows, cols);
    CHECK(nl == 1 && rows[7], "preview should show row 7 completing, got %d", nl);

    PlaceResult r;
    CHECK(game_place(&g, 0, 0, 7, &r), "placement failed");
    CHECK(r.lines == 1 && r.numRows == 1 && r.rows[0] == 7, "expected 1 row cleared");
    CHECK(r.comboAfter == 1, "combo should be 1, got %d", r.comboAfter);
    // score: 1 cell + 100 base * (combo 1 + 3)/4 + 300 all-clear = 401
    CHECK(r.gained == 401, "gained %u, expected 401", (unsigned)r.gained);
    CHECK(r.allClear, "board should be empty -> all clear");
    for (int x = 0; x < BOARD_W; x++) CHECK(g.board[7][x] < 0, "row 7 not cleared");
    CHECK(g.score == 101 + 300, "score %u, expected 401 with all-clear bonus", (unsigned)g.score);
    printf("directed single-line clear OK\n");
}

static void test_cross_clear(void)
{
    Game g;
    game_init(&g, 7);
    memset(g.board, -1, sizeof(g.board));
    // row 3 filled except (4,3); col 4 filled except (4,3): a single completes both
    for (int x = 0; x < BOARD_W; x++) if (x != 4) g.board[3][x] = COL_BLUE;
    for (int y = 0; y < BOARD_H; y++) if (y != 3) g.board[y][4] = COL_GREEN;
    int single = find_shape(FAM_SINGLE, 1, 1);
    g.slots[0] = (int16_t)single; g.slots[1] = -1; g.slots[2] = -1;
    g.score = 0; g.combo = 0; g.comboGrace = 0; g.gameOver = false;

    PlaceResult r;
    CHECK(game_place(&g, 0, 4, 3, &r), "cross placement failed");
    CHECK(r.lines == 2 && r.numRows == 1 && r.numCols == 1, "expected cross clear, got %d lines", r.lines);
    // 15 cells total cleared (8 + 8 - shared corner... row has 8 incl placed, col 8 incl placed, union 15)
    int cleared = 0;
    for (int y = 0; y < BOARD_H; y++)
        for (int x = 0; x < BOARD_W; x++)
            if (r.clearedColor[y][x] >= 0) cleared++;
    CHECK(cleared == 15, "cleared cell count %d, expected 15", cleared);
    // base = 100*2*3/2 = 300; combo1 -> *1 => 300 + 1 cell
    CHECK(r.gained == 301 + 300, "gained %u, expected 601 (with all clear)", (unsigned)r.gained);
    assert_no_full_lines(&g);
    printf("cross clear OK\n");
}

static void test_combo_reset(void)
{
    Game g;
    game_init(&g, 99);
    memset(g.board, -1, sizeof(g.board));
    g.combo = 3; g.comboGrace = 2; g.score = 0; g.gameOver = false;
    int single = find_shape(FAM_SINGLE, 1, 1);
    g.slots[0] = (int16_t)single; g.slots[1] = (int16_t)single; g.slots[2] = (int16_t)single;
    PlaceResult r;
    game_place(&g, 0, 0, 0, &r);
    CHECK(g.combo == 3 && g.comboGrace == 1, "grace 1 expected (combo %d grace %d)", g.combo, g.comboGrace);
    game_place(&g, 1, 2, 0, &r);
    CHECK(g.combo == 3 && g.comboGrace == 0, "grace 0 expected");
    game_place(&g, 2, 4, 0, &r);
    CHECK(g.combo == 0, "combo should reset after grace runs out, got %d", g.combo);
    printf("combo grace/reset OK\n");
}

// Play out a handful of legal moves so the state under test isn't pristine.
static void play_moves(Game *g, int moves)
{
    for (int m = 0; m < moves && !g->gameOver; m++) {
        int placed = 0;
        for (int s = 0; s < NUM_SLOTS && !placed; s++) {
            if (g->slots[s] < 0) continue;
            for (int y = 0; y < BOARD_H && !placed; y++)
                for (int x = 0; x < BOARD_W && !placed; x++)
                    if (game_can_place(g, g->slots[s], x, y)) {
                        PlaceResult r;
                        game_place(g, s, x, y, &r);
                        placed = 1;
                    }
        }
        if (!placed) break;
    }
}

static void remove_save_set(const char *path)
{
    char side[512];
    remove(path);
    snprintf(side, sizeof(side), "%s.bak", path); remove(side);
    snprintf(side, sizeof(side), "%s.tmp", path); remove(side);
}

// A torn write must be rejected outright, and the rotated backup must carry the
// previous good state so a power loss mid-save can't wipe the file.
static void test_save_corruption(void)
{
    const char *path = "test_corrupt.sav";
    remove_save_set(path);

    Game a, b, h;
    game_init(&a, 20260727u);
    a.best = 4242;
    play_moves(&a, 6);
    CHECK(game_save(&a, path), "first save failed");
    uint32_t firstScore = a.score;

    // second save rotates the first copy into .bak
    b = a;
    play_moves(&b, 6);
    b.best = 9999;
    CHECK(game_save(&b, path), "second save failed");

    // scribble over the live file, leaving the backup intact
    FILE *f = fopen(path, "r+b");
    CHECK(f != NULL, "could not reopen save");
    if (f) {
        fseek(f, 12, SEEK_SET);
        for (int i = 0; i < 24; i++) fputc(0x5A, f);
        fclose(f);
    }

    game_init(&h, 1);
    CHECK(game_load(&h, path), "load should fall back to the backup");
    CHECK(h.best == 4242, "expected the backup's best (4242), got %u", (unsigned)h.best);
    CHECK(h.score == firstScore, "expected the backup's score %u, got %u",
          (unsigned)firstScore, (unsigned)h.score);

    // with both copies unreadable, loading must fail rather than invent state
    char bak[512];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(bak);
    game_init(&h, 1);
    CHECK(!game_load(&h, path), "load should fail when every copy is corrupt");

    remove_save_set(path);
    printf("save corruption + backup fallback OK\n");
}

// Version 1 files (no checksum) predate this format; a best score written by
// the shipped build must still load after the upgrade.
static void test_save_legacy_v1(void)
{
    const char *path = "test_legacy.sav";
    remove_save_set(path);

    Game g;
    game_init(&g, 777u);
    g.best = 31337;
    play_moves(&g, 4);
    CHECK(game_save(&g, path), "save failed");

    // Truncate to the v1 length and stamp version 1: that is byte-for-byte
    // what the previous release wrote.
    long size = 0;
    unsigned char buf[512];
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL, "reopen failed");
    if (!f) return;
    size = (long)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    CHECK(size > 8, "unexpected save size %ld", size);
    buf[4] = 1; buf[5] = 0; buf[6] = 0; buf[7] = 0;      // version = 1
    f = fopen(path, "wb");
    if (f) { fwrite(buf, 1, (size_t)(size - 4), f); fclose(f); }   // drop the CRC

    char bak[512];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(bak);   // force the loader to use the rewritten legacy file

    Game h;
    game_init(&h, 1);
    CHECK(game_load(&h, path), "legacy v1 save should still load");
    CHECK(h.best == 31337, "legacy best lost: got %u", (unsigned)h.best);
    CHECK(h.popupsOn, "legacy save without popups setting should default ON");

    remove_save_set(path);
    printf("legacy v1 save compatibility OK\n");
}

static uint32_t test_crc32(const unsigned char *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

// Version 2 (shipped through v1.4) had no popups field: its reserved byte was
// always 0.  It is still a 100-byte CRC'd record, and must load with popups
// defaulting to ON rather than interpreting that reserved 0 as OFF.
static void test_save_legacy_v2(void)
{
    const char *path = "test_legacy_v2.sav";
    remove_save_set(path);

    Game g, h;
    game_init(&g, 4242u);
    g.best = 27182;
    g.popupsOn = false;              // v3 writes 0 in byte 12, like v2 reserved
    play_moves(&g, 5);
    CHECK(game_save(&g, path), "save failed");

    unsigned char buf[512];
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL, "reopen failed");
    if (!f) return;
    long size = (long)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    CHECK(size == 100, "unexpected save size %ld", size);
    if (size != 100) return;

    buf[4] = 2; buf[5] = 0; buf[6] = 0; buf[7] = 0;      // version = 2
    uint32_t crc = test_crc32(buf, 96);
    buf[96] = (unsigned char)(crc & 0xFF);
    buf[97] = (unsigned char)((crc >> 8) & 0xFF);
    buf[98] = (unsigned char)((crc >> 16) & 0xFF);
    buf[99] = (unsigned char)((crc >> 24) & 0xFF);
    f = fopen(path, "wb");
    CHECK(f != NULL, "rewrite failed");
    if (f) { fwrite(buf, 1, 100, f); fclose(f); }

    char bak[512];
    snprintf(bak, sizeof(bak), "%s.bak", path);
    remove(bak);   // force the loader to use the rewritten v2 file

    game_init(&h, 1);
    CHECK(game_load(&h, path), "legacy v2 save should still load");
    CHECK(h.best == 27182, "legacy v2 best lost: got %u", (unsigned)h.best);
    CHECK(h.popupsOn, "legacy v2 save without popups setting should default ON");

    remove_save_set(path);
    printf("legacy v2 save compatibility OK\n");
}

// Dropping a piece a little off-target should still land where the player
// obviously meant, without the nudge ever producing an illegal placement or
// yanking the piece somewhere far away.
static void test_snap_forgiveness(void)
{
    Game g;
    game_init(&g, 5150);
    memset(g.board, -1, sizeof(g.board));
    int single = find_shape(FAM_SINGLE, 1, 1);
    int gx, gy;

    // dead centre on an empty board: no nudge, exact cell
    CHECK(game_snap(&g, single, 3.0f, 4.0f, &gx, &gy), "empty board should accept");
    CHECK(gx == 3 && gy == 4, "expected (3,4), got (%d,%d)", gx, gy);

    // slightly off centre still rounds to the same cell
    CHECK(game_snap(&g, single, 3.3f, 3.7f, &gx, &gy), "should accept near-centre");
    CHECK(gx == 3 && gy == 4, "expected (3,4), got (%d,%d)", gx, gy);

    // a filled target with the stylus leaning right: nudge onto the free cell
    g.board[4][3] = COL_RED;
    CHECK(game_snap(&g, single, 3.4f, 4.0f, &gx, &gy), "should nudge off the filled cell");
    CHECK(gx == 4 && gy == 4, "expected nudge to (4,4), got (%d,%d)", gx, gy);
    CHECK(game_can_place(&g, single, gx, gy), "nudged cell must be legal");

    // hanging off the right edge: pull back on board rather than reject
    int line3 = find_shape(FAM_LINE3, 3, 1);
    CHECK(game_snap(&g, line3, 5.6f, 1.0f, &gx, &gy), "should pull back in bounds");
    CHECK(gx == 5 && gy == 1, "expected (5,1), got (%d,%d)", gx, gy);
    CHECK(game_can_place(&g, line3, gx, gy), "pulled-back cell must be legal");

    // far outside the board: nothing legal is close, so no snap
    CHECK(!game_snap(&g, single, 12.0f, 4.0f, &gx, &gy), "should not snap from far away");

    // a fully blocked neighbourhood must refuse rather than invent a spot
    Game full;
    game_init(&full, 99);
    for (int y = 0; y < BOARD_H; y++)
        for (int x = 0; x < BOARD_W; x++)
            full.board[y][x] = COL_BLUE;
    full.board[0][0] = -1;                       // only legal cell, far from the drop
    CHECK(!game_snap(&full, single, 5.0f, 5.0f, &gx, &gy),
          "packed board should not snap to a distant hole");

    // and the nudge never exceeds one cell in either axis
    for (int i = 0; i < 400; i++) {
        Game r;
        game_init(&r, 1000u + (uint32_t)i * 37u);
        play_moves(&r, i % 20);
        float fx = (float)(i % 9) + 0.5f * (float)((i / 9) % 3) - 0.5f;
        float fy = (float)((i * 3) % 9) - 0.25f;
        int sx, sy;
        if (!game_snap(&r, single, fx, fy, &sx, &sy)) continue;
        CHECK(game_can_place(&r, single, sx, sy), "snap returned an illegal cell");
        int rx = (int)floorf(fx + 0.5f), ry = (int)floorf(fy + 0.5f);
        CHECK(abs(sx - rx) <= 1 && abs(sy - ry) <= 1,
              "snap moved more than one cell: (%d,%d) -> (%d,%d)", rx, ry, sx, sy);
    }
    printf("snap forgiveness OK\n");
}

static void test_save_load(void)
{
    const char *path = "test_save.sav";
    remove_save_set(path);
    Game g, h;
    game_init(&g, 1234);
    CHECK(g.popupsOn, "popups should default ON");
    play_moves(&g, 12);
    g.popupsOn = false;
    CHECK(game_save(&g, path), "save failed");
    game_init(&h, 1);
    CHECK(h.popupsOn, "fresh game should default popups ON");
    CHECK(game_load(&h, path), "load failed");
    CHECK(h.best == g.best, "best mismatch");
    CHECK(!h.popupsOn, "popups OFF setting should persist across load");
    if (!g.gameOver && (g.score > 0 || game_filled_count(&g) > 0)) {
        CHECK(h.hasSaved, "expected resumable save");
        CHECK(memcmp(h.board, g.board, sizeof(g.board)) == 0, "board mismatch");
        CHECK(memcmp(h.slots, g.slots, sizeof(g.slots)) == 0, "slots mismatch");
        CHECK(h.score == g.score, "score mismatch");
        CHECK(h.combo == g.combo, "combo mismatch");
    }

    // Starting a new run keeps the player's popup preference; saving ON must
    // also overwrite a previously loaded OFF value.
    game_new(&g);
    CHECK(!g.popupsOn, "new game should keep popups preference");
    g.popupsOn = true;
    h.popupsOn = false;
    CHECK(game_save(&g, path), "second save failed");
    CHECK(game_load(&h, path), "second load failed");
    CHECK(h.popupsOn, "popups ON setting should persist across load");
    remove_save_set(path);
    printf("save/load roundtrip OK\n");
}

static void fuzz(int games, uint32_t seed0)
{
    uint64_t totalMoves = 0, totalLines = 0;
    uint32_t maxScore = 0;
    long famCount[FAM_COUNT];
    memset(famCount, 0, sizeof(famCount));

    for (int gi = 0; gi < games; gi++) {
        Game g;
        game_init(&g, seed0 + gi * 7919u);
        int guard = 0;
        while (!g.gameOver && guard++ < 3000) {
            // gather all valid moves
            int ms = 0;
            static int mvSlot[3 * 64], mvX[3 * 64], mvY[3 * 64];
            for (int s = 0; s < NUM_SLOTS; s++) {
                if (g.slots[s] < 0) continue;
                for (int y = 0; y < BOARD_H; y++)
                    for (int x = 0; x < BOARD_W; x++)
                        if (game_can_place(&g, g.slots[s], x, y)) {
                            mvSlot[ms] = s; mvX[ms] = x; mvY[ms] = y; ms++;
                        }
            }
            int fitsBefore = game_fits_remaining(&g);
            CHECK((ms > 0) == (fitsBefore > 0), "fits_remaining inconsistent with move enumeration");
            if (ms == 0) {
                CHECK(false, "no moves available but gameOver not set");
                break;
            }
            int pick = (int)(game_rand(&g) % (uint32_t)ms);
            uint32_t scoreBefore = g.score;
            int slotShape = g.slots[mvSlot[pick]];
            famCount[g_shapes[slotShape].family]++;
            PlaceResult r;
            bool ok = game_place(&g, mvSlot[pick], mvX[pick], mvY[pick], &r);
            CHECK(ok, "valid enumerated move rejected");
            CHECK(g.score >= scoreBefore + g_shapes[slotShape].n, "score did not grow by placed cells");
            CHECK(g.score <= scoreBefore + 10000, "suspicious score jump");
            assert_no_full_lines(&g);
            for (int y = 0; y < BOARD_H; y++)
                for (int x = 0; x < BOARD_W; x++)
                    CHECK(g.board[y][x] >= -1 && g.board[y][x] < NUM_COLORS, "board cell corrupt");
            int slotsLeft = 0;
            for (int s = 0; s < NUM_SLOTS; s++) if (g.slots[s] >= 0) slotsLeft++;
            CHECK(slotsLeft >= 1 && slotsLeft <= 3, "slot count %d out of range", slotsLeft);
            if (r.refilled) CHECK(slotsLeft == 3, "refill should fill all slots");
            totalMoves++;
            totalLines += r.lines;
            if (g.gameOver)
                CHECK(game_fits_remaining(&g) == 0, "gameOver set but a piece still fits");
        }
        CHECK(guard < 3000, "game %d ran away (>3000 moves)", gi);
        if (g.score > maxScore) maxScore = g.score;
    }
    printf("fuzz: %d games, %llu moves, %llu lines cleared, max score %u\n",
           games, (unsigned long long)totalMoves, (unsigned long long)totalLines, maxScore);
    printf("family usage: ");
    for (int f = 0; f < FAM_COUNT; f++) printf("%ld ", famCount[f]);
    printf("\n");
    double avgMoves = (double)totalMoves / games;
    CHECK(avgMoves > 8, "games end suspiciously fast even for random play (avg %.1f)", avgMoves);
}

// A simple greedy player: maximize lines cleared, tiebreak on emptier board.
// If the piece generator is tuned fairly, even this dumb strategy should
// survive a long time — that's the real health check for game feel.
static void greedy_run(int games, int cap, uint32_t seed0)
{
    uint64_t totalMoves = 0;
    int reachedCap = 0;
    uint32_t maxScore = 0;
    for (int gi = 0; gi < games; gi++) {
        Game g;
        game_init(&g, seed0 + gi * 104729u);
        int moves = 0;
        while (!g.gameOver && moves < cap) {
            int bestSlot = -1, bestX = 0, bestY = 0;
            long bestVal = -1000000;
            for (int s = 0; s < NUM_SLOTS; s++) {
                if (g.slots[s] < 0) continue;
                const Shape *sh = &g_shapes[g.slots[s]];
                for (int y = 0; y < BOARD_H; y++)
                    for (int x = 0; x < BOARD_W; x++) {
                        if (!game_can_place(&g, g.slots[s], x, y)) continue;
                        // contact: placed cells hugging walls or existing blocks pack well
                        int contact = 0;
                        for (int c = 0; c < sh->n; c++) {
                            int cx = x + sh->cx[c], cy = y + sh->cy[c];
                            static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
                            for (int d = 0; d < 4; d++) {
                                int nx = cx + dx[d], ny = cy + dy[d];
                                int own = 0;
                                for (int e = 0; e < sh->n; e++)
                                    if (x + sh->cx[e] == nx && y + sh->cy[e] == ny) own = 1;
                                if (own) continue;
                                if (nx < 0 || nx >= BOARD_W || ny < 0 || ny >= BOARD_H) contact++;
                                else if (g.board[ny][nx] >= 0) contact++;
                            }
                        }
                        Game sim = g;
                        PlaceResult r;
                        game_place(&sim, s, x, y, &r);
                        long val = (long)r.lines * 100000 + contact * 120 + sh->n * 30;
                        if (val > bestVal) { bestVal = val; bestSlot = s; bestX = x; bestY = y; }
                    }
            }
            if (bestSlot < 0) break;
            PlaceResult r;
            game_place(&g, bestSlot, bestX, bestY, &r);
            moves++;
        }
        totalMoves += moves;
        if (moves >= cap) reachedCap++;
        if (g.score > maxScore) maxScore = g.score;
    }
    double avg = (double)totalMoves / games;
    printf("greedy: %d games, avg %.1f moves, %d/%d hit the %d-move cap, max score %u\n",
           games, avg, reachedCap, games, cap, maxScore);
    CHECK(avg > 60, "greedy games too short (avg %.1f) - generator likely too cruel", avg);
}

int main(void)
{
    test_shapes();
    test_directed_clear();
    test_cross_clear();
    test_combo_reset();
    test_snap_forgiveness();
    test_save_load();
    test_save_corruption();
    test_save_legacy_v1();
    test_save_legacy_v2();
    fuzz(2000, 0xB10CB1A5u);
    greedy_run(120, 600, 0x5EEDF00Du);
    if (failures) {
        printf("\n*** %d FAILURES ***\n", failures);
        return 1;
    }
    printf("\nall logic tests passed\n");
    return 0;
}
