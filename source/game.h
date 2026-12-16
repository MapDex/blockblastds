// Block Blast DS - core game logic (portable C, no platform dependencies).
// This file + game.c compile on PC too, so the rules can be fuzz-tested.
#ifndef GAME_H
#define GAME_H

#include <stdint.h>
#include <stdbool.h>

#define BOARD_W 8
#define BOARD_H 8
#define NUM_SLOTS 3
#define SHAPE_MAX_CELLS 9
#define MAX_SHAPES 40

// Block colors (palette lives in render.c, indices live here)
enum {
    COL_RED, COL_ORANGE, COL_YELLOW, COL_GREEN,
    COL_CYAN, COL_BLUE, COL_PURPLE, COL_PINK,
    NUM_COLORS
};

// Piece families (weights + colors are per-family; rotations are separate shapes)
enum {
    FAM_SINGLE, FAM_LINE2, FAM_LINE3, FAM_LINE4, FAM_LINE5,
    FAM_SQ2, FAM_SQ3, FAM_RECT23, FAM_CORNER2,
    FAM_T, FAM_L, FAM_J, FAM_S, FAM_Z, FAM_CORNER3,
    FAM_COUNT
};

typedef struct {
    uint8_t n;                       // number of cells
    int8_t cx[SHAPE_MAX_CELLS];      // cell offsets, normalized to min 0
    int8_t cy[SHAPE_MAX_CELLS];
    uint8_t w, h;                    // bounding box
    uint8_t color;                   // COL_*
    uint8_t family;                  // FAM_*
} Shape;

extern Shape g_shapes[MAX_SHAPES];
extern int g_numShapes;
void shapes_init(void);

typedef struct {
    int8_t board[BOARD_H][BOARD_W];  // -1 empty, else COL_*
    int16_t slots[NUM_SLOTS];        // shape index, -1 when consumed
    uint32_t score;
    uint32_t best;
    int8_t combo;                    // consecutive-clear counter
    int8_t comboGrace;               // non-clearing placements allowed before combo resets
    bool gameOver;
    bool hasSaved;                   // a resumable game existed in the save file
    bool popupsOn;                   // popup texts setting (persisted in save)
    uint32_t rng;
} Game;

// Everything the frontend needs to animate one placement.
typedef struct {
    int slot, shape, px, py;                     // what was placed and where
    uint8_t rows[BOARD_H]; int numRows;          // cleared row indices
    uint8_t cols[BOARD_W]; int numCols;          // cleared column indices
    int8_t clearedColor[BOARD_H][BOARD_W];       // pre-clear color of each cleared cell, -1 elsewhere
    uint32_t gained;                             // score delta
    int lines;                                   // rows+cols cleared
    int comboAfter;
    bool allClear;                               // board became empty
    bool refilled;                               // tray was refilled with 3 new pieces
    bool gameOverNow;                            // no remaining piece fits anywhere
} PlaceResult;

void     game_init(Game *g, uint32_t seed);      // once at boot (calls shapes_init)
void     game_new(Game *g);                      // fresh board + tray (keeps best/rng)
uint32_t game_rand(Game *g);
bool     game_can_place(const Game *g, int shapeIdx, int gx, int gy);
bool     game_any_fit(const Game *g, int shapeIdx);
int      game_fits_remaining(const Game *g);     // how many tray pieces still fit somewhere
bool     game_place(Game *g, int slot, int gx, int gy, PlaceResult *out);
// Which rows/cols would complete if shape were placed at gx,gy (for the glow preview).
int      game_preview_lines(const Game *g, int shapeIdx, int gx, int gy,
                            uint8_t rows[BOARD_H], uint8_t cols[BOARD_W]);
// Snap a fractional drop position to a legal cell, allowing a nudge of up to one
// cell toward whichever neighbour the stylus was leaning at. Returns false when
// nothing legal is close enough, leaving *outX/*outY at the plain rounded cell.
bool     game_snap(const Game *g, int shapeIdx, float fx, float fy, int *outX, int *outY);
int      game_filled_count(const Game *g);
bool     game_save(const Game *g, const char *path);
bool     game_load(Game *g, const char *path);

#endif
