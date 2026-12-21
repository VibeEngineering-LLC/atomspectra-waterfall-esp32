/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "vendor/aswf8/aswf8_resume.h"
#include "wf_v7_read.h"

#define MAJOR 8
#define DIGIT '8'
#define ROW_MAGIC "ROW8"
#define SDK(name) aswf8_##name
#define SDK_OK ASWF8_OK
#define RECOVER_FILE wf_v8_recover_file
#include "wf_recover_native.inc"
