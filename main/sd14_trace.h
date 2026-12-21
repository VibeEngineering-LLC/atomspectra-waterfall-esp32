#pragma once
#include <stdint.h>
// Only the mutex owner sets the phase. Zero also covers untracked operations.
enum { SD14_NONE, SD14_WF_WRITE, SD14_WF_FLUSH, SD14_WF_SYNC,
       SD14_AS_OPEN, SD14_AS_WRITE, SD14_AS_COMMIT, SD14_WF_CLOSE };
uint32_t sd14_flash_phase(void);
void sd14_set_phase(uint32_t phase);
uint32_t sd14_deferred(void);
