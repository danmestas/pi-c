/* The rosetta tool (rosetta.c): invokes the unified `rosetta` CLI (query, drift-spec, intent,
 * edit, pnvi-check, ci-gate, precompile, migrate, cfg, compat) through pic_platform's run_program
 * seam with --json output and no shell interpolation. Registered by the composition root
 * (toolreg.h); off by default. */
#ifndef PIC_ROSETTA_H
#define PIC_ROSETTA_H

#include "toolreg.h"

extern const pic_tool_def pic_rosetta_tool;

#endif
