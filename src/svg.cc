// Static SVG images are opened from bytes with no base URI. Local files and
// network resources cannot be resolved by the image loader.
#include "svg.hpp"
#include <librsvg/rsvg.h>
#include <expat.h>
#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <new>

struct dv_svg {
	RsvgHandle *handle;
};

static void XMLCALL reject_doctype(void *parser, const XML_Char *, const XML_Char *, const XML_Char *,
				   int)
{
	XML_StopParser(static_cast<XML_Parser>(parser), XML_FALSE);
}

dv_svg *dv_svg_load(const unsigned char *bytes, size_t n, unsigned &width, unsigned &height)
{
	if (!n || ((width == 0) != (height == 0)))
		return nullptr;
	auto parser = XML_ParserCreate("UTF-8");
	if (!parser)
		return nullptr;
	XML_SetUserData(parser, parser);
	XML_SetStartDoctypeDeclHandler(parser, reject_doctype);
	bool valid = true;
	for (size_t i = 0; valid && i < n;) {
		int chunk = static_cast<int>(std::min<size_t>(n - i, INT_MAX));
		valid = XML_Parse(parser, reinterpret_cast<const char *>(bytes + i), chunk,
				  i + chunk == n) == XML_STATUS_OK;
		i += chunk;
	}
	XML_ParserFree(parser);
	if (!valid)
		return nullptr;
	auto *r = rsvg_handle_new_from_data(bytes, n, nullptr);
	if (!r)
		return nullptr;
	rsvg_handle_set_dpi(r, 96.0);
	if (!width) {
		double w, h;
#if LIBRSVG_CHECK_VERSION(2, 52, 0)
		const bool have_size = rsvg_handle_get_intrinsic_size_in_pixels(r, &w, &h);
#else
		// Kylin's librsvg 2.48 exposes the resolved size through the legacy API.
		gboolean has_width, has_height;
		RsvgLength intrinsic_width{}, intrinsic_height{};
		rsvg_handle_get_intrinsic_dimensions(r, &has_width, &intrinsic_width,
						     &has_height, &intrinsic_height, nullptr, nullptr);
		const bool have_size = has_width && has_height &&
		    intrinsic_width.unit != RSVG_UNIT_PERCENT && intrinsic_height.unit != RSVG_UNIT_PERCENT;
		if (have_size) {
			RsvgDimensionData dimensions{};
			rsvg_handle_get_dimensions(r, &dimensions);
			w = dimensions.em;
			h = dimensions.ex;
		}
#endif
		if (!have_size) {
			gboolean view;
			RsvgRectangle box{};
			rsvg_handle_get_intrinsic_dimensions(r, nullptr, nullptr, nullptr, nullptr,
							     &view, &box);
			w = view ? box.width : 0;
			h = view ? box.height : 0;
		}
		if (!(w > 0 && h > 0 && w <= UINT_MAX && h <= UINT_MAX)) {
			g_object_unref(r);
			return nullptr;
		}
		width = static_cast<unsigned>(std::ceil(w));
		height = static_cast<unsigned>(std::ceil(h));
	}
	auto *svg = new (std::nothrow) dv_svg{r};
	if (!svg)
		g_object_unref(r);
	return svg;
}

void dv_svg_free(dv_svg *svg)
{
	if (svg) {
		g_object_unref(svg->handle);
		delete svg;
	}
}

unsigned char *dv_svg_raster(dv_svg *svg, unsigned w, unsigned h)
{
	if (!w || !h || w > INT_MAX || h > INT_MAX || size_t(w) > SIZE_MAX / 4 / h)
		return nullptr;
	auto *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(w), int(h));
	auto *cr = cairo_create(surface);
	RsvgRectangle view{0, 0, double(w), double(h)};
	bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS &&
		  rsvg_handle_render_document(svg->handle, cr, &view, nullptr);
	cairo_destroy(cr);
	cairo_surface_flush(surface);
	auto *rgba = ok ? static_cast<unsigned char *>(malloc(size_t(w) * h * 4)) : nullptr;
	if (rgba) {
		auto *data = cairo_image_surface_get_data(surface);
		auto stride = cairo_image_surface_get_stride(surface);
		for (size_t y = 0; y < h; ++y) {
			const auto *row = reinterpret_cast<const uint32_t *>(data + y * stride);
			for (size_t x = 0; x < w; ++x) {
				uint32_t pixel = row[x], alpha = pixel >> 24;
				auto *dst = rgba + (y * w + x) * 4;
				for (int c = 0; c < 3; ++c)
					dst[c] =
					    alpha
						? ((((pixel >> (16 - 8 * c)) & 255) * 255 + alpha / 2) /
						   alpha)
						: 0;
				dst[3] = alpha;
			}
		}
	}
	cairo_surface_destroy(surface);
	return rgba;
}
