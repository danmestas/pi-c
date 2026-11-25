/* The monitor runner (docs/design/wakes.md): a monitor's command started detached, writing to its
 * spool, and what core asks of it (its liveness, the spool's size and bytes, how it exited).
 * Bundled: core records the monitor and how far its spool was read (wake.c), and asks these
 * through pic_wake_monitor_ops, which the composition root registers. */
#ifndef PIC_MONITOR_H
#define PIC_MONITOR_H

#include "wake.h"

extern const pic_wake_monitor_ops pic_monitor_ops;

#endif
