#ifndef XNATIVE_EXEC_RT_INSTANCES_H
#define XNATIVE_EXEC_RT_INSTANCES_H

#include "exec_rt_direct.h"

// In only mode, guest readers still see a 64-byte TLAS header. Wave64
// walkers can ask for the previous node's parent on the first empty pop.
// With zero offsets, UINT32_MAX sends that read to +0x7ffffffc. Node zero
// is invalid too, and its parent resolves to word zero of this header.
static const uint32_t execRtEmptyTlasHeader[16] = {0};

enum { EXEC_RT_INSTANCE_BYTES = 72 };

#endif
