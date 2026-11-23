#pragma once

#include <stdbool.h>

/* Tab5 NP-F550 (2S) reading. `valid` is false until the INA226 answers
 * and the bus voltage looks like a pack (about 6–8.4 V). */
typedef struct {
    bool valid;
    int  percent;   /* 0–100 */
    bool charging;  /* current is flowing into the pack */
} ui_battery_t;

/* Starts the sampler once. Safe to call from every status bar. */
void ui_battery_start(void);

/* Copy of the latest sample. False when nothing has been read yet. */
bool ui_battery_get(ui_battery_t *out);
