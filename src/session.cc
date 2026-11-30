/*
 * Copyright (c) 2026 Adam DePrince <adam.deprince@gmail.com>
 */

#include "dv.hpp"
#include "pstatus.hpp"
#include "agent.hpp"

#include <string.h>

struct dv_session *
dv_session_find(const char *name)
{
	struct dv_session	*s;

	if (dv_srv == NULL)
		return (NULL);
	TAILQ_FOREACH(s, &dv_srv->sessions, entry) {
		if (strcmp(s->name, name) == 0)
			return (s);
	}
	return (NULL);
}

struct dv_session *
dv_session_default(void)
{
	if (dv_srv == NULL)
		return (NULL);
	return (TAILQ_FIRST(&dv_srv->sessions));
}

struct dv_session *
dv_session_create(const char *name, struct dv_size sz)
{
	struct dv_session	*s;

	s = dv_new<dv_session>();
	s->host_unfocused = 1;
	dv_strlcpy(s->name, name != NULL && name[0] != '\0' ? name : "0",
	    sizeof s->name);
	dv_desktop_init(&s->desktop, sz);
	TAILQ_INSERT_TAIL(&dv_srv->sessions, s, entry);
	return (s);
}

void
dv_session_destroy(struct dv_session *s)
{
	struct dv_window	*w;

	s->destroying = true;
	while ((w = TAILQ_FIRST(&s->desktop.windows)) != NULL)
		dv_window_close(w);
	delete s->tabs;
	delete s->dividers;
	TAILQ_REMOVE(&dv_srv->sessions, s, entry);
	dv_buf_free(&s->paste);
	dv_buf_free(&s->mark);
	dv_silkie_free_session(s);
	dv_pstatus_session_gone(s);
	dv_kitty_free_session(s);
	dv_agent_free(s);
	free(s->notification_scope);
	free(s->xcur_map);
	delete s->owner;
	dv_flat_free(s);
	free(s);
}
