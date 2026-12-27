/* Copyright The Phorepoc Authors
 * SPDX-License-Identifier: GPL-2.0-only
 */

/* phengine_ns.c -- the NetSurf web-engine plug-in core for the Phorepoc browser frontend (phebrowser).
 *
 * Implements phorepoc/phewebengine.h's PheWebEngineApi over NetSurf's core (the QuickJS-enabled tree): NetSurf content/layout/fetch (curl + OpenSSL) render
 * through libnsfb's "ram" surface (the framebuffer frontend's plotters + FreeType font handler) into a per-view bitmap the frontend
 * blits. NetSurf runs on ONE engine thread (a pthread); the seam calls (UI thread) only queue commands / read cached state.
 *
 * LICENSE: GPL-2.0-only (it links NetSurf, which is GPL). This file lives with the NetSurf port (netsurf-symbian), never in the Apache-2.0 core.
 * Resources (Messages, CSS, Choices, CA bundle) sit in \resource\phenetsurf\ of the install drive.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/time.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <net/if.h>

#include <libnsfb.h>
#include <libnsfb_plot.h>
#include <libnsfb_event.h>

#include "utils/errors.h"
#include "utils/utils.h"
#include "utils/nsoption.h"
#include "utils/filepath.h"
#include "utils/log.h"
#include "utils/messages.h"
#include "utils/nsurl.h"
#include "netsurf/browser_window.h"
#include "netsurf/ssl_certs.h"
#include "netsurf/keypress.h"
#include "netsurf/mouse.h"
#include "desktop/browser_history.h"
#include "netsurf/plotters.h"
#include "netsurf/window.h"
#include "netsurf/misc.h"
#include "netsurf/netsurf.h"
#include "content/fetch.h"
#include "content/hlcache.h"
#include "netsurf/content.h"     /* hlcache_handle_get_url: without it C assumed an int and cut the 64-bit pointer */
#include "netsurf/download.h"
#include "desktop/download.h"

#include "framebuffer/framebuffer.h"
#include "framebuffer/schedule.h"
#include "framebuffer/findfile.h"
extern struct gui_layout_table *framebuffer_layout_table;
extern bool fb_font_init(void);
#include "framebuffer/clipboard.h"
#include "framebuffer/fetch.h"
#include "framebuffer/bitmap.h"

#include <phorepoc/phewebengine.h>

#ifndef PHE_NS_MBEDTLS          /* (the package for older phones has curl on mbedTLS, everything else OpenSSL) */
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include "trust_symbian.h"
#endif

#define MAXV 8
#define RESDIR "/resource/phenetsurf/"
#define LOGFILE "C:\\data\\phenetsurf.log"
static int phns_jslog_count;   /* script log lines sent to the serial log for the current page (render_log) */

extern void phns_log(const char *msg);            /* RDebug (phewebengine_netsurf.cpp) */
extern char **respaths;
extern struct gui_utf8_table *framebuffer_utf8_table;

/* the engine's per-view state; also NetSurf's struct gui_window */
struct gui_window {
	int used;
	PheView id;
	struct browser_window *bw;
	nsfb_t *nsfb;
	int w, h, sx, sy, cw, ch;
	int loading, progress, sec, can_back, can_fwd, focus, dirty;
	int new_content;   /* GW_EVENT_NEW_CONTENT seen: the next set_url is the commit (PHE_EV_COMMIT) */
	const void *fowner;                            /* the focused field (patch 0114), to see a field-to-field move */
	int down;
	char url[1024], title[256], status[256], err[128];
	char dl_url[1024], dl_name[256], dl_mime[96];   /* the download last announced (PHE_EV_DOWNLOAD) */
	char fval[1024];                               /* PHE_STR_FOCUS_VALUE: the focused text field (never a password) */
	struct cert_chain *chain;                      /* the certificates of the page (get_certificate), a copy; NULL = none */
};

static struct gui_window views[MAXV];
static struct gui_window *creating;               /* the view whose navigation is creating its browser_window right now */
static PheNotify notify_fn;
static void *notify_ctx;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;      /* events, queue, cached state */
static pthread_mutex_t pixmu = PTHREAD_MUTEX_INITIALIZER;   /* pixel buffers */
static pthread_t thr;
static volatile int quitting, ready, initerr;
static char iapname[32];
static PheView nextid = 1;

/* ---- events ----------------------------------------------------------------------------------------------------------- */
static PheEvent evq[256];
static int evh, evt;

static void post_id(PheView view, int kind, int a, int b, unsigned id)
{
	int merged = 0;
	pthread_mutex_lock(&mu);
	if (kind == PHE_EV_REPAINT || kind == PHE_EV_PROGRESS || kind == PHE_EV_DOWNLOAD_PROGRESS) {      /* coalesce */
		int i;
		for (i = evh; i != evt; i = (i + 1) & 255)
			if (evq[i].kind == kind && evq[i].view == view && evq[i].id == id) { evq[i].a = a; evq[i].b = b; merged = 1; break; }
	}
	if (!merged && ((evt + 1) & 255) != evh) {
		evq[evt].kind = kind; evq[evt].view = view; evq[evt].a = a; evq[evt].b = b; evq[evt].id = id;
		evt = (evt + 1) & 255;
	}
	pthread_mutex_unlock(&mu);
	if (notify_fn)
		notify_fn(notify_ctx, view);
}
static void post(struct gui_window *g, int kind, int a, int b) { post_id(g->id, kind, a, b, 0); }

static void trace(const char *a, const char *b)
{
	char buf[300];
	snprintf(buf, sizeof buf, "%s %s", a, b ? b : "");
	phns_log(buf);
}

/* ---- UTF-16 <-> UTF-8 -------------------------------------------------------------------------------------------------- */
static char *u16to8(const unsigned short *s, int len)
{
	char *o = malloc((size_t)len * 3 + 1), *p = o;
	int i;
	if (!o) return NULL;
	for (i = 0; i < len; i++) {
		unsigned c = s[i];
		if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
			c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
		}
		if (c < 0x80) *p++ = (char)c;
		else if (c < 0x800) { *p++ = (char)(0xC0 | (c >> 6)); *p++ = (char)(0x80 | (c & 63)); }
		else if (c < 0x10000) { *p++ = (char)(0xE0 | (c >> 12)); *p++ = (char)(0x80 | ((c >> 6) & 63)); *p++ = (char)(0x80 | (c & 63)); }
		else { *p++ = (char)(0xF0 | (c >> 18)); *p++ = (char)(0x80 | ((c >> 12) & 63)); *p++ = (char)(0x80 | ((c >> 6) & 63)); *p++ = (char)(0x80 | (c & 63)); }
	}
	*p = 0;
	return o;
}

/* next code point of a UTF-8 string; advances *pp */
static unsigned next_cp(const unsigned char **pp)
{
	const unsigned char *p = *pp;
	unsigned c = *p++;
	if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
	else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
	else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
	*pp = p;
	return c;
}

static int u8to16(const char *s, unsigned short *out, int cap)   /* returns the full length in UTF-16 units */
{
	const unsigned char *p = (const unsigned char *)s;
	int n = 0;
	while (*p) {
		unsigned c = next_cp(&p);
		if (c >= 0x10000) {
			c -= 0x10000;
			if (out && n + 1 < cap) { out[n] = (unsigned short)(0xD800 + (c >> 10)); out[n + 1] = (unsigned short)(0xDC00 + (c & 1023)); }
			n += 2;
		} else {
			if (out && n < cap) out[n] = (unsigned short)c;
			n++;
		}
	}
	return n;
}

/* ---- command queue (UI thread -> engine thread) -------------------------------------------------------------------------- */
enum { C_DESTROY, C_RESIZE, C_LOAD, C_CMD, C_SCROLL, C_PTR, C_TEXT, C_KEY, C_ZOOM, C_SETFIELD, C_DL_ACCEPT, C_DL_CANCEL };
struct cmd { struct cmd *next; int type; PheView v; int a, b, c; char *s; };
static struct cmd *qhead, *qtail;

static void enqueue(int type, PheView v, int a, int b, int c, char *s)
{
	struct cmd *k = calloc(1, sizeof *k);
	if (!k) { free(s); return; }
	k->type = type; k->v = v; k->a = a; k->b = b; k->c = c; k->s = s;
	pthread_mutex_lock(&mu);
	if (qtail) qtail->next = k; else qhead = k;
	qtail = k;
	pthread_mutex_unlock(&mu);
	if (type == C_LOAD) trace("ns: queued load", s);
}

static struct gui_window *find(PheView v)
{
	int i;
	for (i = 0; i < MAXV; i++)
		if (views[i].used && views[i].id == v) return &views[i];
	return NULL;
}

/* ---- drawing ---------------------------------------------------------------------------------------------------------- */
static void clamp_scroll(struct gui_window *g)
{
	int mx = g->cw - g->w, my = g->ch - g->h;
	if (mx < 0) mx = 0;
	if (my < 0) my = 0;
	if (g->sx > mx) g->sx = mx;
	if (g->sy > my) g->sy = my;
	if (g->sx < 0) g->sx = 0;
	if (g->sy < 0) g->sy = 0;
}

static void update_extent(struct gui_window *g)
{
	int w = 0, h = 0;
	if (g->bw && browser_window_get_extents(g->bw, false, &w, &h) == NSERROR_OK) { g->cw = w; g->ch = h; }
	clamp_scroll(g);
}

static void redraw(struct gui_window *g)
{
	struct redraw_context ctx;
	struct rect clip;
	nsfb_bbox_t box;
	uint8_t *ptr; int ll, y, x;
	g->dirty = 0;
	if (!g->nsfb) return;
	memset(&ctx, 0, sizeof ctx);
	ctx.interactive = true; ctx.background_images = true; ctx.plot = &fb_plotters;
	clip.x0 = 0; clip.y0 = 0; clip.x1 = g->w; clip.y1 = g->h;
	box.x0 = 0; box.y0 = 0; box.x1 = g->w; box.y1 = g->h;
	pthread_mutex_lock(&pixmu);
	framebuffer_set_surface(g->nsfb);
	nsfb_claim(g->nsfb, &box);
	nsfb_plot_rectangle_fill(g->nsfb, &box, 0xFFFFFFFFu);
	if (g->bw)
		browser_window_redraw(g->bw, -g->sx, -g->sy, &clip, &ctx);
	nsfb_update(g->nsfb, &box);
	if (nsfb_get_buffer(g->nsfb, &ptr, &ll) == 0 && ptr)
		for (y = 0; y < g->h; y++) {
			uint32_t *row = (uint32_t *)(ptr + (size_t)y * ll);
			for (x = 0; x < g->w; x++) row[x] |= 0xFF000000u;
		}
	pthread_mutex_unlock(&pixmu);
	post(g, PHE_EV_REPAINT, 0, 0);
}

static void refresh_state(struct gui_window *g)
{
	if (g->bw) {
		g->can_back = browser_window_history_back_available(g->bw);
		g->can_fwd = browser_window_history_forward_available(g->bw);
	}
}

/* ---- NetSurf gui_window_table -------------------------------------------------------------------------------------------- */
static struct gui_window *gw_create(struct browser_window *bw, struct gui_window *existing, gui_window_create_flags flags)
{
	(void)existing; (void)flags;
	if (!creating) return NULL;                    /* a page-opened window: not supported yet */
	creating->bw = bw;
	return creating;
}
static void gw_destroy(struct gui_window *gw) { gw->bw = NULL; }
static nserror gw_invalidate(struct gui_window *gw, const struct rect *r) { (void)r; gw->dirty = 1; return NSERROR_OK; }
static bool gw_get_scroll(struct gui_window *gw, int *sx, int *sy) { *sx = gw->sx; *sy = gw->sy; return true; }
static nserror gw_set_scroll(struct gui_window *gw, const struct rect *r)
{
	gw->sx = r->x0; gw->sy = r->y0; clamp_scroll(gw); gw->dirty = 1; return NSERROR_OK;
}
static nserror gw_get_dimensions(struct gui_window *gw, int *w, int *h) { *w = gw->w; *h = gw->h; return NSERROR_OK; }
/* the security level of the document a view shows. The address alone does not tell: the page that warns of a bad certificate
 * stands under the site's https address */
static int page_security(struct gui_window *gw)
{
	struct hlcache_handle *c;
	if (!gw->bw) return PHE_SEC_NONE;
	switch (browser_window_get_page_info_state(gw->bw)) {
	case PAGE_STATE_SECURE: return PHE_SEC_SECURE;
	case PAGE_STATE_SECURE_ISSUES: return PHE_SEC_MIXED;
	case PAGE_STATE_SECURE_OVERRIDE: return PHE_SEC_BROKEN;      /* the user went on in spite of the warning */
	case PAGE_STATE_INTERNAL:
		c = browser_window_get_content(gw->bw);
		return c && strncmp(nsurl_access(hlcache_handle_get_url(c)), "about:query/ssl", 15) == 0 ? PHE_SEC_BROKEN : PHE_SEC_NONE;
	default: return PHE_SEC_NONE;
	}
}
/* keep the certificates of the document for the frontend's thread */
static void keep_chain(struct gui_window *gw, int sec)
{
	struct cert_chain *now, *copy = NULL, *old;
	if (sec != PHE_SEC_NONE && gw->bw && browser_window_get_ssl_chain(gw->bw, &now) == NSERROR_OK)
		cert_chain_dup(now, &copy);
	pthread_mutex_lock(&mu);
	old = gw->chain; gw->chain = copy;
	pthread_mutex_unlock(&mu);
	cert_chain_free(old);
}
/* the level may fall without a new address: a secure page loaded something over an insecure connection */
static void check_security(struct gui_window *gw)
{
	const int sec = page_security(gw);
	int changed;
	pthread_mutex_lock(&mu);
	changed = !gw->new_content && gw->sec != sec;
	if (changed) gw->sec = sec;
	pthread_mutex_unlock(&mu);
	if (!gw->new_content) keep_chain(gw, sec);
	if (changed) post(gw, PHE_EV_SECURITY, 0, sec);
}
static nserror gw_event(struct gui_window *gw, enum gui_window_event ev)
{
	switch (ev) {
	case GW_EVENT_UPDATE_EXTENT: update_extent(gw); break;
	case GW_EVENT_PAGE_INFO_CHANGE: check_security(gw); break;
	case GW_EVENT_REMOVE_CARET:
		if (gw->focus) { gw->focus = 0; post(gw, PHE_EV_FOCUS, 0, 0); }   /* fowner stays: NetSurf removes the caret after each press */
		break;
	/* NetSurf runs the throbber more than once per page (subresources, scripts after the load): a load is one START ...
	 * one FINISHED. A START while loading or a FINISHED while idle was posted out of order (FINISHED, then START, for one
	 * typed URL) and the frontend lost track of the load. */
	case GW_EVENT_START_THROBBER:
		{
		int was;
		pthread_mutex_lock(&mu); was = gw->loading; gw->loading = 1; gw->progress = 10; pthread_mutex_unlock(&mu);
		if (!was)
			post(gw, PHE_EV_START, 0, 0);
		post(gw, PHE_EV_PROGRESS, 10, 0);
		}
		break;
	case GW_EVENT_STOP_THROBBER: check_security(gw);
		{
		int was;
		update_extent(gw);
		pthread_mutex_lock(&mu); was = gw->loading; gw->loading = 0; gw->progress = 100; pthread_mutex_unlock(&mu);
		gw->dirty = 1;
		refresh_state(gw);
		post(gw, PHE_EV_HISTORY, 0, 0);
		if (was)
			post(gw, PHE_EV_FINISHED, 0, 0);
		}
		break;
	case GW_EVENT_NEW_CONTENT:   /* the new document is current; NetSurf sets its URL next (browser_window_content_ready) */
		{
		phns_jslog_count = 0;
		/* a fetch that failed (DNS, connect, TLS) becomes NetSurf's internal page about:query/fetcherror, an internal
		 * navigation without a URL of its own: the load FAILED, not a page (the frontend's error page offers Reload) */
		hlcache_handle *c = gw->bw ? browser_window_get_content(gw->bw) : NULL;
		nsurl *u = c ? hlcache_handle_get_url(c) : NULL;
		if (u && strncmp(nsurl_access(u), "about:query/fetcherror", 22) == 0) {
			pthread_mutex_lock(&mu);
			strncpy(gw->err, "The page could not be fetched (network or secure connection error)", sizeof gw->err - 1);
			gw->err[sizeof gw->err - 1] = 0;
			pthread_mutex_unlock(&mu);
			post(gw, PHE_EV_FAILED, -1, 0);
		} else
			gw->new_content = 1;
		}
		break;
	default: break;
	}
	return NSERROR_OK;
}
static void gw_set_title(struct gui_window *gw, const char *t)
{
	pthread_mutex_lock(&mu); strncpy(gw->title, t ? t : "", sizeof gw->title - 1); gw->title[sizeof gw->title - 1] = 0; pthread_mutex_unlock(&mu);
	post(gw, PHE_EV_TITLE, 0, 0);
}
static nserror gw_set_url(struct gui_window *gw, struct nsurl *url)
{
	const char *s = nsurl_access(url);
	const int sec = gw->new_content ? page_security(gw) : PHE_SEC_NONE;      /* (a navigation that has only begun is not secure yet) */
	pthread_mutex_lock(&mu);
	strncpy(gw->url, s, sizeof gw->url - 1); gw->url[sizeof gw->url - 1] = 0;
	gw->sec = sec;
	gw->fowner = NULL;                                 /* a new document: no field has the focus */
	gw->title[0] = 0;
	pthread_mutex_unlock(&mu);
	keep_chain(gw, sec);
	refresh_state(gw);
	/* NetSurf also sets the URL when a navigation starts and on each redirect (the address bar's text): only the URL of the
	 * new document is the commit -- before, COMMIT came 0 ms after START, with the old page still showing */
	if (gw->new_content) {
		gw->new_content = 0;
		post(gw, PHE_EV_COMMIT, 0, gw->sec);
	}
	return NSERROR_OK;
}
static void gw_set_status(struct gui_window *gw, const char *t)
{
	pthread_mutex_lock(&mu);
	strncpy(gw->status, t ? t : "", sizeof gw->status - 1);
	if (gw->loading && gw->progress < 60) gw->progress = 60;
	pthread_mutex_unlock(&mu);
	if (gw->loading) post(gw, PHE_EV_PROGRESS, 60, 0);
}
static void gw_set_pointer(struct gui_window *gw, enum gui_pointer_shape s) { (void)gw; (void)s; }
/* the focused text field's value (engine thread): the frontend's editor starts with it (PHE_STR_FOCUS_VALUE).
 * A password field gives "" (its text is never shown in clear). */
int phns_focus_value(struct hlcache_handle *h, char *buf, unsigned int len);   /* patch 0110 (html/interaction.c) */
const void *phns_focus_owner(struct hlcache_handle *h, int *password);         /* patch 0114 */
static void capture_focus_value(struct gui_window *gw)
{
	char tmp[sizeof gw->fval];
	if (!gw->bw || !phns_focus_value(browser_window_get_content(gw->bw), tmp, sizeof tmp))
		tmp[0] = 0;
	tmp[sizeof tmp - 1] = 0;
	pthread_mutex_lock(&mu); memcpy(gw->fval, tmp, sizeof tmp); pthread_mutex_unlock(&mu);
}
static void gw_place_caret(struct gui_window *gw, int x, int y, int h, const struct rect *clip)
{
	(void)x; (void)y; (void)h; (void)clip;
	int pw = 0;
	const void *owner = gw->bw ? phns_focus_owner(browser_window_get_content(gw->bw), &pw) : NULL;
	if (owner == gw->fowner) {                         /* the same field: the caret moved, or the frontend's commit
	                                                    * (set_field) put it back; a = 2 alone, which stays muted */
		if (!gw->focus) { gw->focus = 1; capture_focus_value(gw); post(gw, PHE_EV_FOCUS, 2, pw); }
		return;
	}
	post(gw, PHE_EV_FOCUS, 0, 0);                      /* another field: the old editor closes first (and the
	                                                    * frontend's post-commit mute lifts) */
	gw->fowner = owner;
	capture_focus_value(gw);
	gw->focus = 1;
	post(gw, PHE_EV_FOCUS, 2, pw);                     /* b = 1: a password field (a masked editor) */
}

/* ---- downloads (PHE_CAP_DOWNLOAD) ----------------------------------------------------------------------------------------
 * NetSurf turns a link to content it does not show (or one sent as an attachment) into a download context and hands us the
 * data as it arrives. The frontend owns the destination: PHE_EV_DOWNLOAD asks, download_accept answers with a path. Data
 * that comes before the answer is kept in memory and written out on accept; the answer normally comes within a frame. */
#define DL_MAX_EARLY (64 * 1024 * 1024)   /* bytes held while no path is known: more and the download stops */
struct gui_download_window {
	struct gui_download_window *next;
	download_context *ctx;
	PheView view;
	unsigned id;
	FILE *fh;                     /* open once accepted */
	char *path;                   /* where it goes (removed again when the download fails) */
	char *early;                  /* data before the accept */
	size_t elen, ecap;
	unsigned long long got, total;
	int accepted, finished, failed, lastpct, ending;
};
static struct gui_download_window *dls;
static unsigned next_dl = 1;

static void dl_end_cb(void *p);
static void dl_free(struct gui_download_window *d)
{
	struct gui_download_window **pp;
	for (pp = &dls; *pp; pp = &(*pp)->next)
		if (*pp == d) { *pp = d->next; break; }
	framebuffer_schedule(-1, dl_end_cb, d);
	if (d->fh) fclose(d->fh);
	free(d->path);
	free(d->early);
	if (d->ctx) download_context_destroy(d->ctx);
	free(d);
}
static void dl_progress(struct gui_download_window *d)
{
	int pct = d->total ? (int)(d->got * 100 / d->total) : -1;
	if (pct != d->lastpct || pct < 0) {
		d->lastpct = pct;
		post_id(d->view, PHE_EV_DOWNLOAD_PROGRESS, pct, (int)(d->got >> 10), d->id);
	}
}
/* the end, once both are known (the transfer ended, the frontend answered): from the scheduler, not from inside the cache
 * callback that reported it -- download_context_destroy releases the handle that callback runs on */
static void dl_end_cb(void *p)
{
	struct gui_download_window *d = p;
	int err = d->failed;
	if (d->fh && fclose(d->fh) != 0 && !err) err = -1;
	d->fh = NULL;
	if (err && d->path) remove(d->path);
	post_id(d->view, PHE_EV_DOWNLOAD_DONE, err, 0, d->id);
	dl_free(d);
}
static void dl_finish(struct gui_download_window *d)
{
	if (!d->accepted || !d->finished || d->ending) return;
	d->ending = 1;
	framebuffer_schedule(0, dl_end_cb, d);
}
extern char phns_dl_hint_url[1024], phns_dl_hint_name[256];   /* <a download="name"> (patch 0140) */
static struct gui_download_window *dl_create(download_context *ctx, struct gui_window *parent)
{
	struct gui_download_window *d;
	const char *name = download_context_get_filename(ctx), *mime = download_context_get_mime_type(ctx);
	nsurl *u = download_context_get_url(ctx);
	if (u && phns_dl_hint_url[0] && strcmp(phns_dl_hint_url, nsurl_access(u)) == 0) {
		if (phns_dl_hint_name[0] && !strchr(phns_dl_hint_name, '/')) name = phns_dl_hint_name;
		phns_dl_hint_url[0] = 0;
	}
	if (!parent) return NULL;
	d = calloc(1, sizeof *d);
	if (!d) return NULL;
	d->ctx = ctx; d->view = parent->id; d->id = next_dl++; d->lastpct = -2;
	d->total = download_context_get_total_length(ctx);
	d->next = dls; dls = d;
	pthread_mutex_lock(&mu);
	strncpy(parent->dl_url, u ? nsurl_access(u) : "", sizeof parent->dl_url - 1);
	parent->dl_url[sizeof parent->dl_url - 1] = 0;
	strncpy(parent->dl_name, name ? name : "", sizeof parent->dl_name - 1);
	parent->dl_name[sizeof parent->dl_name - 1] = 0;
	strncpy(parent->dl_mime, mime ? mime : "", sizeof parent->dl_mime - 1);
	parent->dl_mime[sizeof parent->dl_mime - 1] = 0;
	pthread_mutex_unlock(&mu);
	trace("ns: download", parent->dl_url);
	post_id(d->view, PHE_EV_DOWNLOAD, 0, 0, d->id);
	return d;
}
static nserror dl_data(struct gui_download_window *d, const char *data, unsigned int size)
{
	/* an error here makes the core abort the fetch, and nothing follows an abort: the download ends from here */
	if (d->failed) return NSERROR_SAVE_FAILED;
	if (d->fh) {
		if (fwrite(data, 1, size, d->fh) != size) goto fail;
	} else {
		if (d->elen + size > DL_MAX_EARLY) goto fail;
		if (d->elen + size > d->ecap) {
			size_t n = d->ecap ? d->ecap : 65536;
			char *p;
			while (n < d->elen + size) n *= 2;
			if (!(p = realloc(d->early, n))) goto fail;
			d->early = p; d->ecap = n;
		}
		memcpy(d->early + d->elen, data, size);
		d->elen += size;
	}
	d->got += size;
	dl_progress(d);
	return NSERROR_OK;
fail:
	d->failed = -1;
	d->finished = 1;
	dl_finish(d);
	return NSERROR_SAVE_FAILED;
}
static void dl_error(struct gui_download_window *d, const char *msg)
{
	trace("ns: download failed", msg);
	if (!d->failed) d->failed = -1;
	d->finished = 1;
	dl_finish(d);
}
static void dl_done(struct gui_download_window *d)
{
	d->finished = 1;
	dl_finish(d);
}
static struct gui_download_table download_table = { .create = dl_create, .data = dl_data, .error = dl_error, .done = dl_done };

static struct gui_download_window *dl_find(unsigned id)
{
	struct gui_download_window *d;
	for (d = dls; d; d = d->next)
		if (d->id == id) return d;
	return NULL;
}
/* engine thread: the frontend's answer */
static void dl_accept(unsigned id, const char *path)
{
	struct gui_download_window *d = dl_find(id);
	if (!d || d->accepted) return;
	d->accepted = 1;
	d->path = path ? strdup(path) : NULL;
	if (!d->failed) {
		d->fh = d->path ? fopen(d->path, "wb") : NULL;
		if (!d->fh || (d->elen && fwrite(d->early, 1, d->elen, d->fh) != d->elen)) {
			trace("ns: download cannot write", path);
			d->failed = -1;
		}
	}
	free(d->early); d->early = NULL; d->elen = d->ecap = 0;
	if (d->failed && !d->finished) {          /* stop the transfer here: no callback follows an abort */
		download_context_abort(d->ctx);
		d->finished = 1;
	}
	dl_finish(d);
}
static void dl_cancel(unsigned id)
{
	struct gui_download_window *d = dl_find(id);
	if (!d) return;
	if (!d->finished) download_context_abort(d->ctx);
	if (d->fh) { fclose(d->fh); d->fh = NULL; }
	if (d->path) remove(d->path);
	post_id(d->view, PHE_EV_DOWNLOAD_DONE, -3 /* KErrCancel */, 0, d->id);
	dl_free(d);
}

static struct gui_window_table window_table = {
	.create = gw_create, .destroy = gw_destroy, .invalidate = gw_invalidate, .get_scroll = gw_get_scroll,
	.set_scroll = gw_set_scroll, .get_dimensions = gw_get_dimensions, .event = gw_event, .set_title = gw_set_title,
	.set_url = gw_set_url, .set_status = gw_set_status, .set_pointer = gw_set_pointer, .place_caret = gw_place_caret,
};

static nserror ns_schedule(int tival, void (*cb)(void *p), void *p) { return framebuffer_schedule(tival, cb, p); }
static void ns_quit(void) { }
static struct gui_misc_table misc_table = { .schedule = ns_schedule, .quit = ns_quit };

static nserror set_defaults(struct nsoption_s *defaults)
{
	nsoption_setnull_charp(cookie_file, strdup("C:/data/phenetsurf_cookies"));
	nsoption_setnull_charp(cookie_jar, strdup("C:/data/phenetsurf_cookies"));
#ifdef PHE_NS_QJS
#include "colours_qjs.inc"
#else
#include "colours.inc"
#endif
	return NSERROR_OK;
}

static bool nslog_stream_configure(FILE *f) { setbuf(f, NULL); return true; }
/* NetSurf's log goes to LOGFILE as before; a page's script errors and console output also reach the serial log, the first
 * JSLOG_MAX of each page (phns_jslog_count is reset when a load starts) */
#define JSLOG_MAX 40
static void render_log(void *c, nslog_entry_context_t *ctx, const char *fmt, va_list args)
{
	char buf[300];
	va_list a2;
	(void)c;
	va_copy(a2, args);
	vsnprintf(buf, sizeof buf, fmt, a2);
	va_end(a2);
	fprintf(stderr, "[%s %.*s] %.*s:%i: %s\n", nslog_short_level_name(ctx->level), ctx->category->namelen,
		ctx->category->name, ctx->filenamelen, ctx->filename, ctx->lineno, buf);
	if ((strcmp(ctx->category->name, "jserrors") == 0 || strncmp(buf, "js console: ", 12) == 0)
	    && phns_jslog_count++ < JSLOG_MAX)
		trace("ns: js", buf);
}

/* ---- engine thread: init -------------------------------------------------------------------------------------------------- */
static char resroot[8];

static int find_resources(void)
{
	static const char drives[] = "EFCDGHZ";   /* installed packages sit on E/F/C/D (Z: last) */
	int i;
	for (i = 0; drives[i]; i++) {
		char p[64];
		FILE *f;
		snprintf(p, sizeof p, "%c:\\resource\\phenetsurf\\Messages", drives[i]);
		f = fopen(p, "r");
		if (f) { fclose(f); snprintf(resroot, sizeof resroot, "%c:\\", drives[i]); return 0; }
	}
	return -1;
}

/* phewebengine_netsurf.cpp: finds or starts a connection and keeps it up */
extern int phns_hold_connection(const char *iap, int start, volatile int *quit, char *name, int cap);
extern void ram_register_surface(void);      /* libnsfb: only a constructor references it, so the archive member needs a real reference */
#ifndef PHE_NS_MBEDTLS
int phorepoc_openssl_seed_init(void);          /* the tls repository, os/src/openssl/seed_symbian.cpp: 1 = registered */
#endif

/* The network for Open C's sockets (engine thread). start = 0: only a connection that is up already. Called again before every
 * page from the network, so one that was not there at the start of the browser, or went down since, is made then.
 * Without a connection the sockets are switched off: the first one (curl's IPv6 probe in fetcher_init) would start an unnamed
 * connection and wait for it forever; switched off, they fail at once and a page load reports no network. */
static void net_up(int start)
{
	struct ifreq ifr;
	char want[sizeof iapname] = "";
	int r;
	if (iapname[0])
		strcpy(want, iapname);                      /* the browser's setting */
	else {
		FILE *f = fopen("C:\\data\\netsurf_iap.txt", "r");      /* a test's */
		if (f) {
			if (!fgets(want, sizeof want, f)) want[0] = 0;
			fclose(f);
			want[strcspn(want, "\r\n")] = 0;
		}
	}
	memset(&ifr, 0, sizeof ifr);
	r = phns_hold_connection(want, start, &quitting, ifr.ifr_name, sizeof ifr.ifr_name);
	if (r > 0) {
		trace("ns: network", ifr.ifr_name);
		setdefaultif(&ifr);
	} else if (r < 0) {
		trace("ns: no network", NULL);
		unsetdefaultif(0);
	}
}

static int ns_start(void)
{
	static struct netsurf_table tbl;          /* static: NetSurf keeps the POINTER (guit = &tbl), not a copy -- a local dangled once ns_start returned */
	char *opts, *msgs;
	int argc = 1;
	char *argv[2] = { "phenetsurf", NULL };
	memset(&tbl, 0, sizeof tbl);
	tbl.misc = &misc_table; tbl.window = &window_table; tbl.clipboard = framebuffer_clipboard_table;
	tbl.fetch = framebuffer_fetch_table; tbl.utf8 = framebuffer_utf8_table; tbl.bitmap = framebuffer_bitmap_table;
	tbl.layout = framebuffer_layout_table; tbl.download = &download_table;
	if (nsfb_type_from_name("ram") == NSFB_SURFACE_NONE) { trace("ns: ram surface not registered by a constructor: registering", NULL); ram_register_surface(); }
	if (find_resources() != 0) { trace("ns: no resources", NULL); return -1; }
	chdir(resroot);
	freopen(LOGFILE, "w", stderr);
	freopen("C:\\data\\phenetsurf.out", "w", stdout);
	setvbuf(stderr, NULL, _IONBF, 0);
	net_up(0);
	if (netsurf_register(&tbl) != NSERROR_OK) { trace("ns: register failed", NULL); return -1; }
	respaths = fb_init_resource_path(RESDIR);
	nslog_init(nslog_stream_configure, &argc, argv);
	nslog_set_render_callback(render_log, NULL);
	if (nsoption_init(set_defaults, &nsoptions, &nsoptions_default) != NSERROR_OK) { trace("ns: options failed", NULL); return -1; }
	opts = filepath_find(respaths, "Choices");
	nsoption_read(opts, nsoptions);
	free(opts);
	msgs = filepath_find(respaths, "Messages");
	if (messages_add_from_file(msgs) != NSERROR_OK) trace("ns: messages failed", NULL);
	free(msgs);
#ifndef PHE_NS_MBEDTLS
	/* OpenSSL is built without an entropy source of its own: the kernel's random numbers, before curl's first handshake */
	if (!phorepoc_openssl_seed_init()) { trace("ns: no seed source for OpenSSL", NULL); return -1; }
#endif
	if (netsurf_init(NULL) != NSERROR_OK) { trace("ns: netsurf_init failed", NULL); return -1; }
	nsoption_set_bool(core_select_menu, true);
	if (!fb_font_init()) { trace("ns: fonts failed", NULL); return -1; }
	trace("ns: ready", resroot);
	return 0;
}

/* ---- engine thread: commands ---------------------------------------------------------------------------------------------- */
static void do_load(struct gui_window *g, const char *url)
{
	nsurl *u;
	nserror e = nsurl_create(url, &u);
	phns_jslog_count = 0;
	if (e != NSERROR_OK) { trace("ns: bad url", url); return; }
	if (strncmp(url, "http", 4) == 0) net_up(1);
	if (!g->bw) {
		creating = g;
		e = browser_window_create(BW_CREATE_HISTORY, u, NULL, NULL, &g->bw);
		creating = NULL;
		/* (no browser_window_set_dimensions: that is for core-managed windows only and asserts for a front-end one;
		   the core asks gw_get_dimensions) */
	} else {
		e = browser_window_navigate(g->bw, u, NULL, BW_NAVIGATE_HISTORY, NULL, NULL, NULL);
	}
	nsurl_unref(u);
	trace(e == NSERROR_OK ? "ns: load" : "ns: load FAILED", url);
}

static void do_cmd(struct cmd *k)
{
	struct gui_window *g;
	if (k->type == C_DL_ACCEPT) { dl_accept((unsigned)k->a, k->s); return; }
	if (k->type == C_DL_CANCEL) { dl_cancel((unsigned)k->a); return; }
	g = find(k->v);
	if (!g) return;
	switch (k->type) {
	case C_DESTROY:
		if (g->bw) { struct browser_window *bw = g->bw; g->bw = NULL; browser_window_destroy(bw); }
		pthread_mutex_lock(&pixmu); if (g->nsfb) { nsfb_free(g->nsfb); g->nsfb = NULL; } pthread_mutex_unlock(&pixmu);
		keep_chain(g, PHE_SEC_NONE);
		pthread_mutex_lock(&mu); g->used = 0; pthread_mutex_unlock(&mu);
		break;
	case C_RESIZE:
		pthread_mutex_lock(&pixmu);
		framebuffer_set_surface(g->nsfb);
		nsfb_set_geometry(g->nsfb, k->a, k->b, NSFB_FMT_XRGB8888);
		g->w = k->a; g->h = k->b;
		pthread_mutex_unlock(&pixmu);
		if (g->bw) browser_window_schedule_reformat(g->bw);     /* the core re-reads gw_get_dimensions */
		update_extent(g); g->dirty = 1;
		break;
	case C_LOAD: if (k->s) do_load(g, k->s); break;
	case C_CMD:
		if (!g->bw) break;
		if (k->a != PHE_CMD_STOP) net_up(1);
		switch (k->a) {
		case PHE_CMD_STOP: browser_window_stop(g->bw); break;
		case PHE_CMD_RELOAD: case PHE_CMD_RELOAD_BYPASS_CACHE: browser_window_reload(g->bw, true); break;
		case PHE_CMD_BACK: if (browser_window_history_back_available(g->bw)) browser_window_history_back(g->bw, false); break;
		case PHE_CMD_FORWARD: if (browser_window_history_forward_available(g->bw)) browser_window_history_forward(g->bw, false); break;
		}
		refresh_state(g);
		break;
	case C_SCROLL:
		g->sx += k->a; g->sy += k->b; clamp_scroll(g); g->dirty = 1; break;
	case C_PTR:
		if (!g->bw) break;
		if (k->a == PHE_PTR_DOWN) {
			g->down = 1;
			browser_window_mouse_track(g->bw, BROWSER_MOUSE_HOVER, k->b + g->sx, k->c + g->sy);
			browser_window_mouse_click(g->bw, BROWSER_MOUSE_PRESS_1, k->b + g->sx, k->c + g->sy);
		} else if (k->a == PHE_PTR_UP) {
			if (g->down) browser_window_mouse_click(g->bw, BROWSER_MOUSE_CLICK_1, k->b + g->sx, k->c + g->sy);
			g->down = 0;
		} else if (k->a == PHE_PTR_MOVE) {
			browser_window_mouse_track(g->bw, BROWSER_MOUSE_HOVER, k->b + g->sx, k->c + g->sy);
		}
		g->dirty = 1;
		break;
	case C_KEY:
		if (g->bw) browser_window_key_press(g->bw, (uint32_t)k->a);
		g->dirty = 1;
		break;
	case C_ZOOM:                                       /* a = permille; the page reflows at the new scale */
		if (g->bw && k->a >= 250 && k->a <= 5000) browser_window_set_scale(g->bw, (float)k->a / 1000.0f, true);
		g->dirty = 1;
		break;
	case C_SETFIELD:                                   /* replace the focused field's text: select all, delete, type */
		if (g->bw) {
			browser_window_key_press(g->bw, NS_KEY_SELECT_ALL);
			browser_window_key_press(g->bw, NS_KEY_DELETE_LEFT);
		}
		/* fall through */
	case C_TEXT:
		if (g->bw && k->s) {
			const unsigned char *p = (const unsigned char *)k->s;
			while (*p) browser_window_key_press(g->bw, next_cp(&p));
		}
		g->dirty = 1;
		break;
	}
}

void phns_install_fault_logger(void);
void phns_heap_tick(int live, int sessions);   /* phewebengine_netsurf.cpp: bounded heap log line */
extern int phns_tls_live, phns_tls_sessions;  /* content/fetchers/curl.c (patch 0106) */
/* a step of the engine loop that holds the thread for long goes to the log (schedule.c names slow callbacks: patch 0138) */
static struct timeval slow_start;
static void slow_t0(void) { gettimeofday(&slow_start, NULL); }
static void slow_check(const char *what, int n)
{
	struct timeval t;
	long ms;
	gettimeofday(&t, NULL);
	ms = (t.tv_sec - slow_start.tv_sec) * 1000L + (t.tv_usec - slow_start.tv_usec) / 1000L;
	if (ms >= 500) {
		char buf[80];
		snprintf(buf, sizeof buf, "ns: slow %s (%d) took %ld ms", what, n, ms);
		phns_log(buf);
	}
}
/* the engine thread's progress, watched by a second thread: a step that never returns is named while it still holds the
 * thread (slow_check only reports once a step comes back) */
void *volatile phns_cur_cb;                     /* schedule.c (patch 0138): the callback running now */
static volatile unsigned loop_count;
static volatile int exited;
static volatile const char *loop_stage = "start";
static volatile int loop_arg;
static pthread_t wthr;
static int wthr_up;
static void *watch_main(void *arg)
{
	unsigned seen = 0;
	int ticks = 0, still = 0;
	(void)arg;
	while (!quitting) {              /* 100 ms steps: e_shutdown joins this thread before the DLL goes */
		usleep(100000);
		if (++ticks < 50) continue;
		ticks = 0;
		if (loop_count != seen) { seen = loop_count; still = 0; continue; }
		if (++still % 2 == 0) {          /* every 10 s while stuck */
			char buf[120];
			snprintf(buf, sizeof buf, "ns: engine stuck %d s in %s (%d) callback %p", still * 5,
				(const char *)loop_stage, loop_arg, phns_cur_cb);
			phns_log(buf);
		}
	}
	return NULL;
}
static void *engine_main(void *arg)
{
	(void)arg;
	phns_install_fault_logger();
	initerr = ns_start();
	ready = 1;
	wthr_up = pthread_create(&wthr, NULL, watch_main, NULL) == 0;
	while (!quitting && initerr == 0) {
		struct cmd *k;
		int t, i, busy = 0;
		for (;;) {
			pthread_mutex_lock(&mu);
			k = qhead;
			if (k) { qhead = k->next; if (!qhead) qtail = NULL; }
			pthread_mutex_unlock(&mu);
			if (!k) break;
			loop_stage = "command"; loop_arg = k->type;
			slow_t0();
			do_cmd(k);
			slow_check("command", k->type);
			free(k->s); free(k);
		}
		loop_stage = "schedule"; loop_arg = 0;
		t = schedule_run();
		phns_heap_tick(phns_tls_live, phns_tls_sessions);
		for (i = 0; i < MAXV; i++)
			if (views[i].used) {
				if (views[i].loading) busy = 1;
				if (views[i].dirty && views[i].nsfb) { loop_stage = "redraw"; loop_arg = i; slow_t0(); update_extent(&views[i]); redraw(&views[i]); slow_check("redraw", i); }
			}
		if (t < 0 || t > (busy ? 15 : 40)) t = busy ? 15 : 40;
		if (t < 2) t = 2;
		loop_stage = "sleep"; loop_arg = t;
		usleep((useconds_t)t * 1000);
		loop_count++;
	}
	trace("ns: engine thread exits", NULL);
	exited = 1;
	return NULL;
}

/* ---- the seam (UI thread) ------------------------------------------------------------------------------------------------- */
static int e_init(PheNotify n, void *ctx)
{
	pthread_attr_t at;
	int i;
	notify_fn = n; notify_ctx = ctx;
	if (ready) return 0;
	pthread_attr_init(&at);
#ifdef PHE_NS_QJS
	pthread_attr_setstacksize(&at, 1024 * 1024);   /* QuickJS (limit 256 KB, patch 0103) + deep layout recursion */
#else
	pthread_attr_setstacksize(&at, 256 * 1024);
#endif
	if (pthread_create(&thr, &at, engine_main, NULL) != 0) return -1;
	{	/* wait for NetSurf init by the wall clock, up to 20 s: on a device usleep(10000) returns at once, so a
		   count of sleeps ran out in ~30 ms while QuickJS + NetSurf were still starting (e_init FAIL, nothing loads) */
		struct timeval t0, t;
		gettimeofday(&t0, NULL);
		for (i = 0; !ready; i++) {
			usleep(10000);
			gettimeofday(&t, NULL);
			if ((t.tv_sec - t0.tv_sec) * 1000000L + (t.tv_usec - t0.tv_usec) > 20000000L) break;
		}
	}
	trace("ns: e_init returns", ready && !initerr ? "0" : "FAIL");
	return (ready && !initerr) ? 0 : -2;
}
#ifdef PHE_NS_QJS
extern volatile int qjs_abort_all;              /* quickjs.c (patch 0139): stops every running script */
#endif
/* the browser closes (or switches engines) through here: a step that does not come back must not hold it for good. Running
 * script is stopped at once; a thread still busy after 15 s is left behind with a log line instead of joined forever */
static void e_shutdown(void)
{
	struct timeval t0, t;
	quitting = 1;
#ifdef PHE_NS_QJS
	qjs_abort_all = 1;
#endif
	gettimeofday(&t0, NULL);
	while (!exited) {
		usleep(10000);
		gettimeofday(&t, NULL);
		if ((t.tv_sec - t0.tv_sec) * 1000000L + (t.tv_usec - t0.tv_usec) > 15000000L) break;
	}
	if (exited)
		pthread_join(thr, NULL);
	else {
		char buf[100];
		snprintf(buf, sizeof buf, "ns: engine thread did not stop (stuck in %s, callback %p)", (const char *)loop_stage,
			phns_cur_cb);
		phns_log(buf);
		pthread_detach(thr);
	}
	if (wthr_up) { pthread_join(wthr, NULL); wthr_up = 0; }
	ready = 0;
}
static void e_set_iap(const char *name) { strncpy(iapname, name ? name : "", sizeof iapname - 1); }
static void e_memory_pressure(int level) { (void)level; }
static void e_set_ua(const unsigned short *s, int len) { (void)s; (void)len; }
static PheView e_new_view_id(void) { return nextid++; }

static void e_view_create(PheView v, int w, int h, int priv, const unsigned char *st, int stlen)
{
	int i;
	(void)priv; (void)st; (void)stlen;
	trace("ns: e_view_create", NULL);
	if (w < 64) w = 64;
	if (h < 64) h = 64;
	pthread_mutex_lock(&pixmu);
	pthread_mutex_lock(&mu);
	for (i = 0; i < MAXV && views[i].used; i++) ;
	if (i == MAXV) { pthread_mutex_unlock(&mu); pthread_mutex_unlock(&pixmu); return; }
	memset(&views[i], 0, sizeof views[i]);
	views[i].id = v; views[i].w = w; views[i].h = h;
	pthread_mutex_unlock(&mu);
	views[i].nsfb = framebuffer_initialise("ram", w, h, 32);
	views[i].used = views[i].nsfb != NULL;
	trace(views[i].nsfb ? "ns: view created" : "ns: view create FAILED (no ram surface)", NULL);
	pthread_mutex_unlock(&pixmu);
}
static void e_view_destroy(PheView v) { enqueue(C_DESTROY, v, 0, 0, 0, NULL); }
static void e_view_resize(PheView v, int w, int h) { if (w > 0 && h > 0) enqueue(C_RESIZE, v, w, h, 0, NULL); }
static void e_view_visible(PheView v, int vis) { (void)v; (void)vis; }
static void e_view_suspend(PheView v) { (void)v; }
static int e_view_save_state(PheView v, unsigned char *b, int cap) { (void)v; (void)b; (void)cap; return 0; }
static void e_load(PheView v, const unsigned short *url, int len) { enqueue(C_LOAD, v, 0, 0, 0, u16to8(url, len)); }
static void e_cmd(PheView v, int c) { enqueue(C_CMD, v, c, 0, 0, NULL); }
static void e_get_state(PheView v, PheViewState *o)
{
	struct gui_window *g;
	memset(o, 0, sizeof *o);
	o->zoom_permille = 1000;
	{ struct gui_window *zg = find(v); if (zg && zg->bw) o->zoom_permille = (int)(browser_window_get_scale(zg->bw) * 1000.0f + 0.5f); }
	pthread_mutex_lock(&mu);
	g = find(v);
	if (g) {
		o->can_back = g->can_back; o->can_forward = g->can_fwd; o->loading = g->loading; o->progress = g->progress;
		o->security = g->sec; o->scroll_x = g->sx; o->scroll_y = g->sy; o->content_w = g->cw; o->content_h = g->ch;
	}
	pthread_mutex_unlock(&mu);
}
static int e_get_str(PheView v, int which, unsigned short *buf, int cap)
{
	struct gui_window *g;
	char tmp[1100];
	tmp[0] = 0;
	pthread_mutex_lock(&mu);
	g = find(v);
	if (g) {
		const char *s = which == PHE_STR_URL ? g->url : which == PHE_STR_TITLE ? g->title : which == PHE_STR_ERROR ? g->err :
		                which == PHE_STR_FOCUS_VALUE ? g->fval : which == PHE_STR_DL_URL ? g->dl_url :
		                which == PHE_STR_DL_NAME ? g->dl_name : which == PHE_STR_DL_MIME ? g->dl_mime : "";
		strncpy(tmp, s, sizeof tmp - 1); tmp[sizeof tmp - 1] = 0;
	}
	pthread_mutex_unlock(&mu);
	return u8to16(tmp, buf, cap);
}
static int e_poll(PheView v, PheEvent *o)
{
	int r = 0, i;
	pthread_mutex_lock(&mu);
	for (i = evh; i != evt; i = (i + 1) & 255)
		if (v == 0 || evq[i].view == v) {
			*o = evq[i];
			while (i != evh) { int p = (i + 255) & 255; evq[i] = evq[p]; i = p; }   /* close the gap */
			evh = (evh + 1) & 255;
			r = 1;
			break;
		}
	pthread_mutex_unlock(&mu);
	return r;
}
static void e_dialog_reply(PheView v, unsigned id, int ok, const unsigned short *a, int al, const unsigned short *b, int bl)
{ (void)v; (void)id; (void)ok; (void)a; (void)al; (void)b; (void)bl; }
static void e_scroll(PheView v, int dx, int dy) { enqueue(C_SCROLL, v, dx, dy, 0, NULL); }
static void e_zoom(PheView v, int z, int cx, int cy) { (void)cx; (void)cy; enqueue(C_ZOOM, v, z, 0, 0, NULL); }
static void e_pointer(PheView v, int type, int x, int y) { enqueue(C_PTR, v, type, x, y, NULL); }
static void e_key(PheView v, int scan, int uc, int down) { (void)scan; if (down && uc > 0) enqueue(C_KEY, v, uc, 0, 0, NULL); }
static void e_text(PheView v, const unsigned short *s, int len) { enqueue(C_TEXT, v, 0, 0, 0, u16to8(s, len)); }
static void e_set_field(PheView v, const unsigned short *s, int len) { enqueue(C_SETFIELD, v, 0, 0, 0, u16to8(s, len)); }
static void e_setting(PheView v, int id, int val) { (void)v; (void)id; (void)val; }
static int e_lock_pixels(PheView v, const unsigned int **px, int *w, int *h, int *stride)
{
	struct gui_window *g;
	uint8_t *ptr; int ll;
	pthread_mutex_lock(&pixmu);
	g = find(v);
	if (!g || !g->nsfb || nsfb_get_buffer(g->nsfb, &ptr, &ll) != 0 || !ptr) { pthread_mutex_unlock(&pixmu); return -1; }
	*px = (const unsigned int *)ptr; *w = g->w; *h = g->h; *stride = ll;
	return 0;                                          /* pixmu stays held until unlock_pixels */
}
static void e_unlock_pixels(PheView v) { (void)v; pthread_mutex_unlock(&pixmu); }
static void e_clear_data(int bits) { (void)bits; }
static void e_download_accept(PheView v, unsigned id, const unsigned short *path, int len)
{
	enqueue(C_DL_ACCEPT, v, (int)id, 0, 0, u16to8(path, len));
}
static void e_download_cancel(PheView v, unsigned id) { enqueue(C_DL_CANCEL, v, (int)id, 0, 0, NULL); }

/* the page's connection and certificates (the padlock's details) */
static int e_get_connection(PheView v, PheConnection *o)
{
	struct gui_window *g;
	int r = -1;
	if (o->size < sizeof *o) return -1;
	pthread_mutex_lock(&mu);
	g = find(v);
	if (g) {
		o->security = g->sec; o->cert_count = 0; o->protocol[0] = o->cipher[0] = 0;
		if (g->chain) {
			o->cert_count = (int)g->chain->depth;
			snprintf(o->protocol, sizeof o->protocol, "%s", g->chain->protocol);
			snprintf(o->cipher, sizeof o->cipher, "%s", g->chain->cipher);
		}
		r = 0;
	}
	pthread_mutex_unlock(&mu);
	return r;
}
static int cert_error(ssl_cert_err e)
{
	switch (e) {
	case SSL_CERT_ERR_OK: return PHE_CERT_OK;
	case SSL_CERT_ERR_BAD_ISSUER: return PHE_CERT_NO_ISSUER;
	case SSL_CERT_ERR_BAD_SIG: return PHE_CERT_SIGNATURE;
	case SSL_CERT_ERR_TOO_YOUNG: return PHE_CERT_NOT_YET_VALID;
	case SSL_CERT_ERR_TOO_OLD: return PHE_CERT_EXPIRED;
	case SSL_CERT_ERR_SELF_SIGNED:
	case SSL_CERT_ERR_CHAIN_SELF_SIGNED: return PHE_CERT_SELF_SIGNED;
	case SSL_CERT_ERR_REVOKED: return PHE_CERT_REVOKED;
	case SSL_CERT_ERR_HOSTNAME_MISMATCH: return PHE_CERT_WRONG_HOST;
	default: return PHE_CERT_UNKNOWN;
	}
}
static int e_get_certificate(PheView v, int index, unsigned char *der, int cap, int *error)
{
	struct gui_window *g;
	int len = 0;
	pthread_mutex_lock(&mu);
	g = find(v);
	if (g && g->chain && index >= 0 && (size_t)index < g->chain->depth && g->chain->certs[index].der) {
		len = (int)g->chain->certs[index].der_length;
		if (error) *error = cert_error(g->chain->certs[index].err);
		if (len <= cap) memcpy(der, g->chain->certs[index].der, (size_t)len);
	}
	pthread_mutex_unlock(&mu);
	return len;
}

#ifdef PHE_NS_MBEDTLS
/* older phones: the authorities are the package's list, their certificate manager has no say over it */
const char *phns_trust_key(void) { return NULL; }
#else
/* ---- the certificate authorities ----------------------------------------------------------------------------------------
 * The system's own list (\resource\ssl\ca-bundle.crt, C: before Z:), else the one that came with this package, both with the
 * changes the user made under Control Panel > Certificates (trust_symbian.h). Engine thread only, like curl. */
static X509_STORE *trust_store;
static int trust_serial;

static char *read_bundle(int *len)
{
	char path[] = "c:/resource/ssl/ca-bundle.crt";
	const char *own = nsoption_charp(ca_bundle);
	char *text = NULL;
	FILE *f = NULL;
	char d;
	for (d = 'c'; d <= 'z' && !f; d++) { path[0] = d; f = fopen(path, "rb"); }
	if (!f && own) f = fopen(own, "rb");
	if (!f) return NULL;
	if (fseek(f, 0, SEEK_END) == 0 && (*len = (int)ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0 && (text = malloc((size_t)*len)) != NULL &&
	    fread(text, 1, (size_t)*len, f) != (size_t)*len) { free(text); text = NULL; }
	fclose(f);
	return text;
}

static X509_STORE *make_store(const unsigned char *changes, int clen)
{
	int len = 0, count = 0, added = 0, pos = 0, dlen = 0;
	char *text = read_bundle(&len);
	BIO *in = text ? BIO_new_mem_buf(text, len) : NULL;
	X509_STORE *st = in ? X509_STORE_new() : NULL;
	const unsigned char *der;
	X509 *c;
	while (st && (c = PEM_read_bio_X509(in, NULL, NULL, NULL)) != NULL) {
		unsigned char hash[EVP_MAX_MD_SIZE];
		/* (a certificate whose hash cannot be taken may be a switched off one: left out) */
		if ((clen == 0 || (X509_digest(c, EVP_sha1(), hash, NULL) && !phorepoc_trust_is_off(changes, clen, hash))) &&
		    X509_STORE_add_cert(st, c)) count++;
		X509_free(c);
	}
	while (st && clen > 0 && (der = phorepoc_trust_next(changes, clen, &pos, &dlen)) != NULL) {
		c = d2i_X509(NULL, &der, dlen);
		if (c && X509_STORE_add_cert(st, c)) added++;
		X509_free(c);
	}
	if (added) X509_STORE_set_flags(st, X509_V_FLAG_PARTIAL_CHAIN);   /* the user may trust an authority below a root */
	ERR_clear_error();                                 /* the end of the file is an "error" to the PEM reader */
	BIO_free(in); free(text);
	if (st && count + added == 0) { X509_STORE_free(st); st = NULL; }
	if (st) { char b[80]; snprintf(b, sizeof b, "%d of the system, %d of the user", count, added); trace("ns: certificate authorities:", b); }
	return st;
}

/* called by the curl fetcher for each new TLS connection: 1 = the context has the authorities */
int phns_trust_apply(void *ctx)
{
	int serial = phorepoc_trust_serial();
	if (!trust_store || serial != trust_serial) {
		unsigned char *changes = NULL;
		int len = 0;
		X509_STORE *fresh;
		if ((serial & 1) && phorepoc_trust_changes(&changes, &len, &serial) != 0) {
			trace("ns: the user's certificate settings could not be read", NULL);
			return 0;
		}
		fresh = make_store(changes, len);
		free(changes);
		if (!fresh) { trace("ns: no certificate authorities", NULL); return 0; }
		X509_STORE_free(trust_store);              /* (the connections that use it hold it) */
		trust_store = fresh; trust_serial = serial;
	}
	SSL_CTX_set1_cert_store(ctx, trust_store);
	return 1;
}
/* A name for the present set of authorities, given to curl as its CApath: curl reuses an open connection or a TLS session only for a
 * request with the same CApath, so neither outlives a change of the settings. No such directory exists; the authorities come from
 * phns_trust_apply. */
const char *phns_trust_key(void)
{
	static char key[32];
	snprintf(key, sizeof key, "authorities-%d", phorepoc_trust_serial());
	return key;
}
#endif

static const PheWebEngineApi api = {
	sizeof(PheWebEngineApi), PHE_WEBENGINE_VERSION, "NetSurf", "3.11", PHE_CAP_SCRIPT | PHE_CAP_TLS13 | PHE_CAP_ZOOM | PHE_CAP_DOWNLOAD | PHE_CAP_REFLOW, MAXV,
	e_init, e_shutdown, e_set_ua, e_set_iap, e_memory_pressure,
	e_new_view_id, e_view_create, e_view_destroy, e_view_resize, e_view_visible, e_view_suspend, e_view_save_state,
	e_load, e_cmd, e_get_state, e_get_str, e_poll, e_dialog_reply,
	e_scroll, e_zoom, e_pointer, e_key, e_text, e_setting,
	e_lock_pixels, e_unlock_pixels, NULL,
	NULL, NULL, NULL, e_download_accept, e_download_cancel, e_clear_data,
	e_set_field, e_get_connection, e_get_certificate
};

const PheWebEngineApi *PheNetSurfGetApi(unsigned wanted)
{
	return wanted == PHE_WEBENGINE_VERSION ? &api : NULL;
}
