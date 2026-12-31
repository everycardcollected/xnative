// xn_runtime_metal.h: Metal text -> library bytes by the system's own compiler. 1 and *lib (free it), or 0 and why.
#pragma once
#include <stddef.h>
#include <stdint.h>
int xnRuntimeMetal(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]);
