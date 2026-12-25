// What libdvm needs of libogc's <ogc/disc_io.h>.
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t sec_t;
#define FEATURE_MEDIUM_CANREAD  1
#define FEATURE_MEDIUM_CANWRITE 2
typedef struct DISC_INTERFACE DISC_INTERFACE;
