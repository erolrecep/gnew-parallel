/**
 * @file rcre_impl.c
 * @brief Single compilation unit instantiating the amalgamated RCRE v1.1 C23 engine
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#define RCRE_IMPLEMENTATION
#include "rcre.h"
