#include "input.h"

#include <nds.h>

// D-pad auto-repeat timing: 16-frame delay, then one step every 5 frames.
#define REPEAT_DELAY    16
#define REPEAT_PERIOD   5

static const uint16_t s_dirs[4] = { KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN };
static uint16_t s_holdFrames[4];
static int s_lastTouchX = 128;
static int s_lastTouchY = 96;

void input_init(void)
{
    scanKeys();
    for (int i = 0; i < 4; i++)
        s_holdFrames[i] = 0;
}

void input_poll(InputState *in)
{
    scanKeys();

    in->down = keysDown();
    in->held = keysHeld();
    in->up = keysUp();
    in->repeat = 0;

    // D-pad auto-repeat.  keysDown() is part of the repeat mask so a fresh
    // press always moves once, then the held directions repeat.
    for (int i = 0; i < 4; i++) {
        uint16_t bit = s_dirs[i];
        if (in->down & bit) {
            s_holdFrames[i] = 0;
            in->repeat |= bit;
        } else if (in->held & bit) {
            s_holdFrames[i]++;
            if (s_holdFrames[i] >= REPEAT_DELAY &&
                ((s_holdFrames[i] - REPEAT_DELAY) % REPEAT_PERIOD) == 0)
                in->repeat |= bit;
        } else {
            s_holdFrames[i] = 0;
        }
    }

    in->touchDown = (in->down & KEY_TOUCH) != 0;
    in->touchHeld = (in->held & KEY_TOUCH) != 0;
    in->touchUp = (in->up & KEY_TOUCH) != 0;

    if (in->touchHeld) {
        touchPosition t;
        touchRead(&t);
        int x = t.px;
        int y = t.py;
        if (x < 0) x = 0;
        if (x > 255) x = 255;
        if (y < 0) y = 0;
        if (y > 191) y = 191;
        s_lastTouchX = x;
        s_lastTouchY = y;
    }
    in->touchX = s_lastTouchX;
    in->touchY = s_lastTouchY;
}
