/* See LICENSE for license details. */
/* Notify - standalone X11 toast notification system */

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xft/Xft.h>

#include "config.h"

#define TIMEDIFF(t1, t2) ((t1.tv_sec-t2.tv_sec)*1000 + \
                          (t1.tv_nsec-t2.tv_nsec)/1E6)

/* Metadata wire protocol (same as st-notify) */
#define META_SEP   '\x1e'  /* record separator: metadata | message */
#define META_DELIM '\x1f'  /* unit separator between key=value pairs */

/* Per-toast override flags */
#define PF_FG     1
#define PF_BG     2
#define PF_BORDER 4
#define PF_FONT   8

typedef struct {
	int active;
	char msg[MAX_MSG];
	int line_off[MAX_LINES];
	int line_len[MAX_LINES];
	int nlines;
	Window win;
	Pixmap buf;
	XftDraw *draw;
	GC gc;
	int width, height;
	struct timespec show_time;
	int timeout_ms;
	XftFont *pfont;
	XftColor pfg, pbg, pborder;
	int pflags;
} Toast;

/* X11 globals */
static Display *dpy;
static int screen;
static Window root;
static Visual *vis;
static Colormap cmap;
static int screen_w, screen_h;
static Atom notify_atom;

/* Toast stack */
static struct {
	Toast toasts[MAX_TOASTS];
	int count;
	XftFont *font;
	XftColor fg, bg, border;
	int loaded;
} stack;

static volatile sig_atomic_t running = 1;

static void toast_destroy(Toast *t);
static void toast_draw(Toast *t);
static void toast_reposition(void);

static void
sighandler(int sig)
{
	(void)sig;
	running = 0;
}

/* --- Font --- */

static XftFont *
open_font(double pixelsize)
{
	FcPattern *pattern, *match;
	FcResult result;
	XftFont *font;

	pattern = FcNameParse((const FcChar8 *)font_name);
	if (!pattern)
		return NULL;

	FcPatternDel(pattern, FC_PIXEL_SIZE);
	FcPatternDel(pattern, FC_SIZE);
	FcPatternAddDouble(pattern, FC_PIXEL_SIZE, pixelsize);
	FcConfigSubstitute(NULL, pattern, FcMatchPattern);
	XftDefaultSubstitute(dpy, screen, pattern);

	match = FcFontMatch(NULL, pattern, &result);
	FcPatternDestroy(pattern);
	if (!match)
		return NULL;

	font = XftFontOpenPattern(dpy, match);
	if (!font)
		FcPatternDestroy(match);

	return font;
}

/* --- Shared resources --- */

static int
load_shared(void)
{
	if (stack.loaded)
		return 1;

	stack.font = open_font(font_size);
	if (!stack.font) {
		fprintf(stderr, "notify-send: can't open font\n");
		return 0;
	}

	XftColorAllocName(dpy, vis, cmap, fg_color, &stack.fg);
	XftColorAllocName(dpy, vis, cmap, bg_color, &stack.bg);
	XftColorAllocName(dpy, vis, cmap, border_color, &stack.border);

	stack.loaded = 1;
	return 1;
}

static void
free_shared(void)
{
	if (!stack.loaded)
		return;

	if (stack.font) {
		XftFontClose(dpy, stack.font);
		stack.font = NULL;
	}

	XftColorFree(dpy, vis, cmap, &stack.fg);
	XftColorFree(dpy, vis, cmap, &stack.bg);
	XftColorFree(dpy, vis, cmap, &stack.border);

	stack.loaded = 0;
}

/* --- Per-toast accessors --- */

static XftFont *toast_font(Toast *t)   { return (t->pflags & PF_FONT)   ? t->pfont    : stack.font; }
static XftColor *toast_fg(Toast *t)    { return (t->pflags & PF_FG)     ? &t->pfg     : &stack.fg; }
static XftColor *toast_bg(Toast *t)    { return (t->pflags & PF_BG)     ? &t->pbg     : &stack.bg; }
static XftColor *toast_border(Toast *t){ return (t->pflags & PF_BORDER) ? &t->pborder : &stack.border; }
static int toast_timeout(Toast *t)     { return t->timeout_ms > 0       ? t->timeout_ms : display_ms; }

/* --- Toast positioning (bottom-right, stacking upward) --- */

static int
toast_y(int index)
{
	int y = screen_h - margin;
	int i;

	for (i = 0; i <= index; i++) {
		y -= stack.toasts[i].height + 2 * border_width;
		if (i > 0)
			y -= toast_gap;
	}

	return y;
}

static int
toast_x(Toast *t)
{
	return screen_w - t->width - margin - 2 * border_width;
}

/* --- Line parsing --- */

static void
parse_lines(Toast *t)
{
	int off, len;
	char *nl;

	len = strlen(t->msg);
	off = 0;
	t->nlines = 0;

	while (off < len && t->nlines < MAX_LINES) {
		t->line_off[t->nlines] = off;
		nl = strchr(t->msg + off, '\n');
		if (nl) {
			t->line_len[t->nlines] = nl - (t->msg + off);
			*nl = '\0';
			t->nlines++;
			off = (nl - t->msg) + 1;
		} else {
			t->line_len[t->nlines] = len - off;
			t->nlines++;
			break;
		}
	}

	if (t->nlines == 0) {
		t->line_off[0] = 0;
		t->line_len[0] = 0;
		t->nlines = 1;
	}
}

/* --- Wire protocol option parsing --- */

static void
parse_opts(Toast *t, const char *raw, const char **msg_out)
{
	const char *sep, *p, *end, *eq;
	char key[16], val[64];
	int klen, vlen;
	double ts;

	sep = strchr(raw, META_SEP);
	if (!sep) {
		*msg_out = raw;
		return;
	}

	*msg_out = sep + 1;
	p = raw;

	while (p < sep) {
		end = memchr(p, META_DELIM, sep - p);
		if (!end)
			end = sep;

		eq = memchr(p, '=', end - p);
		if (eq) {
			klen = eq - p;
			vlen = end - eq - 1;
			if (klen > 0 && klen < (int)sizeof(key)
			    && vlen > 0 && vlen < (int)sizeof(val)) {
				memcpy(key, p, klen);
				key[klen] = '\0';
				memcpy(val, eq + 1, vlen);
				val[vlen] = '\0';

				if (strcmp(key, "t") == 0) {
					t->timeout_ms = atoi(val);
				} else if (strcmp(key, "fg") == 0) {
					XftColorAllocName(dpy, vis, cmap, val, &t->pfg);
					t->pflags |= PF_FG;
				} else if (strcmp(key, "bg") == 0) {
					XftColorAllocName(dpy, vis, cmap, val, &t->pbg);
					t->pflags |= PF_BG;
				} else if (strcmp(key, "b") == 0) {
					XftColorAllocName(dpy, vis, cmap, val, &t->pborder);
					t->pflags |= PF_BORDER;
				} else if (strcmp(key, "ts") == 0) {
					ts = atof(val);
					if (ts > 0) {
						t->pfont = open_font(ts);
						if (t->pfont)
							t->pflags |= PF_FONT;
					}
				}
			}
		}

		p = end + 1;
	}
}

/* --- Toast lifecycle --- */

static void
toast_destroy(Toast *t)
{
	if (t->draw) {
		XftDrawDestroy(t->draw);
		t->draw = NULL;
	}
	if (t->buf) {
		XFreePixmap(dpy, t->buf);
		t->buf = 0;
	}
	if (t->win) {
		XDestroyWindow(dpy, t->win);
		t->win = 0;
	}
	if (t->gc) {
		XFreeGC(dpy, t->gc);
		t->gc = 0;
	}

	if (t->pflags & PF_FONT) {
		XftFontClose(dpy, t->pfont);
		t->pfont = NULL;
	}
	if (t->pflags & PF_FG)
		XftColorFree(dpy, vis, cmap, &t->pfg);
	if (t->pflags & PF_BG)
		XftColorFree(dpy, vis, cmap, &t->pbg);
	if (t->pflags & PF_BORDER)
		XftColorFree(dpy, vis, cmap, &t->pborder);
	t->pflags = 0;

	t->active = 0;
}

static void
toast_draw(Toast *t)
{
	XftFont *font;
	XftColor *fg, *bg;
	int tx, ty, i, lh;

	font = toast_font(t);
	if (!t->active || !t->draw || !font)
		return;

	fg = toast_fg(t);
	bg = toast_bg(t);
	lh = font->ascent + font->descent;

	/* Clear background */
	XftDrawRect(t->draw, bg, 0, 0, t->width, t->height);

	/* Draw text */
	tx = padding + border_width;
	ty = padding + border_width + font->ascent;

	for (i = 0; i < t->nlines; i++) {
		XftDrawStringUtf8(t->draw, fg, font, tx, ty,
		    (const FcChar8 *)(t->msg + t->line_off[i]),
		    t->line_len[i]);
		ty += lh;
	}

	/* Blit buffer to window */
	XCopyArea(dpy, t->buf, t->win, t->gc,
	    0, 0, t->width, t->height, 0, 0);
}

static void
toast_reposition(void)
{
	int i;

	for (i = 0; i < stack.count; i++)
		XMoveWindow(dpy, stack.toasts[i].win,
		    toast_x(&stack.toasts[i]), toast_y(i));
}

static void
remove_toast(int index)
{
	int i;

	if (index < 0 || index >= stack.count)
		return;

	toast_destroy(&stack.toasts[index]);

	for (i = index; i < stack.count - 1; i++)
		stack.toasts[i] = stack.toasts[i + 1];

	stack.count--;
	memset(&stack.toasts[stack.count], 0, sizeof(Toast));

	toast_reposition();

	if (stack.count == 0)
		free_shared();
}

static void
show_toast(const char *msg)
{
	Toast *t;
	XGlyphInfo extents;
	XSetWindowAttributes attrs;
	XGCValues gcvalues;
	XftFont *font;
	const char *msg_body;
	int i, lh, max_w;

	if (!load_shared())
		return;

	/* Evict oldest if full */
	if (stack.count >= MAX_TOASTS)
		remove_toast(stack.count - 1);

	/* Shift existing toasts to make room at index 0 (newest) */
	for (i = stack.count; i > 0; i--)
		stack.toasts[i] = stack.toasts[i - 1];
	stack.count++;

	t = &stack.toasts[0];
	memset(t, 0, sizeof(Toast));

	parse_opts(t, msg, &msg_body);

	strncpy(t->msg, msg_body, sizeof(t->msg) - 1);
	t->msg[sizeof(t->msg) - 1] = '\0';
	parse_lines(t);

	/* Measure text */
	font = toast_font(t);
	lh = font->ascent + font->descent;
	max_w = 0;
	for (i = 0; i < t->nlines; i++) {
		XftTextExtentsUtf8(dpy, font,
		    (const FcChar8 *)(t->msg + t->line_off[i]),
		    t->line_len[i], &extents);
		if (extents.xOff > max_w)
			max_w = extents.xOff;
	}

	t->width  = max_w + 2 * padding + 2 * border_width;
	t->height = t->nlines * lh + 2 * padding + 2 * border_width;

	/* Refresh screen dimensions */
	screen_w = DisplayWidth(dpy, screen);
	screen_h = DisplayHeight(dpy, screen);

	/* Create override-redirect window */
	attrs.background_pixel  = toast_bg(t)->pixel;
	attrs.border_pixel      = toast_border(t)->pixel;
	attrs.override_redirect = True;
	attrs.event_mask        = ExposureMask;

	t->win = XCreateWindow(dpy, root,
	    toast_x(t), toast_y(0),
	    t->width, t->height, border_width,
	    DefaultDepth(dpy, screen), InputOutput, vis,
	    CWBackPixel | CWBorderPixel | CWOverrideRedirect | CWEventMask,
	    &attrs);

	t->buf = XCreatePixmap(dpy, t->win, t->width, t->height,
	    DefaultDepth(dpy, screen));
	t->draw = XftDrawCreate(dpy, t->buf, vis, cmap);

	gcvalues.graphics_exposures = False;
	t->gc = XCreateGC(dpy, t->win, GCGraphicsExposures, &gcvalues);

	XMapRaised(dpy, t->win);

	clock_gettime(CLOCK_MONOTONIC, &t->show_time);
	t->active = 1;

	toast_reposition();
	toast_draw(t);

	XFlush(dpy);
}

/* --- Timeout management --- */

static int
check_timeouts(void)
{
	struct timespec now;
	int i, min_remain = -1;
	double elapsed;
	int remaining;

	if (stack.count == 0)
		return -1;

	clock_gettime(CLOCK_MONOTONIC, &now);

	for (i = stack.count - 1; i >= 0; i--) {
		elapsed = TIMEDIFF(now, stack.toasts[i].show_time);
		remaining = (int)(toast_timeout(&stack.toasts[i]) - elapsed);
		if (remaining <= 0) {
			remove_toast(i);
		} else {
			if (min_remain < 0 || remaining < min_remain)
				min_remain = remaining;
		}
	}

	return min_remain;
}

/* --- Daemon --- */

static void
daemon_run(void)
{
	XEvent ev;
	struct pollfd pfd;
	int timeout, i;
	Atom actual_type;
	int actual_format;
	unsigned long nitems, bytes_after;
	unsigned char *prop;

	XSelectInput(dpy, root, PropertyChangeMask);

	pfd.fd = ConnectionNumber(dpy);
	pfd.events = POLLIN;

	signal(SIGINT, sighandler);
	signal(SIGTERM, sighandler);

	while (running) {
		/* Process all pending X events */
		while (XPending(dpy) > 0) {
			XNextEvent(dpy, &ev);

			if (ev.type == PropertyNotify
			    && ev.xproperty.atom == notify_atom
			    && ev.xproperty.state == PropertyNewValue) {
				if (XGetWindowProperty(dpy, root, notify_atom,
				    0, 1024, True, XA_STRING,
				    &actual_type, &actual_format,
				    &nitems, &bytes_after, &prop) == Success
				    && prop) {
					show_toast((const char *)prop);
					XFree(prop);
				}
			}

			if (ev.type == Expose) {
				for (i = 0; i < stack.count; i++) {
					if (stack.toasts[i].win == ev.xexpose.window) {
						toast_draw(&stack.toasts[i]);
						break;
					}
				}
			}
		}

		timeout = check_timeouts();
		XFlush(dpy);
		poll(&pfd, 1, timeout);
	}

	/* Cleanup */
	for (i = stack.count - 1; i >= 0; i--)
		toast_destroy(&stack.toasts[i]);
	stack.count = 0;
	free_shared();
}

/* --- Client --- */

static void
send_notification(const char *payload)
{
	XChangeProperty(dpy, root, notify_atom, XA_STRING, 8,
	    PropModeReplace,
	    (const unsigned char *)payload,
	    strlen(payload));
	XFlush(dpy);
}

/* --- CLI --- */

static void
usage(void)
{
	fprintf(stderr,
	    "Usage: notify-send [options] \"message\"\n"
	    "       notify-send -d\n"
	    "\n"
	    "Options:\n"
	    "  -d,  --daemon              Run as notification daemon\n"
	    "  -t,  --timeout <ms>        Auto-dismiss timeout (default: %d)\n"
	    "  -b,  --border <hex>        Border color (default: \"%s\")\n"
	    "  -bg, --background <hex>    Background color (default: \"%s\")\n"
	    "  -fg, --foreground <hex>    Foreground/text color (default: \"%s\")\n"
	    "  -ts, --textsize <int>      Font pixel size (default: %d)\n"
	    "  -h,  --help                Show this help\n",
	    display_ms, border_color, bg_color, fg_color, font_size);
}

int
main(int argc, char *argv[])
{
	int daemon_mode = 0;
	char *message = NULL;
	char payload[1024];
	char meta[512];
	int meta_len = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0
		    || strcmp(argv[i], "--daemon") == 0) {
			daemon_mode = 1;
		} else if (strcmp(argv[i], "-h") == 0
		    || strcmp(argv[i], "--help") == 0) {
			usage();
			return 0;
		} else if ((strcmp(argv[i], "-t") == 0
		    || strcmp(argv[i], "--timeout") == 0) && i + 1 < argc) {
			if (meta_len > 0) meta[meta_len++] = META_DELIM;
			meta_len += snprintf(meta + meta_len,
			    sizeof(meta) - meta_len, "t=%s", argv[++i]);
		} else if ((strcmp(argv[i], "-b") == 0
		    || strcmp(argv[i], "--border") == 0) && i + 1 < argc) {
			if (meta_len > 0) meta[meta_len++] = META_DELIM;
			meta_len += snprintf(meta + meta_len,
			    sizeof(meta) - meta_len, "b=%s", argv[++i]);
		} else if ((strcmp(argv[i], "-bg") == 0
		    || strcmp(argv[i], "--background") == 0) && i + 1 < argc) {
			if (meta_len > 0) meta[meta_len++] = META_DELIM;
			meta_len += snprintf(meta + meta_len,
			    sizeof(meta) - meta_len, "bg=%s", argv[++i]);
		} else if ((strcmp(argv[i], "-fg") == 0
		    || strcmp(argv[i], "--foreground") == 0) && i + 1 < argc) {
			if (meta_len > 0) meta[meta_len++] = META_DELIM;
			meta_len += snprintf(meta + meta_len,
			    sizeof(meta) - meta_len, "fg=%s", argv[++i]);
		} else if ((strcmp(argv[i], "-ts") == 0
		    || strcmp(argv[i], "--textsize") == 0) && i + 1 < argc) {
			if (meta_len > 0) meta[meta_len++] = META_DELIM;
			meta_len += snprintf(meta + meta_len,
			    sizeof(meta) - meta_len, "ts=%s", argv[++i]);
		} else if (argv[i][0] != '-') {
			message = argv[i];
		} else {
			fprintf(stderr, "notify-send: unknown option: %s\n", argv[i]);
			usage();
			return 1;
		}
	}

	if (!daemon_mode && !message) {
		usage();
		return 1;
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "notify-send: can't open display\n");
		return 1;
	}

	screen  = DefaultScreen(dpy);
	root    = RootWindow(dpy, screen);
	vis     = DefaultVisual(dpy, screen);
	cmap    = DefaultColormap(dpy, screen);
	screen_w = DisplayWidth(dpy, screen);
	screen_h = DisplayHeight(dpy, screen);
	notify_atom = XInternAtom(dpy, "_NOTIFY_MSG", False);

	if (daemon_mode) {
		daemon_run();
	} else {
		meta[meta_len] = '\0';
		if (meta_len > 0)
			snprintf(payload, sizeof(payload),
			    "%s" "\x1e" "%s", meta, message);
		else
			snprintf(payload, sizeof(payload), "%s", message);
		send_notification(payload);
	}

	XCloseDisplay(dpy);
	return 0;
}
