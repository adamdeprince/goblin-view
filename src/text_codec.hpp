#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace dv_text {
/* Standard base64, padding optional. False when it is not base64. */
inline bool
b64_text(std::string_view in, std::string *out)
{
	unsigned	acc = 0;
	int		bits = 0;
	size_t		n = in.size(), pad = 0;

	while (pad < 2 && n > 0 && in[n - 1] == '=') {
		n--;
		pad++;
	}
	if (n % 4 == 1 || (pad > 0 && (n + pad) % 4 != 0))
		return (false);
	out->clear();
	for (size_t i = 0; i < n; i++) {
		unsigned char	c = (unsigned char)in[i];
		unsigned	v;

		if (c >= 'A' && c <= 'Z')
			v = c - 'A';
		else if (c >= 'a' && c <= 'z')
			v = c - 'a' + 26;
		else if (c >= '0' && c <= '9')
			v = c - '0' + 52;
		else if (c == '+')
			v = 62;
		else if (c == '/')
			v = 63;
		else
			return (false);
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out->push_back((char)((acc >> bits) & 0xff));
		}
	}
	return (true);
}

/* Next code point of valid UTF-8 (shortest form, no surrogates). */
inline bool
utf8_next(std::string_view s, size_t *i, uint32_t *cp)
{
	unsigned char	c = (unsigned char)s[*i];
	unsigned	need, min;
	uint32_t	v;

	if (c < 0x80) {
		*cp = c;
		(*i)++;
		return (true);
	}
	if ((c & 0xe0) == 0xc0) {
		need = 1;
		min = 0x80;
		v = c & 0x1f;
	} else if ((c & 0xf0) == 0xe0) {
		need = 2;
		min = 0x800;
		v = c & 0x0f;
	} else if ((c & 0xf8) == 0xf0) {
		need = 3;
		min = 0x10000;
		v = c & 0x07;
	} else
		return (false);
	if (s.size() - *i <= need)
		return (false);
	for (unsigned k = 1; k <= need; k++) {
		unsigned char	cc = (unsigned char)s[*i + k];

		if ((cc & 0xc0) != 0x80)
			return (false);
		v = (v << 6) | (cc & 0x3f);
	}
	if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
		return (false);
	*cp = v;
	*i += need + 1;
	return (true);
}

inline std::string
b64_of(std::string_view in)
{
	static const char	t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	    "abcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string		out;

	for (size_t i = 0; i < in.size(); i += 3) {
		unsigned	v = (unsigned)(unsigned char)in[i] << 16;

		if (i + 1 < in.size())
			v |= (unsigned)(unsigned char)in[i + 1] << 8;
		if (i + 2 < in.size())
			v |= (unsigned char)in[i + 2];
		out += t[(v >> 18) & 63];
		out += t[(v >> 12) & 63];
		out += i + 1 < in.size() ? t[(v >> 6) & 63] : '=';
		out += i + 2 < in.size() ? t[v & 63] : '=';
	}
	return (out);
}

}
