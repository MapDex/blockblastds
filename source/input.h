// Nintendo DS button + touchscreen front-end for Block Blast DS.
//
// input_poll() is the only place scanKeys()/touchRead() are called, once per
// frame in the main loop, as recommended by the BlocksDS input tutorial.
#ifndef INPUT_H
#define INPUT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t down;          // keys pressed this frame
    uint16_t held;          // keys currently held
    uint16_t up;            // keys released this frame
    uint16_t repeat;        // D-pad with 16-frame delay / 5-frame repeat

    bool touchDown;
    bool touchHeld;
    bool touchUp;
    int touchX;             // calibrated bottom-screen coordinates, 0..255
    int touchY;             // 0..191 (last held position while released)
} InputState;

void input_init(void);
void input_poll(InputState *in);

#endif
