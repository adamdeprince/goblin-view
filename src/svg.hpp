#pragma once
#include <cstddef>

struct dv_svg;
dv_svg *dv_svg_load(const unsigned char *, size_t, unsigned &width, unsigned &height);
void dv_svg_free(dv_svg *);
unsigned char *dv_svg_raster(dv_svg *, unsigned width, unsigned height);
