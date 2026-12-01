#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "rmaker_group_model.h"

/* Background warm-up after first power-on and each wake.
 * Fills the node cache, the homes list and the schedule list on the
 * data worker, then pages paint from that cache. */
void ui_prefetch_kick(void);

/* Deep-copy the homes list captured by the last prefetch or Reload.
 * False until the first successful fetch. Caller frees with
 * rmaker_home_array_free. */
bool ui_homes_copy(rmaker_home_t **out, size_t *count);

/* Duplicate into the shared cache. The caller keeps ownership of homes. */
void ui_homes_store(const rmaker_home_t *homes, size_t count);

/* Quiet schedule fetch used by the prefetcher. Does not show Loading. */
void ui_schedules_prefetch(void);

/* Called on the LVGL task after a prefetch lands. No-op unless that
 * page is the one on screen. */
void ui_devices_apply_prefetch(void);
void ui_control_apply_prefetch(void);
void ui_settings_apply_prefetch(void);
void ui_manage_apply_prefetch(void);
