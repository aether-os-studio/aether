#pragma once
#include <wayland-server-core.h>

/* Repaint deadlines may fall between two millisecond ticks. */
int wl_event_source_timer_update_ns(struct wl_event_source *source,
                                    uint64_t ns);
