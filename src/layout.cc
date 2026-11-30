/*
 * Copyright (c) 2026 Adam DePrince <adam.deprince@gmail.com>
 */

#include "dv.hpp"
#include "silkie.hpp"

#include <algorithm>
#include <charconv>
#include <sstream>

bool
dv_layout_managed(const dv_window *w)
{
	return w->tab != nullptr && (w->session->tmux || w->tab->root != w->pane);
}

dv_geom
dv_layout_frame(const dv_window *w)
{
	if (dv_layout_managed(w))
		return w->tab->root->rect;
	dv_geom rect = w->geom;
	rect.cols = dv_frame_cols(&w->geom, dv_window_framed(w));
	rect.rows = dv_frame_rows(&w->geom, dv_window_framed(w));
	return rect;
}

static dv_geom
workspace(const dv_session *s)
{
	const auto &d = s->desktop;
	return {0, 0, d.cols, d.rows - (s->tmux && d.rows > 1 ? 1u : 0u)};
}

static void
remember_float(dv_window *w)
{
	auto *tab = w->tab;
	bool framed = w->zoomed || w->framed;
	dv_geom rect = w->zoomed ? w->saved : w->geom;
	if (!w->zoomed && w->squeezed && rect.x == w->fitted.x &&
	    rect.y == w->fitted.y && rect.cols == w->fitted.cols &&
	    rect.rows == w->fitted.rows)
		rect = w->want;
	rect.cols = dv_frame_cols(&rect, framed);
	rect.rows = dv_frame_rows(&rect, framed);
	tab->floating = rect;
	tab->framed = framed;
	tab->hidden = w->hidden;
}

static void
set_hidden(dv_window *w, bool hidden)
{
	if (hidden && !w->hidden) {
		dv_pointer_cancel(w);
		dv_silkie_cancel_window(w);
	}
	w->hidden = hidden;
}

static void
set_rect(dv_window *w, dv_geom rect, bool framed)
{
	if (w->geom.x != rect.x || w->geom.y != rect.y || w->framed != framed) {
		dv_pointer_cancel(w);
		dv_silkie_cancel_window(w);
	}
	w->geom = rect;
	w->framed = framed;
	w->squeezed = 0;
	if (!w->locked && (w->lcols != rect.cols || w->lrows != rect.rows))
		dv_window_set_pty_size(w);
}

static void
restore_float(dv_window *w)
{
	auto *tab = w->tab;
	auto rect = tab->floating;
	const auto &d = w->session->desktop;
	if (tab->framed) {
		rect.cols = rect.cols > 2 ? rect.cols - 2 : 1;
		rect.rows = rect.rows > 2 ? rect.rows - 2 : 1;
	}
	auto fitted = rect;
	dv_clamp_geom(d.cols, d.rows, tab->framed, &fitted);
	set_hidden(w, tab->hidden);
	w->saved = fitted;
	if (w->zoomed) {
		set_rect(w, workspace(w->session), false);
		return;
	}
	set_rect(w, fitted, tab->framed);
	w->want = rect;
	w->fitted = fitted;
	w->squeezed = rect.x != fitted.x || rect.y != fitted.y ||
	    rect.cols != fitted.cols || rect.rows != fitted.rows;
}

static std::vector<dv_pane *>
nodes(dv_pane *root)
{
	std::vector<dv_pane *> found{root};
	for (size_t i = 0; i < found.size(); i++) {
		auto *node = found[i];
		if (node->window == nullptr) {
			found.push_back(node->first);
			found.push_back(node->second);
		}
	}
	return found;
}

static bool
measure(const std::vector<dv_pane *> &tree, dv_geom rect, unsigned cell,
    unsigned gap)
{
	for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
		auto *node = *it;
		if (node->window != nullptr) {
			node->min_cols = node->min_rows = cell;
			continue;
		}
		auto *a = node->first, *b = node->second;
		// Each child is capped by the actual layout dimensions. One
		// extra cell records that a required extent exceeds the viewport.
		node->min_cols = std::min((uint64_t)rect.cols + 1, node->below ?
		    std::max(a->min_cols, b->min_cols) : a->min_cols + b->min_cols + gap);
		node->min_rows = std::min((uint64_t)rect.rows + 1, node->below ?
		    a->min_rows + b->min_rows + gap : std::max(a->min_rows, b->min_rows));
	}
	auto *root = tree.front();
	return root->min_cols <= rect.cols && root->min_rows <= rect.rows;
}

static void
reflow_tab(dv_session *s, dv_tab &tab)
{
	auto rect = s->tmux ? workspace(s) : tab.floating;
	bool visible = s->tmux ? s->desktop.focused != nullptr &&
	    s->desktop.focused->tab == &tab : !tab.hidden;
	if (auto *w = tab.root->window) {
		if (s->tmux) {
			tab.root->rect = rect;
			set_hidden(w, !visible);
			set_rect(w, rect, false);
		}
		return;
	}
	const auto desk = workspace(s);
	dv_clamp_geom(desk.cols, desk.rows, 0, &rect);
	auto tree = nodes(tab.root);
	bool framed = !s->tmux;
	unsigned gap = s->tmux ? 1 : 0;
	bool fits = measure(tree, rect, framed ? 3 : 1, gap);
	if (!fits) {
		framed = false;
		gap = 0;
		fits = measure(tree, rect, 1, 0);
	}

	bool zoom = tab.active->zoomed;
	tab.root->rect = rect;
	if (!fits) {
		for (auto *node : tree) {
			if (node != tab.root)
				node->rect = {};
			if (auto *w = node->window)
				set_hidden(w, !visible || w != tab.active);
		}
		set_rect(tab.active, zoom ? desk : rect, false);
		return;
	}

	for (auto *node : tree) {
		auto area = node->rect;
		if (auto *w = node->window) {
			set_hidden(w, !visible || (zoom && w != tab.active));
			if (zoom && w == tab.active)
				continue;
			if (framed) {
				area.cols -= 2;
				area.rows -= 2;
			}
			set_rect(w, area, framed);
		} else {
			auto *a = node->first, *b = node->second;
			a->rect = b->rect = area;
			unsigned extent = (node->below ? area.rows : area.cols) - gap;
			uint64_t first = node->split_extent == 0 ? extent / 2 :
			    (uint64_t)extent * node->split_first / node->split_extent;
			if (node->below) {
				a->rect.rows = std::clamp(first, a->min_rows, extent - b->min_rows);
				b->rect.rows = extent - a->rect.rows;
				b->rect.y += a->rect.rows + gap;
			} else {
				a->rect.cols = std::clamp(first, a->min_cols, extent - b->min_cols);
				b->rect.cols = extent - a->rect.cols;
				b->rect.x += a->rect.cols + gap;
			}
			if ((gap || framed) && visible && !zoom)
				s->dividers->push_back(node);
		}
	}
	if (zoom)
		set_rect(tab.active, desk, false);
}

void
dv_layout_reflow(dv_session *s)
{
	if (s->dividers != nullptr)
		s->dividers->clear();
	if (s->tabs != nullptr)
		for (auto &[index, tab] : *s->tabs)
			reflow_tab(s, tab);
	if (s->drag == DV_DRAG_DIVIDER &&
	    std::find(s->dividers->begin(), s->dividers->end(), s->drag_divider) ==
	    s->dividers->end())
		dv_layout_cancel_drag(s);
	s->dirty = 1;
}

bool
dv_layout_cancel_drag(dv_session *s)
{
	if (s->drag != DV_DRAG_PANE && s->drag != DV_DRAG_DIVIDER)
		return false;
	s->drag = 0;
	s->drag_peer = nullptr;
	s->drag_divider = nullptr;
	s->dirty = 1;
	return true;
}

static dv_tab *
add_tab(dv_session *s, dv_pane *root, dv_window *active)
{
	if (s->tabs == nullptr) {
		s->tabs = new std::map<unsigned, dv_tab>;
		s->dividers = new std::vector<dv_pane *>;
	}
	unsigned index = 0;
	for (const auto &[key, tab] : *s->tabs) {
		if (key != index)
			break;
		if (index == UINT_MAX)
			dv_fatal("window index space exhausted");
		++index;
	}
	return &s->tabs->try_emplace(index, dv_tab{index, root, active, {}, true, false}).first->second;
}

void
dv_layout_add(dv_window *w)
{
	w->pane = new dv_pane{};
	w->pane->window = w;
	w->tab = add_tab(w->session, w->pane, w);
	remember_float(w);
}

void
dv_layout_mode(dv_session *s, bool tmux)
{
	if (s->tmux == tmux)
		return;
	if (s->tabs != nullptr) {
		for (auto &[index, tab] : *s->tabs) {
			if (tmux && tab.root->window != nullptr)
				remember_float(tab.active);
			if (!tmux && &tab == (s->desktop.focused ? s->desktop.focused->tab : nullptr))
				tab.hidden = false;
			else if (!tmux)
				tab.active->zoomed = 0;
		}
	}
	s->tmux = tmux;
	s->input_mode = DV_IN_NORMAL;
	dv_layout_cancel_drag(s);
	s->drag = 0;
	s->sel_active = 0;
	if (s->desktop.focused == nullptr && s->tabs != nullptr && !s->tabs->empty())
		dv_window_focus(s->tabs->begin()->second.active);
	if (!tmux && s->tabs != nullptr)
		for (auto &[index, tab] : *s->tabs)
			if (tab.root->window != nullptr)
				restore_float(tab.active);
	dv_layout_reflow(s);
}

void
dv_layout_focus(dv_window *w)
{
	auto *s = w->session;
	auto *tab = w->tab;
	auto *prev = s->desktop.focused;
	if (tab == nullptr)
		return;
	if (prev != nullptr && prev->tab != tab)
		s->previous_tab = prev->tab;
	if (tab->active != w && tab->active->zoomed)
		tab->active->zoomed = 0;
	tab->active = w;
	if (!s->tmux && dv_layout_managed(w))
		tab->hidden = false;
	if (!s->tmux && !dv_layout_managed(w))
		return;
	s->desktop.focused = w;
	dv_layout_reflow(s);
}

void
dv_layout_zoom(dv_window *w, bool zoom)
{
	if (!dv_layout_managed(w)) {
		if (zoom)
			dv_desktop_apply_zoom(w);
		else
			dv_desktop_apply_unzoom(w);
		dv_window_set_pty_size(w);
		return;
	}
	w->zoomed = zoom;
	dv_layout_reflow(w->session);
}

void
dv_layout_show(dv_window *w, bool show)
{
	if (w->session->tmux)
		return;
	w->hidden = !show;
	if (dv_layout_managed(w)) {
		w->tab->hidden = !show;
		dv_layout_reflow(w->session);
	}
}

void
dv_layout_place(dv_window *w, dv_geom rect)
{
	auto *s = w->session;
	if (s->tmux)
		return;
	dv_clamp_geom(s->desktop.cols, s->desktop.rows, 0, &rect);
	if (dv_layout_managed(w)) {
		w->tab->floating = rect;
		dv_layout_reflow(s);
	} else {
		bool chrome = w->framed && dv_frame_fits(s->desktop.cols, s->desktop.rows);
		rect.cols = chrome && rect.cols > 2 ? rect.cols - 2 : chrome ? 1 : rect.cols;
		rect.rows = chrome && rect.rows > 2 ? rect.rows - 2 : chrome ? 1 : rect.rows;
		dv_clamp_geom(s->desktop.cols, s->desktop.rows, w->framed, &rect);
		set_rect(w, rect, w->framed);
	}
}

static dv_window *
first_window(dv_pane *node)
{
	while (node->window == nullptr)
		node = node->first;
	return node->window;
}

static void
replace(dv_tab *tab, dv_pane *old, dv_pane *node)
{
	auto *parent = old->parent;
	if (parent == nullptr)
		tab->root = node;
	else if (parent->first == old)
		parent->first = node;
	else
		parent->second = node;
	node->parent = parent;
}

dv_window *
dv_layout_remove(dv_window *w)
{
	auto *tab = w->tab;
	if (tab == nullptr)
		return nullptr;
	auto *s = w->session;
	auto *node = w->pane;
	auto *parent = node->parent;
	dv_window *next = nullptr;
	if (s->drag == DV_DRAG_DIVIDER || (s->drag == DV_DRAG_PANE && s->drag_win == w->id))
		dv_layout_cancel_drag(s);

	if (parent == nullptr) {
		auto it = s->tabs->find(tab->index);
		if (s->previous_tab == tab)
			s->previous_tab = nullptr;
		auto after = s->tabs->erase(it);
		if (s->tmux && !s->tabs->empty()) {
			if (s->previous_tab != nullptr)
				next = s->previous_tab->active;
			else
				next = (after == s->tabs->end() ? std::prev(after) : after)->second.active;
		}
	} else {
		auto *sibling = node == parent->first ? parent->second : parent->first;
		replace(tab, parent, sibling);
		delete parent;
		if (tab->active == w)
			tab->active = first_window(sibling);
		next = tab->active;
		if (!s->destroying && !s->tmux && tab->root->window != nullptr)
			restore_float(next);
	}
	node->parent = nullptr;
	w->tab = nullptr;
	return next;
}

bool
dv_layout_split_rect(dv_window *w, bool below, dv_geom *first, dv_geom *second)
{
	auto *s = w->session;
	dv_geom rect = w->geom;
	if (!s->tmux) {
		bool framed = dv_frame_fits(s->desktop.cols, s->desktop.rows);
		if (w->zoomed && framed) {
			rect.cols -= 2;
			rect.rows -= 2;
		} else if (framed && !dv_window_framed(w)) {
			if (rect.cols < 3 || rect.rows < 3)
				return false;
			rect.cols -= 2;
			rect.rows -= 2;
		}
		return dv_split_geom(&rect, framed, below, first, second);
	}
	rect = w->pane->rect;
	if ((below ? rect.rows : rect.cols) < 3)
		return false;
	if (below)
		--rect.rows;
	else
		--rect.cols;
	if (!dv_split_geom(&rect, false, below, first, second))
		return false;
	if (below)
		++second->y;
	else
		++second->x;
	return true;
}

static void
insert_tree(dv_window *target, dv_pane *source, bool below, bool before = false)
{
	auto *s = target->session;
	auto *tab = target->tab;
	if (tab->root == target->pane && !s->tmux) {
		remember_float(target);
		if (target->zoomed)
			tab->floating = workspace(s);
	}
	auto *branch = new dv_pane{};
	auto *split = target->pane;
	branch->below = below;
	branch->first = before ? source : split;
	branch->second = before ? split : source;
	replace(tab, split, branch);
	branch->first->parent = branch->second->parent = branch;
	target->zoomed = 0;
	if (tab->active->zoomed)
		tab->active->zoomed = 0;
	for (auto *node : nodes(source))
		if (auto *w = node->window) {
			w->tab = tab;
			w->zoomed = 0;
		}
}

void
dv_layout_insert(dv_window *target, dv_window *source, bool below)
{
	insert_tree(target, source->pane, below);
}

bool
dv_layout_break(dv_window *w, const dv_geom *placement)
{
	if (w->tab == nullptr || w->tab->root == w->pane)
		return false;
	auto *s = w->session;
	dv_geom rect = w->pane->rect;
	if (placement != nullptr)
		rect = *placement;
	else if (rect.cols == 0 || rect.rows == 0) {
		rect = w->geom;
		rect.cols = dv_frame_cols(&rect, dv_window_framed(w));
		rect.rows = dv_frame_rows(&rect, dv_window_framed(w));
	}
	dv_layout_remove(w);
	w->zoomed = 0;
	w->hidden = 0;
	w->framed = 1;
	w->tab = add_tab(s, w->pane, w);
	if (s->tmux) {
		rect.cols = dv_frame_cols(&rect, true);
		rect.rows = dv_frame_rows(&rect, true);
		w->tab->floating = rect;
	} else
		dv_layout_place(w, rect);
	dv_window_focus(w);
	if (!s->tmux)
		dv_layout_reflow(s);
	return true;
}

bool
dv_layout_move_pane(dv_window *source, dv_window *target, bool below, bool before)
{
	if (source == target || source->session != target->session)
		return false;
	auto *s = source->session;
	auto *parent = source->pane->parent;
	dv_geom room = target->tab->root == target->pane ?
	    dv_layout_frame(target) : target->pane->rect;
	if (parent != nullptr &&
	    (parent->first == target->pane || parent->second == target->pane))
		room = parent->rect;	// Removing the source frees this entire split.
	unsigned extent = below ? room.rows : room.cols;
	// Two content cells, plus a tmux divider or both desktop frames.
	unsigned minimum = s->tmux ? 3 : dv_window_framed(target) ? 6 : 2;
	if (extent < minimum || (below ? room.cols : room.rows) == 0)
		return false;
	auto *from = source->tab;
	bool remember = s->desktop.focused == source && from != target->tab &&
	    parent != nullptr;
	dv_layout_remove(source);
	if (remember)
		s->previous_tab = from;
	insert_tree(target, source->pane, below, before);
	dv_window_focus(source);
	return true;
}

bool
dv_layout_join(dv_window *source, dv_window *target, bool below)
{
	if (source == nullptr || target == nullptr || source->session->tmux ||
	    source->session != target->session || source->tab == nullptr ||
	    source->tab == target->tab)
		return false;
	dv_geom first, second;
	if (target->zoomed || !dv_layout_split_rect(target, below, &first, &second))
		return false;
	auto *s = source->session;
	auto *from = source->tab;
	auto *root = from->root;
	// The joined subtree shares the second rectangle, including its frame.
	bool framed = dv_frame_fits(s->desktop.cols, s->desktop.rows);
	second.cols = dv_frame_cols(&second, framed);
	second.rows = dv_frame_rows(&second, framed);
	if (!measure(nodes(root), second, 1, 0))
		return false;
	if (s->previous_tab == from)
		s->previous_tab = nullptr;
	s->tabs->erase(from->index);
	insert_tree(target, root, below);
	dv_window_focus(source);
	return true;
}

dv_window *
dv_layout_neighbor(dv_window *w, int dx, int dy)
{
	auto rect = w->pane->rect;
	auto *best = w, *wrap = w;
	int64_t nearest = INT64_MAX, offset = INT64_MAX;
	int64_t farthest = 0, wrap_offset = INT64_MAX;
	for (auto *node : nodes(w->tab->root)) {
		auto *it = node->window;
		auto r = node->rect;
		if (it == nullptr || it == w || r.cols == 0 || r.rows == 0)
			continue;
		int64_t distance = dx > 0 ? (int64_t)r.x - rect.x :
		    dx < 0 ? (int64_t)rect.x - r.x :
		    dy > 0 ? (int64_t)r.y - rect.y : (int64_t)rect.y - r.y;
		int64_t a = dx ? r.y : r.x, b = dx ? rect.y : rect.x;
		int64_t end_a = a + (dx ? r.rows : r.cols);
		int64_t end_b = b + (dx ? rect.rows : rect.cols);
		int64_t cross = std::max(a, b) - std::min(end_a, end_b);
		if (cross >= 0)
			continue;
		if (distance > 0 && (distance < nearest ||
		    (distance == nearest && cross < offset))) {
			nearest = distance;
			offset = cross;
			best = it;
		}
		if (distance < 0 && (distance < farthest ||
		    (distance == farthest && cross < wrap_offset))) {
			farthest = distance;
			wrap_offset = cross;
			wrap = it;
		}
	}
	return best != w ? best : wrap;
}

dv_window *
dv_layout_next_pane(dv_window *w)
{
	for (auto *node = w->pane; node->parent != nullptr; node = node->parent)
		if (node->parent->first == node)
			return first_window(node->parent->second);
	return first_window(w->tab->root);
}

void
dv_layout_resize_pane(dv_window *w, int dx, int dy)
{
	dv_pane *border = nullptr;
	int step = dx != 0 ? dx : dy;
	for (auto *node = w->pane; node->parent != nullptr; node = node->parent) {
		auto *parent = node->parent;
		if (parent->below != (dy != 0))
			continue;
		if (border == nullptr)
			border = parent;
		if ((node == parent->first) == (step > 0)) {
			border = parent;
			break;
		}
	}
	if (border == nullptr || w->pane->rect.cols == 0)
		return;
	dv_layout_resize_divider(w->session, border, step);
}

int64_t
dv_layout_divider_edge(const dv_pane *branch)
{
	const auto &first = branch->first->rect;
	return branch->below ? (int64_t)first.y + first.rows : (int64_t)first.x + first.cols;
}

dv_pane *
dv_layout_divider_at(dv_session *s, dv_window *hit, int x, int y)
{
	if (s->dividers == nullptr || (!s->tmux && hit == nullptr))
		return nullptr;
	for (auto it = s->dividers->rbegin(); it != s->dividers->rend(); ++it) {
		auto *branch = *it;
		auto rect = branch->rect;
		int64_t edge = dv_layout_divider_edge(branch);
		int along = branch->below ? y : x;
		int cross = branch->below ? x : y;
		int start = branch->below ? rect.x : rect.y;
		unsigned span = branch->below ? rect.cols : rect.rows;
		if (cross < start || (int64_t)cross >= (int64_t)start + span ||
		    (along != edge && (s->tmux || along != edge - 1)))
			continue;
		if (s->tmux || (cross > start && (int64_t)cross < (int64_t)start + span - 1 &&
		    first_window(branch->first)->tab == hit->tab))
			return branch;
	}
	return nullptr;
}

void
dv_layout_resize_divider(dv_session *s, dv_pane *border, int64_t delta)
{
	auto *a = border->first, *b = border->second;
	unsigned first = border->below ? a->rect.rows : a->rect.cols;
	unsigned second = border->below ? b->rect.rows : b->rect.cols;
	int64_t min_first = border->below ? a->min_rows : a->min_cols;
	int64_t min_second = border->below ? b->min_rows : b->min_cols;
	unsigned resized = std::clamp((int64_t)first + delta, min_first,
	    (int64_t)first + second - min_second);
	if (resized != first) {
		border->split_extent = first + second;
		border->split_first = resized;
		dv_layout_reflow(s);
	}
}

void
dv_layout_write(dv_session *s, dv_buf *buf)
{
	const std::string mode = s->tmux ? "layout-mode 1\n" : "layout-mode 0\n";
	dv_buf_append(buf, mode.data(), mode.size());
	if (s->tabs == nullptr)
		return;
	for (auto &[index, tab] : *s->tabs) {
		if (!s->tmux && tab.root->window != nullptr)
			remember_float(tab.active);
		const auto &r = tab.floating;
		std::string line = "layout-tab " + std::to_string(index) + " " +
		    std::to_string(tab.active->id) + " " + std::to_string(r.x) + " " +
		    std::to_string(r.y) + " " + std::to_string(r.cols) + " " +
		    std::to_string(r.rows) + " " + std::to_string(tab.framed) + " " +
		    std::to_string(tab.hidden);
		// Write a postfix expression without recursively walking the tree.
		std::vector<dv_pane *> pending{tab.root};
		std::vector<dv_pane *> reversed;
		while (!pending.empty()) {
			auto *node = pending.back();
			pending.pop_back();
			reversed.push_back(node);
			if (node->window == nullptr) {
				pending.push_back(node->first);
				pending.push_back(node->second);
			}
		}
		for (auto it = reversed.rbegin(); it != reversed.rend(); ++it) {
			auto *node = *it;
			line += ' ';
			line += node->window ? std::to_string(node->window->id) :
			    node->below ? "v" : "h";
			if (node->split_extent != 0)
				line += std::to_string(node->split_first) + "/" +
				    std::to_string(node->split_extent);
		}
		line += '\n';
		dv_buf_append(buf, line.data(), line.size());
	}
	if (s->previous_tab != nullptr) {
		std::string line = "layout-last " + std::to_string(s->previous_tab->index) + '\n';
		dv_buf_append(buf, line.data(), line.size());
	}
}

void
dv_layout_read_last(dv_session *s, const char *value)
{
	unsigned index;
	const auto *end = value + std::char_traits<char>::length(value);
	auto parsed = std::from_chars(value, end, index);
	if (parsed.ec == std::errc{} && parsed.ptr == end && s->tabs != nullptr) {
		auto it = s->tabs->find(index);
		if (it != s->tabs->end())
			s->previous_tab = &it->second;
	}
}

bool
dv_layout_read_tab(dv_session *s, const char *line)
{
	unsigned index, active;
	dv_geom rect;
	bool framed, hidden;
	std::istringstream in(line);
	std::string token;
	if (!(in >> index >> active >> rect.x >> rect.y >> rect.cols >> rect.rows >>
	    framed >> hidden) || rect.cols == 0 || rect.rows == 0 ||
	    (s->tabs != nullptr && s->tabs->contains(index)))
		return false;

	std::vector<dv_pane *> stack, allocated;
	std::unordered_set<dv_window *> leaves;
	bool valid = true;
	while (in >> token) {
		if (token[0] == 'h' || token[0] == 'v') {
			if (stack.size() < 2) {
				valid = false;
				break;
			}
			auto *b = stack.back();
			stack.pop_back();
			auto *a = stack.back();
			unsigned first = 0, extent = 0;
			if (token.size() > 1) {
				auto start = token.data() + 1;
				auto end = token.data() + token.size();
				auto ratio = std::from_chars(start, end, first);
				if (ratio.ec != std::errc{} || ratio.ptr == end ||
				    *ratio.ptr != '/') {
					valid = false;
					break;
				}
				ratio = std::from_chars(ratio.ptr + 1, end, extent);
				if (ratio.ec != std::errc{} || ratio.ptr != end ||
				    first == 0 || first >= extent) {
					valid = false;
					break;
				}
			}
			if (a != nullptr && b != nullptr) {
				auto *node = new dv_pane{};
				allocated.push_back(node);
				node->below = token[0] == 'v';
				node->split_first = first;
				node->split_extent = extent;
				node->first = a;
				node->second = b;
				a->parent = b->parent = node;
				stack.back() = node;
			} else
				stack.back() = a != nullptr ? a : b;
			continue;
		}
		unsigned id;
		auto end = token.data() + token.size();
		auto result = std::from_chars(token.data(), end, id);
		if (result.ec != std::errc{} || result.ptr != end || id == 0) {
			valid = false;
			break;
		}
		auto *w = dv_window_find(s, id);
		if (w == nullptr) {
			stack.push_back(nullptr);
			continue;
		}
		if (w->tab != nullptr || !leaves.insert(w).second) {
			valid = false;
			break;
		}
		auto *node = new dv_pane{};
		allocated.push_back(node);
		node->window = w;
		stack.push_back(node);
	}
	if (!valid || stack.size() != 1 || stack.back() == nullptr) {
		for (auto *node : allocated)
			delete node;
		return false;
	}
	if (s->tabs == nullptr) {
		s->tabs = new std::map<unsigned, dv_tab>;
		s->dividers = new std::vector<dv_pane *>;
	}
	auto *root = stack.back();
	auto *focus = dv_window_find(s, active);
	if (!leaves.contains(focus))
		focus = first_window(root);
	auto *tab = &s->tabs->try_emplace(index, dv_tab{index, root, focus, rect,
	    framed, hidden}).first->second;
	for (auto *node : allocated)
		if (auto *w = node->window) {
			w->pane = node;
			w->tab = tab;
		}
	return true;
}

void
dv_layout_restore(dv_session *s, bool tmux)
{
	s->tmux = tmux;
	dv_window *w;
	TAILQ_FOREACH(w, &s->desktop.windows, entry)
		if (w->tab == nullptr)
			dv_layout_add(w);
	if (s->tabs != nullptr && !s->tabs->empty()) {
		if (tmux && s->desktop.focused == nullptr)
			s->desktop.focused = s->tabs->begin()->second.active;
	}
	dv_layout_reflow(s);
}
