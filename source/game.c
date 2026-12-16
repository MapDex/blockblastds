#include "game.h"
#include <math.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

Shape g_shapes[MAX_SHAPES];
int g_numShapes = 0;

// ---------------------------------------------------------------------------
// Shape catalogue. '#' = cell, '.' = empty. Every rotation is its own entry;
// pieces arrive pre-rotated, exactly like Block Blast (no rotate button).
// ---------------------------------------------------------------------------
typedef struct {
    uint8_t family;
    uint8_t color;
    const char *p[5];
} PatDef;

static const PatDef PATS[] = {
    { FAM_SINGLE,  COL_YELLOW, { "#" } },

    { FAM_LINE2,   COL_ORANGE, { "##" } },
    { FAM_LINE2,   COL_ORANGE, { "#", "#" } },

    { FAM_LINE3,   COL_CYAN,   { "###" } },
    { FAM_LINE3,   COL_CYAN,   { "#", "#", "#" } },

    { FAM_LINE4,   COL_PINK,   { "####" } },
    { FAM_LINE4,   COL_PINK,   { "#", "#", "#", "#" } },

    { FAM_LINE5,   COL_RED,    { "#####" } },
    { FAM_LINE5,   COL_RED,    { "#", "#", "#", "#", "#" } },

    { FAM_SQ2,     COL_GREEN,  { "##", "##" } },

    { FAM_SQ3,     COL_BLUE,   { "###", "###", "###" } },

    { FAM_RECT23,  COL_PURPLE, { "###", "###" } },
    { FAM_RECT23,  COL_PURPLE, { "##", "##", "##" } },

    { FAM_CORNER2, COL_YELLOW, { "##", "#." } },
    { FAM_CORNER2, COL_YELLOW, { "##", ".#" } },
    { FAM_CORNER2, COL_YELLOW, { "#.", "##" } },
    { FAM_CORNER2, COL_YELLOW, { ".#", "##" } },

    { FAM_T,       COL_PURPLE, { "###", ".#." } },
    { FAM_T,       COL_PURPLE, { ".#", "##", ".#" } },
    { FAM_T,       COL_PURPLE, { ".#.", "###" } },
    { FAM_T,       COL_PURPLE, { "#.", "##", "#." } },

    { FAM_L,       COL_BLUE,   { "#.", "#.", "##" } },
    { FAM_L,       COL_BLUE,   { "###", "#.." } },
    { FAM_L,       COL_BLUE,   { "##", ".#", ".#" } },
    { FAM_L,       COL_BLUE,   { "..#", "###" } },

    { FAM_J,       COL_ORANGE, { ".#", ".#", "##" } },
    { FAM_J,       COL_ORANGE, { "#..", "###" } },
    { FAM_J,       COL_ORANGE, { "##", "#.", "#." } },
    { FAM_J,       COL_ORANGE, { "###", "..#" } },

    { FAM_S,       COL_GREEN,  { ".##", "##." } },
    { FAM_S,       COL_GREEN,  { "#.", "##", ".#" } },

    { FAM_Z,       COL_RED,    { "##.", ".##" } },
    { FAM_Z,       COL_RED,    { ".#", "##", "#." } },

    { FAM_CORNER3, COL_CYAN,   { "#..", "#..", "###" } },
    { FAM_CORNER3, COL_CYAN,   { "###", "#..", "#.." } },
    { FAM_CORNER3, COL_CYAN,   { "###", "..#", "..#" } },
    { FAM_CORNER3, COL_CYAN,   { "..#", "..#", "###" } },
};
#define NUM_PATS ((int)(sizeof(PATS) / sizeof(PATS[0])))

// Relative spawn weights per family, tuned so an average tray carries ~12 cells.
static const uint8_t FAM_WEIGHT[FAM_COUNT] = {
    2,  // SINGLE  (rare lifesaver)
    7,  // LINE2
    8,  // LINE3
    6,  // LINE4
    4,  // LINE5
    8,  // SQ2
    3,  // SQ3
    4,  // RECT23
    8,  // CORNER2
    7,  // T
    7,  // L
    7,  // J
    5,  // S
    5,  // Z
    4,  // CORNER3
};
// Families counted as "small" — they get a weight boost on a crowded board,
// which is the gentle mercy Block Blast is famous for.
static const uint8_t FAM_SMALL[FAM_COUNT] = { 1,1,1,0,0,0,0,0,1,0,0,0,0,0,0 };

static int famVariantStart[FAM_COUNT];
static int famVariantCount[FAM_COUNT];

void shapes_init(void)
{
    if (g_numShapes) return;
    for (int f = 0; f < FAM_COUNT; f++) { famVariantStart[f] = -1; famVariantCount[f] = 0; }
    for (int i = 0; i < NUM_PATS; i++) {
        Shape *s = &g_shapes[g_numShapes];
        memset(s, 0, sizeof(*s));
        s->family = PATS[i].family;
        s->color = PATS[i].color;
        uint8_t w = 0, h = 0, n = 0;
        for (int r = 0; r < 5 && PATS[i].p[r]; r++) {
            for (int c = 0; PATS[i].p[r][c]; c++) {
                if (PATS[i].p[r][c] == '#') {
                    s->cx[n] = (int8_t)c;
                    s->cy[n] = (int8_t)r;
                    n++;
                    if (c + 1 > w) w = (uint8_t)(c + 1);
                }
            }
            h = (uint8_t)(r + 1);
        }
        s->n = n; s->w = w; s->h = h;
        if (famVariantStart[s->family] < 0) famVariantStart[s->family] = g_numShapes;
        famVariantCount[s->family]++;
        g_numShapes++;
    }
}

uint32_t game_rand(Game *g)
{
    uint32_t x = g->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g->rng = x ? x : 0x9e3779b9u;
    return g->rng;
}

int game_filled_count(const Game *g)
{
    int n = 0;
    for (int y = 0; y < BOARD_H; y++)
        for (int x = 0; x < BOARD_W; x++)
            if (g->board[y][x] >= 0) n++;
    return n;
}

bool game_can_place(const Game *g, int shapeIdx, int gx, int gy)
{
    if (shapeIdx < 0 || shapeIdx >= g_numShapes) return false;
    const Shape *s = &g_shapes[shapeIdx];
    for (int i = 0; i < s->n; i++) {
        int x = gx + s->cx[i], y = gy + s->cy[i];
        if (x < 0 || x >= BOARD_W || y < 0 || y >= BOARD_H) return false;
        if (g->board[y][x] >= 0) return false;
    }
    return true;
}

bool game_any_fit(const Game *g, int shapeIdx)
{
    if (shapeIdx < 0) return false;
    const Shape *s = &g_shapes[shapeIdx];
    for (int y = 0; y <= BOARD_H - s->h; y++)
        for (int x = 0; x <= BOARD_W - s->w; x++)
            if (game_can_place(g, shapeIdx, x, y)) return true;
    return false;
}

int game_fits_remaining(const Game *g)
{
    int n = 0;
    for (int i = 0; i < NUM_SLOTS; i++)
        if (g->slots[i] >= 0 && game_any_fit(g, g->slots[i])) n++;
    return n;
}

static int pick_shape(Game *g)
{
    int filled = game_filled_count(g);
    uint32_t w[FAM_COUNT], total = 0;
    for (int f = 0; f < FAM_COUNT; f++) {
        w[f] = FAM_WEIGHT[f];
        // the crowd-pleaser: small pieces get steadily more likely as the board fills
        if (FAM_SMALL[f]) w[f] = w[f] * (uint32_t)(48 + filled) / 48u;
        // and the widow-makers back off on a crowded board
        if (filled > 40 && (f == FAM_SQ3 || f == FAM_RECT23 || f == FAM_LINE5 || f == FAM_CORNER3))
            w[f] = (w[f] * 2) / 3;
        if (w[f] == 0) w[f] = 1;
        total += w[f];
    }
    uint32_t roll = game_rand(g) % total;
    int fam = 0;
    for (; fam < FAM_COUNT; fam++) {
        if (roll < w[fam]) break;
        roll -= w[fam];
    }
    return famVariantStart[fam] + (int)(game_rand(g) % famVariantCount[fam]);
}

static void refill(Game *g)
{
    // pass 1: hold out for a tray where every piece fits the current board
    for (int tries = 0; tries < 60; tries++) {
        for (int i = 0; i < NUM_SLOTS; i++) g->slots[i] = (int16_t)pick_shape(g);
        if (tries < 58 &&
            g_shapes[g->slots[0]].family == g_shapes[g->slots[1]].family &&
            g_shapes[g->slots[1]].family == g_shapes[g->slots[2]].family)
            continue;   // variety: no all-one-family trays
        int fits = 0;
        for (int i = 0; i < NUM_SLOTS; i++)
            if (game_any_fit(g, g->slots[i])) fits++;
        if (fits == NUM_SLOTS) return;
    }
    // pass 2: settle for at least one piece fitting
    for (int tries = 0; tries < 40; tries++) {
        for (int i = 0; i < NUM_SLOTS; i++) g->slots[i] = (int16_t)pick_shape(g);
        for (int i = 0; i < NUM_SLOTS; i++)
            if (game_any_fit(g, g->slots[i])) return;
    }
}

void game_new(Game *g)
{
    memset(g->board, -1, sizeof(g->board));
    g->score = 0;
    g->combo = 0;
    g->comboGrace = 0;
    g->gameOver = false;
    refill(g);
}

void game_init(Game *g, uint32_t seed)
{
    shapes_init();
    memset(g, 0, sizeof(*g));
    g->rng = seed ? seed : 0x1234567u;
    g->best = 0;
    g->hasSaved = false;
    g->popupsOn = true;              // popup texts ON by default
    game_new(g);
}

int game_preview_lines(const Game *g, int shapeIdx, int gx, int gy,
                       uint8_t rows[BOARD_H], uint8_t cols[BOARD_W])
{
    const Shape *s = &g_shapes[shapeIdx];
    bool ghost[BOARD_H][BOARD_W];
    memset(ghost, 0, sizeof(ghost));
    for (int i = 0; i < s->n; i++) {
        int x = gx + s->cx[i], y = gy + s->cy[i];
        if (x < 0 || x >= BOARD_W || y < 0 || y >= BOARD_H) return 0;
        ghost[y][x] = true;
    }
    int n = 0;
    for (int y = 0; y < BOARD_H; y++) {
        bool full = true;
        for (int x = 0; x < BOARD_W; x++)
            if (g->board[y][x] < 0 && !ghost[y][x]) { full = false; break; }
        rows[y] = full;
        if (full) n++;
    }
    for (int x = 0; x < BOARD_W; x++) {
        bool full = true;
        for (int y = 0; y < BOARD_H; y++)
            if (g->board[y][x] < 0 && !ghost[y][x]) { full = false; break; }
        cols[x] = full;
        if (full) n++;
    }
    return n;
}

// Squared cell distance a drop may be nudged. Candidates are one cell away at
// most, so this only ever accepts a neighbour the stylus was already leaning
// toward rather than teleporting the piece across the board.
#define SNAP_MAX_D2 1.45f

bool game_snap(const Game *g, int shapeIdx, float fx, float fy, int *outX, int *outY)
{
    int gx = (int)floorf(fx + 0.5f);
    int gy = (int)floorf(fy + 0.5f);
    *outX = gx; *outY = gy;
    if (game_can_place(g, shapeIdx, gx, gy)) return true;

    float bestD = SNAP_MAX_D2;
    bool found = false;
    for (int oy = -1; oy <= 1; oy++) {
        for (int ox = -1; ox <= 1; ox++) {
            int cx = gx + ox, cy = gy + oy;
            if (!game_can_place(g, shapeIdx, cx, cy)) continue;
            float ddx = (float)cx - fx, ddy = (float)cy - fy;
            float d = ddx * ddx + ddy * ddy;
            if (d < bestD) { bestD = d; *outX = cx; *outY = cy; found = true; }
        }
    }
    return found;
}

bool game_place(Game *g, int slot, int gx, int gy, PlaceResult *out)
{
    memset(out, 0, sizeof(*out));
    memset(out->clearedColor, -1, sizeof(out->clearedColor));
    if (g->gameOver || slot < 0 || slot >= NUM_SLOTS) return false;
    int si = g->slots[slot];
    if (si < 0 || !game_can_place(g, si, gx, gy)) return false;

    const Shape *s = &g_shapes[si];
    for (int i = 0; i < s->n; i++)
        g->board[gy + s->cy[i]][gx + s->cx[i]] = (int8_t)s->color;
    g->slots[slot] = -1;

    out->slot = slot; out->shape = si; out->px = gx; out->py = gy;
    uint32_t gained = s->n;   // 1 point per placed cell

    // find completed rows/columns
    for (int y = 0; y < BOARD_H; y++) {
        bool full = true;
        for (int x = 0; x < BOARD_W; x++) if (g->board[y][x] < 0) { full = false; break; }
        if (full) out->rows[out->numRows++] = (uint8_t)y;
    }
    for (int x = 0; x < BOARD_W; x++) {
        bool full = true;
        for (int y = 0; y < BOARD_H; y++) if (g->board[y][x] < 0) { full = false; break; }
        if (full) out->cols[out->numCols++] = (uint8_t)x;
    }
    out->lines = out->numRows + out->numCols;

    if (out->lines > 0) {
        g->combo++;
        g->comboGrace = 2;
        // snapshot colors, then clear the union of full rows/cols
        for (int i = 0; i < out->numRows; i++) {
            int y = out->rows[i];
            for (int x = 0; x < BOARD_W; x++) {
                out->clearedColor[y][x] = g->board[y][x];
                g->board[y][x] = -1;
            }
        }
        for (int i = 0; i < out->numCols; i++) {
            int x = out->cols[i];
            for (int y = 0; y < BOARD_H; y++) {
                if (out->clearedColor[y][x] < 0) out->clearedColor[y][x] = g->board[y][x];
                g->board[y][x] = -1;
            }
        }
        // 1 line = 100, 2 = 300, 3 = 600... then the combo multiplier (+25% per combo step)
        uint32_t base = 100u * (uint32_t)out->lines * (uint32_t)(out->lines + 1) / 2u;
        gained += base * (uint32_t)(g->combo + 3) / 4u;
    } else {
        if (g->comboGrace > 0) g->comboGrace--;
        else g->combo = 0;
    }
    out->comboAfter = g->combo;

    if (out->lines > 0 && game_filled_count(g) == 0) {
        out->allClear = true;
        gained += 300;
    }

    g->score += gained;
    if (g->score > g->best) g->best = g->score;
    out->gained = gained;

    if (g->slots[0] < 0 && g->slots[1] < 0 && g->slots[2] < 0) {
        refill(g);
        out->refilled = true;
    }
    if (game_fits_remaining(g) == 0) {
        g->gameOver = true;
        out->gameOverNow = true;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
// The file is never overwritten in place. A new copy is written alongside it
// and the previous one is kept as ".bak", so losing power mid-write costs at
// most the last few seconds of play instead of the whole save. A CRC over the
// payload catches a torn or truncated write rather than trusting the bytes.
#define SAVE_MAGIC   0x42423344u   // "BB3D"
#define SAVE_VERSION 3u
#define SAVE_V2_VERSION 2u
#define SAVE_PATH_MAX 320

typedef struct {
    uint32_t magic, version;
    uint32_t best;
    uint8_t popupsOn, hasGame; // v3 uses the former reserved byte for popups
    uint8_t pad[2];
    uint32_t score;
    int8_t board[BOARD_H][BOARD_W];
    int16_t slots[NUM_SLOTS];
    int8_t combo, comboGrace;
    uint32_t rng;
    uint32_t crc;              // CRC32 of every byte before this field
} SaveBlob;

// Version 1 was the same layout without the trailing CRC. Files that old are
// still accepted so an existing best score survives the upgrade.
#define SAVE_V1_SIZE (offsetof(SaveBlob, crc))

static uint32_t save_crc(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

static void save_sidecar(char *out, size_t cap, const char *path, const char *suffix)
{
    snprintf(out, cap, "%s%s", path, suffix);
}

static bool save_write(const SaveBlob *b, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = fwrite(b, sizeof(*b), 1, f);
    bool ok = (n == 1) && (fflush(f) == 0);
    if (fclose(f) != 0) ok = false;
    if (!ok) remove(path);
    return ok;
}

bool game_save(const Game *g, const char *path)
{
    SaveBlob b;
    memset(&b, 0, sizeof(b));
    b.magic = SAVE_MAGIC; b.version = SAVE_VERSION;
    b.best = g->best;
    b.popupsOn = g->popupsOn ? 1 : 0;
    b.hasGame = (!g->gameOver && (g->score > 0 || game_filled_count(g) > 0)) ? 1 : 0;
    b.score = g->score;
    memcpy(b.board, g->board, sizeof(b.board));
    memcpy(b.slots, g->slots, sizeof(b.slots));
    b.combo = g->combo; b.comboGrace = g->comboGrace;
    b.rng = g->rng;
    b.crc = save_crc(&b, SAVE_V1_SIZE);

    char tmp[SAVE_PATH_MAX], bak[SAVE_PATH_MAX];
    save_sidecar(tmp, sizeof(tmp), path, ".tmp");
    save_sidecar(bak, sizeof(bak), path, ".bak");

    if (!save_write(&b, tmp)) return false;

    // Rotate: current becomes the backup, then the new file takes its place.
    // FAT cannot rename onto an existing name, so clear the target first.
    remove(bak);
    rename(path, bak);              // no-op when there is no save yet
    if (rename(tmp, path) != 0) {
        rename(bak, path);          // put the previous save back
        remove(tmp);
        return false;
    }
    return true;
}

static bool save_read(const char *path, SaveBlob *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    memset(out, 0, sizeof(*out));
    size_t n = fread(out, 1, sizeof(*out), f);
    fclose(f);
    if (out->magic != SAVE_MAGIC) return false;
    if (out->version == 1u) return n == SAVE_V1_SIZE;
    if (out->version != SAVE_VERSION && out->version != SAVE_V2_VERSION)
        return false;
    if (n != sizeof(*out)) return false;
    return out->crc == save_crc(out, SAVE_V1_SIZE);
}

static void save_apply(Game *g, const SaveBlob *b)
{
    g->best = b->best;
    // Legacy v1/v2 saves had no popups setting: default to ON.
    g->popupsOn = (b->version >= SAVE_VERSION) ? (b->popupsOn != 0) : true;
    if (b->rng) g->rng = b->rng;
    g->hasSaved = false;

    if (!b->hasGame) return;

    // validate before trusting
    for (int y = 0; y < BOARD_H; y++)
        for (int x = 0; x < BOARD_W; x++)
            if (b->board[y][x] < -1 || b->board[y][x] >= NUM_COLORS) return;
    for (int i = 0; i < NUM_SLOTS; i++)
        if (b->slots[i] < -1 || b->slots[i] >= g_numShapes) return;
    bool anyPiece = false;
    for (int i = 0; i < NUM_SLOTS; i++) if (b->slots[i] >= 0) anyPiece = true;
    if (!anyPiece) return;

    memcpy(g->board, b->board, sizeof(g->board));
    memcpy(g->slots, b->slots, sizeof(g->slots));
    g->score = b->score;
    g->combo = b->combo; g->comboGrace = b->comboGrace;
    g->gameOver = false;
    g->hasSaved = true;
}

bool game_load(Game *g, const char *path)
{
    SaveBlob b;
    if (save_read(path, &b)) { save_apply(g, &b); return true; }

    char bak[SAVE_PATH_MAX];
    save_sidecar(bak, sizeof(bak), path, ".bak");
    if (save_read(bak, &b)) { save_apply(g, &b); return true; }
    return false;
}
