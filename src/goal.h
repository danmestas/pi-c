/* Goals (docs/design/wakes.md): the stop policy that says whether a goal is met when a request
 * ends, and the wake tool, by which the model starts a monitor, a loop or a goal (asking the
 * person first for a loop or a goal), paces a loop, and says a goal is done or blocked. Bundled:
 * core records the goal and its rounds and enforces their bounds; this decides. */
#ifndef PIC_GOAL_H
#define PIC_GOAL_H

#include "policy.h"
#include "toolreg.h"

extern const pic_stop_policy pic_goal_policy;
extern const pic_tool_def pic_wake_tool;

#endif
