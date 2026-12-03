#pragma once
// The firmware only logs heap sizes around the panel allocation; report zeros.
#include <stddef.h>

#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_DMA 0

inline size_t heap_caps_get_free_size(int) { return 0; }
inline size_t heap_caps_get_largest_free_block(int) { return 0; }
