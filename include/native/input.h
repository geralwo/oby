#ifndef OBY_INPUT_H
#define OBY_INPUT_H

#include <stdint.h>

/* Modifier bits, matching `Input::Mod` in src/prelude/Input.oby. */
#define INPUT_MOD_SHIFT 1
#define INPUT_MOD_CTRL  2
#define INPUT_MOD_ALT   4

/* A decoded SGR mouse report (`ESC [ < b ; x ; y M|m`). */
typedef struct {
    int is_mouse;   /* 1 when the decoded sequence was a mouse report */
    int code;       /* the SGR `b` value: button, modifiers, and kind */
    int x, y;       /* 1-based, as reported */
    int release;    /* 1 for the `m` terminator */
} InputMouseEvent;

/* Process-wide decoded stdin batch. Native calls are serialized; one application
   event loop must coordinate poll/wait plus queries as a logical transaction.
   Decoder reads share io's stdin read-ahead. Returned text is an owned snapshot. */
void input_register_natives(void);
/* Clear keyboard/mouse/partial-sequence state and release the text buffer under
   the decoder lock. Waits for active poll/wait; cannot cancel a blocked wait. */
void input_shutdown(void);

/* Test hook: decode one key from `len` bytes of a terminal stream. Returns the
   bytes consumed (0 = incomplete sequence); writes the key code, the modifier
   bits, and any mouse report. A complete but unknown sequence reports key 0
   with `is_mouse` clear. */
int input_decode_test(const uint8_t *bytes, int len, int *key, int *mods,
                      InputMouseEvent *mouse);

#endif // OBY_INPUT_H
