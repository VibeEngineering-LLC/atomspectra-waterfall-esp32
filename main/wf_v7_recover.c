/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "vendor/aswf7/aswf7_resume.h"
#include "wf_v7_read.h"

#define MAJOR 7
#define DIGIT '7'
#define ROW_MAGIC "ROW7"
#define SDK(name) aswf7_##name
#define SDK_OK ASWF7_OK
#define RECOVER_FILE wf_v7_recover_file
#include "wf_recover_native.inc"
