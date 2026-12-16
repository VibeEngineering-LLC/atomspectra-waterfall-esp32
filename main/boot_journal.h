#pragma once

#include <stddef.h>

void boot_journal_init(const char *fw_version);
int  boot_journal_json(char *out, size_t cap);
