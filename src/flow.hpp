#pragma once

#include <cstdint>
#include <utility>

// Bit 2 exchanges the physical axes. Bits 0 and 1 reverse the inline and
// line axes respectively. Extents and positions use the same units.
inline std::pair<int64_t, int64_t> dv_flow_logical(unsigned flow, int64_t width, int64_t height,
						   int64_t x, int64_t y)
{
	if (flow & 4) {
		std::swap(width, height);
		std::swap(x, y);
	}
	return {flow & 1 ? width - 1 - x : x, flow & 2 ? height - 1 - y : y};
}

inline std::pair<int64_t, int64_t> dv_flow_physical(unsigned flow, int64_t width, int64_t height,
						    int64_t x, int64_t y)
{
	if (flow & 1)
		x = (flow & 4 ? height : width) - 1 - x;
	if (flow & 2)
		y = (flow & 4 ? width : height) - 1 - y;
	return flow & 4 ? std::pair(y, x) : std::pair(x, y);
}

struct dv_reading_hint {
	// 0 auto, 1 right, 2 left, 3 down, 4 up, 5 end, 6 relative, 7 absolute.
	uint8_t kind;
	bool line_break;
	int x, y;
	auto operator<=>(const dv_reading_hint &) const = default;
};
