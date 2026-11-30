// Projection of per-window accessibility metadata onto an attached terminal.
// Every command and reply uses OSC 777 through the display's terminal stream.
#include "silkie_access.hpp"
#include "silkie.hpp"
#include "text_codec.hpp"
#include <algorithm>
#include <charconv>
#include <climits>
#include <memory>
#include <iomanip>
#include <sstream>
#include <optional>
#include <set>
#include <tuple>
#include <json-c/json.h>

__attribute__((weak)) std::vector<std::pair<unsigned, unsigned>>
dv_access_placements(dv_window *, const dv_view &, unsigned id)
{
	return {{id, 1}};
}

using Fields = dv_wire_fields;
using Object = std::tuple<unsigned, std::string, uint64_t>; // window, operation, child ID
struct dv_access_window {
	std::map<Object, Fields> objects;
	std::map<unsigned, std::vector<dv_cell>> labels;
	std::map<Object, unsigned> placement_ids;
	unsigned label_cols = 0, label_rows = 0;
	std::map<std::string, Fields> styles;
	std::vector<Fields> speech_queue;
};

struct dv_access_peer {
	struct Request {
		unsigned window;
		std::string selector, id;
	};
	std::map<unsigned, Request> pending;
	std::map<Object, unsigned> names;
	std::set<Object> live_names;
	std::map<std::string, Fields> styles;
	std::map<Object, std::vector<Fields>> shown;
	unsigned next_request = 0, next_name = 0, speaking = 0;
};

static std::string frame(const std::string &sel, const Fields &fields)
{
	std::string result = "\033]777;" + sel + ";v=1:op=" + fields.at("op");
	for (const auto &[k, v] : fields)
		if (k != "op" && k != "v")
			result += ":" + k + "=" + v;
	return result + "\033\\";
}

static void child(dv_window *w, const std::string &sel, const Fields &fields)
{
	auto data = frame(sel, fields);
	dv_window_pty_send(w, data.data(), data.size());
}

static void host(dv_peer *p, const std::string &sel, const Fields &fields)
{
	auto data = frame(sel, fields);
	dv_host_send_peer(p, data.data(), data.size());
}

static void ack(dv_window *w, const std::string &sel, const Fields &f, const char *status)
{
	if (f.contains("id"))
		child(w, sel, {{"op", "ack"}, {"id", f.at("id")}, {"status", status}});
}

static std::optional<unsigned> number(const Fields &f, const char *name)
{
	auto it = f.find(name);
	if (it == f.end())
		return {};
	unsigned value;
	auto &s = it->second;
	auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), value);
	if (err != std::errc{} || end != s.data() + s.size())
		return {};
	return value;
}

static dv_access_peer &state(dv_peer *p)
{
	if (!p->access)
		p->access = new dv_access_peer;
	return *p->access;
}

static dv_access_window &state(dv_window *w)
{
	if (!w->access)
		w->access = new dv_access_window;
	return *w->access;
}

static void request(dv_peer *p, dv_window *w, const std::string &sel, Fields fields)
{
	if (fields.contains("id")) {
		auto &st = state(p);
		if (st.pending.size() == INT_MAX) {
			ack(w, sel, fields, "ENOMEM");
			return;
		}
		do {
			st.next_request = st.next_request % INT_MAX + 1;
		} while (st.pending.contains(st.next_request));
		st.pending.emplace(st.next_request, dv_access_peer::Request{w->id, sel, fields["id"]});
		fields["id"] = std::to_string(st.next_request);
	}
	host(p, sel, fields);
}

static unsigned object_name(dv_peer *p, const Object &object)
{
	auto &st = state(p);
	st.live_names.insert(object);
	auto [it, inserted] = st.names.try_emplace(object);
	if (inserted) {
		if (st.next_name == UINT_MAX) {
			std::set<unsigned> used;
			for (const auto &[key, id] : st.names)
				used.insert(id);
			unsigned id = 1;
			while (id && used.contains(id))
				++id;
			if (!id)
				dv_fatal("terminal accessibility object ID space exhausted");
			it->second = id;
		} else
			it->second = ++st.next_name;
	}
	return it->second;
}

static std::string encode(std::string_view in)
{
	const char hex[] = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : in) {
		if (c >= 33 && c <= 126 && c != ':' && c != '%' && c != '=')
			out += char(c);
		else {
			out += '%';
			out += hex[c / 16];
			out += hex[c % 16];
		}
	}
	return out;
}

static bool decode(std::string_view s, std::string &out)
{
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] != '%') {
			out += s[i];
			continue;
		}
		unsigned byte;
		if (i + 2 >= s.size())
			return false;
		auto end = s.data() + i + 3;
		auto result = std::from_chars(end - 2, end, byte, 16);
		if (result.ec != std::errc{} || result.ptr != end)
			return false;
		out += char(byte);
		i += 2;
	}
	return true;
}

using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

static void append_json_code_unit(std::string &text, uint32_t unit)
{
	constexpr char hex[] = "0123456789abcdef";
	text += "\\u";
	for (int shift = 12; shift >= 0; shift -= 4)
		text += hex[(unit >> shift) & 0xf];
}

static Json parse_json(const std::string &encoded)
{
	std::string text;
	if (!decode(encoded, text) || text.find('\0') != text.npos)
		return {nullptr, json_object_put};
	// Stream long documents in the chunks accepted by json-c's int API.
	size_t depth = 0, max_depth = 1, copied = 0;
	bool string = false, escaped = false;
	std::string ascii;
	for (size_t offset = 0; offset < text.size();) {
		const auto start = offset;
		uint32_t c;
		if (!dv_text::utf8_next(text, &offset, &c))
			return {nullptr, json_object_put};
		// Some json-c builds reject literal UTF-8 in strict mode. Preserve the
		// same code points as JSON escapes, including when reading our own output.
		if (c >= 0x80) {
			if (!string || escaped)
				return {nullptr, json_object_put};
			ascii.append(text, copied, start - copied);
			if (c > 0xffff) {
				c -= 0x10000;
				append_json_code_unit(ascii, 0xd800 + (c >> 10));
				c = 0xdc00 + (c & 0x3ff);
			}
			append_json_code_unit(ascii, c);
			copied = offset;
			continue;
		}
		if (escaped) {
			escaped = false;
			continue;
		}
		if (string && c == '\\')
			escaped = true;
		else if (c == '"')
			string = !string;
		else if (!string && (c == '[' || c == '{'))
			max_depth = std::max(max_depth, ++depth + 1);
		else if (!string && (c == ']' || c == '}') && depth)
			--depth;
	}
	if (max_depth > INT_MAX)
		return {nullptr, json_object_put};
	if (copied) {
		ascii.append(text, copied, text.size() - copied);
		text = std::move(ascii);
	}
	auto *tok = json_tokener_new_ex(static_cast<int>(max_depth));
	if (!tok)
		return {nullptr, json_object_put};
	json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
	Json value{nullptr, json_object_put};
	for (size_t at = 0; at < text.size();) {
		auto length = int(std::min<size_t>(text.size() - at, INT_MAX));
		value.reset(json_tokener_parse_ex(tok, text.data() + at, length));
#if JSON_C_VERSION_NUM >= 0x000e00
		at += json_tokener_get_parse_end(tok);
#else
		// json-c 0.13 exposes the offset on the tokener itself.
		at += tok->char_offset;
#endif
		if (json_tokener_get_error(tok) != json_tokener_continue) {
			if (at != text.size() || json_tokener_get_error(tok) != json_tokener_success)
				value.reset();
			break;
		}
	}
	json_tokener_free(tok);
	return value;
}

static std::string json_field(json_object *v)
{
	return encode(json_object_to_json_string_ext(v, JSON_C_TO_STRING_PLAIN));
}

static json_object *member(json_object *v, const char *key)
{
	json_object *value = nullptr;
	json_object_object_get_ex(v, key, &value);
	return value;
}

static bool plain_text(const Fields &f, const char *key, bool multiline = false)
{
	auto it = f.find(key);
	if (it == f.end())
		return true;
	std::string decoded;
	if (!decode(it->second, decoded))
		return false;
	for (size_t i = 0; i < decoded.size();) {
		uint32_t ch;
		if (!dv_text::utf8_next(decoded, &i, &ch) || (ch >= 127 && ch < 160) ||
		    (ch < 32 && !(multiline && (ch == 9 || ch == 10))))
			return false;
	}
	return true;
}

static bool offset_to_byte(const std::string &text, int64_t offset, size_t &pos)
{
	if (offset < 0)
		return false;
	pos = 0;
	uint32_t cp;
	while (offset--)
		if (pos >= text.size() || !dv_text::utf8_next(text, &pos, &cp))
			return false;
	return true;
}

static bool valid_view(json_object *doc)
{
	auto *frame = member(doc, "frame"), *text = member(doc, "text"),
	     *revision = member(doc, "revision");
	if (!json_object_is_type(text, json_type_string) ||
	    !json_object_is_type(revision, json_type_int) || json_object_get_int64(revision) <= 0 ||
	    !json_object_is_type(frame, json_type_array) || json_object_array_length(frame) != 4)
		return false;
	for (unsigned i = 0; i < 4; ++i) {
		auto *n = json_object_array_get_idx(frame, i);
		if (!json_object_is_type(n, json_type_int) ||
		    json_object_get_int64(n) < (i < 2 ? INT_MIN : 0) ||
		    json_object_get_int64(n) > INT_MAX)
			return false;
	}
	std::string_view bytes(json_object_get_string(text), json_object_get_string_len(text));
	size_t count = 0;
	for (size_t pos = 0; pos < bytes.size(); ++count) {
		uint32_t cp;
		if (!dv_text::utf8_next(bytes, &pos, &cp))
			return false;
	}
	auto offset = [&](json_object *n) {
		return json_object_is_type(n, json_type_int) && json_object_get_int64(n) >= 0 &&
		       uint64_t(json_object_get_int64(n)) <= count;
	};
	if (auto *caret = member(doc, "caret"); caret && !offset(caret))
		return false;
	for (const char *key : {"selection", "visible"}) {
		auto *pair = member(doc, key);
		if (pair && (!json_object_is_type(pair, json_type_array) ||
			     json_object_array_length(pair) != 2 ||
			     !offset(json_object_array_get_idx(pair, 0)) ||
			     !offset(json_object_array_get_idx(pair, 1))))
			return false;
	}
	auto *rects = member(doc, "rects");
	if (!rects)
		return true;
	if (!json_object_is_type(rects, json_type_array))
		return false;
	for (size_t i = 0; i < json_object_array_length(rects); ++i) {
		auto *r = json_object_array_get_idx(rects, i);
		if (!json_object_is_type(r, json_type_array) || json_object_array_length(r) != 6 ||
		    !offset(json_object_array_get_idx(r, 0)) || !offset(json_object_array_get_idx(r, 1)))
			return false;
		for (int j = 2; j < 6; ++j) {
			auto *n = json_object_array_get_idx(r, j);
			if (!json_object_is_type(n, json_type_int) &&
			    !json_object_is_type(n, json_type_double))
				return false;
		}
	}
	return true;
}

// Merge editor deltas into a complete document so a new display can attach
// after the application published its first revision.
static bool merge_view(Fields &update, const Fields *previous)
{
	auto delta = parse_json(update["data"]);
	if (!delta || !json_object_is_type(delta.get(), json_type_object))
		return false;
	auto doc = previous ? parse_json(previous->at("data"))
			    : Json(json_object_new_object(), json_object_put);
	if (!doc)
		return false;
	if (auto *edit = member(delta.get(), "edit")) {
		auto *old = member(doc.get(), "text");
		if (!json_object_is_type(old, json_type_string) ||
		    !json_object_is_type(edit, json_type_array) || json_object_array_length(edit) != 3)
			return false;
		auto *insert = json_object_array_get_idx(edit, 2);
		if (!json_object_is_type(json_object_array_get_idx(edit, 0), json_type_int) ||
		    !json_object_is_type(json_object_array_get_idx(edit, 1), json_type_int) ||
		    !json_object_is_type(insert, json_type_string))
			return false;
		std::string text(json_object_get_string(old), json_object_get_string_len(old));
		size_t first, last;
		if (!offset_to_byte(text, json_object_get_int64(json_object_array_get_idx(edit, 0)),
				    first) ||
		    !offset_to_byte(text, json_object_get_int64(json_object_array_get_idx(edit, 1)),
				    last) ||
		    last < first)
			return false;
		text.replace(first, last - first, json_object_get_string(insert),
			     json_object_get_string_len(insert));
		if (text.size() > INT_MAX)
			return false; // json-c string lengths use int.
		json_object_object_add(doc.get(), "text",
				       json_object_new_string_len(text.data(), int(text.size())));
	}
	json_object_object_foreach(delta.get(), key, val)
	{
		if (std::string_view(key) != "edit")
			json_object_object_add(doc.get(), key, json_object_get(val));
	}
	if (!valid_view(doc.get()))
		return false;
	update["data"] = json_field(doc.get());
	return true;
}

// The cache holds a complete view for reattach. On an existing serial link,
// a caret movement or a one-character change only needs a delta.
static Fields view_delta(const Fields &before, const Fields &after)
{
	auto old_doc = parse_json(before.at("data")), new_doc = parse_json(after.at("data"));
	if (!old_doc || !new_doc)
		return after;
	Json diff(json_object_new_object(), json_object_put);
	json_object_object_foreach(new_doc.get(), key, value)
	{
		auto *previous = member(old_doc.get(), key);
		if (json_object_equal(previous, value))
			continue;
		if (std::string_view(key) == "text" && previous &&
		    !json_object_equal(member(old_doc.get(), "revision"),
				       member(new_doc.get(), "revision"))) {
			std::string_view old_text(json_object_get_string(previous),
						  json_object_get_string_len(previous));
			std::string_view new_text(json_object_get_string(value),
						  json_object_get_string_len(value));
			size_t first = 0, suffix = 0,
			       common = std::min(old_text.size(), new_text.size());
			auto continuation = [](char c) {
				return (static_cast<unsigned char>(c) & 0xc0) == 0x80;
			};
			while (first < common && old_text[first] == new_text[first])
				++first;
			while (first && first < old_text.size() && continuation(old_text[first]))
				--first;
			while (suffix < common - first && old_text[old_text.size() - 1 - suffix] ==
							      new_text[new_text.size() - 1 - suffix])
				++suffix;
			while (suffix && continuation(old_text[old_text.size() - suffix]))
				--suffix;
			auto length = [&](std::string_view bytes) {
				return std::count_if(bytes.begin(), bytes.end(),
						     [&](char c) { return !continuation(c); });
			};
			auto start = length(old_text.substr(0, first)),
			     finish = start +
				      length(old_text.substr(first, old_text.size() - first - suffix));
			auto inserted = new_text.substr(first, new_text.size() - first - suffix);
			Json edit(json_object_new_array(), json_object_put);
			json_object_array_add(edit.get(), json_object_new_int64(start));
			json_object_array_add(edit.get(), json_object_new_int64(finish));
			json_object_array_add(
			    edit.get(), json_object_new_string_len(inserted.data(),
								   static_cast<int>(inserted.size())));
			if (json_field(edit.get()).size() < json_field(value).size()) {
				json_object_object_add(diff.get(), "edit", edit.release());
				continue;
			}
		}
		json_object_object_add(diff.get(), key, json_object_get(value));
	}
	auto projected = after;
	projected["data"] = json_field(diff.get());
	return projected;
}

static std::pair<int64_t, int64_t> display_cell(dv_window *w, dv_peer *p, int64_t x, int64_t y)
{
	auto [px, py] = dv_flow_physical(w->screen.flow, w->lcols, w->lrows,
					 std::clamp<int64_t>(x, INT_MIN, INT_MAX),
					 std::clamp<int64_t>(y, INT_MIN, INT_MAX));
	int border = dv_window_framed(w);
	return {px + w->geom.x + border - w->ox - p->view.vx,
		py + w->geom.y + border - w->oy - p->view.vy};
}

static void put_index(json_object *array, size_t index, int64_t value)
{
	json_object_array_put_idx(array, index, json_object_new_int64(value));
}

static std::vector<Fields> project(dv_peer *p, dv_window *w, const Object &key, Fields f)
{
	if (w->hidden || w->aside || w->screen.sb_off)
		return {};
	const auto &op = f["op"];
	if (op == "view") {
		auto doc = parse_json(f["data"]);
		if (!doc)
			return {};
		auto *r = member(doc.get(), "frame");
		auto [x, y] = display_cell(w, p, json_object_get_int64(json_object_array_get_idx(r, 0)),
					   json_object_get_int64(json_object_array_get_idx(r, 1)));
		put_index(r, 0, x);
		put_index(r, 1, y);
		if (json_object_get_boolean(member(doc.get(), "pixels"))) {
			auto scale = [&](json_object *a, int i, bool horizontal) {
				unsigned child_px =
				    horizontal ? w->session->desktop.xpixel : w->session->desktop.ypixel;
				unsigned host_px = horizontal ? p->tty.xpixel : p->tty.ypixel;
				if (child_px && host_px && child_px != host_px)
					json_object_array_put_idx(
					    a, i,
					    json_object_new_double(
						json_object_get_double(json_object_array_get_idx(a, i)) *
						host_px / child_px));
			};
			scale(r, 2, true);
			scale(r, 3, false);
			auto *rects = member(doc.get(), "rects");
			if (json_object_is_type(rects, json_type_array))
				for (size_t i = 0; i < json_object_array_length(rects); ++i) {
					auto *rect = json_object_array_get_idx(rects, i);
					if (!json_object_is_type(rect, json_type_array) ||
					    json_object_array_length(rect) != 6)
						return {};
					for (int j = 2; j < 6; ++j)
						scale(rect, j, j % 2 == 0);
				}
		}
		if (!dv_window_has_focus(w))
			json_object_object_add(doc.get(), "focused", json_object_new_boolean(false));
		f["data"] = json_field(doc.get());
		f["view"] = std::to_string(object_name(p, key));
		return {f};
	}
	if (op == "set-text") {
		std::vector<Fields> spans;
		auto row = number(f, "row").value(), end = number(f, "end_row").value();
		auto start = number(f, "column").value(), stop = number(f, "end_column").value();
		for (unsigned y = row; y <= end; ++y) {
			unsigned lo = y == row ? start - 1 : 0,
				 hi = y == end ? stop - 1 : w->screen.cols;
			for (unsigned x = lo; x < hi;) {
				auto [px, py] = display_cell(w, p, x, y - 1);
				auto visible = [&](int64_t cx, int64_t cy) {
					if (cx < 0 || cy < 0 || cx >= p->tty.cols || cy >= p->tty.rows)
						return false;
					auto *s = w->session;
					if (!s->owner)
						return true;
					int64_t dx = cx + p->view.vx, dy = cy + p->view.vy;
					return dx >= 0 && dy >= 0 && dx < s->desktop.cols &&
					       dy < s->desktop.rows &&
					       size_t(dy * s->desktop.cols + dx) < s->owner->size() &&
					       (*s->owner)[size_t(dy * s->desktop.cols + dx)] == w->id;
				};
				++x;
				if (!visible(px, py))
					continue;
				int64_t last = px;
				while (x < hi &&
				       display_cell(w, p, x, y - 1) == std::pair(last + 1, py) &&
				       visible(last + 1, py)) {
					++last;
					++x;
				}
				auto span = f;
				if (!spans.empty() && span.contains("label")) {
					span.erase("label");
					span["role"] = "decorative";
				}
				span["row"] = span["end_row"] = std::to_string(py + 1);
				span["column"] = std::to_string(px + 1);
				span["end_column"] = std::to_string(last + 2);
				span["range"] = std::to_string(
				    object_name(p, {w->id, "range." + std::to_string(std::get<2>(key)),
						    spans.size()}));
				spans.push_back(std::move(span));
			}
		}
		return spans;
	}
	if (!w->screen.kpl)
		return {};
	auto di = number(f, "i"), dp = number(f, "p");
	if (!di || !dp)
		return {};
	for (auto &[id, place] : *w->screen.kpl) {
		if (!place.used || place.child_id != *di || place.pid != *dp ||
		    place.alt != w->screen.alt_on)
			continue;
		std::vector<Fields> result;
		for (auto [hi, hp] : dv_access_placements(w, p->view, id)) {
			auto item = f;
			item["i"] = std::to_string(hi);
			item["p"] = std::to_string(hp);
			if (op == "set-glyphs") {
				auto glyphs = parse_json(f["glyphs"]);
				if (!glyphs || !json_object_is_type(glyphs.get(), json_type_array))
					return {};
				for (size_t i = 0; i < json_object_array_length(glyphs.get()); ++i) {
					auto *next =
					    member(json_object_array_get_idx(glyphs.get(), i), "next");
					if (!json_object_is_type(next, json_type_array) ||
					    json_object_array_length(next) != 3)
						continue;
					const char *mode =
					    json_object_get_string(json_object_array_get_idx(next, 0));
					if (mode && std::string_view(mode) == "cell") {
						auto [x, y] = display_cell(
						    w, p,
						    json_object_get_int64(
							json_object_array_get_idx(next, 1)),
						    json_object_get_int64(
							json_object_array_get_idx(next, 2)));
						put_index(next, 1, x);
						put_index(next, 2, y);
					}
				}
				item["glyphs"] = json_field(glyphs.get());
			}
			result.push_back(std::move(item));
		}
		return result;
	}
	return {};
}

static void clear_host(dv_peer *p, const Fields &f)
{
	Fields clear;
	auto op = f.at("op");
	if (op == "view")
		clear = {{"op", "clear-view"}, {"view", f.at("view")}};
	else if (op == "set-text")
		clear = {{"op", "clear-text"}, {"range", f.at("range")}};
	else if (op == "set-image")
		clear = {{"op", "clear-image"}, {"i", f.at("i")}, {"p", f.at("p")}};
	else
		clear = {{"op", "set-glyphs"}, {"i", f.at("i")}, {"p", f.at("p")}, {"glyphs", "[]"}};
	host(p, "a11y", clear);
}

static bool text_range(dv_window *, const Fields &, std::vector<dv_cell> &);

static void expire_objects(dv_window *w)
{
	auto &st = *w->access;
	std::erase_if(st.objects, [&](const auto &entry) {
		const auto &[key, fields] = entry;
		if (std::get<1>(key) == "set-text") {
			std::vector<dv_cell> current;
			auto id = unsigned(std::get<2>(key));
			if (st.label_cols == w->screen.cols && st.label_rows == w->screen.rows &&
			    text_range(w, fields, current) && current == st.labels.at(id))
				return false;
			st.labels.erase(id);
			return true;
		}
		auto placement = st.placement_ids.find(key);
		if (placement == st.placement_ids.end())
			return false;
		if (w->screen.kpl && w->screen.kpl->contains(placement->second))
			return false;
		st.placement_ids.erase(placement);
		return true;
	});
}

void dv_access_paint(dv_peer *p, bool repainted)
{
	if (!p->session || !dv_silkie_peer_offers(p, "a11y"))
		return;
	std::map<Object, std::vector<Fields>> wanted;
	dv_window *w;
	TAILQ_FOREACH (w, &p->session->desktop.windows, entry)
		if (w->access) {
			expire_objects(w);
			for (const auto &[key, fields] : w->access->objects) {
				auto frames = project(p, w, key, fields);
				if (!frames.empty())
					wanted.emplace(key, std::move(frames));
			}
		}
	if (wanted.empty() && !p->access)
		return;
	auto &peer = state(p);
	std::erase_if(peer.names,
		      [&](const auto &entry) { return !peer.live_names.contains(entry.first); });
	peer.live_names.clear();
	auto &shown = state(p).shown;
	for (const auto &[key, frames] : shown)
		for (const auto &f : frames) {
			const auto same_target = [&](const Fields &candidate) {
				for (const char *id : {"view", "range", "i", "p"})
					if (f.contains(id) && f.at(id) != candidate.at(id))
						return false;
				return true;
			};
			if (!wanted.contains(key) ||
			    std::none_of(wanted.at(key).begin(), wanted.at(key).end(), same_target))
				clear_host(p, f);
		}
	for (const auto &[key, frames] : wanted)
		if (!shown.contains(key) || frames != shown.at(key) ||
		    (repainted && std::get<1>(key) == "set-text"))
			for (const auto &f : frames) {
				if (std::get<1>(key) == "view" && shown.contains(key) &&
				    !shown.at(key).empty())
					host(p, "a11y", view_delta(shown.at(key).front(), f));
				else
					host(p, "a11y", f);
			}
	shown = std::move(wanted);
}

static bool text_range(dv_window *w, const Fields &f, std::vector<dv_cell> &cells)
{
	auto r = number(f, "row"), c = number(f, "column"), er = number(f, "end_row"),
	     ec = number(f, "end_column");
	if (!r || !c || !er || !ec || !*r || !*c || !*er || !*ec || *r > w->screen.rows ||
	    *er > w->screen.rows || *c > w->screen.cols || *ec > uint64_t(w->screen.cols) + 1 ||
	    std::pair(*r, *c) >= std::pair(*er, *ec))
		return false;
	for (unsigned y = *r; y <= *er; ++y) {
		unsigned a = y == *r ? *c - 1 : 0, b = y == *er ? *ec - 1 : w->screen.cols;
		auto *row = w->screen.cells + size_t(y - 1) * w->screen.cols;
		cells.insert(cells.end(), row + a, row + b);
	}
	return true;
}

void dv_access_program(dv_window *w, const std::string &sel, Fields f)
{
	for (const auto &[k, v] : f)
		if (v.find_first_of("\033\a\r\n") != v.npos || k.find_first_of("\033\a\r\n") != k.npos)
			return;
	const auto op = f["op"];
	dv_peer *first = nullptr;
	for (auto *p = dv_host_first_peer(); p; p = TAILQ_NEXT(p, entry))
		if (p->session == w->session && p->display && dv_silkie_peer_offers(p, sel.c_str())) {
			first = p;
			break;
		}
	if (!first && (sel == "speech" || op == "announce")) {
		ack(w, sel, f, "ENOTSUP");
		return;
	}
	auto &st = state(w);
	if (sel == "speech") {
		if (op == "query") {
			request(first, w, sel, f);
			return;
		}
		static const std::set<std::string> ops = {
		    "set-style", "clear-style", "speak", "character", "sound",	"silence",
		    "queue",	 "dispatch",	"stop",	 "pause",     "resume", "reset"};
		if (!ops.contains(op))
			return;
		if (auto it = f.find("style"); it != f.end())
			it->second = "odin-" + std::to_string(w->id) + "-" + it->second;
		auto &peer = state(first);
		for (const auto &[name, style] : st.styles)
			if (!peer.styles.contains(name) || peer.styles.at(name) != style) {
				host(first, sel, style);
				peer.styles[name] = style;
			}
		if (op == "set-style" || op == "clear-style") {
			if (!f.contains("style"))
				return;
			if (op == "set-style") {
				st.styles[f["style"]] = f;
				st.styles[f["style"]].erase("id");
			} else
				st.styles.erase(f["style"]);
			if (op == "set-style")
				peer.styles[f["style"]] = st.styles.at(f["style"]);
			else
				peer.styles.erase(f["style"]);
		} else if (op == "stop" || op == "reset") {
			st.speech_queue.clear();
			if (op == "reset") {
				for (const auto &[name, style] : st.styles)
					host(first, sel, {{"op", "clear-style"}, {"style", name}});
				st.styles.clear();
			}
			if (peer.speaking != w->id) {
				ack(w, sel, f, "OK");
				return;
			}
			peer.speaking = 0;
			f["op"] = "stop";
		} else if (op == "pause" || op == "resume") {
			if (peer.speaking != w->id) {
				ack(w, sel, f, "OK");
				return;
			}
		} else if (op == "queue" || ((op == "sound" || op == "silence") && f["queued"] == "1")) {
			auto event = f;
			event.erase("id");
			st.speech_queue.push_back(std::move(event));
			ack(w, sel, f, "OK");
			return;
		} else {
			if (op == "dispatch") {
				for (const auto &event : st.speech_queue)
					host(first, sel, event);
				st.speech_queue.clear();
			}
			if (peer.speaking != w->id)
				f.erase("interrupt");
			peer.speaking = w->id;
		}
		request(first, w, sel, std::move(f));
		return;
	}
	if (!plain_text(f, "label") || !plain_text(f, "name") || !plain_text(f, "description", true) ||
	    !plain_text(f, "details", true))
		return;
	if (f.contains("purpose") && f["purpose"] != "essential" && f["purpose"] != "informative" &&
	    f["purpose"] != "decorative")
		return;
	if (op == "set-text" && f["role"] != "prompt" && f["role"] != "status" &&
	    f["role"] != "completion" && f["role"] != "decorative")
		return;
	expire_objects(w);
	if (op == "announce") {
		request(first, w, sel, std::move(f));
		return;
	}
	std::string type;
	uint64_t id;
	unsigned physical_id = 0;
	if (op == "set-text" || op == "clear-text" || op == "view" || op == "clear-view") {
		type = op.ends_with("text") ? "set-text" : "view";
		auto value = number(f, type == "view" ? "view" : "range");
		if (!value || !*value)
			return;
		id = *value;
	} else if (op == "set-image" || op == "clear-image" || op == "set-glyphs") {
		auto i = number(f, "i"), placement = number(f, "p");
		if (!i || !*i || !placement || !*placement)
			return;
		bool found = false;
		if (w->screen.kpl)
			for (const auto &[k, v] : *w->screen.kpl)
				if (v.used && v.child_id == *i && v.pid == *placement &&
				    v.alt == w->screen.alt_on) {
					found = true;
					physical_id = k;
					break;
				}
		if (!found) {
			ack(w, sel, f, "ENOENT");
			return;
		}
		type = op == "set-glyphs" ? op : "set-image";
		id = (uint64_t(*i) << 32) | *placement;
	} else
		return;
	Object key{w->id, type, id};
	bool clear = op.starts_with("clear-");
	if (clear && !st.objects.contains(key) && type != "set-image") {
		ack(w, sel, f, "ENOENT");
		return;
	}
	auto fields = f;
	fields.erase("id");
	if (clear) {
		st.objects.erase(key);
		st.placement_ids.erase(key);
		if (type == "set-text")
			st.labels.erase(unsigned(id));
	} else {
		if (op == "view" &&
		    !merge_view(fields, st.objects.contains(key) ? &st.objects.at(key) : nullptr)) {
			ack(w, sel, f, "EINVAL");
			return;
		}
		if (op == "set-text") {
			std::vector<dv_cell> cells;
			if (!text_range(w, f, cells)) {
				ack(w, sel, f, "EINVAL");
				return;
			}
			auto point = [](const Fields &fields, bool end) {
				return std::pair(*number(fields, end ? "end_row" : "row"),
						 *number(fields, end ? "end_column" : "column"));
			};
			std::erase_if(st.objects, [&](const auto &entry) {
				if (std::get<1>(entry.first) != "set-text" ||
				    point(f, false) >= point(entry.second, true) ||
				    point(entry.second, false) >= point(f, true))
					return false;
				st.labels.erase(unsigned(std::get<2>(entry.first)));
				return true;
			});
			st.labels[unsigned(id)] = std::move(cells);
			st.label_cols = w->screen.cols;
			st.label_rows = w->screen.rows;
		}
		if (op == "set-glyphs") {
			auto glyphs = parse_json(f["glyphs"]);
			if (!glyphs || !json_object_is_type(glyphs.get(), json_type_array)) {
				ack(w, sel, f, "EINVAL");
				return;
			}
			std::set<std::pair<int64_t, int64_t>> coords;
			for (size_t index = 0; index < json_object_array_length(glyphs.get()); ++index) {
				auto *glyph = json_object_array_get_idx(glyphs.get(), index);
				auto *x = member(glyph, "x"), *y = member(glyph, "y");
				if (!json_object_is_type(x, json_type_int) ||
				    !json_object_is_type(y, json_type_int) ||
				    json_object_get_int64(x) < 0 || json_object_get_int64(y) < 0 ||
				    !coords.emplace(json_object_get_int64(x), json_object_get_int64(y))
					 .second) {
					ack(w, sel, f, "EINVAL");
					return;
				}
			}
		}
		if (physical_id)
			st.placement_ids[key] = physical_id;
		st.objects[key] = std::move(fields);
	}
	w->session->dirty = 1;
	ack(w, sel, f, "OK");
}

void dv_access_reply(dv_peer *p, const std::string &sel, Fields f)
{
	if (!p->access || !p->session)
		return;
	auto &st = *p->access;
	if (sel == "a11y" && f["op"] == "reveal") {
		auto view = number(f, "view");
		if (!view)
			return;
		for (const auto &[key, name] : st.names)
			if (name == *view && std::get<1>(key) == "view") {
				dv_window *w;
				TAILQ_FOREACH (w, &p->session->desktop.windows, entry)
					if (w->id == std::get<0>(key) && w->access &&
					    w->access->objects.contains(key)) {
						f["view"] = std::to_string(std::get<2>(key));
						child(w, sel, f);
						break;
					}
				break;
			}
		return;
	}
	auto id = number(f, "id");
	if (!id)
		return;
	auto it = st.pending.find(*id);
	if (it == st.pending.end() || sel != it->second.selector ||
	    (f["op"] != "ack" && f["op"] != "cap"))
		return;
	dv_window *w;
	TAILQ_FOREACH (w, &p->session->desktop.windows, entry)
		if (w->id == it->second.window) {
			f["id"] = it->second.id;
			child(w, sel, f);
			break;
		}
	st.pending.erase(it);
}

void dv_access_screen_changed(dv_window *w)
{
	if (!w->access)
		return;
	auto &st = *w->access;
	std::erase_if(st.objects, [](const auto &entry) {
		const auto &op = std::get<1>(entry.first);
		return op == "set-text" || op == "view";
	});
	st.labels.clear();
	w->session->dirty = 1;
}

void dv_access_image_changed(dv_window *w, unsigned image)
{
	if (!w->access)
		return;
	auto &st = *w->access;
	std::erase_if(st.objects, [&](const auto &entry) {
		if (!st.placement_ids.contains(entry.first) ||
		    unsigned(std::get<2>(entry.first) >> 32) != image)
			return false;
		st.placement_ids.erase(entry.first);
		return true;
	});
}

void dv_access_forget(dv_window *w)
{
	if (!w->access)
		return;
	for (auto *p = dv_host_first_peer(); p; p = TAILQ_NEXT(p, entry))
		if (p->session == w->session && p->access) {
			auto &st = *p->access;
			std::erase_if(st.pending,
				      [&](const auto &entry) { return entry.second.window == w->id; });
			std::erase_if(st.names, [&](const auto &entry) {
				return std::get<0>(entry.first) == w->id;
			});
			if (st.speaking == w->id) {
				host(p, "speech", {{"op", "stop"}});
				st.speaking = 0;
			}
			for (const auto &[name, style] : w->access->styles)
				if (st.styles.erase(name))
					host(p, "speech", {{"op", "clear-style"}, {"style", name}});
		}
	delete w->access;
	w->access = nullptr;
}

void dv_access_detach(dv_peer *p)
{
	if (!p->access)
		return;
	if (p->session)
		for (const auto &[id, req] : p->access->pending) {
			dv_window *w;
			TAILQ_FOREACH (w, &p->session->desktop.windows, entry)
				if (w->id == req.window) {
					ack(w, req.selector, {{"id", req.id}}, "ENOTSUP");
					break;
				}
		}
	for (const auto &[key, frames] : p->access->shown)
		for (const auto &f : frames)
			clear_host(p, f);
	for (const auto &[name, style] : p->access->styles)
		host(p, "speech", {{"op", "clear-style"}, {"style", name}});
	if (p->access->speaking)
		host(p, "speech", {{"op", "stop"}});
	delete p->access;
	p->access = nullptr;
}

// Live upgrades keep the child PTYs and the display connection. Preserve
// both namespaces, including replies that were in flight at the handover.
static std::string pack_fields(const Fields &fields)
{
	std::ostringstream out;
	for (const auto &[key, value] : fields)
		out << ' ' << std::quoted(key) << ' ' << std::quoted(value);
	return out.str();
}

static Fields unpack_fields(std::istream &in)
{
	std::string key, value;
	Fields fields;
	while (in >> std::quoted(key) >> std::quoted(value))
		fields.emplace(key, value);
	return fields;
}

static std::string object_key(const Object &key)
{
	return std::to_string(std::get<0>(key)) + " " + std::get<1>(key) + " " +
	       std::to_string(std::get<2>(key));
}

static bool read_key(std::istream &in, Object &key)
{
	return bool(in >> std::get<0>(key) >> std::get<1>(key) >> std::get<2>(key));
}

std::vector<std::string> dv_access_save(dv_window *w)
{
	std::vector<std::string> records;
	if (!w->access)
		return records;
	expire_objects(w);
	for (const auto &[key, object] : w->access->objects)
		if (!w->access->placement_ids.contains(
			key)) // Image placements are redrawn after upgrade.
			records.push_back("object " + object_key(key) + pack_fields(object));
	for (const auto &[name, style] : w->access->styles)
		records.push_back("style" + pack_fields(style));
	for (const auto &event : w->access->speech_queue)
		records.push_back("queue" + pack_fields(event));
	return records;
}

void dv_access_restore(dv_window *w, const char *record)
{
	std::istringstream in(record);
	std::string type;
	Object key;
	in >> type;
	if (type == "object" && read_key(in, key) && std::get<0>(key) == w->id) {
		auto object = unpack_fields(in);
		if (object.contains("op") &&
		    (object.at("op") == "view" || object.at("op") == "set-text"))
			state(w).objects.emplace(key, std::move(object));
	} else if (type == "style" || type == "queue") {
		auto fields = unpack_fields(in);
		if (!fields.contains("op"))
			return;
		if (type == "queue")
			state(w).speech_queue.push_back(std::move(fields));
		else if (fields.contains("style"))
			state(w).styles[fields.at("style")] = fields;
	}
}

void dv_access_restore_labels(dv_window *w)
{
	if (!w->access)
		return;
	auto &st = *w->access;
	st.label_cols = w->screen.cols;
	st.label_rows = w->screen.rows;
	std::erase_if(st.objects, [&](const auto &entry) {
		if (std::get<1>(entry.first) != "set-text")
			return false;
		return !text_range(w, entry.second, st.labels[unsigned(std::get<2>(entry.first))]);
	});
}

std::vector<std::string> dv_access_save(dv_peer *p)
{
	std::vector<std::string> records;
	if (!p->access)
		return records;
	const auto &st = *p->access;
	records.push_back("counters " + std::to_string(st.next_name) + " " +
			  std::to_string(st.next_request) + " " + std::to_string(st.speaking));
	for (const auto &[id, r] : st.pending)
		records.push_back("pending " + std::to_string(id) + " " + std::to_string(r.window) +
				  " " + r.selector + " " + r.id);
	for (const auto &[key, name] : st.names)
		records.push_back("name " + object_key(key) + " " + std::to_string(name));
	for (const auto &[key, frames] : st.shown)
		for (const auto &f : frames)
			records.push_back("shown " + object_key(key) + pack_fields(f));
	for (const auto &[name, style] : st.styles)
		records.push_back("style" + pack_fields(style));
	return records;
}

void dv_access_restore(dv_peer *p, const char *record)
{
	std::istringstream in(record);
	std::string type;
	unsigned id;
	Object key;
	auto &st = state(p);
	in >> type;
	if (type == "counters")
		in >> st.next_name >> st.next_request >> st.speaking;
	else if (type == "pending") {
		dv_access_peer::Request r;
		if (in >> id >> r.window >> r.selector >> r.id)
			st.pending.emplace(id, std::move(r));
	} else if (type == "name" && read_key(in, key) && (in >> id))
		st.names[key] = id;
	else if (type == "shown" && read_key(in, key)) {
		auto fields = unpack_fields(in);
		if (fields.contains("op"))
			st.shown[key].push_back(std::move(fields));
	} else if (type == "style") {
		auto fields = unpack_fields(in);
		if (fields.contains("style"))
			st.styles[fields.at("style")] = fields;
	}
}
