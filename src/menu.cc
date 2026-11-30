/*
 * Copyright (c) 2026 Adam DePrince <adam.deprince@gmail.com>
 *
 * The menu. It is painted by the compositor as one more layer on
 * the desktop, so it sits on top of the windows
 * and nothing underneath has to be repainted when it closes. The
 * server owns the open/closed state (struct dv_session.menu_open); the
 * client only reports the menu tap.
 */

#include "dv.hpp"
#include "pstatus.hpp"

#include <algorithm>
#include <string.h>
#include <string_view>
#include <strings.h>

/*
 * key == NULL is a blank separator row; key == "" is a full-width note
 * line (no highlighted key); otherwise key is highlighted before label.
 */
static const struct dv_menu_item menu_items[] = {
	{ "O",   "Open Window" },
	{ "C",   "Close active pane" },
	{ "% \"", "Split pane (right / below). E: choose" },
	{ "K",   "Force-kill pane (asks first)" },
	{ "Z",   "Zoom (toggle full screen)" },
	{ "R",   "Rearrange (move / resize / halves)" },
	{ "X A", "Select this window / all or none" },
	{ "L",   "Layout: tile the selected windows" },
	{ "B",   "Broadcast typing (selected, or all)" },
	{ "F",   "Screen redraw" },
	{ "1-9", "Select window  (mouse: any)" },
	{ "U I", "Unicode keyboard / Input method" },
	{ "D",   "Detach (leave it all running)" },
	{ "M T", "Mark (copy mode) / Transfer the mark" },
	{ "H S", "Hide window / Switch window (a list)" },
	{ "Q",   "Quit odin-seat (close everything)" },
	{ "G",   "Switch to tmux mode" },
	{ "P J", "Promote pane / Join window to a pane" },
	{ "",    "Mouse: drag frame=move, corner=resize" },
	{ "?",   "Help: keys, mouse  (Esc cancels)" },
};

#define MENU_NITEMS	((unsigned)(sizeof menu_items / sizeof menu_items[0]))
#define MENU_H		(MENU_NITEMS + 3)	/* top, blank, items, bottom */

#define MENU_FG		7u
#define MENU_BG		4u
#define MENU_BORDER	15u
#define MENU_KEY	11u

const struct dv_menu_item *
dv_menu_items(unsigned *n)
{
	*n = MENU_NITEMS;
	return (menu_items);
}

unsigned
dv_menu_height(void)
{
	return (MENU_H);
}

int
dv_menu_box_fits(unsigned cols, unsigned rows)
{
	return (cols >= DV_MENU_W + 2 && rows >= MENU_H + 1);
}

static void
put(struct dv_cell *desk, unsigned W, unsigned H, unsigned x, unsigned y,
    uint32_t ch, uint32_t fg, uint32_t bg, uint8_t attr)
{
	struct dv_cell	*c;

	if (x >= W || y >= H)
		return;
	c = &desk[y * W + x];
	c->ch = ch;
	c->fg = fg;
	c->bg = bg;
	c->attr = attr;
	c->ustyle = 0;
	c->ucolor = DV_COLOR_DEFAULT;
	c->font = 0;			/* not the program's, whatever it covers */
	c->depth = 0;
}

static uint32_t
utf8_next(const char **sp)
{
	const unsigned char	*s = (const unsigned char *)*sp;
	uint32_t		 cp;
	int			 need;

	if (s[0] < 0x80) {
		cp = s[0];
		need = 0;
	} else if ((s[0] & 0xe0) == 0xc0) {
		cp = s[0] & 0x1f;
		need = 1;
	} else if ((s[0] & 0xf0) == 0xe0) {
		cp = s[0] & 0x0f;
		need = 2;
	} else {
		cp = s[0] & 0x07;
		need = 3;
	}
	s++;
	while (need-- > 0 && (*s & 0xc0) == 0x80)
		cp = (cp << 6) | (*s++ & 0x3f);
	*sp = (const char *)s;
	return (cp);
}

/*
 * Paint a string. A byte 0x01 switches to the key colour and 0x02 back,
 * so "\001O\002 Open Window" highlights the O.
 */
static unsigned
text(struct dv_cell *desk, unsigned W, unsigned H, unsigned x, unsigned y,
    const char *s, uint32_t fg, uint32_t bg, uint8_t attr, unsigned max)
{
	unsigned	 n = 0;
	uint32_t	 cur = fg;
	uint8_t		 a = attr;

	while (*s != '\0' && n < max) {
		uint32_t	cp;

		if (*s == '\001') {
			cur = MENU_KEY;
			a = (uint8_t)(attr | DV_ATTR_BOLD);
			s++;
			continue;
		}
		if (*s == '\002') {
			cur = fg;
			a = attr;
			s++;
			continue;
		}
		cp = utf8_next(&s);
		put(desk, W, H, x + n, y, cp, cur, bg, a);
		n++;
	}
	return (n);
}

static void
paint_box(struct dv_cell *desk, unsigned W, unsigned H, bool tmux)
{
	unsigned	x0 = (W - DV_MENU_W) / 2;
	unsigned	y0 = (H - MENU_H) / 2;
	unsigned	x, y, i;
	char		line[96];

	for (y = 0; y < MENU_H; y++)
		for (x = 0; x < DV_MENU_W; x++)
			put(desk, W, H, x0 + x, y0 + y, U' ', MENU_FG, MENU_BG, 0);

	for (x = 1; x + 1 < DV_MENU_W; x++) {
		put(desk, W, H, x0 + x, y0, 0x2550, MENU_BORDER, MENU_BG, 0);
		put(desk, W, H, x0 + x, y0 + MENU_H - 1, 0x2550, MENU_BORDER,
		    MENU_BG, 0);
	}
	for (y = 1; y + 1 < MENU_H; y++) {
		put(desk, W, H, x0, y0 + y, 0x2551, MENU_BORDER, MENU_BG, 0);
		put(desk, W, H, x0 + DV_MENU_W - 1, y0 + y, 0x2551, MENU_BORDER,
		    MENU_BG, 0);
	}
	put(desk, W, H, x0, y0, 0x2554, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + DV_MENU_W - 1, y0, 0x2557, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0, y0 + MENU_H - 1, 0x255A, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + DV_MENU_W - 1, y0 + MENU_H - 1, 0x255D,
	    MENU_BORDER, MENU_BG, 0);
	text(desk, W, H, x0 + 2, y0, " Odin Seat ", MENU_BORDER, MENU_BG,
	    DV_ATTR_BOLD, DV_MENU_W - 4);

	for (i = 0; i < MENU_NITEMS; i++) {
		const struct dv_menu_item	*it = &menu_items[i];
		const char *key = it->key;
		const char *label = it->label;

		if (key == nullptr)
			continue;
		if (tmux) {
			if (strcmp(key, "G") == 0)
				label = "Switch to overlapping desktop";
			else if (strcmp(key, "1-9") == 0) {
				key = "0-9";
				label = "Select tmux window";
			} else if (strcmp(key, "H S") == 0) {
				key = "S";
				label = "Switch pane (a list)";
			} else if (strcmp(key, "R") == 0 || strcmp(key, "L") == 0 ||
			    strcmp(key, "P J") == 0 || key[0] == '\0')
				continue;
		}
		if (key[0] == '\0')		/* a note line, dimmed */
			text(desk, W, H, x0 + 3, y0 + 2 + i, label, MENU_FG,
			    MENU_BG, DV_ATTR_DIM, DV_MENU_W - 4);
		else {
			snprintf(line, sizeof line, "\001%-3s\002  %s", key,
			    label);
			text(desk, W, H, x0 + 2, y0 + 2 + i, line, MENU_FG,
			    MENU_BG, 0, DV_MENU_W - 3);
		}
	}
}

static void
paint_bar(struct dv_cell *desk, unsigned W, unsigned H, bool tmux)
{
	unsigned	x, n;

	for (x = 0; x < W; x++)
		put(desk, W, H, x, H - 1, U' ', MENU_FG, MENU_BG, 0);
	n = text(desk, W, H, 0, H - 1, " Menu ", MENU_BG, MENU_BORDER,
	    DV_ATTR_BOLD, W);
	text(desk, W, H, n, H - 1, tmux ?
	    " \001G\002 desktop \001E\002 split \001O\002pen \001C\002lose \001Z\002oom \001S\002witch \001?\002 help" :
	    " \001G\002 tmux \001E\002 split \001P\002 promote \001J\002 join \001O\002pen \001C\002lose"
	    " \001Z\002oom \001R\002earrange \001?\002 help", MENU_FG, MENU_BG, 0, W > n ? W - n : 0);
}

/* A small centred confirm box: a prompt the compositor draws on top. */
/* A centred box of one or more lines, for a question or a notice. */
void
dv_prompt_paint(struct dv_cell *desk, unsigned W, unsigned H,
    const char *const *lines, unsigned n)
{
	unsigned	len = 0, bw, bh, x0, y0, x, y, i;

	if (W == 0 || H == 0 || n == 0)
		return;
	for (i = 0; i < n; i++) {
		unsigned	l = (unsigned)strlen(lines[i]);

		if (l > len)
			len = l;
	}
	bw = len + 4;
	bh = n + 2;
	if (bw > W)
		bw = W;
	if (bh > H)
		bh = H;
	x0 = (W - bw) / 2;
	y0 = H > bh ? (H - bh) / 2 : 0;
	for (y = 0; y < bh; y++)
		for (x = 0; x < bw; x++) {
			uint32_t	ch = U' ';

			if (y == 0 || y == bh - 1)
				ch = 0x2550;
			if (x == 0 || x == bw - 1)
				ch = (y == 0 || y == bh - 1) ? 0x256C : 0x2551;
			put(desk, W, H, x0 + x, y0 + y, ch,
			    ch == U' ' ? MENU_FG : MENU_BORDER, MENU_BG, 0);
		}
	put(desk, W, H, x0, y0, 0x2554, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + bw - 1, y0, 0x2557, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0, y0 + bh - 1, 0x255A, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + bw - 1, y0 + bh - 1, 0x255D, MENU_BORDER, MENU_BG, 0);
	for (i = 0; i < n && i + 1 < bh - 1 + 1; i++)
		text(desk, W, H, x0 + 2, y0 + 1 + i, lines[i], MENU_FG, MENU_BG,
		    i == 0 || i == n - 1 ? DV_ATTR_BOLD : 0, bw - 3);
}

void
dv_confirm_paint(struct dv_cell *desk, unsigned W, unsigned H, const char *msg)
{
	const char *const	lines[1] = { msg };

	dv_prompt_paint(desk, W, H, lines, 1);
}

/* Does the filter match this window: its number, title or command? */
static int
switch_match(const struct dv_window *w, const char *filter)
{
	char	num[16];
	size_t	i, n = strlen(filter);

	if (n == 0)
		return (1);
	snprintf(num, sizeof num, "%u", w->id);
	if (strncmp(num, filter, n) == 0)
		return (1);
	for (i = 0; i < 2; i++) {
		const char	*hay = i == 0 ? w->title : w->cmd, *h;

		for (h = hay; *h != '\0'; h++)
			if (strncasecmp(h, filter, n) == 0)
				return (1);
	}
	return (0);
}

static const struct dv_window *
switch_find(const struct dv_session *s, unsigned id)
{
	const struct dv_window	*w;

	TAILQ_FOREACH(w, &s->desktop.windows, entry)
		if (w->id == id)
			return (w);
	return (nullptr);
}

std::vector<unsigned>
dv_switch_list(const struct dv_session *s)
{
	const struct dv_window	*w;
	std::vector<unsigned>	 ids;
	const auto *source = s->join_source ? switch_find(s, s->join_source) : nullptr;

	TAILQ_FOREACH(w, &s->desktop.windows, entry) {
		if ((source == nullptr || w->tab != source->tab) &&
		    switch_match(w, s->switch_filter))
			ids.push_back(w->id);
	}
	return (ids);
}

/*
 * The switch-window list: every window of the session, one per row --
 * number, title, command, size, hidden -- with the selected row in
 * reverse video and the filter being typed on the last line.
 */
void
dv_switch_paint(struct dv_cell *desk, unsigned W, unsigned H,
    const struct dv_session *s)
{
	auto		 ids = dv_switch_list(s);
	size_t		 n = ids.size(), first = 0;
	size_t		 selected = n == 0 ? 0 : std::min(s->switch_sel, n - 1);
	unsigned	 bw = W < 64 ? W : 64, bh, x0, y0, x, y, i;
	unsigned	 rows_avail = H > 6 ? H - 6 : 1, shown;

	if (W < 20 || H < 6)
		return;
	shown = n < rows_avail ? (unsigned)n : rows_avail;
	if (selected >= shown && shown > 0)
		first = selected - shown + 1;
	bh = shown + 4;
	x0 = (W - bw) / 2;
	y0 = (H - bh) / 2;
	for (y = 0; y < bh; y++)
		for (x = 0; x < bw; x++) {
			uint32_t	ch = U' ';

			if (y == 0 || y == bh - 1)
				ch = 0x2550;
			if (x == 0 || x == bw - 1)
				ch = (y == 0 || y == bh - 1) ? 0x256C : 0x2551;
			put(desk, W, H, x0 + x, y0 + y, ch,
			    ch == U' ' ? MENU_FG : MENU_BORDER, MENU_BG, 0);
		}
	put(desk, W, H, x0, y0, 0x2554, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + bw - 1, y0, 0x2557, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0, y0 + bh - 1, 0x255A, MENU_BORDER, MENU_BG, 0);
	put(desk, W, H, x0 + bw - 1, y0 + bh - 1, 0x255D, MENU_BORDER, MENU_BG, 0);
	text(desk, W, H, x0 + 2, y0, s->join_source ?
	    " Join to pane: type to filter, arrows, Enter, Esc " :
	    s->tmux ? " Switch pane: type to filter, arrows, Enter, Esc " :
	    " Switch window: type to filter, arrows, Enter, Esc ",
	    MENU_BORDER, MENU_BG, DV_ATTR_BOLD, bw - 4);
	for (i = 0; i < shown; i++) {
		const struct dv_window	*w = switch_find(s, ids[first + i]);
		char			 line[160];
		uint8_t			 attr = (first + i == selected) ?
					    DV_ATTR_REV : 0;

		if (w == nullptr)
			continue;
		{
			/* What its program says it is doing (OSC 7501). */
			struct dv_pstatus_view	 v;
			char			 st[32] = "";

			if (dv_pstatus_view_of(w, &v)) {
				const char	*word = v.state == DV_PS_WORKING ? "working" :
				    v.state == DV_PS_DONE ? "done" :
				    v.state == DV_PS_ERROR ? "failed" : "needs you";

				if (v.state == DV_PS_WORKING && v.progress >= 0)
					snprintf(st, sizeof st, "  %d%%", v.progress);
				else
					snprintf(st, sizeof st, "  %s", word);
			}
			snprintf(line, sizeof line, " %2u  %-24.24s %-14.14s %ux%u%s%s%s",
			    w->id, w->title[0] ? w->title : w->cmd, w->cmd,
			    w->geom.cols, w->geom.rows, w->hidden ? "  hidden" : "",
			    s->desktop.focused == w ? "  *" : "", st);
		}
		for (x = 1; x + 1 < bw; x++)
			put(desk, W, H, x0 + x, y0 + 1 + i, U' ', MENU_FG, MENU_BG, attr);
		text(desk, W, H, x0 + 1, y0 + 1 + i, line, MENU_FG, MENU_BG, attr, bw - 2);
	}
	if (n == 0)
		text(desk, W, H, x0 + 2, y0 + 1, "(no window matches)", MENU_FG, MENU_BG,
		    0, bw - 4);
	{
		char	fl[64];

		snprintf(fl, sizeof fl, " Filter: %s_", s->switch_filter);
		text(desk, W, H, x0 + 1, y0 + bh - 2, fl, MENU_KEY, MENU_BG, DV_ATTR_BOLD,
		    bw - 2);
	}
}

void
dv_menu_paint(struct dv_cell *desk, unsigned W, unsigned H, bool tmux)
{
	if (W == 0 || H == 0)
		return;
	if (dv_menu_box_fits(W, H))
		paint_box(desk, W, H, tmux);
	else
		paint_bar(desk, W, H, tmux);
}

static bool
help_framed(unsigned W, unsigned H)
{
	return W >= 11 && H >= 5;
}

static size_t
help_body_height(unsigned W, unsigned H)
{
	return H - (help_framed(W, H) ? 4 : 0);
}

static std::vector<std::string>
help_lines(unsigned W, unsigned H)
{
	static constexpr std::string_view lines[] = {
	    "Tap Alt (Option), or press Ctrl-\\, to open the Odin menu.",
	    "",
	    "Panes in either mode",
	    "% split right   \" split below   E then R/B choose the split",
	    "C close pane   K force-kill (confirm)   Z zoom   S choose a pane",
	    "Hold Alt and left-drag a pane to an edge of another pane.",
	    "Drop on the backdrop or tmux status bar for a separate window.",
	    "Esc cancels the drag. Drag a shared border to resize panes.",
	    "",
	    "Desktop pane keys",
	    "P promote a pane to a floating window",
	    "J then R/B join the window to the right of/below a target pane",
	    "Choose a join target with arrows and Enter. Esc cancels.",
	    "",
	    "tmux pane keys after Ctrl-b",
	    "% split right   \" split below   z zoom the active pane",
	    "Arrows focus a pane   o cycle panes   w choose a pane",
	    "Ctrl-arrow resize 1 cell   Alt-arrow resize 5 cells",
	    "x close the active pane   & close its window (both confirm)",
	    "[ copy mode   ] paste the mark   Ctrl-b send Ctrl-b to the pane",
	    "c open window   n/p/l next/previous/last window   0-9 select",
	    "d detach   ? help",
	    "",
	    "Other Odin menu keys",
	    "O open   G toggle tmux mode   D detach   Q quit   F redraw",
	    "M copy mode   T paste the mark   U Unicode keyboard   I input method",
	    "X select   A all or none   B broadcast typing",
	    "Desktop 1-9 focus   H hide   L layout (F/G/H/V/2)",
	    "R then arrows snap. R M/R R move/resize with arrows. Shift = 5.",
	    "Drag a frame to move it, its corner to resize, or its body to copy.",
	    "Double-click a title to rename. Shift-drag selects over a mouse app.",
	    "",
	    "Ghostty on macOS",
	    "Set macos-option-as-alt = true in ~/.config/ghostty/config.",
	    "Cmd+Shift+, reloads the config.",
	    "Images can use kitty graphics, Silkie vectors, sixel or coloured cells.",
	};
	size_t width = std::max(1u, W - (help_framed(W, H) ? 4 : 0));
	std::vector<std::string> wrapped;
	for (auto line : lines) {
		while (line.size() > width) {
			size_t end = line.rfind(' ', width);
			if (end == std::string_view::npos || end == 0)
				end = width;
			wrapped.emplace_back(line.substr(0, end));
			line.remove_prefix(end);
			if (line.starts_with(' '))
				line.remove_prefix(1);
		}
		wrapped.emplace_back(line);
	}
	return wrapped;
}

static size_t
help_last(size_t lines, size_t room)
{
	return lines > room ? lines - room : 0;
}

void
dv_help_scroll(dv_session *s, bool down)
{
	unsigned W = s->desktop.cols, H = s->desktop.rows;
	size_t last = help_last(help_lines(W, H).size(), help_body_height(W, H));
	size_t first = std::min(s->help_top, last);
	if (down && first < last)
		++first;
	else if (!down && first > 0)
		--first;
	s->help_top = first;
}

void
dv_help_paint(struct dv_cell *desk, unsigned W, unsigned H, const dv_session *s)
{
	if (W == 0 || H == 0)
		return;
	const auto lines = help_lines(W, H);
	size_t room = help_body_height(W, H);
	size_t first = std::min(s->help_top, help_last(lines.size(), room));
	size_t shown = std::min(room, lines.size() - first);
	if (help_framed(W, H)) {
		const char *footer = W >= 29 ? "Up/Down scroll  Esc close" : "^/v Esc";
		std::vector<const char *> page{W >= 18 ? "Odin Seat help" : "Help"};
		for (size_t i = 0; i < shown; i++)
			page.push_back(lines[first + i].c_str());
		page.push_back(footer);
		dv_prompt_paint(desk, W, H, page.data(), (unsigned)page.size());
	} else {
		for (unsigned y = 0; y < H; ++y) {
			for (unsigned x = 0; x < W; ++x)
				put(desk, W, H, x, y, U' ', MENU_FG, MENU_BG, 0);
			if (y < shown)
				text(desk, W, H, 0, y, lines[first + y].c_str(), MENU_FG, MENU_BG, 0, W);
		}
	}
}
