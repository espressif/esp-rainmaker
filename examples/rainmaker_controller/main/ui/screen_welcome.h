#pragma once

#include <stdbool.h>

/* Full-screen "Welcome Home" shown only after the idle overlay is dismissed.
 * Holds for 2 seconds, then opens Home. */
void ui_welcome_show(void);
bool ui_welcome_is_active(void);
