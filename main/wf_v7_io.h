#pragma once
#include <stdio.h>
#ifdef ESP_PLATFORM
size_t wf7_port_write(const void *, size_t, size_t, FILE *);
int wf7_port_flush(FILE *);
int wf7_port_close(FILE *);
#define fwrite wf7_port_write
#define fflush wf7_port_flush
#define fclose wf7_port_close
#endif
