// src.c -- tone source player (segments or sampled frequency table)
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdlib.h>
#include <string.h>
#include "beacon.h"

void src_init(src_t *s, double ramp)
{
	memset(s, 0, sizeof(*s));
	s->ramp = ramp;
}

void src_add(src_t *s, double dur, double f, double a)
{
	if (dur <= 0)
		return;
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 1024;
		s->seg = realloc(s->seg, s->cap * sizeof(seg_t));
		if (!s->seg)
			abort();
	}
	s->seg[s->n++] = (seg_t){ dur, (float)f, (float)a };
}

void src_set_table(src_t *s, float *tab, size_t n, double rate)
{
	s->tab = tab;
	s->ntab = n;
	s->tab_rate = rate;
}

void src_finish(src_t *s)
{
	size_t i;

	if (s->tab) {
		s->total = (double)s->ntab / s->tab_rate;
		return;
	}
	// Silent tail so the last element ramps down instead of being cut.
	if (s->n && s->ramp > 0)
		src_add(s, s->ramp, s->seg[s->n - 1].f, 0);
	s->total = 0;
	for (i = 0; i < s->n; i++)
		s->total += s->seg[i].dur;
}

static void envelope(src_t *s, double dt, double target)
{
	if (s->ramp <= 0) {
		s->env = target;
		return;
	}
	if (s->env < target) {
		s->env += dt / s->ramp;
		if (s->env > target)
			s->env = target;
	} else if (s->env > target) {
		s->env -= dt / s->ramp;
		if (s->env < target)
			s->env = target;
	}
}

int src_next(src_t *s, double dt, float *f, float *a)
{
	if (s->tab) {
		double x;
		size_t k;

		if (s->t >= s->total)
			return 0;
		x = s->t * s->tab_rate;
		k = (size_t)x;
		if (k + 1 < s->ntab)
			*f = s->tab[k] + (float)(x - k) * (s->tab[k + 1] - s->tab[k]);
		else
			*f = s->tab[s->ntab - 1];
		envelope(s, dt, s->t < s->total - s->ramp ? 1.0 : 0.0);
		*a = (float)s->env;
		s->t += dt;
		return 1;
	}

	while (s->i < s->n && s->tseg >= s->seg[s->i].dur) {
		s->tseg -= s->seg[s->i].dur;
		s->i++;
	}
	if (s->i >= s->n)
		return 0;
	*f = s->seg[s->i].f;
	envelope(s, dt, s->seg[s->i].a);
	*a = (float)s->env;
	s->tseg += dt;
	s->t += dt;
	return 1;
}

void src_free(src_t *s)
{
	free(s->seg);
	free(s->tab);
	memset(s, 0, sizeof(*s));
}
