#pragma once
#include "esp_http_server.h"
void sd_archive_init(void);
esp_err_t sd_request(httpd_req_t *req);


#include "cJSON.h"
void sd_summary(cJSON *root);
