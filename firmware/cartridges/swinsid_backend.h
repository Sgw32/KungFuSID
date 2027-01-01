#ifndef SWINSID_BACKEND_H
#define SWINSID_BACKEND_H

#include <stdint.h>

void swinsid_backend_reset(void);
void swinsid_backend_write(uint8_t address, uint8_t value);
void swinsid_backend_cycle(void);

#endif
