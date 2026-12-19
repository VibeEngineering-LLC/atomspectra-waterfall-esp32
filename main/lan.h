#pragma once
#include <stdbool.h>
#include "cJSON.h"
void lan_init(void);
void lan_reconcile(void);
bool lan_online(void);
void lan_summary(cJSON *obj);
