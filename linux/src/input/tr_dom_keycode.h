#pragma once

#include <stdint.h>

/* Map a DOM KeyboardEvent.code (e.g. "KeyA") to a Linux evdev keycode, 0 if unknown. */
uint32_t tr_dom_code_to_evdev(const char *code);
